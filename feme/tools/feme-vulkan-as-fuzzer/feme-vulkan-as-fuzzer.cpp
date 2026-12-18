//===- feme-vulkan-as-fuzzer.cpp - Fuzzer for AS build inputs -------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Fuzzes the ICD's acceleration-structure commands (roadmap J4; see "Device
// addresses" and "Acceleration structures" in feme/docs/FeMeVulkanDesign.md)
// through the real entry points and a real queue submit. Everything a device
// build or copy reads is application-controlled: the build parameters
// (formats, strides, counts, offsets, flags), the device addresses of every
// input (which may point anywhere), the bytes behind them, TLAS instance
// references, indirect build ranges and serialized data. None of it may make
// the ICD read or write outside a live, addressable buffer.
//
// Input layout: a 64-byte parameter header followed by a payload copied to
// the start of a 64 KiB addressable data buffer. Header byte 0 selects the
// mode: 0 triangle BLAS, 1 AABB BLAS, 2 TLAS over a fixed valid BLAS, 3
// deserialize. After each command the destination is checked: if its
// header validates, traversal, every property query and a serialize /
// deserialize round trip must run cleanly and report consistent sizes.
//
//===----------------------------------------------------------------------===//

#define VK_NO_PROTOTYPES
#include "AccelerationStructure.h"
#include "DeviceAddress.h"
#include "EntryPoints.h"
#include "Icd.h"
#include "Objects.h"

#include "feme/RayTracing/AccelerationStructure.h"
#include "feme/RayTracing/Traversal.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/Support/ErrorHandling.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace feme::vulkan;
namespace rt = feme::raytracing;

namespace {

constexpr VkDeviceSize BufferSize = 64 * 1024;
constexpr size_t HeaderSize = 64;

struct BufferAlloc {
  VkBuffer Buf = VK_NULL_HANDLE;
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  uint8_t *Data = nullptr;
  VkDeviceAddress Address = 0;
};

class Cursor {
public:
  explicit Cursor(llvm::ArrayRef<uint8_t> Bytes) : Bytes(Bytes) {}
  template <typename T> T read() {
    T Value{};
    size_t N = std::min(sizeof(T), Bytes.size());
    std::memcpy(&Value, Bytes.data(), N);
    Bytes = Bytes.drop_front(N);
    return Value;
  }

private:
  llvm::ArrayRef<uint8_t> Bytes;
};

struct Context {
  VkInstance Instance = VK_NULL_HANDLE;
  VkPhysicalDevice Physical = VK_NULL_HANDLE;
  VkDevice Device = VK_NULL_HANDLE;
  VkQueue Queue = VK_NULL_HANDLE;
  VkCommandPool Pool = VK_NULL_HANDLE;
  BufferAlloc Data, BlasStorage, OutStorage, SerialStorage, RoundStorage;
  VkAccelerationStructureKHR Blas = VK_NULL_HANDLE;
  VkAccelerationStructureKHR Out = VK_NULL_HANDLE;
  VkAccelerationStructureKHR Round = VK_NULL_HANDLE;
  size_t InitialRanges = 0;

  void check(bool Condition, const char *What) {
    if (!Condition)
      llvm::report_fatal_error(llvm::Twine("feme-vulkan-as-fuzzer: ") + What);
  }

  BufferAlloc createBuffer(VkBufferUsageFlags Usage) {
    BufferAlloc B;
    VkBufferCreateInfo Info{};
    Info.size = BufferSize;
    Info.usage = Usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    check(vkCreateBuffer(Device, &Info, nullptr, &B.Buf) == VK_SUCCESS,
          "vkCreateBuffer");
    VkMemoryAllocateInfo Alloc{};
    Alloc.allocationSize = BufferSize;
    check(vkAllocateMemory(Device, &Alloc, nullptr, &B.Memory) == VK_SUCCESS,
          "vkAllocateMemory");
    check(vkBindBufferMemory(Device, B.Buf, B.Memory, 0) == VK_SUCCESS,
          "vkBindBufferMemory");
    void *Mapped = nullptr;
    check(vkMapMemory(Device, B.Memory, 0, VK_WHOLE_SIZE, 0, &Mapped) ==
              VK_SUCCESS,
          "vkMapMemory");
    B.Data = static_cast<uint8_t *>(Mapped);
    VkBufferDeviceAddressInfo AddrInfo{};
    AddrInfo.buffer = B.Buf;
    B.Address = vkGetBufferDeviceAddress(Device, &AddrInfo);
    return B;
  }

