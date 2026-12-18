//===- AccelerationStructure.cpp - VK_KHR_acceleration_structure ----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "AccelerationStructure.h"
#include "Buffer.h"
#include "CommandBuffer.h"
#include "DeferredOperation.h"
#include "DeviceAddress.h"
#include "EntryPoints.h"
#include "Icd.h"
#include "Objects.h"
#include "QueryPool.h"

#include "feme/RayTracing/AccelerationStructure.h"
#include "feme/RayTracing/BuildInput.h"
#include "feme/RayTracing/Builder.h"

#include "llvm/Support/CheckedArithmetic.h"

#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

using namespace feme::vulkan;
using namespace llvm;
namespace rt = feme::raytracing;

AccelerationStructureCommand::~AccelerationStructureCommand() = default;

void feme::vulkan::getAccelerationStructureCompatibilityUUID(
    uint8_t (&UUID)[VK_UUID_SIZE]) {
  static constexpr char Tag[] = "FeMe-RT-AS-blob";
  static_assert(sizeof(Tag) - 1 + 1 == VK_UUID_SIZE, "tag + version byte");
  std::memcpy(UUID, Tag, VK_UUID_SIZE - 1);
  UUID[VK_UUID_SIZE - 1] = static_cast<uint8_t>(rt::BlobVersion);
}

namespace {

std::optional<rt::VertexFormat> mapVertexFormat(VkFormat Format) {
  switch (Format) {
  case VK_FORMAT_R32G32_SFLOAT:
    return rt::VertexFormat::R32G32Float;
  case VK_FORMAT_R32G32B32_SFLOAT:
    return rt::VertexFormat::R32G32B32Float;
  case VK_FORMAT_R16G16_SFLOAT:
    return rt::VertexFormat::R16G16Float;
  case VK_FORMAT_R16G16B16A16_SFLOAT:
    return rt::VertexFormat::R16G16B16A16Float;
  case VK_FORMAT_R16G16_SNORM:
    return rt::VertexFormat::R16G16SNorm;
  case VK_FORMAT_R16G16B16A16_SNORM:
    return rt::VertexFormat::R16G16B16A16SNorm;
  case VK_FORMAT_R16G16B16A16_UNORM:
    return rt::VertexFormat::R16G16B16A16UNorm;
  case VK_FORMAT_R16G16_UNORM:
    return rt::VertexFormat::R16G16UNorm;
  case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    return rt::VertexFormat::R10G10B10A2UNorm;
  case VK_FORMAT_R8G8B8A8_UNORM:
    return rt::VertexFormat::R8G8B8A8UNorm;
  case VK_FORMAT_R8G8_UNORM:
    return rt::VertexFormat::R8G8UNorm;
  case VK_FORMAT_R8G8B8A8_SNORM:
    return rt::VertexFormat::R8G8B8A8SNorm;
  case VK_FORMAT_R8G8_SNORM:
    return rt::VertexFormat::R8G8SNorm;
  default:
    return std::nullopt;
  }
}

/// Size of \p Format's smallest component: the required alignment of the
/// vertex address, stride and non-indexed primitiveOffset.
uint64_t vertexComponentSize(rt::VertexFormat Format) {
  switch (Format) {
  case rt::VertexFormat::R32G32Float:
  case rt::VertexFormat::R32G32B32Float:
  case rt::VertexFormat::R10G10B10A2UNorm:
    return 4;
  case rt::VertexFormat::R16G16Float:
  case rt::VertexFormat::R16G16B16A16Float:
  case rt::VertexFormat::R16G16SNorm:
  case rt::VertexFormat::R16G16B16A16SNorm:
  case rt::VertexFormat::R16G16B16A16UNorm:
  case rt::VertexFormat::R16G16UNorm:
    return 2;
  case rt::VertexFormat::R8G8B8A8UNorm:
  case rt::VertexFormat::R8G8UNorm:
  case rt::VertexFormat::R8G8B8A8SNorm:
  case rt::VertexFormat::R8G8SNorm:
    return 1;
  }
  return 1;
}

Error invalid(const Twine &Message) {
  return createStringError(inconvertibleErrorCode(), Message);
}

uint64_t mulOr(uint64_t A, uint64_t B, bool &Overflow) {
  std::optional<uint64_t> R = checkedMulUnsigned(A, B);
  if (!R) {
    Overflow = true;
    return 0;
  }
  return *R;
}

uint64_t addOr(uint64_t A, uint64_t B, bool &Overflow) {
  std::optional<uint64_t> R = checkedAddUnsigned(A, B);
  if (!R) {
    Overflow = true;
    return 0;
  }
  return *R;
}

/// Snapshot of a `VkAccelerationStructureKHR` taken when a command is
/// recorded or a host command is called: everything later execution needs,
/// without keeping a pointer to the object itself.
struct StructureRef {
  uint64_t Address = 0;
  uint64_t Size = 0;
  VkAccelerationStructureTypeKHR Type =
      VK_ACCELERATION_STRUCTURE_TYPE_GENERIC_KHR;
};

StructureRef refOf(VkAccelerationStructureKHR Handle) {
  if (!Handle)
    return {};
  const auto *AS = fromHandle<AccelerationStructure>(Handle);
  return {AS->address(), AS->size(), AS->type()};
}

/// Where a command's input/output addresses point: device addresses are
/// resolved through the registry (so they never reach outside a live,
/// addressable buffer); host addresses are application pointers the
/// specification makes the caller responsible for.
class MemoryView {
public:
  explicit MemoryView(const DeviceAddressRegistry::ReadScope &Scope, bool Host)
      : Scope(Scope), Host(Host) {}

  bool isHost() const { return Host; }
  const DeviceAddressRegistry::ReadScope &scope() const { return Scope; }

  /// The longest accessible prefix of the \p MaxSize bytes at
  /// \p Base + \p Offset; empty for a null base or on overflow.
  MutableArrayRef<uint8_t> available(uint64_t Base, uint64_t Offset,
                                     uint64_t MaxSize) const {
    if (Base == 0 || MaxSize == 0)
      return {};
    std::optional<uint64_t> Address = checkedAddUnsigned(Base, Offset);
    if (!Address || !checkedAddUnsigned(*Address, MaxSize) ||
        MaxSize > SIZE_MAX)
      return {};
    if (Host)
      return MutableArrayRef<uint8_t>(
          reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(*Address)),
          static_cast<size_t>(MaxSize));
    ArrayRef<uint8_t> Bytes =
        Scope.registry().resolveAvailableLocked(Scope, *Address, MaxSize);
    // Registered ranges are writable device memory; the registry hands out
    // const views only because most callers just read.
    return MutableArrayRef<uint8_t>(const_cast<uint8_t *>(Bytes.data()),
                                    Bytes.size());
  }

