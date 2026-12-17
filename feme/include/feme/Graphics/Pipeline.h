//===- Pipeline.h - FeMe software graphics executor pipeline ---*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file declares feme::graphics::GraphicsPipeline, the normalized,
// immutable pipeline description the software graphics executor consumes
// (roadmap R31, "FeMeGraphics skeleton" -- see feme/docs/Roadmap.md and the
// "Normalized pipeline" section of feme/docs/FeMeGraphicsDesign.md).
//
// This is a *description*, not the executor itself: it owns the compiled
// vertex/fragment stages plus every piece of state affecting how a draw is
// executed, but implements no clip/raster/interpolation logic. Roadmap R32
// ("Basic triangle pipeline") adds the executor that walks a
// `GraphicsPipeline`/`PreparedDraw` pair; see PreparedDraw.h for the
// per-draw dynamic state counterpart.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_GRAPHICS_PIPELINE_H
#define FEME_GRAPHICS_PIPELINE_H

#include "feme/Core/Signature.h"
#include "feme/Graphics/AmplificationDispatch.h"
#include "feme/Graphics/Geometry.h"
#include "feme/Graphics/Mesh.h"
#include "feme/Graphics/PatchPipeline.h"
#include "feme/Target/CPU/ExecutableStage.h"
#include "feme/Target/CPU/RuntimeABI.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace feme::graphics {

/// How vertices are assembled into primitives. `PointList`, `LineList`,
/// `LineStrip`, `TriangleList`, `TriangleStrip`, and `TriangleFan` all have
/// an executor (roadmap R32/C4); the four `*WithAdjacency` topologies do
/// not yet, so a pipeline description must reject one of those rather
/// than silently misinterpret it. The four `*WithAdjacency` topologies
/// (roadmap R34) supply a geometry stage with each primitive's neighboring
/// vertices in addition to its own -- see `topologyHasAdjacency`/
/// `splitListPrimitiveAdjacency` below and "Geometry stages consume
/// assembled primitives plus adjacency" in feme/docs/FeMeGraphicsDesign.md.
enum class PrimitiveTopology : uint8_t {
  PointList,
  LineList,
  LineStrip,
  TriangleList,
  TriangleStrip,
  /// A fan of triangles sharing the first fetched vertex as a common
  /// pivot: primitive `i` (0-based) is `(v0, v[i+1], v[i+2])`. Part of the
  /// same "triangle class" as `TriangleList`/`TriangleStrip` (roadmap C4,
  /// `mapTopology` in feme/lib/Vulkan/GraphicsPipeline.cpp), sharing their
  /// clip/rasterize path with no rasterizer changes -- only a different
  /// per-primitive vertex-index assembly (see `feme::graphics::
  /// executeDraws`'s topology switch).
  TriangleFan,
  LineListWithAdjacency,
  LineStripWithAdjacency,
  TriangleListWithAdjacency,
  TriangleStripWithAdjacency,
  /// A list of tessellation patches
  /// (`VK_PRIMITIVE_TOPOLOGY_PATCH_LIST`/D3D's `*_CONTROL_POINT_PATCHLIST`):
  /// every `GraphicsPipeline::getTessellationState().InputControlPointCount`
  /// consecutive fetched vertices form one patch, and the fixed-function
  /// tessellator -- not this enumeration -- decides what primitives the
  /// rasterizer actually sees (roadmap H4). Only legal on a pipeline with
  /// tessellation stages, and vice versa (see `feme::graphics::
  /// executeDraws`).
  PatchList,
};

/// Whether \p Topology is one of the four "with adjacency" topologies.
bool topologyHasAdjacency(PrimitiveTopology Topology);

/// Whether \p Topology supports `primitiveRestartEnable` (roadmap H5e-b):
/// every strip/fan topology (`LineStrip`, `TriangleStrip`, `TriangleFan`,
/// and, since a geometry stage's adjacency vertices are assembled from the
/// same restartable strip, `LineStripWithAdjacency`/
/// `TriangleStripWithAdjacency`), matching `executeDraws`'s own
/// `RestartEnabled` condition. The remaining "list" topologies have no
/// notion of restarting an assembly in progress and, per
/// `VUID-VkPipelineInputAssemblyStateCreateInfo-topology-00428`/neighbors,
/// must not set `primitiveRestartEnable` (this ICD does not implement
/// `VK_EXT_primitive_topology_list_restart`, which would otherwise permit
/// it).
bool topologySupportsPrimitiveRestart(PrimitiveTopology Topology);

/// The non-adjacency topology sharing \p Topology's assembled primitives,
/// e.g. `TriangleListWithAdjacency` -> `TriangleList`. A geometry stage's
/// own primitives (the ones clipping/rasterization sees) are these;
/// adjacency vertices are visible only inside the geometry invocation. A
/// non-adjacency \p Topology maps to itself.
PrimitiveTopology stripAdjacency(PrimitiveTopology Topology);

/// One list-topology primitive's fetched indices, split into the
/// primitive's own vertices (`Primitive`, in the same order and count as
/// `stripAdjacency(Topology)`'s primitive would fetch) and, for an
/// adjacency topology, its adjacency-only vertices (`Adjacent`, empty for
/// a non-adjacency topology). Matches Vulkan/Direct3D's shared adjacency
/// vertex order: line adjacency is `(adj0, v0, v1, adj1)`; triangle
/// adjacency is `(v0, adj01, v1, adj12, v2, adj20)`.
struct SplitPrimitiveAdjacency {
  llvm::SmallVector<uint32_t, 3> Primitive;
  llvm::SmallVector<uint32_t, 3> Adjacent;
};

/// The number of vertex/index slots one *list*-topology (not strip)
/// primitive occupies: `getListPrimitiveVertexCount(PointList) == 1`,
/// `LineList == 2` (`LineListWithAdjacency == 4`), `TriangleList == 3`
/// (`TriangleListWithAdjacency == 6`). Strip topologies have no fixed
/// per-primitive count (each primitive after the first reuses vertices
/// from the last); splitting a strip topology's adjacency is a documented
/// follow-up (see `splitListPrimitiveAdjacency`'s own comment), so this
/// asserts \p Topology is not a strip topology.
uint32_t getListPrimitiveVertexCount(PrimitiveTopology Topology);

/// Splits one *list*-topology primitive's `getListPrimitiveVertexCount(
/// Topology)` fetched indices in \p FetchedIndices (which must have
/// exactly that many entries) per `SplitPrimitiveAdjacency`'s own comment.
///
/// Scope note: only list topologies are implemented here. A strip
/// topology's adjacency vertices interleave across a sliding window of
/// consecutive primitives rather than each primitive owning a disjoint
/// index range; see `splitStripPrimitiveAdjacency` below for that case.
SplitPrimitiveAdjacency
splitListPrimitiveAdjacency(PrimitiveTopology Topology,
                            llvm::ArrayRef<uint32_t> FetchedIndices);

