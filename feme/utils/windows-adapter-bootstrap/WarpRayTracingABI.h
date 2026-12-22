//===- WarpRayTracingABI.h - Owned acceleration structure bridge -*- C++ -*-=//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// A C ABI over the shared FeMeRayTracing engine, exported by the owned
// compiler DLLs so the standalone UMD can build, copy, serialize and inspect
// acceleration structures without linking LLVM. Every function validates its
// inputs and returns an HRESULT; blobs read from API memory are validated
// before use.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_UTILS_WINDOWS_ADAPTER_BOOTSTRAP_WARPRAYTRACINGABI_H
#define FEME_UTILS_WINDOWS_ADAPTER_BOOTSTRAP_WARPRAYTRACINGABI_H

#include <windows.h>

#include <cstdint>

#if defined(FEME_WARP_COMPILER_STATIC)
#define FEME_WARP_RAYTRACING_API
#elif defined(FEME_WARP_COMPILER_EXPORTS)
#define FEME_WARP_RAYTRACING_API __declspec(dllexport)
#else
#define FEME_WARP_RAYTRACING_API __declspec(dllimport)
#endif

/// The D3D driver-matching identifier of FeMe acceleration structures:
/// DriverOpaqueGUID followed by 16 versioning bytes. Byte 4 carries the
/// newest engine blob version written; serialized data from any version
/// back to FeMeWarpRTDriverMatchingMinVersion stays compatible, since the
/// engine reads every blob version from 1.
inline constexpr std::uint8_t FeMeWarpRTDriverMatchingGUID[16] = {
    0x3c, 0x6d, 0x52, 0x8e, 0x1f, 0x9a, 0x4b, 0x47,
    0x9d, 0x0e, 0x46, 0x65, 0x4d, 0x65, 0x41, 0x53};
