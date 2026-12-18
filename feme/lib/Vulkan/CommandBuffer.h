//===- CommandBuffer.h - VkCommandPool/VkCommandBuffer ------------*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The command-buffer object model (see "Command Buffers" in
// feme/docs/FeMeVulkanDesign.md). V1 restricted the command set to bind
// compute pipeline, dispatch, dispatch base, and dispatch indirect; V2
// ("Storage buffers and descriptors") adds bind descriptor sets (with
// dynamic offsets), buffer copy/fill/update, and pipeline barriers. V3
// ("Uniform data, push constants, and synchronization") adds push
// constants, events, query pools, and secondary command buffers. V5
// ("Images and sampling") adds `vkCmdCopyBufferToImage`/
// `vkCmdCopyImageToBuffer`/`vkCmdCopyImage`, and gives
// `vkCmdPipelineBarrier` real payload for the first time: an image memory
// barrier's layout transition (see `ImageLayoutTransition`).
//
//===----------------------------------------------------------------------===//

#ifndef FEME_LIB_VULKAN_COMMANDBUFFER_H
#define FEME_LIB_VULKAN_COMMANDBUFFER_H

#include "ExecutionLifetime.h"
#include "Icd.h"
#include "PhysicalDeviceInfo.h"
#include "RenderPass.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/Error.h"

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <vector>

namespace llvm {
class ThreadPoolInterface;
}

namespace feme::vulkan {

class AccelerationStructureCommand;
class Buffer;
class CommandBuffer;
class Device;
class ExecutionProgress;
class ComputePipeline;
class DescriptorSet;
class DescriptorSetLayout;
class DescriptorUpdateTemplate;
class Event;
class Framebuffer;
class GraphicsPipeline;
class Image;
class ImageView;
class Pipeline;
class QueryPool;
class RenderPass;

/// (V5) One `VkImageMemoryBarrier`'s layout-transition payload, recorded by
/// `vkCmdPipelineBarrier` and applied to its target `Image`'s tracked
/// per-subresource layout at execution time (see `Image::setLayout` and
/// Image.h's file comment on why this is bookkeeping only, not a
/// precondition re-checked by a later command).
struct ImageLayoutTransition {
  Image *Img = nullptr;
  VkImageLayout OldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  VkImageLayout NewLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  VkImageSubresourceRange Range{};
};

/// One recorded command. A compact tagged record rather than a class
/// hierarchy, matching "Command Buffers": "record a compact typed stream".
struct RecordedCommand {
  enum class Kind {
    BindPipeline,
    BindDescriptorSets,
    Dispatch,
    DispatchBase,
    DispatchIndirect,
    CopyBuffer,
    FillBuffer,
    UpdateBuffer,
    PipelineBarrier,
    PushConstants,
    SetEvent,
    ResetEvent,
    WaitEvents,
    ResetQueryPool,
    BeginQuery,
    EndQuery,
    WriteTimestamp,
    CopyQueryPoolResults,
    ExecuteCommands,
    CopyBufferToImage,
    CopyImageToBuffer,
    CopyImage,
    BeginRenderPass,
    BeginRendering,
    NextSubpass,
    EndRenderPass,
    BindVertexBuffers,
    BindIndexBuffer,
    SetViewport,
    SetScissor,
    SetBlendConstants,
    SetStencilReference,
    SetStencilCompareMask,
    SetStencilWriteMask,
    SetCullMode,
    SetFrontFace,
    SetDepthTestEnable,
    SetDepthWriteEnable,
    SetDepthCompareOp,
    SetDepthBoundsTestEnable,
    SetDepthBiasEnable,
    SetRasterizerDiscardEnable,
    SetPrimitiveRestartEnable,
    SetStencilTestEnable,
    SetStencilOp,
    SetPrimitiveTopology,
    // (roadmap F5) `vkCmdSetLineWidth` (core 1.0) and
    // `vkCmdSetLineStippleKHR` (`VK_KHR_line_rasterization`).
    SetLineWidth,
    SetLineStipple,
    // (roadmap H7d) `vkCmdSetDepthBias`/`vkCmdSetDepthBounds` (both core
    // 1.0).
    SetDepthBias,
    SetDepthBounds,
    // (roadmap F8) `vkCmdSetRenderingAttachmentLocations`/
    // `vkCmdSetRenderingInputAttachmentIndices` (`VK_KHR_dynamic_rendering_
    // local_read`).
    SetRenderingAttachmentLocations,
    SetRenderingInputAttachmentIndices,
    Draw,
    DrawIndexed,
    DrawIndirect,
    DrawIndexedIndirect,
    // (roadmap K6h) `VK_KHR_draw_indirect_count`'s two commands: like
    // `DrawIndirect`/`DrawIndexedIndirect` above, but the actual draw count
    // is itself read from a device-side buffer (capped at `Count[0]`'s own
    // `maxDrawCount`) rather than supplied directly, mirroring
    // `DrawMeshTasksIndirectCount`'s own count-buffer shape exactly.
    DrawIndirectCount,
    DrawIndexedIndirectCount,
    ClearColorImage,
    ClearDepthStencilImage,
    ClearAttachments,
    BlitImage,
    ResolveImage,
    // (roadmap H6f) `VK_EXT_mesh_shader`'s three draw commands, mirroring
    // `Draw`/`DrawIndirect`'s own direct/indirect/indirect-count shape.
    DrawMeshTasks,
    DrawMeshTasksIndirect,
    DrawMeshTasksIndirectCount,
    // (roadmap H21b) `VK_EXT_transform_feedback`'s own binding and
    // begin/end-scope commands, plus its `vkCmdDrawIndirectByteCountEXT`
    // draw variant -- see each one's own recording method below for its
    // payload shape.
    BindTransformFeedbackBuffers,
    BeginTransformFeedback,
    EndTransformFeedback,
    DrawIndirectByteCount,
    // VK_KHR_acceleration_structure build, copy and property-write
    // commands: \AccelerationStructureOp\ below carries the whole payload.
    AccelerationStructureOp,
    // (roadmap J6) `vkCmdTraceRaysKHR`, `vkCmdTraceRaysIndirectKHR` and
    // `VK_KHR_ray_tracing_maintenance1`'s `vkCmdTraceRaysIndirect2KHR`:
    // `ShaderTables`, `Count` (the launch size) and `IndirectAddress` below.
    TraceRays,
    TraceRaysIndirect,
    TraceRaysIndirect2,
  };