/// The number of primitives a *strip*-topology's \p IndexCount fetched
/// indices produce, per Direct3D/Vulkan's shared sliding-window convention
/// (\p Topology must be `LineStripWithAdjacency` or
/// `TriangleStripWithAdjacency`): a line strip with adjacency advances its
/// 4-vertex window by 1 each primitive (`IndexCount - 3` primitives, 0 if
/// \p IndexCount < 4); a triangle strip with adjacency advances its
/// 6-vertex window by 2 each primitive (`(IndexCount - 4) / 2` primitives,
/// 0 if \p IndexCount < 6). (Roadmap L359) An odd \p IndexCount is legal,
/// not an error -- it simply leaves one trailing vertex that belongs to
/// no complete window unconsumed, exactly like a plain `TriangleStrip`'s
/// own odd-vertex-count trailing vertex; the division above already
/// floors a whole-triangle count out of that case (e.g. `IndexCount ==
/// 7` yields 1 primitive, the same as `IndexCount == 6`), so this must
/// *not* additionally reject `IndexCount` values that aren't `4 + 2 *
/// primitiveCount`.
uint32_t getStripPrimitiveCount(PrimitiveTopology Topology,
                                uint32_t IndexCount);

/// Splits primitive \p PrimitiveIndex (< `getStripPrimitiveCount(Topology,
/// FetchedIndices.size())`) of a *strip*-topology's full \p FetchedIndices
/// per `SplitPrimitiveAdjacency`'s own comment, following the same
/// Vulkan/Direct3D vertex order `splitListPrimitiveAdjacency` documents
/// (line adjacency `(adj0, v0, v1, adj1)`; triangle adjacency `(v0, adj01,
/// v1, adj12, v2, adj20)`).
///
/// A line strip with adjacency is a simple sliding window: primitive \p
/// PrimitiveIndex's window starts at \p PrimitiveIndex (the "leading
/// vertices are 1, 2, 3, ..." convention), matching Microsoft's "Winding
/// Direction and Leading Vertex Positions" documentation for
/// D3D_PRIMITIVE_TOPOLOGY_*_ADJ.
///
/// (Roadmap L359 follow-up) A triangle strip with adjacency is *not* a
/// simple sliding window, despite its "leading vertices are 0, 2, 4, ..."
/// documentation reading similarly -- GL_EXT_geometry_shader section
/// 10.1.7tsa's own Table 10.X1 special-cases the first primitive, the
/// last primitive, and every interior primitive's odd-vs-even index,
/// because the two "sideways" adjacent vertices of a strip triangle come
/// from whichever neighboring triangle hasn't already been covered by the
/// previous primitive's own window -- which neighbor that is flips every
/// other triangle. See `splitStripPrimitiveAdjacency`'s own
/// implementation comment in Pipeline.cpp for the full case table.
///
/// \p Topology must be `LineStripWithAdjacency` or
/// `TriangleStripWithAdjacency`; a non-adjacency or list topology's strip
/// has no separate adjacency-splitting step (a plain strip's own vertex
/// fetch already produces its primitive directly) and is not accepted
/// here.
SplitPrimitiveAdjacency
splitStripPrimitiveAdjacency(PrimitiveTopology Topology,
                             llvm::ArrayRef<uint32_t> FetchedIndices,
                             uint32_t PrimitiveIndex);

/// Which primitive-facing direction, if any, is discarded before
/// rasterization. `FrontAndBack` (`VK_CULL_MODE_FRONT_AND_BACK`) discards
/// every primitive regardless of winding -- the executor still assembles
/// and clips them, since Vulkan's own model culls per triangle after
/// facing is known, but never rasterizes one.
enum class CullMode : uint8_t {
  None,
  Front,
  Back,
  FrontAndBack,
};

/// How a triangle's own three vertices are rasterized, matching Vulkan's
/// `VkPolygonMode`/Direct3D's `D3D12_FILL_MODE` one-for-one (roadmap H7c;
/// `VK_POLYGON_MODE_FILL_RECTANGLE_NV` is not modeled, since
/// `VK_NV_fill_rectangle` is never advertised). `Line`/`Point` only ever
/// apply to a triangle-class primitive (`RasterPrimitiveClass::Triangle`
/// in Executor.cpp): a real point- or line-topology primitive already
/// rasterizes as itself regardless of this field, per the spec ("the
/// polygonMode ... controls ... the rasterization of polygons", i.e.
/// triangles only).
enum class PolygonMode : uint8_t {
  Fill,
  Line,
  Point,
};

/// Which vertex winding order is front-facing.
enum class FrontFace : uint8_t {
  CounterClockwise,
  Clockwise,
};

/// A depth/stencil comparison function, shared by depth testing and (once
/// stencil lands, roadmap R33) stencil testing.
enum class CompareOp : uint8_t {
  Never,
  Less,
  Equal,
  LessEqual,
  Greater,
  NotEqual,
  GreaterEqual,
  Always,
};

/// How a fragment's color is combined with an attachment's existing value.
/// `Replace` (no blending) matches the scene YAML's own `blend: replace`
/// spelling ("Textual scene and image fixtures" in feme/docs/Design.md).
/// The executor's actual blend behavior is driven by `BlendState` (below,
/// part of `GraphicsPipeline`'s color-attachment state since roadmap R33);
/// this enum is retained only for the scene YAML's simple `blend: replace`
/// spelling and existing call sites that pass it directly.
enum class BlendMode : uint8_t {
  Replace,
};

/// One operand of a blend equation, matching Vulkan's `VkBlendFactor`/
/// Direct3D's `D3D12_BLEND` one-for-one, including the four dual-source
/// (`VK_BLEND_FACTOR_SRC1_*`) factors: `Src1Color`/`Src1Alpha` read the
/// fragment stage's second color output (`SV_Target0`'s `Index=1`
/// companion, `feme::graphics::executeDraws`' `FSColor1` -- see "Dual-
/// source blending" in feme/docs/FeMeGraphicsDesign.md) rather than its
/// ordinary one (`SrcColor`/`SrcAlpha`).
enum class BlendFactor : uint8_t {
  Zero,
  One,
  SrcColor,
  OneMinusSrcColor,
  DstColor,
  OneMinusDstColor,
  SrcAlpha,
  OneMinusSrcAlpha,
  DstAlpha,
  OneMinusDstAlpha,
  ConstantColor,
  OneMinusConstantColor,
  ConstantAlpha,
  OneMinusConstantAlpha,
  SrcAlphaSaturate,
  Src1Color,
  OneMinusSrc1Color,
  Src1Alpha,
  OneMinusSrc1Alpha,
};