  VkAccelerationStructureKHR createStructure(const BufferAlloc &B,
                                             VkAccelerationStructureTypeKHR T) {
    VkAccelerationStructureCreateInfoKHR Info{};
    Info.buffer = B.Buf;
    Info.size = BufferSize;
    Info.type = T;
    VkAccelerationStructureKHR AS = VK_NULL_HANDLE;
    check(vkCreateAccelerationStructureKHR(Device, &Info, nullptr, &AS) ==
              VK_SUCCESS,
          "vkCreateAccelerationStructureKHR");
    return AS;
  }

  template <typename Fn> void submit(Fn Record) {
    VkCommandBufferAllocateInfo Alloc{};
    Alloc.commandPool = Pool;
    Alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    Alloc.commandBufferCount = 1;
    VkCommandBuffer Cmd = VK_NULL_HANDLE;
    check(vkAllocateCommandBuffers(Device, &Alloc, &Cmd) == VK_SUCCESS,
          "vkAllocateCommandBuffers");
    VkCommandBufferBeginInfo Begin{};
    vkBeginCommandBuffer(Cmd, &Begin);
    Record(Cmd);
    vkEndCommandBuffer(Cmd);
    VkSubmitInfo Submit{};
    Submit.commandBufferCount = 1;
    Submit.pCommandBuffers = &Cmd;
    check(vkQueueSubmit(Queue, 1, &Submit, VK_NULL_HANDLE) == VK_SUCCESS,
          "vkQueueSubmit");
    vkQueueWaitIdle(Queue);
    vkFreeCommandBuffers(Device, Pool, 1, &Cmd);
  }

  VkDeviceAddress addressOf(VkAccelerationStructureKHR AS) {
    VkAccelerationStructureDeviceAddressInfoKHR Info{};
    Info.accelerationStructure = AS;
    return vkGetAccelerationStructureDeviceAddressKHR(Device, &Info);
  }

