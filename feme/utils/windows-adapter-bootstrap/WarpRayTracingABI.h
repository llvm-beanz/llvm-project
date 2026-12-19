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

/// The dev gate exposing D3D12 raytracing tier 1.1:
/// FEME_WARP_EXPERIMENTAL_RAYTRACING=1 in the process environment.
inline bool FeMeWarpExperimentalRayTracing() {
  static const bool Enabled = [] {
    wchar_t Value[4] = {};
    DWORD Length =
        GetEnvironmentVariableW(L"FEME_WARP_EXPERIMENTAL_RAYTRACING", Value, 4);
    return Length == 1 && Value[0] == L'1';
  }();
  return Enabled;
}

/// The D3D driver-matching identifier of FeMe acceleration structures:
/// DriverOpaqueGUID followed by 16 versioning bytes. The first versioning
/// bytes carry the engine blob version.
inline constexpr std::uint8_t FeMeWarpRTDriverMatchingGUID[16] = {
    0x3c, 0x6d, 0x52, 0x8e, 0x1f, 0x9a, 0x4b, 0x47,
    0x9d, 0x0e, 0x46, 0x65, 0x4d, 0x65, 0x41, 0x53};
inline constexpr std::uint8_t FeMeWarpRTDriverMatchingVersion[16] = {
    'F', 'e', 'M', 'e', 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};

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
/// engine's VertexFormat and IndexFormat enumerators.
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
};

struct FeMeWarpRTBuildInputs {
  std::uint32_t Kind = 1;  // 1 bottom level, 2 top level
  std::uint32_t Flags = 0; // engine BuildFlags
  std::uint32_t GeometryCount = 0;
  const FeMeWarpRTGeometry *Geometries = nullptr;
  const std::uint8_t *InstanceData = nullptr;
  std::uint64_t InstanceDataSize = 0;
  std::uint32_t InstanceLayout = 0; // 0 array, 1 array of pointers
  std::uint32_t InstanceCount = 0;
};

struct FeMeWarpRTBlobInfo {
  std::uint32_t Kind = 0;
  std::uint32_t PrimType = 0;
  std::uint32_t GeometryCount = 0;
  /// Input primitives (BLAS) or instances (TLAS), inactive ones included.
  std::uint32_t PrimitiveCount = 0;
  std::uint32_t TriangleCount = 0;
  std::uint32_t AABBCount = 0;
  std::uint64_t UsedSize = 0;
  std::uint64_t PointerCount = 0;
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
/// TMin, direction, TMax.
FEME_WARP_RAYTRACING_API std::int32_t
FeMeWarpRTTraceRay(const std::uint8_t *TopLevel, std::uint64_t Size,
                   const FeMeWarpRTResolver *Resolver, const float Ray[8],
                   std::uint32_t RayFlags, std::uint32_t CullMask,
                   FeMeWarpRTHit *Hit);
}

#undef FEME_WARP_RAYTRACING_API

#endif