/// How a blend equation combines its two scaled operands, matching
/// Vulkan's `VkBlendOp`/Direct3D's `D3D12_BLEND_OP`.
enum class BlendOp : uint8_t {
  Add,
  Subtract,
  ReverseSubtract,
  Min,
  Max,
};

/// A bitwise logic operation between a fragment's integer color and an
/// attachment's existing value, matching Vulkan's `VkLogicOp`/Direct3D's
/// `D3D12_LOGIC_OP`. Mutually exclusive with blending: enabling a logic op
/// disables blending for every color attachment, per both APIs.
enum class LogicOp : uint8_t {
  Clear,
  Set,
  Copy,
  CopyInverted,
  NoOp,
  Invert,
  And,
  Nand,
  Or,
  Nor,
  Xor,
  Equivalent,
  AndReverse,
  AndInverted,
  OrReverse,
  OrInverted,
};

/// One color attachment's blend/write-mask state. `WriteMask` bit 0/1/2/3
/// gate the R/G/B/A channels respectively; a cleared bit leaves that
/// channel's stored value untouched regardless of `BlendEnable`.
/// `BlendEnable == false` is the `BlendMode::Replace` equation (the
/// fragment's color entirely replaces the masked channels).
struct BlendState {
  bool BlendEnable = false;
  BlendFactor SrcColorFactor = BlendFactor::One;
  BlendFactor DstColorFactor = BlendFactor::Zero;
  BlendOp ColorOp = BlendOp::Add;
  BlendFactor SrcAlphaFactor = BlendFactor::One;
  BlendFactor DstAlphaFactor = BlendFactor::Zero;
  BlendOp AlphaOp = BlendOp::Add;
  uint8_t WriteMask = 0xF;
};

/// What a passing/failing depth or stencil test does to a bound stencil
/// attachment's value, shared by both stencil faces (`StencilFaceState`).
enum class StencilOp : uint8_t {
  Keep,
  Zero,
  Replace,
  IncrementClamp,
  DecrementClamp,
  Invert,
  IncrementWrap,
  DecrementWrap,
};

/// One face's (front- or back-facing primitive's) stencil test/update
/// state, matching Vulkan's `VkStencilOpState`/Direct3D's
/// `D3D12_DEPTH_STENCILOP_DESC` one-for-one.
struct StencilFaceState {
  CompareOp Compare = CompareOp::Always;
  StencilOp FailOp = StencilOp::Keep;
  StencilOp DepthFailOp = StencilOp::Keep;
  StencilOp PassOp = StencilOp::Keep;
  uint8_t CompareMask = 0xFF;
  uint8_t WriteMask = 0xFF;
  uint8_t Reference = 0;
};

/// Stencil test/write state for one pipeline (roadmap R33): a bound
/// `S8_UINT` attachment (`DepthStencilAttachment::Stencil` in
/// PreparedDraw.h) is required whenever `TestEnable` is set, matching
/// `DepthState`'s own attachment requirement.
struct StencilState {
  bool TestEnable = false;
  StencilFaceState Front;
  StencilFaceState Back;
};

/// Depth test/write state for one pipeline.
struct DepthState {
  bool TestEnable = false;
  bool WriteEnable = false;
  CompareOp Compare = CompareOp::Less;
  /// (roadmap H7d) Whether the depth bounds test runs: it compares the
  /// value already stored in the depth attachment at a fragment's pixel
  /// (not the incoming fragment's own new depth) against
  /// `[MinDepthBounds, MaxDepthBounds]`, discarding the fragment entirely
  /// (no color/stencil/depth write) if outside that range -- and runs
  /// before the stencil test, per the Vulkan spec's fixed-function order
  /// (`VkPipelineDepthStencilStateCreateInfo::depthBoundsTestEnable`).
  bool BoundsTestEnable = false;
  /// (roadmap H7d) `minDepthBounds`/`maxDepthBounds`
  /// (`VkPipelineDepthStencilStateCreateInfo`, or `vkCmdSetDepthBounds`'s
  /// two values when dynamic).
  float MinDepthBounds = 0.0f;
  float MaxDepthBounds = 1.0f;
  /// Whether D24 depth is stored as the single-precision product with
  /// 2^24 - 1 rounded half to even, like D3D12 WARP, instead of the exact
  /// product rounded to nearest.
  bool SinglePrecisionUnorm = false;
  /// D3D12 WARP's depth bounds test instead of Vulkan's: the bounds are
  /// quantized to a fixed-point attachment's grid (NaN converting to zero),
  /// the depth comparison only selects the stencil op, and the bounds
  /// result alone gates the color and depth writes. With the depth test
  /// disabled, an out-of-bounds sample that passes the stencil test keeps
  /// its stencil value.
  bool Direct3DBounds = false;
};

/// How a line primitive's width is turned into covered pixels, matching
/// `VK_KHR_line_rasterization`'s `VkLineRasterizationMode` one-for-one
/// (roadmap F5). `Rectangular` generalizes the fixed 1-pixel-wide quad
/// expansion roadmap C4d built (`executeDraws`' line-topology path) to
/// `RasterState::LineWidth`'s actual value: a screen-space rectangle
/// `LineWidth` pixels wide, binary-covered exactly like a triangle.
/// `Bresenham` instead walks the integer pixel grid with Bresenham's own
/// algorithm. Per the "Bresenham Line Segment Rasterization" section of
/// the spec, a `Bresenham` line's actual pixel width `w` is `LineWidth`
/// rounded to the nearest integer, clamped into
/// `lineWidthRange` (itself rounded), then clamped to be no less than 1
/// -- when `w > 1`, the 1-pixel-wide walk below is offset by `-(w-1)/2`
/// in the line's minor direction (`y` for an x-major line, `x` for a
/// y-major one) and a row/column of `w` fragments is emitted at each
/// step, rather than ignoring `LineWidth` outright as roadmap F5
/// originally assumed (see roadmap L312). `RectangularSmooth` is
/// `Rectangular` with a 1-pixel
/// antialiasing feather: fragments near the line's edge get fractional
/// coverage (`ScreenTriangle::EdgeDistance`) instead of a binary in/out
/// test, and that coverage multiplies into the written alpha (see
/// "Smooth line antialiasing" in feme/docs/FeMeGraphicsDesign.md).
///
/// `D3DAliased` is the Direct3D 10+ aliased (non-MSAA) 1-pixel line rule
/// used by the WARP frontend. Each endpoint snaps to the pixel whose
/// center is at `ceil(v) - 0.5`. If both endpoints share one pixel's
/// diamond, nothing is drawn. A start point inside its diamond is pulled
/// back just behind that pixel's center along the major axis, and an end
/// point inside its diamond is pulled in just short of that pixel's center.
/// A pixel is then covered when the adjusted
/// segment crosses either of the diamond's axes (the horizontal and
/// vertical half-pixel spans through the center) strictly inside the
/// diamond. The bottom corner is inclusive, and so is the right corner for
/// y-major lines. That differs from Vulkan's diamond-exit rule: a pulled-in
/// end pixel is still lit when the segment crosses the diamond's span that
/// is parallel to the line's major axis.
///
/// `D3DAntialiased`, `D3DQuadrilateral` and `D3DQuadrilateralNarrow` are
/// WARP's alpha-antialiased, multisample-enabled and narrow quadrilateral
/// lines. All snap the endpoints to the 1/256 subpixel grid and offset them
/// by the segment's perpendicular scaled to a half-width (2, 0.7 and 0.5
/// pixels), itself snapped, with no end caps. The
/// four corners form two triangles rasterized like any other. An
/// antialiased line scales the first target's alpha by
/// `clamp((1.5 - d) * 0.45, 0, 1)`, where `d` is the pixel center's
/// distance from the snapped centerline.
enum class LineRasterizationMode : uint8_t {
  Rectangular,
  Bresenham,
  RectangularSmooth,
  D3DAliased,
  D3DAntialiased,
  D3DQuadrilateral,
  D3DQuadrilateralNarrow,
};