inline constexpr std::uint8_t FeMeWarpRTDriverMatchingVersion[16] = {
    'F', 'e', 'M', 'e', 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
inline constexpr std::uint8_t FeMeWarpRTDriverMatchingMinVersion = 1;

/// Whether versioning bytes name serialized data this build reads.
inline bool FeMeWarpRTIsCompatibleVersion(const std::uint8_t Version[16]) {
  for (unsigned I = 0; I < 16; ++I)
    if (I != 4 && Version[I] != FeMeWarpRTDriverMatchingVersion[I])
      return false;
  return Version[4] >= FeMeWarpRTDriverMatchingMinVersion &&
         Version[4] <= FeMeWarpRTDriverMatchingVersion[4];
}

/// FeMeWarpRTTraceRay RayFlags bit: honor opacity micromaps (the
/// RAYQUERY_FLAG_ALLOW_OPACITY_MICROMAPS / pipeline ALLOW_OPACITY_MICROMAPS
/// opt-in); without it OMM-linked triangles keep their geometry opacity.
inline constexpr std::uint32_t FeMeWarpRTTraceAllowOpacityMicromaps = 0x8000;

/// Borrowed views of API memory. ResolveAccelerationStructure returns the
/// bytes from Address to the end of its acceleration-structure buffer, or
/// zero when the address names no readable AS range. ReadMemory copies Size
/// bytes and returns nonzero on success.
struct FeMeWarpRTResolver {
  void *Context = nullptr;
  std::int32_t (*ResolveAccelerationStructure)(void *Context,
                                               std::uint64_t Address,
                                               const std::uint8_t **Data,
                                               std::uint64_t *Size) = nullptr;
  std::int32_t (*ReadMemory)(void *Context, std::uint64_t Address, void *Out,
                             std::uint64_t Size) = nullptr;
};

/// One bottom-level geometry with resolved host spans. Formats use the
/// engine's VertexFormat, IndexFormat and OmmIndexFormat enumerators. A
/// triangle geometry with HasOmm carries opacity micromap linkage
/// (D3D12_RAYTRACING_GEOMETRY_OMM_LINKAGE_DESC).
struct FeMeWarpRTGeometry {
  std::uint32_t Type = 0; // 0 triangles, 1 AABBs
  std::uint32_t Flags = 0;
  const std::uint8_t *Data = nullptr; // vertices or AABBs
  std::uint64_t DataSize = 0;
  std::uint64_t Stride = 0;
  std::uint32_t Count = 0; // vertices or AABBs
  std::uint32_t VertexFormat = 0;
  const std::uint8_t *IndexData = nullptr;
  std::uint64_t IndexDataSize = 0;
  std::uint32_t IndexFormat = 0; // 0 none, 1 UInt16, 2 UInt32
  std::uint32_t TriangleCount = 0;
  std::uint32_t HasTransform = 0;
  float Transform[12] = {};
  std::uint32_t HasOmm = 0;
  std::uint32_t OmmIndexFormat = 0; // 0 none, 1 UInt8, 2 UInt16, 3 UInt32
  std::uint64_t OmmArrayAddress = 0;
  const std::uint8_t *OmmIndexData = nullptr;
  std::uint64_t OmmIndexDataSize = 0;
  std::uint64_t OmmIndexStride = 0;
  std::uint32_t OmmBaseLocation = 0;
};

/// D3D12_RAYTRACING_OPACITY_MICROMAP_HISTOGRAM_ENTRY.
struct FeMeWarpRTOmmHistogramEntry {
  std::uint32_t Count = 0;
  std::uint32_t SubdivisionLevel = 0;
  std::uint32_t Format = 0;
};

struct FeMeWarpRTBuildInputs {
  std::uint32_t Kind = 1;  // 1 bottom level, 2 top level, 3 OMM array
  std::uint32_t Flags = 0; // engine BuildFlags
  std::uint32_t GeometryCount = 0;
  const FeMeWarpRTGeometry *Geometries = nullptr;
  const std::uint8_t *InstanceData = nullptr;
  std::uint64_t InstanceDataSize = 0;
  std::uint32_t InstanceLayout = 0; // 0 array, 1 array of pointers
  std::uint32_t InstanceCount = 0;
  /// Kind 3: the histogram, the raw OMM bits and the per-OMM descriptors
  /// (D3D12_RAYTRACING_OPACITY_MICROMAP_DESC) at OmmDescStride.
  const FeMeWarpRTOmmHistogramEntry *OmmHistogram = nullptr;
  std::uint32_t OmmHistogramCount = 0;
  const std::uint8_t *OmmInputData = nullptr;
  std::uint64_t OmmInputDataSize = 0;
  const std::uint8_t *OmmDescs = nullptr;
  std::uint64_t OmmDescsSize = 0;
  std::uint64_t OmmDescStride = 0;
};

struct FeMeWarpRTBlobInfo {
  std::uint32_t Kind = 0; // the FeMeWarpRTBuildInputs Kind
  std::uint32_t PrimType = 0;
  std::uint32_t GeometryCount = 0;
  /// Input primitives (BLAS) or instances (TLAS), inactive ones included.
  std::uint32_t PrimitiveCount = 0;
  std::uint32_t TriangleCount = 0;
  std::uint32_t AABBCount = 0;
  std::uint64_t UsedSize = 0;
  std::uint64_t PointerCount = 0;
  /// 0 none, 1 bottom-level pointers (TLAS), 2 an OPACITY_MICROMAPS block
  /// of PointerCount OMM array addresses (BLAS with OMMs).
  std::uint32_t PointerKind = 0;
  /// OMM-linked geometries and their triangles (BLAS), or OMMs (array).
  std::uint32_t OmmGeometryCount = 0;
  std::uint64_t OmmCount = 0;
  std::uint64_t PayloadSize = 0;
  std::uint64_t DeserializedSize = 0;
  /// The D3D TOOLS_VISUALIZATION decoded size.
  std::uint64_t VisualizationSize = 0;
};

struct FeMeWarpRTHit {
  std::uint32_t Status = 0; // engine CommittedStatus
  float T = 0.0f;
  float Barycentrics[2] = {};
  std::uint32_t FrontFace = 0;
  std::uint32_t InstanceIndex = 0;
  std::uint32_t InstanceId = 0;
  std::uint32_t GeometryIndex = 0;
  std::uint32_t PrimitiveIndex = 0;
};

extern "C" {
/// Prebuild sizes: ResultDataMaxSize, ScratchDataSize, UpdateScratchDataSize.
FEME_WARP_RAYTRACING_API std::int32_t
FeMeWarpRTGetPrebuildInfo(const FeMeWarpRTBuildInputs *Inputs,
                          std::uint64_t Sizes[3]);
/// Build Inputs into Dest, or update Src into Dest when Src is nonnull (the
/// two may be the same memory). Writes the used size.
FEME_WARP_RAYTRACING_API std::int32_t
FeMeWarpRTBuild(const FeMeWarpRTBuildInputs *Inputs, const std::uint8_t *Src,
                std::uint64_t SrcSize, std::uint8_t *Dest,
                std::uint64_t DestSize, const FeMeWarpRTResolver *Resolver,
                std::uint64_t *Used);
/// Fully validate a blob and describe it.
FEME_WARP_RAYTRACING_API std::int32_t
FeMeWarpRTGetBlobInfo(const std::uint8_t *Src, std::uint64_t SrcSize,
                      FeMeWarpRTBlobInfo *Info);
/// Clone (Compact == 0) or compact a validated blob into Dest.
FEME_WARP_RAYTRACING_API std::int32_t
FeMeWarpRTCopy(const std::uint8_t *Src, std::uint64_t SrcSize,
               std::uint8_t *Dest, std::uint64_t DestSize,
               std::uint32_t Compact, std::uint64_t *Written);
/// Write the serialized pointer table and payload of a validated blob.
FEME_WARP_RAYTRACING_API std::int32_t
FeMeWarpRTSerialize(const std::uint8_t *Src, std::uint64_t SrcSize,
                    std::uint64_t *Pointers, std::uint64_t PointerCount,
                    std::uint8_t *Payload, std::uint64_t PayloadSize);
/// Validate a serialized payload, copy it into Dest and patch its BLAS
/// addresses from Pointers.
FEME_WARP_RAYTRACING_API std::int32_t
FeMeWarpRTDeserialize(const std::uint8_t *Payload, std::uint64_t PayloadSize,
                      const std::uint64_t *Pointers, std::uint64_t PointerCount,
                      std::uint8_t *Dest, std::uint64_t DestSize,
                      std::uint64_t *Written);
/// Write the D3D VISUALIZATION_DECODE_FOR_TOOLS form of a validated blob
/// whose decoded bytes start at GPU address DestAddress.
FEME_WARP_RAYTRACING_API std::int32_t
FeMeWarpRTVisualize(const std::uint8_t *Src, std::uint64_t SrcSize,
                    std::uint64_t DestAddress, std::uint8_t *Dest,
                    std::uint64_t DestSize);
/// White-box traversal: one inline ray query over a TLAS that commits every
/// candidate (procedural hits at max(TMin, candidate T)). Ray holds origin,
/// TMin, direction, TMax; RayFlags may include
/// FeMeWarpRTTraceAllowOpacityMicromaps.
FEME_WARP_RAYTRACING_API std::int32_t
FeMeWarpRTTraceRay(const std::uint8_t *TopLevel, std::uint64_t Size,
                   const FeMeWarpRTResolver *Resolver, const float Ray[8],
                   std::uint32_t RayFlags, std::uint32_t CullMask,
                   FeMeWarpRTHit *Hit);
}

#undef FEME_WARP_RAYTRACING_API

#endif
