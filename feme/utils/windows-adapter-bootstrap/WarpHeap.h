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

#include <array>

#ifdef FEME_BOOTSTRAP_WARP_COMPILER
#include "WarpShaderCompilerABI.h"
#include <array>
#include <memory>
#include <utility>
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
/// The formats a 0109 resource was additionally created castable to, one bit
/// per DXGI format.
using WarpCastableFormats = std::array<UINT64, 4>;
inline bool warpCastableTo(const WarpCastableFormats &Set, DXGI_FORMAT Format) {
  return UINT(Format) < 256 &&
         (Set[UINT(Format) / 64] >> (UINT(Format) % 64) & 1);
}
/// Texture copies preserve bits within a mapped typeless format family.
bool warpTextureCopyFormatsCompatible(DXGI_FORMAT Source,
                                      DXGI_FORMAT Destination);

/// The two opaque sampler feedback map formats.
inline bool isWarpFeedbackFormat(DXGI_FORMAT Format) {
  return Format == DXGI_FORMAT_SAMPLER_FEEDBACK_MIN_MIP_OPAQUE ||
         Format == DXGI_FORMAT_SAMPLER_FEEDBACK_MIP_REGION_USED_OPAQUE;
}
/// The legacy description keeps a feedback map's mip region in its otherwise
/// unused sample quality: the width in the low and the height in the high
/// half.
inline UINT warpFeedbackQuality(UINT RegionW, UINT RegionH) {
  return RegionW | RegionH << 16;
}
inline bool warpFeedbackRegion(const D3D12DDIARG_CREATERESOURCE_0003 &Desc,
                               UINT &RegionW, UINT &RegionH) {
  RegionW = Desc.SampleDesc.Quality & 0xffff;
  RegionH = Desc.SampleDesc.Quality >> 16;
  return isWarpFeedbackFormat(Desc.Format) && RegionW && RegionH;
}

#ifdef FEME_BOOTSTRAP_WARP_COMPILER
/// Stock's D3D12_FORMAT_SUPPORT2_TILED formats: 64KB-tiled and reserved
/// textures accept exactly these.
bool warpTiledFormat(DXGI_FORMAT Format);

/// One queue UpdateTileMappings or CopyTileMappings call, copied at the DDI
/// and applied in queue order. Copies retain the source region's mappings in
/// Scratch so overlapping regions read their prior state.
struct WarpTileMappingOp {
  WarpMemoryReservation Charge{};
  bool Copy = false;
  D3D12DDI_HRESOURCE Resource{};
  D3D12DDI_HRESOURCE Source{};
  D3D12DDI_HHEAP Heap{};
  UINT RegionCount = 0;
  UINT RangeCount = 0;
  UINT64 TileCount = 0;
  bool HasSizes = false;
  std::unique_ptr<D3D12DDI_TILED_RESOURCE_COORDINATE[]> Coordinates;
  std::unique_ptr<D3D12DDI_TILE_REGION_SIZE[]> Sizes;
  std::unique_ptr<UINT[]> Ranges;
  std::unique_ptr<std::pair<void *, UINT64>[]> Scratch;
};

HRESULT createWarpTileMappingUpdate(
    WarpDeviceState *Owner, D3D12DDI_HRESOURCE Resource, UINT RegionCount,
    const D3D12DDI_TILED_RESOURCE_COORDINATE *Coordinates,
    const D3D12DDI_TILE_REGION_SIZE *Sizes, D3D12DDI_HHEAP Heap,
    UINT RangeCount, const D3D12DDI_TILE_RANGE_FLAGS *RangeFlags,
    const UINT *HeapOffsets, const UINT *RangeCounts,
    std::unique_ptr<WarpTileMappingOp> &Op);
HRESULT createWarpTileMappingCopy(
    WarpDeviceState *Owner, D3D12DDI_HRESOURCE Destination,
    const D3D12DDI_TILED_RESOURCE_COORDINATE &DestinationStart,
    D3D12DDI_HRESOURCE Source,
    const D3D12DDI_TILED_RESOURCE_COORDINATE &SourceStart,
    const D3D12DDI_TILE_REGION_SIZE &Size,
    std::unique_ptr<WarpTileMappingOp> &Op);