/// Fixed-function rasterization state that does not vary per draw.
struct RasterState {
  CullMode Cull = CullMode::None;
  FrontFace Front = FrontFace::CounterClockwise;
  /// (roadmap H7c) Whether a triangle-class primitive rasterizes as a
  /// filled polygon, its three edges as independent line segments, or its
  /// three vertices as independent points -- see `PolygonMode`'s own
  /// comment. Meaningless for a real point- or line-topology primitive,
  /// which already rasterizes as itself.
  PolygonMode Polygon = PolygonMode::Fill;
  /// (roadmap F5) Which of the three `VK_KHR_line_rasterization` styles a
  /// line-topology primitive -- or a `PolygonMode::Line` triangle's own
  /// edges (roadmap H7c) -- is drawn with; meaningless for a point
  /// primitive/`PolygonMode::Point`.
  LineRasterizationMode LineMode = LineRasterizationMode::Rectangular;
  /// (roadmap F5) A line primitive's screen-space width in pixels
  /// (`VkPipelineRasterizationStateCreateInfo::lineWidth`, or
  /// `vkCmdSetLineWidth`'s value when dynamic). `Bresenham` mode rounds
  /// this to the nearest integer pixel width rather than using it
  /// directly (see `LineRasterizationMode::Bresenham`'s own comment).
  float LineWidth = 1.0f;
  /// (roadmap F5) Whether a line primitive is stippled -- rejected in a
  /// per-fragment repeating on/off pattern along the line's length --
  /// per `VkPipelineRasterizationLineStateCreateInfo::stippledLineEnable`.
  bool StippledLineEnable = false;
  /// (roadmap F5) The stipple pattern's repeat factor in pixels, `[1,
  /// 256]` (`VkPipelineRasterizationLineStateCreateInfo::
  /// lineStippleFactor`, or `vkCmdSetLineStippleKHR`'s value when
  /// dynamic): each of `StipplePattern`'s 16 bits covers this many pixels
  /// of the line's length before the pattern advances to its next bit.
  uint32_t StippleFactor = 1;
  /// (roadmap F5) The 16-bit repeating on/off pattern itself
  /// (`VkPipelineRasterizationLineStateCreateInfo::lineStipplePattern`):
  /// bit 0 is tested first, at the line's starting end.
  uint16_t StipplePattern = 0xFFFF;
  /// (roadmap H7d) Whether a fragment's depth is clamped to the viewport's
  /// `[minDepth, maxDepth]` range instead of the primitive being clipped
  /// against the near/far planes (`VkPipelineRasterizationStateCreateInfo::
  /// depthClampEnable`). See `clipTriangle`'s and `projectVertex`'s own
  /// comments in Executor.cpp for how each half of this is implemented.
  bool DepthClampEnable = false;
  /// Whether primitives are clipped against the near/far planes when that
  /// is chosen independently of clamping (VK_EXT_depth_clip_enable, or
  /// D3D's DepthClipEnable, which always clamps to the viewport range).
  /// Unset means clipping is the opposite of DepthClampEnable.
  std::optional<bool> DepthClipEnable;
  bool depthClipEnabled() const {
    return DepthClipEnable ? *DepthClipEnable : !DepthClampEnable;
  }
  /// (roadmap H7d) Whether a constant, slope-scaled depth bias is added to
  /// every fragment a triangle-class primitive generates
  /// (`VkPipelineRasterizationStateCreateInfo::depthBiasEnable`). Applies
  /// uniformly to `PolygonMode::Fill`/`Line`/`Point` triangles alike (see
  /// `RasterState::Polygon`'s own comment) but never to a real point- or
  /// line-topology primitive, matching the Vulkan spec's own wording (see
  /// "Depth bias" in feme/docs/FeMeGraphicsDesign.md).
  bool DepthBiasEnable = false;
  /// (roadmap H7d) `depthBiasConstantFactor`/`depthBiasClamp`/
  /// `depthBiasSlopeFactor` (`VkPipelineRasterizationStateCreateInfo`, or
  /// `vkCmdSetDepthBias`'s three values when dynamic): together with the
  /// bound depth attachment's own format-dependent "r" constant and each
  /// triangle's own screen-space depth slope, these compute the bias
  /// added to every fragment's depth (see "Depth bias" in
  /// feme/docs/FeMeGraphicsDesign.md for the full formula).
  float DepthBiasConstantFactor = 0.0f;
  float DepthBiasClamp = 0.0f;
  float DepthBiasSlopeFactor = 0.0f;
  /// (roadmap H7e) The upper bound a point-topology primitive's own
  /// derived size (`SignatureSystemValue::PointSize`'s written value, or
  /// 1.0 if unwritten) is clamped to before quad expansion, mirroring
  /// `VkPhysicalDeviceLimits::pointSizeRange[1]`
  /// (`PhysicalDeviceInfo.cpp`, which the Vulkan layer -- the only layer
  /// allowed to depend on both -- keeps equal to this same value; see
  /// that file's own comment). Unlike `LineWidth` above, this is a fixed
  /// device limit, not per-pipeline state a `VkPipelineRasterizationState
  /// CreateInfo` field sets, so `GraphicsPipeline.cpp` never writes it;
  /// every pipeline keeps this struct's own default.
  /// (roadmap L414) Raised to 256.0f alongside `pointSizeRange[1]`'s own
  /// Vulkan-1.4-roadmap-profile-minimum bump -- see that file's comment.
  float MaxPointSize = 256.0f;
  /// (roadmap H21b) Which geometry-shader output stream rasterizes
  /// (`VkPipelineRasterizationStateStreamCreateInfoEXT::rasterizationStream`,
  /// `VK_EXT_transform_feedback`), 0 when the struct is absent from
  /// `pNext` -- matching the spec's own default and every non-geometry
  /// pipeline, which only ever has stream 0. Recognized and stored here so
  /// `GraphicsPipelineState` reflects the full struct, but not yet
  /// consumed by the executor: this ICD only ever rasterizes stream 0
  /// today (`GeometryStreamBuilder` routes every stream's own primitives
  /// separately, but nothing yet selects one for rasterization over the
  /// others), left to roadmap H21e alongside real multi-stream
  /// transform-feedback capture.
  uint32_t RasterizationStream = 0;
  /// (roadmap H35/H74) Whether rasterization -- and everything downstream
  /// of it (clipping, the viewport transform, fragment invocation, and
  /// attachment writes) -- is skipped entirely
  /// (`VkPipelineRasterizationStateCreateInfo::rasterizerDiscardEnable`).
  /// Every pre-rasterization stage (vertex/tessellation/geometry/mesh
  /// processing, and `VK_EXT_transform_feedback` capture) still runs in
  /// full: a pipeline that only exists to capture transform-feedback data
  /// is this feature's own primary real-world use, per the Vulkan spec.
  /// Only the static form is implemented; its `VK_EXT_extended_dynamic_
  /// state2` dynamic counterpart (`VK_DYNAMIC_STATE_RASTERIZER_DISCARD_
  /// ENABLE`) is not yet (`GraphicsPipeline.cpp`'s `mapDynamicState` has
  /// no case for it). See `Executor.cpp`'s shared `RasterizePrimitives`
  /// entry point for where this is actually consulted.
  bool DiscardEnable = false;
};

