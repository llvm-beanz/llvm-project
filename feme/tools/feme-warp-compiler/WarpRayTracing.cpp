//===- WarpRayTracing.cpp - Owned acceleration structure bridge -----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "../../utils/windows-adapter-bootstrap/WarpRayTracingABI.h"
#include "WarpRayResolver.h"
#include "feme/RayTracing/AccelerationStructure.h"
#include "feme/RayTracing/BuildInput.h"
#include "feme/RayTracing/Builder.h"
#include "feme/RayTracing/OpacityMicromap.h"
#include "feme/RayTracing/Traversal.h"

#include "llvm/Support/Error.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace feme::raytracing;
using feme::warp::BridgeResolver;

namespace {

constexpr std::int32_t Ok = 0;
constexpr std::int32_t InvalidArgument = static_cast<std::int32_t>(0x80070057);
constexpr std::int32_t OutOfMemory = static_cast<std::int32_t>(0x8007000E);

// D3D tools-visualization layout.
constexpr std::uint64_t VisualizationHeaderSize = 8;
constexpr std::uint64_t VisualizationGeometrySize = 56;
constexpr std::uint64_t VisualizationTriangleSize = 36;
constexpr std::uint64_t VisualizationAABBSize = 24;
// An OMM-linked geometry's TRIANGLES_DESC and OMM_LINKAGE_DESC, then one
// R32_UINT OMM index per triangle.
constexpr std::uint64_t VisualizationTrianglesDescSize = 48;
constexpr std::uint64_t VisualizationOmmLinkageSize =
    VisualizationTrianglesDescSize + 32;
constexpr std::uint64_t VisualizationOmmIndexSize = 4;
// An OMM array: OPACITY_MICROMAP_ARRAY_DESC, histogram entries, descriptors
// and the OMM bits.
constexpr std::uint64_t VisualizationOmmArrayDescSize = 40;
constexpr std::uint64_t VisualizationHistogramEntrySize = 12;
constexpr std::uint32_t DXGIFormatR32G32B32Float = 6;
constexpr std::uint32_t DXGIFormatR32Uint = 42;
constexpr std::uint32_t D3DGeometryOmmTriangles = 2;
constexpr std::uint32_t D3DTypeOmmArray = 2;
constexpr std::uint32_t BlobKindOmmArray = 3;

// OMM counts by format (0 marks an invalid entry) and subdivision level.
using OmmHistogramCounts =
    std::array<std::array<uint64_t, MaxOmmSubdivisionLevel + 1>, 3>;

std::int32_t consume(llvm::Error E) {
  if (!E)
    return Ok;
  std::fprintf(stderr, "FeMe WARP acceleration structure refused: %s\n",
               llvm::toString(std::move(E)).c_str());
  return InvalidArgument;
}

template <typename T> std::int32_t take(llvm::Expected<T> Value, T &Out) {
  if (!Value)
    return consume(Value.takeError());
  Out = *Value;
  return Ok;
}

llvm::ArrayRef<uint8_t> span(const std::uint8_t *Data, std::uint64_t Size) {
  return Data ? llvm::ArrayRef<uint8_t>(Data, static_cast<size_t>(Size))
              : llvm::ArrayRef<uint8_t>();
}

std::int32_t translateOmmArray(const FeMeWarpRTBuildInputs *Inputs,
                               OmmArrayInputs &Out) {
  if (!Inputs || Inputs->Kind != BlobKindOmmArray ||
      (Inputs->OmmHistogramCount && !Inputs->OmmHistogram))
    return InvalidArgument;
  static_assert(sizeof(FeMeWarpRTOmmHistogramEntry) ==
                sizeof(OmmHistogramEntry));
  Out.Histogram = llvm::ArrayRef<OmmHistogramEntry>(
      reinterpret_cast<const OmmHistogramEntry *>(Inputs->OmmHistogram),
      Inputs->OmmHistogramCount);
  Out.InputData = span(Inputs->OmmInputData, Inputs->OmmInputDataSize);
  Out.Descs = span(Inputs->OmmDescs, Inputs->OmmDescsSize);
  Out.DescStride = Inputs->OmmDescStride;
  return consume(validateOmmArrayInputs(Out));
}

std::int32_t translate(const FeMeWarpRTBuildInputs *Inputs,
                       std::vector<GeometryDesc> &Geometries,
                       BuildInputs &Out) {
  if (!Inputs || (Inputs->Kind != 1 && Inputs->Kind != 2))
    return InvalidArgument;
  Out.Kind = static_cast<StructureKind>(Inputs->Kind);
  Out.Flags = Inputs->Flags;
  if (Out.Kind == StructureKind::BottomLevel) {
    if (Inputs->GeometryCount && !Inputs->Geometries)
      return InvalidArgument;
    if (Inputs->GeometryCount > MaxGeometryCount)
      return InvalidArgument;
    Geometries.resize(Inputs->GeometryCount);
    for (std::uint32_t I = 0; I < Inputs->GeometryCount; ++I) {
      const auto &In = Inputs->Geometries[I];
      auto &G = Geometries[I];
      if (In.Type > 1 || In.VertexFormat >= VertexFormatCount ||
          In.IndexFormat > 2 || In.OmmIndexFormat > 3 ||
          (In.HasOmm && In.Type != 0))
        return InvalidArgument;
      G.Type = static_cast<GeometryType>(In.Type);
      G.Flags = In.Flags;
      if (G.Type == GeometryType::Triangles) {
        G.Triangles.VertexData = span(In.Data, In.DataSize);
        G.Triangles.VertexStride = In.Stride;
        G.Triangles.VertexCount = In.Count;
        G.Triangles.Format = static_cast<VertexFormat>(In.VertexFormat);
        G.Triangles.IndexData = span(In.IndexData, In.IndexDataSize);
        G.Triangles.Indices = static_cast<IndexFormat>(In.IndexFormat);
        G.Triangles.TriangleCount = In.TriangleCount;
        G.Triangles.HasTransform = In.HasTransform != 0;
        std::copy(std::begin(In.Transform), std::end(In.Transform),
                  G.Triangles.Transform.begin());
        G.Omm.Enabled = In.HasOmm != 0;
        G.Omm.ArrayAddress = In.OmmArrayAddress;
        G.Omm.IndexData = span(In.OmmIndexData, In.OmmIndexDataSize);
        G.Omm.IndexStride = In.OmmIndexStride;
        G.Omm.IndexFormat = static_cast<OmmIndexFormat>(In.OmmIndexFormat);
        G.Omm.BaseLocation = In.OmmBaseLocation;
      } else {
        G.AABBs.Data = span(In.Data, In.DataSize);
        G.AABBs.Stride = In.Stride;
        G.AABBs.Count = In.Count;
      }
    }
    Out.Geometries = Geometries;
  } else {
    if (Inputs->InstanceLayout > 1)
      return InvalidArgument;
    Out.Instances.Data = span(Inputs->InstanceData, Inputs->InstanceDataSize);
    Out.Instances.Layout = static_cast<InstanceLayout>(Inputs->InstanceLayout);
    Out.Instances.Count = Inputs->InstanceCount;
  }
  return consume(validateBuildInputs(Out));
}

template <typename T>
T readRecord(llvm::ArrayRef<uint8_t> Blob, uint64_t Offset) {
  T Value;
  std::memcpy(&Value, Blob.data() + Offset, sizeof(T));
  return Value;
}

template <typename T>
void write(std::uint8_t *Dest, std::uint64_t Offset, const T &Value) {
  std::memcpy(Dest + Offset, &Value, sizeof(T));
}

OmmHistogramCounts countOmms(llvm::ArrayRef<uint8_t> Blob,
                             const OmmArrayHeader &Header) {
  OmmHistogramCounts Counts{};
  for (uint32_t I = 0; I < Header.OmmCount; ++I) {
    auto Desc = readRecord<OmmDescRecord>(
        Blob, Header.DescsOffset + uint64_t(I) * OmmDescRecordSize);
    if (Desc.Format < Counts.size() &&
        Desc.SubdivisionLevel <= MaxOmmSubdivisionLevel)
      ++Counts[Desc.Format][Desc.SubdivisionLevel];
  }
  return Counts;
}

uint64_t countHistogramEntries(const OmmHistogramCounts &Counts) {
  uint64_t Entries = 0;
  for (const auto &Levels : Counts)
    for (uint64_t Count : Levels)
      Entries += Count != 0;
  return Entries;
}

std::int32_t describeOmmArray(llvm::ArrayRef<uint8_t> Blob,
                              OmmArrayHeader &Header,
                              FeMeWarpRTBlobInfo &Info) {
  auto Validated = validateOmmArray(Blob, /*Full=*/true);
  if (!Validated)
    return consume(Validated.takeError());
  Header = *Validated;
  Info = {};
  Info.Kind = BlobKindOmmArray;
  Info.OmmCount = Header.OmmCount;
  Info.UsedSize = Header.UsedSize;
  Info.PayloadSize = Header.UsedSize;
  Info.DeserializedSize = Header.UsedSize;
  Info.VisualizationSize =
      VisualizationHeaderSize + VisualizationOmmArrayDescSize +
      VisualizationHistogramEntrySize *
          countHistogramEntries(countOmms(Blob, Header)) +
      OmmDescRecordSize * uint64_t(Header.OmmCount) + Header.DataSize;
  return Ok;
}

std::int32_t describe(llvm::ArrayRef<uint8_t> Blob, BlobHeader &Header,
                      FeMeWarpRTBlobInfo &Info) {
  if (isOmmArrayBlob(Blob)) {
    OmmArrayHeader OmmHeader;
    if (std::int32_t Result = describeOmmArray(Blob, OmmHeader, Info))
      return Result;
    Header = {};
    return Ok;
  }
  auto Validated = validateBlob(Blob, ValidationLevel::Full);
  if (!Validated)
    return consume(Validated.takeError());
  Header = *Validated;
  Info = {};
  Info.Kind = Header.Kind;
  Info.PrimType = Header.PrimType;
  Info.GeometryCount = Header.GeometryCount;
  Info.PrimitiveCount = Header.PrimitiveCount;
  Info.UsedSize = Header.UsedSize;
  auto Serialization = getSerializationInfo(Blob);
  if (!Serialization)
    return consume(Serialization.takeError());
  Info.PointerCount = Serialization->PointerCount;
  Info.PointerKind =
      Serialization->PointerKind == SerializedPointerKind::BottomLevel ? 1
      : Serialization->PointerKind == SerializedPointerKind::OpacityMicromaps
          ? 2
          : 0;
  Info.PayloadSize = Serialization->PayloadSize;
  Info.DeserializedSize = Serialization->DeserializedSize;
  if (Header.Kind == static_cast<uint32_t>(StructureKind::TopLevel)) {
    Info.VisualizationSize =
        VisualizationHeaderSize + InstanceDescSize * Header.PrimitiveCount;
    return Ok;
  }
  for (uint32_t G = 0; G < Header.GeometryCount; ++G) {
    auto Record = readRecord<GeometryRecord>(Blob, Header.GeometriesOffset +
                                                       G * GeometryRecordSize);
    if (Record.Type == static_cast<uint32_t>(GeometryType::Triangles))
      Info.TriangleCount += Record.PrimitiveCount;
    else
      Info.AABBCount += Record.PrimitiveCount;
    if (Header.OmmOffset && (Record.OmmFlags & GeometryHasOmm)) {
      ++Info.OmmGeometryCount;
      Info.OmmCount += Record.PrimitiveCount;
    }
  }
  Info.VisualizationSize =
      VisualizationHeaderSize +
      VisualizationGeometrySize * Header.GeometryCount +
      VisualizationOmmLinkageSize * Info.OmmGeometryCount +
      VisualizationOmmIndexSize * Info.OmmCount +
      VisualizationTriangleSize * uint64_t(Info.TriangleCount) +
      VisualizationAABBSize * uint64_t(Info.AABBCount);
  return Ok;
}

// The D3D OPACITY_MICROMAP_ARRAY visualization of a validated array: the
// build inputs that rebuild it, with the histogram regrouped from its
// descriptors. Descriptors of entries the build marked invalid keep
// format 0.
std::int32_t visualizeOmmArray(llvm::ArrayRef<uint8_t> Blob,
                               std::uint64_t DestAddress, std::uint8_t *Dest) {
  auto Header = validateOmmArray(Blob, /*Full=*/true);
  if (!Header)
    return consume(Header.takeError());
  OmmHistogramCounts Counts = countOmms(Blob, *Header);
  uint64_t Entries = countHistogramEntries(Counts);
  uint64_t Histogram = VisualizationHeaderSize + VisualizationOmmArrayDescSize;
  uint64_t Descs = Histogram + VisualizationHistogramEntrySize * Entries;
  uint64_t Data = Descs + OmmDescRecordSize * uint64_t(Header->OmmCount);
  write(Dest, 0, D3DTypeOmmArray);
  write(Dest, 4, uint32_t(1));
  uint64_t Desc = VisualizationHeaderSize;
  write(Dest, Desc, uint32_t(Entries));
  write(Dest, Desc + 8, uint64_t(DestAddress + Histogram));
  write(Dest, Desc + 16, uint64_t(DestAddress + Data));
  write(Dest, Desc + 24, uint64_t(DestAddress + Descs));
  write(Dest, Desc + 32, OmmDescRecordSize);
  for (uint32_t Format = 0; Format < Counts.size(); ++Format)
    for (uint32_t Level = 0; Level <= MaxOmmSubdivisionLevel; ++Level)
      if (uint64_t Count = Counts[Format][Level]) {
        write(Dest, Histogram, uint32_t(Count));
        write(Dest, Histogram + 4, Level);
        write(Dest, Histogram + 8, Format);
        Histogram += VisualizationHistogramEntrySize;
      }
  // Descriptor byte offsets are already relative to the OMM data.
  std::memcpy(Dest + Descs, Blob.data() + Header->DescsOffset,
              static_cast<size_t>(OmmDescRecordSize * Header->OmmCount));
  std::memcpy(Dest + Data, Blob.data() + Header->DataOffset,
              static_cast<size_t>(Header->DataSize));
  return Ok;
}

} // namespace