  /// Exactly \p Size bytes at \p Base + \p Offset, or empty.
  MutableArrayRef<uint8_t> exact(uint64_t Base, uint64_t Offset,
                                 uint64_t Size) const {
    MutableArrayRef<uint8_t> Bytes = available(Base, Offset, Size);
    return Bytes.size() == Size ? Bytes : MutableArrayRef<uint8_t>();
  }

  /// An acceleration structure's whole range; always resolved through the
  /// registry, since a structure lives in device memory even for host
  /// commands.
  MutableArrayRef<uint8_t> structure(const StructureRef &Ref) const {
    if (Ref.Address == 0 || Ref.Size == 0)
      return {};
    ArrayRef<uint8_t> Bytes =
        Scope.registry().resolveLocked(Scope, Ref.Address, Ref.Size);
    return MutableArrayRef<uint8_t>(const_cast<uint8_t *>(Bytes.data()),
                                    Bytes.size());
  }

private:
  const DeviceAddressRegistry::ReadScope &Scope;
  bool Host;
};

void zeroPrefix(MutableArrayRef<uint8_t> Bytes, uint64_t Count) {
  std::memset(Bytes.data(), 0,
              static_cast<size_t>(std::min<uint64_t>(Bytes.size(), Count)));
}

//===----------------------------------------------------------------------===//
// Build input translation
//===----------------------------------------------------------------------===//

struct GeometrySnapshot {
  VkGeometryTypeKHR Type = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
  VkGeometryFlagsKHR Flags = 0;
  VkFormat VertexFormat = VK_FORMAT_UNDEFINED;
  uint64_t VertexData = 0;
  VkDeviceSize VertexStride = 0;
  uint32_t MaxVertex = 0;
  VkIndexType IndexType = VK_INDEX_TYPE_NONE_KHR;
  uint64_t IndexData = 0;
  uint64_t TransformData = 0;
  uint64_t AabbData = 0;
  VkDeviceSize AabbStride = 0;
  bool ArrayOfPointers = false;
  uint64_t InstanceData = 0;
};

struct BuildSnapshot {
  VkAccelerationStructureTypeKHR Type =
      VK_ACCELERATION_STRUCTURE_TYPE_GENERIC_KHR;
  VkBuildAccelerationStructureFlagsKHR Flags = 0;
  VkBuildAccelerationStructureModeKHR Mode =
      VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
  StructureRef Src;
  StructureRef Dst;
  /// Set when the build info's shape is unusable (no geometry array).
  bool Malformed = false;
  std::vector<GeometrySnapshot> Geometries;
  /// Direct builds: one range per geometry.
  std::vector<VkAccelerationStructureBuildRangeInfoKHR> Ranges;
  /// Indirect builds: ranges are read at execution time.
  bool Indirect = false;
  uint64_t IndirectAddress = 0;
  uint32_t IndirectStride = 0;
  std::vector<uint32_t> MaxPrimitiveCounts;
};

GeometrySnapshot
snapshotGeometry(const VkAccelerationStructureGeometryKHR &Geometry) {
  GeometrySnapshot S;
  S.Type = Geometry.geometryType;
  S.Flags = Geometry.flags;
  switch (Geometry.geometryType) {
  case VK_GEOMETRY_TYPE_TRIANGLES_KHR: {
    const VkAccelerationStructureGeometryTrianglesDataKHR &T =
        Geometry.geometry.triangles;
    S.VertexFormat = T.vertexFormat;
    S.VertexData = T.vertexData.deviceAddress;
    S.VertexStride = T.vertexStride;
    S.MaxVertex = T.maxVertex;
    S.IndexType = T.indexType;
    S.IndexData = T.indexData.deviceAddress;
    S.TransformData = T.transformData.deviceAddress;
    break;
  }
  case VK_GEOMETRY_TYPE_AABBS_KHR:
    S.AabbData = Geometry.geometry.aabbs.data.deviceAddress;
    S.AabbStride = Geometry.geometry.aabbs.stride;
    break;
  case VK_GEOMETRY_TYPE_INSTANCES_KHR:
    S.ArrayOfPointers = Geometry.geometry.instances.arrayOfPointers;
    S.InstanceData = Geometry.geometry.instances.data.deviceAddress;
    break;
  default:
    break;
  }
  return S;
}

BuildSnapshot
snapshotBuild(const VkAccelerationStructureBuildGeometryInfoKHR &Info) {
  BuildSnapshot S;
  S.Type = Info.type;
  S.Flags = Info.flags;
  S.Mode = Info.mode;
  S.Src = refOf(Info.srcAccelerationStructure);
  S.Dst = refOf(Info.dstAccelerationStructure);
  if (Info.geometryCount != 0 && !Info.pGeometries && !Info.ppGeometries) {
    S.Malformed = true;
    return S;
  }
  S.Geometries.reserve(Info.geometryCount);
  for (uint32_t I = 0; I != Info.geometryCount; ++I) {
    const VkAccelerationStructureGeometryKHR *G =
        Info.pGeometries ? &Info.pGeometries[I] : Info.ppGeometries[I];
    if (!G) {
      S.Malformed = true;
      return S;
    }
    S.Geometries.push_back(snapshotGeometry(*G));
  }
  return S;
}

uint32_t translateBuildFlags(VkBuildAccelerationStructureFlagsKHR Flags) {
  uint32_t Result =
      Flags & (rt::BuildAllowUpdate | rt::BuildAllowCompaction |
               rt::BuildPreferFastTrace | rt::BuildPreferFastBuild |
               rt::BuildMinimizeMemory);
  if (Flags & VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_DATA_ACCESS_BIT_KHR)
    Result |= rt::BuildAllowDataAccess;
  return Result;
}

/// Checks the geometry types against the build type and returns the engine
/// structure kind.
Expected<rt::StructureKind>
checkBuildShape(VkAccelerationStructureTypeKHR Type,
                ArrayRef<GeometrySnapshot> Geometries) {
  if (Type == VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR) {
    if (Geometries.size() != 1 ||
        Geometries[0].Type != VK_GEOMETRY_TYPE_INSTANCES_KHR)
      return invalid("a top-level build needs exactly one instance geometry");
    return rt::StructureKind::TopLevel;
  }
  if (Type != VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR)
    return invalid("build type must be TOP_LEVEL or BOTTOM_LEVEL");
  for (const GeometrySnapshot &G : Geometries) {
    if (G.Type != VK_GEOMETRY_TYPE_TRIANGLES_KHR &&
        G.Type != VK_GEOMETRY_TYPE_AABBS_KHR)
      return invalid("bottom-level geometry must be triangles or AABBs");
    if (G.Type != Geometries[0].Type)
      return invalid("bottom-level geometries must all have one type");
  }
  return rt::StructureKind::BottomLevel;
}