  void init() {
#ifdef _WIN32
    _putenv_s("FEME_VULKAN_EXPERIMENTAL_RAY_TRACING", "1");
#else
    setenv("FEME_VULKAN_EXPERIMENTAL_RAY_TRACING", "1", 1);
#endif
    VkInstanceCreateInfo InstInfo{};
    check(vkCreateInstance(&InstInfo, nullptr, &Instance) == VK_SUCCESS,
          "vkCreateInstance");
    uint32_t Count = 1;
    vkEnumeratePhysicalDevices(Instance, &Count, &Physical);
    float Priority = 1.0f;
    VkDeviceQueueCreateInfo QueueInfo{};
    QueueInfo.queueCount = 1;
    QueueInfo.pQueuePriorities = &Priority;
    const char *Extensions[] = {VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME,
                                VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME};
    VkPhysicalDeviceAccelerationStructureFeaturesKHR ASFeatures{};
    ASFeatures.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
    ASFeatures.accelerationStructure = VK_TRUE;
    ASFeatures.accelerationStructureHostCommands = VK_TRUE;
    ASFeatures.accelerationStructureIndirectBuild = VK_TRUE;
    VkDeviceCreateInfo DevInfo{};
    DevInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    DevInfo.pNext = &ASFeatures;
    DevInfo.queueCreateInfoCount = 1;
    DevInfo.pQueueCreateInfos = &QueueInfo;
    DevInfo.enabledExtensionCount = 2;
    DevInfo.ppEnabledExtensionNames = Extensions;
    check(vkCreateDevice(Physical, &DevInfo, nullptr, &Device) == VK_SUCCESS,
          "vkCreateDevice");
    vkGetDeviceQueue(Device, 0, 0, &Queue);
    VkCommandPoolCreateInfo PoolInfo{};
    check(vkCreateCommandPool(Device, &PoolInfo, nullptr, &Pool) == VK_SUCCESS,
          "vkCreateCommandPool");

    constexpr VkBufferUsageFlags Storage =
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR;
    Data = createBuffer(0);
    BlasStorage = createBuffer(Storage);
    OutStorage = createBuffer(Storage);
    SerialStorage = createBuffer(0);
    RoundStorage = createBuffer(Storage);
    Blas = createStructure(BlasStorage,
                           VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR);
    Out =
        createStructure(OutStorage, VK_ACCELERATION_STRUCTURE_TYPE_GENERIC_KHR);
    Round = createStructure(RoundStorage,
                            VK_ACCELERATION_STRUCTURE_TYPE_GENERIC_KHR);

    // The fixed BLAS TLAS instances may reference: one unit triangle.
    const float Vertices[9] = {0, 0, 1, 1, 0, 1, 0, 1, 1};
    std::memcpy(Data.Data, Vertices, sizeof(Vertices));
    VkAccelerationStructureGeometryKHR G{};
    G.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    G.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
    G.geometry.triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
    G.geometry.triangles.vertexData.deviceAddress = Data.Address;
    G.geometry.triangles.vertexStride = 12;
    G.geometry.triangles.maxVertex = 2;
    G.geometry.triangles.indexType = VK_INDEX_TYPE_NONE_KHR;
    VkAccelerationStructureBuildGeometryInfoKHR Info{};
    Info.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    Info.flags = VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
    Info.dstAccelerationStructure = Blas;
    Info.geometryCount = 1;
    Info.pGeometries = &G;
    VkAccelerationStructureBuildRangeInfoKHR Range{};
    Range.primitiveCount = 1;
    const VkAccelerationStructureBuildRangeInfoKHR *Ranges = &Range;
    submit([&](VkCommandBuffer Cmd) {
      vkCmdBuildAccelerationStructuresKHR(Cmd, 1, &Info, &Ranges);
    });
    llvm::Expected<rt::BlobHeader> Header =
        rt::validateBlob(bytes(Blas), rt::ValidationLevel::Full);
    if (!Header)
      llvm::consumeError(Header.takeError());
    check(static_cast<bool>(Header), "fixed BLAS build");
    InitialRanges = fromHandle<feme::vulkan::Device>(Device)
                        ->getAddressRegistry()
                        .rangeCount();
  }

  llvm::ArrayRef<uint8_t> bytes(VkAccelerationStructureKHR AS) {
    const auto *Obj = fromHandle<AccelerationStructure>(AS);
    return llvm::ArrayRef<uint8_t>(
        reinterpret_cast<const uint8_t *>(Obj->address()), Obj->size());
  }

  /// An input address: relative to the data buffer, or (high bit of the
  /// selector) a raw value from the input.
  VkDeviceAddress address(Cursor &C) {
    uint8_t Selector = C.read<uint8_t>();
    uint32_t Offset = C.read<uint32_t>();
    switch (Selector % 4) {
    case 0:
      return Data.Address + (Offset % BufferSize);
    case 1:
      return Data.Address + Offset; // may run past the end
    case 2:
      return Data.Address - (Offset % 4096);
    default:
      return (uint64_t(Offset) << 32) | C.read<uint32_t>();
    }
  }