#endif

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
  // Whether this batch holds the device's tiled-resource lock.
  bool TiledHeld = false;
  HRESULT Result = S_OK;
  friend class WarpBufferAccess;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  friend HRESULT applyWarpTileMapping(WarpDeviceState *Owner,
                                      WarpExecutionBatch &Batch,
                                      WarpTileMappingOp &Op);
#endif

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
                      D3D12DDIARG_CREATERESOURCE_0003 &Desc,
                      WarpCastableFormats *Castable = nullptr);
  /// The bytes of an owned resource's storage.
  HRESULT storageBytes(D3D12DDI_HRESOURCE Resource, UINT64 &Bytes);
  /// The bytes from Address, within a live buffer, to the end of its heap's
  /// memory. Stock WARP reads some inputs through the raw GPUVA mapping, so
  /// they may run past the buffer's logical width into its heap.
  HRESULT heapExtent(UINT64 Address, UINT64 &Bytes);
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
  /// Validate an enhanced (DDI 0094) texture barrier's layouts and subresource
  /// range, or a buffer barrier when Range is null. Within a batch, record
  /// the layout's legacy state (unknown for read layouts and buffers) so
  /// later legacy barriers and accesses accept it.
  HRESULT
  executeEnhancedBarrier(D3D12DDI_HRESOURCE Resource,
                         const D3D12DDI_BARRIER_SUBRESOURCE_RANGE_0088 *Range,
                         D3D12DDI_BARRIER_LAYOUT Before,
                         D3D12DDI_BARRIER_LAYOUT After);
  /// Within a batch, release every buffer's legacy state after a global
  /// enhanced barrier, which may change any buffer's access.
  void executeGlobalBarrier();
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
  /// The live tile residency of a buffer view starting at Offset, left empty
  /// unless the buffer is reserved.
  void bufferResidency(D3D12DDI_HRESOURCE Resource, UINT64 Offset,
                       FeMeWarpTileResidency &Residency);
  /// Write tiled shadows back to their mapped tiles, then reload every
  /// shadow, so commands after a barrier observe aliased tile memory.
  void synchronizeTiled();
  /// Reload a tiled resource's shadow from tiles the CPU or another device
  /// may write during the batch. Pending shadow writes must already be
  /// flushed.
  void acquireTiled(D3D12DDI_HRESOURCE Resource);
  /// CopyTiles between a tiled resource's tile memory and a buffer.
  HRESULT copyTiles(D3D12DDI_HRESOURCE Resource,
                    const D3D12DDI_TILED_RESOURCE_COORDINATE &Start,
                    const D3D12DDI_TILE_REGION_SIZE &Size,
                    D3D12DDI_HRESOURCE Buffer, UINT64 Offset, UINT Flags);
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
/// The KM allocation the runtime presents for a single-sample 2D texture
/// subresource. Every such texture is one linear KM allocation, so the
/// kernel presents it in place, like stock WARP on its software GPU.
HRESULT getWarpPresentAllocation(WarpDeviceState *Owner,
                                 D3D12DDI_HRESOURCE Resource, UINT Subresource,
                                 D3DKMT_HANDLE &Allocation);
/// Allocate and persistently lock a page-rounded raw KMD allocation into
/// \p Registration, like stock WARP's query and shader-visible descriptor
/// heaps. Returns E_NOINTERFACE when the device has no allocation callbacks.
HRESULT allocateWarpRawMemory(WarpDeviceState *Owner, UINT64 Size,
                              WarpCpuPageableRegistration &Registration);
/// Unlock and free an allocation from allocateWarpRawMemory, if any.
void releaseWarpRawMemory(WarpDeviceState *Owner,
                          WarpCpuPageableRegistration &Registration);
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
/// Validate a CopyTiles command when it is recorded.
HRESULT validateWarpTileCopy(WarpDeviceState *Owner,
                             D3D12DDI_HRESOURCE Resource,
                             const D3D12DDI_TILED_RESOURCE_COORDINATE &Start,
                             const D3D12DDI_TILE_REGION_SIZE &Size,
                             D3D12DDI_HRESOURCE Buffer, UINT64 Offset,
                             UINT Flags);
/// Apply a queue tile-mapping operation inside its execution batch.
HRESULT applyWarpTileMapping(WarpDeviceState *Owner, WarpExecutionBatch &Batch,
                             WarpTileMappingOp &Op);
#endif

} // namespace probe
} // namespace feme

#endif