/// Engine inputs and the storage their spans may point into.
struct TranslatedBuild {
  std::vector<rt::GeometryDesc> Geometries;
  std::vector<uint8_t> FlattenedInstances;
  rt::BuildInputs Inputs;
};

/// Maps an instance's `accelerationStructureReference` from a host build:
/// a live `VkAccelerationStructureKHR` handle becomes its address; an
/// address of a live structure is kept; anything else becomes 0 (an
/// inactive instance).
uint64_t translateHostReference(uint64_t Reference, const MemoryView &Mem) {
  if (Reference == 0)
    return 0;
  const DeviceAddressRegistry &Registry = Mem.scope().registry();
  const auto *AS = reinterpret_cast<const AccelerationStructure *>(
      static_cast<uintptr_t>(Reference));
  if (Registry.isLiveAccelerationStructureLocked(Mem.scope(), AS))
    return AS->address();
  if (!Registry.resolveAccelerationStructureLocked(Mem.scope(), Reference)
           .empty())
    return Reference;
  return 0;
}

Error translateTriangles(const GeometrySnapshot &G,
                         const VkAccelerationStructureBuildRangeInfoKHR &R,
                         const MemoryView &Mem, rt::TriangleGeometryDesc &T) {
  std::optional<rt::VertexFormat> Format = mapVertexFormat(G.VertexFormat);
  if (!Format)
    return invalid("unsupported acceleration-structure vertex format");
  uint64_t Component = vertexComponentSize(*Format);
  uint64_t FormatSize = rt::getVertexFormatSize(*Format);
  if (G.VertexStride % Component != 0 || G.VertexStride > UINT32_MAX)
    return invalid("bad vertex stride");
  if (!Mem.isHost() && G.VertexData % Component != 0)
    return invalid("misaligned vertex address");
  T.Format = *Format;
  T.VertexStride = G.VertexStride;
  T.TriangleCount = R.primitiveCount;
  T.Indices = G.IndexType == VK_INDEX_TYPE_UINT16   ? rt::IndexFormat::UInt16
              : G.IndexType == VK_INDEX_TYPE_UINT32 ? rt::IndexFormat::UInt32
                                                    : rt::IndexFormat::None;
  // An empty geometry reads no memory, so its addresses and ranges (which
  // applications commonly leave as placeholders) are not validated.
  if (R.primitiveCount == 0)
    return Error::success();

  bool Overflow = false;
  uint64_t TriangleVertices = mulOr(R.primitiveCount, 3, Overflow);
  uint64_t FirstVertexOffset = mulOr(R.firstVertex, G.VertexStride, Overflow);
  uint64_t VertexOffset = FirstVertexOffset;
  uint64_t VertexCount;
  switch (G.IndexType) {
  case VK_INDEX_TYPE_NONE_KHR:
    if (R.primitiveOffset % Component != 0)
      return invalid("misaligned non-indexed primitiveOffset");
    T.Indices = rt::IndexFormat::None;
    VertexOffset = addOr(R.primitiveOffset, FirstVertexOffset, Overflow);
    VertexCount = TriangleVertices;
    break;
  case VK_INDEX_TYPE_UINT16:
  case VK_INDEX_TYPE_UINT32: {
    uint64_t IndexSize = G.IndexType == VK_INDEX_TYPE_UINT16 ? 2 : 4;
    if (R.primitiveOffset % IndexSize != 0 ||
        (!Mem.isHost() && G.IndexData % IndexSize != 0))
      return invalid("misaligned index data");
    T.Indices = G.IndexType == VK_INDEX_TYPE_UINT16 ? rt::IndexFormat::UInt16
                                                    : rt::IndexFormat::UInt32;
    uint64_t IndexBytes = mulOr(TriangleVertices, IndexSize, Overflow);
    if (Overflow)
      return invalid("index range overflows");
    T.IndexData = Mem.available(G.IndexData, R.primitiveOffset, IndexBytes);
    VertexCount = uint64_t(G.MaxVertex) + 1;
    break;
  }
  default:
    return invalid("unsupported index type");
  }
  if (Overflow || VertexCount > UINT32_MAX)
    return invalid("vertex range overflows");
  T.VertexCount = static_cast<uint32_t>(VertexCount);
  if (VertexCount != 0) {
    uint64_t VertexBytes = addOr(
        mulOr(VertexCount - 1, G.VertexStride, Overflow), FormatSize, Overflow);
    if (Overflow)
      return invalid("vertex range overflows");
    // Vertices past the end of the resolvable memory make their triangles
    // inactive in the engine rather than being read.
    T.VertexData = Mem.available(G.VertexData, VertexOffset, VertexBytes);
  }

  if (G.TransformData != 0) {
    if (R.transformOffset % 16 != 0 ||
        (!Mem.isHost() && G.TransformData % 16 != 0))
      return invalid("misaligned transform");
    ArrayRef<uint8_t> Bytes =
        Mem.exact(G.TransformData, R.transformOffset, sizeof(T.Transform));
    if (Bytes.empty())
      return invalid("transform not addressable");
    std::memcpy(T.Transform.data(), Bytes.data(), sizeof(T.Transform));
    T.HasTransform = true;
  }
  return Error::success();
}

Error translateAABBs(const GeometrySnapshot &G,
                     const VkAccelerationStructureBuildRangeInfoKHR &R,
                     const MemoryView &Mem, rt::AABBGeometryDesc &A) {
  if (R.primitiveOffset % 8 != 0 || G.AabbStride % 8 != 0 ||
      G.AabbStride > UINT32_MAX || (!Mem.isHost() && G.AabbData % 8 != 0))
    return invalid("misaligned AABB data");
  A.Stride = G.AabbStride;
  A.Count = R.primitiveCount;
  if (R.primitiveCount == 0)
    return Error::success();
  bool Overflow = false;
  uint64_t Bytes = addOr(mulOr(R.primitiveCount - 1, G.AabbStride, Overflow),
                         sizeof(VkAabbPositionsKHR), Overflow);
  if (Overflow)
    return invalid("AABB range overflows");
  A.Data = Mem.available(G.AabbData, R.primitiveOffset, Bytes);
  return Error::success();
}