  Kind Op;
  /// `BindPipeline`: the pipeline to bind, of either bind point.
  vulkan::Pipeline *Pipeline = nullptr;
  /// `Dispatch`/`DispatchBase`: the group-id base (`{0,0,0}` for a plain
  /// `vkCmdDispatch`) and group count.
  std::array<uint32_t, 3> Base{0, 0, 0};
  std::array<uint32_t, 3> Count{0, 0, 0};
  /// `DispatchIndirect`: the buffer/offset a `VkDispatchIndirectCommand`'s
  /// three `uint32_t`s are read from at execution time.
  Buffer *IndirectBuffer = nullptr;
  uint64_t IndirectOffset = 0;
  /// (roadmap H6f, K6h) `DrawMeshTasksIndirectCount`/`DrawIndirectCount`/
  /// `DrawIndexedIndirectCount`: the buffer/offset each one's own actual
  /// draw count (a single `uint32_t`, capped at `Count[0]`'s own
  /// `maxDrawCount`) is read from at execution time -- distinct from
  /// `IndirectBuffer` above, which still holds the
  /// `VkDrawMeshTasksIndirectCommandEXT`/`VkDrawIndirectCommand`/
  /// `VkDrawIndexedIndirectCommand` array itself.
  Buffer *CountBuffer = nullptr;
  uint64_t CountBufferOffset = 0;
  /// `BindDescriptorSets`: the first bound set index, the sets themselves,
  /// and the flat dynamic-offset array consumed across them in ascending
  /// (set, binding) order (see `DescriptorSetLayout::dynamicOffsetCount`).
  uint32_t FirstSet = 0;
  std::vector<DescriptorSet *> DescriptorSets;
  std::vector<uint32_t> DynamicOffsets;
  /// `BindDescriptorSets`: which bind point's own bound-set state this bind
  /// updates -- Vulkan maintains a fully separate set of bound descriptor
  /// sets per pipeline bind point ("There is a separate set of bound
  /// descriptor sets for each of graphics and compute", Vulkan spec
  /// "Descriptor Set Binding"), so a bind recorded for one bind point must
  /// never be visible to a draw/dispatch issued against the other.
  VkPipelineBindPoint BindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  /// `CopyBuffer`: source/destination buffers and the copy regions.
  Buffer *SrcBuffer = nullptr;
  Buffer *DstBuffer = nullptr;
  std::vector<VkBufferCopy> CopyRegions;
  /// `FillBuffer`/`UpdateBuffer`: destination offset/size (`UpdateBuffer`'s
  /// payload is captured below; `FillBuffer`'s repeating word is `FillData`).
  /// `DstBuffer` above is shared by both.
  VkDeviceSize DstOffset = 0;
  VkDeviceSize DstSize = 0;
  uint32_t FillData = 0;
  /// `UpdateBuffer`: an owned copy of the source data, captured at record
  /// time (see "Command Buffers": "owned copies of variable-sized data
  /// where Vulkan requires recording-time capture").
  std::vector<uint8_t> UpdateData;
  /// `PushConstants`: the byte range `vkCmdPushConstants` writes into the
  /// command buffer's push-constant state (`DstOffset` reused as the byte
  /// offset, `UpdateData` reused as the owned payload copy -- see "Command
  /// Buffers": "Push constants" is its own row of the first command set,
  /// but needs no new payload shape beyond what `UpdateBuffer` already
  /// carries). `StageFlags` below is the `stageFlags` mask the push
  /// targeted, needed to route the write into the correct bind point's own
  /// independent push-constant state (see "Descriptor Model": "Graphics
  /// and Compute bind points maintain separate push constant state") --
  /// unlike a descriptor-set bind, whose `BindPoint` above always selects
  /// exactly one, a single push can legitimately span both bind points at
  /// once (e.g. `VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_COMPUTE_BIT`),
  /// so this is a mask consulted at execution time rather than a single
  /// enumerator.
  VkShaderStageFlags StageFlags = 0;
  /// `SetEvent`/`ResetEvent`: the single target event.
  /// `WaitEvents`: every event this command waits on.
  std::vector<Event *> Events;
  /// `ResetQueryPool`/`BeginQuery`/`EndQuery`/`WriteTimestamp`/
  /// `CopyQueryPoolResults`: the target query pool.
  QueryPool *TargetQueryPool = nullptr;
  /// `ResetQueryPool`: `[FirstQuery, FirstQuery+QueryCount)` (`Count[0]`
  /// reused for `QueryCount`). `BeginQuery`/`EndQuery`/`WriteTimestamp`: the
  /// single query index (`FirstQuery`). `BeginQuery` additionally reuses
  /// `Count[1]` for `vkCmdBeginQueryIndexedEXT`'s `index` (the
  /// geometry-shader output stream a `VK_QUERY_TYPE_PRIMITIVES_GENERATED_
  /// EXT` query is scoped to, roadmap H21d; 0 for a plain `vkCmdBeginQuery`).
  /// `CopyQueryPoolResults`: the same range as `ResetQueryPool`, plus
  /// `DstBuffer`/`DstOffset` (reused above) and `DstSize` (reused for
  /// `stride`) and `FillData` (reused for `VkQueryResultFlags`).
  uint32_t FirstQuery = 0;
  /// `ExecuteCommands`: the secondary command buffers to interpret into
  /// this (primary) command buffer's own execution state, in order (see
  /// "Command Buffers": "Secondary command buffers are interpreted into
  /// the primary execution state").
  std::vector<const CommandBuffer *> SecondaryBuffers;
  /// (V5) `PipelineBarrier`: every `VkImageMemoryBarrier`'s layout
  /// transition this call carries, applied to its target image's tracked
  /// layout at execution time (see `ImageLayoutTransition`'s comment). The
  /// buffer/memory barrier arrays carry no payload here, for the same
  /// reason the barrier itself did not before V5 -- see `pipelineBarrier`'s
  /// comment.
  std::vector<ImageLayoutTransition> ImageBarriers;
  /// (V5) `CopyBufferToImage`/`CopyImageToBuffer`: the buffer half of the
  /// copy (`SrcBuffer` reused for `CopyImageToBuffer`'s source buffer,
  /// `DstBuffer` reused for `CopyBufferToImage`'s destination buffer). The
  /// image half is `SrcImage`/`DstImage` below.
  Image *SrcImage = nullptr;
  Image *DstImage = nullptr;
  std::vector<VkBufferImageCopy> BufferImageCopyRegions;
  /// (V5) `CopyImage`: the copy regions between `SrcImage` and `DstImage`.
  std::vector<VkImageCopy> ImageCopyRegions;
  /// (V6) `BeginRenderPass`: the render pass, the framebuffer supplying its
  /// attachments' views, the render area, and one clear value per
  /// attachment (consumed only by an attachment whose load op is
  /// `VK_ATTACHMENT_LOAD_OP_CLEAR`).
  const vulkan::RenderPass *BeginPass = nullptr;
  const vulkan::Framebuffer *BeginFramebuffer = nullptr;
  /// (Roadmap C6) `BeginRenderPass`'s own attachment views, when
  /// `BeginFramebuffer` is imageless (`VkRenderPassAttachmentBeginInfo`);
  /// empty otherwise, in which case `BeginFramebuffer->attachments()` is
  /// used instead (see `buildRenderTargetBinding`'s comment).
  std::vector<vulkan::ImageView *> BeginAttachments;
  VkRect2D RenderArea{};
  std::vector<VkClearValue> ClearValues;
  /// (V6) `BeginRendering`: the render-target binding `vkCmdBeginRendering`
  /// builds directly, with no render pass or framebuffer in between (see
  /// RenderPass.h: both entry points normalize into this one shape).
  RenderTargetBinding RenderingBinding;
  /// (V6) `BindVertexBuffers`: the buffers bound at `[FirstSet, FirstSet +
  /// VertexBuffers.size())` (`FirstSet` reused as `firstBinding`) and their
  /// byte offsets. `BindIndexBuffer` reuses `SrcBuffer`/`IndirectOffset`
  /// plus `IndexType` below.
  std::vector<Buffer *> VertexBuffers;
  std::vector<VkDeviceSize> VertexBufferOffsets;
  /// (roadmap C4c) `vkCmdBindVertexBuffers2EXT`'s optional `pStrides`:
  /// empty when unused (a plain `vkCmdBindVertexBuffers`, or
  /// `vkCmdBindVertexBuffers2EXT` called with `pStrides == nullptr`),
  /// otherwise one entry per `VertexBuffers` slot.
  std::vector<VkDeviceSize> VertexBufferStrides;
  VkIndexType IndexType = VK_INDEX_TYPE_UINT32;
  /// (V6) `ClearColorImage`/`ClearDepthStencilImage`: the cleared value
  /// (`ClearValues[0]`, shared with `BeginRenderPass`'s own list) and the
  /// subresource ranges it covers; the target image is `DstImage`.
  std::vector<VkImageSubresourceRange> ClearRanges;
  /// (V6) `ClearAttachments`: the attachments to clear and the rectangles
  /// to clear them over.
  std::vector<VkClearAttachment> ClearAttachments;
  std::vector<VkClearRect> ClearRects;
  /// (V6) `BlitImage`/`ResolveImage`: the regions between `SrcImage` and
  /// `DstImage`, plus a blit's filter.
  std::vector<VkImageBlit> BlitRegions;
  std::vector<VkImageResolve> ResolveRegions;
  VkFilter BlitFilter = VK_FILTER_NEAREST;
  /// (V6/H3) `SetViewport`/`SetScissor`: the dynamic viewport/scissor array
  /// update this command records, written starting at `FirstViewport`/
  /// `FirstScissor` and covering the owned `ViewportsValue`/`ScissorsValue`
  /// payload. `SetBlendConstants`/`SetStencil*` share this comment's
  /// "snapshotted into the next draw" rule but use the scalar fields below.
  uint32_t FirstViewport = 0;
  uint32_t FirstScissor = 0;
  llvm::SmallVector<VkViewport, MaxViewportCount> ViewportsValue;
  llvm::SmallVector<VkRect2D, MaxViewportCount> ScissorsValue;
  std::array<float, 4> BlendConstants{0.0f, 0.0f, 0.0f, 0.0f};
  VkStencilFaceFlags StencilFaceMask = 0;
  uint32_t StencilValue = 0;
  /// (roadmap C4c) `SetCullMode`/`SetFrontFace`:
  /// `VK_EXT_extended_dynamic_state`'s `vkCmdSetCullModeEXT`/
  /// `vkCmdSetFrontFaceEXT`, the same dynamic-state-snapshot shape as
  /// `SetStencil*` above.
  VkCullModeFlags CullModeValue = VK_CULL_MODE_NONE;
  VkFrontFace FrontFaceValue = VK_FRONT_FACE_COUNTER_CLOCKWISE;
  /// (roadmap C4c/L94(a)) `SetDepthTestEnable`/`SetDepthWriteEnable`/
  /// `SetDepthBoundsTestEnable`/`SetDepthBiasEnable`/
  /// `SetRasterizerDiscardEnable`/`SetPrimitiveRestartEnable`:
  /// `vkCmdSetDepthTestEnableEXT`/`vkCmdSetDepthWriteEnableEXT`/
  /// `vkCmdSetDepthBoundsTestEnableEXT`/`vkCmdSetDepthBiasEnable`'s boolean
  /// payload (`Bool32Value`, shared since only one is ever meaningful per
  /// recorded command). `SetDepthCompareOp`:
  /// `vkCmdSetDepthCompareOpEXT`'s raw `VkCompareOp` (`DepthCompareOpValue`,
  /// mapped through the same `mapCompareOp` the static path uses when this
  /// command replays into `Gfx.Dynamic`).
  VkBool32 Bool32Value = VK_FALSE;
  VkCompareOp DepthCompareOpValue = VK_COMPARE_OP_ALWAYS;
  /// (roadmap C4c) `SetStencilOp`: `vkCmdSetStencilOpEXT`'s payload, for
  /// the faces named by `StencilFaceMask` (reused from `SetStencil*`
  /// above). `SetStencilTestEnable` reuses `Bool32Value`.
  VkStencilOp StencilFailOpValue = VK_STENCIL_OP_KEEP;
  VkStencilOp StencilPassOpValue = VK_STENCIL_OP_KEEP;
  VkStencilOp StencilDepthFailOpValue = VK_STENCIL_OP_KEEP;
  VkCompareOp StencilCompareOpValue = VK_COMPARE_OP_ALWAYS;
  /// (roadmap C4c) `SetPrimitiveTopology`: `vkCmdSetPrimitiveTopologyEXT`'s
  /// raw payload, mapped through the same triangle-class-only conversion
  /// `mapTopology` (GraphicsPipeline.cpp) uses statically when this
  /// command replays into `Gfx.Dynamic`.
  VkPrimitiveTopology PrimitiveTopologyValue =
      VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
  /// (roadmap F5) `SetLineWidth`: `vkCmdSetLineWidth`'s payload.
  /// `SetLineStipple`: `vkCmdSetLineStippleKHR`'s payload (`LineWidthValue`
  /// reused for neither, since a draw only ever records one of the two
  /// per command).
  float LineWidthValue = 1.0f;
  uint32_t LineStippleFactorValue = 1;
  uint16_t LineStipplePatternValue = 0xFFFF;
  /// (roadmap H7d) `SetDepthBias`: `vkCmdSetDepthBias`'s 3-float payload.
  float DepthBiasConstantFactorValue = 0.0f;
  float DepthBiasClampValue = 0.0f;
  float DepthBiasSlopeFactorValue = 0.0f;
  /// (roadmap H7d) `SetDepthBounds`: `vkCmdSetDepthBounds`'s 2-float
  /// `min`/`maxDepthBounds` payload.
  float MinDepthBoundsValue = 0.0f;
  float MaxDepthBoundsValue = 1.0f;
  /// (roadmap F8) `SetRenderingAttachmentLocations`:
  /// `vkCmdSetRenderingAttachmentLocations`'s `pColorAttachmentLocations`
  /// array (empty for a null pointer, the identity-mapping default).
  std::vector<uint32_t> ColorAttachmentLocationsValue;
  /// (roadmap F8) `SetRenderingInputAttachmentIndices`:
  /// `vkCmdSetRenderingInputAttachmentIndices`'s `pColorAttachmentInput
  /// Indices` array (empty for a null pointer), plus the depth/stencil
  /// index -- `Has*InputAttachmentIndex` distinguishes a null pointer ("no
  /// `InputAttachmentIndex` decoration") from a supplied index (which may
  /// itself be `VK_ATTACHMENT_UNUSED`).
  std::vector<uint32_t> ColorAttachmentInputIndicesValue;
  bool HasDepthInputAttachmentIndex = false;
  uint32_t DepthInputAttachmentIndexValue = 0;
  bool HasStencilInputAttachmentIndex = false;
  uint32_t StencilInputAttachmentIndexValue = 0;
  /// (V6) `Draw`/`DrawIndexed`: the draw's own arguments, in the same shape
  /// `feme::graphics::DrawCommand` uses (`FirstQuery` above is reused for
  /// neither -- a draw needs all six of these at once).
  uint32_t VertexOrIndexCount = 0;
  uint32_t InstanceCount = 1;
  uint32_t FirstVertexOrIndex = 0;
  uint32_t FirstInstance = 0;
  int32_t VertexOffset = 0;
  /// (roadmap H21b) `BindTransformFeedbackBuffers`: the buffers bound at
  /// `[FirstSet, FirstSet + XfbBuffers.size())` (`FirstSet` reused as
  /// `firstBinding`, exactly like `BindVertexBuffers` above), their byte
  /// offsets, and their byte sizes (`VK_WHOLE_SIZE` for a null `pSizes`
  /// entry). `BeginTransformFeedback`/`EndTransformFeedback`: the counter
  /// buffers/offsets named at `[FirstSet, FirstSet + XfbBuffers.size())`
  /// (`XfbBufferSizes` unused by either, since a counter buffer's own size
  /// is not part of either command's payload).
  std::vector<Buffer *> XfbBuffers;
  std::vector<VkDeviceSize> XfbBufferOffsets;
  std::vector<VkDeviceSize> XfbBufferSizes;
  /// `AccelerationStructureOp`: the recorded build/copy/property write
  /// (AccelerationStructure.h). Property writes also set `TargetQueryPool`.
  std::shared_ptr<const AccelerationStructureCommand> AccelerationStructureOp;
  /// `TraceRays*`: the raygen, miss, hit and callable shader binding table
  /// regions (unused by `TraceRaysIndirect2`, which reads them from memory),
  /// and the device address an indirect trace reads its
  /// `VkTraceRaysIndirectCommand(2)KHR` from at execution time.
  std::array<VkStridedDeviceAddressRegionKHR, 4> ShaderTables{};
  VkDeviceAddress IndirectAddress = 0;
};

/// A `VkCommandBuffer`: an append-only typed command stream while
/// recording (see "Command Buffers"). Dispatchable, since the loader
/// intercepts every `vkCmd*`/`vkBeginCommandBuffer` call through its own
/// per-command-buffer dispatch table.
class CommandBuffer : public DispatchableBase,
                      public PendingExecutionRefCounted {
public:
  // (roadmap F12) Both declared here but defined out of line
  // (CommandBuffer.cpp, which includes Descriptor.h) rather than left
  // implicit/inline: `PushDescriptorSets` below needs `DescriptorSet`'s
  // complete type to construct/destroy, which this header only
  // forward-declares (see "Headers & Library Layering": "Include
  // minimally; use forward declarations where possible").
  explicit CommandBuffer(
      VkCommandBufferLevel Level = VK_COMMAND_BUFFER_LEVEL_PRIMARY);
  ~CommandBuffer();

  VkCommandBufferLevel level() const { return Level; }

  void begin() {
    Commands.clear();
    // (roadmap F12) "When a command buffer begins recording, all push
    // descriptors are undefined" (`vkCmdPushDescriptorSet`'s own spec
    // text): drop every push descriptor set this command buffer's previous
    // recording ever allocated, exactly like `Commands` above. Out of
    // line (see the constructor/destructor's own comment) since
    // `PushDescriptorSets` needs `DescriptorSet`'s complete type to clear.
    clearPushDescriptorSets();
    Recording = true;
  }
  void end() { Recording = false; }
  /// `vkResetCommandBuffer`/pool-wide reset: drops every recorded command,
  /// matching Vulkan's "reset to the initial state" semantics.
  void reset() {
    Commands.clear();
    clearPushDescriptorSets();
    Recording = false;
  }

  bool isRecording() const { return Recording; }

  void bindPipeline(vulkan::Pipeline *Pipeline) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::BindPipeline;
    Cmd.Pipeline = Pipeline;
    Commands.push_back(Cmd);
  }
  void bindDescriptorSets(uint32_t FirstSet, std::vector<DescriptorSet *> Sets,
                          std::vector<uint32_t> DynamicOffsets,
                          VkPipelineBindPoint BindPoint) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::BindDescriptorSets;
    Cmd.FirstSet = FirstSet;
    Cmd.DescriptorSets = std::move(Sets);
    Cmd.DynamicOffsets = std::move(DynamicOffsets);
    Cmd.BindPoint = BindPoint;
    Commands.push_back(std::move(Cmd));
  }
  /// (roadmap F12) `vkCmdPushDescriptorSet`: applies \p Writes (per
  /// `vkUpdateDescriptorSets`'s own dispatch, each entry's `dstSet` ignored
  /// -- see `applyDescriptorWrites`'s comment) to this command buffer's own
  /// push descriptor set for slot \p Set, allocated against \p Layout on
  /// first use, then records a `bindDescriptorSets`-shaped bind of it --
  /// sharing that call's own binding-to-heap-slot translation exactly like
  /// "Descriptor Model" requires of this new, lighter-weight descriptor
  /// path. Writes to the same slot accumulate across calls ("can be updated
  /// incrementally", `vkCmdPushDescriptorSet`'s own spec text) for as long
  /// as \p Layout keeps agreeing with whatever slot \p Set last held --
  /// see `getOrCreatePushDescriptorSet`. \p BindPoint selects which bind
  /// point's own bound-set state the resulting bind updates (see
  /// `RecordedCommand::BindPoint`'s own comment).
  void pushDescriptorSet(uint32_t Set, const DescriptorSetLayout &Layout,
                         llvm::ArrayRef<VkWriteDescriptorSet> Writes,
                         VkPipelineBindPoint BindPoint);
  /// (roadmap F12) `vkCmdPushDescriptorSetWithTemplate`: same as
  /// `pushDescriptorSet` above, but applying \p Template's entries against
  /// \p Data (per `vkUpdateDescriptorSetWithTemplate`'s own dispatch)
  /// instead of a `VkWriteDescriptorSet` array. Unlike `pushDescriptorSet`,
  /// the caller's own entry point (`vkCmdPushDescriptorSetWithTemplate`)
  /// takes no `pipelineBindPoint` argument at all -- the bind point is
  /// instead read from \p Template's own creation-time
  /// `VkDescriptorUpdateTemplateCreateInfo::pipelineBindPoint` (see
  /// `DescriptorUpdateTemplate::bindPoint`).
  void pushDescriptorSetWithTemplate(uint32_t Set,
                                     const DescriptorSetLayout &Layout,
                                     const DescriptorUpdateTemplate &Template,
                                     const void *Data);
  void dispatch(std::array<uint32_t, 3> Count) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::Dispatch;
    Cmd.Count = Count;
    Commands.push_back(Cmd);
  }
  void dispatchBase(std::array<uint32_t, 3> Base,
                    std::array<uint32_t, 3> Count) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::DispatchBase;
    Cmd.Base = Base;
    Cmd.Count = Count;
    Commands.push_back(Cmd);
  }
  void dispatchIndirect(Buffer *IndirectBuffer, uint64_t Offset) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::DispatchIndirect;
    Cmd.IndirectBuffer = IndirectBuffer;
    Cmd.IndirectOffset = Offset;
    Commands.push_back(Cmd);
  }
  void copyBuffer(Buffer *Src, Buffer *Dst, std::vector<VkBufferCopy> Regions) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::CopyBuffer;
    Cmd.SrcBuffer = Src;
    Cmd.DstBuffer = Dst;
    Cmd.CopyRegions = std::move(Regions);
    Commands.push_back(std::move(Cmd));
  }
  void fillBuffer(Buffer *Dst, VkDeviceSize Offset, VkDeviceSize Size,
                  uint32_t Data) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::FillBuffer;
    Cmd.DstBuffer = Dst;
    Cmd.DstOffset = Offset;
    Cmd.DstSize = Size;
    Cmd.FillData = Data;
    Commands.push_back(Cmd);
  }
  void updateBuffer(Buffer *Dst, VkDeviceSize Offset,
                    std::vector<uint8_t> Data) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::UpdateBuffer;
    Cmd.DstBuffer = Dst;
    Cmd.DstOffset = Offset;
    Cmd.UpdateData = std::move(Data);
    Commands.push_back(std::move(Cmd));
  }
  /// `vkCmdPipelineBarrier`: see "Queues, Scheduling, and Synchronization"'s
  /// join semantics. The buffer/memory barrier arrays carry no payload,
  /// since this milestone's execution model already runs every command to
  /// completion strictly in record order on a single thread (see
  /// `runDispatch`'s own comment), so every earlier command's effects are
  /// always visible to every later one -- a barrier's join is therefore
  /// already satisfied by construction, and this command exists so
  /// applications that correctly insert one (as the specification
  /// requires) are not rejected. (V5) \p ImageBarriers is not similarly
  /// elided: it carries real per-subresource layout-tracking state (see
  /// `ImageLayoutTransition`'s comment), applied to each target image at
  /// execution time.
  void pipelineBarrier(std::vector<ImageLayoutTransition> ImageBarriers) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::PipelineBarrier;
    Cmd.ImageBarriers = std::move(ImageBarriers);
    Commands.push_back(std::move(Cmd));
  }
  /// `vkCmdPushConstants`: records \p Offset, an owned copy of \p Data, and
  /// \p StageFlags (the stage mask the push targeted, needed at execution
  /// time to route the write into the right bind point(s)' own independent
  /// push-constant state -- see `RecordedCommand::StageFlags`'s own
  /// comment), consumed at execution time into the command buffer's
  /// push-constant state (see "Descriptor Model": "Push constants are
  /// copied into command-buffer state by `vkCmdPushConstants`").
  void pushConstants(uint32_t Offset, std::vector<uint8_t> Data,
                     VkShaderStageFlags StageFlags) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::PushConstants;
    Cmd.DstOffset = Offset;
    Cmd.UpdateData = std::move(Data);
    Cmd.StageFlags = StageFlags;
    Commands.push_back(std::move(Cmd));
  }
  /// `vkCmdSetEvent`/`vkCmdResetEvent`.
  void setEvent(Event *Ev) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::SetEvent;
    Cmd.Events.push_back(Ev);
    Commands.push_back(std::move(Cmd));
  }
  void resetEvent(Event *Ev) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::ResetEvent;
    Cmd.Events.push_back(Ev);
    Commands.push_back(std::move(Cmd));
  }
  /// `vkCmdWaitEvents`: see "Queues, Scheduling, and Synchronization": "The
  /// same join applies ... at `vkCmdWaitEvents`" -- already satisfied by
  /// this milestone's strictly-sequential execution, exactly like
  /// `pipelineBarrier`, so the memory-barrier arrays a real
  /// `vkCmdWaitEvents` call also carries need no payload here either.
  void waitEvents(std::vector<Event *> Events) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::WaitEvents;
    Cmd.Events = std::move(Events);
    Commands.push_back(std::move(Cmd));
  }
  /// `vkCmdResetQueryPool`.
  void resetQueryPool(QueryPool *Pool, uint32_t FirstQuery,
                      uint32_t QueryCount) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::ResetQueryPool;
    Cmd.TargetQueryPool = Pool;
    Cmd.FirstQuery = FirstQuery;
    Cmd.Count[0] = QueryCount;
    Commands.push_back(Cmd);
  }
  /// `vkCmdBeginQuery`/`vkCmdBeginQueryIndexedEXT`: \p Stream is the
  /// latter's `index` argument (`Count[1]` reused to carry it through to
  /// replay, see `RecordedCommand::Kind::BeginQuery`'s own comment),
  /// defaulted to 0 for a plain (non-indexed) `vkCmdBeginQuery` -- the same
  /// stream a `VK_QUERY_TYPE_PRIMITIVES_GENERATED_EXT` query implicitly
  /// scopes to when `primitivesGeneratedQueryWithNonZeroStreams` is never
  /// exercised (roadmap H21d).
  void beginQuery(QueryPool *Pool, uint32_t Query, uint32_t Stream = 0) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::BeginQuery;
    Cmd.TargetQueryPool = Pool;
    Cmd.FirstQuery = Query;
    Cmd.Count[1] = Stream;
    Commands.push_back(Cmd);
  }
  /// `vkCmdEndQuery`.
  void endQuery(QueryPool *Pool, uint32_t Query) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::EndQuery;
    Cmd.TargetQueryPool = Pool;
    Cmd.FirstQuery = Query;
    Commands.push_back(Cmd);
  }
  /// `vkCmdWriteTimestamp`.
  void writeTimestamp(QueryPool *Pool, uint32_t Query) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::WriteTimestamp;
    Cmd.TargetQueryPool = Pool;
    Cmd.FirstQuery = Query;
    Commands.push_back(Cmd);
  }
  /// `vkCmdCopyQueryPoolResults`.
  void copyQueryPoolResults(QueryPool *Pool, uint32_t FirstQuery,
                            uint32_t QueryCount, Buffer *Dst,
                            VkDeviceSize DstOffset, VkDeviceSize Stride,
                            VkQueryResultFlags Flags) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::CopyQueryPoolResults;
    Cmd.TargetQueryPool = Pool;
    Cmd.FirstQuery = FirstQuery;
    Cmd.Count[0] = QueryCount;
    Cmd.DstBuffer = Dst;
    Cmd.DstOffset = DstOffset;
    Cmd.DstSize = Stride;
    Cmd.FillData = Flags;
    Commands.push_back(Cmd);
  }
  /// `vkCmdExecuteCommands`: see "Command Buffers": "Secondary command
  /// buffers are interpreted into the primary execution state." The
  /// secondary buffers' own recorded streams are referenced, not copied --
  /// they must stay alive and unmodified (simultaneous-use requires
  /// immutable command streams, per that same section) through this
  /// (primary) buffer's own execution.
  void executeCommands(std::vector<const CommandBuffer *> Secondary) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::ExecuteCommands;
    Cmd.SecondaryBuffers = std::move(Secondary);
    Commands.push_back(std::move(Cmd));
  }
  /// (V5) `vkCmdCopyBufferToImage`.
  void copyBufferToImage(Buffer *Src, Image *Dst,
                         std::vector<VkBufferImageCopy> Regions) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::CopyBufferToImage;
    Cmd.SrcBuffer = Src;
    Cmd.DstImage = Dst;
    Cmd.BufferImageCopyRegions = std::move(Regions);
    Commands.push_back(std::move(Cmd));
  }
  /// (V5) `vkCmdCopyImageToBuffer`.
  void copyImageToBuffer(Image *Src, Buffer *Dst,
                         std::vector<VkBufferImageCopy> Regions) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::CopyImageToBuffer;
    Cmd.SrcImage = Src;
    Cmd.DstBuffer = Dst;
    Cmd.BufferImageCopyRegions = std::move(Regions);
    Commands.push_back(std::move(Cmd));
  }
  /// (V5) `vkCmdCopyImage`.
  void copyImage(Image *Src, Image *Dst, std::vector<VkImageCopy> Regions) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::CopyImage;
    Cmd.SrcImage = Src;
    Cmd.DstImage = Dst;
    Cmd.ImageCopyRegions = std::move(Regions);
    Commands.push_back(std::move(Cmd));
  }

  /// (V6) `vkCmdBeginRenderPass`/`vkCmdNextSubpass`/`vkCmdEndRenderPass`.
  /// The render pass and framebuffer are normalized into one
  /// `RenderTargetBinding` at execution time (see RenderPass.h), so a
  /// subpass boundary is a full join and nothing downstream distinguishes
  /// this from `vkCmdBeginRendering`. \p Attachments is only non-empty for
  /// an imageless framebuffer (roadmap C6); see `BeginAttachments`'s
  /// comment.
  void beginRenderPass(const vulkan::RenderPass *Pass,
                       const vulkan::Framebuffer *Fb, VkRect2D RenderArea,
                       std::vector<VkClearValue> ClearValues,
                       std::vector<vulkan::ImageView *> Attachments = {}) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::BeginRenderPass;
    Cmd.BeginPass = Pass;
    Cmd.BeginFramebuffer = Fb;
    Cmd.RenderArea = RenderArea;
    Cmd.ClearValues = std::move(ClearValues);
    Cmd.BeginAttachments = std::move(Attachments);
    Commands.push_back(std::move(Cmd));
  }
  /// (V6) `vkCmdBeginRendering`: the same render-target binding a
  /// `VkRenderPass` compiles into, supplied directly by the application.
  void beginRendering(RenderTargetBinding Binding) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::BeginRendering;
    Cmd.RenderingBinding = std::move(Binding);
    Commands.push_back(std::move(Cmd));
  }
  void nextSubpass() {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::NextSubpass;
    Commands.push_back(Cmd);
  }
  /// `vkCmdEndRenderPass` and `vkCmdEndRendering` alike: both end the one
  /// render-target binding in flight.
  void endRenderPass() {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::EndRenderPass;
    Commands.push_back(Cmd);
  }
  /// (V6) `vkCmdBindVertexBuffers`. \p Strides is empty unless called from
  /// `vkCmdBindVertexBuffers2EXT` with a non-null `pStrides` (roadmap C4c).
  void bindVertexBuffers(uint32_t FirstBinding, std::vector<Buffer *> Buffers,
                         std::vector<VkDeviceSize> Offsets,
                         std::vector<VkDeviceSize> Strides = {}) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::BindVertexBuffers;
    Cmd.FirstSet = FirstBinding;
    Cmd.VertexBuffers = std::move(Buffers);
    Cmd.VertexBufferOffsets = std::move(Offsets);
    Cmd.VertexBufferStrides = std::move(Strides);
    Commands.push_back(std::move(Cmd));
  }
  /// (V6) `vkCmdBindIndexBuffer`, and (roadmap E5) `vkCmdBindIndexBuffer2`'s
  /// `size`-bounded variant when \p Size is not `VK_WHOLE_SIZE` (`DstSize`
  /// reused, the same way it already is for `FillBuffer`'s size and
  /// `CopyQueryPoolResults`'/`DrawIndirect`'s stride).
  void bindIndexBuffer(Buffer *Buf, VkDeviceSize Offset, VkIndexType Type,
                       VkDeviceSize Size = VK_WHOLE_SIZE) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::BindIndexBuffer;
    Cmd.SrcBuffer = Buf;
    Cmd.IndirectOffset = Offset;
    Cmd.IndexType = Type;
    Cmd.DstSize = Size;
    Commands.push_back(Cmd);
  }
  /// (V6/H3) `vkCmdSetViewport`/`vkCmdSetViewportWithCount*`.
  void setViewports(uint32_t FirstViewport,
                    llvm::ArrayRef<VkViewport> Viewports) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::SetViewport;
    Cmd.FirstViewport = FirstViewport;
    Cmd.ViewportsValue.assign(Viewports.begin(), Viewports.end());
    Commands.push_back(Cmd);
  }
  /// (V6/H3) `vkCmdSetScissor`/`vkCmdSetScissorWithCount*`.
  void setScissors(uint32_t FirstScissor, llvm::ArrayRef<VkRect2D> Scissors) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::SetScissor;
    Cmd.FirstScissor = FirstScissor;
    Cmd.ScissorsValue.assign(Scissors.begin(), Scissors.end());
    Commands.push_back(Cmd);
  }
  /// (V6) `vkCmdSetBlendConstants`.
  void setBlendConstants(std::array<float, 4> Constants) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::SetBlendConstants;
    Cmd.BlendConstants = Constants;
    Commands.push_back(Cmd);
  }
  /// (V6) `vkCmdSetStencilReference`/`vkCmdSetStencilCompareMask`/
  /// `vkCmdSetStencilWriteMask`, each applying to the faces named by
  /// \p FaceMask.
  void setStencilState(RecordedCommand::Kind Op, VkStencilFaceFlags FaceMask,
                       uint32_t Value) {
    RecordedCommand Cmd;
    Cmd.Op = Op;
    Cmd.StencilFaceMask = FaceMask;
    Cmd.StencilValue = Value;
    Commands.push_back(Cmd);
  }
  /// (roadmap C4c) `vkCmdSetCullModeEXT`/`vkCmdSetFrontFaceEXT`.
  void setCullMode(VkCullModeFlags Cull) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::SetCullMode;
    Cmd.CullModeValue = Cull;
    Commands.push_back(Cmd);
  }
  void setFrontFace(VkFrontFace Front) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::SetFrontFace;
    Cmd.FrontFaceValue = Front;
    Commands.push_back(Cmd);
  }
  /// (roadmap C4c/L94(a)) `vkCmdSetDepthTestEnableEXT`/
  /// `vkCmdSetDepthWriteEnableEXT`/`vkCmdSetDepthBoundsTestEnableEXT`/
  /// `vkCmdSetDepthBiasEnable`, sharing one boolean-payload record shape
  /// distinguished only by \p Op.
  void setDepthBool(RecordedCommand::Kind Op, VkBool32 Value) {
    RecordedCommand Cmd;
    Cmd.Op = Op;
    Cmd.Bool32Value = Value;
    Commands.push_back(Cmd);
  }
  /// (roadmap C4c) `vkCmdSetDepthCompareOpEXT`.
  void setDepthCompareOp(VkCompareOp Op) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::SetDepthCompareOp;
    Cmd.DepthCompareOpValue = Op;
    Commands.push_back(Cmd);
  }
  /// (roadmap C4c) `vkCmdSetStencilTestEnableEXT`.
  void setStencilTestEnable(VkBool32 Enable) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::SetStencilTestEnable;
    Cmd.Bool32Value = Enable;
    Commands.push_back(Cmd);
  }
  /// (roadmap C4c) `vkCmdSetStencilOpEXT`, applying to the faces named by
  /// \p FaceMask (like `setStencilState` above).
  void setStencilOp(VkStencilFaceFlags FaceMask, VkStencilOp FailOp,
                    VkStencilOp PassOp, VkStencilOp DepthFailOp,
                    VkCompareOp CompareOp) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::SetStencilOp;
    Cmd.StencilFaceMask = FaceMask;
    Cmd.StencilFailOpValue = FailOp;
    Cmd.StencilPassOpValue = PassOp;
    Cmd.StencilDepthFailOpValue = DepthFailOp;
    Cmd.StencilCompareOpValue = CompareOp;
    Commands.push_back(Cmd);
  }
  /// (roadmap C4c) `vkCmdSetPrimitiveTopologyEXT`.
  void setPrimitiveTopology(VkPrimitiveTopology Topology) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::SetPrimitiveTopology;
    Cmd.PrimitiveTopologyValue = Topology;
    Commands.push_back(Cmd);
  }
  /// (roadmap F5) `vkCmdSetLineWidth`.
  void setLineWidth(float LineWidth) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::SetLineWidth;
    Cmd.LineWidthValue = LineWidth;
    Commands.push_back(Cmd);
  }
  /// (roadmap F5) `vkCmdSetLineStippleKHR`.
  void setLineStipple(uint32_t Factor, uint16_t Pattern) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::SetLineStipple;
    Cmd.LineStippleFactorValue = Factor;
    Cmd.LineStipplePatternValue = Pattern;
    Commands.push_back(Cmd);
  }
  /// (roadmap H7d) `vkCmdSetDepthBias`.
  void setDepthBias(float ConstantFactor, float Clamp, float SlopeFactor) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::SetDepthBias;
    Cmd.DepthBiasConstantFactorValue = ConstantFactor;
    Cmd.DepthBiasClampValue = Clamp;
    Cmd.DepthBiasSlopeFactorValue = SlopeFactor;
    Commands.push_back(Cmd);
  }
  /// (roadmap H7d) `vkCmdSetDepthBounds`.
  void setDepthBounds(float MinDepthBounds, float MaxDepthBounds) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::SetDepthBounds;
    Cmd.MinDepthBoundsValue = MinDepthBounds;
    Cmd.MaxDepthBoundsValue = MaxDepthBounds;
    Commands.push_back(Cmd);
  }
  /// (roadmap F8) `vkCmdSetRenderingAttachmentLocations`. \p Locations is
  /// empty for a null `pColorAttachmentLocations` (the identity-mapping
  /// default).
  void setRenderingAttachmentLocations(std::vector<uint32_t> Locations) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::SetRenderingAttachmentLocations;
    Cmd.ColorAttachmentLocationsValue = std::move(Locations);
    Commands.push_back(std::move(Cmd));
  }
  /// (roadmap F8) `vkCmdSetRenderingInputAttachmentIndices`. \p ColorIndices
  /// is empty for a null `pColorAttachmentInputIndices`; \p DepthIndex/
  /// \p StencilIndex are `std::nullopt` for a null `pDepthInputAttachment
  /// Index`/`pStencilInputAttachmentIndex` (see the man page's three-way
  /// distinction, mirrored by `GraphicsState`'s own fields).
  void
  setRenderingInputAttachmentIndices(std::vector<uint32_t> ColorIndices,
                                     std::optional<uint32_t> DepthIndex,
                                     std::optional<uint32_t> StencilIndex) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::SetRenderingInputAttachmentIndices;
    Cmd.ColorAttachmentInputIndicesValue = std::move(ColorIndices);
    Cmd.HasDepthInputAttachmentIndex = DepthIndex.has_value();
    Cmd.DepthInputAttachmentIndexValue = DepthIndex.value_or(0);
    Cmd.HasStencilInputAttachmentIndex = StencilIndex.has_value();
    Cmd.StencilInputAttachmentIndexValue = StencilIndex.value_or(0);
    Commands.push_back(std::move(Cmd));
  }
  /// (V6) `vkCmdDraw`.
  void draw(uint32_t VertexCount, uint32_t InstanceCount, uint32_t FirstVertex,
            uint32_t FirstInstance) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::Draw;
    Cmd.VertexOrIndexCount = VertexCount;
    Cmd.InstanceCount = InstanceCount;
    Cmd.FirstVertexOrIndex = FirstVertex;
    Cmd.FirstInstance = FirstInstance;
    Commands.push_back(Cmd);
  }
  /// (V6) `vkCmdClearColorImage`/`vkCmdClearDepthStencilImage`.
  void clearImage(RecordedCommand::Kind Op, Image *Img, VkClearValue Value,
                  std::vector<VkImageSubresourceRange> Ranges) {
    RecordedCommand Cmd;
    Cmd.Op = Op;
    Cmd.DstImage = Img;
    Cmd.ClearValues.push_back(Value);
    Cmd.ClearRanges = std::move(Ranges);
    Commands.push_back(std::move(Cmd));
  }
  /// (V6) `vkCmdClearAttachments`.
  void clearAttachments(std::vector<VkClearAttachment> Attachments,
                        std::vector<VkClearRect> Rects) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::ClearAttachments;
    Cmd.ClearAttachments = std::move(Attachments);
    Cmd.ClearRects = std::move(Rects);
    Commands.push_back(std::move(Cmd));
  }
  /// (V6) `vkCmdBlitImage`.
  void blitImage(Image *Src, Image *Dst, std::vector<VkImageBlit> Regions,
                 VkFilter Filter) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::BlitImage;
    Cmd.SrcImage = Src;
    Cmd.DstImage = Dst;
    Cmd.BlitRegions = std::move(Regions);
    Cmd.BlitFilter = Filter;
    Commands.push_back(std::move(Cmd));
  }
  /// (V6) `vkCmdResolveImage`.
  void resolveImage(Image *Src, Image *Dst,
                    std::vector<VkImageResolve> Regions) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::ResolveImage;
    Cmd.SrcImage = Src;
    Cmd.DstImage = Dst;
    Cmd.ResolveRegions = std::move(Regions);
    Commands.push_back(std::move(Cmd));
  }
  /// (V6) `vkCmdDrawIndirect`/`vkCmdDrawIndexedIndirect`: the buffer and
  /// offset the `VkDrawIndirectCommand`/`VkDrawIndexedIndirectCommand`
  /// array is read from at execution time (`IndirectBuffer`/
  /// `IndirectOffset`), the number of commands (`Count[0]`) and the byte
  /// stride between them (`DstSize`). Every argument is read once and
  /// validated then, exactly like an indirect dispatch's group counts.
  void drawIndirect(RecordedCommand::Kind Op, Buffer *IndirectBuffer,
                    uint64_t Offset, uint32_t DrawCount, uint32_t Stride) {
    RecordedCommand Cmd;
    Cmd.Op = Op;
    Cmd.IndirectBuffer = IndirectBuffer;
    Cmd.IndirectOffset = Offset;
    Cmd.Count[0] = DrawCount;
    Cmd.DstSize = Stride;
    Commands.push_back(Cmd);
  }
  /// (roadmap K6h) `vkCmdDrawIndirectCount`/`vkCmdDrawIndexedIndirectCount`:
  /// like `drawIndirect` above, but the actual draw count is itself read
  /// from \p CountBuf at \p CountOffset (a single `uint32_t`, clamped to
  /// \p MaxDrawCount) rather than supplied directly, mirroring
  /// `drawMeshTasksIndirectCount`'s own count-buffer shape exactly.
  void drawIndirectCount(RecordedCommand::Kind Op, Buffer *IndirectBuffer,
                        uint64_t Offset, Buffer *CountBuf,
                        uint64_t CountOffset, uint32_t MaxDrawCount,
                        uint32_t Stride) {
    RecordedCommand Cmd;
    Cmd.Op = Op;
    Cmd.IndirectBuffer = IndirectBuffer;
    Cmd.IndirectOffset = Offset;
    Cmd.CountBuffer = CountBuf;
    Cmd.CountBufferOffset = CountOffset;
    Cmd.Count[0] = MaxDrawCount;
    Cmd.DstSize = Stride;
    Commands.push_back(Cmd);
  }
  /// (V6) `vkCmdDrawIndexed`.
  void drawIndexed(uint32_t IndexCount, uint32_t InstanceCount,
                   uint32_t FirstIndex, int32_t VertexOffset,
                   uint32_t FirstInstance) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::DrawIndexed;
    Cmd.VertexOrIndexCount = IndexCount;
    Cmd.InstanceCount = InstanceCount;
    Cmd.FirstVertexOrIndex = FirstIndex;
    Cmd.VertexOffset = VertexOffset;
    Cmd.FirstInstance = FirstInstance;
    Commands.push_back(Cmd);
  }
  /// (roadmap H6f) `vkCmdDrawMeshTasksEXT`: dispatches \p GroupCountX *
  /// \p GroupCountY * \p GroupCountZ mesh (or, with a bound task stage,
  /// task) workgroups directly, mirroring `vkCmdDispatch`'s own direct
  /// group-count shape.
  void drawMeshTasks(uint32_t GroupCountX, uint32_t GroupCountY,
                     uint32_t GroupCountZ) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::DrawMeshTasks;
    Cmd.Count = {GroupCountX, GroupCountY, GroupCountZ};
    Commands.push_back(Cmd);
  }
  /// (roadmap H6f) `vkCmdDrawMeshTasksIndirectEXT`: reads \p DrawCount
  /// `VkDrawMeshTasksIndirectCommandEXT` structures from \p IndirectBuffer
  /// at \p Offset with \p Stride, mirroring `drawIndirect`'s own shape.
  void drawMeshTasksIndirect(Buffer *IndirectBuf, uint64_t Offset,
                            uint32_t DrawCount, uint32_t Stride) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::DrawMeshTasksIndirect;
    Cmd.IndirectBuffer = IndirectBuf;
    Cmd.IndirectOffset = Offset;
    Cmd.Count[0] = DrawCount;
    Cmd.DstSize = Stride;
    Commands.push_back(Cmd);
  }
  /// (roadmap H6f) `vkCmdDrawMeshTasksIndirectCountEXT`: like
  /// `drawMeshTasksIndirect` above, but the actual draw count is itself
  /// read from \p CountBuf at \p CountOffset (a single `uint32_t`,
  /// clamped to \p MaxDrawCount) rather than supplied directly.
  void drawMeshTasksIndirectCount(Buffer *IndirectBuf, uint64_t Offset,
                                 Buffer *CountBuf, uint64_t CountOffset,
                                 uint32_t MaxDrawCount, uint32_t Stride) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::DrawMeshTasksIndirectCount;
    Cmd.IndirectBuffer = IndirectBuf;
    Cmd.IndirectOffset = Offset;
    Cmd.CountBuffer = CountBuf;
    Cmd.CountBufferOffset = CountOffset;
    Cmd.Count[0] = MaxDrawCount;
    Cmd.DstSize = Stride;
    Commands.push_back(Cmd);
  }

  /// (roadmap H21b) `vkCmdBindTransformFeedbackBuffersEXT`: \p Sizes may be
  /// shorter than \p Buffers (a null `pSizes`), matching
  /// `bindVertexBuffers`'s own `Strides` shape -- each missing entry means
  /// "through the end of the buffer" (`VK_WHOLE_SIZE`), filled in when this
  /// command replays (mirroring `VkWholeSize`'s own reuse for
  /// `bindIndexBuffer`'s `Size`).
  void bindTransformFeedbackBuffers(uint32_t FirstBinding,
                                    std::vector<Buffer *> Buffers,
                                    std::vector<VkDeviceSize> Offsets,
                                    std::vector<VkDeviceSize> Sizes) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::BindTransformFeedbackBuffers;
    Cmd.FirstSet = FirstBinding;
    Cmd.XfbBuffers = std::move(Buffers);
    Cmd.XfbBufferOffsets = std::move(Offsets);
    Cmd.XfbBufferSizes = std::move(Sizes);
    Commands.push_back(std::move(Cmd));
  }
  /// (roadmap H21b) `vkCmdBeginTransformFeedbackEXT`: \p CounterBuffers/
  /// \p CounterBufferOffsets (both possibly empty, for a null
  /// `pCounterBuffers`) name where each bound transform-feedback buffer
  /// should *resume* counting from, rather than restarting at 0 -- not yet
  /// consumed by anything, since no real capture exists yet to resume
  /// (roadmap H21c).
  void beginTransformFeedback(uint32_t FirstCounterBuffer,
                              std::vector<Buffer *> CounterBuffers,
                              std::vector<VkDeviceSize> CounterBufferOffsets) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::BeginTransformFeedback;
    Cmd.FirstSet = FirstCounterBuffer;
    Cmd.XfbBuffers = std::move(CounterBuffers);
    Cmd.XfbBufferOffsets = std::move(CounterBufferOffsets);
    Commands.push_back(std::move(Cmd));
  }
  /// (roadmap H21b) `vkCmdEndTransformFeedbackEXT`: like
  /// `beginTransformFeedback` above, but every named counter buffer is
  /// *written* to at execution time (the byte count captured since the
  /// matching begin) rather than read from.
  void endTransformFeedback(uint32_t FirstCounterBuffer,
                            std::vector<Buffer *> CounterBuffers,
                            std::vector<VkDeviceSize> CounterBufferOffsets) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::EndTransformFeedback;
    Cmd.FirstSet = FirstCounterBuffer;
    Cmd.XfbBuffers = std::move(CounterBuffers);
    Cmd.XfbBufferOffsets = std::move(CounterBufferOffsets);
    Commands.push_back(std::move(Cmd));
  }
  /// (roadmap H21b) `vkCmdDrawIndirectByteCountEXT`: draws \p InstanceCount
  /// instances of a vertex count computed from a single `uint32_t` byte
  /// count read from \p CounterBuffer at \p CounterBufferOffset at
  /// execution time (`(byteCount - CounterOffset) / VertexStride`),
  /// mirroring `drawIndirect`'s own "read the real argument at execution
  /// time" shape. `SrcBuffer`/`DstOffset` are reused for the counter
  /// buffer/offset (distinct from `IndirectBuffer` above, which no
  /// `DrawIndirectByteCount` command uses), `FillData` for
  /// `CounterOffset`, and `DstSize` for `VertexStride`.
  void drawIndirectByteCount(uint32_t InstanceCount, uint32_t FirstInstance,
                             Buffer *CounterBuffer,
                             VkDeviceSize CounterBufferOffset,
                             uint32_t CounterOffset, uint32_t VertexStride) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::DrawIndirectByteCount;
    Cmd.InstanceCount = InstanceCount;
    Cmd.FirstInstance = FirstInstance;
    Cmd.SrcBuffer = CounterBuffer;
    Cmd.DstOffset = CounterBufferOffset;
    Cmd.FillData = CounterOffset;
    Cmd.DstSize = VertexStride;
    Commands.push_back(Cmd);
  }

  /// Records one acceleration-structure command; \p Pool is the query pool
  /// a property write targets (retained like any other query pool).
  void recordAccelerationStructureCommand(
      std::shared_ptr<const AccelerationStructureCommand> Op,
      QueryPool *Pool = nullptr) {
    RecordedCommand Cmd;
    Cmd.Op = RecordedCommand::Kind::AccelerationStructureOp;
    Cmd.AccelerationStructureOp = std::move(Op);
    Cmd.TargetQueryPool = Pool;
    Commands.push_back(std::move(Cmd));
  }

  /// Records a `TraceRays*` command (see `RecordedCommand::ShaderTables`).
  void traceRays(RecordedCommand::Kind Op,
                 const std::array<VkStridedDeviceAddressRegionKHR, 4> &Tables,
                 std::array<uint32_t, 3> LaunchSize,
                 VkDeviceAddress IndirectAddress) {
    RecordedCommand Cmd;
    Cmd.Op = Op;
    Cmd.ShaderTables = Tables;
    Cmd.Count = LaunchSize;
    Cmd.IndirectAddress = IndirectAddress;
    Commands.push_back(std::move(Cmd));
  }

  llvm::ArrayRef<RecordedCommand> commands() const { return Commands; }

  void setPhysicalDeviceInfo(const PhysicalDeviceInfo *Info) {
    this->Info = Info;
  }
  const PhysicalDeviceInfo *getPhysicalDeviceInfo() const { return Info; }
  void setComputePool(llvm::ThreadPoolInterface *Pool) { ComputePool = Pool; }
  llvm::ThreadPoolInterface *getComputePool() const { return ComputePool; }

