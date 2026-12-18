//===- WarpRayTracing.cpp - Owned acceleration structure bridge -----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "../../utils/windows-adapter-bootstrap/WarpRayTracingABI.h"
#include "feme/RayTracing/AccelerationStructure.h"
#include "feme/RayTracing/BuildInput.h"
#include "feme/RayTracing/Builder.h"
#include "feme/RayTracing/Traversal.h"

#include "llvm/Support/Error.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace feme::raytracing;

namespace {

constexpr std::int32_t Ok = 0;
constexpr std::int32_t InvalidArgument = static_cast<std::int32_t>(0x80070057);
constexpr std::int32_t OutOfMemory = static_cast<std::int32_t>(0x8007000E);

// D3D tools-visualization layout.
constexpr std::uint64_t VisualizationHeaderSize = 8;
constexpr std::uint64_t VisualizationGeometrySize = 56;
constexpr std::uint64_t VisualizationTriangleSize = 36;
constexpr std::uint64_t VisualizationAABBSize = 24;
constexpr std::uint32_t DXGIFormatR32G32B32Float = 6;

class BridgeResolver final : public AddressResolver {
  const FeMeWarpRTResolver *Resolver;

public:
  explicit BridgeResolver(const FeMeWarpRTResolver *Resolver)
      : Resolver(Resolver) {}
  llvm::ArrayRef<uint8_t>
  resolveAccelerationStructure(uint64_t Address) const override {
    const std::uint8_t *Data = nullptr;
    std::uint64_t Size = 0;
    if (!Resolver || !Resolver->ResolveAccelerationStructure ||
        !Resolver->ResolveAccelerationStructure(Resolver->Context, Address,
                                                &Data, &Size) ||
        !Data)
      return {};
    return {Data, static_cast<size_t>(Size)};
  }
  bool readMemory(uint64_t Address,
                  llvm::MutableArrayRef<uint8_t> Out) const override {
    return Resolver && Resolver->ReadMemory &&
           Resolver->ReadMemory(Resolver->Context, Address, Out.data(),
                                Out.size());
  }
};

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
          In.IndexFormat > 2)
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

std::int32_t describe(llvm::ArrayRef<uint8_t> Blob, BlobHeader &Header,
                      FeMeWarpRTBlobInfo &Info) {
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
  }
  Info.VisualizationSize =
      VisualizationHeaderSize +
      VisualizationGeometrySize * Header.GeometryCount +
      VisualizationTriangleSize * uint64_t(Info.TriangleCount) +
      VisualizationAABBSize * uint64_t(Info.AABBCount);
  return Ok;
}

} // namespace

extern "C" {

std::int32_t FeMeWarpRTGetPrebuildInfo(const FeMeWarpRTBuildInputs *Inputs,
                                       std::uint64_t Sizes[3]) {
  if (!Sizes)
    return InvalidArgument;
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
  std::vector<GeometryDesc> Geometries;
  BuildInputs Translated;
  if (std::int32_t Result = translate(Inputs, Geometries, Translated))
    return Result;
  BridgeResolver Bridge(Resolver);
  llvm::MutableArrayRef<uint8_t> Out(Dest, static_cast<size_t>(DestSize));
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
  std::vector<uint64_t> DataOffsets(Header.GeometryCount);
  uint64_t Data = VisualizationHeaderSize +
                  VisualizationGeometrySize * Header.GeometryCount;
  for (uint32_t G = 0; G < Header.GeometryCount; ++G) {
    auto Record = readRecord<GeometryRecord>(Blob, Header.GeometriesOffset +
                                                       G * GeometryRecordSize);
    uint64_t Desc = VisualizationHeaderSize + VisualizationGeometrySize * G;
    write(Dest, Desc, Record.Type);
    write(Dest, Desc + 4, Record.Flags);
    DataOffsets[G] = Data;
    if (Record.Type == static_cast<uint32_t>(GeometryType::Triangles)) {
      // Pre-transformed, de-indexed float3 vertices.
      write(Dest, Desc + 20, DXGIFormatR32G32B32Float);
      write(Dest, Desc + 28, uint32_t(Record.PrimitiveCount * 3));
      write(Dest, Desc + 40, uint64_t(DestAddress + Data));
      write(Dest, Desc + 48, uint64_t(12));
      Data += VisualizationTriangleSize * uint64_t(Record.PrimitiveCount);
    } else {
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
  Query->initialize(span(TopLevel, Size), &Bridge, RayFlags, CullMask, World);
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