Error translateInstances(const GeometrySnapshot &G,
                         const VkAccelerationStructureBuildRangeInfoKHR &R,
                         const MemoryView &Mem, TranslatedBuild &Out) {
  if (R.primitiveOffset % 16 != 0 ||
      (!Mem.isHost() && G.InstanceData % (G.ArrayOfPointers ? 8 : 16) != 0))
    return invalid("misaligned instance data");
  rt::InstancesDesc &I = Out.Inputs.Instances;
  I.Count = R.primitiveCount;
  bool Overflow = false;
  uint64_t ElementSize = G.ArrayOfPointers ? 8 : rt::InstanceDescSize;
  uint64_t Bytes = mulOr(R.primitiveCount, ElementSize, Overflow);
  if (Overflow)
    return invalid("instance range overflows");
  if (!Mem.isHost()) {
    // Device builds: instance references are already addresses, and
    // pointer arrays are dereferenced by the engine through the registry.
    I.Layout = G.ArrayOfPointers ? rt::InstanceLayout::ArrayOfPointers
                                 : rt::InstanceLayout::Array;
    I.Data = Mem.available(G.InstanceData, R.primitiveOffset, Bytes);
    return Error::success();
  }
  // Host builds: references are `VkAccelerationStructureKHR` handles and
  // pointers are host pointers, so flatten into an address-based array.
  I.Layout = rt::InstanceLayout::Array;
  Out.FlattenedInstances.assign(
      static_cast<size_t>(R.primitiveCount) * rt::InstanceDescSize, 0);
  ArrayRef<uint8_t> Elements =
      Mem.exact(G.InstanceData, R.primitiveOffset, Bytes);
  if (Bytes != 0 && Elements.empty())
    return invalid("instance data not addressable");
  for (uint32_t Index = 0; Index != R.primitiveCount; ++Index) {
    ArrayRef<uint8_t> Desc;
    if (G.ArrayOfPointers) {
      uint64_t Pointer;
      std::memcpy(&Pointer, Elements.data() + Index * 8u, sizeof(Pointer));
      Desc = Mem.exact(Pointer, 0, rt::InstanceDescSize);
    } else {
      Desc = Elements.slice(Index * rt::InstanceDescSize, rt::InstanceDescSize);
    }
    rt::InstanceDesc Instance{};
    if (!Desc.empty()) {
      std::memcpy(&Instance, Desc.data(), sizeof(Instance));
      Instance.AccelerationStructure =
          translateHostReference(Instance.AccelerationStructure, Mem);
    }
    std::memcpy(Out.FlattenedInstances.data() + Index * rt::InstanceDescSize,
                &Instance, sizeof(Instance));
  }
  I.Data = Out.FlattenedInstances;
  return Error::success();
}

Error readIndirectRanges(
    const BuildSnapshot &S, const MemoryView &Mem,
    std::vector<VkAccelerationStructureBuildRangeInfoKHR> &Ranges) {
  if (S.IndirectAddress % 4 != 0 || S.IndirectStride % 4 != 0)
    return invalid("misaligned indirect build ranges");
  Ranges.resize(S.Geometries.size());
  for (size_t I = 0; I != S.Geometries.size(); ++I) {
    bool Overflow = false;
    uint64_t Offset = mulOr(I, S.IndirectStride, Overflow);
    ArrayRef<uint8_t> Bytes =
        Overflow ? ArrayRef<uint8_t>()
                 : Mem.exact(S.IndirectAddress, Offset, sizeof(Ranges[I]));
    if (Bytes.empty())
      return invalid("indirect build range not addressable");
    std::memcpy(&Ranges[I], Bytes.data(), sizeof(Ranges[I]));
    if (Ranges[I].primitiveCount > S.MaxPrimitiveCounts[I])
      return invalid("indirect primitiveCount exceeds its maximum");
  }
  return Error::success();
}

Error translateBuild(const BuildSnapshot &S,
                     ArrayRef<VkAccelerationStructureBuildRangeInfoKHR> Ranges,
                     const MemoryView &Mem, TranslatedBuild &Out) {
  if (S.Malformed || Ranges.size() != S.Geometries.size())
    return invalid("malformed build info");
  Expected<rt::StructureKind> Kind = checkBuildShape(S.Type, S.Geometries);
  if (!Kind)
    return Kind.takeError();
  if (S.Dst.Type != S.Type &&
      S.Dst.Type != VK_ACCELERATION_STRUCTURE_TYPE_GENERIC_KHR)
    return invalid("destination type does not match the build type");
  Out.Inputs.Kind = *Kind;
  Out.Inputs.Flags = translateBuildFlags(S.Flags);
  if (*Kind == rt::StructureKind::TopLevel)
    return translateInstances(S.Geometries[0], Ranges[0], Mem, Out);
  Out.Geometries.resize(S.Geometries.size());
  for (size_t I = 0; I != S.Geometries.size(); ++I) {
    const GeometrySnapshot &G = S.Geometries[I];
    rt::GeometryDesc &D = Out.Geometries[I];
    D.Flags = G.Flags & rt::GeometryKnownFlags;
    if (G.Type == VK_GEOMETRY_TYPE_TRIANGLES_KHR) {
      D.Type = rt::GeometryType::Triangles;
      if (Error E = translateTriangles(G, Ranges[I], Mem, D.Triangles))
        return E;
    } else {
      D.Type = rt::GeometryType::AABBs;
      if (Error E = translateAABBs(G, Ranges[I], Mem, D.AABBs))
        return E;
    }
  }
  Out.Inputs.Geometries = Out.Geometries;
  return Error::success();
}

/// Runs one build or update. On failure the destination's header is zeroed
/// so no later consumer mistakes stale contents for the requested result.
Error runBuild(const BuildSnapshot &S,
               ArrayRef<VkAccelerationStructureBuildRangeInfoKHR> Ranges,
               const MemoryView &Mem) {
  MutableArrayRef<uint8_t> Dst = Mem.structure(S.Dst);
  if (Dst.empty())
    return invalid("destination acceleration structure not addressable");
  std::vector<VkAccelerationStructureBuildRangeInfoKHR> IndirectRanges;
  Error Result = [&]() -> Error {
    if (S.Indirect) {
      if (Error E = readIndirectRanges(S, Mem, IndirectRanges))
        return E;
      Ranges = IndirectRanges;
    }
    TranslatedBuild T;
    if (Error E = translateBuild(S, Ranges, Mem, T))
      return E;
    RegistryAddressResolver Resolver(Mem.scope());
    if (S.Mode == VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR)
      return rt::buildAccelerationStructure(T.Inputs, Dst, &Resolver)
          .takeError();
    if (S.Mode != VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR)
      return invalid("unknown build mode");
    ArrayRef<uint8_t> Src = Mem.structure(S.Src);
    if (Src.empty())
      return invalid("update source not addressable");
    return rt::updateAccelerationStructure(T.Inputs, Src, Dst, &Resolver)
        .takeError();
  }();
  if (Result)
    zeroPrefix(Dst, rt::BlobHeaderSize);
  return Result;
}

//===----------------------------------------------------------------------===//
// Copies and serialization
//===----------------------------------------------------------------------===//

struct SerializedHeader {
  uint8_t DriverUUID[VK_UUID_SIZE];
  uint8_t CompatibilityUUID[VK_UUID_SIZE];
  uint64_t SerializedSize;
  uint64_t DeserializedSize;
  uint64_t HandleCount;
};
static_assert(sizeof(SerializedHeader) == SerializedHeaderSize,
              "serialized header layout");

