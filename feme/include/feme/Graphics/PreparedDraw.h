//===- PreparedDraw.h - FeMe software graphics executor draw state -*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file declares feme::graphics::PreparedDraw, the dynamic per-draw
// state counterpart to Pipeline.h's `GraphicsPipeline` (roadmap R31,
// "FeMeGraphics skeleton" -- see feme/docs/Roadmap.md and the "Normalized
// pipeline" section of feme/docs/FeMeGraphicsDesign.md): "Dynamic API state
// is supplied in a PreparedDraw. The frontend validates and normalizes it
// before execution."
//
// Like `GraphicsPipeline`, this is a *description*: it snapshots the
// resources, vertex data, attachments and draw counts one draw needs, owned
// for its duration ("Threading and Lifetime Rules" in
// feme/docs/FeMeGraphicsDesign.md), but implements no fetch/assembly/raster
// logic itself. Roadmap R32 ("Basic triangle pipeline") adds the executor
// (Executor.h) that consumes one.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_GRAPHICS_PREPAREDDRAW_H
#define FEME_GRAPHICS_PREPAREDDRAW_H

#include "feme/Target/CPU/ResourceHeap.h"
#include "feme/Target/CPU/RuntimeABI.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

namespace feme::graphics {

/// One vertex attribute a bound vertex buffer supplies: the shader-input
/// location it feeds, its storage format, and its byte offset within one
/// buffer element -- matching the scene YAML's own `vertex-buffers[].
/// attributes[]` entry shape ("Textual scene and image fixtures" in
/// feme/docs/Design.md) one-for-one, since the executor's vertex fetch
/// (roadmap R32) needs exactly this to convert bound bytes into a vertex
/// shader's input signature elements.
struct VertexAttribute {
  uint32_t Location = 0;
  cpu::ResourceFormat Format = cpu::ResourceFormat::Unknown;
  uint32_t Offset = 0;
  /// How many of the format's channels are fetched; the rest take the
  /// missing-component defaults (0, 0, 0, 1). D3D's `B8G8R8X8_UNORM` reads
  /// `B8G8R8A8_UNORM` with 3, and stock WARP fetches none of a 16-bit
  /// packed format, so FeMe's WARP driver binds those with 0.
  uint32_t MaxChannels = 4;
};

/// One bound vertex buffer: a byte range, the stride between consecutive
/// elements, and the attributes it supplies, matching the scene YAML's own
/// `vertex-buffers` entry shape ("Textual scene and image fixtures" in
/// feme/docs/Design.md).
struct VertexBufferBinding {
  uint32_t Binding = 0;
  uint32_t Stride = 0;
  llvm::ArrayRef<uint8_t> Data;
  llvm::ArrayRef<VertexAttribute> Attributes;
  /// Whether this binding advances per vertex or per instance
  /// (`VkVertexInputRate`): a per-instance binding is indexed by the
  /// invocation's instance index rather than its vertex index.
  bool PerInstance = false;
  /// (roadmap F6) `VK_KHR_vertex_attribute_divisor`'s per-binding instance
  /// divisor, only meaningful when `PerInstance` is set: `1` (the default)
  /// is core 1.0's own "one fetch per instance" behavior, any other value
  /// makes the fetch advance once every `Divisor` instances instead, and
  /// `0` (`vertexAttributeInstanceRateZeroDivisor`) means every instance
  /// reads the same vertex, at `firstInstance`.
  uint32_t Divisor = 1;
};

/// The scalar type an index buffer's elements store.
enum class IndexType : uint8_t {
  UInt8,
  UInt16,
  UInt32,
};

/// A bound index buffer for an indexed draw (`DrawCommand::Indexed`).
struct IndexBufferBinding {
  IndexType Type = IndexType::UInt32;
  llvm::ArrayRef<uint8_t> Data;
};

/// A normalized viewport: pixel-space rectangle plus the depth range it
/// maps the clip-space [-1, 1] Z range onto.
struct ViewportState {
  float X = 0.0f;
  float Y = 0.0f;
  float Width = 0.0f;
  float Height = 0.0f;
  float MinDepth = 0.0f;
  float MaxDepth = 1.0f;
};

/// A pixel-space scissor rectangle.
struct ScissorRect {
  int32_t X = 0;
  int32_t Y = 0;
  uint32_t Width = 0;
  uint32_t Height = 0;
};

/// One color attachment the draw renders into: the backing storage plus its
/// extent/format identity (`cpu::ResourceFormat`/width/height must agree
/// with the owning `GraphicsPipeline`'s own `AttachmentFormat`, checked at
/// prepare time once the executor lands in roadmap R32).
struct AttachmentView {
  llvm::MutableArrayRef<uint8_t> Data;
  cpu::ResourceFormat Format = cpu::ResourceFormat::Unknown;
  uint32_t Width = 0;
  uint32_t Height = 0;
  /// The number of array layers `Data` holds (roadmap R34, "layered
  /// rendering" -- see `feme::graphics::resolveRenderTargetArrayLayer` in
  /// LayeredRendering.h), each `Width * Height * (bytes per pixel)` bytes,
  /// stored consecutively layer-major. `1` for a non-layered attachment
  /// (every draw before R34, and any R34 draw whose pre-raster stages
  /// write no `RenderTargetArrayIndex` output, since that output is what
  /// selects a layer other than 0).
  uint32_t ArrayLayers = 1;
};

/// (Roadmap L379(a)) How a multisample color attachment's resolve step
/// combines its samples into the single-sample resolve attachment, mirroring
/// `VkResolveModeFlagBits`'s two color-legal values (`VK_RESOLVE_MODE_
/// AVERAGE_BIT`/`VK_RESOLVE_MODE_SAMPLE_ZERO_BIT`) without leaking the
/// Vulkan API type into this API-agnostic layer (see `VertexAttribute`'s own
/// comment on why Pipeline.h/PreparedDraw.h avoid Vulkan-specific enums).
/// `Average` is the box-filter mean this executor has always computed, only
/// ever correct for non-integer formats; `SampleZero` instead copies sample
/// 0 verbatim, the only mode defined (and that the Vulkan spec requires) for
/// an integer color format, where "averaging" raw integer bit patterns is
/// not meaningful.
enum class ColorResolveMode : uint8_t {
  Average,
  SampleZero,
};

/// The optional depth/stencil attachments a draw tests/writes against
/// (roadmap R33, "Depth, stencil, blending, and multisampling"; combined-
/// format support added by roadmap C1, "Mandatory formats"). For a pure
/// depth (`D16_UNORM`/`D32_FLOAT`) or pure stencil (`S8_UINT`) attachment,
/// `Depth` and `Stencil` are two separate single-component images. For a
/// combined format (`D24_UNORM_S8_UINT`), both are bound and share the
/// same underlying storage (one 4-byte word per texel: the low 24 bits
/// depth, the high byte stencil) -- `feme::graphics::packDepthClear`/
/// `packStencilClear` (and the executor's own `readDepth`/`writeDepth`/
/// `readStencil`/`writeStencil`) are read-modify-writes of only their own
/// half, so testing/writing one never corrupts the other. An empty `Data`
/// member means that attachment is not bound; `Pipeline`'s
/// `DepthState::TestEnable`/`WriteEnable` and `StencilState::TestEnable`
/// require the matching attachment to be bound.
struct DepthStencilAttachment {
  AttachmentView Depth;
  AttachmentView Stencil;
};

/// One non-indexed or indexed draw command, matching the scene YAML's own
/// `draws` entry shape. A non-indexed draw (`Indexed == false`) fetches
/// vertex `FirstVertex + i` for `i` in `[0, VertexCount)`; an indexed draw
/// looks `i` up through the bound index buffer at `FirstIndex + i` instead,
/// adding `VertexOffset` to the index it reads (`VertexCount` is then the
/// index count), matching Vulkan/Direct3D's own indexed-draw semantics.
struct DrawCommand {
  uint32_t VertexCount = 0;
  uint32_t InstanceCount = 1;
  uint32_t FirstVertex = 0;
  uint32_t FirstInstance = 0;
  bool Indexed = false;
  uint32_t FirstIndex = 0;
  int32_t VertexOffset = 0;
  /// Direct3D numbers an indexed draw's `SV_VertexID` by the raw index read
  /// from the index buffer, excluding `BaseVertexLocation`; Vulkan's
  /// `VertexIndex` includes `vertexOffset`. Set for the Direct3D numbering.
  bool VertexIDExcludesVertexOffset = false;
  /// SPIR-V's `DrawIndex` builtin (`gl_DrawID`, roadmap K6c): zero for a
  /// direct (`vkCmdDraw`/`vkCmdDrawIndexed`) draw, or the draw's own
  /// zero-based position within its `vkCmdDrawIndirect`/
  /// `vkCmdDrawIndexedIndirect`/`...IndirectCount` command otherwise --
  /// mirrors `MeshDrawCommand::DrawID`'s own meaning for the mesh
  /// pipeline.
  uint32_t DrawID = 0;
  /// Direct3D 12's Shader Model 6.8 `SV_StartVertexLocation`/
  /// `SV_StartInstanceLocation`: the draw's `StartVertexLocation` (or, for an
  /// indexed draw, `BaseVertexLocation`) and `StartInstanceLocation` as the
  /// application passed them. A Direct3D front end that rebases vertex data
  /// itself (leaving `FirstVertex`/`FirstInstance`/`VertexOffset` zero) sets
  /// these so the shader still observes the original values; unset, the
  /// shader-visible base vertex/instance derive from the fields above.
  std::optional<int32_t> ShaderBaseVertex;
  std::optional<uint32_t> ShaderBaseInstance;
};

/// One mesh-pipeline draw command (roadmap H6e), used in place of
/// `DrawCommand` when the bound pipeline runs a mesh stage
/// (`GraphicsPipeline::hasMeshStages()`): a mesh pipeline has no vertex
/// buffers, index buffer, or topology to assemble primitives from, only a
/// workgroup count to dispatch.
///
/// When the pipeline has no task (amplification) stage
/// (`!GraphicsPipeline::hasTaskStage()`), `GroupCount` is the mesh stage's
/// own direct workgroup dispatch, mirroring `vkCmdDrawMeshTasksEXT(x, y,
/// z)`'s own argument shape (roadmap H6f wires the real Vulkan entry point
/// onto this same field once it exists). When a task stage is bound
/// instead, `GroupCount` is the *task* stage's own dispatch (mirroring
/// `vkCmdDispatch`'s shape) -- each dispatched task workgroup's own
/// `EmitMeshTasksEXT` call is what actually decides how many mesh
/// workgroups it drives (`feme::graphics::AmplificationDispatchQueue`).
struct MeshDrawCommand {
  std::array<uint32_t, 3> GroupCount{1, 1, 1};
  /// SPIR-V's `DrawIndex` builtin (`gl_DrawID`), the zero-based index of
  /// this draw within its own multi-draw indirect command (roadmap H6p):
  /// zero for a direct (`vkCmdDrawMeshTasksEXT`) draw, or the draw's own
  /// position for `vkCmdDrawMeshTasksIndirectEXT`/
  /// `vkCmdDrawMeshTasksIndirectCountEXT` -- mirrors
  /// `FemeVertexInvocation::DrawID`'s own meaning for the vertex pipeline.
  uint32_t DrawID = 0;
};

/// A snapshot of one draw's dynamic state: color attachments, viewport and
/// scissor arrays, bound vertex buffers, the resource heap the vertex/fragment
/// stages read from, and the draw commands to execute against them. Owned
/// for the prepared draw's duration, exactly like `cpu::DispatchResources`
/// is owned for one dispatch's duration -- neither type copies the
/// buffers/heaps it references.
struct PreparedDraw {
  PreparedDraw() {
    Viewports.push_back(ViewportState{});
    Scissors.push_back(ScissorRect{});
  }

