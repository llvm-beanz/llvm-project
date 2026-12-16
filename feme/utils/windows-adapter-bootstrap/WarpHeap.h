//===- WarpHeap.h - Owned resource heap DDIs ---------------------*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_UTILS_WINDOWS_ADAPTER_BOOTSTRAP_WARPHEAP_H
#define FEME_UTILS_WINDOWS_ADAPTER_BOOTSTRAP_WARPHEAP_H

#include "WarpDeviceState.h"
#include "WarpMemoryBudget.h"

#ifdef FEME_BOOTSTRAP_WARP_COMPILER
#include "WarpShaderCompilerABI.h"
#include <array>
#endif

namespace feme {
namespace probe {

/// Byte geometry of the mapped Windows typed-buffer formats.
UINT warpFormatElementSize(DXGI_FORMAT Format);
/// Formats that typed UAV loads and stores convert end to end.
bool warpTypedUAVFormat(DXGI_FORMAT Format);
/// Typed components: 1 float/normalized, 2 uint, 3 sint; zero if unsupported.
UINT warpFormatComponentType(DXGI_FORMAT Format);
/// Bytes per texel or compressed block of a mapped Windows texture format.
UINT warpTextureElementSize(DXGI_FORMAT Format);
/// Square block extent; one for uncompressed or unknown formats.
UINT warpTextureBlockExtent(DXGI_FORMAT Format);
/// Block width in texels; two for packed 4:2:2 pixel-pair formats.
UINT warpTextureBlockWidth(DXGI_FORMAT Format);
/// Typeless family of a mapped texture format, or UNKNOWN.
DXGI_FORMAT warpTextureFormatFamily(DXGI_FORMAT Format);
/// Typed views may reinterpret a matching typeless resource family, a fully
/// typed depth format's same-interpretation view or a video format's alias.
bool warpTextureViewFormatCompatible(DXGI_FORMAT Resource, DXGI_FORMAT View);
/// Color formats conventional draws render, following stock's format table
/// less its video formats.
bool warpRenderTargetFormat(DXGI_FORMAT Format);
/// Stock's multisample render-target and multisample-load format columns.
bool warpMultisampleRenderTargetFormat(DXGI_FORMAT Format);
bool warpMultisampleLoadFormat(DXGI_FORMAT Format);
/// Stock's quality-level count: one for a multisample render-target format,
/// or a typeless family with one, at 2, 4, 8 or 16 samples.
UINT warpMultisampleQualityLevels(DXGI_FORMAT Format, UINT SampleCount);
/// D3D12_STANDARD_MULTISAMPLE_PATTERN and D3D12_CENTER_MULTISAMPLE_PATTERN.
inline constexpr UINT WarpStandardSamplePattern = 0xffffffffu;
inline constexpr UINT WarpCenterSamplePattern = 0xfffffffeu;
/// Texture copies preserve bits within a mapped typeless format family.
bool warpTextureCopyFormatsCompatible(DXGI_FORMAT Source,
                                      DXGI_FORMAT Destination);

/// Populate committed and placed resource entries, not a complete device table.
/// These callbacks use the existing WARP KMD allocation ABI. Shared buffers and
/// textures retain the runtime-opened allocation. FeMe mip/array/volume/plane
/// layouts use versioned metadata in explicitly allocated non-application
/// storage. Protected heaps and complete texture-format coverage remain
/// unsupported. The 0109 resource entries describe an initial barrier layout;
/// the resource history starts in the legacy state that layout names, or in
/// an unknown state that accepts any use until the first barrier.
void populateWarpHeapDDIs(D3D12DDI_DEVICE_FUNCS_CORE_0109 &Table);
/// The same entries with legacy initial states, for the state-history tests.
void populateWarpHeapDDIs(D3D12DDI_DEVICE_FUNCS_CORE_0072 &Table);

/// State promotion/decay scope for one ExecuteCommandLists operation.
class WarpExecutionBatch {
  WarpDeviceState *Owner;
  UINT64 Serial = 0;
  bool CopyQueue;
  HRESULT Result = S_OK;
  friend class WarpBufferAccess;

public:
  WarpExecutionBatch(WarpDeviceState *Owner, bool CopyQueue);
  ~WarpExecutionBatch();
  WarpExecutionBatch(const WarpExecutionBatch &) = delete;
  WarpExecutionBatch &operator=(const WarpExecutionBatch &) = delete;
  HRESULT status() const { return Result; }
};

/// Bytes one copy moves within each stored texel of a texture subresource.
/// Interleaved depth-stencil planes select a byte range of a wider texel.
struct WarpTexelAccess {
  UINT Stride = 0;
  UINT Offset = 0;
  UINT Bytes = 0;
};

/// Keep live buffer mappings stable throughout a CPU command.
class WarpBufferAccess {
  WarpDeviceState *Owner;
  WarpExecutionBatch *Batch;
  HRESULT storageRange(D3D12DDI_HRESOURCE Resource, UINT64 Offset, UINT64 Size,
                       void *&Data, bool UnorderedAccess, bool BufferOnly,
                       bool DataAccess, D3D12DDI_RESOURCE_STATES Usage);

public:
  explicit WarpBufferAccess(WarpDeviceState *Owner,
                            WarpExecutionBatch *Batch = nullptr);
  ~WarpBufferAccess();
  WarpBufferAccess(const WarpBufferAccess &) = delete;
  WarpBufferAccess &operator=(const WarpBufferAccess &) = delete;
  HRESULT
  range(D3D12DDI_HRESOURCE Resource, UINT64 Offset, UINT64 Size, void *&Data,
        bool UnorderedAccess = false, bool DataAccess = false,
        D3D12DDI_RESOURCE_STATES Usage = D3D12DDI_RESOURCE_STATE_COMMON);
  /// Resolve copy storage without admitting textures as shader buffers.
  /// Nonempty data accesses reject overlap with pending split transitions.
  HRESULT resourceRange(
      D3D12DDI_HRESOURCE Resource, UINT64 Offset, UINT64 Size, void *&Data,
      bool DataAccess = false,
      D3D12DDI_RESOURCE_STATES Usage = D3D12DDI_RESOURCE_STATE_COMMON);
  /// Validate a whole-resource copy and return its buffer size or image count.
  HRESULT wholeCopyGeometry(D3D12DDI_HRESOURCE Destination,
                            D3D12DDI_HRESOURCE Source, UINT64 &BufferBytes,
                            UINT &Subresources);
  /// Translate D3D mip/array indexing into owned physical subresource metadata.
  HRESULT
  subresource(D3D12DDI_HRESOURCE Resource, UINT Index,
              D3D12DDI_SUBRESOURCE_INFO &Info,
              D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT *Layout = nullptr,
              WarpTexelAccess *Texel = nullptr);
  /// Copy an owned resource's creation description.
  HRESULT description(D3D12DDI_HRESOURCE Resource,
                      D3D12DDIARG_CREATERESOURCE_0003 &Desc);
  /// Check nonempty byte ranges against owned buffer or texture subresources.
  HRESULT validateBarrierRange(D3D12DDI_HRESOURCE Resource, UINT Subresource,
                               const D3D12DDI_RANGE &Range);
  /// Validate transition state masks and the selected owned subresource.
  HRESULT validateTransition(
      const D3D12DDI_RESOURCE_TRANSITION_BARRIER_0003 &Transition);
  /// Apply split pairing and, within a batch, ordinary state history.
  HRESULT
  executeTransition(const D3D12DDI_RESOURCE_TRANSITION_BARRIER_0003 &Transition,
                    UINT Flags);
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  /// Resolve a selected image view without exposing texture storage as a
  /// buffer.
  HRESULT imageView(
      const D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 &View,
      FeMeWarpImageBinding &Image,
      std::array<FeMeWarpImageMipLayout, FeMeWarpMaxImageMipLevels> &Layouts,
      bool UnorderedAccess = false);
  HRESULT imageView(
      const D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002 &View,
      FeMeWarpImageBinding &Image,
      std::array<FeMeWarpImageMipLayout, FeMeWarpMaxImageMipLevels> &Layouts);
#endif
  HRESULT
  address(UINT64 Address, void *&Data, UINT64 &Size,
          bool UnorderedAccess = false, UINT64 AccessSize = 0,
          D3D12DDI_RESOURCE_STATES Usage = D3D12DDI_RESOURCE_STATE_COMMON);
};

/// Borrow a checked, persistently locked buffer extent for CPU commands.
HRESULT getWarpBufferRange(WarpDeviceState *Owner, D3D12DDI_HRESOURCE Resource,
                           UINT64 Offset, UINT64 Size, void *&Data,
                           bool UnorderedAccess = false);
HRESULT getWarpBufferAddress(WarpDeviceState *Owner, UINT64 Address,
                             void *&Data, UINT64 &Size,
                             bool UnorderedAccess = false);

} // namespace probe
} // namespace feme

#endif