Expected<uint64_t> getSerializedSize(ArrayRef<uint8_t> Blob) {
  Expected<rt::SerializationInfo> Info = rt::getSerializationInfo(Blob);
  if (!Info)
    return Info.takeError();
  bool Overflow = false;
  uint64_t Size = addOr(addOr(SerializedHeaderSize,
                              mulOr(Info->PointerCount, 8, Overflow), Overflow),
                        Info->PayloadSize, Overflow);
  if (Overflow)
    return invalid("serialized size overflows");
  return Size;
}

Error runCopy(VkCopyAccelerationStructureModeKHR Mode, const StructureRef &Src,
              const StructureRef &Dst, const MemoryView &Mem) {
  MutableArrayRef<uint8_t> DstBytes = Mem.structure(Dst);
  if (DstBytes.empty())
    return invalid("copy destination not addressable");
  Error Result = [&]() -> Error {
    ArrayRef<uint8_t> SrcBytes = Mem.structure(Src);
    if (SrcBytes.empty())
      return invalid("copy source not addressable");
    if (SrcBytes.data() == DstBytes.data())
      return invalid("copy source and destination are the same");
    if (Mode == VK_COPY_ACCELERATION_STRUCTURE_MODE_CLONE_KHR)
      return rt::cloneBlob(SrcBytes, DstBytes).takeError();
    if (Mode == VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR)
      return rt::compactBlob(SrcBytes, DstBytes).takeError();
    return invalid("bad acceleration-structure copy mode");
  }();
  if (Result)
    zeroPrefix(DstBytes, rt::BlobHeaderSize);
  return Result;
}

Error runSerialize(const StructureRef &Src, uint64_t DstAddress,
                   const uint8_t (&DriverUUID)[VK_UUID_SIZE],
                   const MemoryView &Mem) {
  Error Result = [&]() -> Error {
    if (!Mem.isHost() && DstAddress % 256 != 0)
      return invalid("misaligned serialization destination");
    ArrayRef<uint8_t> SrcBytes = Mem.structure(Src);
    if (SrcBytes.empty())
      return invalid("serialization source not addressable");
    Expected<rt::SerializationInfo> Info = rt::getSerializationInfo(SrcBytes);
    if (!Info)
      return Info.takeError();
    Expected<uint64_t> Total = getSerializedSize(SrcBytes);
    if (!Total)
      return Total.takeError();
    MutableArrayRef<uint8_t> Out = Mem.exact(DstAddress, 0, *Total);
    if (Out.empty())
      return invalid("serialization destination not addressable");
    std::vector<uint64_t> Pointers(static_cast<size_t>(Info->PointerCount));
    uint64_t PayloadOffset = SerializedHeaderSize + Info->PointerCount * 8;
    if (Error E =
            rt::serializeBlob(SrcBytes, Pointers, Out.slice(PayloadOffset)))
      return E;
    SerializedHeader Header;
    std::memcpy(Header.DriverUUID, DriverUUID, VK_UUID_SIZE);
    getAccelerationStructureCompatibilityUUID(Header.CompatibilityUUID);
    Header.SerializedSize = *Total;
    Header.DeserializedSize = Info->DeserializedSize;
    Header.HandleCount = Info->PointerCount;
    std::memcpy(Out.data(), &Header, sizeof(Header));
    if (!Pointers.empty())
      std::memcpy(Out.data() + SerializedHeaderSize, Pointers.data(),
                  Pointers.size() * 8);
    return Error::success();
  }();
  if (Result)
    zeroPrefix(Mem.available(DstAddress, 0, SerializedHeaderSize),
               SerializedHeaderSize);
  return Result;
}

bool isCompatibleVersion(const uint8_t *Version,
                         const uint8_t (&DriverUUID)[VK_UUID_SIZE]) {
  uint8_t Compatibility[VK_UUID_SIZE];
  getAccelerationStructureCompatibilityUUID(Compatibility);
  return std::memcmp(Version, DriverUUID, VK_UUID_SIZE) == 0 &&
         std::memcmp(Version + VK_UUID_SIZE, Compatibility, VK_UUID_SIZE) == 0;
}

Error runDeserialize(uint64_t SrcAddress, const StructureRef &Dst,
                     const uint8_t (&DriverUUID)[VK_UUID_SIZE],
                     const MemoryView &Mem) {
  MutableArrayRef<uint8_t> DstBytes = Mem.structure(Dst);
  if (DstBytes.empty())
    return invalid("deserialization destination not addressable");
  Error Result = [&]() -> Error {
    if (!Mem.isHost() && SrcAddress % 256 != 0)
      return invalid("misaligned serialized data");
    ArrayRef<uint8_t> HeaderBytes =
        Mem.exact(SrcAddress, 0, SerializedHeaderSize);
    if (HeaderBytes.empty())
      return invalid("serialized header not addressable");
    SerializedHeader Header;
    std::memcpy(&Header, HeaderBytes.data(), sizeof(Header));
    if (!isCompatibleVersion(HeaderBytes.data(), DriverUUID))
      return invalid("serialized data is from an incompatible version");
    if (Header.SerializedSize < SerializedHeaderSize ||
        Header.HandleCount > (Header.SerializedSize - SerializedHeaderSize) / 8)
      return invalid("inconsistent serialized header");
    ArrayRef<uint8_t> All = Mem.exact(SrcAddress, 0, Header.SerializedSize);
    if (All.empty())
      return invalid("serialized data not addressable");
    std::vector<uint64_t> Pointers(static_cast<size_t>(Header.HandleCount));
    if (!Pointers.empty())
      std::memcpy(Pointers.data(), All.data() + SerializedHeaderSize,
                  Pointers.size() * 8);
    if (Mem.isHost())
      for (uint64_t &Pointer : Pointers)
        Pointer = translateHostReference(Pointer, Mem);
    if (DstBytes.data() < All.end() && All.data() < DstBytes.end())
      return invalid("serialized data overlaps the destination");
    return rt::deserializeBlob(
               All.slice(SerializedHeaderSize + Header.HandleCount * 8),
               Pointers, DstBytes)
        .takeError();
  }();
  if (Result)
    zeroPrefix(DstBytes, rt::BlobHeaderSize);
  return Result;
}

bool isAccelerationStructureQueryType(VkQueryType Type) {
  switch (Type) {
  case VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR:
  case VK_QUERY_TYPE_ACCELERATION_STRUCTURE_SERIALIZATION_SIZE_KHR:
  case VK_QUERY_TYPE_ACCELERATION_STRUCTURE_SIZE_KHR:
  case VK_QUERY_TYPE_ACCELERATION_STRUCTURE_SERIALIZATION_BOTTOM_LEVEL_POINTERS_KHR:
    return true;
  default:
    return false;
  }
}