extern "C" {

std::int32_t FeMeWarpRTGetPrebuildInfo(const FeMeWarpRTBuildInputs *Inputs,
                                       std::uint64_t Sizes[3]) {
  if (!Sizes)
    return InvalidArgument;
  if (Inputs && Inputs->Kind == BlobKindOmmArray) {
    OmmArrayInputs Omm;
    if (std::int32_t Result = translateOmmArray(Inputs, Omm))
      return Result;
    uint64_t Size = 0;
    if (std::int32_t Result = take(getOmmArrayPrebuildSize(Omm), Size))
      return Result;
    // OMM arrays build without scratch and cannot be updated.
    Sizes[0] = Size;
    Sizes[1] = 0;
    Sizes[2] = 0;
    return Ok;
  }
  std::vector<GeometryDesc> Geometries;
  BuildInputs Translated;
  if (std::int32_t Result = translate(Inputs, Geometries, Translated))
    return Result;
  PrebuildInfo Info;
  if (std::int32_t Result = take(getPrebuildInfo(Translated), Info))
    return Result;
  Sizes[0] = Info.ResultDataMaxSize;
  Sizes[1] = Info.ScratchDataSize;
  Sizes[2] = Info.UpdateScratchDataSize;
  return Ok;
}

std::int32_t FeMeWarpRTBuild(const FeMeWarpRTBuildInputs *Inputs,
                             const std::uint8_t *Src, std::uint64_t SrcSize,
                             std::uint8_t *Dest, std::uint64_t DestSize,
                             const FeMeWarpRTResolver *Resolver,
                             std::uint64_t *Used) {
  if (!Dest || !Used)
    return InvalidArgument;
  llvm::MutableArrayRef<uint8_t> Out(Dest, static_cast<size_t>(DestSize));
  if (Inputs && Inputs->Kind == BlobKindOmmArray) {
    OmmArrayInputs Omm;
    if (Src)
      return InvalidArgument;
    if (std::int32_t Result = translateOmmArray(Inputs, Omm))
      return Result;
    return take(buildOmmArray(Omm, Out), *Used);
  }
  std::vector<GeometryDesc> Geometries;
  BuildInputs Translated;
  if (std::int32_t Result = translate(Inputs, Geometries, Translated))
    return Result;
  BridgeResolver Bridge(Resolver);
  if (Src)
    return take(updateAccelerationStructure(Translated, span(Src, SrcSize), Out,
                                            &Bridge),
                *Used);
  return take(buildAccelerationStructure(Translated, Out, &Bridge), *Used);
}

std::int32_t FeMeWarpRTGetBlobInfo(const std::uint8_t *Src,
                                   std::uint64_t SrcSize,
                                   FeMeWarpRTBlobInfo *Info) {
  if (!Src || !Info)
    return InvalidArgument;
  BlobHeader Header;
  return describe(span(Src, SrcSize), Header, *Info);
}

std::int32_t FeMeWarpRTCopy(const std::uint8_t *Src, std::uint64_t SrcSize,
                            std::uint8_t *Dest, std::uint64_t DestSize,
                            std::uint32_t Compact, std::uint64_t *Written) {
  if (!Src || !Dest || !Written)
    return InvalidArgument;
  BlobHeader Header;
  FeMeWarpRTBlobInfo Info;
  if (std::int32_t Result = describe(span(Src, SrcSize), Header, Info))
    return Result;
  llvm::MutableArrayRef<uint8_t> Out(Dest, static_cast<size_t>(DestSize));
  return take(Compact ? compactBlob(span(Src, SrcSize), Out)
                      : cloneBlob(span(Src, SrcSize), Out),
              *Written);
}

std::int32_t FeMeWarpRTSerialize(const std::uint8_t *Src, std::uint64_t SrcSize,
                                 std::uint64_t *Pointers,
                                 std::uint64_t PointerCount,
                                 std::uint8_t *Payload,
                                 std::uint64_t PayloadSize) {
  if (!Src || !Payload || (PointerCount && !Pointers))
    return InvalidArgument;
  BlobHeader Header;
  FeMeWarpRTBlobInfo Info;
  if (std::int32_t Result = describe(span(Src, SrcSize), Header, Info))
    return Result;
  if (Info.PointerCount != PointerCount || Info.PayloadSize > PayloadSize)
    return InvalidArgument;
  return consume(serializeBlob(
      span(Src, SrcSize),
      llvm::MutableArrayRef<uint64_t>(Pointers,
                                      static_cast<size_t>(PointerCount)),
      llvm::MutableArrayRef<uint8_t>(Payload,
                                     static_cast<size_t>(Info.PayloadSize))));
}

std::int32_t FeMeWarpRTDeserialize(const std::uint8_t *Payload,
                                   std::uint64_t PayloadSize,
                                   const std::uint64_t *Pointers,
                                   std::uint64_t PointerCount,
                                   std::uint8_t *Dest, std::uint64_t DestSize,
                                   std::uint64_t *Written) {
  if (!Payload || !Dest || !Written || (PointerCount && !Pointers))
    return InvalidArgument;
  return take(
      deserializeBlob(
          span(Payload, PayloadSize),
          llvm::ArrayRef<uint64_t>(Pointers, static_cast<size_t>(PointerCount)),
          llvm::MutableArrayRef<uint8_t>(Dest, static_cast<size_t>(DestSize))),
      *Written);
}

std::int32_t FeMeWarpRTVisualize(const std::uint8_t *Src, std::uint64_t SrcSize,
                                 std::uint64_t DestAddress, std::uint8_t *Dest,
                                 std::uint64_t DestSize) {
  if (!Src || !Dest)
    return InvalidArgument;
  llvm::ArrayRef<uint8_t> Blob = span(Src, SrcSize);
  BlobHeader Header;
  FeMeWarpRTBlobInfo Info;
  if (std::int32_t Result = describe(Blob, Header, Info))
    return Result;
  if (Info.VisualizationSize > DestSize)
    return InvalidArgument;
  std::memset(Dest, 0, static_cast<size_t>(Info.VisualizationSize));
  if (Info.Kind == BlobKindOmmArray)
    return visualizeOmmArray(Blob, DestAddress, Dest);
  if (Header.Kind == static_cast<uint32_t>(StructureKind::TopLevel)) {
    write(Dest, 0, uint32_t(0)); // D3D TOP_LEVEL
    write(Dest, 4, Header.PrimitiveCount);
    for (uint32_t R = 0; R < Header.RecordCount; ++R) {
      auto Record = readRecord<InstanceRecord>(
          Blob, Header.RecordsOffset + R * InstanceRecordSize);
      uint64_t Offset = VisualizationHeaderSize +
                        InstanceDescSize * uint64_t(Record.InstanceIndex);
      InstanceDesc Desc;
      std::memcpy(Desc.Transform, Record.ObjectToWorld, sizeof(Desc.Transform));
      Desc.InstanceIdAndMask = Record.InstanceIdAndMask;
      Desc.SbtOffsetAndFlags = Record.SbtOffsetAndFlags;
      Desc.AccelerationStructure = Record.BlasAddress;
      write(Dest, Offset, Desc);
    }
    return Ok;
  }
  write(Dest, 0, uint32_t(1)); // D3D BOTTOM_LEVEL
  write(Dest, 4, Header.GeometryCount);
  // Geometry descs, then each OMM-linked geometry's triangles and linkage
  // descs, its OMM indices, then the geometry data.
  std::vector<uint64_t> DataOffsets(Header.GeometryCount);
  std::vector<uint64_t> OmmIndexOffsets(Header.GeometryCount);
  uint64_t Linkage = VisualizationHeaderSize +
                     VisualizationGeometrySize * Header.GeometryCount;
  uint64_t Indices =
      Linkage + VisualizationOmmLinkageSize * uint64_t(Info.OmmGeometryCount);
  uint64_t Data = Indices + VisualizationOmmIndexSize * Info.OmmCount;
  for (uint32_t G = 0; G < Header.GeometryCount; ++G) {
    auto Record = readRecord<GeometryRecord>(Blob, Header.GeometriesOffset +
                                                       G * GeometryRecordSize);
    uint64_t Desc = VisualizationHeaderSize + VisualizationGeometrySize * G;
    write(Dest, Desc + 4, Record.Flags);
    DataOffsets[G] = Data;
    if (Record.Type == static_cast<uint32_t>(GeometryType::Triangles)) {
      uint64_t Triangles = Desc + 8;
      if (Header.OmmOffset && (Record.OmmFlags & GeometryHasOmm)) {
        write(Dest, Desc, D3DGeometryOmmTriangles);
        write(Dest, Desc + 8, uint64_t(DestAddress + Linkage));
        write(Dest, Desc + 16,
              uint64_t(DestAddress + Linkage + VisualizationTrianglesDescSize));
        Triangles = Linkage;
        // Indices are resolved: R32_UINT values at base location 0.
        uint64_t Omm = Linkage + VisualizationTrianglesDescSize;
        write(Dest, Omm, uint64_t(DestAddress + Indices));
        write(Dest, Omm + 8, VisualizationOmmIndexSize);
        write(Dest, Omm + 16, DXGIFormatR32Uint);
        write(Dest, Omm + 24,
              readRecord<uint64_t>(Blob, Header.OmmOffset + G * 8));
        OmmIndexOffsets[G] = Indices;
        Linkage += VisualizationOmmLinkageSize;
        Indices += VisualizationOmmIndexSize * uint64_t(Record.PrimitiveCount);
      } else {
        write(Dest, Desc, Record.Type);
      }
      // Pre-transformed, de-indexed float3 vertices.
      write(Dest, Triangles + 12, DXGIFormatR32G32B32Float);
      write(Dest, Triangles + 20, uint32_t(Record.PrimitiveCount * 3));
      write(Dest, Triangles + 32, uint64_t(DestAddress + Data));
      write(Dest, Triangles + 40, uint64_t(12));
      Data += VisualizationTriangleSize * uint64_t(Record.PrimitiveCount);
    } else {
      write(Dest, Desc, Record.Type);
      write(Dest, Desc + 8, uint64_t(Record.PrimitiveCount));
      write(Dest, Desc + 16, uint64_t(DestAddress + Data));
      write(Dest, Desc + 24, uint64_t(VisualizationAABBSize));
      Data += VisualizationAABBSize * uint64_t(Record.PrimitiveCount);
    }
  }
  bool Triangles =
      Header.PrimType == static_cast<uint32_t>(PrimitiveType::Triangles);
  uint64_t Stride =
      Triangles ? VisualizationTriangleSize : VisualizationAABBSize;
  for (uint32_t R = 0; R < Header.RecordCount; ++R) {
    auto Record = readRecord<PrimitiveRecord>(
        Blob, Header.RecordsOffset + R * PrimitiveRecordSize);
    std::memcpy(Dest + DataOffsets[Record.GeometryIndex] +
                    Stride * uint64_t(Record.PrimitiveIndex),
                Record.Data, static_cast<size_t>(Stride));
    if (uint64_t Omm = OmmIndexOffsets[Record.GeometryIndex])
      write(Dest,
            Omm + VisualizationOmmIndexSize * uint64_t(Record.PrimitiveIndex),
            readRecord<uint32_t>(Blob, getOmmIndicesOffset(Header) +
                                           uint64_t(R) * sizeof(uint32_t)));
  }
  return Ok;
}

std::int32_t FeMeWarpRTTraceRay(const std::uint8_t *TopLevel,
                                std::uint64_t Size,
                                const FeMeWarpRTResolver *Resolver,
                                const float Ray[8], std::uint32_t RayFlags,
                                std::uint32_t CullMask, FeMeWarpRTHit *Hit) {
  if (!TopLevel || !Ray || !Hit)
    return InvalidArgument;
  BridgeResolver Bridge(Resolver);
  feme::raytracing::Ray World;
  World.Origin = {Ray[0], Ray[1], Ray[2]};
  World.TMin = Ray[3];
  World.Direction = {Ray[4], Ray[5], Ray[6]};
  World.TMax = Ray[7];
  auto Query = std::make_unique<RayQuery>();
  if (!Query)
    return OutOfMemory;
  Query->initialize(span(TopLevel, Size), &Bridge,
                    RayFlags & ~FeMeWarpRTTraceAllowOpacityMicromaps, CullMask,
                    World,
                    (RayFlags & FeMeWarpRTTraceAllowOpacityMicromaps) != 0);
  while (Query->proceed()) {
    if (Query->getCandidateType() == CandidateType::NonOpaqueTriangle)
      Query->commitNonOpaqueTriangleHit();
    else
      Query->commitProceduralPrimitiveHit(
          std::max(World.TMin, Query->getCandidate().T));
  }
  *Hit = {};
  Hit->Status = static_cast<uint32_t>(Query->getCommittedStatus());
  if (Query->getCommittedStatus() == CommittedStatus::Nothing)
    return Ok;
  const HitState &State = Query->getCommitted();
  Hit->T = State.T;
  Hit->Barycentrics[0] = State.Barycentrics[0];
  Hit->Barycentrics[1] = State.Barycentrics[1];
  Hit->FrontFace = State.FrontFace;
  Hit->InstanceIndex = State.InstanceIndex;
  Hit->InstanceId = State.InstanceId;
  Hit->GeometryIndex = State.GeometryIndex;
  Hit->PrimitiveIndex = State.PrimitiveIndex;
  return Ok;
}
}