  llvm::MutableArrayRef<AttachmentView> Attachments;
  DepthStencilAttachment DepthStencil;
  /// The viewport array this draw may index by `ViewportArrayIndex`
  /// (`gl_ViewportIndex`), or element 0 only for the long-standing common
  /// case with no explicit viewport selection.
  llvm::SmallVector<ViewportState, 1> Viewports;
  /// The scissor array paired with `Viewports`: element 0 is the common case,
  /// and a primitive routed to viewport `I` is also clipped against scissor
  /// `I`, matching Vulkan's viewport-array state model.
  llvm::SmallVector<ScissorRect, 1> Scissors;
  llvm::ArrayRef<VertexBufferBinding> VertexBuffers;
  IndexBufferBinding IndexBuffer;
  /// Direct3D 12's strip-cut index (`IBStripCutValue`). When set, an indexed
  /// draw ends the current primitive at every raw index equal to this value
  /// for every topology, not just strips and fans: a list primitive that
  /// would contain the cut index is dropped and list assembly resumes after
  /// it. Takes precedence over the pipeline's primitive-restart state.
  std::optional<uint32_t> CutIndex;
  cpu::DispatchResources Resources;
  /// The fragment stage's resources when they differ from the vertex
  /// stage's (Direct3D binds each stage through its own root-signature
  /// visibility). Null means the fragment stage also reads `Resources`.
  const cpu::DispatchResources *FragmentResources = nullptr;
  /// The geometry stage's resources when they differ from the vertex
  /// stage's, as for `FragmentResources`.
  const cpu::DispatchResources *GeometryResources = nullptr;
  /// The hull control-point phase's, patch-constant phase's and domain
  /// stage's resources, as for `FragmentResources`.
  const cpu::DispatchResources *HullResources = nullptr;
  const cpu::DispatchResources *PatchConstantResources = nullptr;
  const cpu::DispatchResources *DomainResources = nullptr;
  /// The task stage's resources when they differ from the mesh stage's
  /// (`Resources`), as for `FragmentResources`.
  const cpu::DispatchResources *TaskResources = nullptr;
  llvm::ArrayRef<DrawCommand> Draws;
  /// (roadmap H6e) The mesh-pipeline draw commands to execute, used
  /// instead of `Draws` when the bound pipeline runs a mesh stage
  /// (`GraphicsPipeline::hasMeshStages()`) -- `executeDraws` requires
  /// exactly one of `Draws`/`MeshDraws` to be non-empty, matching which of
  /// the two mutually exclusive pre-rasterization chains the pipeline
  /// runs.
  llvm::ArrayRef<MeshDrawCommand> MeshDraws;
  /// When the pipeline's sample count is greater than 1, `Attachments`
  /// stores each color attachment's multisample data (samples interleaved
  /// per pixel: see Executor.cpp's `readDepth` comment for the exact
  /// layout every multisample attachment shares). `ResolveAttachments`,
  /// when non-empty, names one single-sample attachment per entry of
  /// `Attachments` (same index, same format/extent) that the executor
  /// resolves (box-filter average) into once every draw in this
  /// `PreparedDraw` completes -- matching Vulkan/Direct3D's own explicit
  /// resolve-attachment model rather than an implicit "always resolve"
  /// rule. Empty for a single-sample pipeline, which has nothing to
  /// resolve.
  llvm::MutableArrayRef<AttachmentView> ResolveAttachments;
  /// (Roadmap L379(a)) `ColorResolveModes[I]` is the resolve mode for
  /// `ResolveAttachments[I]`, parallel index-for-index with it (so, like
  /// `ResolveAttachments`, only meaningful -- and only ever read -- for an
  /// index whose `ResolveAttachments[I].Data` is non-empty). Empty when
  /// `ResolveAttachments` itself is empty (a single-sample pipeline).
  /// Unlike `ResolveAttachments`, this is never per-multiview-layer sliced:
  /// a resolve mode is a scalar per-attachment property, not per-layer
  /// data.
  llvm::ArrayRef<ColorResolveMode> ColorResolveModes;
  /// (Roadmap K6) `VK_KHR_depth_stencil_resolve`'s own resolve targets,
  /// mirroring `ResolveAttachments`' role for color but for depth/stencil:
  /// a non-empty `Depth`/`Stencil::Data` names the single-sample
  /// attachment half that half of `DepthStencil` resolves into once every
  /// draw in this `PreparedDraw` completes. Only
  /// `VK_RESOLVE_MODE_SAMPLE_ZERO_BIT` is implemented -- sample 0's own
  /// stored value is copied directly (`Executor.cpp`'s resolve step reuses
  /// `readDepth`/`writeDepth`/`readStencil`/`writeStencil`'s existing
  /// per-sample addressing rather than any new averaging path, unlike
  /// color's box filter). Default-constructed (empty `Data`) for a
  /// single-sample pipeline or a multisample one with no depth/stencil
  /// resolve attachment bound.
  DepthStencilAttachment DepthStencilResolve;
  /// Optional accumulator for the exact number of samples this draw's
  /// fragments leave surviving the final depth/stencil test -- the quantity
  /// `VK_QUERY_TYPE_OCCLUSION` queries report. Null when no caller needs it.
  uint64_t *PassedSampleCounter = nullptr;
  /// (roadmap H9) `VK_QUERY_TYPE_PIPELINE_STATISTICS`'s own ten
  /// draw-scoped counters (`VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_
  /// INVOCATIONS_BIT` is dispatch-scoped instead -- see
  /// `CommandBuffer.cpp`'s `runDispatch`). Mirrors `PassedSampleCounter`'s
  /// own pattern: null (the common case, no pipeline-statistics query
  /// currently active) costs this draw nothing; non-null names one
  /// caller-owned accumulator `executeDraws` adds this one draw's own
  /// contribution into, which the caller (`CommandBuffer.cpp`'s
  /// `runPreparedDraw`/`runMeshDraw`) then sums into every currently
  /// active `VK_QUERY_TYPE_PIPELINE_STATISTICS` query pool slot -- exactly
  /// as a query's begin/end scope can span multiple draws, each summing
  /// its own contribution in turn.
  struct PipelineStatsCounters {
    /// Vertices read by the input-assembly stage (one per vertex-shader
    /// invocation for a non-tessellated draw; not meaningful on its own
    /// for a tessellated one, which counts patches instead -- see
    /// `InputAssemblyPrimitives`).
    uint64_t InputAssemblyVertices = 0;
    /// Primitives assembled by input assembly: one per patch for a
    /// tessellated draw (the patch is what IA feeds the tessellator),
    /// one per topology-assembled triangle/line/point otherwise.
    uint64_t InputAssemblyPrimitives = 0;
    uint64_t VertexShaderInvocations = 0;
    uint64_t GeometryShaderInvocations = 0;
    uint64_t GeometryShaderPrimitives = 0;
    /// Primitives entering/leaving the clip stage, counted the same way
    /// for every pre-rasterization chain (vertex, tessellation, geometry,
    /// mesh) since all four funnel through `Executor.cpp`'s own single
    /// `RasterizePrimitives` lambda.
    uint64_t ClippingInvocations = 0;
    uint64_t ClippingPrimitives = 0;
    uint64_t FragmentShaderInvocations = 0;
    uint64_t TessControlShaderPatches = 0;
    uint64_t TessEvalShaderInvocations = 0;
    /// Task and mesh workgroups dispatched, and the mesh primitives they
    /// output that `CullPrimitive` does not cull.
    uint64_t TaskShaderWorkgroups = 0;
    uint64_t MeshShaderWorkgroups = 0;
    uint64_t MeshShaderPrimitives = 0;
    /// (roadmap H21d) Per-geometry-shader-output-stream primitive counts,
    /// keyed by `layout(stream=N)` (`SignatureElement::Stream`), for every
    /// stream *other than* `RasterizationStream` (`Executor.cpp`'s own
    /// `GSOutputElementsByStream` loop) -- `RasterizationStream`'s own
    /// count stays exactly `ClippingInvocations` above, unchanged, since
    /// that is the value every already-passing `VK_QUERY_TYPE_PRIMITIVES_
    /// GENERATED_EXT` default/stream-0 CTS case already confirms correct.
    /// A `vkCmdBeginQueryIndexedEXT`-scoped query for any other stream
    /// (`CommandBuffer.cpp`'s `accumulatePipelineStats`) reads its own
    /// entry here instead. Empty for any non-geometry-shader draw.
    llvm::SmallDenseMap<uint32_t, uint64_t, 4> PrimitivesGeneratedByStream;
  };
  PipelineStatsCounters *Stats = nullptr;
  /// (roadmap H21c) One entry per currently-bound `VK_EXT_transform_
  /// feedback` buffer (`vkCmdBindTransformFeedbackBuffersEXT`'s own
  /// binding index, matching `feme::SignatureElement::XfbBuffer`'s
  /// value): the buffer's own writable byte range, and a pointer to a
  /// caller-owned running byte counter this draw's own vertex-shader-only
  /// capture (see "Transform feedback capture" in Executor.cpp)
  /// accumulates into across every draw in the same
  /// `vkCmdBeginTransformFeedbackEXT`/`vkCmdEndTransformFeedbackEXT`
  /// scope -- mirroring `PassedSampleCounter`/`Stats`'s own "null costs
  /// nothing, non-null names a caller-owned accumulator" pattern.
  /// `vkCmdEndTransformFeedbackEXT` (`CommandBuffer.cpp`) reads the final
  /// accumulated value back out to report to its own counter buffer.
  /// Empty when no transform-feedback scope is currently active (the
  /// common case for every draw), or for a pipeline with a tessellation/
  /// geometry stage (roadmap H21c is scoped to a vertex-shader-only
  /// pipeline's own direct output; a later roadmap H21 row may extend
  /// capture to source from the domain/geometry stage's output instead).
  struct XfbCaptureBuffer {
    llvm::MutableArrayRef<uint8_t> Data;
    uint64_t *CapturedBytes = nullptr;
  };
  llvm::ArrayRef<XfbCaptureBuffer> XfbBuffers;
  /// Direct3D stream output, captured from the last pre-rasterization
  /// stage's output primitives. Unlike `XfbBuffers`, only whole primitives
  /// are written: a primitive that does not fit in every buffer its stream
  /// writes is dropped, and still counts towards PrimitivesStorageNeeded.
  struct D3DStreamOutputEntry {
    uint32_t Stream = 0;
    uint32_t OutputSlot = 0;
    /// The captured output element, or none for a gap.
    std::optional<uint32_t> ElementID;
    uint32_t Row = 0;
    /// Absolute register components [FirstComponent, +ComponentCount).
    uint32_t FirstComponent = 0;
    uint32_t ComponentCount = 0;
  };
  struct D3DStreamOutputBuffer {
    /// The bound view's bytes; empty when the slot is unbound.
    llvm::MutableArrayRef<uint8_t> Data;
    /// The BufferFilledSize: the byte offset of the next write, read before
    /// and written after this draw. Null starts at offset zero.
    uint32_t *FilledSize = nullptr;
  };
  struct D3DStreamOutputCounters {
    uint64_t PrimitivesWritten = 0;
    uint64_t PrimitivesStorageNeeded = 0;
  };
  struct D3DStreamOutputState {
    llvm::ArrayRef<D3DStreamOutputEntry> Entries;
    std::array<uint32_t, 4> Strides{};
    std::array<D3DStreamOutputBuffer, 4> Buffers{};
    /// Per-stream counters this draw adds into; null when unused.
    std::array<D3DStreamOutputCounters, 4> *Counters = nullptr;
  };
  const D3DStreamOutputState *D3DStreamOutput = nullptr;
  /// (roadmap F8) `vkCmdSetRenderingAttachmentLocations`'s current mapping,
  /// in the same shape `VkRenderingAttachmentLocationInfo::
  /// pColorAttachmentLocations` uses: element `Location` names the
  /// `Attachments` index that fragment shader output `Location` writes
  /// into, or `VK_ATTACHMENT_UNUSED` if `Location` writes nowhere (its
  /// value is discarded). Empty means the identity mapping (`Location ==
  /// attachment index`), the default every `vkCmdBeginRendering` instance
  /// resets to.
  llvm::ArrayRef<uint32_t> ColorAttachmentLocations;
  /// (roadmap F8a) One `cpu::FemeImageDescriptor` per logical input-
  /// attachment index a fragment shader's `subpassLoad()` may name,
  /// resolved by `feme::vulkan::runDraw` (CommandBuffer.cpp) from the
  /// currently-bound color/depth/stencil attachments through
  /// `vkCmdSetRenderingInputAttachmentIndices`'s mapping -- see
  /// `cpu::FemeShaderResources::SubpassInputHeap`'s comment. Empty when no
  /// input-attachment index is mapped at all (the common case for a draw
  /// that never calls `vkCmdSetRenderingInputAttachmentIndices`).
  llvm::ArrayRef<cpu::FemeImageDescriptor> SubpassInputHeap;
  /// (Roadmap H2) The multiview render-pass instance view this draw is
  /// running for, or 0 for a non-multiview draw. `Attachments`/
  /// `DepthStencil` are already sliced down to the one array layer this
  /// view writes (`feme::vulkan::runDraw` selects it before calling
  /// `executeDraws`, since a `VkRenderPassMultiviewCreateInfo`/
  /// `VkRenderingInfo::viewMask` bit maps 1:1 onto the same-numbered
  /// attachment layer when no stage writes `RenderTargetArrayIndex`
  /// explicitly -- see RenderPass.h's `RenderTargetBinding::ViewMask`); the
  /// executor only needs this value to source a vertex/fragment stage's
  /// `gl_ViewIndex` input (`SignatureSystemValue::ViewIndex`). When no
  /// pre-raster stage writes `RenderTargetArrayIndex`, this is also the
  /// default array layer a multiview draw targets.
  uint32_t ViewIndex = 0;
  /// Direct3D view instancing (`D3DRasterization` draws only): this view's
  /// offsets, added to the viewport and render-target array indices the
  /// pre-raster stages write before they select a viewport, scissor and
  /// layer. The pixel shader still reads back the indices as written.
  uint32_t D3DViewportOffset = 0;
  uint32_t D3DLayerOffset = 0;
  /// The Direct3D 12 per-draw shading rate (`D3D12_SHADING_RATE`). Under
  /// Direct3D rasterization, a value other than 1x1 shades triangles
  /// coarsely; see `executeDraws`.
  uint32_t D3DShadingRate = 0;
  /// Programmable sample positions replacing the pipeline's pattern when
  /// CustomSampleCount equals its rasterization sample count. Offsets are
  /// relative to the pixel's top-left corner; pixel (x & 1) + (y & 1) * 2
  /// of a repeating 2x2 grid uses its own row, and a one-pixel pattern
  /// repeats one row into all four.
  uint32_t CustomSampleCount = 0;
  std::array<std::array<std::array<float, 2>, 16>, 4> CustomSamplePositions{};
};

} // namespace feme::graphics

#endif // FEME_GRAPHICS_PREPAREDDRAW_H