/// The value of property query \p Type for \p Ref; 0 for a structure that
/// does not hold a valid blob.
uint64_t queryProperty(const StructureRef &Ref, VkQueryType Type,
                       const MemoryView &Mem) {
  ArrayRef<uint8_t> Blob = Mem.structure(Ref);
  Expected<uint64_t> Value = [&]() -> Expected<uint64_t> {
    switch (Type) {
    case VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR:
      return rt::getCompactedSize(Blob);
    case VK_QUERY_TYPE_ACCELERATION_STRUCTURE_SERIALIZATION_SIZE_KHR:
      return getSerializedSize(Blob);
    case VK_QUERY_TYPE_ACCELERATION_STRUCTURE_SIZE_KHR:
      return rt::getUsedSize(Blob);
    case VK_QUERY_TYPE_ACCELERATION_STRUCTURE_SERIALIZATION_BOTTOM_LEVEL_POINTERS_KHR:
      return rt::getBottomLevelPointerCount(Blob);
    default:
      return invalid("unknown acceleration-structure query");
    }
  }();
  if (!Value) {
    consumeError(Value.takeError());
    return 0;
  }
  return *Value;
}

const uint8_t (&driverUUID(const Device &Dev)) [VK_UUID_SIZE] {
  return Dev.getPhysicalDevice().getInfo().Properties.pipelineCacheUUID;
}

//===----------------------------------------------------------------------===//
// Recorded device commands
//===----------------------------------------------------------------------===//

class BuildCommand final : public AccelerationStructureCommand {
public:
  explicit BuildCommand(std::vector<BuildSnapshot> Builds)
      : Builds(std::move(Builds)) {}
  Error execute(Device &Dev) const override {
    DeviceAddressRegistry::ReadScope Scope(Dev.getAddressRegistry());
    MemoryView Mem(Scope, /*Host=*/false);
    for (const BuildSnapshot &B : Builds)
      consumeError(runBuild(B, B.Ranges, Mem));
    return Error::success();
  }

private:
  std::vector<BuildSnapshot> Builds;
};

class CopyCommand final : public AccelerationStructureCommand {
public:
  enum class Kind { Structure, ToMemory, FromMemory };
  CopyCommand(Kind K, VkCopyAccelerationStructureModeKHR Mode, StructureRef Src,
              StructureRef Dst, uint64_t Address)
      : K(K), Mode(Mode), Src(Src), Dst(Dst), Address(Address) {}
  Error execute(Device &Dev) const override {
    DeviceAddressRegistry::ReadScope Scope(Dev.getAddressRegistry());
    MemoryView Mem(Scope, /*Host=*/false);
    switch (K) {
    case Kind::Structure:
      consumeError(runCopy(Mode, Src, Dst, Mem));
      break;
    case Kind::ToMemory:
      consumeError(runSerialize(Src, Address, driverUUID(Dev), Mem));
      break;
    case Kind::FromMemory:
      consumeError(runDeserialize(Address, Dst, driverUUID(Dev), Mem));
      break;
    }
    return Error::success();
  }

private:
  Kind K;
  VkCopyAccelerationStructureModeKHR Mode;
  StructureRef Src;
  StructureRef Dst;
  uint64_t Address;
};

class WritePropertiesCommand final : public AccelerationStructureCommand {
public:
  WritePropertiesCommand(std::vector<StructureRef> Structures, VkQueryType Type,
                         QueryPool *Pool, uint32_t FirstQuery)
      : Structures(std::move(Structures)), Type(Type), Pool(Pool),
        FirstQuery(FirstQuery) {}
  Error execute(Device &Dev) const override {
    DeviceAddressRegistry::ReadScope Scope(Dev.getAddressRegistry());
    MemoryView Mem(Scope, /*Host=*/false);
    for (size_t I = 0; I != Structures.size(); ++I)
      Pool->writeValue(FirstQuery + static_cast<uint32_t>(I),
                       queryProperty(Structures[I], Type, Mem));
    return Error::success();
  }

private:
  std::vector<StructureRef> Structures;
  VkQueryType Type;
  QueryPool *Pool;
  uint32_t FirstQuery;
};

//===----------------------------------------------------------------------===//
// Host commands
//===----------------------------------------------------------------------===//

/// Runs \p Work now, or hands it to \p Operation for a later join.
VkResult runHostCommand(VkDeferredOperationKHR Operation,
                        std::function<VkResult()> Work) {
  if (!Operation)
    return Work();
  if (!fromHandle<DeferredOperation>(Operation)->defer(std::move(Work)))
    return VK_ERROR_UNKNOWN;
  return VK_OPERATION_DEFERRED_KHR;
}

VkResult toResult(Error E) {
  if (!E)
    return VK_SUCCESS;
  consumeError(std::move(E));
  return VK_ERROR_UNKNOWN;
}

} // namespace

uint64_t AccelerationStructure::address() const {
  void *Data = Buf->data();
  return Data ? reinterpret_cast<uintptr_t>(Data) + Offset : 0;
}

bool feme::vulkan::isAccelerationStructureVertexFormat(VkFormat Format) {
  return mapVertexFormat(Format).has_value();
}