private:
  /// (roadmap F12) Returns a new push descriptor set snapshot for slot
  /// \p Set: a fresh copy of whatever slot \p Set's own most-recently
  /// pushed snapshot held, if its layout matches \p Layout ("can be
  /// updated incrementally", `vkCmdPushDescriptorSet`'s own spec text --
  /// each push must build on the previous one's writes rather than starting
  /// over), or an empty one otherwise: a different layout for the same
  /// slot "disturbs" its push descriptor set exactly like binding an
  /// incompatible real descriptor set does, so its previous contents must
  /// not leak into the new layout's own binding numbers. A *copy* rather
  /// than the same mutated-in-place object is required because commands
  /// only take effect when this command buffer is later executed
  /// (`executeCommandBuffer`), by which time every recorded push has
  /// already happened -- an earlier `BindDescriptorSets` command recorded
  /// against the previous snapshot must keep seeing that snapshot's own
  /// point-in-time contents, not whatever a later push in the same
  /// recording went on to add.
  DescriptorSet *
  getOrCreatePushDescriptorSet(uint32_t Set, const DescriptorSetLayout &Layout);
  /// (roadmap F12) Clears both push-descriptor-set members below, out of
  /// line for the same reason the constructor/destructor are
  /// (`DescriptorSet`'s complete type). Called by `begin`/`reset`.
  void clearPushDescriptorSets();

  std::vector<RecordedCommand> Commands;
  /// (roadmap F12) Owns every push descriptor set snapshot this command
  /// buffer's current recording has ever created via `pushDescriptorSet`/
  /// `pushDescriptorSetWithTemplate` -- kept alive because an earlier
  /// `BindDescriptorSets` command may still reference an earlier snapshot
  /// (see `getOrCreatePushDescriptorSet`'s own comment), not just the
  /// latest one. Cleared by `begin`/`reset`.
  std::vector<std::unique_ptr<DescriptorSet>> PushDescriptorSetStorage;
  /// (roadmap F12) Slot number -> that slot's own most-recently created
  /// snapshot (a non-owning pointer into `PushDescriptorSetStorage`),
  /// consulted by `getOrCreatePushDescriptorSet` to decide what the next
  /// push to that slot should copy forward. Cleared by `begin`/`reset`.
  std::map<uint32_t, DescriptorSet *> CurrentPushDescriptorSets;
  /// (roadmap L381 follow-on) Slot number -> the original
  /// `VkDescriptorSetLayout`'s own `DescriptorSetLayout *` identity that
  /// slot's current snapshot was created against, kept *separately* from
  /// the snapshot itself: `DescriptorSet::getLayout()` returns a
  /// by-value copy embedded in the snapshot (see that class's own
  /// `Layout` comment), so its address can never equal the original
  /// layout's address even when every push to a slot names the very same
  /// `VkDescriptorSetLayout` throughout -- comparing `getLayout()`'s
  /// address here would wrongly treat every push as a layout change and
  /// start a fresh, empty snapshot each time instead of accumulating
  /// into the previous one. Cleared by `begin`/`reset`, alongside
  /// `CurrentPushDescriptorSets`.
  std::map<uint32_t, const DescriptorSetLayout *> CurrentPushDescriptorSetLayouts;
  bool Recording = false;
  const PhysicalDeviceInfo *Info = nullptr;
  llvm::ThreadPoolInterface *ComputePool = nullptr;
  VkCommandBufferLevel Level;
};