/// One attachment's format/extent identity, part of the pipeline's cache key
/// (see "Normalized pipeline"'s "attachment format classes" bullet).
struct AttachmentFormat {
  cpu::ResourceFormat Format = cpu::ResourceFormat::Unknown;
  uint32_t Width = 0;
  uint32_t Height = 0;
};

/// The fragment output `SignatureComponentType` a color attachment of
/// \p Format expects (roadmap H8p): `UInt`/`SInt` (matching the format's own
/// signedness) for one of `cpu::isIntegerColorAttachmentFormat`'s integer
/// formats, `Float` for every other (normalized or floating-point)
/// color-attachment format.
///
/// Shared (roadmap H29l) by the two places that must agree on this: the
/// draw-time fragment-output linkage in `Executor.cpp`'s own `executeDraws`,
/// and the pipeline-creation-time check in `GraphicsPipeline.cpp`'s
/// `validateStageInterfaces`. Before this row the latter hard-coded `Float`
/// and so rejected a legal `uvec4`/`ivec4` fragment output against a real
/// integer color attachment at creation, even though the executor had
/// accepted exactly that shape since H8p.
constexpr SignatureComponentType
expectedColorComponentType(cpu::ResourceFormat Format) {
  if (!cpu::isIntegerColorAttachmentFormat(Format))
    return SignatureComponentType::Float;
  return cpu::isUnsignedIntegerColorAttachmentFormat(Format)
             ? SignatureComponentType::UInt
             : SignatureComponentType::SInt;
}

/// Whether a fragment output whose signature reports component type \p Have
/// may legally write a color attachment expecting \p Want (roadmap H29l).
///
/// This is deliberately *not* plain equality on the two signedness-carrying
/// integer types. A SPIR-V-sourced stage's signature can never report
/// `UInt` at all: LLVM's integer types are signless, so the SPIR-V ->
/// LLVM conversion drops `OpTypeInt`'s own signedness bit and
/// `CanonicalizeStage.cpp`'s `getComponentType` maps *every* integer to
/// `SInt`. `SInt` from such a stage therefore means "some integer of this
/// width", not "signed integer" -- only the DXIL path
/// (`SignatureImport.cpp`, which reads a real signature blob) ever
/// distinguishes the two. Requiring exact equality would reject every
/// legal `uvec4`-into-`R8G8B8A8_UINT` GLSL/SPIR-V pipeline, which is what
/// this row found.
///
/// Signedness only affects how the raw bits are *interpreted*, not how many
/// bits move, and `readFragmentColorInt`/`packClearColor` (`Executor.cpp`/
/// `ImageFixture.cpp`) already write an integer output's raw value through
/// unchanged, so accepting either integer type against an integer
/// attachment is correct rather than merely permissive. A `Float` output
/// against an integer attachment (and vice versa) is still rejected: that
/// is a genuine type mismatch with no defined reinterpretation.
constexpr bool isCompatibleColorComponentType(SignatureComponentType Want,
                                              SignatureComponentType Have) {
  auto IsInteger = [](SignatureComponentType T) {
    return T == SignatureComponentType::UInt ||
           T == SignatureComponentType::SInt;
  };
  if (IsInteger(Want))
    return IsInteger(Have);
  return Have == Want;
}

/// The normalized, immutable pipeline description the software graphics
/// executor consumes (see the file comment above): the compiled raster
/// stages, primitive topology, rasterization/depth/blend state, and the
/// attachment formats it was built against. Everything here is either
/// invariant across every draw using this pipeline or part of the pipeline
/// cache identity ("Normalized pipeline" in FeMeGraphicsDesign.md);
/// draw-varying state (vertex data, resources, viewport, draw counts) lives
/// in `PreparedDraw` instead.
///
/// Only the vertex/fragment conventional-pipeline shape is described so
/// far: tessellation, geometry, amplification/mesh and ray-tracing stages
/// are later milestones (G5-G8) with their own signature shapes
/// (FeMeGraphicsDesign.md's "Tessellation and geometry stage model" etc.),
/// and this skeleton has no test exercising them yet.
class GraphicsPipeline {
public:
  /// \p FragmentStage may be `nullptr` (roadmap H2j): a graphics pipeline
  /// whose render target has no color attachments legally omits the
  /// fragment stage entirely (`VUID-VkGraphicsPipelineCreateInfo-
  /// pStages-06894`/neighbors), running only vertex-stage clip/rasterize/
  /// early-depth-test with no per-fragment shading at all. Callers must
  /// check `hasFragmentStage()` before calling `getFragmentStage()`.
  GraphicsPipeline(
      std::shared_ptr<cpu::ExecutableStage> VertexStage,
      std::shared_ptr<cpu::ExecutableStage> FragmentStage,
      PrimitiveTopology Topology, RasterState Raster, DepthState Depth,
      BlendMode Blend, uint32_t SampleCount,
      std::vector<AttachmentFormat> Attachments,
      StencilState Stencil = StencilState{},
      std::vector<BlendState> ColorBlends = {BlendState{}},
      bool LogicOpEnable = false, LogicOp Logic = LogicOp::Copy,
      std::array<float, 4> BlendConstants = {0.0f, 0.0f, 0.0f, 0.0f},
      bool PrimitiveRestartEnable = false, bool SampleShadingEnable = false,
      bool AlphaToOneEnable = false, bool AlphaToCoverageEnable = false,
      bool PreRasterViewIndexIsDeviceIndex = false,
      bool FragmentViewIndexIsDeviceIndex = false);

