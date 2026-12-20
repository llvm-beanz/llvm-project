//===- CommandBuffer.cpp - VkCommandPool/VkCommandBuffer -----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "CommandBuffer.h"
#include "ASTCDecode.h"
#include "AccelerationStructure.h"
#include "BCSamplingBridge.h"
#include "Buffer.h"
#include "Descriptor.h"
#include "DeviceAddress.h"
#include "ETC2SamplingBridge.h"
#include "Format.h"
#include "GraphicsPipeline.h"
#include "Icd.h"
#include "Image.h"
#include "ImageOps.h"
#include "Objects.h"
#include "PhaseTiming.h"
#include "Pipeline.h"
#include "QueryPool.h"
#include "RayTracingPipeline.h"
#include "RenderPass.h"
#include "Sync.h"
#include "YcbcrConversion.h"
#include "feme/Image/ViewMaterialization.h"

#include "feme/Graphics/Executor.h"
#include "feme/Graphics/ImageFixture.h"
#include "feme/Graphics/LayeredRendering.h"
#include "feme/Graphics/Pipeline.h"
#include "feme/Graphics/PreparedDraw.h"
#include "feme/RayTracing/Executor.h"
#include "feme/Target/CPU/CompiledStage.h"
#include "feme/Target/CPU/JITEngine.h"
#include "feme/Target/CPU/ResourceHeap.h"
#include "feme/Target/CPU/ResourceInfo.h"
#include "feme/Target/CPU/RuntimeABI.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/bit.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>

using namespace feme::vulkan;
using namespace llvm;

namespace {

/// Human-readable name for a `RecordedCommand::Kind`, used only by the
/// `FEME_VULKAN_DEBUG_CMD_TIMING` diagnostic (see `executeCommandsInto`)
/// so its per-command timing output names the offending command instead
/// of printing an opaque enum index.
const char *recordedCommandKindName(RecordedCommand::Kind K) {
  switch (K) {
#define FEME_RECORDED_COMMAND_KIND(Name)                                      \
  case RecordedCommand::Kind::Name:                                          \
    return #Name;
  FEME_RECORDED_COMMAND_KIND(BindPipeline)
  FEME_RECORDED_COMMAND_KIND(BindDescriptorSets)
  FEME_RECORDED_COMMAND_KIND(Dispatch)
  FEME_RECORDED_COMMAND_KIND(DispatchBase)
  FEME_RECORDED_COMMAND_KIND(DispatchIndirect)
  FEME_RECORDED_COMMAND_KIND(CopyBuffer)
  FEME_RECORDED_COMMAND_KIND(FillBuffer)
  FEME_RECORDED_COMMAND_KIND(UpdateBuffer)
  FEME_RECORDED_COMMAND_KIND(PipelineBarrier)
  FEME_RECORDED_COMMAND_KIND(PushConstants)
  FEME_RECORDED_COMMAND_KIND(SetEvent)
  FEME_RECORDED_COMMAND_KIND(ResetEvent)
  FEME_RECORDED_COMMAND_KIND(WaitEvents)
  FEME_RECORDED_COMMAND_KIND(ResetQueryPool)
  FEME_RECORDED_COMMAND_KIND(BeginQuery)
  FEME_RECORDED_COMMAND_KIND(EndQuery)
  FEME_RECORDED_COMMAND_KIND(WriteTimestamp)
  FEME_RECORDED_COMMAND_KIND(CopyQueryPoolResults)
  FEME_RECORDED_COMMAND_KIND(ExecuteCommands)
  FEME_RECORDED_COMMAND_KIND(CopyBufferToImage)
  FEME_RECORDED_COMMAND_KIND(CopyImageToBuffer)
  FEME_RECORDED_COMMAND_KIND(CopyImage)
  FEME_RECORDED_COMMAND_KIND(BeginRenderPass)
  FEME_RECORDED_COMMAND_KIND(BeginRendering)
  FEME_RECORDED_COMMAND_KIND(NextSubpass)
  FEME_RECORDED_COMMAND_KIND(EndRenderPass)
  FEME_RECORDED_COMMAND_KIND(BindVertexBuffers)
  FEME_RECORDED_COMMAND_KIND(BindIndexBuffer)
  FEME_RECORDED_COMMAND_KIND(SetViewport)
  FEME_RECORDED_COMMAND_KIND(SetScissor)
  FEME_RECORDED_COMMAND_KIND(SetBlendConstants)
  FEME_RECORDED_COMMAND_KIND(SetStencilReference)
  FEME_RECORDED_COMMAND_KIND(SetStencilCompareMask)
  FEME_RECORDED_COMMAND_KIND(SetStencilWriteMask)
  FEME_RECORDED_COMMAND_KIND(SetCullMode)
  FEME_RECORDED_COMMAND_KIND(SetFrontFace)
  FEME_RECORDED_COMMAND_KIND(SetDepthTestEnable)
  FEME_RECORDED_COMMAND_KIND(SetDepthWriteEnable)
  FEME_RECORDED_COMMAND_KIND(SetDepthCompareOp)
  FEME_RECORDED_COMMAND_KIND(SetDepthBoundsTestEnable)
  FEME_RECORDED_COMMAND_KIND(SetDepthBiasEnable)
  FEME_RECORDED_COMMAND_KIND(SetRasterizerDiscardEnable)
  FEME_RECORDED_COMMAND_KIND(SetPrimitiveRestartEnable)
  FEME_RECORDED_COMMAND_KIND(SetStencilTestEnable)
  FEME_RECORDED_COMMAND_KIND(SetStencilOp)
  FEME_RECORDED_COMMAND_KIND(SetPrimitiveTopology)
  FEME_RECORDED_COMMAND_KIND(SetLineWidth)
  FEME_RECORDED_COMMAND_KIND(SetLineStipple)
  FEME_RECORDED_COMMAND_KIND(SetDepthBias)
  FEME_RECORDED_COMMAND_KIND(SetDepthBounds)
  FEME_RECORDED_COMMAND_KIND(SetRenderingAttachmentLocations)
  FEME_RECORDED_COMMAND_KIND(SetRenderingInputAttachmentIndices)
  FEME_RECORDED_COMMAND_KIND(Draw)
  FEME_RECORDED_COMMAND_KIND(DrawIndexed)
  FEME_RECORDED_COMMAND_KIND(DrawIndirect)
  FEME_RECORDED_COMMAND_KIND(DrawIndexedIndirect)
  FEME_RECORDED_COMMAND_KIND(DrawIndirectCount)
  FEME_RECORDED_COMMAND_KIND(DrawIndexedIndirectCount)
  FEME_RECORDED_COMMAND_KIND(ClearColorImage)
  FEME_RECORDED_COMMAND_KIND(ClearDepthStencilImage)
  FEME_RECORDED_COMMAND_KIND(ClearAttachments)
  FEME_RECORDED_COMMAND_KIND(BlitImage)
  FEME_RECORDED_COMMAND_KIND(ResolveImage)
  FEME_RECORDED_COMMAND_KIND(DrawMeshTasks)
  FEME_RECORDED_COMMAND_KIND(DrawMeshTasksIndirect)
  FEME_RECORDED_COMMAND_KIND(DrawMeshTasksIndirectCount)
  FEME_RECORDED_COMMAND_KIND(BindTransformFeedbackBuffers)
  FEME_RECORDED_COMMAND_KIND(BeginTransformFeedback)
  FEME_RECORDED_COMMAND_KIND(EndTransformFeedback)
  FEME_RECORDED_COMMAND_KIND(DrawIndirectByteCount)
  FEME_RECORDED_COMMAND_KIND(AccelerationStructureOp)
  FEME_RECORDED_COMMAND_KIND(TraceRays)
  FEME_RECORDED_COMMAND_KIND(TraceRaysIndirect)
  FEME_RECORDED_COMMAND_KIND(TraceRaysIndirect2)
#undef FEME_RECORDED_COMMAND_KIND
  }
  return "<unknown RecordedCommand::Kind>";
}

/// Validates \p Count against `maxComputeWorkGroupCount`, per "Limits and
/// features": "must be checked both at pipeline creation and dispatch".
Error validateGroupCount(const PhysicalDeviceInfo *Info,
                         std::array<uint32_t, 3> Count) {
  if (!Info)
    return Error::success();
  const VkPhysicalDeviceLimits &Limits = Info->Properties.limits;
  if (Count[0] > Limits.maxComputeWorkGroupCount[0] ||
      Count[1] > Limits.maxComputeWorkGroupCount[1] ||
      Count[2] > Limits.maxComputeWorkGroupCount[2])
    return createStringError(inconvertibleErrorCode(),
                             "dispatch group count exceeds "
                             "maxComputeWorkGroupCount");
  return Error::success();
}

/// (roadmap C4c) `vkCmdSetCullModeEXT`'s payload, converted the same way
/// `GraphicsPipeline.cpp`'s (static, creation-time) `mapCullMode` converts
/// `VkPipelineRasterizationStateCreateInfo::cullMode` -- duplicated rather
/// than shared, since that function is file-local to GraphicsPipeline.cpp
/// and a dynamic-state setter has no `Error` return to report an
/// unrecognized value through (matching `VK_EXT_extended_dynamic_state`'s
/// own contract: `vkCmdSetCullModeEXT` cannot fail).
feme::graphics::CullMode toCullMode(VkCullModeFlags Cull) {
  switch (Cull) {
  case VK_CULL_MODE_FRONT_BIT:
    return feme::graphics::CullMode::Front;
  case VK_CULL_MODE_BACK_BIT:
    return feme::graphics::CullMode::Back;
  case VK_CULL_MODE_FRONT_AND_BACK:
    return feme::graphics::CullMode::FrontAndBack;
  case VK_CULL_MODE_NONE:
  default:
    return feme::graphics::CullMode::None;
  }
}

feme::graphics::FrontFace toFrontFace(VkFrontFace Front) {
  return Front == VK_FRONT_FACE_CLOCKWISE
             ? feme::graphics::FrontFace::Clockwise
             : feme::graphics::FrontFace::CounterClockwise;
}

/// (roadmap C4c) `vkCmdSetDepthCompareOpEXT`'s payload, converted the same
/// way `GraphicsPipeline.cpp`'s (static) `mapCompareOp` converts
/// `VkPipelineDepthStencilStateCreateInfo::depthCompareOp` -- see
/// `toCullMode`'s comment on why this is a duplicate rather than a shared
/// helper. An unrecognized value (impossible from a conformant caller)
/// falls back to `Always`, matching every comparison passing.
feme::graphics::CompareOp toCompareOp(VkCompareOp Op) {
  switch (Op) {
  case VK_COMPARE_OP_NEVER:
    return feme::graphics::CompareOp::Never;
  case VK_COMPARE_OP_LESS:
    return feme::graphics::CompareOp::Less;
  case VK_COMPARE_OP_EQUAL:
    return feme::graphics::CompareOp::Equal;
  case VK_COMPARE_OP_LESS_OR_EQUAL:
    return feme::graphics::CompareOp::LessEqual;
  case VK_COMPARE_OP_GREATER:
    return feme::graphics::CompareOp::Greater;
  case VK_COMPARE_OP_NOT_EQUAL:
    return feme::graphics::CompareOp::NotEqual;
  case VK_COMPARE_OP_GREATER_OR_EQUAL:
    return feme::graphics::CompareOp::GreaterEqual;
  case VK_COMPARE_OP_ALWAYS:
  default:
    return feme::graphics::CompareOp::Always;
  }
}

/// (roadmap C4c) `vkCmdSetStencilOpEXT`'s payload, converted the same way
/// `GraphicsPipeline.cpp`'s (static) `mapStencilOp` converts a
/// `VkStencilOpState`'s op fields -- see `toCullMode`'s comment.
feme::graphics::StencilOp toStencilOp(VkStencilOp Op) {
  switch (Op) {
  case VK_STENCIL_OP_ZERO:
    return feme::graphics::StencilOp::Zero;
  case VK_STENCIL_OP_REPLACE:
    return feme::graphics::StencilOp::Replace;
  case VK_STENCIL_OP_INCREMENT_AND_CLAMP:
    return feme::graphics::StencilOp::IncrementClamp;
  case VK_STENCIL_OP_DECREMENT_AND_CLAMP:
    return feme::graphics::StencilOp::DecrementClamp;
  case VK_STENCIL_OP_INVERT:
    return feme::graphics::StencilOp::Invert;
  case VK_STENCIL_OP_INCREMENT_AND_WRAP:
    return feme::graphics::StencilOp::IncrementWrap;
  case VK_STENCIL_OP_DECREMENT_AND_WRAP:
    return feme::graphics::StencilOp::DecrementWrap;
  case VK_STENCIL_OP_KEEP:
  default:
    return feme::graphics::StencilOp::Keep;
  }
}

/// (roadmap C4c) `vkCmdSetPrimitiveTopologyEXT`'s payload, converted the
/// same triangle-class-only way `GraphicsPipeline.cpp`'s (static)
/// `mapTopology` converts `VkPipelineInputAssemblyStateCreateInfo::
/// topology` -- see `toCullMode`'s comment on why this is a duplicate.
/// `std::nullopt` here means "outside the triangle class this executor
/// implements"; see `DynamicGraphicsState::Topology`'s own comment on why
/// that is only ever a defensive case, never one a conformant caller
/// actually reaches.
std::optional<feme::graphics::PrimitiveTopology>
toDynamicTopology(VkPrimitiveTopology Topology) {
  switch (Topology) {
  case VK_PRIMITIVE_TOPOLOGY_POINT_LIST:
    return feme::graphics::PrimitiveTopology::PointList;
  case VK_PRIMITIVE_TOPOLOGY_LINE_LIST:
    return feme::graphics::PrimitiveTopology::LineList;
  case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP:
    return feme::graphics::PrimitiveTopology::LineStrip;
  case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST:
    return feme::graphics::PrimitiveTopology::TriangleList;
  case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP:
    return feme::graphics::PrimitiveTopology::TriangleStrip;
  case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN:
    return feme::graphics::PrimitiveTopology::TriangleFan;
  default:
    return std::nullopt;
  }
}

/// One currently-bound `VkDescriptorSet` slot, as `vkCmdBindDescriptorSets`
/// leaves it (see "Descriptor Model"): the set itself and the dynamic
/// offsets supplied for it in that call, consumed in ascending
/// (set, binding) order by `buildBoundResources` below.
struct BoundSetState {
  DescriptorSet *Set = nullptr;
  std::vector<uint32_t> DynamicOffsets;
};

/// Owns the descriptor arrays `buildBoundResources` materializes,
/// referenced by `Bindings`' `llvm::ArrayRef`s. Kept alive for exactly as
/// long as the dispatch that consumes them runs.
struct MaterializedBoundResources {
  std::vector<std::vector<feme::cpu::FemeDescriptor>> Storage;
  std::vector<feme::cpu::BoundResourceBinding> Bindings;
  std::vector<std::vector<feme::cpu::FemeImageDescriptor>> ImageStorage;
  std::vector<feme::cpu::BoundImageBinding> ImageBindings;
  std::vector<std::vector<feme::cpu::FemeSamplerDescriptor>> SamplerStorage;
  std::vector<feme::cpu::BoundSamplerBinding> SamplerBindings;

  /// (Roadmap E23) Per-texel RGBA8 storage `materializeImageDescriptor`
  /// decodes an ASTC LDR-format image into, since the CPU runtime
  /// (feme/runtime/CPU/FeMeRuntimeCPU.c) has no block-compressed case of
  /// its own. Element order has no relationship to `ImageStorage`'s; a
  /// descriptor's `Dst.Data` simply points into whichever entry here
  /// backs it. `std::vector`'s move (on this outer vector's own growth)
  /// never invalidates a pointer into an inner vector's buffer, so an
  /// already-materialized descriptor stays valid regardless of how many
  /// more entries are appended afterward.
  std::vector<std::vector<uint8_t>> DecodedImageStorage;
  std::vector<std::vector<feme::cpu::FemeImageSubresourceLayout>>
      DecodedImageLayoutStorage;

  /// (Roadmap H7b) Per-mip `FemeImageSubresourceLayout` tables
  /// `materializeImageDescriptor` builds for a view whose
  /// `baseArrayLayer` is nonzero: `Image::mipLayouts()`'s own shared
  /// table always describes array layer 0, so a nonzero base layer needs
  /// its own copy with each entry's `Offset` shifted by `BaseArrayLayer *
  /// SlicePitch` (the same per-layer addressing `Image::texelPointer`
  /// already uses) rather than a pointer directly into the shared table.
  /// Kept alive the same way `DecodedImageLayoutStorage` is -- see that
  /// field's own comment.
  std::vector<std::vector<feme::cpu::FemeImageSubresourceLayout>>
      ArrayLayerAdjustedMipLayoutStorage;

  /// (roadmap L228(j)) Owned copies of each inline-uniform-block binding's
  /// byte blob, taken from `DescriptorSet::inlineUniformBlockData`'s own
  /// snapshot-under-lock return. Needed because that accessor now returns
  /// a `std::vector<uint8_t>` by value (a lock-protected copy, not a live
  /// `ArrayRef` into the `DescriptorSet`'s own storage -- see Descriptor.h's
  /// class comment): a `Kind::Raw` descriptor's `Dst.Data` must point at
  /// something that outlives `buildBoundResources` itself, so the copy is
  /// kept here rather than in that function's own local variable.
  std::vector<std::vector<uint8_t>> InlineUniformBlockStorage;

  /// (roadmap J5) The 64-bit device address behind each
  /// acceleration-structure descriptor: the SPIR-V importer reads such a
  /// binding as a read-only buffer holding that address (see
  /// SPIRVRayLowering.cpp), so its `Kind::Raw` descriptor points here.
  std::vector<std::vector<uint64_t>> AccelerationStructureAddressStorage;
};

/// (roadmap J5) The inline-ray-query context one dispatch or draw passes as
/// `RayContext`. Holds the device's address registry shared lock for its
/// whole lifetime, so every structure a query resolves stays live while the
/// work runs. Nothing the work does may take the registry lock again.
class RayQueryBinding {
public:
  explicit RayQueryBinding(Device &Dev)
      : Scope(Dev.getAddressRegistry()), Resolver(Scope), Context(&Resolver) {}
  const feme::cpu::FemeRayContext *get() const { return Context.get(); }

private:
  DeviceAddressRegistry::ReadScope Scope;
  RegistryAddressResolver Resolver;
  feme::raytracing::RayQueryContext Context;
};

/// The per-texel RGBA8 image a `decodeASTCImageForSampling` call produces:
/// decoded texel bytes plus the per-texel `FemeImageSubresourceLayout`
/// table describing them, both owned by whichever
/// `MaterializedBoundResources` storage vector they get moved into.
struct DecodedASTCImage {
  std::vector<uint8_t> Texels;
  std::vector<feme::cpu::FemeImageSubresourceLayout> MipLayouts;
};

/// (Roadmap L125(p)) Decodes mip levels `[BaseMip, BaseMip + LevelCount)`
/// and slices `[BaseSlice, BaseSlice + SliceCount)` (an array-layer range
/// for `Texture2DArray`/`TextureCube(Array)`, or a depth-slice range for
/// `Texture3D` -- see `Image::blockPointer`'s own "ArrayLayer + Z" comment
/// for why a single slice index suffices either way) of ASTC LDR-format
/// image \p Img into a per-texel RGBA8 buffer `feme::vulkan::decodeASTCBlock`
/// produces one block at a time -- the "bridge the
/// image-descriptor-materialization path back into ASTCDecode.h" option
/// roadmap E23's own text describes, chosen over porting a second decoder
/// into the CPU runtime (feme/runtime/CPU/FeMeRuntimeCPU.c) since that
/// runtime's existing `R8G8B8A8_UNORM`/`_UNORM_SRGB` unpack path already
/// reads exactly this shape of data unmodified. Widened from E23's
/// original single-slice (`BaseSlice == 0`, `SliceCount == 1`) scope by
/// roadmap L125(p): each level's `SlicePitch`-sized chunk is laid out
/// consecutively per slice, exactly like a physical `Image`'s own
/// `computeSubresourceLayouts` table, so the CPU runtime's existing
/// `Layer * SlicePitch`/`Z * SlicePitch` addressing (`femeRTFetchTexel2D`/
/// `femeRTFetchTexel3D`) already picks the right slice with no runtime
/// change needed.
DecodedASTCImage decodeASTCImageForSampling(const Image *Img, uint32_t BaseMip,
                                            uint32_t LevelCount,
                                            uint32_t BaseSlice,
                                            uint32_t SliceCount, bool Is3D) {
  DecodedASTCImage Result;
  uint32_t BlockW = blockWidth(Img->format());
  uint32_t BlockH = blockHeight(Img->format());

  // First pass: lay out every level's offset/pitch so `Texels` can be
  // allocated once, rather than grown level by level. `SlicePitch` here is
  // one slice's own size; a level's total size is
  // `SlicePitch * LevelSliceCounts[L]` since every slice of that level is
  // stored back to back. For a `Texture3D` (`Is3D`), a mip level's own
  // depth halves per level (matching `computeSubresourceLayouts`'s own
  // per-level `LevelDepth` -- the caller's single `SliceCount` is only the
  // *base* level's depth, so reusing it for every level here would read
  // out of bounds on any level below the first); every other dimension
  // keeps a constant slice count (an array layer count) across all mips.
  std::vector<std::pair<uint32_t, uint32_t>> LevelExtents(LevelCount);
  std::vector<uint32_t> LevelSliceCounts(LevelCount);
  Result.MipLayouts.resize(LevelCount);
  uint64_t Offset = 0;
  for (uint32_t L = 0; L != LevelCount; ++L) {
    uint32_t Level = BaseMip + L;
    uint32_t W = std::max(1u, Img->width() >> Level);
    uint32_t H = std::max(1u, Img->height() >> Level);
    LevelExtents[L] = {W, H};
    uint32_t LevelSliceCount =
        Is3D ? std::max(1u, Img->depth() >> Level) : SliceCount;
    LevelSliceCounts[L] = LevelSliceCount;
    uint64_t RowPitch = uint64_t(W) * 4;
    uint64_t SlicePitch = RowPitch * H;
    // A block-compressed format is never multisampled in real Vulkan (see
    // Image.cpp's `computeSubresourceLayouts` comment), so `SampleStride`
    // is always 0 here -- roadmap F8b started actually consulting this
    // field (`femeRTFetchTexel2D`, FeMeRuntimeCPU.c), which is what
    // surfaced this row's own pre-existing `SampleStride == SlicePitch`
    // mistake (harmless while the field went unread).
    Result.MipLayouts[L] = {Offset, RowPitch, SlicePitch, 0};
    Offset += SlicePitch * LevelSliceCount;
  }
  Result.Texels.resize(Offset);

  // Reused across every block decoded below, rather than reallocated per
  // block -- the same pattern `ImageOps.cpp`'s `runBlitImage` uses for its
  // own `decodeASTCBlock` calls.
  std::vector<uint8_t> BlockBuf(size_t(BlockW) * BlockH * 4);
  for (uint32_t L = 0; L != LevelCount; ++L) {
    auto [W, H] = LevelExtents[L];
    uint32_t BlocksX = (W + BlockW - 1) / BlockW;
    uint32_t BlocksY = (H + BlockH - 1) / BlockH;
    uint64_t RowPitch = Result.MipLayouts[L].RowPitch;
    uint64_t SlicePitch = Result.MipLayouts[L].SlicePitch;
    // A `Texture3D`'s own per-level depth (`LevelSliceCounts[L]`) may be
    // smaller than the base level's `SliceCount` -- only the in-bounds
    // slices of *this* level are decoded, matching `femeRTFetchTexel3D`'s
    // own `Z < LevelDepth` bounds check.
    for (uint32_t S = 0; S != LevelSliceCounts[L]; ++S) {
      uint8_t *SliceBase = Result.Texels.data() +
                           Result.MipLayouts[L].Offset + S * SlicePitch;
      uint32_t ArrayLayer = Is3D ? 0 : BaseSlice + S;
      uint32_t Z = Is3D ? BaseSlice + S : 0;
      for (uint32_t BY = 0; BY != BlocksY; ++BY) {
        for (uint32_t BX = 0; BX != BlocksX; ++BX) {
          const auto *Block = static_cast<const uint8_t *>(
              Img->blockPointer(BaseMip + L, ArrayLayer, BX, BY, Z));
          decodeASTCBlock(Block, BlockW, BlockH, BlockBuf.data());
          // A non-integer-multiple mip extent's rightmost/bottommost
          // block only partially covers the image -- copy just the
          // in-bounds rows/columns of it, per the specification's own "a
          // block may extend past the image edge" allowance.
          uint32_t CopyW = std::min(BlockW, W - BX * BlockW);
          uint32_t CopyH = std::min(BlockH, H - BY * BlockH);
          for (uint32_t Y = 0; Y != CopyH; ++Y) {
            uint8_t *DstRow = SliceBase +
                              uint64_t(BY * BlockH + Y) * RowPitch +
                              uint64_t(BX) * BlockW * 4;
            const uint8_t *SrcRow = &BlockBuf[size_t(Y) * BlockW * 4];
            std::memcpy(DstRow, SrcRow, size_t(CopyW) * 4);
          }
        }
      }
    }
  }
  return Result;
}

/// (Roadmap H8n) The BC analogue of `decodeASTCImageForSampling` above:
/// decodes mip levels `[BaseMip, BaseMip + LevelCount)` and slices
/// `[BaseSlice, BaseSlice + SliceCount)` (widened from H8n's original
/// single-slice scope by roadmap L125(p) -- see
/// `decodeASTCImageForSampling`'s own comment for the full rationale) of a
/// `VK_FORMAT_BC*`-format image into a per-texel buffer of
/// \p BytesPerTexel bytes each (1, 2, 4, or 8, per `bcSamplingTarget`),
/// one block at a time via `decodeBCBlock`. Reuses `DecodedASTCImage`'s
/// own two-field shape (decoded texel bytes plus a per-texel
/// `FemeImageSubresourceLayout` table) since nothing about it is
/// ASTC-specific.
DecodedASTCImage decodeBCImageForSampling(const Image *Img, uint32_t BaseMip,
                                          uint32_t LevelCount,
                                          uint32_t BytesPerTexel,
                                          uint32_t BaseSlice,
                                          uint32_t SliceCount, bool Is3D) {
  DecodedASTCImage Result;
  uint32_t BlockW = blockWidth(Img->format());
  uint32_t BlockH = blockHeight(Img->format());

  std::vector<std::pair<uint32_t, uint32_t>> LevelExtents(LevelCount);
  // See `decodeASTCImageForSampling`'s own comment: a `Texture3D`'s depth
  // halves per mip level, so its own per-level slice count must be
  // recomputed here rather than reusing the caller's single (base-level)
  // `SliceCount` for every level.
  std::vector<uint32_t> LevelSliceCounts(LevelCount);
  Result.MipLayouts.resize(LevelCount);
  uint64_t Offset = 0;
  for (uint32_t L = 0; L != LevelCount; ++L) {
    uint32_t Level = BaseMip + L;
    uint32_t W = std::max(1u, Img->width() >> Level);
    uint32_t H = std::max(1u, Img->height() >> Level);
    LevelExtents[L] = {W, H};
    uint32_t LevelSliceCount =
        Is3D ? std::max(1u, Img->depth() >> Level) : SliceCount;
    LevelSliceCounts[L] = LevelSliceCount;
    uint64_t RowPitch = uint64_t(W) * BytesPerTexel;
    uint64_t SlicePitch = RowPitch * H;
    Result.MipLayouts[L] = {Offset, RowPitch, SlicePitch, 0};
    Offset += SlicePitch * LevelSliceCount;
  }
  Result.Texels.resize(Offset);

  std::vector<uint8_t> BlockBuf(size_t(BlockW) * BlockH * BytesPerTexel);
  for (uint32_t L = 0; L != LevelCount; ++L) {
    auto [W, H] = LevelExtents[L];
    uint32_t BlocksX = (W + BlockW - 1) / BlockW;
    uint32_t BlocksY = (H + BlockH - 1) / BlockH;
    uint64_t RowPitch = Result.MipLayouts[L].RowPitch;
    uint64_t SlicePitch = Result.MipLayouts[L].SlicePitch;
    for (uint32_t S = 0; S != LevelSliceCounts[L]; ++S) {
      uint8_t *SliceBase = Result.Texels.data() +
                           Result.MipLayouts[L].Offset + S * SlicePitch;
      uint32_t ArrayLayer = Is3D ? 0 : BaseSlice + S;
      uint32_t Z = Is3D ? BaseSlice + S : 0;
      for (uint32_t BY = 0; BY != BlocksY; ++BY) {
        for (uint32_t BX = 0; BX != BlocksX; ++BX) {
          const auto *Block = static_cast<const uint8_t *>(
              Img->blockPointer(BaseMip + L, ArrayLayer, BX, BY, Z));
          decodeBCBlock(Img->format(), Block, BlockBuf.data());
          // A non-integer-multiple mip extent's rightmost/bottommost block
          // only partially covers the image -- copy just the in-bounds
          // rows/columns of it, mirroring `decodeASTCImageForSampling`'s
          // own handling of the same case.
          uint32_t CopyW = std::min(BlockW, W - BX * BlockW);
          uint32_t CopyH = std::min(BlockH, H - BY * BlockH);
          for (uint32_t Y = 0; Y != CopyH; ++Y) {
            uint8_t *DstRow = SliceBase +
                              uint64_t(BY * BlockH + Y) * RowPitch +
                              uint64_t(BX) * BlockW * BytesPerTexel;
            const uint8_t *SrcRow =
                &BlockBuf[size_t(Y) * BlockW * BytesPerTexel];
            std::memcpy(DstRow, SrcRow, size_t(CopyW) * BytesPerTexel);
          }
        }
      }
    }
  }
  return Result;
}

/// (Roadmap H8j) The ETC2/EAC analogue of `decodeBCImageForSampling`
/// above: decodes mip levels `[BaseMip, BaseMip + LevelCount)` and slices
/// `[BaseSlice, BaseSlice + SliceCount)` (widened from H8j's original
/// single-slice scope by roadmap L125(p), mirroring the BC/ASTC bridges'
/// own widening) of a `VK_FORMAT_ETC2_*`/`VK_FORMAT_EAC_*`-format image
/// into a per-texel buffer of \p BytesPerTexel bytes each, one block at a
/// time via `decodeETC2FormatBlock`. Reuses `DecodedASTCImage`'s own
/// two-field shape since nothing about it is ASTC-specific.
DecodedASTCImage decodeETC2ImageForSampling(const Image *Img,
                                            uint32_t BaseMip,
                                            uint32_t LevelCount,
                                            uint32_t BytesPerTexel,
                                            uint32_t BaseSlice,
                                            uint32_t SliceCount, bool Is3D) {
  DecodedASTCImage Result;
  uint32_t BlockW = blockWidth(Img->format());
  uint32_t BlockH = blockHeight(Img->format());

  std::vector<std::pair<uint32_t, uint32_t>> LevelExtents(LevelCount);
  // See `decodeASTCImageForSampling`'s own comment: a `Texture3D`'s depth
  // halves per mip level, so its own per-level slice count must be
  // recomputed here rather than reusing the caller's single (base-level)
  // `SliceCount` for every level.
  std::vector<uint32_t> LevelSliceCounts(LevelCount);
  Result.MipLayouts.resize(LevelCount);
  uint64_t Offset = 0;
  for (uint32_t L = 0; L != LevelCount; ++L) {
    uint32_t Level = BaseMip + L;
    uint32_t W = std::max(1u, Img->width() >> Level);
    uint32_t H = std::max(1u, Img->height() >> Level);
    LevelExtents[L] = {W, H};
    uint32_t LevelSliceCount =
        Is3D ? std::max(1u, Img->depth() >> Level) : SliceCount;
    LevelSliceCounts[L] = LevelSliceCount;
    uint64_t RowPitch = uint64_t(W) * BytesPerTexel;
    uint64_t SlicePitch = RowPitch * H;
    Result.MipLayouts[L] = {Offset, RowPitch, SlicePitch, 0};
    Offset += SlicePitch * LevelSliceCount;
  }
  Result.Texels.resize(Offset);

  std::vector<uint8_t> BlockBuf(size_t(BlockW) * BlockH * BytesPerTexel);
  for (uint32_t L = 0; L != LevelCount; ++L) {
    auto [W, H] = LevelExtents[L];
    uint32_t BlocksX = (W + BlockW - 1) / BlockW;
    uint32_t BlocksY = (H + BlockH - 1) / BlockH;
    uint64_t RowPitch = Result.MipLayouts[L].RowPitch;
    uint64_t SlicePitch = Result.MipLayouts[L].SlicePitch;
    for (uint32_t S = 0; S != LevelSliceCounts[L]; ++S) {
      uint8_t *SliceBase = Result.Texels.data() +
                           Result.MipLayouts[L].Offset + S * SlicePitch;
      uint32_t ArrayLayer = Is3D ? 0 : BaseSlice + S;
      uint32_t Z = Is3D ? BaseSlice + S : 0;
      for (uint32_t BY = 0; BY != BlocksY; ++BY) {
        for (uint32_t BX = 0; BX != BlocksX; ++BX) {
          const auto *Block = static_cast<const uint8_t *>(
              Img->blockPointer(BaseMip + L, ArrayLayer, BX, BY, Z));
          decodeETC2FormatBlock(Img->format(), Block, BlockBuf.data());
          // A non-integer-multiple mip extent's rightmost/bottommost block
          // only partially covers the image -- copy just the in-bounds
          // rows/columns of it, mirroring `decodeBCImageForSampling`'s own
          // handling of the same case.
          uint32_t CopyW = std::min(BlockW, W - BX * BlockW);
          uint32_t CopyH = std::min(BlockH, H - BY * BlockH);
          for (uint32_t Y = 0; Y != CopyH; ++Y) {
            uint8_t *DstRow = SliceBase +
                              uint64_t(BY * BlockH + Y) * RowPitch +
                              uint64_t(BX) * BlockW * BytesPerTexel;
            const uint8_t *SrcRow =
                &BlockBuf[size_t(Y) * BlockW * BytesPerTexel];
            std::memcpy(DstRow, SrcRow, size_t(CopyW) * BytesPerTexel);
          }
        }
      }
    }
  }
  return Result;
}

/// Resolves one `VkImageView` binding into the `feme::cpu::
/// FemeImageDescriptor` a compiled stage's image heap holds (V5's remaining
/// deviation, now closed by roadmap R30's SPIR-V image lowering), or leaves
/// \p Dst zero-filled -- an empty image, which every runtime helper reads
/// as the robust all-zero result -- when the binding names something the
/// shader-side image path cannot address.
///
/// A view's mip subrange is expressed by handing the shader a *slice* of
/// the image's own mip-layout table while keeping `Data` at the image base:
/// a `FemeImageSubresourceLayout::Offset` is relative to that base, so the
/// view's base level simply becomes level 0 of the descriptor.
/// `baseArrayLayer > 0` has no such expression -- the layer offset differs
/// per mip level, and the ABI has no base-layer field -- so it, like every
/// non-2D view, is left unwritten rather than silently addressed as layer 0
/// (see FeMeVulkanDesign.md's V5 status note).
///
/// Roadmap E23: an ASTC LDR-format image is decoded whole (every sampled
/// mip level, and -- since roadmap L125(p) -- every sampled array
/// layer/depth slice) into `Result`'s own per-texel RGBA8 storage before
/// this function returns, and \p Dst points into *that* rather than
/// \p Img's own raw block-compressed bytes -- the CPU runtime
/// (feme/runtime/CPU/FeMeRuntimeCPU.c) that eventually reads \p Dst has no
/// block-compressed case of its own (see this file's header comment), so a
/// shader-visible descriptor must already be decoded before it gets there.
/// An HDR ASTC format (`feme::cpu::isASTCLdrFormat` false) is left
/// unsupported the same "reads as all-zero" way it already was -- outside
/// this row's own LDR-only scope (`decodeASTCBlockHDR`'s float-producing
/// interface does not fit this RGBA8 bridge).
/// (Roadmap L125(d)) Resolves one `VkImageViewCreateInfo::components`
/// mapping to a packed `feme::cpu::FemeImageDescriptor::Swizzle` word.
/// `VkComponentSwizzle` and `feme::cpu::ImageComponentSwizzle` share the
/// same numeric ordering (`Identity`/`Zero`/`One`/`R`/`G`/`B`/`A`, in that
/// order) by design, so this is a direct value cast, not a per-channel
/// remap -- see `ImageComponentSwizzle`'s own comment.
static uint32_t resolveImageSwizzle(const VkComponentMapping &Components) {
  auto Cast = [](VkComponentSwizzle Swizzle) {
    return static_cast<feme::cpu::ImageComponentSwizzle>(Swizzle);
  };
  return feme::cpu::packImageSwizzle(
      Cast(Components.r), Cast(Components.g), Cast(Components.b),
      Cast(Components.a));
}

/// (Roadmap L125(w), now `feme::image::compressedFormatBorderComponentMask`
/// -- WS1(b)) The component mask a `CLAMP_TO_BORDER` fallback should use
/// for \p Format's *own* channel count; see that function's own comment
/// for the full rationale. This thin forwarder exists so the two call
/// sites below need no further change.
static uint32_t
compressedFormatBorderComponentMask(feme::cpu::ResourceFormat Format) {
  return feme::image::compressedFormatBorderComponentMask(Format);
}

Error materializeImageDescriptor(const DescriptorImageBinding &Src,
                                 VkDescriptorType Type,
                                 MaterializedBoundResources &Result,
                                 feme::cpu::FemeImageDescriptor &Dst) {
  ImageView *View = Src.View;
  if (!View || !View->image() || !View->image()->isBound())
    return Error::success();
  Image *Img = View->image();
  // (Roadmap H7b) `Texture2DArray`/`TextureCube`/`TextureCubeArray` all
  // address an ordinary 2D-array-shaped physical `Image` the identical
  // way `Texture2D` does -- the "array of faces" a cube(array) view
  // names is purely a view-level convention over consecutive array
  // layers (see `RenderPass.cpp`'s `resolveAttachmentView`, which
  // already relies on exactly this for render-target attachments) -- so
  // the same per-layer addressing below covers all four uniformly.
  // (Roadmap H19c) `Texture1D` needs no addressing changes below: a 1D
  // image always has `Height == Depth == 1` and a single array layer
  // (`Texture1D`, not `Texture1DArray`), so it falls straight through
  // the same per-layer logic `Texture2D` already uses. `Texture3D` also
  // falls through the same layer logic unchanged (`Image::arrayLayers()`
  // is always 1 for a 3D image per the Vulkan spec), but its depth
  // slices use `SlicePitch` the same way `Texture2DArray`'s layers do
  // (see `Image.cpp`'s own `computeSubresourceLayouts`), so only
  // `Dst.Depth` below needs a 3D-specific value; the CPU runtime's own
  // `femeRTFetchTexel3D`/`femeRTStoreTexel3D` (`FeMeRuntimeCPU.c`) do the
  // rest.
  // (Roadmap H19e) `Texture1DArray` likewise needs no addressing changes
  // here: like `Texture2DArray`, it has `Height == Depth == 1` but
  // (potentially) more than one array layer, so it falls straight
  // through the same per-layer logic below unchanged -- only the CPU
  // runtime's own `femeRTFetchTexel1DArray`/`femeRTStoreTexel1DArray`
  // (`FeMeRuntimeCPU.c`) needed a new, narrower (X-only spatial)
  // coordinate shape, not this function. Multisampled dimensions stay
  // out of scope here.
  switch (View->dimension()) {
  case feme::cpu::ImageDimension::Texture1D:
  case feme::cpu::ImageDimension::Texture1DArray:
  case feme::cpu::ImageDimension::Texture2D:
  case feme::cpu::ImageDimension::Texture2DArray:
  case feme::cpu::ImageDimension::Texture3D:
  case feme::cpu::ImageDimension::TextureCube:
  case feme::cpu::ImageDimension::TextureCubeArray:
    break;
  default:
    return Error::success();
  }

  const VkImageSubresourceRange &Range = View->range();
  // (WS1(b)) The clamp/sentinel-resolution logic below, and the
  // width/height/depth-per-mip computation that follows it, are the
  // "normalized image-view materialization" `feme::image::
  // resolveImageViewExtent` now implements as a plain function of the
  // image's own geometry -- see that function's own comment. Its
  // `kRemainingImageViewExtent` shares `VK_REMAINING_MIP_LEVELS`/
  // `VK_REMAINING_ARRAY_LAYERS`'s numeric value, so `Range`'s fields pass
  // straight through unchanged.
  bool ViewIsTexture3D = View->dimension() == feme::cpu::ImageDimension::Texture3D;
  feme::image::ImageViewExtent Extent = feme::image::resolveImageViewExtent(
      Img->width(), Img->height(), Img->depth(), Img->mipLevels(),
      Img->arrayLayers(), ViewIsTexture3D, Range.baseMipLevel,
      Range.levelCount, Range.baseArrayLayer, Range.layerCount);
  if (!Extent.Valid)
    return Error::success();
  uint32_t LayerCount = Extent.ArrayLayers;
  uint32_t LevelCount = Extent.MipLevels;

  Dst.Dimension = static_cast<uint32_t>(View->dimension());
  Dst.Width = Extent.Width;
  Dst.Height = Extent.Height;
  Dst.Depth = Extent.Depth;
  Dst.MipLevels = LevelCount;
  Dst.ArrayLayers = LayerCount;
  Dst.PlaneCount = 1;
  Dst.SampleCount = Img->sampleCount();
  Dst.Flags = isReadOnlyDescriptorType(Type) ? feme::cpu::FEME_IMAGE_SAMPLED
                                             : feme::cpu::FEME_IMAGE_STORAGE;
  // (Roadmap L125(d)) Only meaningful for a synthesized border color
  // today (`femeRTFetchTexel2D`/`femeRTFetchTexel3D`, FeMeRuntimeCPU.c) --
  // an in-bounds texel fetch does not yet apply it (see
  // `feme::cpu::FemeImageDescriptor::Swizzle`'s own comment), but every
  // format branch below shares this one assignment either way.
  Dst.Swizzle = resolveImageSwizzle(View->components());

  // (Roadmap L125(p)) The decoded formats below (ASTC/BC/ETC2) all
  // address their own physical `Image` storage by a single "slice" index
  // that is an array layer for every dimension except `Texture3D`, whose
  // one array layer instead spans multiple depth slices (see
  // `Image::blockPointer`'s own "ArrayLayer + Z" comment) -- compute that
  // shared (BaseSlice, SliceCount, Is3D) triple once here rather than
  // duplicating the `Texture3D` special case in all three decode calls.
  bool IsDecodedImage3D = ViewIsTexture3D;
  uint32_t DecodeBaseSlice = IsDecodedImage3D ? 0 : Range.baseArrayLayer;
  uint32_t DecodeSliceCount = IsDecodedImage3D ? Dst.Depth : LayerCount;

  if (View->conversion()) {
    auto Decoded = decodeYcbcrImageForSampling(
        *Img, Range.baseMipLevel, Range.baseArrayLayer, *View->conversion());
    if (!Decoded)
      return Decoded.takeError();
    Result.DecodedImageStorage.push_back(std::move(Decoded->Texels));
    Result.DecodedImageLayoutStorage.push_back(std::move(Decoded->MipLayouts));
    Dst.Data = Result.DecodedImageStorage.back().data();
    Dst.SizeInBytes = Result.DecodedImageStorage.back().size();
    Dst.Format =
        static_cast<uint32_t>(feme::cpu::ResourceFormat::R32G32B32A32_FLOAT);
    Dst.MipLayouts = Result.DecodedImageLayoutStorage.back().data();
    Dst.MipLayoutCount = 1;
    return Error::success();
  }

  if (feme::cpu::isYcbcrFormat(Img->format())) {
    unsigned Plane = Range.aspectMask == VK_IMAGE_ASPECT_PLANE_2_BIT   ? 2
                     : Range.aspectMask == VK_IMAGE_ASPECT_PLANE_1_BIT ? 1
                                                                       : 0;
    if (!(Range.aspectMask &
          (VK_IMAGE_ASPECT_PLANE_0_BIT | VK_IMAGE_ASPECT_PLANE_1_BIT |
           VK_IMAGE_ASPECT_PLANE_2_BIT)) ||
        Plane >= Img->planeCount())
      return createStringError(
          inconvertibleErrorCode(),
          "a multi-planar color view requires a YCbCr conversion");
    if (Plane) {
      Dst.Width = (Dst.Width + 1) / 2;
      Dst.Height = (Dst.Height + 1) / 2;
    }
    Result.ArrayLayerAdjustedMipLayoutStorage.push_back(
        {Img->planeLayouts()[Plane]});
    Dst.Data = Img->dataForRange(0, Img->sizeInBytes());
    Dst.SizeInBytes = Img->sizeInBytes();
    Dst.Format = static_cast<uint32_t>(View->format());
    Dst.MipLayouts = Result.ArrayLayerAdjustedMipLayoutStorage.back().data();
    Dst.MipLayoutCount = 1;
    return Error::success();
  }

  if (feme::cpu::isASTCLdrFormat(Img->format())) {
    DecodedASTCImage Decoded = decodeASTCImageForSampling(
        Img, Range.baseMipLevel, LevelCount, DecodeBaseSlice,
        DecodeSliceCount, IsDecodedImage3D);
    Result.DecodedImageStorage.push_back(std::move(Decoded.Texels));
    Result.DecodedImageLayoutStorage.push_back(std::move(Decoded.MipLayouts));
    Dst.Data = Result.DecodedImageStorage.back().data();
    Dst.SizeInBytes = Result.DecodedImageStorage.back().size();
    Dst.Format = static_cast<uint32_t>(
        isASTCSRGBFormat(Img->format())
            ? feme::cpu::ResourceFormat::R8G8B8A8_UNORM_SRGB
            : feme::cpu::ResourceFormat::R8G8B8A8_UNORM);
    Dst.MipLayouts = Result.DecodedImageLayoutStorage.back().data();
    Dst.MipLayoutCount = LevelCount;
    return Error::success();
  }

  if (feme::cpu::isBCFormat(Img->format())) {
    BCSamplingTarget Target = bcSamplingTarget(Img->format());
    DecodedASTCImage Decoded = decodeBCImageForSampling(
        Img, Range.baseMipLevel, LevelCount, Target.BytesPerTexel,
        DecodeBaseSlice, DecodeSliceCount, IsDecodedImage3D);
    Result.DecodedImageStorage.push_back(std::move(Decoded.Texels));
    Result.DecodedImageLayoutStorage.push_back(std::move(Decoded.MipLayouts));
    Dst.Data = Result.DecodedImageStorage.back().data();
    Dst.SizeInBytes = Result.DecodedImageStorage.back().size();
    Dst.Format = static_cast<uint32_t>(Target.Format);
    Dst.MipLayouts = Result.DecodedImageLayoutStorage.back().data();
    Dst.MipLayoutCount = LevelCount;
    Dst.BorderComponentMask =
        compressedFormatBorderComponentMask(Img->format());
    return Error::success();
  }

  if (feme::cpu::isETC2Format(Img->format())) {
    ETC2SamplingTarget Target = etc2SamplingTarget(Img->format());
    DecodedASTCImage Decoded = decodeETC2ImageForSampling(
        Img, Range.baseMipLevel, LevelCount, Target.BytesPerTexel,
        DecodeBaseSlice, DecodeSliceCount, IsDecodedImage3D);
    Result.DecodedImageStorage.push_back(std::move(Decoded.Texels));
    Result.DecodedImageLayoutStorage.push_back(std::move(Decoded.MipLayouts));
    Dst.Data = Result.DecodedImageStorage.back().data();
    Dst.SizeInBytes = Result.DecodedImageStorage.back().size();
    Dst.Format = static_cast<uint32_t>(Target.Format);
    Dst.MipLayouts = Result.DecodedImageLayoutStorage.back().data();
    Dst.MipLayoutCount = LevelCount;
    Dst.BorderComponentMask =
        compressedFormatBorderComponentMask(Img->format());
    return Error::success();
  }

  // (Roadmap H46) Resolved through the range-aware accessor, not
  // `data()`, for the same "fail safe, not silently wrong" reason every
  // other migrated site has: `isBound()` only guarantees the image has
  // *some* bound range today (always the whole image, per `bindWhole`),
  // not that `[0, sizeInBytes())` is a single contiguous one -- the same
  // early-return-on-invalid-state idiom this function already uses for
  // every other unsupported shape above applies here too, producing no
  // descriptor rather than one pointing at an unbound gap.
  void *Data = Img->dataForRange(0, Img->sizeInBytes());
  if (!Data)
    return Error::success();
  Dst.Data = Data;
  Dst.SizeInBytes = Img->sizeInBytes();
  Dst.Format = static_cast<uint32_t>(View->format());
  if (Range.baseArrayLayer == 0) {
    Dst.MipLayouts = Img->mipLayouts().data() + Range.baseMipLevel;
  } else {
    // A nonzero base layer shifts row 0/slice 0/sample 0 of every mip
    // level by `BaseArrayLayer * SlicePitch` -- the same per-layer
    // offset `Image::texelPointer` computes -- so the shared
    // `Img->mipLayouts()` table (which always describes layer 0) can't
    // be pointed into directly; build an adjusted copy instead.
    std::vector<feme::cpu::FemeImageSubresourceLayout> Adjusted(
        Img->mipLayouts().begin() + Range.baseMipLevel,
        Img->mipLayouts().begin() + Range.baseMipLevel + LevelCount);
    for (feme::cpu::FemeImageSubresourceLayout &L : Adjusted)
      L.Offset += uint64_t(Range.baseArrayLayer) * L.SlicePitch;
    Result.ArrayLayerAdjustedMipLayoutStorage.push_back(std::move(Adjusted));
    Dst.MipLayouts = Result.ArrayLayerAdjustedMipLayoutStorage.back().data();
  }
  Dst.MipLayoutCount = LevelCount;
  return Error::success();
}

/// Builds the image and sampler descriptor arrays one binding of a bound
/// set resolves to. A `COMBINED_IMAGE_SAMPLER` contributes to *both*, at
/// the same (set, binding) identity: FeMe keeps the two descriptors
/// separate throughout (see FeMeGraphicsDesign.md's "Combined image
/// samplers remain two logical descriptors paired by lowering"), and the
/// compiled stage asks for whichever class its own reflection named.
Error buildImageAndSamplerBinding(uint32_t SetIdx,
                                  const DescriptorSetLayoutBinding &BindingDecl,
                                  llvm::ArrayRef<DescriptorImageBinding> Array,
                                  MaterializedBoundResources &Result) {
  if (isImageDescriptorType(BindingDecl.Type)) {
    std::vector<feme::cpu::FemeImageDescriptor> Descriptors(Array.size());
    for (size_t J = 0; J != Array.size(); ++J)
      if (Error E = materializeImageDescriptor(Array[J], BindingDecl.Type,
                                               Result, Descriptors[J]))
        return E;
    Result.ImageStorage.push_back(std::move(Descriptors));
    Result.ImageBindings.push_back(feme::cpu::BoundImageBinding{
        SetIdx, BindingDecl.Binding, Result.ImageStorage.back()});
  }

  if (!isSamplerDescriptorType(BindingDecl.Type))
    return Error::success();
  std::vector<feme::cpu::FemeSamplerDescriptor> Samplers(Array.size());
  for (size_t J = 0; J != Array.size(); ++J)
    if (Array[J].Samp)
      Samplers[J] = Array[J].Samp->descriptor();
  Result.SamplerStorage.push_back(std::move(Samplers));
  Result.SamplerBindings.push_back(feme::cpu::BoundSamplerBinding{
      SetIdx, BindingDecl.Binding, Result.SamplerStorage.back()});
  return Error::success();
}

/// Builds the `FemeDescriptor` arrays a dispatch's currently bound
/// descriptor sets resolve to: one array per (set, binding) with a
/// non-empty declared array, applying a dynamic binding's offset from its
/// set's captured `DynamicOffsets` (see "Memory and Buffers": "Data =
/// memory allocation base + buffer binding offset + descriptor offset").
/// An unwritten array element, an unbound buffer, or an out-of-range
/// offset/range resolves to the all-zero (`Kind::None`) descriptor rather
/// than a wild pointer, per "Error Handling and Security".
Expected<MaterializedBoundResources>
buildBoundResources(llvm::ArrayRef<BoundSetState> BoundSets) {
  MaterializedBoundResources Result;
  for (uint32_t SetIdx = 0; SetIdx != BoundSets.size(); ++SetIdx) {
    const BoundSetState &State = BoundSets[SetIdx];
    if (!State.Set)
      continue;
    const DescriptorSetLayout &Layout = State.Set->getLayout();
    uint32_t DynamicOffsetCursor = 0;
    for (const DescriptorSetLayoutBinding &BindingDecl : Layout.bindings()) {
      if (isImageDescriptorType(BindingDecl.Type) ||
          isSamplerDescriptorType(BindingDecl.Type)) {
        std::vector<DescriptorImageBinding> ImageArray =
            State.Set->imageBindingArray(BindingDecl.Binding);
        if (!ImageArray.empty())
          if (Error E = buildImageAndSamplerBinding(SetIdx, BindingDecl,
                                                    ImageArray, Result))
            return std::move(E);
        continue;
      }
      // (Roadmap L180) An inline uniform block is a single descriptor --
      // unlike every other binding here, `BindingDecl.Count`/`Descriptor
      // Set::InlineUniformBlockBindings`' own array size is the block's
      // *byte size*, not an array-of-descriptors count -- backed by the
      // set's own captured byte blob (`DescriptorSet::
      // inlineUniformBlockData`) rather than a bound `Buffer`. The shader
      // side (SPIR-V/GLSL) sees it as an ordinary `Uniform`-storage-class
      // block, exactly like `VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER`, so it
      // resolves to the same read-only `Kind::Raw` descriptor shape one
      // does, just sourced from the blob directly instead of a bound
      // buffer's own memory.
      if (isInlineUniformBlockDescriptorType(BindingDecl.Type)) {
        std::vector<uint8_t> Blob =
            State.Set->inlineUniformBlockData(BindingDecl.Binding);
        if (Blob.empty())
          continue;
        // Keep the snapshot copy alive in `Result` itself (see
        // `InlineUniformBlockStorage`'s own comment) -- `Dst.Data` below
        // points into it, not into this function's own local `Blob`.
        Result.InlineUniformBlockStorage.push_back(std::move(Blob));
        std::vector<uint8_t> &Owned = Result.InlineUniformBlockStorage.back();
        std::vector<feme::cpu::FemeDescriptor> Descriptors(1);
        feme::cpu::FemeDescriptor &Dst = Descriptors[0];
        Dst.Data = Owned.data();
        Dst.SizeInBytes = Owned.size();
        Dst.Kind = static_cast<uint32_t>(feme::cpu::ResourceKind::Raw);
        Dst.Flags = 0; // Always read-only -- see isReadOnlyDescriptorType.
        Result.Storage.push_back(std::move(Descriptors));
        Result.Bindings.push_back(feme::cpu::BoundResourceBinding{
            SetIdx, BindingDecl.Binding, Result.Storage.back()});
        continue;
      }
      std::vector<DescriptorBufferBinding> Array =
          State.Set->bindingArray(BindingDecl.Binding);
      bool Dynamic = isDynamicDescriptorType(BindingDecl.Type);
      if (Array.empty())
        continue;

      // (roadmap J5) An acceleration structure is written as its backing
      // buffer range (Descriptor.cpp); the shader reads its device address,
      // which is that range's host address. A null or unbound structure
      // reads as address 0, which no query resolves.
      if (BindingDecl.Type == VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR) {
        std::vector<uint64_t> &Addresses =
            Result.AccelerationStructureAddressStorage.emplace_back(
                Array.size(), 0);
        std::vector<feme::cpu::FemeDescriptor> Descriptors(Array.size());
        for (size_t J = 0; J != Array.size(); ++J) {
          const DescriptorBufferBinding &Src = Array[J];
          if (Src.Buf && Src.Buf->isBound())
            if (void *Data = Src.Buf->dataForRange(Src.Offset, Src.Range))
              Addresses[J] = reinterpret_cast<uintptr_t>(Data);
          feme::cpu::FemeDescriptor &Dst = Descriptors[J];
          Dst.Data = &Addresses[J];
          Dst.SizeInBytes = sizeof(uint64_t);
          Dst.Kind = static_cast<uint32_t>(feme::cpu::ResourceKind::Raw);
          Dst.Flags = 0;
        }
        Result.Storage.push_back(std::move(Descriptors));
        Result.Bindings.push_back(feme::cpu::BoundResourceBinding{
            SetIdx, BindingDecl.Binding, Result.Storage.back()});
        continue;
      }

      std::vector<feme::cpu::FemeDescriptor> Descriptors(Array.size());
      for (size_t J = 0; J != Array.size(); ++J) {
        const DescriptorBufferBinding &Src = Array[J];
        VkDeviceSize DynOffset = 0;
        if (Dynamic) {
          if (DynamicOffsetCursor < State.DynamicOffsets.size())
            DynOffset = State.DynamicOffsets[DynamicOffsetCursor];
          ++DynamicOffsetCursor;
        }

        // (V4) A texel buffer descriptor resolves through its
        // `VkBufferView` to a `Kind::Typed` descriptor instead of the
        // `Kind::Raw` one every other supported descriptor type below
        // produces -- see Descriptor.h's file comment.
        if (isTexelBufferDescriptorType(BindingDecl.Type)) {
          if (!Src.View || !Src.View->buffer() ||
              !Src.View->buffer()->isBound())
            continue; // Kind::None (never written).
          Buffer *Buf = Src.View->buffer();
          VkDeviceSize Base = Src.View->offset();
          VkDeviceSize ViewRange = Src.View->range();
          // (H46) dataForRange() subsumes the old size/overrun check: it
          // already fails (returns nullptr) for a sub-range the bound
          // buffer doesn't fully cover, so an unexpectedly-partial future
          // sparse binding is handled the same safe "never-written" way as
          // today's (not-expected-in-practice) view-creation-time overrun.
          void *Data = Buf->dataForRange(Base, ViewRange);
          if (!Data)
            continue; // Overrun, or not fully resident; never-written.

          feme::cpu::FemeDescriptor &Dst = Descriptors[J];
          Dst.Data = Data;
          Dst.SizeInBytes = ViewRange;
          Dst.Stride = formatElementSize(Src.View->format());
          Dst.Format = static_cast<uint32_t>(Src.View->format());
          Dst.Kind = static_cast<uint32_t>(feme::cpu::ResourceKind::Typed);
          Dst.Flags = isReadOnlyDescriptorType(BindingDecl.Type)
                          ? 0
                          : feme::cpu::FEME_DESCRIPTOR_UAV;
          continue;
        }

        if (!Src.Buf || !Src.Buf->isBound())
          continue; // Kind::None (never written).

        VkDeviceSize BufSize = Src.Buf->size();
        VkDeviceSize Base = Src.Offset + DynOffset;
        if (Base < Src.Offset || Base > BufSize)
          continue; // Overflow, or the dynamic offset alone overruns it.
        VkDeviceSize Range =
            Src.Range == VK_WHOLE_SIZE ? BufSize - Base : Src.Range;
        // (H46) dataForRange() re-checks Range <= BufSize - Base itself (and
        // will additionally catch a not-fully-resident sub-range once
        // sparse binding is real), so the old explicit check is subsumed.
        void *Data = Src.Buf->dataForRange(Base, Range);
        if (!Data)
          continue; // Declared range overruns the buffer, or not resident.

        feme::cpu::FemeDescriptor &Dst = Descriptors[J];
        Dst.Data = Data;
        Dst.SizeInBytes = Range;
        Dst.Kind = static_cast<uint32_t>(feme::cpu::ResourceKind::Raw);
        // A uniform buffer's descriptor never carries the UAV flag (see
        // Descriptor.h's file comment); a storage buffer's always does --
        // it is always read-write.
        Dst.Flags = isReadOnlyDescriptorType(BindingDecl.Type)
                        ? 0
                        : feme::cpu::FEME_DESCRIPTOR_UAV;
      }
      Result.Storage.push_back(std::move(Descriptors));
      Result.Bindings.push_back(feme::cpu::BoundResourceBinding{
          SetIdx, BindingDecl.Binding, Result.Storage.back()});
    }
  }
  return Result;
}

/// (roadmap H9) One `VK_QUERY_TYPE_PIPELINE_STATISTICS` query currently
/// active between `vkCmdBeginQuery`/`vkCmdEndQuery`: its pool and its one
/// query index (unlike `ActiveOcclusionQuery`, pipeline statistics have no
/// per-multiview-view attribution in the Vulkan spec -- every rendered
/// view's own contribution sums into this query's single index instead of
/// each view getting its own slot). A query's begin/end scope may span any
/// number of draws and dispatches (occlusion queries never needed to
/// consider a dispatch at all), each summing its own contribution here in
/// turn via `QueryPool::accumulatePipelineStatistics`.
///
/// (Roadmap H21d) Also carries `VK_QUERY_TYPE_PRIMITIVES_GENERATED_EXT`
/// pools: that query type needs exactly the same per-draw computation
/// (`PipelineStatsCounters::ClippingInvocations`, see `Executor.cpp`'s
/// `RasterizePrimitives`) a pipeline-statistics query already triggers, so
/// rather than track a fourth parallel list purely to keep the two query
/// types' entries apart, both share this one -- `QueryPool::
/// accumulatePipelineStatistics`/`accumulatePrimitivesGenerated` each
/// self-gate on their own expected `queryType()`, so an entry of the
/// "wrong" type for one call is simply a no-op there, never a correctness
/// hazard.
struct ActivePipelineStatsQuery {
  QueryPool *Pool = nullptr;
  uint32_t Query = 0;
  /// (roadmap H21d) The geometry-shader output stream this query is
  /// scoped to -- `vkCmdBeginQueryIndexedEXT`'s `index`, 0 for a plain
  /// `vkCmdBeginQuery` or an explicit stream-0/default index (the CTS's
  /// own `streamIndices[]` maps both to the same scope). Only
  /// `accumulatePrimitivesGenerated`'s caller (`accumulatePipelineStats`)
  /// consults this -- `accumulatePipelineStatistics` has no per-stream
  /// concept, so a `VK_QUERY_TYPE_PIPELINE_STATISTICS` entry simply
  /// carries whatever stream its own (irrelevant) `vkCmdBeginQuery` call
  /// happened to pass, same as any other unused field.
  uint32_t Stream = 0;
};

/// (roadmap H9) Projects `feme::graphics::PreparedDraw::
/// PipelineStatsCounters`'s own named fields into
/// `QueryPool::accumulatePipelineStatistics`'s flat, `PipelineStatisticIndex`
/// -ordered shape, then sums the result into every one of \p
/// ActivePipelineStatsQueries -- shared by every draw path
/// (`runPreparedDraw`) since all of them fill the same counters struct.
/// (Roadmap H21d) Also feeds `accumulatePrimitivesGenerated` for the same
/// list's own `VK_QUERY_TYPE_PRIMITIVES_GENERATED_EXT` entries, if any --
/// see `ActivePipelineStatsQuery`'s own comment for why both types share
/// one list. A query's own `Stream` selects which value it gets: `0`
/// (a plain `vkCmdBeginQuery`, or an explicit stream-0/default index) keeps
/// using `Stats.ClippingInvocations` exactly as before (the single value
/// every already-passing `pgq_default`/`pgq_0` CTS case already confirms
/// correct); any other stream looks up `Stats.
/// PrimitivesGeneratedByStream`, falling back to `ClippingInvocations` only
/// if that stream never appeared in `GSOutputElementsByStream`
/// (`Executor.cpp`) -- i.e. a non-geometry-shader draw, where no
/// `PrimitivesGeneratedByStream` entry for any stream can ever exist.
void accumulatePipelineStats(
    llvm::ArrayRef<ActivePipelineStatsQuery> ActivePipelineStatsQueries,
    const feme::graphics::PreparedDraw::PipelineStatsCounters &Stats) {
  if (ActivePipelineStatsQueries.empty())
    return;
  std::array<uint64_t, static_cast<size_t>(PipelineStatisticIndex::Count)>
      Counters{};
  Counters[static_cast<size_t>(PipelineStatisticIndex::InputAssemblyVertices)] =
      Stats.InputAssemblyVertices;
  Counters[static_cast<size_t>(
      PipelineStatisticIndex::InputAssemblyPrimitives)] =
      Stats.InputAssemblyPrimitives;
  Counters[static_cast<size_t>(
      PipelineStatisticIndex::VertexShaderInvocations)] =
      Stats.VertexShaderInvocations;
  Counters[static_cast<size_t>(
      PipelineStatisticIndex::GeometryShaderInvocations)] =
      Stats.GeometryShaderInvocations;
  Counters[static_cast<size_t>(
      PipelineStatisticIndex::GeometryShaderPrimitives)] =
      Stats.GeometryShaderPrimitives;
  Counters[static_cast<size_t>(PipelineStatisticIndex::ClippingInvocations)] =
      Stats.ClippingInvocations;
  Counters[static_cast<size_t>(PipelineStatisticIndex::ClippingPrimitives)] =
      Stats.ClippingPrimitives;
  Counters[static_cast<size_t>(
      PipelineStatisticIndex::FragmentShaderInvocations)] =
      Stats.FragmentShaderInvocations;
  Counters[static_cast<size_t>(
      PipelineStatisticIndex::TessControlShaderPatches)] =
      Stats.TessControlShaderPatches;
  Counters[static_cast<size_t>(
      PipelineStatisticIndex::TessEvalShaderInvocations)] =
      Stats.TessEvalShaderInvocations;
  for (const ActivePipelineStatsQuery &Query : ActivePipelineStatsQueries) {
    Query.Pool->accumulatePipelineStatistics(Query.Query, Counters);
    uint64_t Primitives = Stats.ClippingInvocations;
    if (Query.Stream != 0) {
      auto It = Stats.PrimitivesGeneratedByStream.find(Query.Stream);
      if (It != Stats.PrimitivesGeneratedByStream.end())
        Primitives = It->second;
    }
    Query.Pool->accumulatePrimitivesGenerated(Query.Query, Primitives);
  }
}

struct ComputeExecution {
  static uint64_t reservePropagation(uint64_t Budget) {
    return Budget - std::min(Budget / 2, 2 * DeviceLostPollSliceNs);
  }

  explicit ComputeExecution(Device &Dev)
      : Dev(Dev),
        // Reserve two host poll slices, capped at half a short wait budget.
        Watchdog(UINT64_MAX, reservePropagation(getSafetyNetTimeoutNs()),
                 reservePropagation(getExecutionTimeoutNs())),
        Guard{validate, recordFailure, this} {}

  static int32_t validate(void *Context) {
    auto &Execution = *static_cast<ComputeExecution *>(Context);
    if (Execution.Dev.isLost() ||
        Execution.Canceled.load(std::memory_order_relaxed))
      return VK_ERROR_DEVICE_LOST;
    return !Execution.Watchdog.remaining(Execution.Progress.lastProgressNs())
               ? VK_ERROR_DEVICE_LOST
               : VK_SUCCESS;
  }

  static void recordFailure(void *Context, int32_t) {
    static_cast<ComputeExecution *>(Context)->Canceled.store(
        true, std::memory_order_relaxed);
  }

  Device &Dev;
  std::atomic<bool> Canceled{false};
  ExecutionProgress Progress;
  ProgressWatchdog Watchdog;
  feme::cpu::FemeExecutionGuard Guard;
};

/// Runs one dispatch with private groupshared storage and a shared execution
/// guard whose lifetime extends through joining every scheduled workgroup.
Error runDispatch(
    Device *ExecutionDevice, ComputePipeline &Pipeline,
    std::array<uint32_t, 3> Base, std::array<uint32_t, 3> Count,
    ThreadPoolInterface *ComputePool, llvm::ArrayRef<BoundSetState> BoundSets,
    llvm::ArrayRef<uint8_t> PushConstants,
    llvm::ArrayRef<ActivePipelineStatsQuery> ActivePipelineStatsQueries = {},
    ExecutionProgress *Progress = nullptr) {
  feme::cpu::CompiledStage &Stage = Pipeline.getStage();
  feme::cpu::StageArtifactInfo Artifact = Stage.getArtifactInfo();

  auto PreparedResources = buildBoundResources(BoundSets);
  if (!PreparedResources)
    return PreparedResources.takeError();
  MaterializedBoundResources Materialized = std::move(*PreparedResources);
  feme::cpu::DispatchResources Resources;
  std::optional<ComputeExecution> Execution;
  if (ExecutionDevice && Stage.SupportsExecutionGuard) {
    Execution.emplace(*ExecutionDevice);
    Resources.ExecutionGuard = &Execution->Guard;
  }
  Resources.BoundResources = Materialized.Bindings;
  Resources.BoundImages = Materialized.ImageBindings;
  Resources.BoundSamplers = Materialized.SamplerBindings;
  // Every dispatch snapshots the command buffer's current push-constant
  // bytes as `RootConstants`, regardless of whether this pipeline's shader
  // actually reads any of them (see "Descriptor Model": "Each dispatch
  // snapshots the bytes visible through its pipeline layout and passes
  // them as RootConstants"); a shader with no root-constant access simply
  // never reads through the pointer.
  Resources.RootConstants = PushConstants;
  std::optional<RayQueryBinding> Rays;
  if (ExecutionDevice) {
    Rays.emplace(*ExecutionDevice);
    Resources.RayContext = Rays->get();
  }
  feme::cpu::PreparedDispatch Prepared = feme::cpu::PreparedDispatch::create(
      Stage.getResourceInfo(), Resources, Count);

  auto OnGroupComplete = [&] {
    if (Execution && Execution->Canceled.load(std::memory_order_relaxed))
      return;
    if (Execution)
      Execution->Progress.record();
    if (Progress)
      Progress->record();
  };
  if (Error E = feme::cpu::dispatchGroups(Stage, Prepared, Base, Count,
                                          ComputePool, OnGroupComplete))
    return E;
  // Publish watchdog loss only after no workgroup can still access resources.
  if (Execution && Execution->Canceled.load(std::memory_order_relaxed))
    Execution->Dev.markLost();
  if (ExecutionDevice && ExecutionDevice->isLost())
    return createStringError(inconvertibleErrorCode(),
                             "compute dispatch canceled after device loss");
  // (roadmap H9) `COMPUTE_SHADER_INVOCATIONS_BIT`: unlike every other
  // statistic, this one is dispatch-scoped rather than draw-scoped (no
  // `feme::graphics::PreparedDraw` involved at all), so it accumulates
  // directly here rather than through
  // `feme::graphics::PreparedDraw::PipelineStatsCounters`/
  // `accumulatePipelineStats`. Every one of `Count`'s own workgroups runs
  // `Artifact.GroupSize`'s own product of invocations, regardless of
  // `Base` (a `vkCmdDispatchBase` offset shifts which groups run, not how
  // many).
  if (!ActivePipelineStatsQueries.empty()) {
    uint64_t Invocations = uint64_t(Count[0]) * Count[1] * Count[2] *
                          Artifact.GroupSize[0] * Artifact.GroupSize[1] *
                          Artifact.GroupSize[2];
    std::array<uint64_t, static_cast<size_t>(PipelineStatisticIndex::Count)>
        Counters{};
    Counters[static_cast<size_t>(
        PipelineStatisticIndex::ComputeShaderInvocations)] = Invocations;
    for (const ActivePipelineStatsQuery &Query : ActivePipelineStatsQueries)
      Query.Pool->accumulatePipelineStatistics(Query.Query, Counters);
  }
  return Error::success();
}

/// (roadmap J6) The ray tracing bind point's own state: separate from both
/// the graphics and compute bind points, like they are from each other.
struct RayTracingBindState {
  RayTracingPipeline *Pipeline = nullptr;
  std::vector<BoundSetState> Sets;
  std::vector<uint8_t> PushConstants;
};

/// Resolves one shader binding table region through the device address
/// registry. A zero address or size is an empty region; otherwise the
/// region covers as much of `[address, address + size)` as one live,
/// addressable buffer does, so a record past the end of the buffer is
/// reported by the executor as out of range rather than read.
feme::raytracing::ShaderTableRegion
resolveShaderTable(const DeviceAddressRegistry &Registry,
                   const DeviceAddressRegistry::ReadScope &Scope,
                   const VkStridedDeviceAddressRegionKHR &Region) {
  feme::raytracing::ShaderTableRegion Result;
  if (!Region.deviceAddress || !Region.size)
    return Result;
  ArrayRef<uint8_t> Bytes =
      Registry.resolveAvailableLocked(Scope, Region.deviceAddress, Region.size);
  if (Bytes.empty())
    return Result;
  Result.Base = Bytes.data();
  Result.Stride = Region.stride;
  Result.Size = Bytes.size();
  return Result;
}

/// `vkCmdTraceRaysKHR` and its indirect forms. Every stage gets its own
/// bindings, prepared from the ray tracing bind point's descriptor sets and
/// push constants against that stage's reflected resource layout. The
/// registry's shared lock is held for the whole trace, so the shader
/// binding table and every acceleration structure stay live while rays run.
/// Execution errors (an unresolvable indirect address, an over-limit
/// launch, a bad shader record, too-deep recursion, ...) are undefined
/// behavior in Vulkan; like acceleration-structure commands with bad
/// inputs, the trace is skipped (or cut short) and the error is logged
/// under `FEME_VULKAN_DEBUG_RAY_TRACING`, not reported as device loss.
Error skipTrace(Error E) {
  static const bool Debug =
      ::getenv("FEME_VULKAN_DEBUG_RAY_TRACING") != nullptr;
  if (Debug)
    std::fprintf(stderr, "[FEME_VULKAN_DEBUG_RAY_TRACING] %s\n",
                 toString(std::move(E)).c_str());
  else
    consumeError(std::move(E));
  return Error::success();
}

Error runTraceRays(Device *ExecutionDevice, const RayTracingBindState &RT,
                   const RecordedCommand &Cmd, const PhysicalDeviceInfo *Info,
                   ThreadPoolInterface *ComputePool) {
  if (!RT.Pipeline)
    return createStringError(inconvertibleErrorCode(),
                             "trace rays with no bound ray tracing pipeline");
  if (!ExecutionDevice)
    return createStringError(inconvertibleErrorCode(),
                             "trace rays executed without a device");
  const DeviceAddressRegistry &Registry = ExecutionDevice->getAddressRegistry();
  DeviceAddressRegistry::ReadScope Scope(Registry);
  RegistryAddressResolver Resolver(Scope);

  std::array<VkStridedDeviceAddressRegionKHR, 4> Tables = Cmd.ShaderTables;
  std::array<uint32_t, 3> LaunchSize = Cmd.Count;
  if (Cmd.Op == RecordedCommand::Kind::TraceRaysIndirect) {
    VkTraceRaysIndirectCommandKHR Indirect;
    ArrayRef<uint8_t> Bytes =
        Registry.resolveLocked(Scope, Cmd.IndirectAddress, sizeof(Indirect));
    if (Bytes.empty())
      return skipTrace(
          createStringError(inconvertibleErrorCode(),
                            "trace rays indirect address does not resolve"));
    std::memcpy(&Indirect, Bytes.data(), sizeof(Indirect));
    LaunchSize = {Indirect.width, Indirect.height, Indirect.depth};
  } else if (Cmd.Op == RecordedCommand::Kind::TraceRaysIndirect2) {
    VkTraceRaysIndirectCommand2KHR Indirect;
    ArrayRef<uint8_t> Bytes =
        Registry.resolveLocked(Scope, Cmd.IndirectAddress, sizeof(Indirect));
    if (Bytes.empty())
      return skipTrace(
          createStringError(inconvertibleErrorCode(),
                            "trace rays indirect address does not resolve"));
    std::memcpy(&Indirect, Bytes.data(), sizeof(Indirect));
    Tables = {
        VkStridedDeviceAddressRegionKHR{Indirect.raygenShaderRecordAddress,
                                        Indirect.raygenShaderRecordSize,
                                        Indirect.raygenShaderRecordSize},
        {Indirect.missShaderBindingTableAddress,
         Indirect.missShaderBindingTableStride,
         Indirect.missShaderBindingTableSize},
        {Indirect.hitShaderBindingTableAddress,
         Indirect.hitShaderBindingTableStride,
         Indirect.hitShaderBindingTableSize},
        {Indirect.callableShaderBindingTableAddress,
         Indirect.callableShaderBindingTableStride,
         Indirect.callableShaderBindingTableSize}};
    LaunchSize = {Indirect.width, Indirect.height, Indirect.depth};
  }
  uint64_t Invocations =
      uint64_t(LaunchSize[0]) * LaunchSize[1] * LaunchSize[2];
  if (Invocations == 0)
    return Error::success();
  if (Invocations > MaxRayDispatchInvocationCount)
    return skipTrace(createStringError(inconvertibleErrorCode(),
                                       "trace rays launch size exceeds "
                                       "maxRayDispatchInvocationCount"));
  if (Info) {
    const VkPhysicalDeviceLimits &L = Info->Properties.limits;
    for (unsigned D = 0; D != 3; ++D)
      if (uint64_t(LaunchSize[D]) > uint64_t(L.maxComputeWorkGroupCount[D]) *
                                        L.maxComputeWorkGroupSize[D])
        return skipTrace(createStringError(inconvertibleErrorCode(),
                                           "trace rays launch size exceeds the "
                                           "maxComputeWorkGroupCount x "
                                           "maxComputeWorkGroupSize limit"));
  }

  auto PreparedResources = buildBoundResources(RT.Sets);
  if (!PreparedResources)
    return PreparedResources.takeError();
  MaterializedBoundResources Materialized = std::move(*PreparedResources);
  feme::cpu::DispatchResources Resources;
  Resources.BoundResources = Materialized.Bindings;
  Resources.BoundImages = Materialized.ImageBindings;
  Resources.BoundSamplers = Materialized.SamplerBindings;
  Resources.RootConstants = RT.PushConstants;

  ArrayRef<RayTracingPipeline::Stage> Stages = RT.Pipeline->stages();
  std::vector<feme::cpu::PreparedDispatch> Prepared;
  Prepared.reserve(Stages.size());
  for (const RayTracingPipeline::Stage &S : Stages) {
    Expected<feme::cpu::PreparedDispatch> P =
        feme::cpu::PreparedDispatch::createChecked(
            S.Artifact->Stage->getResourceInfo(), Resources, {1, 1, 1});
    if (!P)
      return P.takeError();
    Prepared.push_back(std::move(*P));
  }
  std::vector<feme::cpu::FemeShaderResources> StageResources;
  StageResources.reserve(Stages.size());
  for (const feme::cpu::PreparedDispatch &P : Prepared)
    StageResources.push_back(P.argsFor({0, 0, 0}, {}).Resources);

  feme::raytracing::RayPipeline Pipeline;
  Pipeline.Limits = RT.Pipeline->limits();
  Pipeline.RayFlags = RT.Pipeline->rayFlags();
  Pipeline.IncomingRayFlagsIncludePipelineFlags = false;
  auto Entry = [&](uint32_t Index) -> feme::raytracing::RayStageEntryFn {
    if (Index == VK_SHADER_UNUSED_KHR)
      return nullptr;
    return reinterpret_cast<feme::raytracing::RayStageEntryFn>(
        Stages[Index].Artifact->Stage->EntryFn);
  };
  auto Bindings =
      [&](uint32_t Index) -> const feme::cpu::FemeShaderResources * {
    return Index == VK_SHADER_UNUSED_KHR ? nullptr : &StageResources[Index];
  };
  for (const RayTracingPipeline::Group &G : RT.Pipeline->groups()) {
    feme::raytracing::RayShaderGroup Group;
    Group.General = Entry(G.General);
    if (G.General != VK_SHADER_UNUSED_KHR) {
      switch (Stages[G.General].StageBit) {
      case VK_SHADER_STAGE_RAYGEN_BIT_KHR:
        Group.GeneralKind = feme::raytracing::RayGeneralKind::RayGeneration;
        break;
      case VK_SHADER_STAGE_MISS_BIT_KHR:
        Group.GeneralKind = feme::raytracing::RayGeneralKind::Miss;
        break;
      default:
        Group.GeneralKind = feme::raytracing::RayGeneralKind::Callable;
        break;
      }
    }
    Group.ClosestHit = Entry(G.ClosestHit);
    Group.AnyHit = Entry(G.AnyHit);
    Group.Intersection = Entry(G.Intersection);
    Group.GeneralResources = Bindings(G.General);
    Group.ClosestHitResources = Bindings(G.ClosestHit);
    Group.AnyHitResources = Bindings(G.AnyHit);
    Group.IntersectionResources = Bindings(G.Intersection);
    Pipeline.Groups.push_back(Group);
  }

  feme::raytracing::PreparedTrace Trace;
  Trace.RayGen = resolveShaderTable(Registry, Scope, Tables[0]);
  Trace.Miss = resolveShaderTable(Registry, Scope, Tables[1]);
  Trace.HitGroup = resolveShaderTable(Registry, Scope, Tables[2]);
  Trace.Callable = resolveShaderTable(Registry, Scope, Tables[3]);
  Trace.RecordDataOffset = RayShaderGroupHandleSize;
  Trace.Records = RT.Pipeline;
  Trace.Resolver = &Resolver;
  Trace.LaunchSize = LaunchSize;
  if (Error E = feme::raytracing::dispatchRays(Pipeline, Trace, ComputePool))
    return skipTrace(std::move(E));
  return Error::success();
}

/// `vkCmdCopyBuffer`: copies each region from \p Src to \p Dst, per
/// "Command Buffers". Every region is bounds-checked against both
/// buffers' sizes before any copy runs (see "Error Handling and
/// Security").
Error runCopyBuffer(Buffer *Src, Buffer *Dst,
                    llvm::ArrayRef<VkBufferCopy> Regions) {
  if (!Src || !Src->isBound() || !Dst || !Dst->isBound())
    return createStringError(inconvertibleErrorCode(),
                             "buffer copy source/destination is not bound");
  for (const VkBufferCopy &Region : Regions) {
    if (Region.srcOffset + Region.size > Src->size() ||
        Region.dstOffset + Region.size > Dst->size())
      return createStringError(inconvertibleErrorCode(),
                               "buffer copy region is out of range");
    // (Roadmap H46) dataForRange, not data()+Offset: today always
    // succeeds (every bound buffer is a single whole-buffer range), but
    // fails safely with a real error instead of a silently-wrong
    // pointer once a genuinely sparse buffer can have more than one
    // range.
    void *DstPtr = Dst->dataForRange(Region.dstOffset, Region.size);
    const void *SrcPtr = Src->dataForRange(Region.srcOffset, Region.size);
    if (!DstPtr || !SrcPtr)
      return createStringError(inconvertibleErrorCode(),
                               "buffer copy region is not fully resident");
    std::memcpy(DstPtr, SrcPtr, Region.size);
  }
  return Error::success();
}

/// `vkCmdFillBuffer`: repeats \p Data (a 4-byte word) across
/// `[Offset, Offset+Size)` of \p Dst.
Error runFillBuffer(Buffer *Dst, VkDeviceSize Offset, VkDeviceSize Size,
                    uint32_t Data) {
  if (!Dst || !Dst->isBound())
    return createStringError(inconvertibleErrorCode(),
                             "fill buffer destination is not bound");
  VkDeviceSize ResolvedSize =
      Size == VK_WHOLE_SIZE ? Dst->size() - Offset : Size;
  if (Offset + ResolvedSize > Dst->size())
    return createStringError(inconvertibleErrorCode(),
                             "fill buffer region is out of range");
  void *Ptr = Dst->dataForRange(Offset, ResolvedSize);
  if (!Ptr)
    return createStringError(inconvertibleErrorCode(),
                             "fill buffer region is not fully resident");
  auto *Words = static_cast<uint32_t *>(Ptr);
  std::fill_n(Words, ResolvedSize / sizeof(uint32_t), Data);
  return Error::success();
}

/// `vkCmdUpdateBuffer`: copies the recorded payload into \p Dst at
/// \p Offset.
Error runUpdateBuffer(Buffer *Dst, VkDeviceSize Offset,
                      llvm::ArrayRef<uint8_t> Data) {
  if (!Dst || !Dst->isBound())
    return createStringError(inconvertibleErrorCode(),
                             "update buffer destination is not bound");
  if (Offset + Data.size() > Dst->size())
    return createStringError(inconvertibleErrorCode(),
                             "update buffer region is out of range");
  void *Ptr = Dst->dataForRange(Offset, Data.size());
  if (!Ptr)
    return createStringError(inconvertibleErrorCode(),
                             "update buffer region is not fully resident");
  std::memcpy(Ptr, Data.data(), Data.size());
  return Error::success();
}

/// `vkCmdWaitEvents`: see "Queues, Scheduling, and Synchronization": "The
/// same join applies ... at `vkCmdWaitEvents`". Under this ICD's strictly
/// sequential execution model every event this could observe is already
/// in its final state (see `Event`'s own comment): one still unsignaled
/// here is a real application ordering error, exactly like an unsignaled
/// semaphore wait (see Sync.h's file comment).
Error runWaitEvents(llvm::ArrayRef<Event *> Events) {
  for (Event *Ev : Events)
    if (!Ev || !Ev->isSignaled())
      return createStringError(inconvertibleErrorCode(),
                               "vkCmdWaitEvents observed an unsignaled event");
  return Error::success();
}

/// `vkCmdCopyQueryPoolResults`: writes `[FirstQuery, FirstQuery+QueryCount)`
/// of \p Pool into \p Dst starting at \p DstOffset, honoring \p Flags
/// exactly as `vkGetQueryPoolResults` does.
Error runCopyQueryPoolResults(QueryPool *Pool, uint32_t FirstQuery,
                              uint32_t QueryCount, Buffer *Dst,
                              VkDeviceSize DstOffset, VkDeviceSize Stride,
                              VkQueryResultFlags Flags) {
  if (!Pool)
    return createStringError(inconvertibleErrorCode(),
                             "copy query pool results with no query pool");
  if (!Dst || !Dst->isBound())
    return createStringError(inconvertibleErrorCode(),
                             "copy query pool results destination is not "
                             "bound");
  bool Is64Bit = (Flags & VK_QUERY_RESULT_64_BIT) != 0;
  bool WithAvailability = (Flags & VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) != 0;
  VkDeviceSize EntrySize = queryResultEntrySize(*Pool, Is64Bit, WithAvailability);
  for (uint32_t I = 0; I != QueryCount; ++I) {
    VkDeviceSize Offset = DstOffset + Stride * I;
    if (Offset + EntrySize > Dst->size())
      return createStringError(inconvertibleErrorCode(),
                               "copy query pool results region is out of "
                               "range");
    void *OutPtr = Dst->dataForRange(Offset, EntrySize);
    if (!OutPtr)
      return createStringError(inconvertibleErrorCode(),
                               "copy query pool results region is not "
                               "fully resident");
    auto *Out = static_cast<uint8_t *>(OutPtr);
    writeQueryResult(*Pool, FirstQuery + I, Is64Bit, WithAvailability, Out);
  }
  return Error::success();
}

//===----------------------------------------------------------------------===//
// Graphics: render-target binding and draws (V6)
//===----------------------------------------------------------------------===//

/// The command buffer's graphics execution state: what `vkCmdBeginRenderPass`/
/// `vkCmdBeginRendering` bound, what `vkCmdBindVertexBuffers`/
/// `vkCmdBindIndexBuffer` bound, and every piece of dynamic state a
/// `vkCmdSet*` recorded. A draw snapshots all of it (see "Dynamic state is
/// what makes the prepared draw a snapshot rather than a pipeline pointer"
/// in feme/docs/FeMeVulkanDesign.md).
struct GraphicsState {
  /// (roadmap J5) The device executing the commands, for the inline
  /// ray-query context of each draw; null outside a queue submission.
  Device *ExecutionDevice = nullptr;
  const RenderPass *Pass = nullptr;
  const Framebuffer *Fb = nullptr;
  /// The attachment views the current render-pass instance actually binds:
  /// `Fb->attachments()`, unless `Fb` is imageless (roadmap C6), in which
  /// case this is `vkCmdBeginRenderPass`'s own
  /// `VkRenderPassAttachmentBeginInfo` views instead.
  llvm::ArrayRef<ImageView *> FbAttachments;
  uint32_t Subpass = 0;
  VkRect2D RenderArea{};
  std::vector<VkClearValue> ClearValues;
  bool Rendering = false;
  RenderTargetBinding Binding;
  /// (Roadmap H2i) Which views of each color/depth/stencil attachment of
  /// the *current* render-pass instance have already had their
  /// `VK_ATTACHMENT_LOAD_OP_CLEAR` load op applied, at this or an earlier
  /// subpass -- keyed by `loadedViewMaskKey`. A classic, multi-subpass
  /// `VkRenderPass` applies each attachment's load op only once, "at the
  /// beginning of the subpass where it is first used" (Vulkan spec), and
  /// under multiview that "first use" happens per-view (one bit of
  /// `SubpassDescription::ViewMask`), not once for the whole attachment: a
  /// later subpass introducing a *new* view of an already-used attachment
  /// still needs its own share of the clear (`applyLoadOps` is called again
  /// at every `nextSubpass`), while a view an earlier subpass already used
  /// must not be re-cleared, which would erase that subpass's own draws.
  /// Reset empty by `beginRenderPass`/`vkCmdBeginRendering` (a fresh
  /// render-pass instance); `vkCmdBeginRendering` has no `nextSubpass`
  /// equivalent to revisit it, so it is always harmlessly write-once there.
  /// A `llvm::BitVector`, not a `uint32_t`, since a plain (non-multiview)
  /// layered render target's own "clear every layer" mask (roadmap L134(e))
  /// covers `RenderTargetBinding::Layers` bits, which can exceed 32 --
  /// unlike a genuine `SubpassDescription::ViewMask`/`VkRenderingInfo::
  /// viewMask`, which the Vulkan spec itself caps at 32 bits.
  llvm::DenseMap<uintptr_t, llvm::BitVector> LoadedAttachmentViewMask;

  std::vector<Buffer *> VertexBuffers;
  std::vector<VkDeviceSize> VertexBufferOffsets;
  // (roadmap C4c) `vkCmdBindVertexBuffers2EXT`'s optional `pStrides`:
  // populated (and consulted) only when the bound pipeline declared
  // `VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE` -- see
  // `runDraw`'s vertex-fetch loop.
  std::vector<VkDeviceSize> VertexBufferStrides;
  Buffer *IndexBuffer = nullptr;
  /// (Roadmap L134(a)) Whether `vkCmdBindIndexBuffer`/`vkCmdBindIndexBuffer2`
  /// has ever been called, distinct from `IndexBuffer` being non-null:
  /// `VK_KHR_maintenance6` legalizes binding `VK_NULL_HANDLE` as an index
  /// buffer (in which case `IndexBuffer` above is null, exactly as it is
  /// before any bind at all), so this flag alone tells "genuinely never
  /// bound" (an error for an indexed draw) apart from "explicitly bound to
  /// nothing" (legal, and a no-op index fetch as long as no index is
  /// actually read from it).
  bool IndexBufferBound = false;
  VkDeviceSize IndexBufferOffset = 0;
  /// (Roadmap E5) `vkCmdBindIndexBuffer2`'s `size`, or `VK_WHOLE_SIZE` for
  /// a plain `vkCmdBindIndexBuffer` -- matching that command's own "bind
  /// through the end of the buffer" behavior.
  VkDeviceSize IndexBufferSize = VK_WHOLE_SIZE;
  VkIndexType IndexType = VK_INDEX_TYPE_UINT32;

  DynamicGraphicsState Dynamic;

  /// (roadmap F8) `vkCmdSetRenderingAttachmentLocations`'s current mapping
  /// (see PreparedDraw.h's own comment on the shape); empty is the
  /// identity mapping `vkCmdBeginRendering` resets to.
  std::vector<uint32_t> ColorAttachmentLocations;
  /// (roadmap F8) `vkCmdSetRenderingInputAttachmentIndices`'s current
  /// mapping: `ColorAttachmentInputIndices[I]` names the `InputAttachment
  /// Index` color attachment `I` maps to in shader code, or `VK_ATTACHMENT_
  /// UNUSED`; empty is the identity mapping. `DepthInputAttachmentIndex`/
  /// `StencilInputAttachmentIndex` distinguish "no `InputAttachmentIndex`
  /// decoration" (`std::nullopt`, the reset default) from "not used as an
  /// input attachment" (`VK_ATTACHMENT_UNUSED`) from a real index (any
  /// other value) -- see `VkRenderingInputAttachmentIndexInfo`'s own three-
  /// way distinction. Stored for a future shader-side `subpassInput` local-
  /// read consumer to use once one exists (`SPIRVToLLVM`'s conversion has
  /// none yet -- see FeMeVulkanDesign.md's "shader-side SPIR-V subpassInput
  /// read is still unlowered" finding); not yet consulted by any draw.
  std::vector<uint32_t> ColorAttachmentInputIndices;
  std::optional<uint32_t> DepthInputAttachmentIndex;
  std::optional<uint32_t> StencilInputAttachmentIndex;

  /// (roadmap H21b) `vkCmdBindTransformFeedbackBuffersEXT`'s current
  /// binding: `XfbBuffers[I]`/`XfbBufferOffsets[I]`/`XfbBufferSizes[I]` is
  /// the buffer, byte offset, and byte size bound at transform-feedback
  /// binding `I`, mirroring `VertexBuffers` above exactly, down to
  /// `XfbBufferSizes[I] == VK_WHOLE_SIZE` meaning "through the end of the
  /// buffer" (`vkCmdBindTransformFeedbackBuffersEXT`'s own `pSizes` may be
  /// null). Recorded for a future consumer (roadmap H21c's actual capture
  /// writes) to use; nothing reads these yet.
  std::vector<Buffer *> XfbBuffers;
  std::vector<VkDeviceSize> XfbBufferOffsets;
  std::vector<VkDeviceSize> XfbBufferSizes;
  /// (roadmap H21c) Running captured-byte count per `XfbBuffers` slot,
  /// reset to 0 for every currently-bound slot when a
  /// `vkCmdBeginTransformFeedbackEXT` scope opens, *except* a slot whose
  /// own counter buffer argument is non-null, which instead loads its
  /// starting value from that counter buffer (roadmap L419(m); see the
  /// `BeginTransformFeedback` handler for the resume-from-counter-buffer
  /// logic itself), accumulated by every draw in that scope
  /// (`feme::graphics::executeDraws`'s own transform-feedback capture),
  /// and read back out by `vkCmdEndTransformFeedbackEXT` to report to its
  /// own counter buffer.
  std::vector<uint64_t> XfbCapturedBytes;
  /// (roadmap H21b) Whether a `vkCmdBeginTransformFeedbackEXT`/
  /// `vkCmdEndTransformFeedbackEXT` scope is currently open, matching
  /// `vkCmdBeginQuery`/`vkCmdEndQuery`'s own "no nested scope of the same
  /// kind" rule (validated the same defensive way `beginTransformFeedback`/
  /// `endTransformFeedback`'s own callers already validate other
  /// begin/end pairs).
  bool XfbActive = false;
};

/// Builds the normalized render-target binding \p Subpass of \p Pass
/// resolves to against \p Attachments -- the single internal shape
/// `vkCmdBeginRendering` also produces (see RenderPass.h). \p Attachments is
/// \p Fb's own views, unless \p Fb is imageless (roadmap C6), in which case
/// it is whatever `vkCmdBeginRenderPass`'s `VkRenderPassAttachmentBeginInfo`
/// supplied for this render-pass instance -- validated here, since an
/// imageless framebuffer has no views of its own to have validated at
/// creation time.
Expected<RenderTargetBinding>
buildRenderTargetBinding(const RenderPass &Pass, const Framebuffer &Fb,
                         llvm::ArrayRef<ImageView *> Attachments,
                         uint32_t Subpass, VkRect2D RenderArea,
                         llvm::ArrayRef<VkClearValue> ClearValues) {
  if (Subpass >= Pass.subpasses().size())
    return createStringError(inconvertibleErrorCode(),
                             "subpass %u is out of range of its render pass",
                             Subpass);
  if (Fb.isImageless()) {
    if (Attachments.size() != Pass.attachments().size())
      return createStringError(inconvertibleErrorCode(),
                               "an imageless framebuffer's render pass "
                               "instance did not supply one image view per "
                               "attachment");
    for (size_t I = 0; I != Attachments.size(); ++I)
      if (!isCompatibleAttachmentView(Pass.attachments()[I], Attachments[I],
                                      Fb.width(), Fb.height(), Fb.layers()))
        return createStringError(inconvertibleErrorCode(),
                                 "an imageless framebuffer's render pass "
                                 "instance supplied an image view "
                                 "incompatible with attachment %zu",
                                 I);
  }
  const SubpassDescription &Desc = Pass.subpasses()[Subpass];
  RenderTargetBinding Binding;
  Binding.RenderArea = RenderArea;
  // (Roadmap H2) `Fb.layers()` is the framebuffer's own layer count
  // (multiview or plain layered rendering); `Desc.ViewMask` is this
  // subpass's own multiview mask, 0 for a non-multiview render pass.
  Binding.Layers = Fb.layers();
  Binding.ViewMask = Desc.ViewMask;

  // (Roadmap H2h) `Desc.InputAttachments[J]` names the render pass's own
  // attachment index a shader's `InputAttachmentIndex == J` decoration
  // reads -- which may not be one of this subpass's own color/depth/
  // stencil attachments at all (e.g. a later subpass reading back an
  // earlier subpass's color output), so it must be resolved here, against
  // \p Attachments (the whole framebuffer), rather than left for
  // `buildSubpassInputHeap` to rediscover from `Binding.Colors`.
  Binding.Inputs.reserve(Desc.InputAttachments.size());
  for (uint32_t Index : Desc.InputAttachments)
    Binding.Inputs.push_back(
        Index == VK_ATTACHMENT_UNUSED ? nullptr : Attachments[Index]);

  auto makeView = [&](uint32_t Index, bool UseStencilOps) -> RenderTargetView {
    const AttachmentDescription &Attachment = Pass.attachments()[Index];
    RenderTargetView View;
    View.View = Attachments[Index];
    View.Format = Attachment.Format;
    View.SampleCount = Attachment.SampleCount;
    View.LoadOp = UseStencilOps ? Attachment.StencilLoadOp : Attachment.LoadOp;
    View.StoreOp =
        UseStencilOps ? Attachment.StencilStoreOp : Attachment.StoreOp;
    if (Index < ClearValues.size())
      View.ClearValue = ClearValues[Index];
    return View;
  };

  for (size_t I = 0; I != Desc.ColorAttachments.size(); ++I) {
    uint32_t Index = Desc.ColorAttachments[I];
    if (Index == VK_ATTACHMENT_UNUSED) {
      // (roadmap H7s) A present-but-unused color attachment slot: the
      // default-constructed `RenderTargetView` (`View == nullptr`) is
      // exactly the same "no bound image" shape a `VK_NULL_HANDLE`
      // `VkRenderingAttachmentInfo::imageView` already produces
      // (`normalizeRenderingAttachment` below, roadmap E5) --
      // `resolveDrawAttachments`'s own `!View.View` branch already
      // resolves either one into an empty `AttachmentView` that every
      // draw-time read/write already treats as "nothing to do here".
      Binding.Colors.push_back(RenderTargetView{});
      continue;
    }
    RenderTargetView View = makeView(Index, /*UseStencilOps=*/false);
    if (I < Desc.ResolveAttachments.size() &&
        Desc.ResolveAttachments[I] != VK_ATTACHMENT_UNUSED) {
      View.ResolveView = Attachments[Desc.ResolveAttachments[I]];
      // (roadmap L379(a)) A classic `VkRenderPass`'s color attachment
      // resolve has no `resolveMode` field at all -- unlike dynamic
      // rendering's `VkRenderingAttachmentInfo`, there is nothing for
      // `normalizeRenderingAttachment` (below) to read here. The spec's
      // fixed-function resolve behavior is not actually a free choice,
      // though: an integer (U/SINT) color format's multisample resolve
      // is *always* sample 0 (box-filter averaging is undefined for
      // integers), exactly like `VK_RESOLVE_MODE_SAMPLE_ZERO_BIT` would
      // request explicitly, while every other format implicitly
      // box-filter-averages. This mirrors real drivers/validation layers
      // (e.g. VUID-VkSubpassDescription2-pResolveAttachments-03067's
      // integer-format carve-out) and is what the CTS's own
      // `RenderPassWrapper::beginRendering` helper derives too, even for
      // test cases parameterized as "classic render pass" (it always
      // dynamic-rendering-translates them under the hood for most
      // pipeline construction types).
      if (feme::cpu::isIntegerColorAttachmentFormat(
              Pass.attachments()[Index].Format))
        View.ColorResolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
    }
    Binding.Colors.push_back(View);
  }
  if (Desc.DepthStencilAttachment != VK_ATTACHMENT_UNUSED) {
    uint32_t Index = Desc.DepthStencilAttachment;
    feme::cpu::ResourceFormat Format = Pass.attachments()[Index].Format;
    // A combined format (`D24_UNORM_S8_UINT`, roadmap C1) binds both
    // halves, each with its own load/store op but sharing the same
    // underlying image; a pure depth or pure stencil format binds only
    // the matching half.
    if (isSupportedDepthAttachmentFormat(Format))
      Binding.Depth = makeView(Index, /*UseStencilOps=*/false);
    if (isSupportedStencilAttachmentFormat(Format))
      Binding.Stencil = makeView(Index, /*UseStencilOps=*/true);
    // (Roadmap K6) `VK_KHR_depth_stencil_resolve`: each half independently
    // gets a `ResolveView` only when its own resolve mode is not
    // `VK_RESOLVE_MODE_NONE`, matching `VkSubpassDescriptionDepthStencilResolve`'s
    // per-aspect semantics (e.g. a depth-only resolve on a combined
    // `D24_UNORM_S8_UINT` attachment leaves the stencil half un-resolved).
    if (Desc.DepthStencilResolveAttachment != VK_ATTACHMENT_UNUSED) {
      ImageView *ResolveTarget = Attachments[Desc.DepthStencilResolveAttachment];
      // Per `VK_KHR_depth_stencil_resolve`'s spec, a requested resolve
      // mode for an aspect the *resolve attachment's own format* doesn't
      // have is a silent no-op for that aspect, not an error --
      // `RenderPass.cpp`'s `vkCreateRenderPass2` validation already
      // allows this (see its own comment), but this execution-side
      // `ResolveView` assignment must honor the same rule too, or a
      // depth resolve requested against a stencil-only resolve format
      // (e.g. `S8_UINT`, as `dEQP-VK.renderpasses.*.depth_stencil_
      // resolve.*.compatibility_*_testing_stencil` exercises) reaches
      // `Executor.cpp`'s depth read/write with a format it has no case
      // for, hard-erroring the whole draw instead of just skipping.
      feme::cpu::ResourceFormat ResolveFormat =
          ResolveTarget && ResolveTarget->image() ? ResolveTarget->image()->format()
                                                  : feme::cpu::ResourceFormat::Unknown;
      if (Binding.Depth && Desc.DepthResolveMode != VK_RESOLVE_MODE_NONE &&
          isSupportedDepthAttachmentFormat(ResolveFormat))
        Binding.Depth->ResolveView = ResolveTarget;
      if (Binding.Stencil && Desc.StencilResolveMode != VK_RESOLVE_MODE_NONE &&
          isSupportedStencilAttachmentFormat(ResolveFormat))
        Binding.Stencil->ResolveView = ResolveTarget;
    }
  }
  return Binding;
}

/// Which half of a render-target attachment `applyClear`/`applyStoreOps`
/// operate on -- distinct from the attachment's `Format` alone once a
/// combined depth+stencil format (`D24_UNORM_S8_UINT`, roadmap C1) means
/// the same format backs two different `RenderTargetView`s sharing one
/// underlying image.
enum class AttachmentKind { Color, Depth, Stencil };

/// Slices one already-resolved, possibly-layered `AttachmentView` down to
/// array layer \p Layer alone -- forward-declared here (defined below,
/// alongside its other multiview per-view callers) so `applyClear` can also
/// use it. See its own definition for the full comment.
feme::graphics::AttachmentView
sliceAttachmentLayer(const feme::graphics::AttachmentView &View,
                     uint32_t Layer);

/// (Roadmap H2i) The stable key `GraphicsState::LoadedAttachmentViewMask`
/// tracks one attachment's already-loaded view bits under: the attachment's
/// own `ImageView*`, with the low bit repurposed to distinguish the stencil
/// half of a combined depth/stencil attachment (which otherwise shares its
/// `Depth` counterpart's `ImageView*`, and would otherwise collide with it)
/// from every other kind. Every `ImageView` is at least word-aligned, so
/// the low bit of its address is otherwise always zero.
uintptr_t loadedViewMaskKey(ImageView *View, AttachmentKind Kind) {
  return reinterpret_cast<uintptr_t>(View) |
         (Kind == AttachmentKind::Stencil ? 1u : 0u);
}

/// Applies one attachment's `VK_ATTACHMENT_LOAD_OP_CLEAR` over \p Area,
/// which is the render area rather than the whole attachment: Vulkan clears
/// exactly what the render pass instance covers.
///
/// (Roadmap H2i) Only the views in \p ViewsToClear (built by
/// `applyLoadOps` from `RenderTargetBinding::ViewMask`, or every one of
/// `RenderTargetBinding::Layers` outside multiview) that \p AlreadyLoaded
/// does not yet mark as loaded for this attachment (`loadedViewMaskKey`)
/// are cleared, matching a real attachment's own array layer this view
/// writes to (`sliceAttachmentLayer`) -- see `GraphicsState::
/// LoadedAttachmentViewMask`'s own comment for why a classic multi-subpass
/// render pass needs this at all. \p ViewsToClear is recorded into \p
/// AlreadyLoaded unconditionally, even where `LoadOp != CLEAR` (a no-op
/// either way): once a view is used by any subpass, no later subpass
/// referencing the same attachment (which always shares the same `LoadOp`
/// -- fixed per-attachment for the whole render pass) may clear over it
/// again.
Error applyClear(const RenderTargetView &View, uint32_t SampleCount,
                 const VkRect2D &Area, AttachmentKind Kind,
                 const llvm::BitVector &ViewsToClear,
                 llvm::DenseMap<uintptr_t, llvm::BitVector> &AlreadyLoaded) {
  if (!View.View)
    // (Roadmap E5) `VK_KHR_maintenance5`: an unused
    // (`VK_NULL_HANDLE`-imageView) dynamic-rendering attachment performs no
    // load, regardless of what `LoadOp` it was given.
    return Error::success();
  // (Roadmap F13) `VK_ATTACHMENT_LOAD_OP_LOAD`/`DONT_CARE`/`NONE`
  // (`VK_KHR_load_store_op_none`) all take this same "do nothing" path:
  // whatever the attachment's memory already holds is left as-is, which is
  // `LOAD`'s defined meaning and a valid choice for the other two.
  if (View.LoadOp != VK_ATTACHMENT_LOAD_OP_CLEAR)
    return Error::success();

  llvm::BitVector &Loaded = AlreadyLoaded[loadedViewMaskKey(View.View, Kind)];
  llvm::BitVector ToClear = ViewsToClear;
  ToClear.reset(Loaded);
  Loaded |= ViewsToClear;
  if (ToClear.none())
    return Error::success();

  Expected<feme::graphics::AttachmentView> Attachment =
      resolveAttachmentView(View.View);
  if (!Attachment)
    return Attachment.takeError();
  Expected<uint32_t> ElemSize =
      feme::graphics::getFixtureFormatElementSize(Attachment->Format);
  if (!ElemSize)
    return ElemSize.takeError();

  // For a combined depth+stencil format, `Depth`/`Stencil` clears must be a
  // per-pixel read-modify-write of the shared word (a precomputed, uniform
  // texel would clobber whatever the other aspect already wrote to that
  // pixel); pack directly into each pixel's own bytes instead.
  std::vector<uint8_t> UniformTexel;
  if (Kind == AttachmentKind::Color) {
    UniformTexel.resize(*ElemSize);
    std::array<double, 4> Color =
        unpackClearColorValue(Attachment->Format, View.ClearValue.color);
    if (Error E = feme::graphics::packClearColor(Attachment->Format, Color,
                                                 UniformTexel))
      return E;
  }

  uint32_t MinX = std::max<int32_t>(0, Area.offset.x);
  uint32_t MinY = std::max<int32_t>(0, Area.offset.y);
  uint32_t MaxX =
      std::min<uint64_t>(Attachment->Width, uint64_t(MinX) + Area.extent.width);
  uint32_t MaxY = std::min<uint64_t>(Attachment->Height,
                                     uint64_t(MinY) + Area.extent.height);
  for (int ViewIndex = ToClear.find_first(); ViewIndex != -1;
       ViewIndex = ToClear.find_next(ViewIndex)) {
    feme::graphics::AttachmentView Sliced =
        sliceAttachmentLayer(*Attachment, static_cast<uint32_t>(ViewIndex));
    for (uint32_t Y = MinY; Y < MaxY; ++Y)
      for (uint32_t X = MinX; X < MaxX; ++X)
        for (uint32_t S = 0; S != SampleCount; ++S) {
          size_t Offset =
              (((size_t)Y * Sliced.Width + X) * SampleCount + S) * *ElemSize;
          llvm::MutableArrayRef<uint8_t> Texel(Sliced.Data.data() + Offset,
                                               *ElemSize);
          switch (Kind) {
          case AttachmentKind::Color:
            std::memcpy(Texel.data(), UniformTexel.data(), *ElemSize);
            break;
          case AttachmentKind::Depth:
            if (Error E = feme::graphics::packDepthClear(
                    Attachment->Format, View.ClearValue.depthStencil.depth,
                    Texel))
              return E;
            break;
          case AttachmentKind::Stencil:
            if (Error E = feme::graphics::packStencilClear(
                    Attachment->Format, View.ClearValue.depthStencil.stencil,
                    Texel))
              return E;
            break;
          }
        }
  }
  return Error::success();
}

/// The set of views `applyClear` should clear for this render-pass
/// instance: either the genuine multiview bits of `Binding.ViewMask`
/// (`SubpassDescription::ViewMask`/`VkRenderingInfo::viewMask`, which the
/// Vulkan spec itself caps at 32 bits, so a plain `uint32_t` mask is always
/// exact for it), or -- outside multiview (`Binding.ViewMask == 0`) --
/// every one of `Binding.Layers` array layers, which is **not** bounded to
/// 32: a plain layered render target (no multiview) still lets a geometry
/// stage route each primitive to any layer via `gl_Layer` (roadmap H5e-e),
/// and Vulkan defines `VK_ATTACHMENT_LOAD_OP_CLEAR` as clearing the whole
/// attachment view up front regardless of which layers a draw goes on to
/// touch. (Roadmap L134(e)) A `uint32_t`-mask predecessor of this function
/// clamped every layer count above 32 into the same 32 bits, silently
/// leaving every layer from 32 up uncleared -- exactly the gap
/// `dEQP-VK.draw.*.shader_layer.{vertex,tessellation}_shader_256` (256
/// layers, the maximum this ICD advertises via `maxFramebufferLayers`)
/// exposed. A `llvm::BitVector` has no such width limit.
llvm::BitVector viewsToClear(const RenderTargetBinding &Binding) {
  if (Binding.ViewMask) {
    llvm::BitVector Views(32);
    for (uint32_t I = 0; I != 32; ++I)
      if (Binding.ViewMask & (1u << I))
        Views.set(I);
    return Views;
  }
  return llvm::BitVector(Binding.Layers, /*t=*/true);
}

/// (Roadmap L401) Marks \p ResolveView as "loaded" for \p ViewsToClear's own
/// views, the same bookkeeping `applyClear` does for a directly-bound
/// attachment, but without actually clearing it: a color/depth/stencil
/// attachment that is only ever *resolved into* by an earlier subpass (its
/// own `View.View` in every subpass so far was some other, multisampled
/// image, never this one) still counts as used, for
/// `VK_ATTACHMENT_LOAD_OP_CLEAR`'s "applied once, at first use" rule, from
/// the subpass that first resolves into it onward. Without this, a later
/// subpass that goes on to bind that same image *directly* (e.g. a
/// single-sample attachment a render pass resolves into at the end of
/// subpass 0, then renders into directly, no longer as a resolve target, in
/// subpass 1) is wrongly treated as that attachment's first use and gets
/// re-cleared, erasing `resolveSubpassColorAttachments`'s own just-written
/// resolve result (found via
/// `dEQP-VK.renderpasses.{renderpass1,renderpass2}.suballocation.
/// multisample_resolve.mixed_sample_count.mixed_sample_count_subpasses`,
/// whose second subpass does exactly this).
void markResolveViewLoaded(
    ImageView *ResolveView, AttachmentKind Kind,
    const llvm::BitVector &ViewsToClear,
    llvm::DenseMap<uintptr_t, llvm::BitVector> &AlreadyLoaded) {
  if (!ResolveView)
    return;
  AlreadyLoaded[loadedViewMaskKey(ResolveView, Kind)] |= ViewsToClear;
}

/// Applies every attachment's load op for the current subpass -- once when
/// a render pass instance begins, and (roadmap H2i) again at every
/// `vkCmdNextSubpass`, so a later subpass's own new views of an
/// already-referenced attachment still get their own share of the clear.
Error applyLoadOps(const RenderTargetBinding &Binding,
                   llvm::DenseMap<uintptr_t, llvm::BitVector> &AlreadyLoaded) {
  llvm::BitVector ViewsToClear = viewsToClear(Binding);
  for (const RenderTargetView &View : Binding.Colors) {
    if (Error E = applyClear(View, View.SampleCount, Binding.RenderArea,
                             AttachmentKind::Color, ViewsToClear,
                             AlreadyLoaded))
      return E;
    markResolveViewLoaded(View.ResolveView, AttachmentKind::Color,
                         ViewsToClear, AlreadyLoaded);
  }
  if (Binding.Depth) {
    if (Error E = applyClear(*Binding.Depth, Binding.Depth->SampleCount,
                             Binding.RenderArea, AttachmentKind::Depth,
                             ViewsToClear, AlreadyLoaded))
      return E;
    markResolveViewLoaded(Binding.Depth->ResolveView, AttachmentKind::Depth,
                         ViewsToClear, AlreadyLoaded);
  }
  if (Binding.Stencil) {
    if (Error E = applyClear(*Binding.Stencil, Binding.Stencil->SampleCount,
                             Binding.RenderArea, AttachmentKind::Stencil,
                             ViewsToClear, AlreadyLoaded))
      return E;
    markResolveViewLoaded(Binding.Stencil->ResolveView, AttachmentKind::Stencil,
                         ViewsToClear, AlreadyLoaded);
  }
  return Error::success();
}

/// (roadmap C4c) `BindingDecl`'s effective stride for this draw: its own
/// static `Stride` unless \p Pipeline declared
/// `VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE` dynamic *and*
/// `vkCmdBindVertexBuffers2EXT` actually supplied one for this binding
/// (`VK_WHOLE_SIZE` marks a slot it didn't -- see the `BindVertexBuffers`
/// replay case). Shared by the vertex-fetch loop and its own bounds check
/// below, so the two can never disagree about which stride a draw used.
uint32_t resolveVertexBindingStride(const GraphicsPipeline &Pipeline,
                                    const GraphicsState &Gfx,
                                    const VertexInputBinding &BindingDecl) {
  if (Pipeline.isDynamic(DynamicStateVertexInputBindingStride) &&
      BindingDecl.Binding < Gfx.VertexBufferStrides.size() &&
      Gfx.VertexBufferStrides[BindingDecl.Binding] != VK_WHOLE_SIZE)
    return static_cast<uint32_t>(Gfx.VertexBufferStrides[BindingDecl.Binding]);
  return BindingDecl.Stride;
}

/// Runs one draw command: materializes the bound descriptor sets, resolves
/// the pipeline's static state against the command buffer's dynamic state,
/// converts the render-target binding and vertex/index bindings into a
/// `feme::graphics::PreparedDraw`, and hands the pair to the software
/// graphics executor. The ICD never acquires knowledge of rasterization,
/// and `FeMeGraphics` never acquires knowledge of `VkRenderPass` (see
/// "Ownership boundary").
/// Roadmap F8a: builds one `feme::cpu::FemeImageDescriptor` per logical
/// input-attachment index a fragment shader's `subpassLoad()` may name,
/// directly from the currently-bound render-target attachments -- not a
/// descriptor-set image -- resolved through `Gfx.ColorAttachmentInputIndices`/
/// `DepthInputAttachmentIndex`/`StencilInputAttachmentIndex`
/// (`vkCmdSetRenderingInputAttachmentIndices`'s mapping, or that command's
/// own identity/absent default: a color attachment maps to its own index
/// when `ColorAttachmentInputIndices` is empty; depth/stencil map to no
/// index at all -- and so are left out of \p Heap entirely -- unless
/// explicitly set, per `VkRenderingInputAttachmentIndexInfo`'s own man
/// page). \p Layouts backs each populated descriptor's single-mip
/// `MipLayouts` entry and must outlive \p Heap.
///
/// Roadmap H2h: \p SubpassInputs, when non-empty, is authoritative instead
/// -- a classic `VkRenderPass`'s current subpass's own resolved input-
/// attachment list (`RenderTargetBinding::Inputs`), one entry per shader
/// `InputAttachmentIndex`, which may name an attachment that is not among
/// \p Attachments at all (a later subpass reading back an earlier
/// subpass's own color output, the exact shape `dEQP-VK.multiview.
/// input_attachments` exercises). `Gfx.ColorAttachmentInputIndices`'s
/// identity-mapping fallback below only ever applies to `vkCmdBeginRendering`
/// (`VK_KHR_dynamic_rendering_local_read`), which has no classic input-
/// attachment list of its own and so always leaves \p SubpassInputs empty.
///
/// Roadmap F8b: a depth (`D16_UNORM`/`D32_FLOAT`) or stencil (`S8_UINT`)
/// attachment's slot is populated exactly like a color one -- the format-
/// decode gap that left every such fetch reading zero was in the CPU
/// runtime's own texel-unpack table (`femeRTUnpackImageTexel`,
/// FeMeRuntimeCPU.c), not here. A `SampleCount > 1` attachment's slot is
/// now populated too, its `MipLayouts` entry addressing every sample of a
/// texel contiguously (`Layout.SampleStride == *ElemSize`, matching
/// Image.cpp's `computeSubresourceLayouts`) rather than being left zeroed.
/// Roadmap F8c then gave this heap a real reader: `feme::StageOpKind::
/// SubpassLoad`'s new `sample` operand, threaded through `SubpassLoadPattern`
/// (SPIRVToLLVMPatterns.cpp) and `lowerFragmentSubpassLoad`/
/// `femeRTFetchTexel2D` (FragmentWrapper.cpp/FeMeRuntimeCPU.c), so
/// `dynamicRenderingLocalReadMultisampledAttachments` now honestly
/// advertises `VK_TRUE`.
///
/// Roadmap H7p: \p SubpassInputSampleCounts carries \p SubpassInputs'
/// *own* per-attachment sample count, one entry per `InputAttachmentIndex`
/// -- distinct from \p SampleCount (the *currently bound pipeline's* own
/// `rasterizationSamples`, still correct for \p Attachments/\p
/// DepthStencil below, since a subpass's own color/depth/stencil
/// attachments always share their pipeline's sample count per the spec).
/// A later subpass's input attachment is not necessarily one of that
/// subpass's own color attachments (`RenderTargetBinding::Inputs`'s own
/// comment: "may be a *different* attachment than any of this subpass's
/// own `Colors`") and so may have been produced by an *earlier* subpass
/// with an entirely different pipeline and sample count -- e.g. a real
/// `dEQP-VK.pipeline.monolithic.multisample.min_sample_shading_enabled.*`
/// case's second (and later) subpasses, each a single-sample
/// `copy_sample_frag` draw (`subpassLoad(imageMS, pushConstants.sampleId)`)
/// reading back the first subpass's genuinely multisampled color output.
/// Using \p SampleCount (that copy pipeline's own `1`) for \p
/// SubpassInputs' `RowPitch`/`SampleStride` there silently mis-addressed
/// every read (`RowPitch` short by the real image's sample-count factor,
/// `SampleStride == 0` so every `sample` operand aliased to the same
/// texel): every real per-sample fetch reads back garbage interleaved
/// with the wrong texel's data instead of `pushConstants.sampleId`'s own
/// sample, which is what actually produced the same-column, same-value
/// "got less unique colors" failure (each of the two `getSingleSampledImage`
/// resolves reading identical, incorrectly-strided data) -- not the
/// `gl_FragCoord`-per-sample-position bug this roadmap entry originally
/// scoped alone (still real and still needed, but insufficient by itself).
Error buildSubpassInputHeap(
    const GraphicsState &Gfx,
    llvm::ArrayRef<feme::graphics::AttachmentView> Attachments,
    const feme::graphics::DepthStencilAttachment &DepthStencil,
    llvm::ArrayRef<feme::graphics::AttachmentView> SubpassInputs,
    llvm::ArrayRef<uint32_t> SubpassInputSampleCounts, uint32_t SampleCount,
    std::vector<feme::cpu::FemeImageDescriptor> &Heap,
    std::vector<feme::cpu::FemeImageSubresourceLayout> &Layouts) {
  auto ColorIndexFor = [&](size_t I) -> uint32_t {
    return I < Gfx.ColorAttachmentInputIndices.size()
               ? Gfx.ColorAttachmentInputIndices[I]
               : static_cast<uint32_t>(I);
  };

  uint32_t MaxIndex = 0;
  bool Any = false;
  auto considerIndex = [&](uint32_t Idx) {
    if (Idx == VK_ATTACHMENT_UNUSED)
      return;
    Any = true;
    MaxIndex = std::max(MaxIndex, Idx);
  };
  // (Roadmap H2h) A classic `VkRenderPass`'s current subpass has its own
  // input-attachment list (`RenderTargetBinding::Inputs`, already resolved
  // one-per-`InputAttachmentIndex` by `buildRenderTargetBinding`), which
  // may name an attachment that is not one of this subpass's own color
  // attachments at all (e.g. a later subpass reading back an earlier
  // subpass's color output) -- `ColorIndexFor`'s identity-mapping
  // fallback, built only for `VK_KHR_dynamic_rendering_local_read` (which
  // has no separate input-attachment concept), cannot see such an
  // attachment. When the current subpass declares any input attachment,
  // \p SubpassInputs is authoritative and used directly, one entry per
  // `InputAttachmentIndex`; otherwise fall back to the dynamic-rendering
  // mapping over \p Attachments/`DepthStencil`.
  if (!SubpassInputs.empty()) {
    for (size_t I = 0; I != SubpassInputs.size(); ++I)
      considerIndex(static_cast<uint32_t>(I));
  } else {
    for (size_t I = 0; I != Attachments.size(); ++I)
      considerIndex(ColorIndexFor(I));
    if (Gfx.DepthInputAttachmentIndex)
      considerIndex(*Gfx.DepthInputAttachmentIndex);
    if (Gfx.StencilInputAttachmentIndex)
      considerIndex(*Gfx.StencilInputAttachmentIndex);
  }
  // (Roadmap L390) A `subpassInput`/`usubpassInput` variable with no
  // `InputAttachmentIndex` decoration at all reads the current subpass's
  // depth/stencil attachment *directly* -- legal only when
  // `pDepthInputAttachmentIndex`/`pStencilInputAttachmentIndex` is `NULL`,
  // meaning no ordinary index ever maps to it (see
  // `feme::kSubpassLoadDirectDepthAttachmentIndex`'s own comment in
  // StageOps.h for the full mechanism). Two extra descriptor slots for
  // this direct access are therefore appended unconditionally, after
  // every ordinary indexed slot, whenever this draw has depth/stencil
  // data to serve them from -- independent of whether
  // `Gfx.DepthInputAttachmentIndex`/`StencilInputAttachmentIndex` is set,
  // and independent of `Any` (this draw may have *no* indexed subpass
  // input at all and still need a direct depth/stencil read -- see
  // `DEPTH_STENCIL_MAPPING_TO_NO_INDEX_DEPTH_CLEAR`/`_STENCIL_CLEAR`'s own
  // single-input-attachment shader in `vktDynamicRenderingLocalReadTests.
  // cpp`), since whether the bound fragment shader actually reaches one is
  // a shader-side fact this host-side function cannot see. (Always
  // appending a placeholder even when no shader ever reads it costs only
  // two descriptor-sized memory writes per draw, with no new
  // normalization-time ambiguity: see `Executor.cpp`'s own
  // `HasSelfReferencingDepthStencilInput`, which excludes exactly these
  // two trailing slots from its "does a real indexed subpass input
  // self-reference this attachment" feedback-loop scan, since they always
  // equal `DepthStencil.Depth`/`Stencil`'s own pointer by construction and
  // would otherwise force every single depth/stencil draw onto the late
  // depth/stencil-test path --
  // `DepthStencilResolveSkipsAspectResolveAttachmentDoesNotHave`, this
  // mechanism's own regression test, caught exactly that.)
  bool NeedsDirectDepthStencil =
      !DepthStencil.Depth.Data.empty() || !DepthStencil.Stencil.Data.empty();
  if (!Any && !NeedsDirectDepthStencil)
    return Error::success();

  uint32_t IndexedCount = Any ? MaxIndex + 1 : 0;
  uint32_t DirectDepthIdx = IndexedCount;
  uint32_t DirectStencilIdx = IndexedCount + 1;
  Heap.assign(IndexedCount + 2, feme::cpu::FemeImageDescriptor{});
  Layouts.assign(IndexedCount + 2, feme::cpu::FemeImageSubresourceLayout{});

  auto populate = [&](uint32_t Idx, const feme::graphics::AttachmentView &View,
                      uint32_t ViewSampleCount) -> Error {
    if (Idx == VK_ATTACHMENT_UNUSED || View.Data.empty())
      return Error::success();
    Expected<uint32_t> ElemSize =
        feme::graphics::getFixtureFormatElementSize(View.Format);
    if (!ElemSize)
      return ElemSize.takeError();
    feme::cpu::FemeImageDescriptor &Dst = Heap[Idx];
    Dst.Data = View.Data.data();
    Dst.SizeInBytes = View.Data.size();
    Dst.Dimension = static_cast<uint32_t>(feme::cpu::ImageDimension::Texture2D);
    Dst.Format = static_cast<uint32_t>(View.Format);
    Dst.Width = View.Width;
    Dst.Height = View.Height;
    Dst.Depth = 1;
    Dst.MipLevels = 1;
    Dst.ArrayLayers = 1;
    Dst.PlaneCount = 1;
    Dst.SampleCount = ViewSampleCount;
    Dst.Flags = feme::cpu::FEME_IMAGE_SAMPLED;
    feme::cpu::FemeImageSubresourceLayout &Layout = Layouts[Idx];
    Layout.Offset = 0;
    // Every sample of one texel is stored contiguously (matching
    // Image.cpp's `computeSubresourceLayouts`), so a row is `Width`
    // texels of `ViewSampleCount * *ElemSize` bytes each.
    Layout.RowPitch = uint64_t(View.Width) * *ElemSize * ViewSampleCount;
    Layout.SlicePitch = Layout.RowPitch * View.Height;
    Layout.SampleStride = ViewSampleCount > 1 ? *ElemSize : 0;
    Dst.MipLayouts = &Layout;
    Dst.MipLayoutCount = 1;
    return Error::success();
  };

  if (!SubpassInputs.empty()) {
    for (size_t I = 0; I != SubpassInputs.size(); ++I) {
      // (roadmap H7p) Each input attachment's own sample count, not the
      // current (possibly single-sample) pipeline's -- see this
      // function's own comment above.
      uint32_t ViewSampleCount =
          I < SubpassInputSampleCounts.size() ? SubpassInputSampleCounts[I]
                                              : SampleCount;
      if (Error E = populate(static_cast<uint32_t>(I), SubpassInputs[I],
                            ViewSampleCount))
        return E;
    }
  } else {
    for (size_t I = 0; I != Attachments.size(); ++I)
      if (Error E = populate(ColorIndexFor(I), Attachments[I], SampleCount))
        return E;
    if (Gfx.DepthInputAttachmentIndex)
      if (Error E = populate(*Gfx.DepthInputAttachmentIndex,
                            DepthStencil.Depth, SampleCount))
        return E;
    if (Gfx.StencilInputAttachmentIndex)
      if (Error E = populate(*Gfx.StencilInputAttachmentIndex,
                            DepthStencil.Stencil, SampleCount))
        return E;
  }
  // (Roadmap L390) The two always-appended tail slots, independent of any
  // index mapping above, are populated from whatever `Depth`/`Stencil`
  // view this draw already has -- for a classic render pass with no
  // subpass input declared at all (this function's early call sites
  // above never touch `DepthStencil` in that case), that view may still
  // be raw, not-yet-per-aspect-split combined depth-stencil data (e.g.
  // `VK_FORMAT_D24_UNORM_S8_UINT`'s own packed texel layout) that
  // `getFixtureFormatElementSize` (via `populate`'s own `ElemSize` call)
  // has no entry for, unlike the legitimately-indexed slots above, which
  // are only ever populated from a real, already-per-aspect-resolved
  // attachment view a decorated `SubpassLoad` can actually reach. Rather
  // than failing the whole draw over a placeholder slot no legally-
  // generated shader could ever read anyway (a `subpassInput` with no
  // `InputAttachmentIndex` is impossible to declare unless the matching
  // index was genuinely left `NULL` at the API level -- see
  // `kSubpassLoadDirectDepthAttachmentIndex`'s own comment), silently
  // leave such a slot as an empty placeholder instead.
  auto populateDirect = [&](uint32_t Idx,
                           const feme::graphics::AttachmentView &View,
                           uint32_t ViewSampleCount) -> Error {
    if (Error E = populate(Idx, View, ViewSampleCount)) {
      consumeError(std::move(E));
      return Error::success();
    }
    return Error::success();
  };
  if (Error E = populateDirect(DirectDepthIdx, DepthStencil.Depth, SampleCount))
    return E;
  if (Error E =
          populateDirect(DirectStencilIdx, DepthStencil.Stencil, SampleCount))
    return E;
  return Error::success();
}

/// (Roadmap H2) Slices one already-resolved, possibly-layered
/// `AttachmentView` down to array layer \p Layer alone -- the view a
/// multiview render-pass instance's view \p Layer actually renders into,
/// per "each set `viewMask` bit maps onto the same-numbered attachment
/// layer" (`RenderTargetBinding::ViewMask`'s own comment). An empty \p View
/// (an unbound/unused attachment slot) or a single-layer one (the common,
/// non-multiview case) is returned unchanged -- slicing layer 0 out of a
/// one-layer view is exactly that view.
feme::graphics::AttachmentView
sliceAttachmentLayer(const feme::graphics::AttachmentView &View,
                     uint32_t Layer) {
  if (View.Data.empty() || View.ArrayLayers <= 1)
    return View;
  feme::graphics::AttachmentView Sliced = View;
  uint64_t LayerSizeBytes = View.Data.size() / View.ArrayLayers;
  uint64_t Offset =
      feme::graphics::getAttachmentLayerByteOffset(Layer, LayerSizeBytes);
  Sliced.Data = View.Data.slice(Offset, LayerSizeBytes);
  Sliced.ArrayLayers = 1;
  return Sliced;
}

/// (Roadmap H2f) One occlusion query currently active between
/// `vkCmdBeginQuery`/`vkCmdEndQuery`: its pool, its first query index, and
/// how many consecutive indices it spans (its active subpass's view mask
/// popcount, 1 outside multiview -- see `QueryPool.h`'s file comment).
/// Tracked as an explicit list of these rather than a plain `QueryPool *`
/// set, since `ViewCount` is needed at every draw to route each rendered
/// view's own passed-sample count to its own query index instead of
/// broadcasting one combined total to every index the query spans.
struct ActiveOcclusionQuery {
  QueryPool *Pool = nullptr;
  uint32_t FirstQuery = 0;
  uint32_t ViewCount = 1;
};


/// The render-target attachments a draw reads/writes, resolved once from
/// `GraphicsState::Binding`: every color attachment (and, if any resolves,
/// every resolve target), the depth/stencil attachment, and the current
/// subpass's own input-attachment list. Shared between `runDraw` and
/// `runMeshDraw` (roadmap H6f): a mesh pipeline draw binds no vertex/index
/// buffers of its own (`GraphicsPipeline::hasMeshStages()`'s own
/// mutual-exclusion with vertex state, `GraphicsPipeline.cpp`'s
/// `translateFixedFunctionState`), but reads/writes the exact same
/// attachment set a vertex-pipeline draw does.
struct ResolvedDrawAttachments {
  std::vector<feme::graphics::AttachmentView> Attachments;
  std::vector<feme::graphics::AttachmentView> ResolveAttachments;
  /// (Roadmap L379(a)) Parallel index-for-index with `ResolveAttachments`
  /// -- see `feme::graphics::PreparedDraw::ColorResolveModes`'s own
  /// comment for why this is a flat, never-per-layer-sliced array.
  std::vector<feme::graphics::ColorResolveMode> ColorResolveModes;
  feme::graphics::DepthStencilAttachment DepthStencil;
  /// (Roadmap K6) `VK_KHR_depth_stencil_resolve`'s own resolve targets,
  /// mirroring `ResolveAttachments`' role for color but for depth/stencil:
  /// `Depth`/`Stencil` are each either the resolved `AttachmentView` for
  /// that half (its own `RenderTargetView::ResolveView` was set, `Binding.
  /// Depth`/`Binding.Stencil` non-null) or left default-constructed (empty
  /// `Data`) when that half is not resolving.
  feme::graphics::DepthStencilAttachment DepthStencilResolve;
  std::vector<feme::graphics::AttachmentView> SubpassInputs;
  /// (Roadmap H7p) `SubpassInputs[I]`'s own real sample count -- see
  /// `buildSubpassInputHeap`'s own comment for why this cannot be assumed
  /// to be the current draw's pipeline's sample count.
  std::vector<uint32_t> SubpassInputSampleCounts;
};

/// Validates a draw's render-target binding against \p Pipeline's own
/// declared shape (in a render pass instance, matching color/depth/stencil
/// attachment counts) and resolves every attachment `runPreparedDraw` below
/// needs, regardless of whether the draw that follows is a vertex-pipeline
/// or mesh-pipeline one.
Expected<ResolvedDrawAttachments>
resolveDrawAttachments(const GraphicsPipeline &Pipeline,
                       const GraphicsState &Gfx) {
  if (!Gfx.Rendering)
    return createStringError(inconvertibleErrorCode(),
                             "a draw must be recorded inside a render pass "
                             "instance");
  // (Roadmap L498) The spec (`VUID-vkCmdDraw-colorAttachmentCount-06179`)
  // does require the bound pipeline's own declared
  // `VkPipelineRenderingCreateInfo::colorAttachmentCount` to equal the
  // render target's (`VkRenderingInfo::colorAttachmentCount`), but real
  // conformant hardware tolerates (and `dEQP-VK.pipeline.*.misc.
  // interpolate_at_sample_no_sample_shading`, run without validation
  // layers, deliberately exercises) a pipeline declaring *fewer* color
  // attachments than the render target it is drawn against: the pipeline
  // simply never reads or writes the render target's extra slots, same as
  // any other "unused" color attachment. So this only needs to walk the
  // first `Pipeline.colorAttachmentCount()` of `Gfx.Binding.Colors`
  // (treating a short render target's missing trailing slots as unused,
  // exactly like an explicit `imageView == VK_NULL_HANDLE` slot already
  // is below) rather than hard-require the two counts to match.
  auto ColorAt = [&](uint32_t I) -> const RenderTargetView & {
    static const RenderTargetView Unused;
    return I < Gfx.Binding.Colors.size() ? Gfx.Binding.Colors[I] : Unused;
  };
  // (Roadmap L417) Enabling depth test/write/bounds-test with no bound
  // depth attachment is legal too, exactly like the stencil case
  // immediately below (`dEQP-VK.renderpasses.dynamic_rendering.*.
  // suballocation.ignore_ds_aspect.*.stencil_attachment_depth_aspect.*`,
  // which binds only a combined depth/stencil image's stencil aspect):
  // the spec treats it as a no-op, not an error, so `Executor.cpp`'s
  // `executeDraws` is the one place that forces the effective
  // `TestEnable`/`WriteEnable`/`BoundsTestEnable` off in that case --
  // nothing to reject here. This used to hard-error, latching the device
  // lost, for every pipeline whose static depth state enabled
  // testing/writes against such a render target.
  // (Roadmap L394) Stencil testing with no bound stencil attachment is
  // legal (`dEQP-VK.pipeline.*.stencil.no_stencil_att.*`'s own shape): the
  // spec treats it as a no-op, not an error, so `Executor.cpp`'s
  // `executeDraws` is the one place that forces the effective
  // `TestEnable` off in that case -- nothing to
  // reject here.

  ResolvedDrawAttachments Resolved;
  bool AnyResolve = false;
  for (uint32_t I = 0; I != Pipeline.colorAttachmentCount(); ++I) {
    const RenderTargetView &View = ColorAt(I);
    if (!View.View) {
      // (Roadmap E5) `VK_KHR_maintenance5`: a `VkRenderingAttachmentInfo`
      // with `imageView == VK_NULL_HANDLE` is a color slot that is present
      // (it still counts against the pipeline's `colorAttachmentCount`)
      // but unused -- nothing is read from or written to it, so it needs
      // neither a bound image nor a sample-count match with the pipeline.
      // An empty `Data` member is this executor's existing "not bound"
      // convention (see PreparedDraw.h's `DepthStencilAttachment` comment).
      Resolved.Attachments.push_back(feme::graphics::AttachmentView{});
      continue;
    }
    Expected<feme::graphics::AttachmentView> Attachment =
        resolveAttachmentView(View.View);
    if (!Attachment)
      return Attachment.takeError();
    if (View.SampleCount != Pipeline.sampleCount())
      return createStringError(inconvertibleErrorCode(),
                               "the render target's sample count disagrees "
                               "with the bound pipeline's");
    Resolved.Attachments.push_back(*Attachment);
    AnyResolve |= View.ResolveView != nullptr;
  }
  if (AnyResolve)
    // (roadmap L379) `VkRenderingAttachmentInfo::resolveMode` is set
    // *per color attachment*, independently of every other one -- nothing
    // in the spec requires every bound color attachment of one render
    // target to resolve together. A real, common shape this executor must
    // accept (found via a genuine `DeviceLost`,
    // `dEQP-VK.renderpasses.dynamic_rendering.*.suballocation.multisample.*`)
    // binds one color attachment purely as a same-subpass input (its own
    // `resolveMode` left `VK_RESOLVE_MODE_NONE`) alongside others that do
    // resolve into a real multisample-to-singlesample destination -- a
    // bound-but-non-resolving attachment is exactly as legitimate as an
    // entirely-unused one, so this loop must not hard-error on it either;
    // it is simply left out of `Resolved.ResolveAttachments` for this
    // attachment's own index, exactly like the explicitly-unused case.
    for (uint32_t I = 0; I != Pipeline.colorAttachmentCount(); ++I) {
      const RenderTargetView &View = ColorAt(I);
      if (!View.View || !View.ResolveView) {
        // An unused attachment slot never resolves either way (its
        // `resolveMode` is ignored, per `VkRenderingAttachmentInfo`'s
        // spec), regardless of whether the others do. Likewise, a used
        // attachment with no `ResolveView` of its own simply opted out of
        // resolving.
        Resolved.ResolveAttachments.push_back(feme::graphics::AttachmentView{});
        Resolved.ColorResolveModes.push_back(
            feme::graphics::ColorResolveMode::Average);
        continue;
      }
      Expected<feme::graphics::AttachmentView> Attachment =
          resolveAttachmentView(View.ResolveView);
      if (!Attachment)
        return Attachment.takeError();
      Resolved.ResolveAttachments.push_back(*Attachment);
      // (roadmap L379(a)) `View.ColorResolveMode` carries
      // `VK_RESOLVE_MODE_SAMPLE_ZERO_BIT`/`VK_RESOLVE_MODE_AVERAGE_BIT`
      // verbatim from `normalizeRenderingAttachment`/the classic-render-
      // pass color loop above -- map onto the API-agnostic
      // `feme::graphics::ColorResolveMode` enum `Executor.cpp` consumes.
      Resolved.ColorResolveModes.push_back(
          View.ColorResolveMode == VK_RESOLVE_MODE_SAMPLE_ZERO_BIT
              ? feme::graphics::ColorResolveMode::SampleZero
              : feme::graphics::ColorResolveMode::Average);
    }

  if (Gfx.Binding.Depth) {
    Expected<feme::graphics::AttachmentView> Attachment =
        resolveAttachmentView(Gfx.Binding.Depth->View);
    if (!Attachment)
      return Attachment.takeError();
    Resolved.DepthStencil.Depth = *Attachment;
    if (Gfx.Binding.Depth->ResolveView) {
      Expected<feme::graphics::AttachmentView> ResolveAttachment =
          resolveAttachmentView(Gfx.Binding.Depth->ResolveView);
      if (!ResolveAttachment)
        return ResolveAttachment.takeError();
      Resolved.DepthStencilResolve.Depth = *ResolveAttachment;
    }
  }
  if (Gfx.Binding.Stencil) {
    Expected<feme::graphics::AttachmentView> Attachment =
        resolveAttachmentView(Gfx.Binding.Stencil->View);
    if (!Attachment)
      return Attachment.takeError();
    Resolved.DepthStencil.Stencil = *Attachment;
    if (Gfx.Binding.Stencil->ResolveView) {
      Expected<feme::graphics::AttachmentView> ResolveAttachment =
          resolveAttachmentView(Gfx.Binding.Stencil->ResolveView);
      if (!ResolveAttachment)
        return ResolveAttachment.takeError();
      Resolved.DepthStencilResolve.Stencil = *ResolveAttachment;
    }
  }

  // (Roadmap H2h) `Gfx.Binding.Inputs` -- a classic `VkRenderPass`'s
  // current subpass's own input-attachment list, one entry per shader
  // `InputAttachmentIndex` -- is resolved here exactly like every other
  // attachment above, rather than derived from `Attachments`
  // (this subpass's own color attachments) the way the dynamic-rendering
  // fallback in `buildSubpassInputHeap` does: a classic subpass's input
  // attachment may be a different render-pass attachment entirely (e.g. an
  // earlier subpass's own color output).
  Resolved.SubpassInputs.reserve(Gfx.Binding.Inputs.size());
  Resolved.SubpassInputSampleCounts.reserve(Gfx.Binding.Inputs.size());
  for (ImageView *View : Gfx.Binding.Inputs) {
    if (!View) {
      Resolved.SubpassInputs.push_back(feme::graphics::AttachmentView{});
      Resolved.SubpassInputSampleCounts.push_back(0);
      continue;
    }
    Expected<feme::graphics::AttachmentView> Attachment =
        resolveAttachmentView(View);
    if (!Attachment)
      return Attachment.takeError();
    Resolved.SubpassInputs.push_back(*Attachment);
    // (Roadmap H7p) This input attachment's own real sample count -- see
    // `buildSubpassInputHeap`'s own comment for why it must not be
    // assumed to equal this draw's own pipeline's `SampleCount` below.
    Resolved.SubpassInputSampleCounts.push_back(View->image()->sampleCount());
  }
  return Resolved;
}

/// Runs one already-populated \p Prepared (its `VertexBuffers`/`IndexBuffer`/
/// `Draws`, or `MeshDraws` for a mesh pipeline, already set by the caller)
/// against \p Resolved's attachments: fills in the remaining fields common
/// to both draw kinds (bound resources, viewport/scissor, color attachment
/// locations) and runs the (Roadmap H2) per-multiview-bit loop that resolves
/// each view's own sliced attachments, builds its subpass-input heap, and
/// hands the result to `feme::graphics::executeDraws` -- the single path
/// every `vkCmdDraw*`/`vkCmdDrawMeshTasks*` command funnels through
/// (roadmap H6f).
Error runPreparedDraw(
    const GraphicsPipeline &Pipeline, GraphicsState &Gfx,
    const ResolvedDrawAttachments &Resolved,
    llvm::ArrayRef<BoundSetState> BoundSets,
    llvm::ArrayRef<uint8_t> PushConstants,
    llvm::ArrayRef<ActiveOcclusionQuery> ActiveOcclusionQueries,
    llvm::ArrayRef<ActivePipelineStatsQuery> ActivePipelineStatsQueries,
    feme::graphics::PreparedDraw &Prepared, ThreadPoolInterface *ComputePool) {
  const std::vector<feme::graphics::AttachmentView> &Attachments =
      Resolved.Attachments;
  const std::vector<feme::graphics::AttachmentView> &ResolveAttachments =
      Resolved.ResolveAttachments;
  const std::vector<feme::graphics::ColorResolveMode> &ColorResolveModes =
      Resolved.ColorResolveModes;
  const feme::graphics::DepthStencilAttachment &DepthStencil =
      Resolved.DepthStencil;
  const feme::graphics::DepthStencilAttachment &DepthStencilResolve =
      Resolved.DepthStencilResolve;
  const std::vector<feme::graphics::AttachmentView> &SubpassInputs =
      Resolved.SubpassInputs;
  const std::vector<uint32_t> &SubpassInputSampleCounts =
      Resolved.SubpassInputSampleCounts;

  auto PreparedResources = buildBoundResources(BoundSets);
  if (!PreparedResources)
    return PreparedResources.takeError();
  MaterializedBoundResources Materialized = std::move(*PreparedResources);
  feme::cpu::DispatchResources Resources;
  Resources.BoundResources = Materialized.Bindings;
  Resources.BoundImages = Materialized.ImageBindings;
  Resources.BoundSamplers = Materialized.SamplerBindings;
  Resources.RootConstants = PushConstants;
  std::optional<RayQueryBinding> Rays;
  if (Gfx.ExecutionDevice) {
    Rays.emplace(*Gfx.ExecutionDevice);
    Resources.RayContext = Rays->get();
  }

  // The scissor array a draw actually rasterizes against is the intersection
  // of the pipeline's (or `vkCmdSetScissor*`'s) rectangles and the render
  // area: "the render area" is part of the render-target binding, and
  // nothing outside it may be written.
  llvm::ArrayRef<feme::graphics::ScissorRect> ResolvedScissors =
      Pipeline.resolveScissor(Gfx.Dynamic);
  const VkRect2D &Area = Gfx.Binding.RenderArea;
  llvm::SmallVector<feme::graphics::ScissorRect, MaxViewportCount> Scissors;
  Scissors.reserve(ResolvedScissors.size());
  for (const feme::graphics::ScissorRect &ResolvedScissor : ResolvedScissors) {
    feme::graphics::ScissorRect Clipped = ResolvedScissor;
    int32_t MinX = std::max(Clipped.X, Area.offset.x);
    int32_t MinY = std::max(Clipped.Y, Area.offset.y);
    int64_t MaxX =
        std::min<int64_t>(int64_t(Clipped.X) + Clipped.Width,
                          int64_t(Area.offset.x) + Area.extent.width);
    int64_t MaxY =
        std::min<int64_t>(int64_t(Clipped.Y) + Clipped.Height,
                          int64_t(Area.offset.y) + Area.extent.height);
    Clipped.X = MinX;
    Clipped.Y = MinY;
    Clipped.Width = MaxX > MinX ? uint32_t(MaxX - MinX) : 0;
    Clipped.Height = MaxY > MinY ? uint32_t(MaxY - MinY) : 0;
    Scissors.push_back(Clipped);
  }

  Prepared.Viewports.assign(Pipeline.resolveViewport(Gfx.Dynamic).begin(),
                            Pipeline.resolveViewport(Gfx.Dynamic).end());
  Prepared.Scissors.assign(Scissors.begin(), Scissors.end());
  Prepared.Resources = Resources;
  // (roadmap F8) `vkCmdSetRenderingAttachmentLocations`'s current mapping;
  // empty (the identity default) unless a dynamic-rendering instance's own
  // `vkCmdSetRenderingAttachmentLocations` call set one.
  Prepared.ColorAttachmentLocations = Gfx.ColorAttachmentLocations;

  // (Roadmap H2) A non-multiview render-target binding (`ViewMask == 0`,
  // the overwhelming common case) runs the pipeline exactly once, at
  // (implicit) view 0; a multiview one (`RenderTargetBinding::ViewMask`)
  // runs it once per set bit, each writing that bit's own attachment array
  // layer (`sliceAttachmentLayer`) and reading that bit back as
  // `gl_ViewIndex` (`PreparedDraw::ViewIndex`) -- see `SubpassDescription::
  // ViewMask`'s own comment for why this needs no explicit `gl_Layer`
  // write to be correct.
  //
  // (Roadmap H2f) Each view's own passed-sample count is tracked
  // separately (`PassedSamples`, reset per view) rather than summed across
  // every rendered view into one combined total: a multiview occlusion
  // query's `ViewCount` slots (`ActiveOcclusionQuery::ViewCount`) each need
  // their own view's count, not every slot sharing the sum across all
  // views -- see `QueryPool.h`'s file comment and
  // `ActiveOcclusionQuery`'s own comment above.
  // (Roadmap H5e-e) Only a genuine multiview instance (`ViewMask != 0`)
  // pre-slices each attachment down to one view's own single array layer
  // before the draw runs: multiview's `gl_ViewIndex` maps each such view
  // directly onto that same-numbered layer with no shader-side `gl_Layer`
  // write needed (see the comment above). A plain layered render target
  // (no multiview at all, `ViewMask == 0`) instead leaves every attachment
  // at its full, unsliced layer range, exactly as `Executor.cpp`'s own
  // per-primitive `gl_Layer`/`SV_RenderTargetArrayIndex` routing
  // (`resolvePrimitiveState`/`sliceAttachmentLayer`) already expects to
  // find it: pre-slicing to "view 0" here regardless left a geometry
  // stage's `gl_Layer` output with only ever a single, already-sliced
  // layer to address (`getDrawLayerCount` saw `ArrayLayers == 1` no
  // matter how many layers the attachment view actually covered),
  // silently discarding every primitive routed to any layer but the
  // first -- the root cause behind `dEQP-VK.geometry.layered.*`'s
  // `render_to_one`/`multiple_layers_per_invocation` "rendered images are
  // incorrect" bucket.
  bool IsMultiview = Gfx.Binding.ViewMask != 0;
  uint32_t ViewMask = IsMultiview ? Gfx.Binding.ViewMask : 1u;
  uint32_t EnumeratedViewIndex = 0;
  for (uint32_t ViewIndex = 0; ViewMask != 0; ++ViewIndex, ViewMask >>= 1) {
    if ((ViewMask & 1u) == 0)
      continue;

    std::vector<feme::graphics::AttachmentView> ViewAttachments;
    std::vector<feme::graphics::AttachmentView> ViewSubpassInputs;
    std::vector<feme::graphics::AttachmentView> ViewResolveAttachments;
    feme::graphics::DepthStencilAttachment ViewDepthStencil;
    feme::graphics::DepthStencilAttachment ViewDepthStencilResolve;
    if (IsMultiview) {
      ViewAttachments.reserve(Attachments.size());
      for (const feme::graphics::AttachmentView &A : Attachments)
        ViewAttachments.push_back(sliceAttachmentLayer(A, ViewIndex));
      ViewSubpassInputs.reserve(SubpassInputs.size());
      for (const feme::graphics::AttachmentView &A : SubpassInputs)
        ViewSubpassInputs.push_back(sliceAttachmentLayer(A, ViewIndex));

      // (Roadmap H2) Resolve attachments and the depth/stencil attachment
      // are multiview-array images too, exactly like the color attachments
      // sliced into `ViewAttachments` above; slicing only `Attachments`
      // and leaving `ResolveAttachments`/`DepthStencil` pointed at every
      // view's own shared, unsliced (layer 0) image regresses every case
      // that reads depth/stencil or a resolve target back per view (e.g.
      // multiview occlusion queries, which read `DepthStencil` for the
      // early depth/stencil test).
      ViewResolveAttachments.reserve(ResolveAttachments.size());
      for (const feme::graphics::AttachmentView &A : ResolveAttachments)
        ViewResolveAttachments.push_back(sliceAttachmentLayer(A, ViewIndex));
      ViewDepthStencil.Depth =
          sliceAttachmentLayer(DepthStencil.Depth, ViewIndex);
      ViewDepthStencil.Stencil =
          sliceAttachmentLayer(DepthStencil.Stencil, ViewIndex);
      ViewDepthStencilResolve.Depth =
          sliceAttachmentLayer(DepthStencilResolve.Depth, ViewIndex);
      ViewDepthStencilResolve.Stencil =
          sliceAttachmentLayer(DepthStencilResolve.Stencil, ViewIndex);
    } else {
      ViewAttachments = Attachments;
      ViewSubpassInputs = SubpassInputs;
      ViewResolveAttachments = ResolveAttachments;
      ViewDepthStencil = DepthStencil;
      ViewDepthStencilResolve = DepthStencilResolve;
    }

    std::vector<feme::cpu::FemeImageDescriptor> SubpassInputHeap;
    std::vector<feme::cpu::FemeImageSubresourceLayout> SubpassInputLayouts;
    if (Error E = buildSubpassInputHeap(
            Gfx, ViewAttachments, ViewDepthStencil, ViewSubpassInputs,
            SubpassInputSampleCounts, Pipeline.sampleCount(), SubpassInputHeap,
            SubpassInputLayouts))
      return E;

    uint64_t PassedSamples = 0;
    Prepared.PassedSampleCounter = &PassedSamples;
    feme::graphics::PreparedDraw::PipelineStatsCounters LocalStats;
    Prepared.Stats =
        ActivePipelineStatsQueries.empty() ? nullptr : &LocalStats;
    Prepared.Attachments = ViewAttachments;
    Prepared.ResolveAttachments = ViewResolveAttachments;
    // (roadmap L379(a)) Never per-multiview-layer sliced -- see
    // `PreparedDraw::ColorResolveModes`'s own comment -- so it is simply
    // pointed straight at `Resolved`'s own (whole-draw-lifetime) storage,
    // unlike every per-view `View*` copy above.
    Prepared.ColorResolveModes = ColorResolveModes;
    Prepared.DepthStencil = ViewDepthStencil;
    Prepared.DepthStencilResolve = ViewDepthStencilResolve;
    Prepared.SubpassInputHeap = SubpassInputHeap;
    Prepared.ViewIndex = ViewIndex;

    // Tiles own disjoint pixels and merge their query counters, so running
    // them on the device's compute pool matches the sequential result.
    const feme::graphics::GraphicsPipeline &ExecPipeline =
        Pipeline.buildExecutorPipeline(Gfx.Dynamic);
    if (Error E = ComputePool
                      ? feme::graphics::executeDraws(ExecPipeline, Prepared,
                                                     *ComputePool)
                      : feme::graphics::executeDraws(ExecPipeline, Prepared))
      return E;

    for (const ActiveOcclusionQuery &Query : ActiveOcclusionQueries)
      if (EnumeratedViewIndex < Query.ViewCount)
        Query.Pool->accumulateOcclusionSamples(
            Query.FirstQuery + EnumeratedViewIndex, PassedSamples);
    // (roadmap H9) Every rendered multiview view's own contribution sums
    // into the same pipeline-statistics query index (see
    // `ActivePipelineStatsQuery`'s own comment for why this differs from
    // occlusion queries' per-view slot attribution above).
    if (Prepared.Stats)
      accumulatePipelineStats(ActivePipelineStatsQueries, LocalStats);
    ++EnumeratedViewIndex;
  }
  return Error::success();
}

/// (Roadmap L127) Whether any of \p Pipeline's own `VkVertexInputAttribute
/// Description`s actually reads from \p Binding. The Vulkan spec permits a
/// `VkVertexInputBindingDescription` with no attribute referencing it at
/// all (`dEQP-VK.pipeline.monolithic.vertex_input.misc.unused_binding`'s
/// own shape: two bindings declared, but every attribute reads from
/// binding 0 only) -- such a binding is simply never fetched from, so it
/// need not actually be bound to a buffer at draw time either. Shared
/// between `runDraw`'s own per-binding fetch loop and
/// `validateDrawFetchBounds`'s pre-draw check so the two can never
/// disagree on which bindings are actually load-bearing.
///
/// (roadmap L400) A `VkVertexInputAttributeDescription` referencing \p
/// Binding is not, by itself, enough: the Vulkan spec's draw-time
/// requirement (e.g. VUID-vkCmdDraw-None-04914) only covers bindings
/// "accessed via vertex input variables declared in the vertex shader
/// entry point's interface" -- a vertex shader may legally never declare
/// an input at a location the pipeline's own attribute table names (e.g.
/// one that draws entirely from `gl_VertexIndex`-indexed constants,
/// ignoring the CTS framework's own default one-binding/one-attribute
/// vertex input state wholesale, as
/// `dEQP-VK.renderpasses.*.suballocation.multisample_resolve.
/// mixed_sample_count.mixed_sample_count_subpasses` does). Consulting
/// `Pipeline.usedVertexInputLocations()` (populated from the vertex
/// shader's own reflected signature, not the pipeline's attribute table)
/// tells the two cases apart.
bool bindingHasAnyAttribute(const GraphicsPipeline &Pipeline,
                            uint32_t Binding) {
  llvm::ArrayRef<uint32_t> UsedLocations = Pipeline.usedVertexInputLocations();
  auto isUsed = [&](uint32_t Location) {
    return llvm::is_contained(UsedLocations, Location);
  };
  for (const VertexInputAttribute &Attr : Pipeline.vertexAttributes())
    if (Attr.Binding == Binding && isUsed(Attr.Location))
      return true;
  return false;
}

/// Builds and runs a vertex-pipeline draw (`vkCmdDraw`/`vkCmdDrawIndexed`, or
/// one command read back from an indirect buffer): resolves the render
/// target's attachments (`resolveDrawAttachments`), fetches every bound
/// vertex buffer the pipeline declares (and the index buffer, for an
/// indexed \p Draw), then hands the result to `runPreparedDraw` -- the
/// same shared path `runMeshDraw` below uses for a mesh pipeline.
Error runDraw(
    const GraphicsPipeline &Pipeline, GraphicsState &Gfx,
    const feme::graphics::DrawCommand &Draw,
    llvm::ArrayRef<BoundSetState> BoundSets,
    llvm::ArrayRef<uint8_t> PushConstants,
    llvm::ArrayRef<ActiveOcclusionQuery> ActiveOcclusionQueries,
    llvm::ArrayRef<ActivePipelineStatsQuery> ActivePipelineStatsQueries,
    ThreadPoolInterface *ComputePool) {
  Expected<ResolvedDrawAttachments> Resolved =
      resolveDrawAttachments(Pipeline, Gfx);
  if (!Resolved)
    return Resolved.takeError();

  // Vertex fetch: one `VertexBufferBinding` per bound buffer the pipeline
  // declares, carrying the attributes that binding supplies.
  std::vector<std::vector<feme::graphics::VertexAttribute>> AttributeStorage;
  std::vector<feme::graphics::VertexBufferBinding> VertexBuffers;
  for (const VertexInputBinding &BindingDecl : Pipeline.vertexBindings()) {
    // (Roadmap L127) A binding no attribute reads from is never fetched
    // from, so it need not be bound at all -- see `bindingHasAnyAttribute`.
    if (!bindingHasAnyAttribute(Pipeline, BindingDecl.Binding))
      continue;
    if (BindingDecl.Binding >= Gfx.VertexBuffers.size() ||
        !Gfx.VertexBuffers[BindingDecl.Binding] ||
        !Gfx.VertexBuffers[BindingDecl.Binding]->isBound())
      return createStringError(inconvertibleErrorCode(),
                               "vertex binding %u is not bound to a buffer",
                               BindingDecl.Binding);
    Buffer &Buf = *Gfx.VertexBuffers[BindingDecl.Binding];
    VkDeviceSize Offset = Gfx.VertexBufferOffsets[BindingDecl.Binding];
    if (Offset > Buf.size())
      return createStringError(inconvertibleErrorCode(),
                               "vertex binding %u's offset is out of range "
                               "of its buffer",
                               BindingDecl.Binding);
    VkDeviceSize BoundLen = Buf.size() - Offset;
    // (H46) dataForRange() covers the same "is this whole span resident"
    // question as the old data()+Offset pointer math, but will also
    // correctly fail a genuinely sparse, partially-resident future binding
    // instead of silently reading past an unbound hole.
    void *VBData = Buf.dataForRange(Offset, BoundLen);
    if (!VBData)
      return createStringError(inconvertibleErrorCode(),
                               "vertex binding %u is not fully resident",
                               BindingDecl.Binding);

    std::vector<feme::graphics::VertexAttribute> Attributes;
    for (const VertexInputAttribute &Attr : Pipeline.vertexAttributes())
      if (Attr.Binding == BindingDecl.Binding)
        Attributes.push_back(feme::graphics::VertexAttribute{
            Attr.Location, Attr.Format, Attr.Offset});
    AttributeStorage.push_back(std::move(Attributes));

    feme::graphics::VertexBufferBinding VB;
    VB.Binding = BindingDecl.Binding;
    VB.Stride = resolveVertexBindingStride(Pipeline, Gfx, BindingDecl);
    VB.Data = llvm::ArrayRef<uint8_t>(static_cast<const uint8_t *>(VBData),
                                      static_cast<size_t>(BoundLen));
    VB.Attributes = AttributeStorage.back();
    VB.PerInstance = BindingDecl.PerInstance;
    VB.Divisor = BindingDecl.Divisor;
    VertexBuffers.push_back(VB);
  }

  feme::graphics::IndexBufferBinding IndexBinding;
  if (Draw.Indexed) {
    if (!Gfx.IndexBufferBound)
      return createStringError(inconvertibleErrorCode(),
                               "an indexed draw has no bound index buffer");
    if (Gfx.IndexType != VK_INDEX_TYPE_UINT8 &&
        Gfx.IndexType != VK_INDEX_TYPE_UINT16 &&
        Gfx.IndexType != VK_INDEX_TYPE_UINT32)
      return createStringError(inconvertibleErrorCode(),
                               "only 8-, 16-, and 32-bit index types are "
                               "implemented");
    IndexBinding.Type = Gfx.IndexType == VK_INDEX_TYPE_UINT8
                            ? feme::graphics::IndexType::UInt8
                        : Gfx.IndexType == VK_INDEX_TYPE_UINT16
                            ? feme::graphics::IndexType::UInt16
                            : feme::graphics::IndexType::UInt32;
    // (Roadmap L134(a)) `VK_KHR_maintenance6` legalizes binding
    // `VK_NULL_HANDLE` as an index buffer (`Gfx.IndexBuffer` null, but
    // `Gfx.IndexBufferBound` true, unlike a genuine "never bound" state):
    // leave `IndexBinding.Data` empty in that case rather than
    // dereferencing a null `Gfx.IndexBuffer`. `Executor.cpp`'s own index
    // fetch already rejects any actual out-of-bounds read against an
    // empty span, so this is only reachable at all when the draw's own
    // index count is `0` (this device does not advertise `nullDescriptor`,
    // the only feature that would make a real fetch against a null-bound
    // index buffer legal Vulkan usage in the first place).
    if (Gfx.IndexBuffer) {
      if (!Gfx.IndexBuffer->isBound())
        return createStringError(inconvertibleErrorCode(),
                                 "an indexed draw's bound index buffer has "
                                 "no memory bound to it");
      if (Gfx.IndexBufferOffset > Gfx.IndexBuffer->size())
        return createStringError(inconvertibleErrorCode(),
                                 "the index buffer's offset is out of range "
                                 "of its buffer");
      // (Roadmap E5) `vkCmdBindIndexBuffer2`'s `size` bounds how much of
      // the buffer past `offset` is actually bound; `VK_WHOLE_SIZE` (also
      // what a plain `vkCmdBindIndexBuffer` bind always uses) means
      // "through the end of the buffer", matching that command's
      // pre-existing "whole buffer" assumption.
      VkDeviceSize BoundSize =
          Gfx.IndexBufferSize == VK_WHOLE_SIZE
              ? Gfx.IndexBuffer->size() - Gfx.IndexBufferOffset
              : Gfx.IndexBufferSize;
      if (Gfx.IndexBufferOffset + BoundSize > Gfx.IndexBuffer->size())
        return createStringError(inconvertibleErrorCode(),
                                 "the index buffer's bound offset/size range "
                                 "is out of range of its buffer");
      // (H46) See the vertex-buffer-binding comment above: dataForRange()
      // subsumes the explicit offset/size bounds check just above and will
      // additionally reject a not-fully-resident future sparse binding.
      void *IdxData = Gfx.IndexBuffer->dataForRange(Gfx.IndexBufferOffset,
                                                     BoundSize);
      if (!IdxData)
        return createStringError(inconvertibleErrorCode(),
                                 "the index buffer's bound range is not "
                                 "fully resident");
      IndexBinding.Data = llvm::ArrayRef<uint8_t>(
          static_cast<const uint8_t *>(IdxData),
          static_cast<size_t>(BoundSize));
    }
  }

  // (Roadmap H21c) `VK_EXT_transform_feedback` capture targets: one entry
  // per currently-bound XFB buffer, resolved to its own writable byte
  // range (mirroring `VertexBuffers`' own offset/size resolution above)
  // and a pointer into `Gfx.XfbCapturedBytes`, the running byte counter
  // `vkCmdEndTransformFeedbackEXT` later reads back out. Left empty
  // (Executor.cpp's capture is then a no-op) unless a
  // `vkCmdBeginTransformFeedbackEXT` scope is currently open.
  std::vector<feme::graphics::PreparedDraw::XfbCaptureBuffer> XfbCaptures;
  if (Gfx.XfbActive) {
    XfbCaptures.resize(Gfx.XfbBuffers.size());
    for (size_t I = 0; I != Gfx.XfbBuffers.size(); ++I) {
      Buffer *Buf = Gfx.XfbBuffers[I];
      if (!Buf || !Buf->isBound() || I >= Gfx.XfbCapturedBytes.size())
        continue;
      VkDeviceSize Offset = Gfx.XfbBufferOffsets[I];
      if (Offset > Buf->size())
        continue;
      VkDeviceSize Size = Gfx.XfbBufferSizes[I] == VK_WHOLE_SIZE
                              ? Buf->size() - Offset
                              : Gfx.XfbBufferSizes[I];
      if (Offset + Size > Buf->size())
        Size = Buf->size() - Offset;
      // (H46) dataForRange() replaces data()+Offset so a not-fully-resident
      // future sparse binding is skipped (capture becomes a no-op for that
      // buffer) the same safe way an out-of-range Offset/Size already is
      // above, rather than reading/writing past an unbound hole.
      void *XfbData = Buf->dataForRange(Offset, Size);
      if (!XfbData)
        continue;
      XfbCaptures[I].Data = llvm::MutableArrayRef<uint8_t>(
          static_cast<uint8_t *>(XfbData), static_cast<size_t>(Size));
      XfbCaptures[I].CapturedBytes = &Gfx.XfbCapturedBytes[I];
    }
  }

  feme::graphics::PreparedDraw Prepared;
  Prepared.VertexBuffers = VertexBuffers;
  Prepared.IndexBuffer = IndexBinding;
  Prepared.Draws = llvm::ArrayRef<feme::graphics::DrawCommand>(Draw);
  Prepared.XfbBuffers = XfbCaptures;
  return runPreparedDraw(Pipeline, Gfx, *Resolved, BoundSets, PushConstants,
                         ActiveOcclusionQueries, ActivePipelineStatsQueries,
                         Prepared, ComputePool);
}

/// (Roadmap H6f) Builds and runs a mesh-pipeline draw
/// (`vkCmdDrawMeshTasksEXT`/`vkCmdDrawMeshTasksIndirectEXT`/
/// `vkCmdDrawMeshTasksIndirectCountEXT`): unlike `runDraw` above, a mesh
/// pipeline (`GraphicsPipeline::hasMeshStages()`) binds no vertex/index
/// buffers of its own (enforced mutually exclusive with vertex state at
/// pipeline creation, `GraphicsPipeline.cpp`'s `translateFixedFunctionState`),
/// so this fetches none and instead hands \p MeshDraw straight to
/// `PreparedDraw::MeshDraws` -- otherwise reusing the exact same
/// `resolveDrawAttachments`/`runPreparedDraw` path `runDraw` does, so a mesh
/// dispatch's attachments, resources, viewport/scissor and multiview
/// handling are never duplicated logic of their own.
Error runMeshDraw(
    const GraphicsPipeline &Pipeline, GraphicsState &Gfx,
    const feme::graphics::MeshDrawCommand &MeshDraw,
    llvm::ArrayRef<BoundSetState> BoundSets,
    llvm::ArrayRef<uint8_t> PushConstants,
    llvm::ArrayRef<ActiveOcclusionQuery> ActiveOcclusionQueries,
    llvm::ArrayRef<ActivePipelineStatsQuery> ActivePipelineStatsQueries,
    ThreadPoolInterface *ComputePool) {
  Expected<ResolvedDrawAttachments> Resolved =
      resolveDrawAttachments(Pipeline, Gfx);
  if (!Resolved)
    return Resolved.takeError();

  feme::graphics::PreparedDraw Prepared;
  Prepared.MeshDraws =
      llvm::ArrayRef<feme::graphics::MeshDrawCommand>(MeshDraw);
  return runPreparedDraw(Pipeline, Gfx, *Resolved, BoundSets, PushConstants,
                         ActiveOcclusionQueries, ActivePipelineStatsQueries,
                         Prepared, ComputePool);
}

/// Validates a draw's *index* fetch (an indexed draw has a real index
/// buffer bound at all) and its vertex/instance attribute bindings.
///
/// (roadmap L396) An indexed draw's index *range* reaching past its bound
/// index buffer is **not** rejected here, matching F10's own precedent for
/// a vertex/instance *attribute* fetch past its own bound buffer's end:
/// `robustBufferAccess` is unconditionally on for this ICD
/// (`PhysicalDeviceInfo.cpp`'s own comment), and an index buffer is a
/// buffer like any other it covers -- an out-of-range index *read* is
/// legal, well-defined API usage (deliberately exercised by, e.g.,
/// `dEQP-VK.robustness.index_access.*_pipeline_robustness_*`, whose
/// `firstIndex` is set past the bound index buffer's end on purpose), not
/// an error to reject. F10's own first pass fixed exactly this shape for
/// vertex attributes but missed the index buffer itself; this closes that
/// gap the same way, leaving the actual zero-fill to `Executor.cpp`'s own
/// index fetch. (This is distinct from an *indirect* draw's own argument
/// buffer, whose attacker-controlled contents are still read once and
/// rejected rather than clamped when they cannot be honored -- see
/// `runValidatedDraw`'s own comment -- since that is a separate buffer
/// from the index buffer an index read here might reach past.)
Error validateDrawFetchBounds(const GraphicsPipeline &Pipeline,
                              const GraphicsState &Gfx,
                              const feme::graphics::DrawCommand &Draw) {
  if (Draw.Indexed) {
    if (!Gfx.IndexBufferBound)
      return createStringError(inconvertibleErrorCode(),
                               "an indexed draw has no bound index buffer");
    return Error::success();
  }

  if (Draw.VertexCount == 0 || Draw.InstanceCount == 0)
    return Error::success();
  for (const VertexInputBinding &BindingDecl : Pipeline.vertexBindings())
    // (Roadmap L127) A binding no attribute reads from is never fetched
    // from, so it need not be bound at all -- see `bindingHasAnyAttribute`.
    if (bindingHasAnyAttribute(Pipeline, BindingDecl.Binding) &&
        (BindingDecl.Binding >= Gfx.VertexBuffers.size() ||
         !Gfx.VertexBuffers[BindingDecl.Binding] ||
         !Gfx.VertexBuffers[BindingDecl.Binding]->isBound()))
      return createStringError(inconvertibleErrorCode(),
                               "vertex binding %u is not bound to a buffer",
                               BindingDecl.Binding);
  return Error::success();
}

/// Validates a draw's own counts against the advertised limits, per "every
/// one of them is checked at pipeline creation and at draw time".
///
/// (roadmap L396) An indexed draw's own `firstIndex`/index-count pair is
/// **not** checked against `maxDrawIndexedIndexValue` here, even though an
/// earlier version of this function did: that limit bounds the actual
/// *index value* a shader invocation's `VertexIndex` builtin can observe
/// (an index fetched from the index buffer, plus `vertexOffset`) per the
/// spec's own wording, not the `firstIndex`/count pair naming which index
/// buffer *slots* are read -- the two are unrelated arithmetic, and
/// conflating them rejected well-formed draws whose index buffer read
/// itself reaches past the bound buffer's end (now legal, see
/// `validateDrawFetchBounds`'s own comment) merely because `firstIndex`
/// happens to be large, with no real index value ever exceeding the
/// limit. Nothing actually enforces the real limit today; like any other
/// value the application supplies directly (not through an indirect
/// buffer), exceeding it is the application's own responsibility to avoid
/// per the spec, not something this ICD rejects proactively.
Error validateDrawCounts(const PhysicalDeviceInfo *Info,
                         const feme::graphics::DrawCommand &Draw) {
  if (!Info)
    return Error::success();
  const VkPhysicalDeviceLimits &Limits = Info->Properties.limits;
  if (!Draw.Indexed && Draw.VertexCount > Limits.maxDrawIndexedIndexValue)
    return createStringError(inconvertibleErrorCode(),
                             "the draw's vertex count exceeds the advertised "
                             "maximum");
  return Error::success();
}

/// Runs one draw after checking its counts against the advertised limits
/// and its fetches against the bound buffers -- the single path every
/// direct and indirect draw goes through, so an indirect command's
/// attacker-controlled arguments are validated exactly like a direct one's.
Error runValidatedDraw(
    const GraphicsPipeline &Pipeline, GraphicsState &Gfx,
    const feme::graphics::DrawCommand &Draw,
    const PhysicalDeviceInfo *DeviceInfo,
    llvm::ArrayRef<BoundSetState> BoundSets,
    llvm::ArrayRef<uint8_t> PushConstants,
    llvm::ArrayRef<ActiveOcclusionQuery> ActiveOcclusionQueries,
    llvm::ArrayRef<ActivePipelineStatsQuery> ActivePipelineStatsQueries,
    ThreadPoolInterface *ComputePool) {
  if (Error E = validateDrawCounts(DeviceInfo, Draw))
    return E;
  if (Error E = validateDrawFetchBounds(Pipeline, Gfx, Draw))
    return E;
  return runDraw(Pipeline, Gfx, Draw, BoundSets, PushConstants,
                 ActiveOcclusionQueries, ActivePipelineStatsQueries,
                 ComputePool);
}

/// Reads \p DrawCount `VkDrawIndirectCommand`/`VkDrawIndexedIndirectCommand`
/// structures from \p Buf at \p Offset with \p Stride, bounds-checking the
/// whole span before reading any of it (see "Error Handling and Security":
/// indirect arguments are attacker-controlled). Each command is read exactly
/// once, so a concurrent write cannot make a validated argument differ from
/// the one used.
Expected<std::vector<feme::graphics::DrawCommand>>
readIndirectDraws(Buffer *Buf, uint64_t Offset, uint32_t DrawCount,
                  uint32_t Stride, bool Indexed) {
  if (!Buf || !Buf->isBound())
    return createStringError(inconvertibleErrorCode(),
                             "the indirect draw buffer is not bound");
  uint32_t CommandSize = Indexed ? sizeof(VkDrawIndexedIndirectCommand)
                                 : sizeof(VkDrawIndirectCommand);
  if (Stride == 0)
    Stride = CommandSize;
  if (Stride < CommandSize || Stride % 4 != 0)
    return createStringError(inconvertibleErrorCode(),
                             "the indirect draw stride is smaller than its "
                             "command or is not 4-byte aligned");
  if (DrawCount != 0) {
    uint64_t End = Offset + uint64_t(Stride) * (DrawCount - 1) + CommandSize;
    if (End > Buf->size() || End < Offset)
      return createStringError(inconvertibleErrorCode(),
                               "the indirect draw commands overrun their "
                               "buffer");
  }

  std::vector<feme::graphics::DrawCommand> Draws;
  Draws.reserve(DrawCount);
  // (H46) dataForRange() re-validates the same span the explicit overrun
  // check above already computed (End), so this also fails safely should a
  // future sparse buffer have an unbound hole within an otherwise
  // in-range span.
  uint64_t SpanSize =
      DrawCount == 0 ? 0 : uint64_t(Stride) * (DrawCount - 1) + CommandSize;
  const auto *Base =
      static_cast<const uint8_t *>(Buf->dataForRange(Offset, SpanSize));
  if (DrawCount != 0 && !Base)
    return createStringError(inconvertibleErrorCode(),
                             "the indirect draw commands are not fully "
                             "resident");
  for (uint32_t I = 0; I != DrawCount; ++I) {
    const uint8_t *Src = Base + uint64_t(Stride) * I;
    feme::graphics::DrawCommand Draw;
    // (roadmap K6c) `gl_DrawID`'s own value: this draw's zero-based
    // position within the multi-draw-indirect command, matching
    // VK_KHR_shader_draw_parameters's spec text exactly.
    Draw.DrawID = I;
    if (Indexed) {
      VkDrawIndexedIndirectCommand Args{};
      std::memcpy(&Args, Src, sizeof(Args));
      Draw.VertexCount = Args.indexCount;
      Draw.InstanceCount = Args.instanceCount;
      Draw.FirstIndex = Args.firstIndex;
      Draw.VertexOffset = Args.vertexOffset;
      Draw.FirstInstance = Args.firstInstance;
      Draw.Indexed = true;
    } else {
      VkDrawIndirectCommand Args{};
      std::memcpy(&Args, Src, sizeof(Args));
      Draw.VertexCount = Args.vertexCount;
      Draw.InstanceCount = Args.instanceCount;
      Draw.FirstVertex = Args.firstVertex;
      Draw.FirstInstance = Args.firstInstance;
    }
    Draws.push_back(Draw);
  }
  return Draws;
}

/// (roadmap H6f) `vkCmdDrawMeshTasksIndirectEXT`/
/// `vkCmdDrawMeshTasksIndirectCountEXT`'s own read: mirrors
/// `readIndirectDraws` above exactly, but for `VkDrawMeshTasksIndirectCommand
/// EXT`'s three-`uint32_t` (no instance count) shape.
Expected<std::vector<feme::graphics::MeshDrawCommand>>
readIndirectMeshDraws(Buffer *Buf, uint64_t Offset, uint32_t DrawCount,
                      uint32_t Stride) {
  if (!Buf || !Buf->isBound())
    return createStringError(inconvertibleErrorCode(),
                             "the indirect draw buffer is not bound");
  uint32_t CommandSize = sizeof(VkDrawMeshTasksIndirectCommandEXT);
  if (Stride == 0)
    Stride = CommandSize;
  if (Stride < CommandSize || Stride % 4 != 0)
    return createStringError(inconvertibleErrorCode(),
                             "the indirect draw stride is smaller than its "
                             "command or is not 4-byte aligned");
  if (DrawCount != 0) {
    uint64_t End = Offset + uint64_t(Stride) * (DrawCount - 1) + CommandSize;
    if (End > Buf->size() || End < Offset)
      return createStringError(inconvertibleErrorCode(),
                               "the indirect draw commands overrun their "
                               "buffer");
  }

  std::vector<feme::graphics::MeshDrawCommand> Draws;
  Draws.reserve(DrawCount);
  // (H46) See readIndirectDraws' own comment just above: dataForRange()
  // re-validates the same span the overrun check above computed.
  uint64_t SpanSize =
      DrawCount == 0 ? 0 : uint64_t(Stride) * (DrawCount - 1) + CommandSize;
  const auto *Base =
      static_cast<const uint8_t *>(Buf->dataForRange(Offset, SpanSize));
  if (DrawCount != 0 && !Base)
    return createStringError(inconvertibleErrorCode(),
                             "the indirect draw commands are not fully "
                             "resident");
  for (uint32_t I = 0; I != DrawCount; ++I) {
    const uint8_t *Src = Base + uint64_t(Stride) * I;
    VkDrawMeshTasksIndirectCommandEXT Args{};
    std::memcpy(&Args, Src, sizeof(Args));
    feme::graphics::MeshDrawCommand Draw;
    Draw.GroupCount = {Args.groupCountX, Args.groupCountY, Args.groupCountZ};
    // (Roadmap H6p) `gl_DrawID`'s own zero-based index within this
    // multi-draw indirect command -- always `0` for the single-draw
    // `DrawMeshTasksIndirect` path via `runMeshDraw` below, but this
    // shared reader is also used by `DrawMeshTasksIndirectCount`, whose
    // `DrawCount` (and therefore how many of these indices are ever
    // dispatched) is itself read from a device-side buffer.
    Draw.DrawID = I;
    Draws.push_back(Draw);
  }
  return Draws;
}

/// (roadmap H6f) `vkCmdDrawMeshTasksIndirectCountEXT`'s own actual draw
/// count: a single `uint32_t` read from \p Buf at \p Offset, bounds-checked
/// the same way `readIndirectMeshDraws`/`readIndirectDraws` bounds-check
/// their own commands, then clamped to \p MaxDrawCount -- "the actual
/// draw count used ... is the minimum of `maxDrawCount` and the count
/// stored in `countBuffer`" (`vkCmdDrawMeshTasksIndirectCountEXT`'s own
/// spec text, identical to `vkCmdDrawIndirectCountKHR`'s).
Expected<uint32_t> readIndirectDrawCount(Buffer *Buf, uint64_t Offset,
                                        uint32_t MaxDrawCount) {
  if (!Buf || !Buf->isBound())
    return createStringError(inconvertibleErrorCode(),
                             "the indirect draw count buffer is not bound");
  if (Offset + sizeof(uint32_t) > Buf->size())
    return createStringError(inconvertibleErrorCode(),
                             "the indirect draw count offset is out of "
                             "range of its buffer");
  // (H46) dataForRange() subsumes the size check just above.
  void *CountData = Buf->dataForRange(Offset, sizeof(uint32_t));
  if (!CountData)
    return createStringError(inconvertibleErrorCode(),
                             "the indirect draw count buffer is not fully "
                             "resident");
  uint32_t Count = 0;
  std::memcpy(&Count, CountData, sizeof(Count));
  return std::min(Count, MaxDrawCount);
}

/// (roadmap H21b) `vkCmdDrawIndirectByteCountEXT`'s own vertex count: a
/// single `uint32_t` byte count read from \p Buf at \p Offset (the
/// transform-feedback counter buffer a prior `vkCmdEndTransformFeedbackEXT`
/// would have written -- though this ICD never writes a nonzero one yet,
/// roadmap H21c), converted to a vertex count via `(byteCount -
/// CounterOffset) / VertexStride`. Clamped to 0 rather than underflowing
/// when `CounterOffset` exceeds the stored byte count, matching the
/// spec's own worked example ("if the value ... is less than
/// `counterOffset` ... the number of vertices ... is zero").
Expected<uint32_t> readIndirectByteCountVertices(Buffer *Buf, uint64_t Offset,
                                                 uint32_t CounterOffset,
                                                 uint32_t VertexStride) {
  if (!Buf || !Buf->isBound())
    return createStringError(inconvertibleErrorCode(),
                             "vkCmdDrawIndirectByteCountEXT's counter "
                             "buffer is not bound");
  if (VertexStride == 0)
    return createStringError(inconvertibleErrorCode(),
                             "vkCmdDrawIndirectByteCountEXT's vertexStride "
                             "must be nonzero");
  if (Offset + sizeof(uint32_t) > Buf->size())
    return createStringError(inconvertibleErrorCode(),
                             "vkCmdDrawIndirectByteCountEXT's counter "
                             "buffer offset is out of range of its buffer");
  // (H46) dataForRange() subsumes the size check just above.
  void *ByteCountData = Buf->dataForRange(Offset, sizeof(uint32_t));
  if (!ByteCountData)
    return createStringError(inconvertibleErrorCode(),
                             "vkCmdDrawIndirectByteCountEXT's counter "
                             "buffer is not fully resident");
  uint32_t ByteCount = 0;
  std::memcpy(&ByteCount, ByteCountData, sizeof(ByteCount));
  if (ByteCount <= CounterOffset)
    return 0u;
  return (ByteCount - CounterOffset) / VertexStride;
}

/// Interprets \p Commands into \p BoundPipeline/\p BoundGraphicsSets/
/// \p BoundComputeSets/\p PushConstantsGraphics/\p PushConstantsCompute --
/// shared, mutable execution state a primary command buffer's own commands
/// and every `vkCmdExecuteCommands`-referenced secondary command buffer's
/// commands are interpreted into alike, per "Command Buffers": "Secondary
/// command buffers are interpreted into the primary execution state ... no
/// cursor or bound state may be stored back into the command buffer during
/// execution." \p BoundGraphicsSets/\p BoundComputeSets (and, likewise,
/// \p PushConstantsGraphics/\p PushConstantsCompute) are kept as two fully
/// independent vectors, matching the Vulkan spec's own requirement that
/// "there is a separate set of bound descriptor sets for each of graphics
/// and compute" (and, identically, "Graphics and Compute bind points
/// maintain separate push constant state") -- a bind (or push) recorded
/// for one bind point (see `RecordedCommand::BindPoint`/`StageFlags`) must
/// never become visible to a draw/dispatch issued against the other.
/// \p DeviceInfo is threaded through for `validateGroupCount`, which does
/// not otherwise have access to a secondary command buffer's own (possibly
/// null, if never set) `PhysicalDeviceInfo`.
Error executeCommandsInto(
    llvm::ArrayRef<RecordedCommand> Commands,
    const PhysicalDeviceInfo *DeviceInfo, Device *ExecutionDevice,
    ThreadPoolInterface *ComputePool, ComputePipeline *&BoundPipeline,
    GraphicsPipeline *&BoundGraphicsPipeline, GraphicsState &Gfx,
    std::vector<BoundSetState> &BoundGraphicsSets,
    std::vector<BoundSetState> &BoundComputeSets,
    std::vector<uint8_t> &PushConstantsGraphics,
    std::vector<uint8_t> &PushConstantsCompute, RayTracingBindState &RT,
    std::vector<ActiveOcclusionQuery> &ActiveOcclusionQueries,
    std::vector<ActivePipelineStatsQuery> &ActivePipelineStatsQueries,
    ExecutionProgress *Progress) {
  // (Roadmap L418) Opt-in, per-command wall-clock diagnostic: set
  // `FEME_VULKAN_DEBUG_CMD_TIMING=1` to have any single recorded command
  // that takes longer than 1ms to execute reported to stderr by name --
  // this is how the `Draw`/`DrawIndexed` rasterizer path (not queue
  // scheduling or fence waiting) was found to dominate the cost of large
  // MSAA image-to-image CTS cases. Zero-cost (one cached bool check) when
  // disabled, matching `PhaseTiming.h`'s own opt-in pattern.
  static const bool DebugCmdTimingEnabled =
      ::getenv("FEME_VULKAN_DEBUG_CMD_TIMING") != nullptr;
  Gfx.ExecutionDevice = ExecutionDevice;
  for (const RecordedCommand &Cmd : Commands) {
    auto DebugCmdStart = std::chrono::steady_clock::now();
    auto ReportDebugCmdTiming = llvm::scope_exit([&] {
      if (!DebugCmdTimingEnabled)
        return;
      auto Elapsed = std::chrono::steady_clock::now() - DebugCmdStart;
      double Ms = std::chrono::duration<double, std::milli>(Elapsed).count();
      if (Ms > 1.0)
        std::fprintf(stderr, "[DEBUG_CMD_TIMING] %s %.3f ms\n",
                     recordedCommandKindName(Cmd.Op), Ms);
    });
    switch (Cmd.Op) {
    case RecordedCommand::Kind::BindPipeline:
      if (Cmd.Pipeline && Cmd.Pipeline->kind() == Pipeline::Kind::Graphics)
        BoundGraphicsPipeline = static_cast<GraphicsPipeline *>(Cmd.Pipeline);
      else if (Cmd.Pipeline &&
               Cmd.Pipeline->kind() == Pipeline::Kind::RayTracing)
        RT.Pipeline = static_cast<RayTracingPipeline *>(Cmd.Pipeline);
      else
        BoundPipeline = static_cast<ComputePipeline *>(Cmd.Pipeline);

      break;
    case RecordedCommand::Kind::BindDescriptorSets: {
      // Each bind point keeps a fully independent set of bound descriptor
      // sets (see `RecordedCommand::BindPoint`'s own comment) -- route this
      // bind into whichever one `Cmd.BindPoint` selects.
      std::vector<BoundSetState> &BoundSets =
          Cmd.BindPoint == VK_PIPELINE_BIND_POINT_COMPUTE ? BoundComputeSets
          : Cmd.BindPoint == VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR
              ? RT.Sets
              : BoundGraphicsSets;
      uint32_t Required = Cmd.FirstSet + Cmd.DescriptorSets.size();
      if (BoundSets.size() < Required)
        BoundSets.resize(Required);
      uint32_t OffsetCursor = 0;
      for (size_t I = 0; I != Cmd.DescriptorSets.size(); ++I) {
        DescriptorSet *Set = Cmd.DescriptorSets[I];
        uint32_t Consumed = Set ? Set->getLayout().dynamicOffsetCount() : 0;
        std::vector<uint32_t> Offsets;
        if (OffsetCursor + Consumed <= Cmd.DynamicOffsets.size())
          Offsets.assign(Cmd.DynamicOffsets.begin() + OffsetCursor,
                         Cmd.DynamicOffsets.begin() + OffsetCursor + Consumed);
        OffsetCursor += Consumed;
        BoundSets[Cmd.FirstSet + I] = BoundSetState{Set, std::move(Offsets)};
      }
      break;
    }
    case RecordedCommand::Kind::Dispatch:
    case RecordedCommand::Kind::DispatchBase: {
      if (!BoundPipeline)
        return createStringError(inconvertibleErrorCode(),
                                 "dispatch with no bound compute pipeline");
      if (Error E = validateGroupCount(DeviceInfo, Cmd.Count))
        return E;
      if (Error E =
              runDispatch(ExecutionDevice, *BoundPipeline, Cmd.Base, Cmd.Count,
                          ComputePool, BoundComputeSets, PushConstantsCompute,
                          ActivePipelineStatsQueries, Progress))
        return E;
      break;
    }
    case RecordedCommand::Kind::DispatchIndirect: {
      if (!BoundPipeline)
        return createStringError(inconvertibleErrorCode(),
                                 "dispatch with no bound compute pipeline");
      if (!Cmd.IndirectBuffer || !Cmd.IndirectBuffer->isBound())
        return createStringError(inconvertibleErrorCode(),
                                 "dispatch indirect buffer is not bound");
      if (Cmd.IndirectOffset + 3 * sizeof(uint32_t) >
          Cmd.IndirectBuffer->size())
        return createStringError(inconvertibleErrorCode(),
                                 "dispatch indirect offset is out of range "
                                 "of its buffer");
      // (H46) dataForRange() subsumes the size check just above.
      void *IndirectData = Cmd.IndirectBuffer->dataForRange(
          Cmd.IndirectOffset, 3 * sizeof(uint32_t));
      if (!IndirectData)
        return createStringError(inconvertibleErrorCode(),
                                 "dispatch indirect buffer is not fully "
                                 "resident");
      std::array<uint32_t, 3> Count{};
      std::memcpy(Count.data(), IndirectData, sizeof(Count));
      if (Error E = validateGroupCount(DeviceInfo, Count))
        return E;
      if (Error E =
              runDispatch(ExecutionDevice, *BoundPipeline, {0, 0, 0}, Count,
                          ComputePool, BoundComputeSets, PushConstantsCompute,
                          ActivePipelineStatsQueries, Progress))
        return E;
      break;
    }
    case RecordedCommand::Kind::CopyBuffer:
      if (Error E =
              runCopyBuffer(Cmd.SrcBuffer, Cmd.DstBuffer, Cmd.CopyRegions))
        return E;
      break;
    case RecordedCommand::Kind::FillBuffer:
      if (Error E = runFillBuffer(Cmd.DstBuffer, Cmd.DstOffset, Cmd.DstSize,
                                  Cmd.FillData))
        return E;
      break;
    case RecordedCommand::Kind::UpdateBuffer:
      if (Error E =
              runUpdateBuffer(Cmd.DstBuffer, Cmd.DstOffset, Cmd.UpdateData))
        return E;
      break;
    case RecordedCommand::Kind::PipelineBarrier:
      // See `pipelineBarrier`'s own comment: the join itself is a no-op
      // under this milestone's strictly-sequential execution model, but
      // (V5) an image memory barrier's layout transition is real state.
      for (const ImageLayoutTransition &Barrier : Cmd.ImageBarriers) {
        Barrier.Img->setLayout(Barrier.Range.baseMipLevel,
                               Barrier.Range.levelCount,
                               Barrier.Range.baseArrayLayer,
                               Barrier.Range.layerCount, Barrier.NewLayout);
      }
      break;
    case RecordedCommand::Kind::PushConstants: {
      // A push's `StageFlags` mask selects which bind point(s)' own
      // independent push-constant state this write lands in -- unlike a
      // descriptor-set bind, whose `BindPoint` always selects exactly one,
      // a single push can legitimately target both at once (e.g.
      // `VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_COMPUTE_BIT`), so
      // both masks are checked independently and either, both, or (if
      // `StageFlags` is somehow empty) neither vector is written.
      bool ToCompute = (Cmd.StageFlags & VK_SHADER_STAGE_COMPUTE_BIT) != 0;
      bool ToGraphics = (Cmd.StageFlags & ~(VK_SHADER_STAGE_COMPUTE_BIT |
                                            RayTracingShaderStages)) != 0;
      bool ToRayTracing = (Cmd.StageFlags & RayTracingShaderStages) != 0;
      if (ToRayTracing) {
        if (Cmd.DstOffset + Cmd.UpdateData.size() > RT.PushConstants.size())
          return createStringError(inconvertibleErrorCode(),
                                   "push constant range is out of range of "
                                   "maxPushConstantsSize");
        std::memcpy(RT.PushConstants.data() + Cmd.DstOffset,
                    Cmd.UpdateData.data(), Cmd.UpdateData.size());
      }
      if (ToGraphics) {
        if (Cmd.DstOffset + Cmd.UpdateData.size() >
            PushConstantsGraphics.size())
          return createStringError(inconvertibleErrorCode(),
                                   "push constant range is out of range of "
                                   "maxPushConstantsSize");
        std::memcpy(PushConstantsGraphics.data() + Cmd.DstOffset,
                    Cmd.UpdateData.data(), Cmd.UpdateData.size());
      }
      if (ToCompute) {
        if (Cmd.DstOffset + Cmd.UpdateData.size() >
            PushConstantsCompute.size())
          return createStringError(inconvertibleErrorCode(),
                                   "push constant range is out of range of "
                                   "maxPushConstantsSize");
        std::memcpy(PushConstantsCompute.data() + Cmd.DstOffset,
                    Cmd.UpdateData.data(), Cmd.UpdateData.size());
      }
      break;
    }
    case RecordedCommand::Kind::SetEvent:
      Cmd.Events[0]->set();
      break;
    case RecordedCommand::Kind::ResetEvent:
      Cmd.Events[0]->reset();
      break;
    case RecordedCommand::Kind::WaitEvents:
      if (Error E = runWaitEvents(Cmd.Events))
        return E;
      break;
    case RecordedCommand::Kind::ResetQueryPool:
      Cmd.TargetQueryPool->reset(Cmd.FirstQuery, Cmd.Count[0]);
      break;
    case RecordedCommand::Kind::BeginQuery: {
      // (Roadmap H2f) Under an active multiview subpass (`Gfx.Binding.
      // ViewMask` nonzero, tracked the same way `runDraw`'s own per-view
      // loop reads it), an occlusion query implicitly spans one query
      // index per set view-mask bit, per the Vulkan spec's multiview
      // query rule (`QueryPool.h`'s file comment) -- not the single index
      // a non-multiview query uses. (Roadmap H9/H21d) A pipeline-statistics
      // or `VK_QUERY_TYPE_PRIMITIVES_GENERATED_EXT` query has no such
      // multiview span (`ActivePipelineStatsQuery`'s own comment), so
      // always spans its single `Cmd.FirstQuery` index regardless of
      // `Gfx.Binding.ViewMask`.
      uint32_t ViewCount =
          Cmd.TargetQueryPool->queryType() == VK_QUERY_TYPE_OCCLUSION &&
                  Gfx.Binding.ViewMask
              ? llvm::popcount(Gfx.Binding.ViewMask)
              : 1u;
      Cmd.TargetQueryPool->begin(Cmd.FirstQuery, ViewCount);
      if (Cmd.TargetQueryPool->queryType() == VK_QUERY_TYPE_OCCLUSION)
        ActiveOcclusionQueries.push_back(
            {Cmd.TargetQueryPool, Cmd.FirstQuery, ViewCount});
      else if (Cmd.TargetQueryPool->queryType() ==
                  VK_QUERY_TYPE_PIPELINE_STATISTICS ||
              Cmd.TargetQueryPool->queryType() ==
                  VK_QUERY_TYPE_PRIMITIVES_GENERATED_EXT)
        // (roadmap H21d) A `PRIMITIVES_GENERATED_EXT` pool shares this
        // same list rather than a fourth parallel one: both query types
        // need exactly the same per-draw `ClippingInvocations` value
        // computed (see `accumulatePipelineStats`'s own comment below),
        // and each `QueryPool::accumulate*` method already self-gates on
        // its own expected query type, so entries of either type coexist
        // here safely.
        ActivePipelineStatsQueries.push_back(
            {Cmd.TargetQueryPool, Cmd.FirstQuery, Cmd.Count[1]});
      break;
    }
    case RecordedCommand::Kind::EndQuery: {
      // The matching `ActiveOcclusionQuery` entry (if any) carries the
      // same `ViewCount` `BeginQuery` computed above, so `markAvailable`
      // marks exactly the range `begin` started.
      auto It = llvm::find_if(ActiveOcclusionQueries,
                              [&](const ActiveOcclusionQuery &Q) {
                                return Q.Pool == Cmd.TargetQueryPool &&
                                       Q.FirstQuery == Cmd.FirstQuery;
                              });
      uint32_t ViewCount =
          It != ActiveOcclusionQueries.end() ? It->ViewCount : 1u;
      Cmd.TargetQueryPool->markAvailable(Cmd.FirstQuery, ViewCount);
      if (It != ActiveOcclusionQueries.end())
        ActiveOcclusionQueries.erase(It);
      auto StatsIt = llvm::find_if(
          ActivePipelineStatsQueries,
          [&](const ActivePipelineStatsQuery &Q) {
            return Q.Pool == Cmd.TargetQueryPool && Q.Query == Cmd.FirstQuery;
          });
      if (StatsIt != ActivePipelineStatsQueries.end()) {
        Cmd.TargetQueryPool->markAvailable(Cmd.FirstQuery);
        ActivePipelineStatsQueries.erase(StatsIt);
      }
      break;
    }
    case RecordedCommand::Kind::WriteTimestamp:
      Cmd.TargetQueryPool->writeTimestamp(Cmd.FirstQuery);
      break;
    case RecordedCommand::Kind::CopyQueryPoolResults:
      if (Error E = runCopyQueryPoolResults(
              Cmd.TargetQueryPool, Cmd.FirstQuery, Cmd.Count[0], Cmd.DstBuffer,
              Cmd.DstOffset, Cmd.DstSize, Cmd.FillData))
        return E;
      break;
    case RecordedCommand::Kind::ExecuteCommands:
      for (const CommandBuffer *Secondary : Cmd.SecondaryBuffers)
        if (Error E = executeCommandsInto(
                Secondary->commands(), DeviceInfo, ExecutionDevice, ComputePool,
                BoundPipeline, BoundGraphicsPipeline, Gfx, BoundGraphicsSets,
                BoundComputeSets, PushConstantsGraphics, PushConstantsCompute,
                RT, ActiveOcclusionQueries, ActivePipelineStatsQueries,
                Progress))
          return E;
      break;
    case RecordedCommand::Kind::CopyBufferToImage: {
      feme::vulkan::ScopedPhaseTimer PhaseTimer(
          feme::vulkan::Phase::ImageCopyExec);
      if (Error E = runCopyBufferToImage(Cmd.SrcBuffer, Cmd.DstImage,
                                         Cmd.BufferImageCopyRegions))
        return E;
      break;
    }
    case RecordedCommand::Kind::CopyImageToBuffer: {
      feme::vulkan::ScopedPhaseTimer PhaseTimer(
          feme::vulkan::Phase::ImageCopyExec);
      if (Error E = runCopyImageToBuffer(Cmd.SrcImage, Cmd.DstBuffer,
                                         Cmd.BufferImageCopyRegions))
        return E;
      break;
    }
    case RecordedCommand::Kind::CopyImage: {
      feme::vulkan::ScopedPhaseTimer PhaseTimer(
          feme::vulkan::Phase::ImageCopyExec);
      if (Error E =
              runCopyImage(Cmd.SrcImage, Cmd.DstImage, Cmd.ImageCopyRegions))
        return E;
      break;
    }
    case RecordedCommand::Kind::BeginRenderPass: {
      if (!Cmd.BeginPass || !Cmd.BeginFramebuffer)
        return createStringError(inconvertibleErrorCode(),
                                 "vkCmdBeginRenderPass needs both a render "
                                 "pass and a framebuffer");
      Gfx.Pass = Cmd.BeginPass;
      Gfx.Fb = Cmd.BeginFramebuffer;
      // (Roadmap C6) An imageless framebuffer's own attachments are empty;
      // `Cmd.BeginAttachments` (`VkRenderPassAttachmentBeginInfo`) supplies
      // them for this render-pass instance instead.
      Gfx.FbAttachments = Gfx.Fb->isImageless()
                              ? llvm::ArrayRef(Cmd.BeginAttachments)
                              : Gfx.Fb->attachments();
      Gfx.Subpass = 0;
      Gfx.RenderArea = Cmd.RenderArea;
      Gfx.ClearValues = Cmd.ClearValues;
      Expected<RenderTargetBinding> Binding = buildRenderTargetBinding(
          *Gfx.Pass, *Gfx.Fb, Gfx.FbAttachments, Gfx.Subpass, Gfx.RenderArea,
          Gfx.ClearValues);
      if (!Binding)
        return Binding.takeError();
      Gfx.Binding = std::move(*Binding);
      Gfx.Rendering = true;
      // (roadmap F8) These two mappings are only ever set by
      // `vkCmdSetRenderingAttachmentLocations`/`vkCmdSetRenderingInput
      // AttachmentIndices`, both of which the extension restricts to a
      // dynamic-rendering instance (rejected below when `Gfx.Pass` is
      // non-null); reset here anyway so a stale mapping from an earlier
      // `vkCmdBeginRendering` instance in the same command buffer can never
      // leak into a classic render pass instance's own draws.
      Gfx.ColorAttachmentLocations.clear();
      Gfx.ColorAttachmentInputIndices.clear();
      Gfx.DepthInputAttachmentIndex.reset();
      Gfx.StencilInputAttachmentIndex.reset();
      // (Roadmap H2i) A fresh render-pass instance: no attachment has had
      // any view of its own loaded yet.
      Gfx.LoadedAttachmentViewMask.clear();
      if (Error E = applyLoadOps(Gfx.Binding, Gfx.LoadedAttachmentViewMask))
        return E;
      break;
    }
    case RecordedCommand::Kind::BeginRendering:
      Gfx.Pass = nullptr;
      Gfx.Fb = nullptr;
      Gfx.FbAttachments = {};
      Gfx.Subpass = 0;
      Gfx.Binding = Cmd.RenderingBinding;
      Gfx.RenderArea = Gfx.Binding.RenderArea;
      Gfx.Rendering = true;
      // (roadmap F8) `vkCmdSetRenderingInputAttachmentIndices`'s own man
      // page: "This state is reset whenever vkCmdBeginRendering is
      // called" -- `vkCmdSetRenderingAttachmentLocations` resets the same
      // way, back to each's identity-mapping default.
      Gfx.ColorAttachmentLocations.clear();
      Gfx.ColorAttachmentInputIndices.clear();
      Gfx.DepthInputAttachmentIndex.reset();
      Gfx.StencilInputAttachmentIndex.reset();
      // (Roadmap H2i) Same reset as `BeginRenderPass`, though a dynamic-
      // rendering instance never revisits it (no `nextSubpass` equivalent).
      Gfx.LoadedAttachmentViewMask.clear();
      if (Error E = applyLoadOps(Gfx.Binding, Gfx.LoadedAttachmentViewMask))
        return E;
      break;
    case RecordedCommand::Kind::NextSubpass: {
      if (!Gfx.Rendering || !Gfx.Pass || !Gfx.Fb)
        return createStringError(inconvertibleErrorCode(),
                                 "vkCmdNextSubpass outside a render pass "
                                 "instance");
      // (Roadmap L228(k)) The subpass now ending must resolve any
      // multisample color attachment into its own resolve target before
      // `Gfx.Binding` is overwritten below -- see
      // `resolveSubpassColorAttachments`'s own doc comment for why this
      // cannot be left to `Executor.cpp`'s per-draw resolve alone (a
      // subpass with no draw calls, e.g. one that only issues
      // `vkCmdClearAttachments`, would otherwise never resolve at all).
      if (Error E = feme::vulkan::resolveSubpassColorAttachments(Gfx.Binding))
        return E;
      // A subpass boundary is a full join, which this ICD's strictly
      // sequential execution already satisfies; the next subpass's own
      // attachment references simply become the render-target binding.
      ++Gfx.Subpass;
      Expected<RenderTargetBinding> Binding = buildRenderTargetBinding(
          *Gfx.Pass, *Gfx.Fb, Gfx.FbAttachments, Gfx.Subpass, Gfx.RenderArea,
          Gfx.ClearValues);
      if (!Binding)
        return Binding.takeError();
      Gfx.Binding = std::move(*Binding);
      // (Roadmap H2i) The new subpass may be the first to use a view of an
      // attachment an earlier subpass never touched (e.g. each subpass of
      // `dEQP-VK.multiview.readback_implicit_clear`'s multi-subpass cases
      // owns a disjoint slice of one shared attachment's view mask) -- that
      // view still needs its own share of the load op, gated by
      // `Gfx.LoadedAttachmentViewMask` against re-clearing a view an
      // earlier subpass already used.
      if (Error E = applyLoadOps(Gfx.Binding, Gfx.LoadedAttachmentViewMask))
        return E;
      break;
    }
    case RecordedCommand::Kind::EndRenderPass:
      // (Roadmap L228(k)) The last subpass's own resolve, same rationale
      // as `NextSubpass`'s own above -- `Gfx.Binding` is about to be
      // discarded below.
      if (Error E = feme::vulkan::resolveSubpassColorAttachments(Gfx.Binding))
        return E;
      Gfx.Rendering = false;
      Gfx.Binding = RenderTargetBinding{};
      Gfx.Pass = nullptr;
      Gfx.Fb = nullptr;
      Gfx.FbAttachments = {};
      break;
    case RecordedCommand::Kind::BindVertexBuffers: {
      // `VK_WHOLE_SIZE` (`UINT64_MAX`) is reused here as "no stride
      // override at this slot", since `VkDeviceSize`'s own zero value is a
      // legal (if unusual) stride -- see `runDraw`'s vertex-fetch loop.
      constexpr VkDeviceSize NoStrideOverride = VK_WHOLE_SIZE;
      size_t Required = Cmd.FirstSet + Cmd.VertexBuffers.size();
      if (Gfx.VertexBuffers.size() < Required) {
        Gfx.VertexBuffers.resize(Required, nullptr);
        Gfx.VertexBufferOffsets.resize(Required, 0);
        Gfx.VertexBufferStrides.resize(Required, NoStrideOverride);
      }
      for (size_t I = 0; I != Cmd.VertexBuffers.size(); ++I) {
        Gfx.VertexBuffers[Cmd.FirstSet + I] = Cmd.VertexBuffers[I];
        Gfx.VertexBufferOffsets[Cmd.FirstSet + I] =
            I < Cmd.VertexBufferOffsets.size() ? Cmd.VertexBufferOffsets[I] : 0;
        Gfx.VertexBufferStrides[Cmd.FirstSet + I] =
            I < Cmd.VertexBufferStrides.size() ? Cmd.VertexBufferStrides[I]
                                               : NoStrideOverride;
      }
      break;
    }
    case RecordedCommand::Kind::BindIndexBuffer:
      Gfx.IndexBuffer = Cmd.SrcBuffer;
      Gfx.IndexBufferBound = true;
      Gfx.IndexBufferOffset = Cmd.IndirectOffset;
      Gfx.IndexType = Cmd.IndexType;
      Gfx.IndexBufferSize = Cmd.DstSize;
      break;
    case RecordedCommand::Kind::BindTransformFeedbackBuffers: {
      // `VK_WHOLE_SIZE` is reused here exactly like `BindVertexBuffers`'s
      // own `NoStrideOverride` above: a null `pSizes` entry means "through
      // the end of the buffer".
      size_t Required = Cmd.FirstSet + Cmd.XfbBuffers.size();
      if (Gfx.XfbBuffers.size() < Required) {
        Gfx.XfbBuffers.resize(Required, nullptr);
        Gfx.XfbBufferOffsets.resize(Required, 0);
        Gfx.XfbBufferSizes.resize(Required, VK_WHOLE_SIZE);
      }
      for (size_t I = 0; I != Cmd.XfbBuffers.size(); ++I) {
        Gfx.XfbBuffers[Cmd.FirstSet + I] = Cmd.XfbBuffers[I];
        Gfx.XfbBufferOffsets[Cmd.FirstSet + I] = Cmd.XfbBufferOffsets[I];
        Gfx.XfbBufferSizes[Cmd.FirstSet + I] = I < Cmd.XfbBufferSizes.size()
                                                   ? Cmd.XfbBufferSizes[I]
                                                   : VK_WHOLE_SIZE;
      }
      break;
    }
    case RecordedCommand::Kind::BeginTransformFeedback:
      // (Roadmap H21b) The Vulkan spec forbids a nested
      // `vkCmdBeginTransformFeedbackEXT` with no matching end in between,
      // the same rule `vkCmdBeginQuery`'s own pool already enforces for
      // itself.
      if (Gfx.XfbActive)
        return createStringError(inconvertibleErrorCode(),
                                 "vkCmdBeginTransformFeedbackEXT called "
                                 "with another transform feedback scope "
                                 "already active");
      Gfx.XfbActive = true;
      // (Roadmap L419(m)) Every currently-bound buffer starts a fresh
      // capture at 0 bytes, unless this scope resumes from a prior
      // `vkCmdEndTransformFeedbackEXT`'s counter buffer: per the spec, a
      // non-null `pCounterBuffers[I]` entry means "load the starting byte
      // offset for counter buffer I from that buffer at the matching
      // `pCounterBufferOffsets[I]`, to resume transform feedback from
      // the previous `vkCmdEndTransformFeedbackEXT` call that set it" --
      // a null entry (or no `pCounterBuffers` at all) means "start this
      // slot at offset zero", which is what the plain reset below still
      // does for every slot `Cmd.XfbBuffers` doesn't name. This was
      // previously unconditional -- every `resume_*` CTS case re-began a
      // genuinely paused capture at byte 0 instead of where its own
      // prior `vkCmdEndTransformFeedbackEXT` had left off, clobbering
      // the already-captured prefix with the resumed pass's own data
      // (`dEQP-VK.transform_feedback.simple.resume_*`, 27 cases).
      Gfx.XfbCapturedBytes.assign(Gfx.XfbBuffers.size(), 0);
      for (size_t I = 0; I != Cmd.XfbBuffers.size(); ++I) {
        Buffer *CounterBuf = Cmd.XfbBuffers[I];
        if (!CounterBuf)
          continue;
        size_t SlotIdx = Cmd.FirstSet + I;
        if (SlotIdx >= Gfx.XfbCapturedBytes.size())
          continue;
        if (!CounterBuf->isBound())
          return createStringError(inconvertibleErrorCode(),
                                   "vkCmdBeginTransformFeedbackEXT's "
                                   "counter buffer is not bound");
        VkDeviceSize Offset = Cmd.XfbBufferOffsets[I];
        if (Offset + sizeof(uint32_t) > CounterBuf->size())
          return createStringError(inconvertibleErrorCode(),
                                   "vkCmdBeginTransformFeedbackEXT's "
                                   "counter buffer offset is out of range");
        // (H46) dataForRange() subsumes the size check just above.
        void *CounterData = CounterBuf->dataForRange(Offset, sizeof(uint32_t));
        if (!CounterData)
          return createStringError(inconvertibleErrorCode(),
                                   "vkCmdBeginTransformFeedbackEXT's "
                                   "counter buffer is not fully resident");
        uint32_t Resumed = 0;
        std::memcpy(&Resumed, CounterData, sizeof(Resumed));
        Gfx.XfbCapturedBytes[SlotIdx] = Resumed;
      }
      break;
    case RecordedCommand::Kind::EndTransformFeedback:
      if (!Gfx.XfbActive)
        return createStringError(inconvertibleErrorCode(),
                                 "vkCmdEndTransformFeedbackEXT called with "
                                 "no transform feedback scope active");
      Gfx.XfbActive = false;
      // (Roadmap H21c) Writes back the real byte count captured since
      // the matching begin, for every named counter buffer -- 0 if
      // nothing was actually captured to that slot (no buffer bound
      // there, or the pipeline had a tessellation/geometry stage, which
      // this row's capture does not yet source from -- see
      // Executor.cpp's "Transform feedback capture" comment).
      for (size_t I = 0; I != Cmd.XfbBuffers.size(); ++I) {
        Buffer *CounterBuf = Cmd.XfbBuffers[I];
        if (!CounterBuf)
          continue;
        if (!CounterBuf->isBound())
          return createStringError(inconvertibleErrorCode(),
                                   "vkCmdEndTransformFeedbackEXT's counter "
                                   "buffer is not bound");
        VkDeviceSize Offset = Cmd.XfbBufferOffsets[I];
        if (Offset + sizeof(uint32_t) > CounterBuf->size())
          return createStringError(inconvertibleErrorCode(),
                                   "vkCmdEndTransformFeedbackEXT's counter "
                                   "buffer offset is out of range");
        // (H46) dataForRange() subsumes the size check just above.
        void *CounterData = CounterBuf->dataForRange(Offset, sizeof(uint32_t));
        if (!CounterData)
          return createStringError(inconvertibleErrorCode(),
                                   "vkCmdEndTransformFeedbackEXT's counter "
                                   "buffer is not fully resident");
        size_t SlotIdx = Cmd.FirstSet + I;
        uint32_t Captured =
            SlotIdx < Gfx.XfbCapturedBytes.size()
                ? static_cast<uint32_t>(Gfx.XfbCapturedBytes[SlotIdx])
                : 0;
        std::memcpy(CounterData, &Captured, sizeof(Captured));
      }
      break;
    case RecordedCommand::Kind::SetViewport:
      if (Gfx.Dynamic.Viewports.size() <
          Cmd.FirstViewport + Cmd.ViewportsValue.size())
        Gfx.Dynamic.Viewports.resize(Cmd.FirstViewport +
                                     Cmd.ViewportsValue.size());
      for (size_t I = 0; I != Cmd.ViewportsValue.size(); ++I) {
        const VkViewport &Viewport = Cmd.ViewportsValue[I];
        Gfx.Dynamic.Viewports[Cmd.FirstViewport + I] =
            feme::graphics::ViewportState{Viewport.x,        Viewport.y,
                                          Viewport.width,    Viewport.height,
                                          Viewport.minDepth, Viewport.maxDepth};
      }
      break;
    case RecordedCommand::Kind::SetScissor:
      if (Gfx.Dynamic.Scissors.size() <
          Cmd.FirstScissor + Cmd.ScissorsValue.size())
        Gfx.Dynamic.Scissors.resize(Cmd.FirstScissor +
                                    Cmd.ScissorsValue.size());
      for (size_t I = 0; I != Cmd.ScissorsValue.size(); ++I) {
        const VkRect2D &Scissor = Cmd.ScissorsValue[I];
        Gfx.Dynamic.Scissors[Cmd.FirstScissor + I] =
            feme::graphics::ScissorRect{Scissor.offset.x, Scissor.offset.y,
                                        Scissor.extent.width,
                                        Scissor.extent.height};
      }
      break;
    case RecordedCommand::Kind::SetBlendConstants:
      Gfx.Dynamic.BlendConstants = Cmd.BlendConstants;
      break;
    case RecordedCommand::Kind::SetStencilReference:
    case RecordedCommand::Kind::SetStencilCompareMask:
    case RecordedCommand::Kind::SetStencilWriteMask:
      for (unsigned Face = 0; Face != 2; ++Face) {
        VkStencilFaceFlags Bit =
            Face == 0 ? VK_STENCIL_FACE_FRONT_BIT : VK_STENCIL_FACE_BACK_BIT;
        if ((Cmd.StencilFaceMask & Bit) == 0)
          continue;
        if (Cmd.Op == RecordedCommand::Kind::SetStencilReference)
          Gfx.Dynamic.StencilReference[Face] = Cmd.StencilValue;
        else if (Cmd.Op == RecordedCommand::Kind::SetStencilCompareMask)
          Gfx.Dynamic.StencilCompareMask[Face] = Cmd.StencilValue;
        else
          Gfx.Dynamic.StencilWriteMask[Face] = Cmd.StencilValue;
      }
      break;
    case RecordedCommand::Kind::SetCullMode:
      Gfx.Dynamic.Cull = toCullMode(Cmd.CullModeValue);
      break;
    case RecordedCommand::Kind::SetFrontFace:
      Gfx.Dynamic.Front = toFrontFace(Cmd.FrontFaceValue);
      break;
    case RecordedCommand::Kind::SetDepthTestEnable:
      Gfx.Dynamic.DepthTestEnable = Cmd.Bool32Value != VK_FALSE;
      break;
    case RecordedCommand::Kind::SetDepthWriteEnable:
      Gfx.Dynamic.DepthWriteEnable = Cmd.Bool32Value != VK_FALSE;
      break;
    case RecordedCommand::Kind::SetDepthCompareOp:
      Gfx.Dynamic.DepthCompare = toCompareOp(Cmd.DepthCompareOpValue);
      break;
    case RecordedCommand::Kind::SetDepthBoundsTestEnable:
      Gfx.Dynamic.DepthBoundsTestEnable = Cmd.Bool32Value != VK_FALSE;
      break;
    case RecordedCommand::Kind::SetDepthBiasEnable:
      Gfx.Dynamic.DepthBiasEnable = Cmd.Bool32Value != VK_FALSE;
      break;
    case RecordedCommand::Kind::SetRasterizerDiscardEnable:
      Gfx.Dynamic.RasterizerDiscardEnable = Cmd.Bool32Value != VK_FALSE;
      break;
    case RecordedCommand::Kind::SetPrimitiveRestartEnable:
      Gfx.Dynamic.PrimitiveRestartEnable = Cmd.Bool32Value != VK_FALSE;
      break;
    case RecordedCommand::Kind::SetStencilTestEnable:
      Gfx.Dynamic.StencilTestEnable = Cmd.Bool32Value != VK_FALSE;
      break;
    case RecordedCommand::Kind::SetStencilOp:
      for (unsigned Face = 0; Face != 2; ++Face) {
        VkStencilFaceFlags Bit =
            Face == 0 ? VK_STENCIL_FACE_FRONT_BIT : VK_STENCIL_FACE_BACK_BIT;
        if ((Cmd.StencilFaceMask & Bit) == 0)
          continue;
        DynamicGraphicsState::StencilOpState &Op = Gfx.Dynamic.StencilOps[Face];
        Op.FailOp = toStencilOp(Cmd.StencilFailOpValue);
        Op.PassOp = toStencilOp(Cmd.StencilPassOpValue);
        Op.DepthFailOp = toStencilOp(Cmd.StencilDepthFailOpValue);
        Op.Compare = toCompareOp(Cmd.StencilCompareOpValue);
      }
      break;
    case RecordedCommand::Kind::SetPrimitiveTopology:
      Gfx.Dynamic.Topology = toDynamicTopology(Cmd.PrimitiveTopologyValue);
      break;
    case RecordedCommand::Kind::SetLineWidth:
      Gfx.Dynamic.LineWidth = Cmd.LineWidthValue;
      break;
    case RecordedCommand::Kind::SetLineStipple:
      Gfx.Dynamic.StippleFactor = Cmd.LineStippleFactorValue;
      Gfx.Dynamic.StipplePattern = Cmd.LineStipplePatternValue;
      break;
    case RecordedCommand::Kind::SetDepthBias:
      Gfx.Dynamic.DepthBiasConstantFactor = Cmd.DepthBiasConstantFactorValue;
      Gfx.Dynamic.DepthBiasClamp = Cmd.DepthBiasClampValue;
      Gfx.Dynamic.DepthBiasSlopeFactor = Cmd.DepthBiasSlopeFactorValue;
      break;
    case RecordedCommand::Kind::SetDepthBounds:
      Gfx.Dynamic.MinDepthBounds = Cmd.MinDepthBoundsValue;
      Gfx.Dynamic.MaxDepthBounds = Cmd.MaxDepthBoundsValue;
      break;
    case RecordedCommand::Kind::SetRenderingAttachmentLocations: {
      // (roadmap F8) Restricted to a dynamic-rendering instance: a classic
      // `VkRenderPass`'s attachment/location correspondence is fixed by its
      // `VkSubpassDescription`, which this extension does not touch.
      if (!Gfx.Rendering || Gfx.Pass)
        return createStringError(inconvertibleErrorCode(),
                                 "vkCmdSetRenderingAttachmentLocations is "
                                 "only valid inside a vkCmdBeginRendering "
                                 "instance");
      const std::vector<uint32_t> &Locations =
          Cmd.ColorAttachmentLocationsValue;
      if (!Locations.empty() && Locations.size() != Gfx.Binding.Colors.size())
        return createStringError(inconvertibleErrorCode(),
                                 "vkCmdSetRenderingAttachmentLocations' "
                                 "colorAttachmentCount (%zu) disagrees with "
                                 "the current rendering instance's (%zu)",
                                 Locations.size(), Gfx.Binding.Colors.size());
      // (roadmap L379(b)) Each element of `pColorAttachmentLocations` is a
      // fragment shader *output location* value (`VUID-VkRenderingAttachment
      // LocationInfo-pColorAttachmentLocations-09515`: "must be less than
      // maxColorAttachments"), not itself bounded by the *current* number
      // of bound color attachments -- a 1-attachment rendering instance
      // remapping its sole attachment onto shader output location 1 (as
      // opposed to the default location 0) is entirely legal whenever the
      // device's `maxColorAttachments` exceeds 1 (every real device's
      // does). Bounding this by `Gfx.Binding.Colors.size()` instead
      // spuriously rejected that legal remap, surfacing as `vkQueueSubmit`
      // returning an `Error` and latching the whole `VkDevice` lost (see
      // `L379`'s own commit message) on
      // `dEQP-VK.renderpasses.dynamic_rendering.graphics_pipeline_library.
      // local_read.mapping_1_attachments_to_locs_from_1`.
      const uint32_t MaxColorAttachments =
          DeviceInfo ? DeviceInfo->Properties.limits.maxColorAttachments
                     : static_cast<uint32_t>(Gfx.Binding.Colors.size());
      std::vector<bool> Seen(MaxColorAttachments, false);
      for (uint32_t Index : Locations) {
        if (Index == VK_ATTACHMENT_UNUSED)
          continue;
        if (Index >= MaxColorAttachments)
          return createStringError(inconvertibleErrorCode(),
                                   "vkCmdSetRenderingAttachmentLocations "
                                   "named a location (%u) that is not less "
                                   "than maxColorAttachments",
                                   Index);
        if (Seen[Index])
          return createStringError(inconvertibleErrorCode(),
                                   "vkCmdSetRenderingAttachmentLocations "
                                   "mapped more than one color attachment "
                                   "onto the same location %u",
                                   Index);
        Seen[Index] = true;
      }
      Gfx.ColorAttachmentLocations = Locations;
      break;
    }
    case RecordedCommand::Kind::SetRenderingInputAttachmentIndices: {
      // (roadmap F8) Same dynamic-rendering-only restriction as
      // `vkCmdSetRenderingAttachmentLocations` above.
      if (!Gfx.Rendering || Gfx.Pass)
        return createStringError(inconvertibleErrorCode(),
                                 "vkCmdSetRenderingInputAttachmentIndices is "
                                 "only valid inside a vkCmdBeginRendering "
                                 "instance");
      const std::vector<uint32_t> &Indices =
          Cmd.ColorAttachmentInputIndicesValue;
      if (!Indices.empty() && Indices.size() != Gfx.Binding.Colors.size())
        return createStringError(inconvertibleErrorCode(),
                                 "vkCmdSetRenderingInputAttachmentIndices' "
                                 "colorAttachmentCount (%zu) disagrees with "
                                 "the current rendering instance's (%zu)",
                                 Indices.size(), Gfx.Binding.Colors.size());
      Gfx.ColorAttachmentInputIndices = Indices;
      Gfx.DepthInputAttachmentIndex =
          Cmd.HasDepthInputAttachmentIndex
              ? std::optional<uint32_t>(Cmd.DepthInputAttachmentIndexValue)
              : std::nullopt;
      Gfx.StencilInputAttachmentIndex =
          Cmd.HasStencilInputAttachmentIndex
              ? std::optional<uint32_t>(Cmd.StencilInputAttachmentIndexValue)
              : std::nullopt;
      break;
    }
    case RecordedCommand::Kind::Draw:
    case RecordedCommand::Kind::DrawIndexed: {
      if (!BoundGraphicsPipeline)
        return createStringError(inconvertibleErrorCode(),
                                 "draw with no bound graphics pipeline");
      feme::graphics::DrawCommand Draw;
      Draw.VertexCount = Cmd.VertexOrIndexCount;
      Draw.InstanceCount = Cmd.InstanceCount;
      Draw.FirstInstance = Cmd.FirstInstance;
      Draw.Indexed = Cmd.Op == RecordedCommand::Kind::DrawIndexed;
      if (Draw.Indexed) {
        Draw.FirstIndex = Cmd.FirstVertexOrIndex;
        Draw.VertexOffset = Cmd.VertexOffset;
      } else {
        Draw.FirstVertex = Cmd.FirstVertexOrIndex;
      }
      if (Error E = runValidatedDraw(
              *BoundGraphicsPipeline, Gfx, Draw, DeviceInfo, BoundGraphicsSets,
              PushConstantsGraphics, ActiveOcclusionQueries,
              ActivePipelineStatsQueries, ComputePool))
        return E;
      break;
    }
    case RecordedCommand::Kind::ClearColorImage:
      if (Error E = runClearColorImage(Cmd.DstImage, Cmd.ClearValues[0].color,
                                       Cmd.ClearRanges))
        return E;
      break;
    case RecordedCommand::Kind::ClearDepthStencilImage:
      if (Error E = runClearDepthStencilImage(
              Cmd.DstImage, Cmd.ClearValues[0].depthStencil, Cmd.ClearRanges))
        return E;
      break;
    case RecordedCommand::Kind::ClearAttachments:
      if (!Gfx.Rendering)
        return createStringError(inconvertibleErrorCode(),
                                 "vkCmdClearAttachments outside a render pass "
                                 "instance");
      if (Error E = runClearAttachments(Gfx.Binding, Cmd.ClearAttachments,
                                        Cmd.ClearRects))
        return E;
      break;
    case RecordedCommand::Kind::BlitImage:
      if (Error E = runBlitImage(Cmd.SrcImage, Cmd.DstImage, Cmd.BlitRegions,
                                 Cmd.BlitFilter))
        return E;
      break;
    case RecordedCommand::Kind::ResolveImage:
      if (Error E =
              runResolveImage(Cmd.SrcImage, Cmd.DstImage, Cmd.ResolveRegions))
        return E;
      break;
    case RecordedCommand::Kind::DrawIndirect:
    case RecordedCommand::Kind::DrawIndexedIndirect:
    case RecordedCommand::Kind::DrawIndirectCount:
    case RecordedCommand::Kind::DrawIndexedIndirectCount: {
      if (!BoundGraphicsPipeline)
        return createStringError(inconvertibleErrorCode(),
                                 "draw with no bound graphics pipeline");
      bool Indexed = Cmd.Op == RecordedCommand::Kind::DrawIndexedIndirect ||
                    Cmd.Op == RecordedCommand::Kind::DrawIndexedIndirectCount;
      uint32_t DrawCount = Cmd.Count[0];
      if (Cmd.Op == RecordedCommand::Kind::DrawIndirectCount ||
          Cmd.Op == RecordedCommand::Kind::DrawIndexedIndirectCount) {
        // (roadmap K6h) The actual draw count used is the minimum of
        // `maxDrawCount` (`Cmd.Count[0]`) and the count stored in the
        // count buffer, mirroring `DrawMeshTasksIndirectCount`'s own
        // `readIndirectDrawCount` use just below.
        Expected<uint32_t> ActualCount = readIndirectDrawCount(
            Cmd.CountBuffer, Cmd.CountBufferOffset, Cmd.Count[0]);
        if (!ActualCount)
          return ActualCount.takeError();
        DrawCount = *ActualCount;
      }
      Expected<std::vector<feme::graphics::DrawCommand>> Draws =
          readIndirectDraws(Cmd.IndirectBuffer, Cmd.IndirectOffset, DrawCount,
                            static_cast<uint32_t>(Cmd.DstSize), Indexed);
      if (!Draws)
        return Draws.takeError();
      for (const feme::graphics::DrawCommand &Draw : *Draws)
        if (Error E =
                runValidatedDraw(*BoundGraphicsPipeline, Gfx, Draw, DeviceInfo,
                                 BoundGraphicsSets, PushConstantsGraphics,
                                 ActiveOcclusionQueries,
                                 ActivePipelineStatsQueries, ComputePool))
          return E;
      break;
    }
    case RecordedCommand::Kind::DrawMeshTasks: {
      if (!BoundGraphicsPipeline)
        return createStringError(inconvertibleErrorCode(),
                                 "draw with no bound graphics pipeline");
      if (!BoundGraphicsPipeline->hasMeshStages())
        return createStringError(inconvertibleErrorCode(),
                                 "vkCmdDrawMeshTasksEXT requires a mesh "
                                 "pipeline to be bound");
      feme::graphics::MeshDrawCommand MeshDraw;
      MeshDraw.GroupCount = Cmd.Count;
      if (Error E = runMeshDraw(*BoundGraphicsPipeline, Gfx, MeshDraw,
                                BoundGraphicsSets, PushConstantsGraphics,
                                ActiveOcclusionQueries,
                                ActivePipelineStatsQueries, ComputePool))
        return E;
      break;
    }
    case RecordedCommand::Kind::DrawMeshTasksIndirect:
    case RecordedCommand::Kind::DrawMeshTasksIndirectCount: {
      if (!BoundGraphicsPipeline)
        return createStringError(inconvertibleErrorCode(),
                                 "draw with no bound graphics pipeline");
      if (!BoundGraphicsPipeline->hasMeshStages())
        return createStringError(inconvertibleErrorCode(),
                                 "vkCmdDrawMeshTasksIndirect*EXT requires a "
                                 "mesh pipeline to be bound");
      uint32_t DrawCount = Cmd.Count[0];
      if (Cmd.Op == RecordedCommand::Kind::DrawMeshTasksIndirectCount) {
        Expected<uint32_t> ActualCount = readIndirectDrawCount(
            Cmd.CountBuffer, Cmd.CountBufferOffset, Cmd.Count[0]);
        if (!ActualCount)
          return ActualCount.takeError();
        DrawCount = *ActualCount;
      }
      Expected<std::vector<feme::graphics::MeshDrawCommand>> MeshDraws =
          readIndirectMeshDraws(Cmd.IndirectBuffer, Cmd.IndirectOffset,
                               DrawCount, static_cast<uint32_t>(Cmd.DstSize));
      if (!MeshDraws)
        return MeshDraws.takeError();
      for (const feme::graphics::MeshDrawCommand &MeshDraw : *MeshDraws)
        if (Error E = runMeshDraw(*BoundGraphicsPipeline, Gfx, MeshDraw,
                                  BoundGraphicsSets, PushConstantsGraphics,
                                  ActiveOcclusionQueries,
                                  ActivePipelineStatsQueries, ComputePool))
          return E;
      break;
    }
    case RecordedCommand::Kind::DrawIndirectByteCount: {
      if (!BoundGraphicsPipeline)
        return createStringError(inconvertibleErrorCode(),
                                 "draw with no bound graphics pipeline");
      Expected<uint32_t> VertexCount = readIndirectByteCountVertices(
          Cmd.SrcBuffer, Cmd.DstOffset, Cmd.FillData,
          static_cast<uint32_t>(Cmd.DstSize));
      if (!VertexCount)
        return VertexCount.takeError();
      feme::graphics::DrawCommand Draw;
      Draw.VertexCount = *VertexCount;
      Draw.InstanceCount = Cmd.InstanceCount;
      Draw.FirstInstance = Cmd.FirstInstance;
      if (Error E = runValidatedDraw(
              *BoundGraphicsPipeline, Gfx, Draw, DeviceInfo, BoundGraphicsSets,
              PushConstantsGraphics, ActiveOcclusionQueries,
              ActivePipelineStatsQueries, ComputePool))
        return E;
      break;
    }
    case RecordedCommand::Kind::AccelerationStructureOp: {
      if (!ExecutionDevice)
        return createStringError(
            inconvertibleErrorCode(),
            "acceleration-structure command executed without a device");
      if (Error E = Cmd.AccelerationStructureOp->execute(*ExecutionDevice))
        return E;
      break;
    }
    case RecordedCommand::Kind::TraceRays:
    case RecordedCommand::Kind::TraceRaysIndirect:
    case RecordedCommand::Kind::TraceRaysIndirect2:
      if (Error E =
              runTraceRays(ExecutionDevice, RT, Cmd, DeviceInfo, ComputePool))
        return E;
      break;
    }
    if (Progress)
      Progress->record();
  }
  return Error::success();
}

} // namespace

llvm::Error feme::vulkan::executeCommandBuffer(const CommandBuffer &CmdBuf,
                                               Device *ExecutionDevice,
                                               ExecutionProgress *Progress) {
  ComputePipeline *BoundPipeline = nullptr;
  GraphicsPipeline *BoundGraphicsPipeline = nullptr;
  GraphicsState Gfx;
  // Two fully independent bound-descriptor-set vectors, one per pipeline
  // bind point (see `executeCommandsInto`'s own comment) -- a real
  // `VkCommandBuffer` begins with both empty, matching "the initial state
  // of a newly allocated command buffer" for both bind points alike.
  std::vector<BoundSetState> BoundGraphicsSets;
  std::vector<BoundSetState> BoundComputeSets;
  // Two fully independent push-constant byte buffers, one per pipeline
  // bind point (see "Descriptor Model": "Graphics and Compute bind points
  // maintain separate push constant state"), each sized to the device's
  // full advertised `maxPushConstantsSize` and zero-initialized: a byte
  // neither bind point's own `vkCmdPushConstants` ever wrote reads as
  // zero, matching every other "declared but never written" resource in
  // this ICD (see "Descriptor Model").
  const PhysicalDeviceInfo *DeviceInfo = CmdBuf.getPhysicalDeviceInfo();
  std::vector<uint8_t> PushConstantsGraphics(
      DeviceInfo ? DeviceInfo->Properties.limits.maxPushConstantsSize : 0, 0);
  std::vector<uint8_t> PushConstantsCompute(
      DeviceInfo ? DeviceInfo->Properties.limits.maxPushConstantsSize : 0, 0);
  RayTracingBindState RT;
  RT.PushConstants.assign(
      DeviceInfo ? DeviceInfo->Properties.limits.maxPushConstantsSize : 0, 0);
  std::vector<ActiveOcclusionQuery> ActiveOcclusionQueries;
  std::vector<ActivePipelineStatsQuery> ActivePipelineStatsQueries;
  return executeCommandsInto(
      CmdBuf.commands(), DeviceInfo, ExecutionDevice, CmdBuf.getComputePool(),
      BoundPipeline, BoundGraphicsPipeline, Gfx, BoundGraphicsSets,
      BoundComputeSets, PushConstantsGraphics, PushConstantsCompute, RT,
      ActiveOcclusionQueries, ActivePipelineStatsQueries, Progress);
}

namespace feme::vulkan {

// (roadmap F12) See the declarations' own comment in CommandBuffer.h.
CommandBuffer::CommandBuffer(VkCommandBufferLevel Level) : Level(Level) {}
CommandBuffer::~CommandBuffer() = default;

} // namespace feme::vulkan

namespace {
using feme::vulkan::CommandBuffer;

/// (Roadmap L422) `CommandPool::free`/`reset`/`~CommandPool`'s shared
/// deferred-destroy helper, mirroring `Descriptor.cpp`'s own
/// `destroyOrDeferSet` precedent exactly: if \p Owned is still referenced
/// by a `QueueExecutor` task (`requestDestroy` returns false), releases it
/// from \p Owned without destroying it -- the task's own
/// `releaseExecutionRefs` (`Sync.cpp`) will `delete` it once that task
/// finishes, matching `DescriptorSet`'s identical plain-`delete` deferred
/// path (neither type is allocated through the generic `Allocator`, so
/// `Callbacks` is passed as `nullptr` and never consulted). Otherwise lets
/// \p Owned destroy it normally when this function returns.
void destroyOrDeferCommandBuffer(std::unique_ptr<CommandBuffer> Owned) {
  if (Owned->requestDestroy(/*Callbacks=*/nullptr))
    return; // Destroyed when `Owned` goes out of scope below.
  Owned.release();
}
} // namespace

namespace feme::vulkan {

void CommandPool::free(CommandBuffer *Buf) {
  auto It = llvm::find_if(Buffers, [&](const std::unique_ptr<CommandBuffer> &Owned) {
    return Owned.get() == Buf;
  });
  if (It == Buffers.end())
    return;
  std::unique_ptr<CommandBuffer> Owned = std::move(*It);
  Buffers.erase(It);
  destroyOrDeferCommandBuffer(std::move(Owned));
}

CommandPool::~CommandPool() {
  for (std::unique_ptr<CommandBuffer> &Owned : Buffers)
    destroyOrDeferCommandBuffer(std::move(Owned));
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreateCommandPool(
    VkDevice device, const VkCommandPoolCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkCommandPool *pCommandPool) {
  // Only `PhysicalDeviceInfo::NumQueueFamilies` families exist -- the
  // universal (graphics/compute/transfer) family and the dedicated
  // transfer-only family (see "Graphics queue family" and roadmap C7).
  if (pCreateInfo->queueFamilyIndex >= PhysicalDeviceInfo::NumQueueFamilies)
    return VK_ERROR_INITIALIZATION_FAILED;

  const PhysicalDeviceInfo &Info =
      fromHandle<Device>(device)->getPhysicalDevice().getInfo();
  Allocator Alloc(pAllocator);
  vulkan::CommandPool *Obj = Alloc.create<vulkan::CommandPool>(
      VK_SYSTEM_ALLOCATION_SCOPE_OBJECT, Info,
      &fromHandle<Device>(device)->getComputePool());
  if (!Obj)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  *pCommandPool = toHandle<VkCommandPool>(Obj);
  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
vkDestroyCommandPool(VkDevice, VkCommandPool commandPool,
                     const VkAllocationCallbacks *pAllocator) {
  if (!commandPool)
    return;
  Allocator Alloc(pAllocator);
  Alloc.destroy(fromHandle<vulkan::CommandPool>(commandPool));
}

VKAPI_ATTR VkResult VKAPI_CALL vkResetCommandPool(VkDevice,
                                                  VkCommandPool commandPool,
                                                  VkCommandPoolResetFlags) {
  fromHandle<vulkan::CommandPool>(commandPool)->reset();
  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vkTrimCommandPool(VkDevice, VkCommandPool,
                                             VkCommandPoolTrimFlags) {
  // A core VK_VERSION_1_1 command this ICD must at least resolve: the spec
  // only requires that trimming *may* reduce a pool's memory usage, never
  // that it does, so a no-op is a conformant implementation. Without this,
  // `vkGetDeviceProcAddr` returned null for a command every loader-linked
  // client's dispatch table expects to resolve for a core-1.1 device,
  // which crashed (not merely returned an error) the first caller found by
  // a Vulkan-CTS run (`dEQP-VK.api.command_buffers.trim_command_pool`).
}

VKAPI_ATTR VkResult VKAPI_CALL vkAllocateCommandBuffers(
    VkDevice, const VkCommandBufferAllocateInfo *pAllocateInfo,
    VkCommandBuffer *pCommandBuffers) {
  // V3: secondary command buffers (see "Command Buffers").
  auto *Pool = fromHandle<vulkan::CommandPool>(pAllocateInfo->commandPool);
  for (uint32_t I = 0; I != pAllocateInfo->commandBufferCount; ++I)
    pCommandBuffers[I] =
        toHandle<VkCommandBuffer>(Pool->allocate(pAllocateInfo->level));
  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vkFreeCommandBuffers(
    VkDevice, VkCommandPool commandPool, uint32_t commandBufferCount,
    const VkCommandBuffer *pCommandBuffers) {
  auto *Pool = fromHandle<vulkan::CommandPool>(commandPool);
  for (uint32_t I = 0; I != commandBufferCount; ++I)
    if (pCommandBuffers[I])
      Pool->free(fromHandle<vulkan::CommandBuffer>(pCommandBuffers[I]));
}

VKAPI_ATTR VkResult VKAPI_CALL vkBeginCommandBuffer(
    VkCommandBuffer commandBuffer, const VkCommandBufferBeginInfo *) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)->begin();
  return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
vkEndCommandBuffer(VkCommandBuffer commandBuffer) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)->end();
  return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
vkResetCommandBuffer(VkCommandBuffer commandBuffer, VkCommandBufferResetFlags) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)->reset();
  return VK_SUCCESS;
}

/// The bind points this ICD records state for: graphics, compute and ray
/// tracing (roadmap J6).
static bool isSupportedBindPoint(VkPipelineBindPoint BindPoint) {
  return BindPoint == VK_PIPELINE_BIND_POINT_COMPUTE ||
         BindPoint == VK_PIPELINE_BIND_POINT_GRAPHICS ||
         BindPoint == VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR;
}

VKAPI_ATTR void VKAPI_CALL
vkCmdBindPipeline(VkCommandBuffer commandBuffer,
                  VkPipelineBindPoint pipelineBindPoint, VkPipeline pipeline) {
  if (!isSupportedBindPoint(pipelineBindPoint))
    return;
  // Which bind point the object belongs to is recorded on the object itself
  // (`Pipeline::kind`), so the bind point argument only selects which
  // pipelines this ICD accepts at all.
  Pipeline *P = fromHandle<Pipeline>(pipeline);
  // (roadmap H29b) A `VK_EXT_graphics_pipeline_library` pipeline library
  // (`VK_PIPELINE_CREATE_LIBRARY_BIT_KHR` set at creation) is never a
  // legal bind target on its own -- it is missing state no draw could run
  // without, and the spec only ever consumes one via `VkPipelineLibrary
  // CreateInfoKHR::pLibraries` at another pipeline's *creation* time, not
  // `vkCmdBindPipeline`. Skip recording the bind entirely, exactly like
  // the ray-tracing bind point and a protected-access-only pipeline are
  // silently rejected above/below.
  if (P->kind() == Pipeline::Kind::GraphicsLibrary ||
      P->kind() == Pipeline::Kind::RayTracingLibrary)
    return;
  // (roadmap F9) `VK_EXT_pipeline_protected_access`: this ICD has no
  // protected-memory model at all (`protectedMemory` always reports
  // `VK_FALSE`, see EntryPoints.cpp), so no `VkCommandBuffer` it ever hands
  // out is a protected one. A pipeline created with
  // `VK_PIPELINE_CREATE_PROTECTED_ACCESS_ONLY_BIT` can therefore never be
  // legally bound anywhere (`VUID-vkCmdBindPipeline-pipelineProtectedAccess-
  // 07409`: "if pname:commandBuffer is not a protected command buffer,
  // pname:pipeline must have been created without" this bit) -- skip
  // recording the bind entirely, exactly like the ray-tracing bind point
  // above is silently rejected, rather than binding a pipeline no
  // draw/dispatch could ever legally use. A pipeline created with
  // `VK_PIPELINE_CREATE_NO_PROTECTED_ACCESS_BIT` trivially satisfies its own
  // restriction (`VUID-...-07408`) instead, since every command buffer this
  // ICD creates is already unprotected, so it binds normally below.
  if (P->createFlags() & VK_PIPELINE_CREATE_PROTECTED_ACCESS_ONLY_BIT)
    return;
  fromHandle<vulkan::CommandBuffer>(commandBuffer)->bindPipeline(P);
}

VKAPI_ATTR void VKAPI_CALL vkCmdBindDescriptorSets(
    VkCommandBuffer commandBuffer, VkPipelineBindPoint pipelineBindPoint,
    VkPipelineLayout, uint32_t firstSet, uint32_t descriptorSetCount,
    const VkDescriptorSet *pDescriptorSets, uint32_t dynamicOffsetCount,
    const uint32_t *pDynamicOffsets) {
  if (!isSupportedBindPoint(pipelineBindPoint))
    return;
  // Each bind point keeps its own set of bound descriptor sets (see
  // `RecordedCommand::BindPoint`'s own comment) -- \p pipelineBindPoint
  // selects which one this bind updates.
  std::vector<DescriptorSet *> Sets;
  Sets.reserve(descriptorSetCount);
  for (uint32_t I = 0; I != descriptorSetCount; ++I)
    Sets.push_back(fromHandle<DescriptorSet>(pDescriptorSets[I]));
  std::vector<uint32_t> Offsets(pDynamicOffsets,
                                pDynamicOffsets + dynamicOffsetCount);
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->bindDescriptorSets(firstSet, std::move(Sets), std::move(Offsets),
                           pipelineBindPoint);
}

// (roadmap L412(f)) `VK_KHR_maintenance6`'s `vkCmdBindDescriptorSets2`: the
// same arguments as `vkCmdBindDescriptorSets` above, wrapped in a single
// `pNext`-extensible `VkBindDescriptorSetsInfo` in place of a
// `pipelineBindPoint` argument plus five flat array arguments. Unlike
// `vkCmdBindDescriptorSets`'s own `pipelineBindPoint`, this struct instead
// carries a `stageFlags` mask -- per spec ("If stageFlags includes one or
// more graphics stages... the compute pipeline bind point if
// VK_SHADER_STAGE_COMPUTE_BIT is included"), this bind can legitimately
// target *both* bind points with the same call (e.g.
// `dEQP-VK.binding_model.stages.*` sets
// `VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT` to update
// both bind points' state in one call). A prior version of this function
// picked only one bind point (compute if its bit was set, else graphics),
// silently dropping the other -- fixed by recording a bind for each bind
// point whose stage bit is actually present, mirroring `PushConstants`'s
// own `ToCompute`/`ToGraphics` split above, and (roadmap J6) likewise for the
// ray tracing bind point's stage bits.
VKAPI_ATTR void VKAPI_CALL vkCmdBindDescriptorSets2(
    VkCommandBuffer commandBuffer,
    const VkBindDescriptorSetsInfo *pBindDescriptorSetsInfo) {
  auto MakeSets = [&]() {
    std::vector<DescriptorSet *> Sets;
    Sets.reserve(pBindDescriptorSetsInfo->descriptorSetCount);
    for (uint32_t I = 0; I != pBindDescriptorSetsInfo->descriptorSetCount; ++I)
      Sets.push_back(fromHandle<DescriptorSet>(
          pBindDescriptorSetsInfo->pDescriptorSets[I]));
    return Sets;
  };
  auto MakeOffsets = [&]() {
    return std::vector<uint32_t>(
        pBindDescriptorSetsInfo->pDynamicOffsets,
        pBindDescriptorSetsInfo->pDynamicOffsets +
            pBindDescriptorSetsInfo->dynamicOffsetCount);
  };
  bool ToCompute =
      (pBindDescriptorSetsInfo->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT) !=
      0;
  bool ToGraphics =
      (pBindDescriptorSetsInfo->stageFlags &
       ~(VK_SHADER_STAGE_COMPUTE_BIT | RayTracingShaderStages)) != 0;
  bool ToRayTracing =
      (pBindDescriptorSetsInfo->stageFlags & RayTracingShaderStages) != 0;
  vulkan::CommandBuffer *CmdBuf =
      fromHandle<vulkan::CommandBuffer>(commandBuffer);
  if (ToGraphics)
    CmdBuf->bindDescriptorSets(pBindDescriptorSetsInfo->firstSet, MakeSets(),
                               MakeOffsets(), VK_PIPELINE_BIND_POINT_GRAPHICS);
  if (ToCompute)
    CmdBuf->bindDescriptorSets(pBindDescriptorSetsInfo->firstSet, MakeSets(),
                               MakeOffsets(), VK_PIPELINE_BIND_POINT_COMPUTE);
  if (ToRayTracing)
    CmdBuf->bindDescriptorSets(pBindDescriptorSetsInfo->firstSet, MakeSets(),
                               MakeOffsets(),
                               VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR);
}

// (roadmap F12) `VK_KHR_push_descriptor`'s own binding-to-heap-slot
// translation, shared with `vkCmdBindDescriptorSets` above via
// `bindDescriptorSets` itself: a push descriptor set is just a
// `DescriptorSet` snapshot this command buffer owns instead of a pool,
// bound the same way once its writes are applied (see
// `CommandBuffer::pushDescriptorSet`'s own comment in CommandBuffer.h).
DescriptorSet *
CommandBuffer::getOrCreatePushDescriptorSet(uint32_t Set,
                                            const DescriptorSetLayout &Layout) {
  auto It = CurrentPushDescriptorSets.find(Set);
  auto LayoutIt = CurrentPushDescriptorSetLayouts.find(Set);
  std::unique_ptr<DescriptorSet> NewSet =
      (It != CurrentPushDescriptorSets.end() &&
       LayoutIt != CurrentPushDescriptorSetLayouts.end() &&
       LayoutIt->second == &Layout)
          ? std::make_unique<DescriptorSet>(*It->second)
          : std::make_unique<DescriptorSet>(Layout);
  DescriptorSet *Result = NewSet.get();
  PushDescriptorSetStorage.push_back(std::move(NewSet));
  CurrentPushDescriptorSets[Set] = Result;
  CurrentPushDescriptorSetLayouts[Set] = &Layout;
  return Result;
}

void CommandBuffer::clearPushDescriptorSets() {
  PushDescriptorSetStorage.clear();
  CurrentPushDescriptorSets.clear();
  CurrentPushDescriptorSetLayouts.clear();
}

void CommandBuffer::pushDescriptorSet(
    uint32_t Set, const DescriptorSetLayout &Layout,
    llvm::ArrayRef<VkWriteDescriptorSet> Writes,
    VkPipelineBindPoint BindPoint) {
  DescriptorSet *Target = getOrCreatePushDescriptorSet(Set, Layout);
  applyDescriptorWrites(*Target, Writes);
  bindDescriptorSets(Set, {Target}, {}, BindPoint);
}

void CommandBuffer::pushDescriptorSetWithTemplate(
    uint32_t Set, const DescriptorSetLayout &Layout,
    const DescriptorUpdateTemplate &Template, const void *Data) {
  DescriptorSet *Target = getOrCreatePushDescriptorSet(Set, Layout);
  applyDescriptorUpdateTemplate(*Target, Template, Data);
  bindDescriptorSets(Set, {Target}, {}, Template.bindPoint());
}

// (roadmap F12) `VK_KHR_push_descriptor`'s `vkCmdPushDescriptorSet`: unlike
// every other descriptor-set entry point, \p layout's own descriptor set
// layout for slot \p set is what a push descriptor set is created *from*
// (there is no `VkDescriptorSetLayout` handle argument here at all -- see
// "Descriptor Model"'s push-descriptor note), so \p layout must be
// resolved even though `vkCmdBindDescriptorSets` above never needs its own
// `VkPipelineLayout` argument for anything.
VKAPI_ATTR void VKAPI_CALL vkCmdPushDescriptorSet(
    VkCommandBuffer commandBuffer, VkPipelineBindPoint pipelineBindPoint,
    VkPipelineLayout layout, uint32_t set, uint32_t descriptorWriteCount,
    const VkWriteDescriptorSet *pDescriptorWrites) {
  if (!isSupportedBindPoint(pipelineBindPoint))
    return;
  const auto *Layout = fromHandle<PipelineLayout>(layout);
  if (set >= Layout->setLayouts().size())
    return;
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->pushDescriptorSet(
          set, *Layout->setLayouts()[set],
          llvm::ArrayRef(pDescriptorWrites, descriptorWriteCount),
          pipelineBindPoint);
}

VKAPI_ATTR void VKAPI_CALL vkCmdPushDescriptorSetWithTemplate(
    VkCommandBuffer commandBuffer,
    VkDescriptorUpdateTemplate descriptorUpdateTemplate,
    VkPipelineLayout layout, uint32_t set, const void *pData) {
  const auto *Layout = fromHandle<PipelineLayout>(layout);
  if (set >= Layout->setLayouts().size())
    return;
  const auto *Template =
      fromHandle<DescriptorUpdateTemplate>(descriptorUpdateTemplate);
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->pushDescriptorSetWithTemplate(set, *Layout->setLayouts()[set],
                                      *Template, pData);
}

// (roadmap H7u) Thin `_KHR`-suffixed forwarders for the two entry points
// just above: `VK_KHR_push_descriptor` is advertised as its own extension
// (`AdvertisedExtensions.txt`) in addition to being promoted into core, so
// a real app/loader resolving either the core name or the original
// extension name must get a working function either way -- unlike
// `vkCmdBindDescriptorSets2`/`vkCmdPushDescriptorSet2` above, which are
// only ever reached through `VK_KHR_maintenance6`'s own `_KHR` names (not
// separately registered under an unsuffixed core alias here), this pair
// had the opposite gap: only the unsuffixed name was registered, so
// `vkGetDeviceProcAddr("vkCmdPushDescriptorSetKHR")` returned null and any
// caller invoking the pointer it got back crashed. See
// `ImplementedEntrypoints.txt`'s own comment for this pair for the real
// CTS crash this was found from.
VKAPI_ATTR void VKAPI_CALL vkCmdPushDescriptorSetKHR(
    VkCommandBuffer commandBuffer, VkPipelineBindPoint pipelineBindPoint,
    VkPipelineLayout layout, uint32_t set, uint32_t descriptorWriteCount,
    const VkWriteDescriptorSet *pDescriptorWrites) {
  feme::vulkan::vkCmdPushDescriptorSet(commandBuffer, pipelineBindPoint,
                                       layout, set, descriptorWriteCount,
                                       pDescriptorWrites);
}

VKAPI_ATTR void VKAPI_CALL vkCmdPushDescriptorSetWithTemplateKHR(
    VkCommandBuffer commandBuffer,
    VkDescriptorUpdateTemplate descriptorUpdateTemplate,
    VkPipelineLayout layout, uint32_t set, const void *pData) {
  feme::vulkan::vkCmdPushDescriptorSetWithTemplate(
      commandBuffer, descriptorUpdateTemplate, layout, set, pData);
}

// (roadmap F12/L412(f)) `VK_KHR_maintenance6`'s `vkCmdPushDescriptorSet2`:
// the same arguments as `vkCmdPushDescriptorSet` above, wrapped in a single
// `pNext`-extensible `VkPushDescriptorSetInfo` in place of a
// `pipelineBindPoint` argument plus four flat ones -- sharing the same
// underlying mechanism these two rows agreed to be sequenced or implemented
// together over (see Roadmap.md's F12/E6 dependency notes), exactly like
// `vkCmdBindDescriptorSets2`/`vkCmdPushConstants2` already share
// `vkCmdBindDescriptorSets`/`vkCmdPushConstants`'s own recording above.
// Like `vkCmdBindDescriptorSets2` (see its own comment, fixed under
// `L412(f)`), `stageFlags` can legitimately target *both* bind points at
// once, so each bind point whose stage bit is present gets its own push.
VKAPI_ATTR void VKAPI_CALL
vkCmdPushDescriptorSet2(VkCommandBuffer commandBuffer,
                        const VkPushDescriptorSetInfo *pPushDescriptorSetInfo) {
  const auto *Layout =
      fromHandle<PipelineLayout>(pPushDescriptorSetInfo->layout);
  if (pPushDescriptorSetInfo->set >= Layout->setLayouts().size())
    return;
  bool ToCompute =
      (pPushDescriptorSetInfo->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT) != 0;
  bool ToGraphics =
      (pPushDescriptorSetInfo->stageFlags &
       ~(VK_SHADER_STAGE_COMPUTE_BIT | RayTracingShaderStages)) != 0;
  bool ToRayTracing =
      (pPushDescriptorSetInfo->stageFlags & RayTracingShaderStages) != 0;
  vulkan::CommandBuffer *CmdBuf =
      fromHandle<vulkan::CommandBuffer>(commandBuffer);
  llvm::ArrayRef<VkWriteDescriptorSet> Writes(
      pPushDescriptorSetInfo->pDescriptorWrites,
      pPushDescriptorSetInfo->descriptorWriteCount);
  if (ToGraphics)
    CmdBuf->pushDescriptorSet(pPushDescriptorSetInfo->set,
                              *Layout->setLayouts()[pPushDescriptorSetInfo->set],
                              Writes, VK_PIPELINE_BIND_POINT_GRAPHICS);
  if (ToCompute)
    CmdBuf->pushDescriptorSet(pPushDescriptorSetInfo->set,
                              *Layout->setLayouts()[pPushDescriptorSetInfo->set],
                              Writes, VK_PIPELINE_BIND_POINT_COMPUTE);
  if (ToRayTracing)
    CmdBuf->pushDescriptorSet(
        pPushDescriptorSetInfo->set,
        *Layout->setLayouts()[pPushDescriptorSetInfo->set], Writes,
        VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR);
}

VKAPI_ATTR void VKAPI_CALL vkCmdPushDescriptorSetWithTemplate2(
    VkCommandBuffer commandBuffer, const VkPushDescriptorSetWithTemplateInfo
                                       *pPushDescriptorSetWithTemplateInfo) {
  const auto *Layout =
      fromHandle<PipelineLayout>(pPushDescriptorSetWithTemplateInfo->layout);
  if (pPushDescriptorSetWithTemplateInfo->set >= Layout->setLayouts().size())
    return;
  const auto *Template = fromHandle<DescriptorUpdateTemplate>(
      pPushDescriptorSetWithTemplateInfo->descriptorUpdateTemplate);
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->pushDescriptorSetWithTemplate(
          pPushDescriptorSetWithTemplateInfo->set,
          *Layout->setLayouts()[pPushDescriptorSetWithTemplateInfo->set],
          *Template, pPushDescriptorSetWithTemplateInfo->pData);
}

VKAPI_ATTR void VKAPI_CALL vkCmdDispatch(VkCommandBuffer commandBuffer,
                                         uint32_t groupCountX,
                                         uint32_t groupCountY,
                                         uint32_t groupCountZ) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->dispatch({groupCountX, groupCountY, groupCountZ});
}

VKAPI_ATTR void VKAPI_CALL vkCmdDispatchBase(
    VkCommandBuffer commandBuffer, uint32_t baseGroupX, uint32_t baseGroupY,
    uint32_t baseGroupZ, uint32_t groupCountX, uint32_t groupCountY,
    uint32_t groupCountZ) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->dispatchBase({baseGroupX, baseGroupY, baseGroupZ},
                     {groupCountX, groupCountY, groupCountZ});
}

VKAPI_ATTR void VKAPI_CALL vkCmdDispatchIndirect(VkCommandBuffer commandBuffer,
                                                 VkBuffer buffer,
                                                 VkDeviceSize offset) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->dispatchIndirect(fromHandle<vulkan::Buffer>(buffer), offset);
}

// (roadmap J6) `VK_KHR_ray_tracing_pipeline`'s trace commands. Every
// address is resolved through the device address registry at execution
// time, like any other device address (see `runTraceRays`).
VKAPI_ATTR void VKAPI_CALL vkCmdTraceRaysKHR(
    VkCommandBuffer commandBuffer,
    const VkStridedDeviceAddressRegionKHR *pRaygenShaderBindingTable,
    const VkStridedDeviceAddressRegionKHR *pMissShaderBindingTable,
    const VkStridedDeviceAddressRegionKHR *pHitShaderBindingTable,
    const VkStridedDeviceAddressRegionKHR *pCallableShaderBindingTable,
    uint32_t width, uint32_t height, uint32_t depth) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->traceRays(RecordedCommand::Kind::TraceRays,
                  {*pRaygenShaderBindingTable, *pMissShaderBindingTable,
                   *pHitShaderBindingTable, *pCallableShaderBindingTable},
                  {width, height, depth}, 0);
}

VKAPI_ATTR void VKAPI_CALL vkCmdTraceRaysIndirectKHR(
    VkCommandBuffer commandBuffer,
    const VkStridedDeviceAddressRegionKHR *pRaygenShaderBindingTable,
    const VkStridedDeviceAddressRegionKHR *pMissShaderBindingTable,
    const VkStridedDeviceAddressRegionKHR *pHitShaderBindingTable,
    const VkStridedDeviceAddressRegionKHR *pCallableShaderBindingTable,
    VkDeviceAddress indirectDeviceAddress) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->traceRays(RecordedCommand::Kind::TraceRaysIndirect,
                  {*pRaygenShaderBindingTable, *pMissShaderBindingTable,
                   *pHitShaderBindingTable, *pCallableShaderBindingTable},
                  {0, 0, 0}, indirectDeviceAddress);
}

VKAPI_ATTR void VKAPI_CALL vkCmdTraceRaysIndirect2KHR(
    VkCommandBuffer commandBuffer, VkDeviceAddress indirectDeviceAddress) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->traceRays(RecordedCommand::Kind::TraceRaysIndirect2, {}, {0, 0, 0},
                  indirectDeviceAddress);
}

// Ray stages run on the native stack, so a pipeline's dynamic stack size
// has nothing to size.
VKAPI_ATTR void VKAPI_CALL
vkCmdSetRayTracingPipelineStackSizeKHR(VkCommandBuffer, uint32_t) {}

VKAPI_ATTR void VKAPI_CALL vkCmdCopyBuffer(VkCommandBuffer commandBuffer,
                                           VkBuffer srcBuffer,
                                           VkBuffer dstBuffer,
                                           uint32_t regionCount,
                                           const VkBufferCopy *pRegions) {
  std::vector<VkBufferCopy> Regions(pRegions, pRegions + regionCount);
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->copyBuffer(fromHandle<vulkan::Buffer>(srcBuffer),
                   fromHandle<vulkan::Buffer>(dstBuffer), std::move(Regions));
}

VKAPI_ATTR void VKAPI_CALL vkCmdFillBuffer(VkCommandBuffer commandBuffer,
                                           VkBuffer dstBuffer,
                                           VkDeviceSize dstOffset,
                                           VkDeviceSize size, uint32_t data) {
  // "Command Buffers": "`vkCmdFillBuffer` has the same alignment rule" as
  // `vkCmdUpdateBuffer` -- a 4-byte aligned offset and size.
  if (dstOffset % 4 != 0 || (size != VK_WHOLE_SIZE && size % 4 != 0))
    return;
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->fillBuffer(fromHandle<vulkan::Buffer>(dstBuffer), dstOffset, size,
                   data);
}

VKAPI_ATTR void VKAPI_CALL vkCmdUpdateBuffer(VkCommandBuffer commandBuffer,
                                             VkBuffer dstBuffer,
                                             VkDeviceSize dstOffset,
                                             VkDeviceSize dataSize,
                                             const void *pData) {
  // "Command Buffers": "`vkCmdUpdateBuffer` is capped at 65536 bytes and
  // requires 4-byte aligned offset and size".
  if (dataSize == 0 || dataSize > 65536 || dstOffset % 4 != 0 ||
      dataSize % 4 != 0)
    return;
  const auto *Bytes = static_cast<const uint8_t *>(pData);
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->updateBuffer(fromHandle<vulkan::Buffer>(dstBuffer), dstOffset,
                     std::vector<uint8_t>(Bytes, Bytes + dataSize));
}

VKAPI_ATTR void VKAPI_CALL vkCmdCopyBufferToImage(
    VkCommandBuffer commandBuffer, VkBuffer srcBuffer, VkImage dstImage,
    VkImageLayout, uint32_t regionCount, const VkBufferImageCopy *pRegions) {
  std::vector<VkBufferImageCopy> Regions(pRegions, pRegions + regionCount);
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->copyBufferToImage(fromHandle<vulkan::Buffer>(srcBuffer),
                          fromHandle<vulkan::Image>(dstImage),
                          std::move(Regions));
}

VKAPI_ATTR void VKAPI_CALL
vkCmdCopyImageToBuffer(VkCommandBuffer commandBuffer, VkImage srcImage,
                       VkImageLayout, VkBuffer dstBuffer, uint32_t regionCount,
                       const VkBufferImageCopy *pRegions) {
  std::vector<VkBufferImageCopy> Regions(pRegions, pRegions + regionCount);
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->copyImageToBuffer(fromHandle<vulkan::Image>(srcImage),
                          fromHandle<vulkan::Buffer>(dstBuffer),
                          std::move(Regions));
}

VKAPI_ATTR void VKAPI_CALL vkCmdCopyImage(VkCommandBuffer commandBuffer,
                                          VkImage srcImage, VkImageLayout,
                                          VkImage dstImage, VkImageLayout,
                                          uint32_t regionCount,
                                          const VkImageCopy *pRegions) {
  std::vector<VkImageCopy> Regions(pRegions, pRegions + regionCount);
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->copyImage(fromHandle<vulkan::Image>(srcImage),
                  fromHandle<vulkan::Image>(dstImage), std::move(Regions));
}

// The `vkCmd*2` wrappers below each unwrap a `VK_KHR_copy_commands2`
// `..Info2` struct's own `pNext`-extensible region array (every element the
// same fields as its non-`2` counterpart, only prefixed by `sType`/`pNext`,
// which the Vulkan spec guarantees for every one of these region types) and
// delegate to the identical `vulkan::CommandBuffer` method its non-`2`
// counterpart above already calls; see "V5: image/buffer copies".

VKAPI_ATTR void VKAPI_CALL vkCmdCopyBuffer2(
    VkCommandBuffer commandBuffer, const VkCopyBufferInfo2 *pCopyBufferInfo) {
  std::vector<VkBufferCopy> Regions;
  Regions.reserve(pCopyBufferInfo->regionCount);
  for (uint32_t I = 0; I < pCopyBufferInfo->regionCount; ++I) {
    const VkBufferCopy2 &R = pCopyBufferInfo->pRegions[I];
    Regions.push_back(VkBufferCopy{R.srcOffset, R.dstOffset, R.size});
  }
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->copyBuffer(fromHandle<vulkan::Buffer>(pCopyBufferInfo->srcBuffer),
                   fromHandle<vulkan::Buffer>(pCopyBufferInfo->dstBuffer),
                   std::move(Regions));
}

VKAPI_ATTR void VKAPI_CALL vkCmdCopyImage2(
    VkCommandBuffer commandBuffer, const VkCopyImageInfo2 *pCopyImageInfo) {
  std::vector<VkImageCopy> Regions;
  Regions.reserve(pCopyImageInfo->regionCount);
  for (uint32_t I = 0; I < pCopyImageInfo->regionCount; ++I) {
    const VkImageCopy2 &R = pCopyImageInfo->pRegions[I];
    Regions.push_back(VkImageCopy{R.srcSubresource, R.srcOffset,
                                  R.dstSubresource, R.dstOffset, R.extent});
  }
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->copyImage(fromHandle<vulkan::Image>(pCopyImageInfo->srcImage),
                  fromHandle<vulkan::Image>(pCopyImageInfo->dstImage),
                  std::move(Regions));
}

VKAPI_ATTR void VKAPI_CALL vkCmdCopyBufferToImage2(
    VkCommandBuffer commandBuffer,
    const VkCopyBufferToImageInfo2 *pCopyBufferToImageInfo) {
  std::vector<VkBufferImageCopy> Regions;
  Regions.reserve(pCopyBufferToImageInfo->regionCount);
  for (uint32_t I = 0; I < pCopyBufferToImageInfo->regionCount; ++I) {
    const VkBufferImageCopy2 &R = pCopyBufferToImageInfo->pRegions[I];
    Regions.push_back(VkBufferImageCopy{R.bufferOffset, R.bufferRowLength,
                                        R.bufferImageHeight, R.imageSubresource,
                                        R.imageOffset, R.imageExtent});
  }
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->copyBufferToImage(
          fromHandle<vulkan::Buffer>(pCopyBufferToImageInfo->srcBuffer),
          fromHandle<vulkan::Image>(pCopyBufferToImageInfo->dstImage),
          std::move(Regions));
}

VKAPI_ATTR void VKAPI_CALL vkCmdCopyImageToBuffer2(
    VkCommandBuffer commandBuffer,
    const VkCopyImageToBufferInfo2 *pCopyImageToBufferInfo) {
  std::vector<VkBufferImageCopy> Regions;
  Regions.reserve(pCopyImageToBufferInfo->regionCount);
  for (uint32_t I = 0; I < pCopyImageToBufferInfo->regionCount; ++I) {
    const VkBufferImageCopy2 &R = pCopyImageToBufferInfo->pRegions[I];
    Regions.push_back(VkBufferImageCopy{R.bufferOffset, R.bufferRowLength,
                                        R.bufferImageHeight, R.imageSubresource,
                                        R.imageOffset, R.imageExtent});
  }
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->copyImageToBuffer(
          fromHandle<vulkan::Image>(pCopyImageToBufferInfo->srcImage),
          fromHandle<vulkan::Buffer>(pCopyImageToBufferInfo->dstBuffer),
          std::move(Regions));
}

VKAPI_ATTR void VKAPI_CALL vkCmdPipelineBarrier(
    VkCommandBuffer commandBuffer, VkPipelineStageFlags, VkPipelineStageFlags,
    VkDependencyFlags, uint32_t, const VkMemoryBarrier *, uint32_t,
    const VkBufferMemoryBarrier *, uint32_t imageMemoryBarrierCount,
    const VkImageMemoryBarrier *pImageMemoryBarriers) {
  // (V5) Each image memory barrier's layout transition is recorded for
  // `executeCommandBuffer` to apply to its target image's tracked layout;
  // see `ImageLayoutTransition`'s comment for why the buffer/memory
  // barrier arrays still carry no payload.
  std::vector<ImageLayoutTransition> ImageBarriers;
  ImageBarriers.reserve(imageMemoryBarrierCount);
  for (uint32_t I = 0; I != imageMemoryBarrierCount; ++I) {
    const VkImageMemoryBarrier &Barrier = pImageMemoryBarriers[I];
    ImageBarriers.push_back(ImageLayoutTransition{
        fromHandle<vulkan::Image>(Barrier.image), Barrier.oldLayout,
        Barrier.newLayout, Barrier.subresourceRange});
  }
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->pipelineBarrier(std::move(ImageBarriers));
}

// (Roadmap E3) `VkDependencyInfo`'s per-resource `VkMemoryBarrier2`/
// `VkBufferMemoryBarrier2`/`VkImageMemoryBarrier2` (2-stage-mask,
// 2-access-mask shape) translate down to the same `ImageLayoutTransition`
// payload `vkCmdPipelineBarrier` already produces above: only the image
// barriers' layout transitions carry any state this ICD tracks, for the
// same reason that command's own comment gives, and a 2-mask barrier's
// extra stage/access precision has nothing more to add to that state.
VKAPI_ATTR void VKAPI_CALL vkCmdPipelineBarrier2(
    VkCommandBuffer commandBuffer, const VkDependencyInfo *pDependencyInfo) {
  std::vector<ImageLayoutTransition> ImageBarriers;
  ImageBarriers.reserve(pDependencyInfo->imageMemoryBarrierCount);
  for (uint32_t I = 0; I != pDependencyInfo->imageMemoryBarrierCount; ++I) {
    const VkImageMemoryBarrier2 &Barrier =
        pDependencyInfo->pImageMemoryBarriers[I];
    ImageBarriers.push_back(ImageLayoutTransition{
        fromHandle<vulkan::Image>(Barrier.image), Barrier.oldLayout,
        Barrier.newLayout, Barrier.subresourceRange});
  }
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->pipelineBarrier(std::move(ImageBarriers));
}

VKAPI_ATTR void VKAPI_CALL vkCmdPushConstants(VkCommandBuffer commandBuffer,
                                              VkPipelineLayout,
                                              uint32_t stageFlags,
                                              uint32_t offset, uint32_t size,
                                              const void *pValues) {
  // The Vulkan specification requires both a 4-byte-aligned offset and
  // size (`VUID-vkCmdPushConstants-offset-00368`/`-size-00369`); `layout`
  // needs no validation here, and coverage against the pipeline layout's
  // declared ranges is instead checked once, at `vkCreateComputePipelines`/
  // `vkCreateGraphicsPipelines` time (see
  // `pushConstantsCoverRootConstantSize` in Pipeline.cpp), not per push
  // here. `stageFlags` *is* consulted, though (unlike the comment this one
  // replaces once claimed) -- it selects which bind point's own
  // independent push-constant state (see `RecordedCommand::StageFlags`'s
  // own comment) this push writes into at execution time.
  if (size == 0 || offset % 4 != 0 || size % 4 != 0)
    return;
  const auto *Bytes = static_cast<const uint8_t *>(pValues);
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->pushConstants(offset, std::vector<uint8_t>(Bytes, Bytes + size),
                      static_cast<VkShaderStageFlags>(stageFlags));
}

// (roadmap E6) `VK_KHR_maintenance6`'s `vkCmdPushConstants2`: the same
// `offset`/`size`/`pValues` triple as `vkCmdPushConstants` above, wrapped in
// a single `pNext`-extensible `VkPushConstantsInfo` in place of the
// `layout`/`stageFlags` argument pair -- `stageFlags` is read from the
// struct instead, for the same reason the non-`2` command's own comment
// gives.
VKAPI_ATTR void VKAPI_CALL
vkCmdPushConstants2(VkCommandBuffer commandBuffer,
                    const VkPushConstantsInfo *pPushConstantsInfo) {
  if (pPushConstantsInfo->size == 0 || pPushConstantsInfo->offset % 4 != 0 ||
      pPushConstantsInfo->size % 4 != 0)
    return;
  const auto *Bytes = static_cast<const uint8_t *>(pPushConstantsInfo->pValues);
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->pushConstants(
          pPushConstantsInfo->offset,
          std::vector<uint8_t>(Bytes, Bytes + pPushConstantsInfo->size),
          pPushConstantsInfo->stageFlags);
}

VKAPI_ATTR void VKAPI_CALL vkCmdSetEvent(VkCommandBuffer commandBuffer,
                                         VkEvent event, VkPipelineStageFlags) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->setEvent(fromHandle<Event>(event));
}

VKAPI_ATTR void VKAPI_CALL vkCmdResetEvent(VkCommandBuffer commandBuffer,
                                           VkEvent event,
                                           VkPipelineStageFlags) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->resetEvent(fromHandle<Event>(event));
}

VKAPI_ATTR void VKAPI_CALL vkCmdWaitEvents(
    VkCommandBuffer commandBuffer, uint32_t eventCount, const VkEvent *pEvents,
    VkPipelineStageFlags, VkPipelineStageFlags, uint32_t,
    const VkMemoryBarrier *, uint32_t, const VkBufferMemoryBarrier *, uint32_t,
    const VkImageMemoryBarrier *) {
  // Image/buffer memory barriers need no inspection here for the same
  // reason `vkCmdPipelineBarrier` does not -- see that command's own
  // comment.
  std::vector<Event *> Events;
  Events.reserve(eventCount);
  for (uint32_t I = 0; I != eventCount; ++I)
    Events.push_back(fromHandle<Event>(pEvents[I]));
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->waitEvents(std::move(Events));
}

// (Roadmap E3) `VK_KHR_synchronization2`'s event commands: `vkCmdSetEvent2`/
// `vkCmdWaitEvents2` carry a `VkDependencyInfo` (per-event, for
// `vkCmdWaitEvents2`) in place of the mask arguments above, and
// `vkCmdResetEvent2` a 2-stage-mask in place of a 1-mask one; none of that
// extra precision has anything to add to the `Event` state this ICD
// tracks, for the same reason `vkCmdPipelineBarrier2` gives, so each
// translates straight down to its non-`2` counterpart's identical payload.
VKAPI_ATTR void VKAPI_CALL vkCmdSetEvent2(VkCommandBuffer commandBuffer,
                                          VkEvent event,
                                          const VkDependencyInfo *) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->setEvent(fromHandle<Event>(event));
}

VKAPI_ATTR void VKAPI_CALL vkCmdResetEvent2(VkCommandBuffer commandBuffer,
                                            VkEvent event,
                                            VkPipelineStageFlags2) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->resetEvent(fromHandle<Event>(event));
}

VKAPI_ATTR void VKAPI_CALL vkCmdWaitEvents2(VkCommandBuffer commandBuffer,
                                            uint32_t eventCount,
                                            const VkEvent *pEvents,
                                            const VkDependencyInfo *) {
  std::vector<Event *> Events;
  Events.reserve(eventCount);
  for (uint32_t I = 0; I != eventCount; ++I)
    Events.push_back(fromHandle<Event>(pEvents[I]));
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->waitEvents(std::move(Events));
}

VKAPI_ATTR void VKAPI_CALL vkCmdResetQueryPool(VkCommandBuffer commandBuffer,
                                               VkQueryPool queryPool,
                                               uint32_t firstQuery,
                                               uint32_t queryCount) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->resetQueryPool(fromHandle<QueryPool>(queryPool), firstQuery,
                       queryCount);
}

VKAPI_ATTR void VKAPI_CALL vkCmdBeginQuery(VkCommandBuffer commandBuffer,
                                           VkQueryPool queryPool,
                                           uint32_t query,
                                           VkQueryControlFlags) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->beginQuery(fromHandle<QueryPool>(queryPool), query);
}

VKAPI_ATTR void VKAPI_CALL vkCmdEndQuery(VkCommandBuffer commandBuffer,
                                         VkQueryPool queryPool,
                                         uint32_t query) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->endQuery(fromHandle<QueryPool>(queryPool), query);
}

VKAPI_ATTR void VKAPI_CALL vkCmdWriteTimestamp(VkCommandBuffer commandBuffer,
                                               VkPipelineStageFlagBits,
                                               VkQueryPool queryPool,
                                               uint32_t query) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->writeTimestamp(fromHandle<QueryPool>(queryPool), query);
}

// (Roadmap E3) `VK_KHR_synchronization2`'s `vkCmdWriteTimestamp2`: a
// 2-stage-mask `stage` in place of `vkCmdWriteTimestamp`'s single
// `VkPipelineStageFlagBits`, otherwise identical.
VKAPI_ATTR void VKAPI_CALL vkCmdWriteTimestamp2(VkCommandBuffer commandBuffer,
                                                VkPipelineStageFlags2,
                                                VkQueryPool queryPool,
                                                uint32_t query) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->writeTimestamp(fromHandle<QueryPool>(queryPool), query);
}

VKAPI_ATTR void VKAPI_CALL vkCmdCopyQueryPoolResults(
    VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t firstQuery,
    uint32_t queryCount, VkBuffer dstBuffer, VkDeviceSize dstOffset,
    VkDeviceSize stride, VkQueryResultFlags flags) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->copyQueryPoolResults(fromHandle<QueryPool>(queryPool), firstQuery,
                             queryCount, fromHandle<vulkan::Buffer>(dstBuffer),
                             dstOffset, stride, flags);
}

VKAPI_ATTR void VKAPI_CALL
vkCmdExecuteCommands(VkCommandBuffer commandBuffer, uint32_t commandBufferCount,
                     const VkCommandBuffer *pCommandBuffers) {
  std::vector<const vulkan::CommandBuffer *> Secondary;
  Secondary.reserve(commandBufferCount);
  for (uint32_t I = 0; I != commandBufferCount; ++I)
    Secondary.push_back(fromHandle<vulkan::CommandBuffer>(pCommandBuffers[I]));
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->executeCommands(std::move(Secondary));
}

//===----------------------------------------------------------------------===//
// V6: render pass instances, vertex/index binding, dynamic state, draws
//===----------------------------------------------------------------------===//

VKAPI_ATTR void VKAPI_CALL vkCmdBeginRenderPass(
    VkCommandBuffer commandBuffer,
    const VkRenderPassBeginInfo *pRenderPassBegin, VkSubpassContents) {
  std::vector<VkClearValue> ClearValues(pRenderPassBegin->pClearValues,
                                        pRenderPassBegin->pClearValues +
                                            pRenderPassBegin->clearValueCount);
  // (Roadmap C6) An imageless framebuffer supplies its attachment views
  // here rather than at `vkCreateFramebuffer` time; format/sample-count/
  // size compatibility is validated later, once the render pass and
  // framebuffer are both known (`buildRenderTargetBinding`).
  std::vector<ImageView *> Attachments;
  for (auto *Base =
           static_cast<const VkBaseInStructure *>(pRenderPassBegin->pNext);
       Base; Base = Base->pNext)
    if (Base->sType == VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO) {
      const auto *Info =
          reinterpret_cast<const VkRenderPassAttachmentBeginInfo *>(Base);
      Attachments.reserve(Info->attachmentCount);
      for (uint32_t I = 0; I != Info->attachmentCount; ++I)
        Attachments.push_back(fromHandle<ImageView>(Info->pAttachments[I]));
      break;
    }
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->beginRenderPass(fromHandle<RenderPass>(pRenderPassBegin->renderPass),
                        fromHandle<Framebuffer>(pRenderPassBegin->framebuffer),
                        pRenderPassBegin->renderArea, std::move(ClearValues),
                        std::move(Attachments));
}

namespace {

/// Normalizes one `VkRenderingAttachmentInfo` into the render-target view
/// the internal binding holds. The format and sample count come from the
/// view's own image, so a dynamic-rendering attachment needs no separate
/// format declaration the way a `VkRenderPass` attachment does.
///
/// \p IsSupportedResolveFormat gates whether `Src.resolveImageView` is
/// actually recorded as this attachment's `ResolveView`: a color
/// attachment's resolve image always shares the color aspect (so its
/// caller passes a predicate that always returns true), but a depth or
/// stencil attachment's resolve image may legally lack that aspect
/// entirely (`VK_KHR_depth_stencil_resolve`'s "resolve attachment has no
/// such aspect -> silent no-op for that aspect" rule, the same one
/// `RenderPass.cpp`'s classic-render-pass path already honors) -- binding
/// a `ResolveView` anyway would later reach `Executor.cpp`'s depth/stencil
/// read/write with a format it has no case for, hard-erroring the draw
/// instead of just skipping (`dEQP-VK.renderpasses.*.depth_stencil_
/// resolve.*.compatibility_*_testing_stencil`, whose resolve image is a
/// stencil-only `S8_UINT` while `depthResolveMode` is still
/// `SAMPLE_ZERO_BIT`, exercises exactly this).
RenderTargetView normalizeRenderingAttachment(
    const VkRenderingAttachmentInfo &Src,
    llvm::function_ref<bool(feme::cpu::ResourceFormat)>
        IsSupportedResolveFormat = [](feme::cpu::ResourceFormat) {
          return true;
        }) {
  RenderTargetView View;
  View.View = fromHandle<ImageView>(Src.imageView);
  if (View.View) {
    View.Format = View.View->format();
    if (View.View->image())
      View.SampleCount = View.View->image()->sampleCount();
  }
  View.LoadOp = Src.loadOp;
  View.StoreOp = Src.storeOp;
  View.ClearValue = Src.clearValue;
  if (Src.resolveMode != VK_RESOLVE_MODE_NONE) {
    ImageView *ResolveTarget = fromHandle<ImageView>(Src.resolveImageView);
    feme::cpu::ResourceFormat ResolveFormat =
        ResolveTarget && ResolveTarget->image() ? ResolveTarget->image()->format()
                                                : feme::cpu::ResourceFormat::Unknown;
    if (IsSupportedResolveFormat(ResolveFormat)) {
      View.ResolveView = ResolveTarget;
      // (roadmap L379(a)) `VkRenderingAttachmentInfo::resolveMode` is a
      // color attachment's own real, per-attachment mode (depth/stencil
      // resolve modes are already carried separately, via
      // `Desc.DepthResolveMode`/`StencilResolveMode` and this same
      // `vkCmdBeginRenderingKHR` path's own depth/stencil calls below) --
      // threaded through verbatim so `Executor.cpp`'s color resolve can
      // honor `VK_RESOLVE_MODE_SAMPLE_ZERO_BIT` (mandatory for integer
      // color formats, where box-filter averaging is undefined) instead
      // of always box-filter-averaging regardless of what was requested.
      View.ColorResolveMode = Src.resolveMode;
    }
  }
  return View;
}

/// (Roadmap L391) `VK_RENDERING_RESUMING_BIT` means this `vkCmdBeginRendering`
/// instance continues a render pass instance an earlier, `VK_RENDERING_
/// SUSPENDING_BIT`-flagged instance (in this command buffer or another one
/// submitted earlier, possibly to a different queue) left suspended --
/// per the spec, "loadOp is ignored" for such an attachment, and
/// implementations "must not" clear or otherwise discard its contents, the
/// same as `VK_ATTACHMENT_LOAD_OP_LOAD`. Forcing every attachment's `LoadOp`
/// away from `CLEAR` here is sufficient to get that behavior for free from
/// `applyClear`'s own existing "LOAD/DONT_CARE/NONE all take the same `do
/// nothing` path" handling (see its comment) -- `StoreOp` needs no matching
/// override on the suspending side, since this software renderer already
/// always preserves written memory regardless of `StoreOp` (see
/// `RenderTargetView::StoreOp`'s own comment), which is exactly `STORE`'s
/// spec-mandated suspend-side behavior too.
void forceLoadForResuming(RenderTargetView &View) {
  if (View.LoadOp == VK_ATTACHMENT_LOAD_OP_CLEAR)
    View.LoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
}

} // namespace

VKAPI_ATTR void VKAPI_CALL vkCmdBeginRenderingKHR(
    VkCommandBuffer commandBuffer, const VkRenderingInfo *pRenderingInfo) {
  RenderTargetBinding Binding;
  Binding.RenderArea = pRenderingInfo->renderArea;
  Binding.Layers = pRenderingInfo->layerCount;
  // (Roadmap H2) `VkRenderingInfo::viewMask` is dynamic rendering's own
  // multiview mask, the same role `SubpassDescription::ViewMask` plays for
  // a classic render pass.
  Binding.ViewMask = pRenderingInfo->viewMask;
  for (uint32_t I = 0; I != pRenderingInfo->colorAttachmentCount; ++I)
    Binding.Colors.push_back(
        normalizeRenderingAttachment(pRenderingInfo->pColorAttachments[I]));
  if (pRenderingInfo->pDepthAttachment &&
      pRenderingInfo->pDepthAttachment->imageView)
    Binding.Depth = normalizeRenderingAttachment(
        *pRenderingInfo->pDepthAttachment, isSupportedDepthAttachmentFormat);
  if (pRenderingInfo->pStencilAttachment &&
      pRenderingInfo->pStencilAttachment->imageView)
    Binding.Stencil =
        normalizeRenderingAttachment(*pRenderingInfo->pStencilAttachment,
                                     isSupportedStencilAttachmentFormat);
  // (Roadmap L391) see `forceLoadForResuming`'s own comment.
  if (pRenderingInfo->flags & VK_RENDERING_RESUMING_BIT) {
    for (RenderTargetView &Color : Binding.Colors)
      forceLoadForResuming(Color);
    if (Binding.Depth)
      forceLoadForResuming(*Binding.Depth);
    if (Binding.Stencil)
      forceLoadForResuming(*Binding.Stencil);
  }
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->beginRendering(std::move(Binding));
}

VKAPI_ATTR void VKAPI_CALL vkCmdEndRenderingKHR(VkCommandBuffer commandBuffer) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)->endRenderPass();
}

// (roadmap L412) Thin core-named aliases: dynamic rendering is core in 1.3,
// below this driver's advertised `apiVersion` (1.4), so
// `dEQP-VK.api.version_check.entry_points` resolves these plain names
// through `vkGetDeviceProcAddr` too, not only the `KHR`-suffixed ones.
VKAPI_ATTR void VKAPI_CALL
vkCmdBeginRendering(VkCommandBuffer commandBuffer,
                    const VkRenderingInfo *pRenderingInfo) {
  feme::vulkan::vkCmdBeginRenderingKHR(commandBuffer, pRenderingInfo);
}

VKAPI_ATTR void VKAPI_CALL vkCmdEndRendering(VkCommandBuffer commandBuffer) {
  feme::vulkan::vkCmdEndRenderingKHR(commandBuffer);
}

VKAPI_ATTR void VKAPI_CALL vkCmdNextSubpass(VkCommandBuffer commandBuffer,
                                            VkSubpassContents) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)->nextSubpass();
}

VKAPI_ATTR void VKAPI_CALL vkCmdEndRenderPass(VkCommandBuffer commandBuffer) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)->endRenderPass();
}

// core VK_VERSION_1_2's `*RenderPass2` commands add only a `pNext`-chained
// depth/stencil resolve mode (unimplemented -- multisample depth/stencil
// resolve is roadmap V7) to their classic counterparts' begin/end
// semantics; this driver's own render-pass instance state
// (`vulkan::CommandBuffer::beginRenderPass`/`nextSubpass`/`endRenderPass`)
// already carries everything else either variant needs, so these three
// commands are pure signature adapters onto the exact same state machine.
VKAPI_ATTR void VKAPI_CALL vkCmdBeginRenderPass2(
    VkCommandBuffer commandBuffer,
    const VkRenderPassBeginInfo *pRenderPassBegin, const VkSubpassBeginInfo *) {
  feme::vulkan::vkCmdBeginRenderPass(commandBuffer, pRenderPassBegin,
                                     VK_SUBPASS_CONTENTS_INLINE);
}

VKAPI_ATTR void VKAPI_CALL vkCmdNextSubpass2(VkCommandBuffer commandBuffer,
                                             const VkSubpassBeginInfo *,
                                             const VkSubpassEndInfo *) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)->nextSubpass();
}

VKAPI_ATTR void VKAPI_CALL vkCmdEndRenderPass2(VkCommandBuffer commandBuffer,
                                               const VkSubpassEndInfo *) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)->endRenderPass();
}

VKAPI_ATTR void VKAPI_CALL vkCmdBindVertexBuffers(
    VkCommandBuffer commandBuffer, uint32_t firstBinding, uint32_t bindingCount,
    const VkBuffer *pBuffers, const VkDeviceSize *pOffsets) {
  std::vector<vulkan::Buffer *> Buffers;
  std::vector<VkDeviceSize> Offsets;
  Buffers.reserve(bindingCount);
  Offsets.reserve(bindingCount);
  for (uint32_t I = 0; I != bindingCount; ++I) {
    Buffers.push_back(fromHandle<vulkan::Buffer>(pBuffers[I]));
    Offsets.push_back(pOffsets ? pOffsets[I] : 0);
  }
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->bindVertexBuffers(firstBinding, std::move(Buffers), std::move(Offsets));
}

// (roadmap C4c) `vkCmdBindVertexBuffers2EXT`: `VK_EXT_extended_dynamic_
// state`'s last state, VERTEX_INPUT_BINDING_STRIDE, is only reachable
// through this call's optional `pStrides` (there is no separate
// `vkCmdSetVertexInputBindingStride*` command). `pSizes` is not modeled --
// this ICD tracks no notion of a vertex buffer's bound "range" narrower
// than its own size, matching `vkCmdBindVertexBuffers`' pre-existing scope.
VKAPI_ATTR void VKAPI_CALL vkCmdBindVertexBuffers2EXT(
    VkCommandBuffer commandBuffer, uint32_t firstBinding, uint32_t bindingCount,
    const VkBuffer *pBuffers, const VkDeviceSize *pOffsets,
    const VkDeviceSize * /*pSizes*/, const VkDeviceSize *pStrides) {
  std::vector<vulkan::Buffer *> Buffers;
  std::vector<VkDeviceSize> Offsets;
  std::vector<VkDeviceSize> Strides;
  Buffers.reserve(bindingCount);
  Offsets.reserve(bindingCount);
  if (pStrides)
    Strides.reserve(bindingCount);
  for (uint32_t I = 0; I != bindingCount; ++I) {
    Buffers.push_back(fromHandle<vulkan::Buffer>(pBuffers[I]));
    Offsets.push_back(pOffsets ? pOffsets[I] : 0);
    if (pStrides)
      Strides.push_back(pStrides[I]);
  }
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->bindVertexBuffers(firstBinding, std::move(Buffers), std::move(Offsets),
                          std::move(Strides));
}

// (roadmap L412) Core in 1.3, below this driver's advertised `apiVersion`.
VKAPI_ATTR void VKAPI_CALL vkCmdBindVertexBuffers2(
    VkCommandBuffer commandBuffer, uint32_t firstBinding, uint32_t bindingCount,
    const VkBuffer *pBuffers, const VkDeviceSize *pOffsets,
    const VkDeviceSize *pSizes, const VkDeviceSize *pStrides) {
  feme::vulkan::vkCmdBindVertexBuffers2EXT(commandBuffer, firstBinding, bindingCount,
                                           pBuffers, pOffsets, pSizes, pStrides);
}

VKAPI_ATTR void VKAPI_CALL vkCmdBindIndexBuffer(VkCommandBuffer commandBuffer,
                                                VkBuffer buffer,
                                                VkDeviceSize offset,
                                                VkIndexType indexType) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->bindIndexBuffer(fromHandle<vulkan::Buffer>(buffer), offset, indexType);
}

// (Roadmap E5) `vkCmdBindIndexBuffer2`: the same bind as
// `vkCmdBindIndexBuffer` above, plus a `size` bounding how much of the
// buffer past `offset` is actually readable -- sharing every other piece
// of `bindIndexBuffer`'s state and `runDraw`/`validateDrawFetchBounds`'s
// bounds checking, minus `vkCmdBindIndexBuffer`'s "the rest of the
// buffer" assumption (`VK_WHOLE_SIZE` still means exactly that).
VKAPI_ATTR void VKAPI_CALL vkCmdBindIndexBuffer2(VkCommandBuffer commandBuffer,
                                                 VkBuffer buffer,
                                                 VkDeviceSize offset,
                                                 VkDeviceSize size,
                                                 VkIndexType indexType) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->bindIndexBuffer(fromHandle<vulkan::Buffer>(buffer), offset, indexType,
                        size);
}

// Shared implementation for
// `vkCmdSetViewport`/`vkCmdSetViewportWithCount{,EXT}` (roadmap C4c/H3):
// factored out of the `VKAPI_CALL` entry points below so that
// `vkCmdSetViewportWithCount` doesn't need to call `vkCmdSetViewport` by its
// unqualified name, which is ambiguous against `vulkan/vulkan_core.h`'s own
// extern "C" declaration of the same name.
static void setViewportImpl(VkCommandBuffer commandBuffer,
                            uint32_t firstViewport, uint32_t viewportCount,
                            const VkViewport *pViewports) {
  auto *Cmd = fromHandle<vulkan::CommandBuffer>(commandBuffer);
  const PhysicalDeviceInfo *Info = Cmd->getPhysicalDeviceInfo();
  if (!Info || viewportCount == 0 || !pViewports)
    return;
  uint32_t MaxViewports = Info->Properties.limits.maxViewports;
  if (firstViewport >= MaxViewports ||
      viewportCount > MaxViewports - firstViewport)
    return;
  Cmd->setViewports(firstViewport,
                    llvm::ArrayRef<VkViewport>(pViewports, viewportCount));
}

// Shared implementation for `vkCmdSetScissor`/`vkCmdSetScissorWithCount{,EXT}`;
// see `setViewportImpl`'s comment above for why this is factored out.
static void setScissorImpl(VkCommandBuffer commandBuffer, uint32_t firstScissor,
                           uint32_t scissorCount, const VkRect2D *pScissors) {
  auto *Cmd = fromHandle<vulkan::CommandBuffer>(commandBuffer);
  const PhysicalDeviceInfo *Info = Cmd->getPhysicalDeviceInfo();
  if (!Info || scissorCount == 0 || !pScissors)
    return;
  uint32_t MaxScissors = Info->Properties.limits.maxViewports;
  if (firstScissor >= MaxScissors || scissorCount > MaxScissors - firstScissor)
    return;
  Cmd->setScissors(firstScissor,
                   llvm::ArrayRef<VkRect2D>(pScissors, scissorCount));
}

VKAPI_ATTR void VKAPI_CALL vkCmdSetViewport(VkCommandBuffer commandBuffer,
                                            uint32_t firstViewport,
                                            uint32_t viewportCount,
                                            const VkViewport *pViewports) {
  setViewportImpl(commandBuffer, firstViewport, viewportCount, pViewports);
}

VKAPI_ATTR void VKAPI_CALL vkCmdSetScissor(VkCommandBuffer commandBuffer,
                                           uint32_t firstScissor,
                                           uint32_t scissorCount,
                                           const VkRect2D *pScissors) {
  setScissorImpl(commandBuffer, firstScissor, scissorCount, pScissors);
}

// (roadmap C4c/H3) `vkCmdSetViewportWithCount{,EXT}`/
// `vkCmdSetScissorWithCount{,EXT}`: the "with count" spellings reset the
// whole viewport/scissor array starting at element 0, unlike `vkCmdSetViewport`
// /`vkCmdSetScissor`'s partial update.
VKAPI_ATTR void VKAPI_CALL
vkCmdSetViewportWithCount(VkCommandBuffer commandBuffer, uint32_t viewportCount,
                          const VkViewport *pViewports) {
  setViewportImpl(commandBuffer, /*firstViewport=*/0, viewportCount,
                  pViewports);
}

VKAPI_ATTR void VKAPI_CALL vkCmdSetViewportWithCountEXT(
    VkCommandBuffer commandBuffer, uint32_t viewportCount,
    const VkViewport *pViewports) {
  setViewportImpl(commandBuffer, /*firstViewport=*/0, viewportCount,
                  pViewports);
}

VKAPI_ATTR void VKAPI_CALL
vkCmdSetScissorWithCount(VkCommandBuffer commandBuffer, uint32_t scissorCount,
                         const VkRect2D *pScissors) {
  setScissorImpl(commandBuffer, /*firstScissor=*/0, scissorCount, pScissors);
}

VKAPI_ATTR void VKAPI_CALL
vkCmdSetScissorWithCountEXT(VkCommandBuffer commandBuffer,
                            uint32_t scissorCount, const VkRect2D *pScissors) {
  setScissorImpl(commandBuffer, /*firstScissor=*/0, scissorCount, pScissors);
}

VKAPI_ATTR void VKAPI_CALL vkCmdSetBlendConstants(
    VkCommandBuffer commandBuffer, const float blendConstants[4]) {
  std::array<float, 4> Constants{blendConstants[0], blendConstants[1],
                                 blendConstants[2], blendConstants[3]};
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->setBlendConstants(Constants);
}

VKAPI_ATTR void VKAPI_CALL
vkCmdSetStencilReference(VkCommandBuffer commandBuffer,
                         VkStencilFaceFlags faceMask, uint32_t reference) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->setStencilState(RecordedCommand::Kind::SetStencilReference, faceMask,
                        reference);
}

VKAPI_ATTR void VKAPI_CALL
vkCmdSetStencilCompareMask(VkCommandBuffer commandBuffer,
                           VkStencilFaceFlags faceMask, uint32_t compareMask) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->setStencilState(RecordedCommand::Kind::SetStencilCompareMask, faceMask,
                        compareMask);
}

VKAPI_ATTR void VKAPI_CALL
vkCmdSetStencilWriteMask(VkCommandBuffer commandBuffer,
                         VkStencilFaceFlags faceMask, uint32_t writeMask) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->setStencilState(RecordedCommand::Kind::SetStencilWriteMask, faceMask,
                        writeMask);
}

// (roadmap C4c) `VK_EXT_extended_dynamic_state`'s `vkCmdSetCullModeEXT`/
// `vkCmdSetFrontFaceEXT`: both already have a fully-implemented static
// path (`CullMode`/`FrontFace` in `feme::graphics::RasterState`), so
// making them dynamic needs no new rasterizer machinery, unlike the
// topology/dual-source-blend gaps this milestone's own status note
// documents as still needing it.
VKAPI_ATTR void VKAPI_CALL vkCmdSetCullModeEXT(VkCommandBuffer commandBuffer,
                                               VkCullModeFlags cullMode) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)->setCullMode(cullMode);
}

VKAPI_ATTR void VKAPI_CALL vkCmdSetFrontFaceEXT(VkCommandBuffer commandBuffer,
                                                VkFrontFace frontFace) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)->setFrontFace(frontFace);
}

// (roadmap C4c) `vkCmdSetDepthTestEnableEXT`/`vkCmdSetDepthWriteEnableEXT`/
// `vkCmdSetDepthCompareOpEXT`/`vkCmdSetDepthBoundsTestEnableEXT`: the
// remaining `VK_EXT_extended_dynamic_state` states with an existing static
// path (or, for depth bounds, a feature this ICD never advertises as
// enabled -- see `DynamicStateBits`'s comment).
VKAPI_ATTR void VKAPI_CALL vkCmdSetDepthTestEnableEXT(
    VkCommandBuffer commandBuffer, VkBool32 depthTestEnable) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->setDepthBool(RecordedCommand::Kind::SetDepthTestEnable,
                     depthTestEnable);
}

VKAPI_ATTR void VKAPI_CALL vkCmdSetDepthWriteEnableEXT(
    VkCommandBuffer commandBuffer, VkBool32 depthWriteEnable) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->setDepthBool(RecordedCommand::Kind::SetDepthWriteEnable,
                     depthWriteEnable);
}

VKAPI_ATTR void VKAPI_CALL vkCmdSetDepthCompareOpEXT(
    VkCommandBuffer commandBuffer, VkCompareOp depthCompareOp) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->setDepthCompareOp(depthCompareOp);
}

VKAPI_ATTR void VKAPI_CALL vkCmdSetDepthBoundsTestEnableEXT(
    VkCommandBuffer commandBuffer, VkBool32 depthBoundsTestEnable) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->setDepthBool(RecordedCommand::Kind::SetDepthBoundsTestEnable,
                     depthBoundsTestEnable);
}

VKAPI_ATTR void VKAPI_CALL vkCmdSetDepthBiasEnable(
    VkCommandBuffer commandBuffer, VkBool32 depthBiasEnable) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->setDepthBool(RecordedCommand::Kind::SetDepthBiasEnable,
                     depthBiasEnable);
}

VKAPI_ATTR void VKAPI_CALL vkCmdSetRasterizerDiscardEnable(
    VkCommandBuffer commandBuffer, VkBool32 rasterizerDiscardEnable) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->setDepthBool(RecordedCommand::Kind::SetRasterizerDiscardEnable,
                     rasterizerDiscardEnable);
}

VKAPI_ATTR void VKAPI_CALL vkCmdSetPrimitiveRestartEnable(
    VkCommandBuffer commandBuffer, VkBool32 primitiveRestartEnable) {
  fromHandle<vulkan::CommandBuffer>(
      commandBuffer)
      ->setDepthBool(RecordedCommand::Kind::SetPrimitiveRestartEnable,
                     primitiveRestartEnable);
}

// (roadmap C4c) `vkCmdSetStencilTestEnableEXT`/`vkCmdSetStencilOpEXT`: the
// last two `VK_EXT_extended_dynamic_state` states, both already fully
// implemented statically (`StencilState`).
VKAPI_ATTR void VKAPI_CALL vkCmdSetStencilTestEnableEXT(
    VkCommandBuffer commandBuffer, VkBool32 stencilTestEnable) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->setStencilTestEnable(stencilTestEnable);
}

VKAPI_ATTR void VKAPI_CALL vkCmdSetStencilOpEXT(VkCommandBuffer commandBuffer,
                                                VkStencilFaceFlags faceMask,
                                                VkStencilOp failOp,
                                                VkStencilOp passOp,
                                                VkStencilOp depthFailOp,
                                                VkCompareOp compareOp) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->setStencilOp(faceMask, failOp, passOp, depthFailOp, compareOp);
}

// (roadmap C4c) `vkCmdSetPrimitiveTopologyEXT`: the last
// `VK_EXT_extended_dynamic_state` state with an existing static path
// (restricted to the triangle class this executor already implements --
// see `DynamicStateBits`'s comment on `DynamicStatePrimitiveTopology`).
VKAPI_ATTR void VKAPI_CALL vkCmdSetPrimitiveTopologyEXT(
    VkCommandBuffer commandBuffer, VkPrimitiveTopology primitiveTopology) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->setPrimitiveTopology(primitiveTopology);
}

// (roadmap L412) Thin core-named aliases: all nine
// `VK_EXT_extended_dynamic_state` commands above are core in 1.3, below
// this driver's advertised `apiVersion` (1.4), so
// `dEQP-VK.api.version_check.entry_points` resolves each plain name
// through `vkGetDeviceProcAddr` too, not only the `EXT`-suffixed one.
VKAPI_ATTR void VKAPI_CALL vkCmdSetCullMode(VkCommandBuffer commandBuffer,
                                            VkCullModeFlags cullMode) {
  feme::vulkan::vkCmdSetCullModeEXT(commandBuffer, cullMode);
}

VKAPI_ATTR void VKAPI_CALL vkCmdSetFrontFace(VkCommandBuffer commandBuffer,
                                             VkFrontFace frontFace) {
  feme::vulkan::vkCmdSetFrontFaceEXT(commandBuffer, frontFace);
}

VKAPI_ATTR void VKAPI_CALL
vkCmdSetDepthTestEnable(VkCommandBuffer commandBuffer,
                       VkBool32 depthTestEnable) {
  feme::vulkan::vkCmdSetDepthTestEnableEXT(commandBuffer, depthTestEnable);
}

VKAPI_ATTR void VKAPI_CALL
vkCmdSetDepthWriteEnable(VkCommandBuffer commandBuffer,
                        VkBool32 depthWriteEnable) {
  feme::vulkan::vkCmdSetDepthWriteEnableEXT(commandBuffer, depthWriteEnable);
}

VKAPI_ATTR void VKAPI_CALL
vkCmdSetDepthCompareOp(VkCommandBuffer commandBuffer,
                      VkCompareOp depthCompareOp) {
  feme::vulkan::vkCmdSetDepthCompareOpEXT(commandBuffer, depthCompareOp);
}

VKAPI_ATTR void VKAPI_CALL
vkCmdSetDepthBoundsTestEnable(VkCommandBuffer commandBuffer,
                             VkBool32 depthBoundsTestEnable) {
  feme::vulkan::vkCmdSetDepthBoundsTestEnableEXT(commandBuffer, depthBoundsTestEnable);
}

VKAPI_ATTR void VKAPI_CALL
vkCmdSetStencilTestEnable(VkCommandBuffer commandBuffer,
                         VkBool32 stencilTestEnable) {
  feme::vulkan::vkCmdSetStencilTestEnableEXT(commandBuffer, stencilTestEnable);
}

VKAPI_ATTR void VKAPI_CALL vkCmdSetStencilOp(
    VkCommandBuffer commandBuffer, VkStencilFaceFlags faceMask,
    VkStencilOp failOp, VkStencilOp passOp, VkStencilOp depthFailOp,
    VkCompareOp compareOp) {
  feme::vulkan::vkCmdSetStencilOpEXT(commandBuffer, faceMask, failOp, passOp,
                                     depthFailOp, compareOp);
}

VKAPI_ATTR void VKAPI_CALL
vkCmdSetPrimitiveTopology(VkCommandBuffer commandBuffer,
                         VkPrimitiveTopology primitiveTopology) {
  feme::vulkan::vkCmdSetPrimitiveTopologyEXT(commandBuffer, primitiveTopology);
}

// Four more core commands this ICD must at least resolve (found missing
// entirely -- a segfault through a null device-dispatch-table entry, the
// same root cause as the vkTrimCommandPool/vkCreateRenderPass2/
// vkCreateDescriptorUpdateTemplate fixes -- by the Vulkan-CTS run's
// `dEQP-VK.dynamic_state.*` group). Each is legal to call regardless of
// the currently bound pipeline's state, but only has an observable effect
// when that pipeline both enables the corresponding fixed-function state
// *and* declares it dynamic. `vkCmdSetLineWidth` (roadmap F5) and
// `vkCmdSetDepthBias`/`vkCmdSetDepthBounds` (roadmap H7d) have all since
// grown real static paths and are wired below; only `vkCmdSetDeviceMask`
// remains a genuine architectural no-op, since this ICD exposes exactly
// one physical device for it to ever mask out.
// (roadmap F5) `vkCmdSetLineWidth`: `VK_DYNAMIC_STATE_LINE_WIDTH` already
// has a real static path (`RasterState::LineWidth`), so making it dynamic
// is the same "read from the per-draw snapshot" pattern
// `vkCmdSetCullModeEXT` above already uses, not a new rasterizer
// feature.
VKAPI_ATTR void VKAPI_CALL vkCmdSetLineWidth(VkCommandBuffer commandBuffer,
                                             float lineWidth) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)->setLineWidth(lineWidth);
}

// (roadmap F5) `VK_KHR_line_rasterization`'s one command:
// `VK_DYNAMIC_STATE_LINE_STIPPLE_KHR`'s payload, the same "read from the
// per-draw snapshot" pattern `vkCmdSetLineWidth` above already uses.
VKAPI_ATTR void VKAPI_CALL vkCmdSetLineStippleKHR(VkCommandBuffer commandBuffer,
                                                  uint32_t lineStippleFactor,
                                                  uint16_t lineStipplePattern) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->setLineStipple(lineStippleFactor, lineStipplePattern);
}

// (roadmap L412) Core in 1.4 (this driver's advertised `apiVersion`), so
// the plain name needs its own table entry too.
VKAPI_ATTR void VKAPI_CALL
vkCmdSetLineStipple(VkCommandBuffer commandBuffer, uint32_t lineStippleFactor,
                    uint16_t lineStipplePattern) {
  feme::vulkan::vkCmdSetLineStippleKHR(commandBuffer, lineStippleFactor,
                                       lineStipplePattern);
}

// (roadmap F8) `VK_KHR_dynamic_rendering_local_read`'s
// `vkCmdSetRenderingAttachmentLocations`: a null `pColorAttachmentLocations`
// is the identity-mapping default (see `VkRenderingAttachmentLocationInfo`'s
// own spec text), captured here as an empty vector rather than a
// `colorAttachmentCount`-sized identity array, so `CommandBuffer::
// setRenderingAttachmentLocations`'s caller can tell "explicitly reset to
// identity" from "never called" apart if it ever needs to (it does not
// today, but an empty vector costs nothing extra to keep either way).
VKAPI_ATTR void VKAPI_CALL vkCmdSetRenderingAttachmentLocations(
    VkCommandBuffer commandBuffer,
    const VkRenderingAttachmentLocationInfo *pLocationInfo) {
  std::vector<uint32_t> Locations;
  if (pLocationInfo->pColorAttachmentLocations)
    Locations.assign(pLocationInfo->pColorAttachmentLocations,
                     pLocationInfo->pColorAttachmentLocations +
                         pLocationInfo->colorAttachmentCount);
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->setRenderingAttachmentLocations(std::move(Locations));
}

// (roadmap F8) `VK_KHR_dynamic_rendering_local_read`'s
// `vkCmdSetRenderingInputAttachmentIndices`: like the command above, a null
// `pColorAttachmentInputIndices` is captured as an empty vector (the
// identity-mapping default); `pDepthInputAttachmentIndex`/
// `pStencilInputAttachmentIndex` are each read into an `optional`,
// distinguishing a null pointer ("no `InputAttachmentIndex` decoration")
// from a pointed-to value (which may itself be `VK_ATTACHMENT_UNUSED`) --
// see `CommandBuffer::setRenderingInputAttachmentIndices`'s own comment.
VKAPI_ATTR void VKAPI_CALL vkCmdSetRenderingInputAttachmentIndices(
    VkCommandBuffer commandBuffer,
    const VkRenderingInputAttachmentIndexInfo *pInputAttachmentIndexInfo) {
  std::vector<uint32_t> ColorIndices;
  if (pInputAttachmentIndexInfo->pColorAttachmentInputIndices)
    ColorIndices.assign(
        pInputAttachmentIndexInfo->pColorAttachmentInputIndices,
        pInputAttachmentIndexInfo->pColorAttachmentInputIndices +
            pInputAttachmentIndexInfo->colorAttachmentCount);
  std::optional<uint32_t> DepthIndex;
  if (pInputAttachmentIndexInfo->pDepthInputAttachmentIndex)
    DepthIndex = *pInputAttachmentIndexInfo->pDepthInputAttachmentIndex;
  std::optional<uint32_t> StencilIndex;
  if (pInputAttachmentIndexInfo->pStencilInputAttachmentIndex)
    StencilIndex = *pInputAttachmentIndexInfo->pStencilInputAttachmentIndex;
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->setRenderingInputAttachmentIndices(std::move(ColorIndices), DepthIndex,
                                           StencilIndex);
}

// (roadmap H7d) `vkCmdSetDepthBias`: `VK_DYNAMIC_STATE_DEPTH_BIAS` already
// has a real static path (`RasterState::DepthBias*`), so making it dynamic
// is the same "read from the per-draw snapshot" pattern `vkCmdSetLineWidth`
// above already uses.
VKAPI_ATTR void VKAPI_CALL
vkCmdSetDepthBias(VkCommandBuffer commandBuffer, float depthBiasConstantFactor,
                  float depthBiasClamp, float depthBiasSlopeFactor) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->setDepthBias(depthBiasConstantFactor, depthBiasClamp,
                    depthBiasSlopeFactor);
}

// (roadmap H7d) `vkCmdSetDepthBounds`: `VK_DYNAMIC_STATE_DEPTH_BOUNDS`
// already has a real static path (`DepthState::Min`/`MaxDepthBounds`), the
// same "read from the per-draw snapshot" pattern as above.
VKAPI_ATTR void VKAPI_CALL vkCmdSetDepthBounds(VkCommandBuffer commandBuffer,
                                               float minDepthBounds,
                                               float maxDepthBounds) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->setDepthBounds(minDepthBounds, maxDepthBounds);
}

VKAPI_ATTR void VKAPI_CALL vkCmdSetDeviceMask(VkCommandBuffer, uint32_t) {}

VKAPI_ATTR void VKAPI_CALL vkCmdDraw(VkCommandBuffer commandBuffer,
                                     uint32_t vertexCount,
                                     uint32_t instanceCount,
                                     uint32_t firstVertex,
                                     uint32_t firstInstance) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->draw(vertexCount, instanceCount, firstVertex, firstInstance);
}

VKAPI_ATTR void VKAPI_CALL vkCmdDrawIndexed(
    VkCommandBuffer commandBuffer, uint32_t indexCount, uint32_t instanceCount,
    uint32_t firstIndex, int32_t vertexOffset, uint32_t firstInstance) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->drawIndexed(indexCount, instanceCount, firstIndex, vertexOffset,
                    firstInstance);
}

VKAPI_ATTR void VKAPI_CALL vkCmdClearColorImage(
    VkCommandBuffer commandBuffer, VkImage image, VkImageLayout,
    const VkClearColorValue *pColor, uint32_t rangeCount,
    const VkImageSubresourceRange *pRanges) {
  VkClearValue Value{};
  Value.color = *pColor;
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->clearImage(
          RecordedCommand::Kind::ClearColorImage, fromHandle<Image>(image),
          Value,
          std::vector<VkImageSubresourceRange>(pRanges, pRanges + rangeCount));
}

VKAPI_ATTR void VKAPI_CALL vkCmdClearDepthStencilImage(
    VkCommandBuffer commandBuffer, VkImage image, VkImageLayout,
    const VkClearDepthStencilValue *pDepthStencil, uint32_t rangeCount,
    const VkImageSubresourceRange *pRanges) {
  VkClearValue Value{};
  Value.depthStencil = *pDepthStencil;
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->clearImage(
          RecordedCommand::Kind::ClearDepthStencilImage,
          fromHandle<Image>(image), Value,
          std::vector<VkImageSubresourceRange>(pRanges, pRanges + rangeCount));
}

VKAPI_ATTR void VKAPI_CALL
vkCmdClearAttachments(VkCommandBuffer commandBuffer, uint32_t attachmentCount,
                      const VkClearAttachment *pAttachments, uint32_t rectCount,
                      const VkClearRect *pRects) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->clearAttachments(std::vector<VkClearAttachment>(
                             pAttachments, pAttachments + attachmentCount),
                         std::vector<VkClearRect>(pRects, pRects + rectCount));
}

VKAPI_ATTR void VKAPI_CALL vkCmdBlitImage(VkCommandBuffer commandBuffer,
                                          VkImage srcImage, VkImageLayout,
                                          VkImage dstImage, VkImageLayout,
                                          uint32_t regionCount,
                                          const VkImageBlit *pRegions,
                                          VkFilter filter) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->blitImage(fromHandle<Image>(srcImage), fromHandle<Image>(dstImage),
                  std::vector<VkImageBlit>(pRegions, pRegions + regionCount),
                  filter);
}

VKAPI_ATTR void VKAPI_CALL vkCmdResolveImage(VkCommandBuffer commandBuffer,
                                             VkImage srcImage, VkImageLayout,
                                             VkImage dstImage, VkImageLayout,
                                             uint32_t regionCount,
                                             const VkImageResolve *pRegions) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->resolveImage(
          fromHandle<Image>(srcImage), fromHandle<Image>(dstImage),
          std::vector<VkImageResolve>(pRegions, pRegions + regionCount));
}

VKAPI_ATTR void VKAPI_CALL vkCmdBlitImage2(
    VkCommandBuffer commandBuffer, const VkBlitImageInfo2 *pBlitImageInfo) {
  std::vector<VkImageBlit> Regions;
  Regions.reserve(pBlitImageInfo->regionCount);
  for (uint32_t I = 0; I < pBlitImageInfo->regionCount; ++I) {
    const VkImageBlit2 &R = pBlitImageInfo->pRegions[I];
    Regions.push_back(VkImageBlit{R.srcSubresource,
                                  {R.srcOffsets[0], R.srcOffsets[1]},
                                  R.dstSubresource,
                                  {R.dstOffsets[0], R.dstOffsets[1]}});
  }
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->blitImage(fromHandle<Image>(pBlitImageInfo->srcImage),
                  fromHandle<Image>(pBlitImageInfo->dstImage),
                  std::move(Regions), pBlitImageInfo->filter);
}

VKAPI_ATTR void VKAPI_CALL
vkCmdResolveImage2(VkCommandBuffer commandBuffer,
                   const VkResolveImageInfo2 *pResolveImageInfo) {
  std::vector<VkImageResolve> Regions;
  Regions.reserve(pResolveImageInfo->regionCount);
  for (uint32_t I = 0; I < pResolveImageInfo->regionCount; ++I) {
    const VkImageResolve2 &R = pResolveImageInfo->pRegions[I];
    Regions.push_back(VkImageResolve{R.srcSubresource, R.srcOffset,
                                     R.dstSubresource, R.dstOffset, R.extent});
  }
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->resolveImage(fromHandle<Image>(pResolveImageInfo->srcImage),
                     fromHandle<Image>(pResolveImageInfo->dstImage),
                     std::move(Regions));
}

VKAPI_ATTR void VKAPI_CALL vkCmdDrawIndirect(VkCommandBuffer commandBuffer,
                                             VkBuffer buffer,
                                             VkDeviceSize offset,
                                             uint32_t drawCount,
                                             uint32_t stride) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->drawIndirect(RecordedCommand::Kind::DrawIndirect,
                     fromHandle<vulkan::Buffer>(buffer), offset, drawCount,
                     stride);
}

VKAPI_ATTR void VKAPI_CALL vkCmdDrawIndexedIndirect(
    VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset,
    uint32_t drawCount, uint32_t stride) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->drawIndirect(RecordedCommand::Kind::DrawIndexedIndirect,
                     fromHandle<vulkan::Buffer>(buffer), offset, drawCount,
                     stride);
}

// (roadmap K6h) `VK_KHR_draw_indirect_count`'s two commands, promoted to
// Vulkan 1.2 core: like `vkCmdDrawIndirect`/`vkCmdDrawIndexedIndirect`
// above, but the real draw count is read from `countBuffer` at execution
// time (capped at `maxDrawCount`) rather than supplied directly, mirroring
// `vkCmdDrawMeshTasksIndirectCountEXT`'s own count-buffer shape.
VKAPI_ATTR void VKAPI_CALL vkCmdDrawIndirectCount(
    VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset,
    VkBuffer countBuffer, VkDeviceSize countBufferOffset,
    uint32_t maxDrawCount, uint32_t stride) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->drawIndirectCount(RecordedCommand::Kind::DrawIndirectCount,
                         fromHandle<vulkan::Buffer>(buffer), offset,
                         fromHandle<vulkan::Buffer>(countBuffer),
                         countBufferOffset, maxDrawCount, stride);
}

VKAPI_ATTR void VKAPI_CALL vkCmdDrawIndexedIndirectCount(
    VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset,
    VkBuffer countBuffer, VkDeviceSize countBufferOffset,
    uint32_t maxDrawCount, uint32_t stride) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->drawIndirectCount(RecordedCommand::Kind::DrawIndexedIndirectCount,
                         fromHandle<vulkan::Buffer>(buffer), offset,
                         fromHandle<vulkan::Buffer>(countBuffer),
                         countBufferOffset, maxDrawCount, stride);
}

// (roadmap H6f) `VK_EXT_mesh_shader`'s three draw commands: direct,
// indirect, and indirect-with-count, mirroring `vkCmdDraw`/`vkCmdDrawIndirect`
// exactly, but dispatching a mesh (or, with a bound task stage, task)
// workgroup shape instead of fetching vertices/indices -- both funnel into
// the same `runMeshDraw`/`executeDraws` path `vkCmdDraw*` already uses
// (`CommandBuffer.cpp`'s `runPreparedDraw`).
VKAPI_ATTR void VKAPI_CALL vkCmdDrawMeshTasksEXT(VkCommandBuffer commandBuffer,
                                                 uint32_t groupCountX,
                                                 uint32_t groupCountY,
                                                 uint32_t groupCountZ) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->drawMeshTasks(groupCountX, groupCountY, groupCountZ);
}

VKAPI_ATTR void VKAPI_CALL vkCmdDrawMeshTasksIndirectEXT(
    VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset,
    uint32_t drawCount, uint32_t stride) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->drawMeshTasksIndirect(fromHandle<vulkan::Buffer>(buffer), offset,
                             drawCount, stride);
}

VKAPI_ATTR void VKAPI_CALL vkCmdDrawMeshTasksIndirectCountEXT(
    VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset,
    VkBuffer countBuffer, VkDeviceSize countBufferOffset,
    uint32_t maxDrawCount, uint32_t stride) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->drawMeshTasksIndirectCount(
          fromHandle<vulkan::Buffer>(buffer), offset,
          fromHandle<vulkan::Buffer>(countBuffer), countBufferOffset,
          maxDrawCount, stride);
}

// (roadmap H21b) `VK_EXT_transform_feedback`'s own commands -- see
// EntryPoints.h's own comment above their declarations for this row's
// scope (registered, not yet advertised).
VKAPI_ATTR void VKAPI_CALL vkCmdBindTransformFeedbackBuffersEXT(
    VkCommandBuffer commandBuffer, uint32_t firstBinding, uint32_t bindingCount,
    const VkBuffer *pBuffers, const VkDeviceSize *pOffsets,
    const VkDeviceSize *pSizes) {
  std::vector<vulkan::Buffer *> Buffers;
  std::vector<VkDeviceSize> Offsets;
  std::vector<VkDeviceSize> Sizes;
  Buffers.reserve(bindingCount);
  Offsets.reserve(bindingCount);
  if (pSizes)
    Sizes.reserve(bindingCount);
  for (uint32_t I = 0; I != bindingCount; ++I) {
    Buffers.push_back(fromHandle<vulkan::Buffer>(pBuffers[I]));
    Offsets.push_back(pOffsets[I]);
    if (pSizes)
      Sizes.push_back(pSizes[I]);
  }
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->bindTransformFeedbackBuffers(firstBinding, std::move(Buffers),
                                     std::move(Offsets), std::move(Sizes));
}

/// Shared by `vkCmdBeginTransformFeedbackEXT`/`vkCmdEndTransformFeedbackEXT`:
/// both take the same `firstCounterBuffer`/`counterBufferCount`/
/// `pCounterBuffers`/`pCounterBufferOffsets` argument shape, with `either`
/// possibly null (no counter buffers named at all -- every stream implicitly
/// resumes from/writes back to nowhere).
std::pair<std::vector<vulkan::Buffer *>, std::vector<VkDeviceSize>>
readTransformFeedbackCounterBuffers(uint32_t counterBufferCount,
                                    const VkBuffer *pCounterBuffers,
                                    const VkDeviceSize *pCounterBufferOffsets) {
  std::vector<vulkan::Buffer *> Buffers;
  std::vector<VkDeviceSize> Offsets;
  if (!pCounterBuffers)
    return {std::move(Buffers), std::move(Offsets)};
  Buffers.reserve(counterBufferCount);
  Offsets.reserve(counterBufferCount);
  for (uint32_t I = 0; I != counterBufferCount; ++I) {
    Buffers.push_back(fromHandle<vulkan::Buffer>(pCounterBuffers[I]));
    Offsets.push_back(pCounterBufferOffsets ? pCounterBufferOffsets[I] : 0);
  }
  return {std::move(Buffers), std::move(Offsets)};
}

VKAPI_ATTR void VKAPI_CALL vkCmdBeginTransformFeedbackEXT(
    VkCommandBuffer commandBuffer, uint32_t firstCounterBuffer,
    uint32_t counterBufferCount, const VkBuffer *pCounterBuffers,
    const VkDeviceSize *pCounterBufferOffsets) {
  auto [Buffers, Offsets] = readTransformFeedbackCounterBuffers(
      counterBufferCount, pCounterBuffers, pCounterBufferOffsets);
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->beginTransformFeedback(firstCounterBuffer, std::move(Buffers),
                               std::move(Offsets));
}

VKAPI_ATTR void VKAPI_CALL vkCmdEndTransformFeedbackEXT(
    VkCommandBuffer commandBuffer, uint32_t firstCounterBuffer,
    uint32_t counterBufferCount, const VkBuffer *pCounterBuffers,
    const VkDeviceSize *pCounterBufferOffsets) {
  auto [Buffers, Offsets] = readTransformFeedbackCounterBuffers(
      counterBufferCount, pCounterBuffers, pCounterBufferOffsets);
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->endTransformFeedback(firstCounterBuffer, std::move(Buffers),
                             std::move(Offsets));
}

// (roadmap H21b) `index` selects which geometry-shader-output stream the
// query counts. For the still-unimplemented `VK_QUERY_TYPE_TRANSFORM_
// FEEDBACK_STREAM_EXT` query type it remains accepted but ignored here.
// (Roadmap H21d) `VK_QUERY_TYPE_PRIMITIVES_GENERATED_EXT` shares these same
// entry points, and *does* use `index` -- it is threaded through to
// `beginQuery` (`Cmd.Count[1]`, see `RecordedCommand`'s own comment) so
// `accumulatePipelineStats` (`CommandBuffer.cpp`) can route each query to
// its own requested stream's primitive count instead of always
// `ClippingInvocations`'s single (stream-0) value.
VKAPI_ATTR void VKAPI_CALL
vkCmdBeginQueryIndexedEXT(VkCommandBuffer commandBuffer, VkQueryPool queryPool,
                          uint32_t query, VkQueryControlFlags, uint32_t index) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->beginQuery(fromHandle<QueryPool>(queryPool), query, index);
}

// `vkCmdEndQueryIndexedEXT`'s own `index` needs no payload here: ending a
// query only needs its pool+query-index identity to find the matching
// `ActivePipelineStatsQuery`/`ActiveOcclusionQuery` entry `beginQuery`
// already recorded (stream included), so it is accepted but unused, same
// as the unimplemented `TRANSFORM_FEEDBACK_STREAM_EXT` case above.
VKAPI_ATTR void VKAPI_CALL
vkCmdEndQueryIndexedEXT(VkCommandBuffer commandBuffer, VkQueryPool queryPool,
                        uint32_t query, uint32_t) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->endQuery(fromHandle<QueryPool>(queryPool), query);
}

VKAPI_ATTR void VKAPI_CALL vkCmdDrawIndirectByteCountEXT(
    VkCommandBuffer commandBuffer, uint32_t instanceCount,
    uint32_t firstInstance, VkBuffer counterBuffer,
    VkDeviceSize counterBufferOffset, uint32_t counterOffset,
    uint32_t vertexStride) {
  fromHandle<vulkan::CommandBuffer>(commandBuffer)
      ->drawIndirectByteCount(instanceCount, firstInstance,
                              fromHandle<vulkan::Buffer>(counterBuffer),
                              counterBufferOffset, counterOffset, vertexStride);
}

} // namespace feme::vulkan