namespace feme::vulkan {

VKAPI_ATTR VkResult VKAPI_CALL vkCreateAccelerationStructureKHR(
    VkDevice device, const VkAccelerationStructureCreateInfoKHR *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkAccelerationStructureKHR *pAccelerationStructure) {
  // Capture/replay (`accelerationStructureCaptureReplay`), descriptor
  // buffers and motion blur are not supported.
  if (pCreateInfo->createFlags != 0)
    return VK_ERROR_INITIALIZATION_FAILED;
  switch (pCreateInfo->type) {
  case VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR:
  case VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR:
  case VK_ACCELERATION_STRUCTURE_TYPE_GENERIC_KHR:
    break;
  default:
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  Buffer *Buf = fromHandle<Buffer>(pCreateInfo->buffer);
  if (!Buf ||
      !(Buf->usage() &
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR) ||
      pCreateInfo->offset % AccelerationStructureOffsetAlignment != 0)
    return VK_ERROR_INITIALIZATION_FAILED;
  std::optional<uint64_t> End =
      checkedAddUnsigned(pCreateInfo->offset, pCreateInfo->size);
  if (!End || *End > Buf->size())
    return VK_ERROR_INITIALIZATION_FAILED;

  Allocator Alloc(pAllocator);
  auto *AS = Alloc.create<AccelerationStructure>(
      VK_SYSTEM_ALLOCATION_SCOPE_OBJECT, Buf, pCreateInfo->offset,
      pCreateInfo->size, pCreateInfo->type);
  if (!AS)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  fromHandle<Device>(device)
      ->getAddressRegistry()
      .registerAccelerationStructure(AS);
  *pAccelerationStructure = toHandle<VkAccelerationStructureKHR>(AS);
  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vkDestroyAccelerationStructureKHR(
    VkDevice device, VkAccelerationStructureKHR accelerationStructure,
    const VkAllocationCallbacks *pAllocator) {
  if (!accelerationStructure)
    return;
  auto *AS = fromHandle<AccelerationStructure>(accelerationStructure);
  fromHandle<Device>(device)
      ->getAddressRegistry()
      .unregisterAccelerationStructure(AS);
  Allocator(pAllocator).destroy(AS);
}

VKAPI_ATTR void VKAPI_CALL vkGetAccelerationStructureBuildSizesKHR(
    VkDevice, VkAccelerationStructureBuildTypeKHR,
    const VkAccelerationStructureBuildGeometryInfoKHR *pBuildInfo,
    const uint32_t *pMaxPrimitiveCounts,
    VkAccelerationStructureBuildSizesInfoKHR *pSizeInfo) {
  pSizeInfo->accelerationStructureSize = 0;
  pSizeInfo->updateScratchSize = 0;
  pSizeInfo->buildScratchSize = 0;
  BuildSnapshot S = snapshotBuild(*pBuildInfo);
  if (S.Malformed)
    return;
  Expected<rt::StructureKind> Kind = checkBuildShape(S.Type, S.Geometries);
  if (!Kind) {
    consumeError(Kind.takeError());
    return;
  }
  // Only counts matter for sizing; spans stay empty.
  std::vector<rt::GeometryDesc> Geometries;
  rt::BuildInputs Inputs;
  Inputs.Kind = *Kind;
  Inputs.Flags = translateBuildFlags(S.Flags);
  if (*Kind == rt::StructureKind::TopLevel) {
    Inputs.Instances.Count = pMaxPrimitiveCounts[0];
  } else {
    Geometries.resize(S.Geometries.size());
    for (size_t I = 0; I != S.Geometries.size(); ++I) {
      if (S.Geometries[I].Type == VK_GEOMETRY_TYPE_TRIANGLES_KHR) {
        Geometries[I].Type = rt::GeometryType::Triangles;
        Geometries[I].Triangles.TriangleCount = pMaxPrimitiveCounts[I];
      } else {
        Geometries[I].Type = rt::GeometryType::AABBs;
        Geometries[I].AABBs.Count = pMaxPrimitiveCounts[I];
      }
    }
    Inputs.Geometries = Geometries;
  }
  Expected<rt::PrebuildInfo> Info = rt::getPrebuildInfo(Inputs);
  if (!Info) {
    consumeError(Info.takeError());
    return;
  }
  pSizeInfo->accelerationStructureSize = Info->ResultDataMaxSize;
  pSizeInfo->buildScratchSize = Info->ScratchDataSize;
  pSizeInfo->updateScratchSize = Info->UpdateScratchDataSize;
}

VKAPI_ATTR void VKAPI_CALL vkCmdBuildAccelerationStructuresKHR(
    VkCommandBuffer commandBuffer, uint32_t infoCount,
    const VkAccelerationStructureBuildGeometryInfoKHR *pInfos,
    const VkAccelerationStructureBuildRangeInfoKHR *const *ppBuildRangeInfos) {
  std::vector<BuildSnapshot> Builds;
  Builds.reserve(infoCount);
  for (uint32_t I = 0; I != infoCount; ++I) {
    BuildSnapshot S = snapshotBuild(pInfos[I]);
    if (!S.Malformed)
      S.Ranges.assign(ppBuildRangeInfos[I],
                      ppBuildRangeInfos[I] + pInfos[I].geometryCount);
    Builds.push_back(std::move(S));
  }
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->recordAccelerationStructureCommand(
          std::make_shared<BuildCommand>(std::move(Builds)));
}

VKAPI_ATTR void VKAPI_CALL vkCmdBuildAccelerationStructuresIndirectKHR(
    VkCommandBuffer commandBuffer, uint32_t infoCount,
    const VkAccelerationStructureBuildGeometryInfoKHR *pInfos,
    const VkDeviceAddress *pIndirectDeviceAddresses,
    const uint32_t *pIndirectStrides,
    const uint32_t *const *ppMaxPrimitiveCounts) {
  std::vector<BuildSnapshot> Builds;
  Builds.reserve(infoCount);
  for (uint32_t I = 0; I != infoCount; ++I) {
    BuildSnapshot S = snapshotBuild(pInfos[I]);
    S.Indirect = true;
    S.IndirectAddress = pIndirectDeviceAddresses[I];
    S.IndirectStride = pIndirectStrides[I];
    if (!S.Malformed)
      S.MaxPrimitiveCounts.assign(ppMaxPrimitiveCounts[I],
                                  ppMaxPrimitiveCounts[I] +
                                      pInfos[I].geometryCount);
    Builds.push_back(std::move(S));
  }
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->recordAccelerationStructureCommand(
          std::make_shared<BuildCommand>(std::move(Builds)));
}

VKAPI_ATTR VkResult VKAPI_CALL vkBuildAccelerationStructuresKHR(
    VkDevice device, VkDeferredOperationKHR deferredOperation,
    uint32_t infoCount,
    const VkAccelerationStructureBuildGeometryInfoKHR *pInfos,
    const VkAccelerationStructureBuildRangeInfoKHR *const *ppBuildRangeInfos) {
  std::vector<BuildSnapshot> Builds;
  Builds.reserve(infoCount);
  for (uint32_t I = 0; I != infoCount; ++I) {
    BuildSnapshot S = snapshotBuild(pInfos[I]);
    if (S.Malformed)
      return VK_ERROR_UNKNOWN;
    S.Ranges.assign(ppBuildRangeInfos[I],
                    ppBuildRangeInfos[I] + pInfos[I].geometryCount);
    Builds.push_back(std::move(S));
  }
  Device *Dev = fromHandle<Device>(device);
  return runHostCommand(
      deferredOperation, [Dev, Builds = std::move(Builds)]() -> VkResult {
        DeviceAddressRegistry::ReadScope Scope(Dev->getAddressRegistry());
        MemoryView Mem(Scope, /*Host=*/true);
        VkResult Result = VK_SUCCESS;
        for (const BuildSnapshot &B : Builds)
          if (toResult(runBuild(B, B.Ranges, Mem)) != VK_SUCCESS)
            Result = VK_ERROR_UNKNOWN;
        return Result;
      });
}

VKAPI_ATTR void VKAPI_CALL vkCmdCopyAccelerationStructureKHR(
    VkCommandBuffer commandBuffer,
    const VkCopyAccelerationStructureInfoKHR *pInfo) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->recordAccelerationStructureCommand(std::make_shared<CopyCommand>(
          CopyCommand::Kind::Structure, pInfo->mode, refOf(pInfo->src),
          refOf(pInfo->dst), 0));
}

VKAPI_ATTR void VKAPI_CALL vkCmdCopyAccelerationStructureToMemoryKHR(
    VkCommandBuffer commandBuffer,
    const VkCopyAccelerationStructureToMemoryInfoKHR *pInfo) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->recordAccelerationStructureCommand(std::make_shared<CopyCommand>(
          CopyCommand::Kind::ToMemory, pInfo->mode, refOf(pInfo->src),
          StructureRef(), pInfo->dst.deviceAddress));
}

VKAPI_ATTR void VKAPI_CALL vkCmdCopyMemoryToAccelerationStructureKHR(
    VkCommandBuffer commandBuffer,
    const VkCopyMemoryToAccelerationStructureInfoKHR *pInfo) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->recordAccelerationStructureCommand(std::make_shared<CopyCommand>(
          CopyCommand::Kind::FromMemory, pInfo->mode, StructureRef(),
          refOf(pInfo->dst), pInfo->src.deviceAddress));
}