  void buildBottom(Cursor &C, bool Triangles, uint8_t Control) {
    static constexpr VkFormat Formats[] = {VK_FORMAT_R32G32B32_SFLOAT,
                                           VK_FORMAT_R32G32_SFLOAT,
                                           VK_FORMAT_R16G16_SFLOAT,
                                           VK_FORMAT_R16G16B16A16_SFLOAT,
                                           VK_FORMAT_R16G16_SNORM,
                                           VK_FORMAT_R16G16B16A16_SNORM,
                                           VK_FORMAT_R16G16B16A16_UNORM,
                                           VK_FORMAT_R16G16_UNORM,
                                           VK_FORMAT_A2B10G10R10_UNORM_PACK32,
                                           VK_FORMAT_R8G8B8A8_UNORM,
                                           VK_FORMAT_R8G8_UNORM,
                                           VK_FORMAT_R8G8B8A8_SNORM,
                                           VK_FORMAT_R8G8_SNORM,
                                           VK_FORMAT_R32_SFLOAT};
    static constexpr VkIndexType IndexTypes[] = {
        VK_INDEX_TYPE_NONE_KHR, VK_INDEX_TYPE_UINT16, VK_INDEX_TYPE_UINT32,
        VK_INDEX_TYPE_UINT8_KHR};
    uint32_t GeometryCount = 1 + C.read<uint8_t>() % 3;
    VkAccelerationStructureGeometryKHR Geometries[3]{};
    VkAccelerationStructureBuildRangeInfoKHR Ranges[3]{};
    uint32_t MaxCounts[3]{};
    for (uint32_t I = 0; I != GeometryCount; ++I) {
      VkAccelerationStructureGeometryKHR &G = Geometries[I];
      G.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
      G.flags = C.read<uint8_t>();
      if (Triangles) {
        G.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
        auto &T = G.geometry.triangles;
        T.vertexFormat = Formats[C.read<uint8_t>() % std::size(Formats)];
        T.vertexData.deviceAddress = address(C);
        T.vertexStride = C.read<uint16_t>();
        T.maxVertex = C.read<uint16_t>();
        T.indexType = IndexTypes[C.read<uint8_t>() % std::size(IndexTypes)];
        T.indexData.deviceAddress = address(C);
        if (C.read<uint8_t>() & 1)
          T.transformData.deviceAddress = address(C);
        Ranges[I].firstVertex = C.read<uint16_t>();
        Ranges[I].transformOffset = C.read<uint16_t>();
      } else {
        G.geometryType = VK_GEOMETRY_TYPE_AABBS_KHR;
        G.geometry.aabbs.data.deviceAddress = address(C);
        G.geometry.aabbs.stride = C.read<uint16_t>();
      }
      Ranges[I].primitiveCount = C.read<uint16_t>() % 2048;
      Ranges[I].primitiveOffset = C.read<uint16_t>();
      MaxCounts[I] = Ranges[I].primitiveCount + C.read<uint8_t>() % 2;
    }
    VkAccelerationStructureBuildGeometryInfoKHR Info{};
    Info.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    Info.flags = C.read<uint16_t>();
    Info.mode = (Control & 2) ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR
                              : VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    Info.srcAccelerationStructure = Blas;
    Info.dstAccelerationStructure = Out;
    Info.geometryCount = GeometryCount;
    Info.pGeometries = Geometries;
    if (Control & 4) {
      // Indirect: the ranges live in the data buffer (or anywhere).
      VkDeviceAddress IndirectAddress = address(C);
      uint32_t Stride = C.read<uint16_t>();
      const uint32_t *Max = MaxCounts;
      submit([&](VkCommandBuffer Cmd) {
        vkCmdBuildAccelerationStructuresIndirectKHR(
            Cmd, 1, &Info, &IndirectAddress, &Stride, &Max);
      });
      return;
    }
    const VkAccelerationStructureBuildRangeInfoKHR *RangePtr = Ranges;
    submit([&](VkCommandBuffer Cmd) {
      vkCmdBuildAccelerationStructuresKHR(Cmd, 1, &Info, &RangePtr);
    });
  }

  void buildTop(Cursor &C, uint8_t Control) {
    // Patch instance references in the payload so some name the fixed BLAS
    // exactly, some are near misses, and the rest stay arbitrary.
    uint32_t Count = C.read<uint16_t>() % 512;
    uint32_t Offset = (C.read<uint16_t>() % 256) * 16;
    bool ArrayOfPointers = Control & 8;
    uint64_t BlasAddress = addressOf(Blas);
    for (uint32_t I = 0; I != Count; ++I) {
      uint8_t Patch = C.read<uint8_t>();
      uint64_t InstanceOffset = Offset + uint64_t(I) * 64;
      if (InstanceOffset + 64 > BufferSize)
        break;
      uint64_t Reference = BlasAddress;
      if (Patch % 4 == 1)
        Reference += C.read<uint8_t>();
      if (Patch % 4 < 2)
        std::memcpy(Data.Data + InstanceOffset + 56, &Reference, 8);
    }
    if (ArrayOfPointers) {
      // Pointer array after the instances, pointing at them (or garbage).
      uint64_t PointerBase = Offset + uint64_t(Count) * 64;
      for (uint32_t I = 0; I != Count && PointerBase + I * 8 + 8 <= BufferSize;
           ++I) {
        uint64_t Pointer = Data.Address + Offset + uint64_t(I) * 64;
        if (C.read<uint8_t>() & 1)
          std::memcpy(Data.Data + PointerBase + I * 8, &Pointer, 8);
      }
      Offset = static_cast<uint32_t>(
          std::min<uint64_t>(PointerBase, BufferSize - 8));
    }
    VkAccelerationStructureGeometryKHR G{};
    G.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    G.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    G.geometry.instances.arrayOfPointers = ArrayOfPointers;
    G.geometry.instances.data.deviceAddress =
        (Control & 16) ? address(C) : Data.Address;
    VkAccelerationStructureBuildGeometryInfoKHR Info{};
    Info.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    Info.flags = C.read<uint16_t>();
    Info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    Info.dstAccelerationStructure = Out;
    Info.geometryCount = 1;
    Info.pGeometries = &G;
    VkAccelerationStructureBuildRangeInfoKHR Range{};
    Range.primitiveCount = Count;
    Range.primitiveOffset = Offset;
    const VkAccelerationStructureBuildRangeInfoKHR *RangePtr = &Range;
    submit([&](VkCommandBuffer Cmd) {
      vkCmdBuildAccelerationStructuresKHR(Cmd, 1, &Info, &RangePtr);
    });
  }