  const cpu::ExecutableStage &getVertexStage() const { return *VertexStage; }
  /// Whether this pipeline has a fragment stage at all (roadmap H2j); false
  /// for a depth/stencil-only pipeline that omitted one.
  bool hasFragmentStage() const { return FragmentStage != nullptr; }
  /// Only valid to call when `hasFragmentStage()` is true.
  const cpu::ExecutableStage &getFragmentStage() const {
    return *FragmentStage;
  }
  PrimitiveTopology getTopology() const { return Topology; }
  const RasterState &getRasterState() const { return Raster; }
  const DepthState &getDepthState() const { return Depth; }
  const StencilState &getStencilState() const { return Stencil; }
  BlendMode getBlendMode() const { return Blend; }
  /// One `BlendState` per color attachment (roadmap R33's "multiple render
  /// targets"), indexed the same way `PreparedDraw::Attachments` and each
  /// fragment output `Location` are.
  llvm::ArrayRef<BlendState> getColorBlends() const { return ColorBlends; }
  bool getLogicOpEnable() const { return LogicOpEnable; }
  LogicOp getLogicOp() const { return Logic; }
  const std::array<float, 4> &getBlendConstants() const {
    return BlendConstants;
  }
  uint32_t getSampleCount() const { return SampleCount; }
  llvm::ArrayRef<AttachmentFormat> getAttachments() const {
    return Attachments;
  }
  /// Whether a strip topology's indexed draw restarts primitive assembly at
  /// the index type's all-1-bits value
  /// (`VkPipelineInputAssemblyStateCreateInfo::primitiveRestartEnable`).
  bool getPrimitiveRestartEnable() const { return PrimitiveRestartEnable; }
  /// (roadmap H7f) Whether the fragment stage runs once per *covered
  /// sample* instead of once per covered pixel/lane
  /// (`VkPipelineMultisampleStateCreateInfo::sampleShadingEnable`).
  /// `executeDraws` always shades at the full sample rate when this is
  /// true, which trivially satisfies the spec's own "at least
  /// `max(ceil(minSampleShading * rasterizationSamples), 1)` invocations
  /// per fragment" minimum for any `minSampleShading` in `[0, 1]` --
  /// `minSampleShading`'s exact fractional value is therefore never
  /// stored or consulted (see "Sample-rate shading" in
  /// feme/docs/FeMeGraphicsDesign.md).
  bool getSampleShadingEnable() const { return SampleShadingEnable; }
  /// (roadmap H7f) Whether every color attachment's output alpha is
  /// forced to `1.0` after shading, before blending
  /// (`VkPipelineMultisampleStateCreateInfo::alphaToOneEnable`).
  bool getAlphaToOneEnable() const { return AlphaToOneEnable; }
  /// (roadmap H7n) Whether a per-sample coverage mask is generated from
  /// the fragment stage's own output at location 0's alpha component
  /// before the depth/stencil test and color merge
  /// (`VkPipelineMultisampleStateCreateInfo::alphaToCoverageEnable`; see
  /// `Executor.cpp`'s own `computeAlphaToCoverageMask`-adjacent commentary
  /// for the per-sample threshold this project uses). Distinct from, and
  /// independent of, `alphaToOneEnable`/`sampleShadingEnable` above.
  bool getAlphaToCoverageEnable() const { return AlphaToCoverageEnable; }

  /// (roadmap L110) `VK_PIPELINE_CREATE_VIEW_INDEX_FROM_DEVICE_INDEX_BIT`,
  /// resolved per pre-rasterization/fragment-shader stage group the way
  /// `VK_EXT_graphics_pipeline_library` lets each group's own library part
  /// set this bit independently: when true, every pre-rasterization-group
  /// stage (vertex/hull/domain/geometry) this pipeline runs must read
  /// `gl_ViewIndex` as the physical device index within a device group
  /// (always `0` on this single-device ICD -- see
  /// `vkEnumeratePhysicalDeviceGroups`) instead of the real multiview
  /// per-view index `PreparedDraw::ViewIndex` otherwise supplies.
  bool getPreRasterViewIndexIsDeviceIndex() const {
    return PreRasterViewIndexIsDeviceIndex;
  }
  /// (roadmap L110) The fragment-shader stage group's own counterpart to
  /// `getPreRasterViewIndexIsDeviceIndex()` above.
  bool getFragmentViewIndexIsDeviceIndex() const {
    return FragmentViewIndexIsDeviceIndex;
  }

  /// (roadmap L113) Sets the static per-sample coverage mask
  /// (`VkPipelineMultisampleStateCreateInfo::pSampleMask`'s first word --
  /// this ICD's 32-bit-only coverage representation, matching the
  /// existing `alphaToCoverageEnable`/`gl_SampleMask`-output limitation,
  /// means only samples 0-31 are representable here, which is already
  /// every sample count this ICD supports). Bits at or above
  /// `getSampleCount()` are ignored -- the spec requires the application
  /// set them to `1`, but nothing in this ICD depends on that.
  void setSampleMask(uint32_t Mask) { SampleMask = Mask; }
  /// (roadmap L113) The mask `setSampleMask` set, or all-1s (no effect)
  /// if never called -- ANDed into `BaseCoverage` unconditionally,
  /// exactly like the fragment shader's own `gl_SampleMask` output
  /// (roadmap L111(b)), since both are coverage-narrowing-only signals
  /// per Vulkan's "sample mask test" (24.7.1) semantics.
  uint32_t getSampleMask() const { return SampleMask; }