VKAPI_ATTR VkResult VKAPI_CALL vkCopyAccelerationStructureKHR(
    VkDevice device, VkDeferredOperationKHR deferredOperation,
    const VkCopyAccelerationStructureInfoKHR *pInfo) {
  Device *Dev = fromHandle<Device>(device);
  return runHostCommand(
      deferredOperation,
      [Dev, Mode = pInfo->mode, Src = refOf(pInfo->src),
       Dst = refOf(pInfo->dst)]() -> VkResult {
        DeviceAddressRegistry::ReadScope Scope(Dev->getAddressRegistry());
        return toResult(runCopy(Mode, Src, Dst, MemoryView(Scope, true)));
      });
}

VKAPI_ATTR VkResult VKAPI_CALL vkCopyAccelerationStructureToMemoryKHR(
    VkDevice device, VkDeferredOperationKHR deferredOperation,
    const VkCopyAccelerationStructureToMemoryInfoKHR *pInfo) {
  if (pInfo->mode != VK_COPY_ACCELERATION_STRUCTURE_MODE_SERIALIZE_KHR)
    return VK_ERROR_UNKNOWN;
  Device *Dev = fromHandle<Device>(device);
  return runHostCommand(
      deferredOperation,
      [Dev, Src = refOf(pInfo->src),
       Dst = pInfo->dst.deviceAddress]() -> VkResult {
        DeviceAddressRegistry::ReadScope Scope(Dev->getAddressRegistry());
        return toResult(
            runSerialize(Src, Dst, driverUUID(*Dev), MemoryView(Scope, true)));
      });
}

VKAPI_ATTR VkResult VKAPI_CALL vkCopyMemoryToAccelerationStructureKHR(
    VkDevice device, VkDeferredOperationKHR deferredOperation,
    const VkCopyMemoryToAccelerationStructureInfoKHR *pInfo) {
  if (pInfo->mode != VK_COPY_ACCELERATION_STRUCTURE_MODE_DESERIALIZE_KHR)
    return VK_ERROR_UNKNOWN;
  Device *Dev = fromHandle<Device>(device);
  return runHostCommand(
      deferredOperation,
      [Dev, Src = pInfo->src.deviceAddress,
       Dst = refOf(pInfo->dst)]() -> VkResult {
        DeviceAddressRegistry::ReadScope Scope(Dev->getAddressRegistry());
        return toResult(runDeserialize(Src, Dst, driverUUID(*Dev),
                                       MemoryView(Scope, true)));
      });
}

VKAPI_ATTR void VKAPI_CALL vkCmdWriteAccelerationStructuresPropertiesKHR(
    VkCommandBuffer commandBuffer, uint32_t accelerationStructureCount,
    const VkAccelerationStructureKHR *pAccelerationStructures,
    VkQueryType queryType, VkQueryPool queryPool, uint32_t firstQuery) {
  std::vector<StructureRef> Structures;
  for (uint32_t I = 0; I != accelerationStructureCount; ++I)
    Structures.push_back(refOf(pAccelerationStructures[I]));
  QueryPool *Pool = fromHandle<QueryPool>(queryPool);
  if (Pool->queryType() != queryType ||
      !isAccelerationStructureQueryType(queryType))
    return;
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->recordAccelerationStructureCommand(
          std::make_shared<WritePropertiesCommand>(std::move(Structures),
                                                   queryType, Pool, firstQuery),
          Pool);
}

VKAPI_ATTR VkResult VKAPI_CALL vkWriteAccelerationStructuresPropertiesKHR(
    VkDevice device, uint32_t accelerationStructureCount,
    const VkAccelerationStructureKHR *pAccelerationStructures,
    VkQueryType queryType, size_t dataSize, void *pData, size_t stride) {
  if (!isAccelerationStructureQueryType(queryType) ||
      stride % sizeof(VkDeviceSize) != 0)
    return VK_ERROR_UNKNOWN;
  if (accelerationStructureCount != 0) {
    std::optional<uint64_t> Last =
        checkedMulUnsigned<uint64_t>(accelerationStructureCount - 1, stride);
    if (!Last || !checkedAddUnsigned<uint64_t>(*Last, sizeof(VkDeviceSize)) ||
        *Last + sizeof(VkDeviceSize) > dataSize)
      return VK_ERROR_UNKNOWN;
  }
  DeviceAddressRegistry::ReadScope Scope(
      fromHandle<Device>(device)->getAddressRegistry());
  MemoryView Mem(Scope, /*Host=*/true);
  for (uint32_t I = 0; I != accelerationStructureCount; ++I) {
    VkDeviceSize Value =
        queryProperty(refOf(pAccelerationStructures[I]), queryType, Mem);
    std::memcpy(static_cast<uint8_t *>(pData) + size_t(I) * stride, &Value,
                sizeof(Value));
  }
  return VK_SUCCESS;
}

VKAPI_ATTR VkDeviceAddress VKAPI_CALL
vkGetAccelerationStructureDeviceAddressKHR(
    VkDevice, const VkAccelerationStructureDeviceAddressInfoKHR *pInfo) {
  return fromHandle<AccelerationStructure>(pInfo->accelerationStructure)
      ->address();
}

VKAPI_ATTR void VKAPI_CALL vkGetDeviceAccelerationStructureCompatibilityKHR(
    VkDevice device, const VkAccelerationStructureVersionInfoKHR *pVersionInfo,
    VkAccelerationStructureCompatibilityKHR *pCompatibility) {
  *pCompatibility =
      isCompatibleVersion(pVersionInfo->pVersionData,
                          driverUUID(*fromHandle<Device>(device)))
          ? VK_ACCELERATION_STRUCTURE_COMPATIBILITY_COMPATIBLE_KHR
          : VK_ACCELERATION_STRUCTURE_COMPATIBILITY_INCOMPATIBLE_KHR;
}

} // namespace feme::vulkan