  void deserialize(Cursor &C, uint8_t Control) {
    if (Control & 8) {
      // Start from a real serialization of the fixed BLAS and let the
      // payload flip bits in it.
      std::vector<uint8_t> Mask(Data.Data, Data.Data + 4096);
      VkCopyAccelerationStructureToMemoryInfoKHR To{};
      To.src = Blas;
      To.dst.hostAddress = Data.Data;
      To.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_SERIALIZE_KHR;
      check(vkCopyAccelerationStructureToMemoryKHR(Device, VK_NULL_HANDLE,
                                                   &To) == VK_SUCCESS,
            "serialize the fixed BLAS");
      for (size_t I = 0; I != Mask.size(); ++I)
        Data.Data[I] ^= Mask[I];
    }
    if (Control & 2) {
      // Make the header compatible so the payload reaches the engine.
      VkPhysicalDeviceIDProperties ID{};
      ID.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
      VkPhysicalDeviceProperties2 Props{};
      Props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
      Props.pNext = &ID;
      vkGetPhysicalDeviceProperties2(Physical, &Props);
      std::memcpy(Data.Data, ID.driverUUID, VK_UUID_SIZE);
      uint8_t Compat[VK_UUID_SIZE];
      getAccelerationStructureCompatibilityUUID(Compat);
      std::memcpy(Data.Data + VK_UUID_SIZE, Compat, VK_UUID_SIZE);
    }
    VkCopyMemoryToAccelerationStructureInfoKHR Info{};
    Info.src.deviceAddress = (Control & 4) ? address(C) : Data.Address;
    Info.dst = Out;
    Info.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_DESERIALIZE_KHR;
    submit([&](VkCommandBuffer Cmd) {
      vkCmdCopyMemoryToAccelerationStructureKHR(Cmd, &Info);
    });
  }

  uint64_t query(VkAccelerationStructureKHR AS, VkQueryType Type) {
    VkDeviceSize Value = 0;
    check(vkWriteAccelerationStructuresPropertiesKHR(
              Device, 1, &AS, Type, sizeof(Value), &Value, sizeof(Value)) ==
              VK_SUCCESS,
          "vkWriteAccelerationStructuresPropertiesKHR");
    return Value;
  }