  /// Selects where dual-source blend factors read their second source color.
  /// Vulkan's is location 0's `Index=1` output (the default); Direct3D's is
  /// the separate `SV_Target1` output, at location 1 with index 0.
  void setDualSourceAtLocationOne(bool Enable) {
    DualSourceAtLocationOne = Enable;
  }
  bool getDualSourceAtLocationOne() const { return DualSourceAtLocationOne; }

  /// Selects rounding toward zero, rather than to nearest even, when color
  /// output is packed to `R11G11B10_FLOAT` or an FP16 format; WARP truncates,
  /// as Direct3D requires for conversions to a smaller float format.
  void setTruncateSmallFloats(bool Enable) { TruncateSmallFloats = Enable; }
  bool getTruncateSmallFloats() const { return TruncateSmallFloats; }

  /// Selects WARP's float-to-UNORM color conversion (scaled in single
  /// precision and rounded to nearest even) when color output is packed.
  void setSinglePrecisionUnorm(bool Enable) { SinglePrecisionUnorm = Enable; }
  bool getSinglePrecisionUnorm() const { return SinglePrecisionUnorm; }

  /// Selects Direct3D's rasterizer conventions where they differ from
  /// Vulkan's: the pixel shader's `SV_Position.w` is the interpolated
  /// clip-space w rather than its reciprocal; odd triangles of a strip with
  /// adjacency provoke from vertex 2i rather than 2i+2; a viewport index
  /// past the viewport array transforms through the last viewport and
  /// scissors through the first; and a render-target array index past the
  /// bound layers renders to layer 0. Vulkan discards the latter two. The
  /// pixel shader reads both indices back as the vertex shader wrote them.
  void setDirect3DRasterization(bool Enable) { Direct3DRasterization = Enable; }
  bool getDirect3DRasterization() const { return Direct3DRasterization; }

  /// Selects Direct3D's multisample rules where they differ from Vulkan's:
  /// depth is interpolated at each sample; a centroid attribute is evaluated
  /// at the pixel center when every sample is covered and otherwise at the
  /// first covered sample (or the first sample-mask sample when none is);
  /// alpha-to-coverage keeps sample i when alpha exceeds
  /// (dither + 2i + 1) / 2N with WARP's 8x8 dither, and is skipped when
  /// the shader writes its coverage; and only an SV_SampleIndex input or a
  /// sample attribute shades per sample, once per sample-mask sample,
  /// evaluating only sample attributes at the sample.
  void setDirect3DMultisample(bool Enable) { Direct3DMultisample = Enable; }
  bool getDirect3DMultisample() const { return Direct3DMultisample; }

  /// Places every sample at the pixel center
  /// (D3D12_CENTER_MULTISAMPLE_PATTERN).
  void setCenterSamplePattern(bool Enable) { CenterSamplePattern = Enable; }
  bool getCenterSamplePattern() const { return CenterSamplePattern; }

  /// Direct3D's ForcedSampleCount: nonzero rasterizes at this many samples
  /// regardless of the targets' count, ignores the sample mask, and covers
  /// every target sample of a pixel when any rasterized sample is covered.
  void setForcedSampleCount(uint32_t Count) { ForcedSampleCount = Count; }
  uint32_t getForcedSampleCount() const { return ForcedSampleCount; }

  /// Direct3D conservative rasterization (tier 3), modelled on stock WARP:
  /// a filled triangle covers every sample of each pixel its grown outline
  /// reaches, degenerate triangles rasterize as back-facing slivers, and
  /// the fragment stage can read `SV_InnerCoverage`.
  void setDirect3DConservative(bool Enable) { Direct3DConservative = Enable; }
  bool getDirect3DConservative() const { return Direct3DConservative; }
  /// Attaches the three compiled stages a tessellation-enabled pipeline
  /// runs between its vertex stage and rasterization -- a hull shader's
  /// control-point phase and patch-constant phase, and a domain shader --
  /// along with the fixed-function tessellator state they declare
  /// (roadmap H4). `executeDraws` then feeds each patch of a
  /// `PrimitiveTopology::PatchList` draw through
  /// `feme::graphics::runPatchPipeline` and rasterizes the domain stage's
  /// own per-domain-point outputs in place of the vertex stage's, so the
  /// domain stage -- not the vertex stage -- is what must write
  /// `SV_Position` and every varying the fragment stage consumes.
  void
  setTessellationStages(std::shared_ptr<cpu::ExecutableStage> HullStage,
                        std::shared_ptr<cpu::ExecutableStage> PatchConstant,
                        std::shared_ptr<cpu::ExecutableStage> DomainStage,
                        TessellationState State);

  /// Whether this pipeline tessellates (roadmap H4). True exactly when
  /// `setTessellationStages` has been called; a pipeline for which this is
  /// true must use `PrimitiveTopology::PatchList`, and one for which it is
  /// false must not.
  bool hasTessellationStages() const { return DomainStage != nullptr; }
  /// Only valid to call when `hasTessellationStages()` is true.
  const cpu::ExecutableStage &getHullStage() const { return *HullStage; }
  /// Only valid to call when `hasTessellationStages()` is true.
  const cpu::ExecutableStage &getPatchConstantStage() const {
    return *PatchConstantStage;
  }
  /// Only valid to call when `hasTessellationStages()` is true.
  const cpu::ExecutableStage &getDomainStage() const { return *DomainStage; }
  /// Only valid to call when `hasTessellationStages()` is true.
  const TessellationState &getTessellationState() const { return Tessellation; }

  /// Attaches the compiled geometry stage a pipeline runs between its
  /// assembled primitives (with adjacency vertices, for one of the four
  /// `*WithAdjacency` topologies) and rasterization, along with its
  /// declared shape (input/output primitive class, invocation count,
  /// maximum emitted vertex count -- roadmap H5d, mirroring
  /// `setTessellationStages`'s role for the hull/domain pair). `executeDraws`
  /// then assembles each draw's primitives, runs them through
  /// `GeometryStage`, and rasterizes the merged emitted stream's own strips
  /// in place of the vertex/domain stage's output -- the same "last
  /// pre-rasterization stage" substitution `setTessellationStages`'s own
  /// `RasterSig` chaining already established.
  void setGeometryStage(std::shared_ptr<cpu::ExecutableStage> GeometryStage,
                        GeometryState State);

  /// Whether this pipeline runs a geometry stage (roadmap H5d). True
  /// exactly when `setGeometryStage` has been called.
  bool hasGeometryStages() const { return GeometryStage != nullptr; }
  /// Only valid to call when `hasGeometryStages()` is true.
  const cpu::ExecutableStage &getGeometryStage() const {
    return *GeometryStage;
  }
  /// Only valid to call when `hasGeometryStages()` is true.
  const GeometryState &getGeometryState() const { return Geometry; }