/// A `VkCommandPool`: allocator and reset domain for the command buffers
/// allocated from it (see "Object Model"). Owns every `CommandBuffer`
/// allocated from it, matching Vulkan's pool-owns-its-buffers lifetime.
class CommandPool {
public:
  explicit CommandPool(const PhysicalDeviceInfo &Info,
                       llvm::ThreadPoolInterface *ComputePool = nullptr)
      : Info(&Info), ComputePool(ComputePool) {}
  ~CommandPool();

  CommandBuffer *allocate(VkCommandBufferLevel Level) {
    auto Buf = std::make_unique<CommandBuffer>(Level);
    Buf->setPhysicalDeviceInfo(Info);
    Buf->setComputePool(ComputePool);
    CommandBuffer *Result = Buf.get();
    Buffers.push_back(std::move(Buf));
    return Result;
  }

  /// (Roadmap L422) Out of line (`CommandBuffer.cpp`): must route through
  /// `destroyOrDeferCommandBuffer`, which needs `CommandBuffer`'s own
  /// `PendingExecutionRefCounted` half (see its own comment) just like
  /// `DescriptorPool::free`'s identical `L410` precedent.
  void free(CommandBuffer *Buf);

  /// `vkResetCommandPool`: resets every command buffer allocated from this
  /// pool to the initial state, without freeing them (see "Object Model":
  /// "Accounting and storage ownership").
  void reset() {
    for (auto &Buf : Buffers)
      Buf->reset();
  }

private:
  const PhysicalDeviceInfo *Info;
  llvm::ThreadPoolInterface *ComputePool;
  std::vector<std::unique_ptr<CommandBuffer>> Buffers;
};

/// Executes \p CmdBuf's recorded commands in order, per "Queues,
/// Scheduling, and Synchronization": queue order -> submission order ->
/// command-buffer order -> command order. Each dispatch command's group
/// dimensions are validated against `maxComputeWorkGroupCount` here, at
/// execution time uniformly for direct, base, and indirect dispatch (see
/// "Command Buffers": "validates indirect arguments if applicable"), since
/// an indirect dispatch's counts are not known until its source buffer is
/// read.
llvm::Error executeCommandBuffer(const CommandBuffer &CmdBuf,
                                 Device *ExecutionDevice = nullptr,
                                 ExecutionProgress *Progress = nullptr);

} // namespace feme::vulkan

#endif // FEME_LIB_VULKAN_COMMANDBUFFER_H