  /// Whatever the command did, the destination must be safe to consume.
  void checkResult() {
    llvm::ArrayRef<uint8_t> Bytes = bytes(Out);
    llvm::Expected<rt::BlobHeader> Header =
        rt::validateBlob(Bytes, rt::ValidationLevel::Header);
    if (!Header) {
      llvm::consumeError(Header.takeError());
      // An invalid structure reports zero for every query.
      check(query(Out, VK_QUERY_TYPE_ACCELERATION_STRUCTURE_SIZE_KHR) == 0,
            "invalid structure reports a size");
      return;
    }
    llvm::Expected<rt::BlobHeader> Full =
        rt::validateBlob(Bytes, rt::ValidationLevel::Full);
    if (!Full)
      llvm::consumeError(Full.takeError());
    check(static_cast<bool>(Full), "command left a partially valid structure");
    uint64_t Used = query(Out, VK_QUERY_TYPE_ACCELERATION_STRUCTURE_SIZE_KHR);
    uint64_t Compacted =
        query(Out, VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR);
    uint64_t Serialized =
        query(Out, VK_QUERY_TYPE_ACCELERATION_STRUCTURE_SERIALIZATION_SIZE_KHR);
    query(
        Out,
        VK_QUERY_TYPE_ACCELERATION_STRUCTURE_SERIALIZATION_BOTTOM_LEVEL_POINTERS_KHR);
    check(Used <= BufferSize && Compacted <= BufferSize,
          "structure larger than its storage");

    {
      DeviceAddressRegistry::ReadScope Scope(
          fromHandle<feme::vulkan::Device>(Device)->getAddressRegistry());
      RegistryAddressResolver Resolver(Scope);
      for (float X : {0.25f, 0.5f, 3.0f}) {
        rt::Ray R;
        R.Origin = {X, 0.25f, -10.0f};
        R.Direction = {0.0f, 0.0f, 1.0f};
        R.TMin = 0.0f;
        R.TMax = 1000.0f;
        rt::RayQuery Q;
        Q.initialize(Bytes, &Resolver, rt::RayFlagNone, 0xFF, R);
        for (unsigned Steps = 0; Steps != 4096 && Q.proceed(); ++Steps) {
          if (Q.getCandidateType() == rt::CandidateType::ProceduralPrimitive)
            Q.commitProceduralPrimitiveHit(1.0f);
          else
            Q.commitNonOpaqueTriangleHit();
        }
      }
    }

    // Round trip: serialize on the device, deserialize, and compare used
    // sizes.
    if (Serialized == 0 || Serialized > BufferSize)
      return;
    VkCopyAccelerationStructureToMemoryInfoKHR To{};
    To.src = Out;
    To.dst.deviceAddress = SerialStorage.Address;
    To.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_SERIALIZE_KHR;
    VkCopyMemoryToAccelerationStructureInfoKHR From{};
    From.src.deviceAddress = SerialStorage.Address;
    From.dst = Round;
    From.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_DESERIALIZE_KHR;
    submit([&](VkCommandBuffer Cmd) {
      vkCmdCopyAccelerationStructureToMemoryKHR(Cmd, &To);
      vkCmdCopyMemoryToAccelerationStructureKHR(Cmd, &From);
    });
    uint64_t SerialHeader[3];
    std::memcpy(SerialHeader, SerialStorage.Data + 2 * VK_UUID_SIZE,
                sizeof(SerialHeader));
    check(SerialHeader[0] == Serialized, "serialized size mismatch");
    check(query(Round, VK_QUERY_TYPE_ACCELERATION_STRUCTURE_SIZE_KHR) == Used,
          "round trip changed the used size");
  }

  void run(llvm::ArrayRef<uint8_t> Input) {
    llvm::ArrayRef<uint8_t> Header = Input.take_front(HeaderSize);
    llvm::ArrayRef<uint8_t> Payload = Input.drop_front(Header.size());
    std::memset(Data.Data, 0, BufferSize);
    std::memcpy(Data.Data, Payload.data(),
                std::min<size_t>(Payload.size(), BufferSize));
    std::memset(OutStorage.Data, 0xA5, 256);
    Cursor C(Header);
    uint8_t Mode = C.read<uint8_t>();
    uint8_t Control = C.read<uint8_t>();
    switch (Mode % 4) {
    case 0:
      buildBottom(C, /*Triangles=*/true, Control);
      break;
    case 1:
      buildBottom(C, /*Triangles=*/false, Control);
      break;
    case 2:
      buildTop(C, Control);
      break;
    default:
      deserialize(C, Control);
      break;
    }
    checkResult();
    check(fromHandle<feme::vulkan::Device>(Device)
                  ->getAddressRegistry()
                  .rangeCount() == InitialRanges,
          "registry changed");
  }
};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *Data, size_t Size) {
  static Context *Ctx = [] {
    auto *C = new Context;
    C->init();
    return C;
  }();
  Ctx->run(llvm::ArrayRef<uint8_t>(Data, Size));
  return 0;
}