  /// Attaches the compiled mesh stage (and, optionally, the task
  /// (amplification) stage that drives it) a mesh pipeline runs in place
  /// of the vertex-fetch/assembly/tessellation/geometry chain (roadmap
  /// H6e). `executeDraws` runs `TaskStage`'s own workgroups (if bound) and
  /// reads back each one's requested mesh-workgroup count through a
  /// checked `feme::graphics::AmplificationDispatchQueue` (roadmap H6d),
  /// or -- with no task stage -- treats each `PreparedDraw::MeshDraws`
  /// entry's own group count as `MeshStage`'s direct workgroup dispatch
  /// (mirroring `vkCmdDrawMeshTasksEXT`'s shape); every dispatched
  /// workgroup's completed output is assembled into a `feme::graphics::
  /// Meshlet` and merged into the same clipping/rasterization path the
  /// vertex/tessellation/geometry chain already uses. A mesh pipeline has
  /// no vertex-input/input-assembly state at all (roadmap H6f), so
  /// `setTessellationStages`/`setGeometryStage` must not also be called on
  /// a pipeline this is called on, and vice versa.
  ///
  /// \p MeshLimits bounds the mesh stage's own dispatch -- either
  /// `PreparedDraw::MeshDraws`' own direct group count (no task stage) or
  /// a bound task workgroup's own `EmitMeshTasksEXT` request (a task
  /// stage) -- and \p TaskLimits bounds `TaskStage`'s own dispatch
  /// (`MeshDraws`' group count, when a task stage is bound); both mirror
  /// `VkPhysicalDeviceMeshShaderPropertiesEXT::maxMeshWorkGroupCount`/
  /// `maxMeshWorkGroupTotalCount` and their `maxTaskWorkGroup*`
  /// counterparts (roadmap H6f advertises the real values these are
  /// constructed from; `Executor::executeDraws` used a hardcoded
  /// placeholder before this parameter existed). \p TaskLimits and
  /// \p MaxTaskPayloadBytes are unused, and may be left default-
  /// constructed/zero, when \p TaskStage is null.
  ///
  /// \p MaxTaskPayloadBytes (roadmap H6c-a-b) bounds `TaskStage`'s own
  /// payload storage (`feme::graphics::TaskPayloadBuilder`,
  /// `Executor::executeDraws`), mirroring
  /// `VkPhysicalDeviceMeshShaderPropertiesEXT::maxTaskPayloadSize` the
  /// same way \p MeshLimits/\p TaskLimits mirror their own properties.
  void setMeshStage(std::shared_ptr<cpu::ExecutableStage> TaskStage,
                    std::shared_ptr<cpu::ExecutableStage> MeshStage,
                    MeshState State, AmplificationDispatchLimits MeshLimits,
                    AmplificationDispatchLimits TaskLimits = {},
                    uint32_t MaxTaskPayloadBytes = 0);

  /// Whether this pipeline runs a mesh stage (roadmap H6e). True exactly
  /// when `setMeshStage` has been called.
  bool hasMeshStages() const { return MeshStage != nullptr; }
  /// Only valid to call when `hasMeshStages()` is true.
  const cpu::ExecutableStage &getMeshStage() const { return *MeshStage; }
  /// Whether a task (amplification) stage was bound alongside the mesh
  /// stage. Only valid to call when `hasMeshStages()` is true.
  bool hasTaskStage() const { return TaskStage != nullptr; }
  /// Only valid to call when `hasTaskStage()` is true.
  const cpu::ExecutableStage &getTaskStage() const { return *TaskStage; }
  /// Only valid to call when `hasMeshStages()` is true.
  const MeshState &getMeshState() const { return Mesh; }
  /// Only valid to call when `hasMeshStages()` is true. See `setMeshStage`'s
  /// own comment.
  const AmplificationDispatchLimits &getMeshDispatchLimits() const {
    return MeshLimits;
  }
  /// Only valid to call when `hasTaskStage()` is true. See `setMeshStage`'s
  /// own comment.
  const AmplificationDispatchLimits &getTaskDispatchLimits() const {
    return TaskLimits;
  }
  /// Only valid to call when `hasTaskStage()` is true. See `setMeshStage`'s
  /// own comment.
  uint32_t getMaxTaskPayloadBytes() const { return MaxTaskPayloadBytes; }

private:
  std::shared_ptr<cpu::ExecutableStage> VertexStage;
  std::shared_ptr<cpu::ExecutableStage> FragmentStage;
  std::shared_ptr<cpu::ExecutableStage> HullStage;
  std::shared_ptr<cpu::ExecutableStage> PatchConstantStage;
  std::shared_ptr<cpu::ExecutableStage> DomainStage;
  TessellationState Tessellation;
  std::shared_ptr<cpu::ExecutableStage> GeometryStage;
  GeometryState Geometry;
  std::shared_ptr<cpu::ExecutableStage> TaskStage;
  std::shared_ptr<cpu::ExecutableStage> MeshStage;
  MeshState Mesh;
  AmplificationDispatchLimits MeshLimits;
  AmplificationDispatchLimits TaskLimits;
  uint32_t MaxTaskPayloadBytes = 0;
  PrimitiveTopology Topology;
  RasterState Raster;
  DepthState Depth;
  BlendMode Blend;
  uint32_t SampleCount;
  std::vector<AttachmentFormat> Attachments;
  StencilState Stencil;
  std::vector<BlendState> ColorBlends;
  bool LogicOpEnable;
  LogicOp Logic;
  std::array<float, 4> BlendConstants;
  bool PrimitiveRestartEnable;
  bool SampleShadingEnable;
  bool AlphaToOneEnable;
  bool AlphaToCoverageEnable;
  bool PreRasterViewIndexIsDeviceIndex;
  bool FragmentViewIndexIsDeviceIndex;
  /// (roadmap L113) `VkPipelineMultisampleStateCreateInfo::pSampleMask`'s
  /// first word, defaulting to all-1s (no effect) when the pipeline
  /// specified no static sample mask -- see `getSampleMask()`.
  uint32_t SampleMask = ~0u;
  bool DualSourceAtLocationOne = false;
  bool TruncateSmallFloats = false;
  bool SinglePrecisionUnorm = false;
  bool Direct3DRasterization = false;
  bool Direct3DMultisample = false;
  bool CenterSamplePattern = false;
  uint32_t ForcedSampleCount = 0;
  bool Direct3DConservative = false;
};

} // namespace feme::graphics

#endif // FEME_GRAPHICS_PIPELINE_H
