//===- WarpAllocationInfo.h - WARP kernel allocation ABI ---------*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_UTILS_WINDOWS_ADAPTER_BOOTSTRAP_WARPALLOCATIONINFO_H
#define FEME_UTILS_WINDOWS_ADAPTER_BOOTSTRAP_WARPALLOCATIONINFO_H

#include <windows.h>
#include <winternl.h>

#include <d3d10umddi.h>

#include <cstddef>

namespace feme {
namespace probe {

/// Private allocation metadata supplied to the existing WARP kernel driver.
struct WarpKmdAllocationInfo {
  D3D10DDIRESOURCE_TYPE ResourceDimension;
  UINT32 Width;
  UINT32 Height;
  UINT32 Depth;
  DXGI_FORMAT Format;
  UINT32 Pitch;
  UINT32 TotalSize;
  UINT32 ArraySize;
  UINT32 MipLevels;
  UINT32 Usage;
  UINT32 BindFlags;
  DXGI_SAMPLE_DESC SampleDesc;
  D3DDDI_RATIONAL RefreshRate;
  D3DDDI_ROTATION Rotation;
  D3DDDI_VIDEO_PRESENT_SOURCE_ID VidPnSourceId;
  union {
    UINT32 VirtualGpuAlignment;
    HANDLE FlipStart;
    UINT64 FlipStartAlignment;
  };
  union {
    struct {
      UINT32 VirtualGpuSegmentId;
      UINT32 VirtualGpuPrivateData;
    };
    HANDLE FlipFinished;
    UINT64 FlipFinishedAlignment;
  };
  UINT32 Flags;
};

static_assert(sizeof(WarpKmdAllocationInfo) == 96);
static_assert(offsetof(WarpKmdAllocationInfo, Flags) == 88);
/// The KMD marks the standard allocations behind existing-memory heaps
/// (OpenExistingHeapFromAddress/FileMapping) with bits 3, 9 and 11 (observed
/// 0xa08). Bit 5 is stock's existing-system-memory bit, accepted if present.
constexpr UINT32 WarpAllocationFlagStandardSurface = 1u << 3;
constexpr UINT32 WarpAllocationFlagExistingSysMem = 1u << 5;
constexpr UINT32 WarpAllocationFlagInAperture = 1u << 7;
constexpr UINT32 WarpAllocationFlagCrossAdapter = 1u << 9;
constexpr UINT32 WarpAllocationFlagTilePool = 1u << 10;
constexpr UINT32 WarpAllocationFlagWriteCombine = 1u << 11;
constexpr UINT32 WarpAllocationFlagShared = 1u << 19;
constexpr UINT32 WarpAllocationFlagCpuVisible = 1u << 21;
/// Stock records a texture's storage layout in flag bits 12-15: 0 is linear,
/// 2 is the multisample 2x2-quad layout, 3 is 64KB tiles that are row-major
/// inside (FeMe's undefined swizzle) and 6 is the standard 64KB swizzle.
constexpr UINT32 WarpAllocationLayoutShift = 12;
constexpr UINT32 WarpAllocationLayoutMask = 0xfu << WarpAllocationLayoutShift;
constexpr UINT32 WarpAllocationLayoutMultisampleQuads = 2;
constexpr UINT32 WarpAllocationLayout64KBTiles = 3;
constexpr UINT32 WarpAllocationLayout64KBStandardSwizzle = 6;

/// FeMe-owned storage, outside the public heap, not WARP KMD private data.
struct WarpSharedTextureLayout {
  static constexpr UINT64 Signature = 0x46454d454c41594f;
  static constexpr UINT32 CurrentVersion = 1;
  static constexpr UINT32 MaxMips = 16;
  UINT64 Magic;
  UINT32 Version;
  UINT32 Size;
  UINT64 PayloadSize;
  UINT64 DataSize;
  UINT32 ResourceType;
  UINT32 Width;
  UINT32 Height;
  UINT32 DepthOrArraySize;
  UINT32 MipLevels;
  UINT32 Format;
  UINT32 Flags;
  UINT32 Layout;
  UINT32 LayoutCount;
  UINT32 Reserved;
  struct Mip {
    UINT64 Offset;
    UINT64 RowPitch;
    UINT64 SlicePitch;
    UINT64 SampleStride;
  } Mips[MaxMips];
};
static_assert(sizeof(WarpSharedTextureLayout) == 584);

} // namespace probe
} // namespace feme

#endif
