//===- GraphicsPipeline.cpp - VkPipeline graphics state ------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "GraphicsPipeline.h"
#include "Descriptor.h"
#include "Diagnostics.h"
#include "Format.h"
#include "GroupSize.h"
#include "Icd.h"
#include "Objects.h"
#include "PhaseTiming.h"
#include "PhysicalDeviceInfo.h"
#include "Pipeline.h"
#include "PipelineCache.h"
#include "RenderPass.h"
#include "SpecializationPatch.h"

#include "feme/Core/Context.h"
#include "feme/Core/Module.h"
#include "feme/Core/ShaderStage.h"
#include "feme/Core/Signature.h"
#include "feme/Graphics/Geometry.h"
#include "feme/Graphics/Mesh.h"
#include "feme/Graphics/Patch.h"
#include "feme/Graphics/Tessellation.h"
#include "feme/Target/CPU/CompiledStage.h"
#include "feme/Target/CPU/Pipeline.h"
#include "feme/Target/CPU/ResourceInfo.h"
#include "feme/Transforms/CPU/InlineHelperFunctions.h"
#include "feme/Transforms/Graphics/CanonicalizeStage.h"
#include "feme/Transforms/Graphics/UnrollConstantTripCountLoops.h"

#include "llvm/IR/Module.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Passes/PassBuilder.h"

#include <deque>
#include <optional>

using namespace feme::vulkan;
using namespace llvm;

namespace {

using feme::graphics::AttachmentFormat;
using feme::graphics::BlendFactor;
using feme::graphics::BlendOp;
using feme::graphics::BlendState;
using feme::graphics::CompareOp;
using feme::graphics::CullMode;
using feme::graphics::FrontFace;
using feme::graphics::LineRasterizationMode;
using feme::graphics::LogicOp;
using feme::graphics::PolygonMode;
using feme::graphics::PrimitiveTopology;
using feme::graphics::StencilFaceState;
using feme::graphics::StencilOp;

//===----------------------------------------------------------------------===//
// Fixed-function state translation
//===----------------------------------------------------------------------===//

std::optional<PrimitiveTopology> mapTopology(VkPrimitiveTopology Topology) {
  switch (Topology) {
  case VK_PRIMITIVE_TOPOLOGY_POINT_LIST:
    return PrimitiveTopology::PointList;
  case VK_PRIMITIVE_TOPOLOGY_LINE_LIST:
    return PrimitiveTopology::LineList;
  case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP:
    return PrimitiveTopology::LineStrip;
  case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST:
    return PrimitiveTopology::TriangleList;
  case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP:
    return PrimitiveTopology::TriangleStrip;
  case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN:
    return PrimitiveTopology::TriangleFan;
  case VK_PRIMITIVE_TOPOLOGY_PATCH_LIST:
    // (roadmap H4b) Only legal on a pipeline declaring tessellation
    // stages, and vice versa -- see `translateFixedFunctionState`'s own
    // check, right after this is called.
    return PrimitiveTopology::PatchList;
  // (roadmap H5e) The four adjacency topologies (list/strip, line/
  // triangle) hand a geometry stage each primitive's neighboring
  // vertices; only legal on a pipeline declaring one, and vice versa --
  // see `translateFixedFunctionState`'s own check, right after this is
  // called.
  case VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY:
    return PrimitiveTopology::LineListWithAdjacency;
  case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY:
    return PrimitiveTopology::LineStripWithAdjacency;
  case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY:
    return PrimitiveTopology::TriangleListWithAdjacency;
  case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY:
    return PrimitiveTopology::TriangleStripWithAdjacency;
  default:
    return std::nullopt;
  }
}

std::optional<CullMode> mapCullMode(VkCullModeFlags Cull) {
  switch (Cull) {
  case VK_CULL_MODE_NONE:
    return CullMode::None;
  case VK_CULL_MODE_FRONT_BIT:
    return CullMode::Front;
  case VK_CULL_MODE_BACK_BIT:
    return CullMode::Back;
  case VK_CULL_MODE_FRONT_AND_BACK:
    return CullMode::FrontAndBack;
  default:
    return std::nullopt;
  }
}

// (roadmap H7c) `VkPolygonMode` -> `feme::graphics::PolygonMode`.
// `VK_POLYGON_MODE_FILL_RECTANGLE_NV` is deliberately unrecognized, since
// `VK_NV_fill_rectangle` is never advertised (`getSupportedDeviceExtensions`,
// PhysicalDeviceInfo.cpp).
std::optional<PolygonMode> mapPolygonMode(VkPolygonMode Mode) {
  switch (Mode) {
  case VK_POLYGON_MODE_FILL:
    return PolygonMode::Fill;
  case VK_POLYGON_MODE_LINE:
    return PolygonMode::Line;
  case VK_POLYGON_MODE_POINT:
    return PolygonMode::Point;
  default:
    return std::nullopt;
  }
}

// (roadmap F5) `VkLineRasterizationModeKHR` -> `feme::graphics::
// LineRasterizationMode`. `VK_LINE_RASTERIZATION_MODE_DEFAULT_KHR` means
// "whatever this implementation's own default line style is" -- since
// this driver's default (and only style when no `VkPipelineRasterization
// LineStateCreateInfo` is chained at all) is the same `Rectangular`
// style `RECTANGULAR_KHR` names explicitly, both map to the same value.
std::optional<LineRasterizationMode>
mapLineRasterizationMode(VkLineRasterizationModeKHR Mode) {
  switch (Mode) {
  case VK_LINE_RASTERIZATION_MODE_DEFAULT_KHR:
  case VK_LINE_RASTERIZATION_MODE_RECTANGULAR_KHR:
    return LineRasterizationMode::Rectangular;
  case VK_LINE_RASTERIZATION_MODE_BRESENHAM_KHR:
    return LineRasterizationMode::Bresenham;
  case VK_LINE_RASTERIZATION_MODE_RECTANGULAR_SMOOTH_KHR:
    return LineRasterizationMode::RectangularSmooth;
  default:
    return std::nullopt;
  }
}

std::optional<CompareOp> mapCompareOp(VkCompareOp Op) {
  switch (Op) {
  case VK_COMPARE_OP_NEVER:
    return CompareOp::Never;
  case VK_COMPARE_OP_LESS:
    return CompareOp::Less;
  case VK_COMPARE_OP_EQUAL:
    return CompareOp::Equal;
  case VK_COMPARE_OP_LESS_OR_EQUAL:
    return CompareOp::LessEqual;
  case VK_COMPARE_OP_GREATER:
    return CompareOp::Greater;
  case VK_COMPARE_OP_NOT_EQUAL:
    return CompareOp::NotEqual;
  case VK_COMPARE_OP_GREATER_OR_EQUAL:
    return CompareOp::GreaterEqual;
  case VK_COMPARE_OP_ALWAYS:
    return CompareOp::Always;
  default:
    return std::nullopt;
  }
}

std::optional<StencilOp> mapStencilOp(VkStencilOp Op) {
  switch (Op) {
  case VK_STENCIL_OP_KEEP:
    return StencilOp::Keep;
  case VK_STENCIL_OP_ZERO:
    return StencilOp::Zero;
  case VK_STENCIL_OP_REPLACE:
    return StencilOp::Replace;
  case VK_STENCIL_OP_INCREMENT_AND_CLAMP:
    return StencilOp::IncrementClamp;
  case VK_STENCIL_OP_DECREMENT_AND_CLAMP:
    return StencilOp::DecrementClamp;
  case VK_STENCIL_OP_INVERT:
    return StencilOp::Invert;
  case VK_STENCIL_OP_INCREMENT_AND_WRAP:
    return StencilOp::IncrementWrap;
  case VK_STENCIL_OP_DECREMENT_AND_WRAP:
    return StencilOp::DecrementWrap;
  default:
    return std::nullopt;
  }
}

std::optional<BlendFactor> mapBlendFactor(VkBlendFactor Factor) {
  switch (Factor) {
  case VK_BLEND_FACTOR_ZERO:
    return BlendFactor::Zero;
  case VK_BLEND_FACTOR_ONE:
    return BlendFactor::One;
  case VK_BLEND_FACTOR_SRC_COLOR:
    return BlendFactor::SrcColor;
  case VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR:
    return BlendFactor::OneMinusSrcColor;
  case VK_BLEND_FACTOR_DST_COLOR:
    return BlendFactor::DstColor;
  case VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR:
    return BlendFactor::OneMinusDstColor;
  case VK_BLEND_FACTOR_SRC_ALPHA:
    return BlendFactor::SrcAlpha;
  case VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA:
    return BlendFactor::OneMinusSrcAlpha;
  case VK_BLEND_FACTOR_DST_ALPHA:
    return BlendFactor::DstAlpha;
  case VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA:
    return BlendFactor::OneMinusDstAlpha;
  case VK_BLEND_FACTOR_CONSTANT_COLOR:
    return BlendFactor::ConstantColor;
  case VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR:
    return BlendFactor::OneMinusConstantColor;
  case VK_BLEND_FACTOR_CONSTANT_ALPHA:
    return BlendFactor::ConstantAlpha;
  case VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA:
    return BlendFactor::OneMinusConstantAlpha;
  case VK_BLEND_FACTOR_SRC_ALPHA_SATURATE:
    return BlendFactor::SrcAlphaSaturate;
  case VK_BLEND_FACTOR_SRC1_COLOR:
    return BlendFactor::Src1Color;
  case VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR:
    return BlendFactor::OneMinusSrc1Color;
  case VK_BLEND_FACTOR_SRC1_ALPHA:
    return BlendFactor::Src1Alpha;
  case VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA:
    return BlendFactor::OneMinusSrc1Alpha;
  default:
    return std::nullopt;
  }
}

std::optional<BlendOp> mapBlendOp(VkBlendOp Op) {
  switch (Op) {
  case VK_BLEND_OP_ADD:
    return BlendOp::Add;
  case VK_BLEND_OP_SUBTRACT:
    return BlendOp::Subtract;
  case VK_BLEND_OP_REVERSE_SUBTRACT:
    return BlendOp::ReverseSubtract;
  case VK_BLEND_OP_MIN:
    return BlendOp::Min;
  case VK_BLEND_OP_MAX:
    return BlendOp::Max;
  default:
    return std::nullopt;
  }
}

std::optional<LogicOp> mapLogicOp(VkLogicOp Op) {
  switch (Op) {
  case VK_LOGIC_OP_CLEAR:
    return LogicOp::Clear;
  case VK_LOGIC_OP_AND:
    return LogicOp::And;
  case VK_LOGIC_OP_AND_REVERSE:
    return LogicOp::AndReverse;
  case VK_LOGIC_OP_COPY:
    return LogicOp::Copy;
  case VK_LOGIC_OP_AND_INVERTED:
    return LogicOp::AndInverted;
  case VK_LOGIC_OP_NO_OP:
    return LogicOp::NoOp;
  case VK_LOGIC_OP_XOR:
    return LogicOp::Xor;
  case VK_LOGIC_OP_OR:
    return LogicOp::Or;
  case VK_LOGIC_OP_NOR:
    return LogicOp::Nor;
  case VK_LOGIC_OP_EQUIVALENT:
    return LogicOp::Equivalent;
  case VK_LOGIC_OP_INVERT:
    return LogicOp::Invert;
  case VK_LOGIC_OP_OR_REVERSE:
    return LogicOp::OrReverse;
  case VK_LOGIC_OP_COPY_INVERTED:
    return LogicOp::CopyInverted;
  case VK_LOGIC_OP_OR_INVERTED:
    return LogicOp::OrInverted;
  case VK_LOGIC_OP_NAND:
    return LogicOp::Nand;
  case VK_LOGIC_OP_SET:
    return LogicOp::Set;
  default:
    return std::nullopt;
  }
}

std::optional<DynamicStateBits> mapDynamicState(VkDynamicState State) {
  switch (State) {
  case VK_DYNAMIC_STATE_VIEWPORT:
  // (roadmap C4c) `VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT` is the same
  // effective dynamic state as `VIEWPORT` (the Vulkan spec forbids a
  // pipeline from declaring both): `resolveViewport` already reads
  // `DynamicGraphicsState::Viewports` whenever `DynamicStateViewport` is
  // set, and `vkCmdSetViewportWithCount{,EXT}` writes into that same
  // array state.
  case VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT:
    return DynamicStateViewport;
  case VK_DYNAMIC_STATE_SCISSOR:
  case VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT:
    return DynamicStateScissor;
  case VK_DYNAMIC_STATE_BLEND_CONSTANTS:
    return DynamicStateBlendConstants;
  case VK_DYNAMIC_STATE_STENCIL_REFERENCE:
    return DynamicStateStencilReference;
  case VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK:
    return DynamicStateStencilCompareMask;
  case VK_DYNAMIC_STATE_STENCIL_WRITE_MASK:
    return DynamicStateStencilWriteMask;
  case VK_DYNAMIC_STATE_CULL_MODE:
    return DynamicStateCullMode;
  case VK_DYNAMIC_STATE_FRONT_FACE:
    return DynamicStateFrontFace;
  case VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE:
    return DynamicStateDepthTestEnable;
  case VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE:
    return DynamicStateDepthWriteEnable;
  case VK_DYNAMIC_STATE_DEPTH_COMPARE_OP:
    return DynamicStateDepthCompareOp;
  case VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE:
    return DynamicStateDepthBoundsTestEnable;
  case VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE:
    return DynamicStateStencilTestEnable;
  case VK_DYNAMIC_STATE_STENCIL_OP:
    return DynamicStateStencilOp;
  case VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY:
    return DynamicStatePrimitiveTopology;
  case VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE:
    return DynamicStateVertexInputBindingStride;
  case VK_DYNAMIC_STATE_LINE_WIDTH:
    return DynamicStateLineWidth;
  case VK_DYNAMIC_STATE_LINE_STIPPLE_KHR:
    return DynamicStateLineStipple;
  case VK_DYNAMIC_STATE_DEPTH_BIAS:
    return DynamicStateDepthBias;
  case VK_DYNAMIC_STATE_DEPTH_BOUNDS:
    return DynamicStateDepthBounds;
  case VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE:
    return DynamicStateDepthBiasEnable;
  case VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE:
    return DynamicStateRasterizerDiscardEnable;
  case VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE:
    return DynamicStatePrimitiveRestartEnable;
  default:
    return std::nullopt;
  }
}

/// Whether \p Format may be fetched as a vertex attribute: the subset
/// `feme::graphics`' own `decodeAttribute` (Executor.cpp) implements. Just
/// forwards to `Format.h`'s `isVertexBufferFormatSupported` (roadmap H8),
/// which is the single source of truth this same format set now also backs
/// `vkGetPhysicalDeviceFormatProperties`'s own
/// `VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT` advertisement with -- previously
/// this function duplicated that list on its own, with nothing keeping the
/// two in sync.
bool isSupportedVertexAttributeFormat(feme::cpu::ResourceFormat Format) {
  return isVertexBufferFormatSupported(Format);
}

/// (roadmap H6f) Validates \p StageInfo's own declared group size (its
/// `LocalSize`/`LocalSizeId`/`BuiltIn WorkgroupSize` execution mode) against
/// \p MaxSize/\p MaxInvocations, mirroring `Pipeline.cpp`'s
/// `compileComputePipeline` own check against `maxComputeWorkGroupSize`/
/// `Invocations` -- the mesh/task counterpart `GraphicsPipeline.h`'s
/// `MaxMeshWorkGroupSize`/`MaxTaskWorkGroupSize` comment explains was
/// missing until now. \p StageName names the stage in the returned error
/// ("mesh"/"task"), and \p LimitName names the offending property
/// ("maxMeshWorkGroupSize/Invocations"/"maxTaskWorkGroupSize/Invocations").
Error validateMeshOrTaskGroupSize(
    const VkPipelineShaderStageCreateInfo &StageInfo,
    llvm::ArrayRef<uint32_t> MaxSize, uint32_t MaxInvocations,
    llvm::StringRef StageName, llvm::StringRef LimitName) {
  // (roadmap H29d) `compileGraphicsStage` (called on the same \p StageInfo
  // before this validation runs) already resolved a null `module` through
  // an inline `VkShaderModuleCreateInfo` if one was chained; re-resolving
  // here (rather than threading its already-resolved pointer through) is a
  // deliberately cheap tradeoff -- an inline module's SPIR-V is small and
  // copying it twice is harmless, and keeping this function's own
  // signature independent of that resolution avoids coupling two call
  // sites that are otherwise unrelated.
  std::unique_ptr<ShaderModule> InlineModuleStorage;
  Expected<const ShaderModule *> ModuleOrErr =
      resolveShaderStageModule(StageInfo, InlineModuleStorage);
  if (!ModuleOrErr)
    return ModuleOrErr.takeError();
  const ShaderModule *Module = *ModuleOrErr;
  std::string EntryPoint = StageInfo.pName ? StageInfo.pName : "main";
  Expected<std::array<uint32_t, 3>> GroupSize =
      resolveComputeGroupSize(Module->words(), EntryPoint, {});
  if (!GroupSize)
    return GroupSize.takeError();
  uint64_t Invocations =
      uint64_t(GroupSize->at(0)) * GroupSize->at(1) * GroupSize->at(2);
  if ((*GroupSize)[0] > MaxSize[0] || (*GroupSize)[1] > MaxSize[1] ||
      (*GroupSize)[2] > MaxSize[2] || Invocations > MaxInvocations)
    return createStringError(inconvertibleErrorCode(),
                             "the %s stage's declared group size exceeds %s",
                             StageName.str().c_str(), LimitName.str().c_str());
  return Error::success();
}

//===----------------------------------------------------------------------===//
// Stage compilation
//===----------------------------------------------------------------------===//

/// Compiles one `VkPipelineShaderStageCreateInfo` into a
/// `feme::cpu::CompiledStage` for \p Stage: the same import/translate flow
/// the compute path uses, plus `feme::graphics::CanonicalizeStagePass` --
/// which rewrites the SPIR-V interface accesses into the `feme.stage.*`
/// family and builds the entry's `feme::EntrySignature` -- and
/// `StageCompileOptions` naming the stage (see "Graphics pipeline state").
///
/// \p EntryPointOverride selects a different entry point name than
/// \p StageInfo's own (falling back to `StageInfo.pName`, `"main"` by
/// default, when empty). This is only needed for a tessellation-control
/// module (roadmap H4b): both of its two split phases (roadmap H4a's
/// control-point function, kept under the module's own entry point name,
/// and its `<entry>.patchconstant` sibling) are tagged
/// `feme::ShaderStage::Hull` alike, so `feme::cpu::CompiledStage::create`'s
/// own "exactly one entry point of this stage" auto-detection cannot tell
/// them apart -- each of the two calls compiling one of them must instead
/// name its own entry point explicitly.
///
/// \p OutState, if non-null, is filled in from the selected entry point's
/// own `feme.tessellation.*` attributes (`feme::graphics::
/// getTessellationState`) before the module is hidden inside
/// `feme::cpu::CompiledStage::create` -- the last point at which the
/// un-JIT-ed `llvm::Function` is available to read them from.
///
/// \p OutGeometryState is \p OutState's geometry-stage counterpart
/// (roadmap H5e): filled in from the same entry point's `feme.geometry.*`
/// attributes (`feme::graphics::getGeometryState`) at the same point, for a
/// geometry module. At most one of \p OutState/\p OutGeometryState is ever
/// non-null for a given call -- a module is never both a tessellation and a
/// geometry stage.
///
/// \p OutMeshState is filled in the same way from a mesh module's own
/// `feme.mesh.*` attributes (`feme::graphics::getMeshState`, roadmap H6f).
/// Unlike \p OutState/\p OutGeometryState, a mesh module's entry point is
/// *not* rewritten by `feme::graphics::CanonicalizeStagePass` at all yet
/// (roadmap H6i is what will teach it to): the attributes this reads are
/// stamped directly by SPIR-V import (`ConvertSPIRVToLLVMPass`), so reading
/// them here needs no cooperation from that pass either way.
Expected<std::shared_ptr<feme::cpu::CompiledStage>> compileGraphicsStage(
    feme::Context &Ctx, const VkPipelineShaderStageCreateInfo &StageInfo,
    feme::ShaderStage Stage, const PipelineLayout &Layout,
    llvm::StringRef EntryPointOverride = {},
    std::optional<feme::graphics::TessellationState> *OutState = nullptr,
    std::optional<feme::graphics::GeometryState> *OutGeometryState = nullptr,
    std::optional<feme::graphics::MeshState> *OutMeshState = nullptr) {
  // (roadmap H74) Resolve this stage's real specialization overrides, then
  // patch them directly onto a private copy of the shader module's own
  // words before deserialization -- mirroring the compute path's own
  // `compileComputePipeline` (Pipeline.cpp) exactly, including its reason
  // for patching the raw SPIR-V rather than the deserialized MLIR module
  // (see `SpecializationPatch.h`'s file comment: `mlir::spirv::deserialize`
  // folds every spec constant to its module-declared default at
  // deserialization time, with no later plug-in point for a real
  // override). A private copy is used (never `Module->words()` itself)
  // since one `VkShaderModule` may back multiple pipelines, each with a
  // different `VkSpecializationInfo`.
  Expected<SmallVector<SpecializationOverride, 4>> Overrides =
      buildSpecializationOverrides(StageInfo.pSpecializationInfo);
  if (!Overrides)
    return Overrides.takeError();

  // (roadmap H29d) Resolves `StageInfo.module`, honoring
  // `VK_EXT_graphics_pipeline_library`'s inline shader-module creation (a
  // null `module` with a chained `VkShaderModuleCreateInfo`) the same way
  // the compute path's own `compileComputePipeline` does -- see
  // `resolveShaderStageModule`'s own comment (Pipeline.h).
  std::unique_ptr<ShaderModule> InlineModuleStorage;
  Expected<const ShaderModule *> ModuleOrErr =
      resolveShaderStageModule(StageInfo, InlineModuleStorage);
  if (!ModuleOrErr)
    return ModuleOrErr.takeError();
  const ShaderModule *Module = *ModuleOrErr;
  std::string DefaultEntryPoint = StageInfo.pName ? StageInfo.pName : "main";
  llvm::StringRef EntryPoint = EntryPointOverride.empty()
                                   ? llvm::StringRef(DefaultEntryPoint)
                                   : EntryPointOverride;

  SmallVector<uint32_t, 0> PatchedWords(Module->words());
  patchSpecializationConstants(PatchedWords, *Overrides);

  Expected<feme::Module> AsLLVMIR = importShaderModule(Ctx, PatchedWords);
  if (!AsLLVMIR)
    return AsLLVMIR.takeError();

  // (roadmap H88) A mesh or task entry point's group size may be declared
  // via `LocalSizeId` (spec-constant ids) rather than a literal `LocalSize`
  // -- `ConvertSPIRVToLLVMPass` only ever stamps `hlsl.numthreads` from the
  // latter (`EntryPointInfo::LocalSize`, populated solely from a plain
  // `spirv.ExecutionMode LocalSize`'s literal operands), and
  // `feme::spirv::createConvertSPIRVToLLVMPass`'s own `ExecutionModeIdPattern`
  // just drops `LocalSizeId` outright, deferring its resolution to this
  // Vulkan-level scanner (see GroupSize.h's file comment) -- so a
  // `LocalSizeId`-only entry point reaches the CPU target with no
  // `hlsl.numthreads` attribute at all, and every one of its group-size
  // readers (`DispatchArgsLayout.h`'s `getThreadGroupSize`, `SIMDize.cpp`)
  // silently default to a single-invocation `{1, 1, 1}` group instead of
  // the real, specialization-resolved size. The compute path's own
  // `compileComputePipeline` (Pipeline.cpp) already resolves and stamps
  // this after translation for exactly this reason; do the same here for
  // the two stages that can carry a compute-shaped group size.
  if (Stage == feme::ShaderStage::Mesh ||
      Stage == feme::ShaderStage::Amplification) {
    Expected<std::array<uint32_t, 3>> GroupSize =
        resolveComputeGroupSize(Module->words(), EntryPoint, *Overrides);
    if (!GroupSize)
      return GroupSize.takeError();
    if (llvm::Function *Entry = feme::findFunctionByEntryPointName(
            AsLLVMIR->getLLVMModule(), EntryPoint, Stage)) {
      std::string NumThreads =
          (llvm::Twine(GroupSize->at(0)) + "," + llvm::Twine(GroupSize->at(1)) +
           "," + llvm::Twine(GroupSize->at(2)))
              .str();
      Entry->addFnAttr("hlsl.numthreads", NumThreads);
    }
  }

  // (roadmap L12c) Resolve any unbounded (`RuntimeDescriptorArray`) resource
  // range against this pipeline's own layout before compiling -- see that
  // function's comment (Pipeline.h/.cpp; shared with the compute path).
  patchUnboundedResourceRanges(AsLLVMIR->getLLVMModule(), Layout);

  // `InlineHelperFunctionsPass` (below) runs `llvm::AlwaysInlinerPass`,
  // which -- unlike `UnrollConstantTripCountStageLoopsPass`/
  // `CanonicalizeStagePass` further down, neither of which queries any
  // analysis -- requires a `FunctionAnalysisManager` reachable through a
  // registered `InnerAnalysisManagerProxy`; a bare, unregistered `MAM`
  // (this function's previous whole approach) asserts the moment it's
  // asked for one. Registering the full, ordinary analysis set through a
  // `PassBuilder` up front (mirroring `feme::cpu::runPipeline`'s own,
  // later, equivalent setup in Target/CPU/Pipeline.cpp) costs nothing
  // extra for the two passes that never queried anything anyway.
  PassBuilder PB(AsLLVMIR->getLLVMModule().getContext());
  LoopAnalysisManager LAM;
  FunctionAnalysisManager FAM;
  CGSCCAnalysisManager CGAM;
  ModuleAnalysisManager MAM;
  PB.registerModuleAnalyses(MAM);
  PB.registerCGSCCAnalyses(CGAM);
  PB.registerFunctionAnalyses(FAM);
  PB.registerLoopAnalyses(LAM);
  PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);
  // (Roadmap L217) Must run before `CanonicalizeStagePass` below (not just
  // relegated to `feme::cpu::runPipeline`'s own, later
  // `InlineHelperFunctionsPass` invocation) for the same reason
  // `UnrollConstantTripCountStageLoopsPass` immediately below it must: a
  // GLSL/glslang-sourced tessellation-control entry whose body mixes
  // per-vertex and per-patch (`gl_TessLevelOuter`/`Inner`) writes with no
  // `gl_InvocationID` guard or barrier reaches `CanonicalizeStagePass`'s
  // own `splitBarrierlessTessellationControlEntry` (roadmap H9c), which
  // clones that one function into separate control-point/patch-constant
  // phases and prunes each clone's stage-IO stores down to its own
  // frequency. A per-vertex-only stage input (e.g. `in_color`) read only
  // to compute a now-pruned-away per-vertex store becomes genuinely dead
  // in the patch-constant clone once that store is gone -- *if* the read
  // and the store are both directly in this one function. But a
  // GLSL-sourced module routinely still has that read behind a call to a
  // separate, not-yet-inlined user-defined helper function at this point
  // (`InlineHelperFunctionsPass`'s own header comment, roadmap L76b) --
  // `runPipeline`'s later inlining happens only after the split/prune
  // above has already committed to (and, for the patch-constant clone,
  // already compiled) a function whose surviving `feme.stage.input.load`
  // call has no corresponding entry in that phase's own signature, which
  // fails outright (`feme-cpu-wrap-patch-constant: input load refers to
  // an unknown signature element`) rather than silently keeping stale
  // dead code around the way an ordinary same-function dead store's own
  // leftover address computation does. Inlining every helper function
  // before the split ensures `pruneStageIOStoresByFrequency`'s own
  // (roadmap L217) dead-input-load sweep can see straight through to
  // every load a pruned store used to keep alive, exactly as it already
  // does for a never-uninlined HLSL/DXIL-sourced module.
  feme::cpu::InlineHelperFunctionsPass().run(AsLLVMIR->getLLVMModule(), MAM);
  // (Roadmap L128/L128(a)/L128(b)) Must run *before* `CanonicalizeStagePass`
  // below, not after and not deferred to `feme::cpu::runPipeline` -- this
  // is the authoritative signature-building pass for a graphics-pipeline
  // shader (`feme::cpu::CompiledStage::create`'s own, later
  // `CanonicalizeStagePass` invocation inside `runPipeline` is a no-op
  // repeat of work this one already did, too late to affect the
  // `EntrySignature` bytes `CompiledStage::create` captures before ever
  // calling `runPipeline`). See `UnrollConstantTripCountLoops.h`'s own
  // header comment for the full rationale.
  feme::graphics::UnrollConstantTripCountStageLoopsPass().run(
      AsLLVMIR->getLLVMModule(), MAM);
  if (::getenv("FEME_DUMP_IR_PRECANON"))
    AsLLVMIR->getLLVMModule().print(llvm::errs(), nullptr);
  feme::graphics::CanonicalizeStagePass().run(AsLLVMIR->getLLVMModule(), MAM);
  if (::getenv("FEME_DUMP_IR_POSTCANON"))
    AsLLVMIR->getLLVMModule().print(llvm::errs(), nullptr);

  if (OutState || OutGeometryState || OutMeshState) {
    // (roadmap L485) `Module::getFunction(EntryPoint)` resolves to
    // whichever function happens to still carry that literal LLVM
    // symbol -- for a single-module, multi-entry-point SPIR-V binary
    // like `module.same_module_geom`'s (`createCombinedModule`'s shape),
    // SPIR-V deserialization keeps only the *first*-encountered entry
    // with a given `OpEntryPoint` Name on that bare symbol and
    // disambiguates every later one of a different stage sharing that
    // same Name onto a suffixed symbol (see `getEntryPointName`'s own
    // comment). Since every stage here legally uses the same `pName`
    // ("main"), a raw `getFunction(EntryPoint)` lookup always silently
    // resolved to the *first* stage's entry (typically Vertex),
    // regardless of which stage was actually being compiled: a geometry
    // compile looked up its own tessellation/geometry/mesh execution-mode
    // attributes on the *vertex* entry instead, which naturally has none,
    // producing the misleading "declares no input/output primitive class
    // execution mode" diagnostic even though the geometry entry's own
    // attributes (`feme.geometry.*`) were always present and correct.
    // `findFunctionByEntryPointName` disambiguates by stage as well as
    // name, exactly as every other entry-point lookup in this file
    // already does.
    llvm::Function *Entry = feme::findFunctionByEntryPointName(
        AsLLVMIR->getLLVMModule(), EntryPoint, Stage);
    if (OutState)
      *OutState =
          Entry ? feme::graphics::getTessellationState(*Entry) : std::nullopt;
    if (OutGeometryState)
      *OutGeometryState =
          Entry ? feme::graphics::getGeometryState(*Entry) : std::nullopt;
    if (OutMeshState)
      *OutMeshState =
          Entry ? feme::graphics::getMeshState(*Entry) : std::nullopt;
  }

  feme::cpu::StageCompileOptions Opts;
  Opts.Stage = Stage;
  Opts.EntryPoint = EntryPoint;
  Expected<std::unique_ptr<feme::cpu::CompiledStage>> Compiled =
      runOnCompileStack([&] {
        return feme::cpu::CompiledStage::create(Ctx, std::move(*AsLLVMIR),
                                                Opts);
      });
  if (!Compiled)
    return Compiled.takeError();
  return std::shared_ptr<feme::cpu::CompiledStage>(std::move(*Compiled));
}

const feme::SignatureElement *
findSystemValue(const feme::EntrySignature &Sig, feme::SignatureDirection Dir,
                feme::SignatureSystemValue SysVal) {
  for (const feme::SignatureElement &Elt : Sig.Elements)
    if (Elt.Direction == Dir && Elt.SystemValue == SysVal)
      return &Elt;
  return nullptr;
}

const feme::SignatureElement *findLocation(const feme::EntrySignature &Sig,
                                           feme::SignatureDirection Dir,
                                           uint32_t Location,
                                           uint32_t Component = 0) {
  for (const feme::SignatureElement &Elt : Sig.Elements)
    if (Elt.Direction == Dir &&
        Elt.SystemValue == feme::SignatureSystemValue::None && Elt.Location &&
        *Elt.Location == Location && Elt.FirstComponent == Component)
      return &Elt;
  return nullptr;
}

Expected<feme::EntrySignature>
getStageSignature(const feme::cpu::CompiledStage &Stage) {
  std::vector<uint8_t> Bytes = Stage.getArtifactInfo().Signature;
  if (Bytes.empty())
    return createStringError(inconvertibleErrorCode(),
                             "compiled stage carries no signature "
                             "reflection");
  return feme::parseSignature(Bytes);
}

/// Validates the vertex -> fragment interface against the core reflection
/// G0 produces: "Cross-stage interface matching is validated at pipeline
/// creation ... and a mismatch is a pipeline-creation failure with a
/// diagnostic, never a silently mislinked varying." Also checks the two
/// interface obligations the executor itself has -- an `SV_Position`
/// output from whichever stage the rasterizer actually reads it from, and
/// one `SV_TargetN` fragment output per color attachment -- here, at
/// creation, rather than leaving them for the first draw.
///
/// \p FragmentStage is `nullptr` for a pipeline that legally omitted its
/// fragment stage (roadmap H2j, only possible when \p ColorAttachments
/// is empty, matching `VUID-VkGraphicsPipelineCreateInfo-pStages-06894`'s
/// own condition): every fragment-side check below (varying linkage, per-
/// attachment outputs) is skipped in that case, since there is no fragment
/// signature to check them against.
///
/// \p DomainStage is non-`nullptr` for a pipeline with tessellation stages
/// (roadmap H4b). When present, it -- not \p VertexStage -- is the stage
/// whose own output is rasterized (`PatchPipeline.cpp`'s
/// `runPatchPipeline`), so the `SV_Position` requirement below is checked
/// against it instead: a tessellation-evaluation shader computes its own
/// clip-space position from `gl_TessCoord`/patch data, and per
/// `dEQP-VK.tessellation.winding.*`'s own real-world shape, the vertex
/// stage feeding it may legally write nothing at all (an empty `void
/// main(void) {}`) when the evaluation shader never reads a per-vertex
/// input back via `gl_in[]` (roadmap H4h).
///
/// \p GeometryStage is non-`nullptr` for a pipeline with a geometry stage
/// (roadmap H5e), and takes over \p DomainStage's role as "the stage whose
/// own output is rasterized" whenever both are present: a geometry stage
/// runs after tessellation, and its own emitted vertices -- not the domain
/// stage's per-domain-point ones -- are what `Executor::executeDraws`
/// (roadmap H5d) actually clips/interpolates/rasterizes.
///
/// (roadmap L238) This function no longer takes a `RasterizerDiscardEnable`
/// parameter: the "does every pre-rasterization chain write `SV_Position`"
/// requirement it used to gate (skipped for a `rasterizerDiscardEnable`
/// pipeline, which never reaches the rasterizer at all -- a pure
/// `VK_EXT_transform_feedback`-capture pipeline, e.g. `dEQP-VK.
/// transform_feedback.fuzz.random_geometry.all_instance_array.75`, sets
/// exactly this combination) no longer exists at all: omitting
/// `SV_Position`/`gl_Position` entirely is legal per the Vulkan spec for
/// any pipeline, `rasterizerDiscardEnable` or not (see the comment on
/// `Position`'s own check below).
///
/// (roadmap L400) \p UsedVertexInputLocations, if non-null, is filled with
/// the `Location` of every vertex-shader-declared input this function
/// validates below -- i.e. every location the vertex shader's own entry
/// signature actually reads from, as opposed to every location the
/// pipeline's `VkVertexInputAttributeDescription`s merely declare. The
/// Vulkan spec's draw-time "every vertex input binding must have a bound
/// buffer" requirement (e.g. VUID-vkCmdDraw-None-04914) is scoped to
/// "vertex input bindings accessed via vertex input variables declared in
/// the vertex shader entry point's interface" -- a binding whose only
/// attribute the shader never actually declares as an input (a vertex
/// shader may ignore a `VkVertexInputAttributeDescription` entirely, e.g.
/// one driving a draw purely from `gl_VertexIndex`-indexed constants) is
/// not "accessed" by that definition and so needs no buffer bound at all.
/// `CommandBuffer.cpp`'s `bindingHasAnyAttribute` uses this to tell the two
/// cases apart at draw time.
Error validateStageInterfaces(
    const feme::cpu::CompiledStage &VertexStage,
    const feme::cpu::CompiledStage *FragmentStage,
    const feme::cpu::CompiledStage *DomainStage,
    const feme::cpu::CompiledStage *GeometryStage,
    llvm::ArrayRef<AttachmentFormat> ColorAttachments,
    llvm::ArrayRef<VertexInputAttribute> Attributes,
    llvm::ArrayRef<uint32_t> ColorAttachmentLocations,
    std::vector<uint32_t> *UsedVertexInputLocations = nullptr) {
  Expected<feme::EntrySignature> VSSig = getStageSignature(VertexStage);
  if (!VSSig)
    return VSSig.takeError();

  std::optional<feme::EntrySignature> DomainSig;
  if (DomainStage) {
    Expected<feme::EntrySignature> Parsed = getStageSignature(*DomainStage);
    if (!Parsed)
      return Parsed.takeError();
    DomainSig = std::move(*Parsed);
  }
  std::optional<feme::EntrySignature> GeomSig;
  if (GeometryStage) {
    Expected<feme::EntrySignature> Parsed = getStageSignature(*GeometryStage);
    if (!Parsed)
      return Parsed.takeError();
    GeomSig = std::move(*Parsed);
  }
  // The stage whose own output actually reaches clipping, the viewport
  // transform and the interpolator, in precedence order: a bound geometry
  // stage's emitted vertices, else a bound domain stage's evaluated ones,
  // else the vertex stage's own -- exactly the chain `Executor::
  // executeDraws`'s `PreGeometrySig`/`RasterSig` selection already applies
  // at draw time.
  const feme::EntrySignature &PositionSig =
      GeomSig ? *GeomSig : (DomainSig ? *DomainSig : *VSSig);

  const feme::SignatureElement *Position =
      findSystemValue(PositionSig, feme::SignatureDirection::Output,
                      feme::SignatureSystemValue::Position);
  // (roadmap H5e-b) A geometry entry point that emits no vertices at all
  // (e.g. `dEQP-VK.geometry.emit.*_emit_0_end_0`'s degenerate `void
  // main(void) {}` bodies, which call neither `EmitVertex` nor
  // `EndPrimitive`) has no output signature to speak of: SPIR-V only lists
  // an entry point's *used* interface variables, so an unwritten
  // `gl_Position` simply never appears at all -- `PositionSig.Elements` is
  // empty, not just missing `Position`.
  bool GeometryNeverWrites = GeometryStage && PositionSig.Elements.empty();
  // (roadmap L238) The last pre-rasterization stage not writing
  // `SV_Position`/`gl_Position` at all is legal per the Vulkan spec ("If
  // the last vertex processing stage shader entry point's interface does
  // not include a variable decorated with Position, the ... position ...
  // are undefined for each vertex" -- core spec section 15.1, "Shader
  // Interfaces") -- not a pipeline-creation failure, unlike this session's
  // prior narrower `GeometryNeverWrites`/`RasterizerDiscardEnable`-gated
  // exemptions, which only covered the two cases this ICD's own executor
  // previously knew how to skip rasterizing gracefully at draw time
  // without dereferencing a null position (`Executor.cpp`'s
  // `RasterizePrimitives`, `if (!VSPosition) return Error::success();`).
  // That same graceful skip now runs unconditionally whenever `Position`
  // is absent, not just for those two -- `dEQP-VK.pipeline.monolithic.
  // no_position.*`'s own real shape (any subset of the pre-rasterization
  // chain may legally omit writing position; its own fragment shader
  // always outputs the same color as the render target's clear color
  // regardless, so no rasterized pixel, however placed, ever changes the
  // final image, and the test only additionally checks per-stage
  // invocation counts via SSBO atomics -- unaffected by whether this
  // stage's own output ever reaches the rasterizer). A *malformed*
  // `Position` -- one genuinely written, but with the wrong component
  // count -- remains a hard creation-time error below: unlike an entirely
  // absent one, the executor has no graceful fallback for that shape at
  // all.
  if (Position && Position->ComponentCount != 4)
    return createStringError(
        inconvertibleErrorCode(),
        "%s stage's SV_Position output must have 4 components",
        GeometryStage ? "geometry"
                      : (DomainStage ? "tessellation evaluation" : "vertex"));

  if (FragmentStage) {
    Expected<feme::EntrySignature> FSSig = getStageSignature(*FragmentStage);
    if (!FSSig)
      return FSSig.takeError();

    // (roadmap H5e-b) Mirrors the `GeometryNeverWrites` relaxation above:
    // a geometry stage that emits no vertices at all never reaches the
    // fragment stage in the first place, so its own empty output
    // signature has nothing sensible to link a fragment input against
    // either. Skipping the whole location-linkage loop (rather than just
    // the lookup) also skips the fragment input's own "has no location"
    // check, which is fine -- that check exists to make the lookup below
    // meaningful, and there is no lookup to make meaningful here.
    if (!GeometryNeverWrites) {
      for (const feme::SignatureElement &FSIn : FSSig->Elements) {
        if (FSIn.Direction != feme::SignatureDirection::Input ||
            FSIn.SystemValue != feme::SignatureSystemValue::None)
          continue;
        if (!FSIn.Location)
          return createStringError(inconvertibleErrorCode(),
                                   "fragment input element %u has no location "
                                   "to link against a vertex output",
                                   FSIn.ElementID);
        const feme::SignatureElement *VSOut = findLocation(
            PositionSig, feme::SignatureDirection::Output, *FSIn.Location,
            FSIn.FirstComponent);
        if (!VSOut)
          return createStringError(inconvertibleErrorCode(),
                                   "fragment input location %u has no matching "
                                   "vertex stage output",
                                   *FSIn.Location);
        // (roadmap L94(i)) `VK_KHR_maintenance4` allows a fragment input
        // to declare fewer vector components than its matching vertex (or
        // last pre-rasterization stage) output: only the fragment's own
        // leading components are read. Only the reverse -- a fragment
        // input wanting *more* components than its producer wrote -- is
        // still rejected, mirroring `StageLink.cpp`'s `linkStageElements`.
        if (FSIn.ComponentCount > VSOut->ComponentCount ||
            VSOut->ComponentType != FSIn.ComponentType)
          return createStringError(inconvertibleErrorCode(),
                                   "vertex output and fragment input at "
                                   "location %u disagree on component "
                                   "count/type",
                                   *FSIn.Location);
      }
    }

    for (uint32_t I = 0; I != ColorAttachments.size(); ++I) {
      // (roadmap H7s) A `VK_ATTACHMENT_UNUSED` color-attachment slot
      // (`GraphicsPipeline.cpp`'s own `getRenderTargets` placeholder,
      // `ResourceFormat::Unknown`) still counts toward
      // `colorAttachmentCount()`/this location range, but has no real
      // attachment for a fragment output at that location to write to --
      // the write is discarded either way (`Executor.cpp`'s own
      // `Att.Data.empty()` handling), so the fragment stage is not
      // required to declare an output there at all.
      if (ColorAttachments[I].Format == feme::cpu::ResourceFormat::Unknown)
        continue;
      // (roadmap L387) A multi-subpass classic `VkRenderPass` translated
      // to dynamic rendering (CTS's own `renderpasses.dynamic_rendering.*`
      // shape) chains a `VkRenderingAttachmentLocationInfo` onto this
      // pipeline's own `VkGraphicsPipelineCreateInfo::pNext`, remapping
      // attachment index `I` (an index into the *combined*, cross-subpass
      // attachment list every subpass's pipeline is created against) to
      // the fragment-shader output *location* this particular subpass's
      // pipeline actually uses for it -- which is not necessarily `I`
      // itself. `VK_ATTACHMENT_UNUSED` there means this subpass's pipeline
      // writes no output for attachment index `I` at all (handled exactly
      // like the existing `!Color` fallback below). Without a chained
      // struct (the overwhelmingly common, single-subpass case), the
      // mapping defaults to identity, preserving every previously-passing
      // pipeline's behavior.
      uint32_t Location = I;
      if (I < ColorAttachmentLocations.size()) {
        if (ColorAttachmentLocations[I] == VK_ATTACHMENT_UNUSED)
          continue;
        Location = ColorAttachmentLocations[I];
      }
      const feme::SignatureElement *Color =
          findLocation(*FSSig, feme::SignatureDirection::Output, Location);
      // (roadmap H11) A fragment stage is not required to declare an
      // output at every location a real (non-`Unknown`) color attachment
      // occupies -- unlike a *used* attachment's own component-count/type
      // shape (still validated below when an output does exist), simply
      // never writing a location at all is legal per the Vulkan spec's own
      // fragment-output-interface rules (the color attachment keeps
      // whatever value it already held, "undefined" only in the sense
      // that this ICD need not compute one, not a validation error): CTS's
      // own `dEQP-VK.renderpasses.*.unused_clear_attachments.*` family
      // (and, transitively, every `sampleread`/`load_store_op_none`/
      // `local_read` case reusing the same pipeline shape) creates one
      // shared pipeline whose `VkPipelineRenderingCreateInfo` always names
      // every slot's real format, then renders it against a *subset* of
      // real attachments at a time (the rest `VK_NULL_HANDLE` in that
      // draw's own `VkRenderingAttachmentInfo`, `Executor.cpp`'s own
      // `Att.Data.empty()` handling) with a fragment stage that only ever
      // declares an output for the locations it plans to use across any
      // draw -- there is no requirement (and no way, at pipeline-creation
      // time) for every one of that pipeline's declared attachments to be
      // bound on every draw that reuses it. Only a *present* output's own
      // shape is still validated (below), matching what `Executor.cpp`'s
      // parallel draw-time linkage already does when an attachment is
      // genuinely bound (non-`Unknown`, non-`VK_NULL_HANDLE`) but the
      // fragment stage still has no matching output there.
      if (!Color)
        continue;
      // (roadmap H7t) A fragment output narrower than 4 components (e.g.
      // a `vec3`) is legal per the SPIR-V/GLSL spec -- the missing
      // trailing components are simply never written by the shader, and
      // `Executor.cpp`'s own `readFragmentColor` fills them with their
      // defined identity value (`0.0` for a missing green/blue channel,
      // `1.0` for a missing alpha) at draw time, mirroring
      // `ImageFixture.cpp`'s `unpackColor`'s own precedent for a color
      // format lacking a channel entirely.
      // (roadmap H29l) An integer color attachment expects a matching
      // `UInt`/`SInt` fragment output rather than a `Float` one --
      // `expectedColorComponentType` (Pipeline.h) resolves which, exactly
      // as `Executor.cpp`'s own draw-time linkage has since roadmap H8p.
      // This check used to hard-code `Float`, so it rejected at creation
      // the very `uvec4`-into-`R8G8B8A8_UINT` shape the executor was
      // already prepared to draw.
      feme::SignatureComponentType Want =
          feme::graphics::expectedColorComponentType(
              ColorAttachments[I].Format);
      if (Color->ComponentCount == 0 || Color->ComponentCount > 4 ||
          !feme::graphics::isCompatibleColorComponentType(Want,
                                                          Color->ComponentType))
        return createStringError(inconvertibleErrorCode(),
                                 "fragment stage has no %s "
                                 "output of 1-4 components at location %u "
                                 "(SV_Target%u)",
                                 Want == feme::SignatureComponentType::Float
                                     ? "floating-point"
                                     : "integer",
                                 Location, Location);
    }
  }
  // (roadmap H9a) A fragment-less pipeline may legally declare a nonempty
  // `ColorAttachments` too -- this used to be an invariant this function
  // itself enforced (`GraphicsPipeline.cpp`'s own pipeline-creation-time
  // rejection, removed by this same row), but is no longer one now that
  // the rejection is gone. Nothing above this point needed
  // `ColorAttachments` to be empty in the `!FragmentStage` case anyway:
  // the whole per-location fragment-output-matching loop above is already
  // scoped to `if (FragmentStage)`, so it is simply never reached here,
  // leaving every color attachment unvalidated (and, at draw time,
  // unwritten -- `Executor.cpp`'s own `!Pipeline.hasFragmentStage()`
  // early return).

  // Every located vertex *input* must be supplied by a vertex attribute:
  // an unbound one would read as zero at every vertex, which is a silently
  // wrong image rather than a diagnosable failure.
  for (const feme::SignatureElement &VSIn : VSSig->Elements) {
    if (VSIn.Direction != feme::SignatureDirection::Input ||
        VSIn.SystemValue != feme::SignatureSystemValue::None)
      continue;
    if (!VSIn.Location)
      return createStringError(inconvertibleErrorCode(),
                               "vertex input element %u has no location",
                               VSIn.ElementID);
    // (roadmap L405) A matrix vertex input (or, equivalently, an
    // array-typed one, e.g. `dEQP-VK.pipeline.*.vertex_input.max_
    // attributes.query_max_attributes.*`'s `vec4 attr[N]`) reflects as a
    // *single* `SignatureElement` whose `RowCount` spans `RowCount`
    // consecutive locations starting at `*VSIn.Location` -- exactly the
    // same shape `Executor.cpp`'s own vertex-fetch loop already walks via
    // `RowLocation = *Elt.Location + Row`. Checking/recording only the
    // base `*VSIn.Location` here (as this loop used to) silently ignores
    // every row beyond the first: a binding supplying *only* those later
    // rows' attributes (as happens whenever `BINDING_MAPPING_ONE_TO_MANY`
    // splits a single multi-row element's rows across more than one
    // binding -- not just across separate attributes) would never be
    // recorded into `UsedVertexInputLocations`, making
    // `CommandBuffer.cpp`'s `bindingHasAnyAttribute` wrongly treat that
    // binding as unused and skip fetching it at draw time, reading those
    // rows as zero instead of their actual bound data -- or, once those
    // rows' own locations are consulted elsewhere (e.g. `Executor.cpp`'s
    // own fetch, which already walks every row), surfacing as a draw-time
    // "vertex input location N has no bound vertex buffer attribute"
    // failure instead.
    for (uint32_t Row = 0; Row != VSIn.RowCount; ++Row) {
      uint32_t RowLocation = *VSIn.Location + Row;
      bool Found = false;
      for (const VertexInputAttribute &Attr : Attributes)
        Found |= Attr.Location == RowLocation;
      if (!Found)
        return createStringError(inconvertibleErrorCode(),
                                 "vertex input location %u has no matching "
                                 "VkVertexInputAttributeDescription",
                                 RowLocation);
      // (roadmap L400) This location is genuinely read by the vertex
      // shader's own entry signature -- record it so draw time can tell
      // "the shader needs this binding's buffer" apart from "the pipeline
      // merely declared an attribute at this binding that the shader never
      // actually reads."
      if (UsedVertexInputLocations)
        UsedVertexInputLocations->push_back(RowLocation);
    }
  }
  return Error::success();
}

//===----------------------------------------------------------------------===//
// Render-target identity
//===----------------------------------------------------------------------===//

/// The color attachment formats, sample count, and depth/stencil formats a
/// graphics pipeline is created against: either from its `VkRenderPass` and
/// subpass index, or -- for a dynamic-rendering pipeline -- from the
/// `VkPipelineRenderingCreateInfo` chained onto its create info. Both
/// normalize into the same shape, exactly as the render-target binding
/// itself does at draw time.
///
/// Declared in `GraphicsPipeline.h` (as `feme::vulkan::PipelineRenderTargets`,
/// used here via this namespace's own using-directive) rather than here,
/// so `GraphicsPipelineLibraryState` can cache one eagerly -- see that
/// field's own comment.

const VkPipelineRenderingCreateInfo *findRenderingCreateInfo(const void *Next) {
  for (const auto *Header = static_cast<const VkBaseInStructure *>(Next);
       Header; Header = Header->pNext)
    if (Header->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO)
      return reinterpret_cast<const VkPipelineRenderingCreateInfo *>(Header);
  return nullptr;
}

/// (roadmap L387) A `VkRenderingAttachmentLocationInfo` chained onto
/// `VkGraphicsPipelineCreateInfo::pNext` gives this pipeline's own static
/// `pColorAttachmentLocations` remap -- see `validateStageInterfaces`'s own
/// comment on why this is needed for a multi-subpass classic `VkRenderPass`
/// translated to dynamic rendering. Distinct from (and, per the spec, must
/// agree with) the dynamic `vkCmdSetRenderingAttachmentLocations` form
/// already handled by `CommandBuffer.cpp` (roadmap F8) -- that command sets
/// the *current* mapping for subsequent draws, while this is only consulted
/// here, at pipeline-creation-time validation, before any such command can
/// possibly have run.
const VkRenderingAttachmentLocationInfo *
findRenderingAttachmentLocationInfo(const void *Next) {
  for (const auto *Header = static_cast<const VkBaseInStructure *>(Next);
       Header; Header = Header->pNext)
    if (Header->sType == VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO)
      return reinterpret_cast<const VkRenderingAttachmentLocationInfo *>(
          Header);
  return nullptr;
}

/// Whether \p CreateInfo statically disables rasterization -- i.e.
/// `VkPipelineRasterizationStateCreateInfo::rasterizerDiscardEnable` is
/// `VK_TRUE` and not overridden by `VK_DYNAMIC_STATE_RASTERIZER_DISCARD_
/// ENABLE` -- in which case every one of `pViewportState`/
/// `pMultisampleState`/`pDepthStencilState`/`pColorBlendState` is entirely
/// unused per the spec and may be any value at all, including a garbage,
/// unreadable pointer (`dEQP-VK.api.pipeline.
/// pipeline_invalid_pointers_unused_structs.graphics`'s own genuine
/// `SIGSEGV`, roadmap L382: it deliberately sets each of those four to
/// `~0` cast to a pointer, to verify a conformant driver never reads any
/// of them). A dynamically-controlled `rasterizerDiscardEnable` can't be
/// resolved this early (its real runtime value isn't known until a
/// command buffer actually records it), so this conservatively reports
/// "not statically discarded" in that case -- matching this file's other
/// static/dynamic precedent (see `translateViewportState`'s own comment
/// on the null-`pViewportState` case this subsumes).
bool isRasterizationStaticallyDiscarded(
    const VkGraphicsPipelineCreateInfo &CreateInfo) {
  const VkPipelineRasterizationStateCreateInfo *Raster =
      CreateInfo.pRasterizationState;
  if (!Raster || !Raster->rasterizerDiscardEnable)
    return false;
  if (const VkPipelineDynamicStateCreateInfo *Dynamic =
          CreateInfo.pDynamicState)
    for (uint32_t I = 0; I != Dynamic->dynamicStateCount; ++I)
      if (Dynamic->pDynamicStates[I] ==
          VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE)
        return false;
  return true;
}

Expected<PipelineRenderTargets>
getRenderTargets(const VkGraphicsPipelineCreateInfo &CreateInfo) {
  PipelineRenderTargets Targets;
  if (CreateInfo.renderPass) {
    const RenderPass &Pass = *fromHandle<RenderPass>(CreateInfo.renderPass);
    if (CreateInfo.subpass >= Pass.subpasses().size())
      return createStringError(inconvertibleErrorCode(),
                               "graphics pipeline names subpass %u, which its "
                               "VkRenderPass does not have",
                               CreateInfo.subpass);
    const SubpassDescription &Subpass = Pass.subpasses()[CreateInfo.subpass];
    // (roadmap H7s) Whether any slot in `Subpass.ColorAttachments` supplied
    // a real sample count below -- tracked explicitly rather than
    // inferring it from `Subpass.ColorAttachments.empty()` the way H7n's
    // own depth/stencil-only fallback below still does, since a subpass
    // may have a non-empty color attachment list where every slot is
    // `VK_ATTACHMENT_UNUSED` (this row's own motivating shape has one real
    // slot and one unused one, but nothing rules out all-unused either).
    bool AnyColorSampleCount = false;
    for (uint32_t Index : Subpass.ColorAttachments) {
      if (Index == VK_ATTACHMENT_UNUSED) {
        // (roadmap H7s) A present-but-unused color attachment slot
        // (`VK_ATTACHMENT_UNUSED`, e.g. `dEQP-VK.pipeline.monolithic.
        // multisample.alpha_to_coverage_unused_attachment.*`'s own
        // location-0 slot): this mirrors a `VK_NULL_HANDLE`
        // `VkRenderingAttachmentInfo::imageView` (roadmap E5) -- the slot
        // still counts toward `colorAttachmentCount()`/`ColorBlends` (so
        // `Info->attachmentCount` and the fragment stage's own output
        // locations still line up one-to-one with real attachment
        // indices), but carries no format of its own and never
        // contributes a sample count. `ResourceFormat::Unknown` is never
        // consulted for an unused slot downstream (`buildRenderTargetBinding`,
        // CommandBuffer.cpp, resolves it to an empty `AttachmentView`
        // that every write already skips, the same "not bound" handling
        // an unused dynamic-rendering slot gets), so any placeholder
        // value here is safe.
        Targets.Colors.push_back(feme::cpu::ResourceFormat::Unknown);
        continue;
      }
      Targets.Colors.push_back(Pass.attachments()[Index].Format);
      Targets.SampleCount = Pass.attachments()[Index].SampleCount;
      AnyColorSampleCount = true;
    }
    if (Subpass.DepthStencilAttachment != VK_ATTACHMENT_UNUSED) {
      Targets.DepthStencil =
          Pass.attachments()[Subpass.DepthStencilAttachment].Format;
      // A classic render pass's depth/stencil attachment reference names
      // one image with one format, but that format may only have one of
      // the two aspects (e.g. `S8_UINT` has no depth aspect at all) --
      // `DepthFormat`/`StencilFormat` are only set when the format
      // actually supports that aspect, matching `isSupportedDepth/
      // StencilAttachmentFormat`'s own per-aspect semantics (dEQP-VK.
      // renderpasses.renderpass2.depth_stencil_resolve.*.s8_uint.*
      // creates a pipeline with `depthTestEnable = VK_TRUE` against
      // exactly this kind of stencil-only attachment, relying on the
      // spec's "no depth attachment -> depth test is a no-op" rule).
      if (isSupportedDepthAttachmentFormat(*Targets.DepthStencil))
        Targets.DepthFormat = Targets.DepthStencil;
      if (isSupportedStencilAttachmentFormat(*Targets.DepthStencil))
        Targets.StencilFormat = Targets.DepthStencil;
      // (roadmap H7n) A subpass with no color attachments at all (a real
      // depth/stencil-only render, e.g. `dEQP-VK.pipeline.monolithic.
      // multisample.alpha_to_coverage_no_color_attachment.*`'s own
      // `RENDER_TYPE_DEPTHSTENCIL_ONLY`) left `Targets.SampleCount` at its
      // single-sample default above -- the `for` loop over
      // `Subpass.ColorAttachments` above, the only place that ever set it,
      // never executes when that list is empty -- silently rejecting
      // every genuinely multisampled depth/stencil-only pipeline as
      // "disagreeing" with a render target whose real sample count this
      // code never actually consulted. Fall back to the depth/stencil
      // attachment's own sample count whenever no color attachment
      // supplied one -- extended by roadmap H7s to also cover a subpass
      // whose color attachment list is non-empty but every slot in it is
      // unused (the same "no color attachment actually set it" gap, just
      // reached a different way).
      if (!AnyColorSampleCount)
        Targets.SampleCount =
            Pass.attachments()[Subpass.DepthStencilAttachment].SampleCount;
    }
    // A subpass with neither color nor depth/stencil attachments has no
    // attachment sample count to derive. Its pipeline's rasterization sample
    // count is therefore the only applicable count, as it is for dynamic
    // rendering below.
    if (!AnyColorSampleCount && !Targets.DepthStencil &&
        CreateInfo.pMultisampleState &&
        !isRasterizationStaticallyDiscarded(CreateInfo))
      Targets.SampleCount = static_cast<uint32_t>(
          CreateInfo.pMultisampleState->rasterizationSamples);
    return Targets;
  }

  // (roadmap L491) `VkPipelineRenderingCreateInfo` is optional, not
  // required, whenever `renderPass` is `VK_NULL_HANDLE`:
  // `VUID-VkGraphicsPipelineCreateInfo-dynamicRendering-06576` only
  // requires `renderPass` to be non-null when the `dynamicRendering`
  // feature is *disabled* -- with that feature enabled (this device
  // always enables it), a pipeline with neither a `VkRenderPass` nor a
  // chained `VkPipelineRenderingCreateInfo` is the spec's own way of
  // declaring "no attachments at all" (every other `VkPipelineRendering
  // CreateInfo`-referencing VUID is phrased conditionally on a field of
  // that struct, e.g. "if `colorAttachmentCount` is not 0", which is
  // vacuously satisfied by treating an absent struct as all-zero/
  // all-`VK_FORMAT_UNDEFINED`). `dEQP-VK.pipeline.*.misc.no_rendering`
  // exercises exactly this shape: a real pipeline bound via
  // `vkCmdBeginRendering` with `colorAttachmentCount = 0` and no render
  // pass, built with neither chained.
  static constexpr VkPipelineRenderingCreateInfo NoAttachmentsRendering = {
      VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
      nullptr,
      0,
      0,
      nullptr,
      VK_FORMAT_UNDEFINED,
      VK_FORMAT_UNDEFINED,
  };
  const VkPipelineRenderingCreateInfo *Rendering =
      findRenderingCreateInfo(CreateInfo.pNext);
  if (!Rendering)
    Rendering = &NoAttachmentsRendering;
  for (uint32_t I = 0; I != Rendering->colorAttachmentCount; ++I) {
    // (roadmap L379(c)) `VK_FORMAT_UNDEFINED` is a legal, spec-defined way
    // to leave a `pColorAttachmentFormats` slot unused (e.g. CTS's own
    // multisample resolve-mode tests fix every `VkPipelineRenderingCreateInfo`
    // to a 4-wide array and only fill in as many real formats as there are
    // color attachments, leaving the rest `VK_FORMAT_UNDEFINED`) -- mirrors
    // the classic-render-pass loop's own `VK_ATTACHMENT_UNUSED` handling
    // above. Treat it the same way: push a placeholder `Unknown` format
    // (never consulted for an unused slot downstream) instead of rejecting
    // the whole pipeline as naming an unsupported format.
    if (Rendering->pColorAttachmentFormats[I] == VK_FORMAT_UNDEFINED) {
      Targets.Colors.push_back(feme::cpu::ResourceFormat::Unknown);
      continue;
    }
    std::optional<feme::cpu::ResourceFormat> Format =
        mapVkFormat(Rendering->pColorAttachmentFormats[I]);
    if (!Format || !isSupportedColorAttachmentFormat(*Format))
      return createStringError(inconvertibleErrorCode(),
                               "color attachment %u names a format this "
                               "driver cannot render into",
                               I);
    Targets.Colors.push_back(*Format);
  }
  VkFormat DepthStencilFormat =
      Rendering->depthAttachmentFormat != VK_FORMAT_UNDEFINED
          ? Rendering->depthAttachmentFormat
          : Rendering->stencilAttachmentFormat;
  if (DepthStencilFormat != VK_FORMAT_UNDEFINED) {
    std::optional<feme::cpu::ResourceFormat> Format =
        mapVkFormat(DepthStencilFormat);
    if (!Format || (!isSupportedDepthAttachmentFormat(*Format) &&
                    !isSupportedStencilAttachmentFormat(*Format)))
      return createStringError(inconvertibleErrorCode(),
                               "the depth/stencil attachment names a format "
                               "this driver cannot render into");
    Targets.DepthStencil = *Format;
  }
  // (roadmap L356) `depthAttachmentFormat`/`stencilAttachmentFormat` are
  // independently `VK_FORMAT_UNDEFINED` -- `Targets.DepthStencil` above
  // conflates them for the sample-count derivation below, but
  // `DepthFormat`/`StencilFormat` must stay accurate per-aspect so a
  // pipeline that declares only one of the two (e.g. a stencil-only
  // declaration against a combined `D24_UNORM_S8_UINT` format, which
  // *does* support a depth aspect) isn't mistaken for also declaring the
  // other.
  if (Rendering->depthAttachmentFormat != VK_FORMAT_UNDEFINED) {
    std::optional<feme::cpu::ResourceFormat> Format =
        mapVkFormat(Rendering->depthAttachmentFormat);
    if (!Format || !isSupportedDepthAttachmentFormat(*Format))
      return createStringError(inconvertibleErrorCode(),
                               "the depth attachment names a format this "
                               "driver cannot render into");
    Targets.DepthFormat = *Format;
  }
  if (Rendering->stencilAttachmentFormat != VK_FORMAT_UNDEFINED) {
    std::optional<feme::cpu::ResourceFormat> Format =
        mapVkFormat(Rendering->stencilAttachmentFormat);
    if (!Format || !isSupportedStencilAttachmentFormat(*Format))
      return createStringError(inconvertibleErrorCode(),
                               "the stencil attachment names a format this "
                               "driver cannot render into");
    Targets.StencilFormat = *Format;
  }
  // Unlike a `VkRenderPass`'s `VkAttachmentDescription::samples` above,
  // `VkPipelineRenderingCreateInfo` carries no sample-count field of its
  // own -- dynamic rendering only ever learns the real render target's
  // sample count at `vkCmdBeginRendering` time (`CommandBuffer.cpp`'s own
  // "the render target's sample count disagrees with the bound pipeline's"
  // check already validates that). The pipeline's own declared
  // `rasterizationSamples` is the only sample count this creation-time
  // code can know for a dynamic-rendering pipeline, so trust it here
  // rather than leaving `Targets.SampleCount` at its single-sample default
  // -- otherwise the check just below would reject every genuinely
  // multisampled dynamic-rendering pipeline as "disagreeing" with a
  // sample count dynamic rendering never actually specified.
  if (CreateInfo.pMultisampleState &&
      !isRasterizationStaticallyDiscarded(CreateInfo))
    Targets.SampleCount = static_cast<uint32_t>(
        CreateInfo.pMultisampleState->rasterizationSamples);
  return Targets;
}

//===----------------------------------------------------------------------===//
// Pipeline creation
//===----------------------------------------------------------------------===//

Error translateVertexInput(const VkPipelineVertexInputStateCreateInfo *Info,
                           const VkPhysicalDeviceLimits &Limits,
                           GraphicsPipelineState &Out) {
  if (!Info)
    return Error::success();
  if (Info->vertexBindingDescriptionCount > Limits.maxVertexInputBindings ||
      Info->vertexAttributeDescriptionCount > Limits.maxVertexInputAttributes)
    return createStringError(inconvertibleErrorCode(),
                             "vertex input exceeds maxVertexInputBindings/"
                             "maxVertexInputAttributes");
  for (uint32_t I = 0; I != Info->vertexBindingDescriptionCount; ++I) {
    const VkVertexInputBindingDescription &Src =
        Info->pVertexBindingDescriptions[I];
    if (Src.inputRate != VK_VERTEX_INPUT_RATE_VERTEX &&
        Src.inputRate != VK_VERTEX_INPUT_RATE_INSTANCE)
      return createStringError(inconvertibleErrorCode(),
                               "unknown VkVertexInputRate");
    if (Src.stride > Limits.maxVertexInputBindingStride)
      return createStringError(inconvertibleErrorCode(),
                               "vertex binding stride exceeds "
                               "maxVertexInputBindingStride");
    Out.VertexBindings.push_back(
        VertexInputBinding{Src.binding, Src.stride,
                           Src.inputRate == VK_VERTEX_INPUT_RATE_INSTANCE});
  }
  for (uint32_t I = 0; I != Info->vertexAttributeDescriptionCount; ++I) {
    const VkVertexInputAttributeDescription &Src =
        Info->pVertexAttributeDescriptions[I];
    if (Src.offset > Limits.maxVertexInputAttributeOffset)
      return createStringError(inconvertibleErrorCode(),
                               "vertex attribute offset exceeds "
                               "maxVertexInputAttributeOffset");
    std::optional<feme::cpu::ResourceFormat> Format = mapVkFormat(Src.format);
    if (!Format || !isSupportedVertexAttributeFormat(*Format))
      return createStringError(inconvertibleErrorCode(),
                               "vertex attribute at location %u names a "
                               "format the vertex fetch cannot decode",
                               Src.location);
    bool HasBinding = false;
    for (const VertexInputBinding &Binding : Out.VertexBindings)
      HasBinding |= Binding.Binding == Src.binding;
    if (!HasBinding)
      return createStringError(inconvertibleErrorCode(),
                               "vertex attribute at location %u names "
                               "binding %u, which the pipeline does not "
                               "declare",
                               Src.location, Src.binding);
    Out.VertexAttributes.push_back(
        VertexInputAttribute{Src.location, Src.binding, Src.offset, *Format});
  }
  // (roadmap F6) `VkPipelineVertexInputDivisorStateCreateInfo`, chained from
  // `pNext`: overrides a per-instance binding's default divisor of 1 with
  // an explicit per-binding value. This is not a new fetch mechanism --
  // the executor's existing per-instance fetch (Executor.cpp) already
  // reads by instance index; a divisor only changes which instance index a
  // fetch of a given instance maps to, and `0`
  // (`vertexAttributeInstanceRateZeroDivisor`) is simply the case where
  // every instance maps to the same one, `firstInstance`.
  for (const VkBaseInStructure *Next =
           reinterpret_cast<const VkBaseInStructure *>(Info->pNext);
       Next; Next = Next->pNext) {
    if (Next->sType !=
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO)
      continue;
    const auto *DivisorState =
        reinterpret_cast<const VkPipelineVertexInputDivisorStateCreateInfo *>(
            Next);
    for (uint32_t I = 0; I != DivisorState->vertexBindingDivisorCount; ++I) {
      const VkVertexInputBindingDivisorDescription &Src =
          DivisorState->pVertexBindingDivisors[I];
      if (Src.divisor > MaxVertexAttribDivisor)
        return createStringError(inconvertibleErrorCode(),
                                 "vertex binding %u's divisor exceeds "
                                 "maxVertexAttribDivisor",
                                 Src.binding);
      VertexInputBinding *Binding = nullptr;
      for (VertexInputBinding &B : Out.VertexBindings)
        if (B.Binding == Src.binding)
          Binding = &B;
      if (!Binding)
        return createStringError(inconvertibleErrorCode(),
                                 "VkVertexInputBindingDivisorDescription "
                                 "names binding %u, which the pipeline does "
                                 "not declare",
                                 Src.binding);
      if (!Binding->PerInstance)
        return createStringError(inconvertibleErrorCode(),
                                 "a vertex binding divisor only applies to "
                                 "a VK_VERTEX_INPUT_RATE_INSTANCE binding");
      Binding->Divisor = Src.divisor;
    }
  }
  return Error::success();
}

Error translateRasterState(const VkPipelineRasterizationStateCreateInfo *Info,
                           GraphicsPipelineState &Out) {
  if (!Info)
    return createStringError(inconvertibleErrorCode(),
                             "a graphics pipeline needs rasterization state");
  // (roadmap H35/H74) `rasterizerDiscardEnable` needs no feature bit (core
  // 1.0 functionality); `Executor.cpp`'s shared `RasterizePrimitives` entry
  // point consults `RasterState::DiscardEnable` to skip rasterization and
  // everything downstream of it while still running every pre-
  // rasterization stage in full -- see that field's own comment.
  if ((Out.DynamicStates & DynamicStateRasterizerDiscardEnable) == 0)
    Out.Raster.DiscardEnable = Info->rasterizerDiscardEnable != VK_FALSE;
  // (roadmap H7d) `depthClamp`: a pipeline may declare `depthClampEnable`
  // regardless of whether this ICD's own `depthClamp` feature bit is
  // `VK_TRUE` (see PhysicalDeviceInfo.cpp) -- consistent with this
  // project's long-standing precedent of never gating an optional
  // feature's *translation* on whether the app actually enabled the
  // corresponding `VkPhysicalDeviceFeatures` bit. See `clipTriangle`'s and
  // `projectVertex`'s own comments in Executor.cpp for the implementation.
  Out.Raster.DepthClampEnable = Info->depthClampEnable != VK_FALSE;
  // (roadmap H7d) `depthBiasClamp`: `depthBiasEnable` itself needs no
  // feature bit (core-1.0 functionality); only a nonzero `depthBiasClamp`
  // is gated by the `depthBiasClamp` feature, and this ICD accepts that
  // unconditionally too, for the same reason as `DepthClampEnable` above.
  if ((Out.DynamicStates & DynamicStateDepthBiasEnable) == 0)
    Out.Raster.DepthBiasEnable = Info->depthBiasEnable != VK_FALSE;
  // (roadmap ENV6(b)) This used to also require `Info->depthBiasEnable`
  // itself before reading the constant/clamp/slope factors below, which
  // is wrong whenever `VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE` makes the
  // *enable* flag dynamic while these factors stay static
  // (`dEQP-VK.pipeline.*.extended_dynamic_state.*.depth_bias_enable`'s own
  // shape: a pipeline created with `depthBiasEnable = VK_FALSE` whose
  // factors are nonetheless real, meant to take effect once
  // `vkCmdSetDepthBiasEnable(true)` dynamically enables them). Gating this
  // read on the pipeline's own static (and, in that shape, irrelevant)
  // `depthBiasEnable` value silently left every such pipeline's factors at
  // their zero default, so a later dynamic enable rasterized with no bias
  // at all. These fields are otherwise unused whenever bias ends up
  // disabled (enable resolves to `false` one way or another), so reading
  // them unconditionally here is always safe -- only an actually-dynamic
  // `VK_DYNAMIC_STATE_DEPTH_BIAS` itself (resolved at draw time in
  // `buildExecutorPipeline`) still needs to override them.
  if ((Out.DynamicStates & DynamicStateDepthBias) == 0) {
    Out.Raster.DepthBiasConstantFactor = Info->depthBiasConstantFactor;
    Out.Raster.DepthBiasClamp = Info->depthBiasClamp;
    Out.Raster.DepthBiasSlopeFactor = Info->depthBiasSlopeFactor;
  }
  // (roadmap H7c) `fillModeNonSolid`: `VK_POLYGON_MODE_LINE`/`_POINT`
  // rasterize a triangle-class primitive's own edges/vertices instead of
  // its filled interior -- see `PolygonMode`'s own comment
  // (feme/include/feme/Graphics/Pipeline.h) and the executor's
  // `RasterizePrimitives`. `VK_POLYGON_MODE_FILL_RECTANGLE_NV` is the only
  // real `VkPolygonMode` value this rejects (`mapPolygonMode` above).
  std::optional<PolygonMode> Polygon = mapPolygonMode(Info->polygonMode);
  if (!Polygon)
    return createStringError(inconvertibleErrorCode(),
                             "unrecognized VkPolygonMode value %u",
                             unsigned(Info->polygonMode));
  Out.Raster.Polygon = *Polygon;
  std::optional<CullMode> Cull = mapCullMode(Info->cullMode);
  if (!Cull)
    return createStringError(inconvertibleErrorCode(),
                             "unrecognized VkCullModeFlags value %u",
                             unsigned(Info->cullMode));
  Out.Raster.Cull = *Cull;
  Out.Raster.Front = Info->frontFace == VK_FRONT_FACE_CLOCKWISE
                         ? FrontFace::Clockwise
                         : FrontFace::CounterClockwise;
  // (roadmap F5) `VK_DYNAMIC_STATE_LINE_WIDTH` is core 1.0, so a pipeline
  // may declare `lineWidth` dynamic with no `VK_KHR_line_rasterization`
  // involvement at all; when it does, `Info->lineWidth` itself is
  // unspecified and must not be read (the same rule every other
  // statically-ignored field in this function already follows).
  if ((Out.DynamicStates & DynamicStateLineWidth) == 0)
    Out.Raster.LineWidth = Info->lineWidth;
  // (roadmap F5) `VkPipelineRasterizationLineStateCreateInfoKHR`, chained
  // from `pNext`: absent entirely, this pipeline keeps `RasterState`'s own
  // default (`Rectangular`, unstippled), exactly matching the spec's
  // documented behavior for `VK_LINE_RASTERIZATION_MODE_DEFAULT_KHR` with
  // stippling disabled.
  //
  // (roadmap H21b) `VkPipelineRasterizationStateStreamCreateInfoEXT`
  // (`VK_EXT_transform_feedback`) is recognized in the same chain: absent
  // entirely, `RasterState::RasterizationStream` keeps its own default (0,
  // stream 0 -- the only stream that exists outside a geometry shader).
  // Both structs may appear in the same `pNext` chain, so this loop no
  // longer stops at the first match the way it did when only one struct
  // type was recognized here.
  for (const VkBaseInStructure *Next =
           reinterpret_cast<const VkBaseInStructure *>(Info->pNext);
       Next; Next = Next->pNext) {
    if (Next->sType ==
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_STREAM_CREATE_INFO_EXT) {
      const auto *StreamState = reinterpret_cast<
          const VkPipelineRasterizationStateStreamCreateInfoEXT *>(Next);
      Out.Raster.RasterizationStream = StreamState->rasterizationStream;
      continue;
    }
    if (Next->sType !=
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO_KHR)
      continue;
    const auto *LineState =
        reinterpret_cast<const VkPipelineRasterizationLineStateCreateInfoKHR *>(
            Next);
    std::optional<LineRasterizationMode> LineMode =
        mapLineRasterizationMode(LineState->lineRasterizationMode);
    if (!LineMode)
      return createStringError(inconvertibleErrorCode(),
                               "unrecognized VkLineRasterizationModeKHR "
                               "value %u",
                               unsigned(LineState->lineRasterizationMode));
    Out.Raster.LineMode = *LineMode;
    Out.Raster.StippledLineEnable = LineState->stippledLineEnable;
    if (LineState->stippledLineEnable) {
      if (LineState->lineStippleFactor < 1 ||
          LineState->lineStippleFactor > 256)
        return createStringError(inconvertibleErrorCode(),
                                 "lineStippleFactor must be in [1, 256]");
      // `vkCmdSetLineStippleKHR`'s dynamic payload replaces both fields
      // together (`VK_DYNAMIC_STATE_LINE_STIPPLE_KHR`), so the static
      // ones are only meaningful when that state stays static, exactly
      // like `lineWidth` above.
      if ((Out.DynamicStates & DynamicStateLineStipple) == 0) {
        Out.Raster.StippleFactor = LineState->lineStippleFactor;
        Out.Raster.StipplePattern = LineState->lineStipplePattern;
      }
    }
  }
  return Error::success();
}

Error translateDepthStencilState(
    const VkPipelineDepthStencilStateCreateInfo *Info,
    const PipelineRenderTargets &Targets, GraphicsPipelineState &Out) {
  // (roadmap C4c) Whether depth/stencil test/write/op is dynamic: per
  // `VK_EXT_extended_dynamic_state`, a pipeline declaring one of these
  // dynamic must ignore the corresponding static field entirely (its value
  // is unspecified/irrelevant), not merely treat it as an initial value --
  // so neither its boolean fields nor `depthCompareOp`/the stencil op
  // fields may gate whether this function accepts or rejects the
  // pipeline. (roadmap H7d) `DepthBoundsTestEnable` gets the same
  // treatment for the same reason: `VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_
  // ENABLE`'s own resolved value always comes from `DynamicGraphicsState::
  // DepthBoundsTestEnable` instead.
  bool TestDynamic = (Out.DynamicStates & DynamicStateDepthTestEnable) != 0;
  bool WriteDynamic = (Out.DynamicStates & DynamicStateDepthWriteEnable) != 0;
  bool CompareDynamic = (Out.DynamicStates & DynamicStateDepthCompareOp) != 0;
  bool BoundsDynamic =
      (Out.DynamicStates & DynamicStateDepthBoundsTestEnable) != 0;
  bool StencilTestDynamic =
      (Out.DynamicStates & DynamicStateStencilTestEnable) != 0;
  bool StencilOpDynamic = (Out.DynamicStates & DynamicStateStencilOp) != 0;

  bool NeedsDepth = TestDynamic || WriteDynamic || BoundsDynamic;
  bool NeedsStencil = StencilTestDynamic;
  // (roadmap L382) `pDepthStencilState` is entirely unused -- and may be
  // any value, including a garbage/unreadable pointer -- whenever
  // rasterization is statically disabled: see
  // `isRasterizationStaticallyDiscarded`'s own comment. This must be
  // checked (and `Info` left untouched) before the `!Info` branch just
  // below, which only handles a genuinely null `Info`, not a non-null one
  // this ICD must still not dereference.
  if ((Out.DynamicStates & DynamicStateRasterizerDiscardEnable) == 0 &&
      Out.Raster.DiscardEnable)
    return Error::success();
  if (!Info) {
    // (roadmap H29j) Per the Vulkan spec ("If there is no depth attachment
    // then the depth test is skipped."/analogous stencil text), enabling
    // depth/stencil test (whether statically or, as here, only via a
    // dynamic state) against a render target lacking the corresponding
    // attachment is *not* a pipeline-creation-time error -- the test is
    // simply a no-op at draw time. There is nothing to resolve here (the
    // dynamic bits' actual values come from `DynamicGraphicsState` at draw
    // time, not from this function), so just accept the pipeline.
    return Error::success();
  }

  bool HasDepthAttachment = Targets.DepthFormat.has_value();
  NeedsDepth = NeedsDepth || Info->depthTestEnable || Info->depthWriteEnable ||
               Info->depthBoundsTestEnable;
  // (roadmap H29j) As above: a *statically* enabled depth test/write/
  // bounds-test against a render target with no (supported) depth
  // attachment is likewise just a no-op, not a rejection -- force it off
  // here instead of erroring, so the rest of this function (and the
  // draw-time state resolved from it) behaves as if depth were disabled.
  if (NeedsDepth && !HasDepthAttachment)
    NeedsDepth = false;
  if (NeedsDepth) {
    Out.Depth.TestEnable = Info->depthTestEnable != VK_FALSE;
    Out.Depth.WriteEnable = Info->depthWriteEnable != VK_FALSE;
    if (CompareDynamic) {
      // Ignored per the comment above; the resolved value always comes
      // from `DynamicGraphicsState::DepthCompare` instead.
      Out.Depth.Compare = CompareOp::Always;
    } else {
      std::optional<CompareOp> Compare = mapCompareOp(Info->depthCompareOp);
      if (!Compare)
        return createStringError(inconvertibleErrorCode(),
                                 "unrecognized depth compare operation");
      Out.Depth.Compare = *Compare;
    }
    // (roadmap H7d) `depthBounds`: like `depthClampEnable`/`depthBias
    // Enable` (`translateRasterState`), accepted regardless of whether
    // this ICD's own `depthBounds` feature bit is `VK_TRUE`
    // (PhysicalDeviceInfo.cpp). `BoundsDynamic` (the enable bit,
    // `VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE`) and `BoundsRangeDynamic`
    // (the `min`/`maxDepthBounds` values, `VK_DYNAMIC_STATE_DEPTH_BOUNDS`)
    // are independently-dynamic states, exactly like `StencilOpDynamic`
    // and the stencil reference/compare/write masks below.
    bool BoundsRangeDynamic =
        (Out.DynamicStates & DynamicStateDepthBounds) != 0;
    if (BoundsDynamic) {
      // Ignored per the comment above; resolved from
      // `DynamicGraphicsState::DepthBoundsTestEnable` instead (see
      // `buildExecutorPipeline`'s `ResolvedDepth`).
      Out.Depth.BoundsTestEnable = false;
    } else {
      Out.Depth.BoundsTestEnable = Info->depthBoundsTestEnable != VK_FALSE;
    }
    if (!BoundsRangeDynamic) {
      Out.Depth.MinDepthBounds = Info->minDepthBounds;
      Out.Depth.MaxDepthBounds = Info->maxDepthBounds;
    }
  }

  NeedsStencil = NeedsStencil || Info->stencilTestEnable;
  if (!NeedsStencil)
    return Error::success();
  // (roadmap H29j) As with depth above: statically enabling stencil test
  // against a render target with no (supported) stencil attachment is a
  // no-op, not a pipeline-creation error -- leave `Out.Stencil` disabled
  // (its zero-initialized default) instead of rejecting the pipeline.
  if (!Targets.StencilFormat)
    return Error::success();
  Out.Stencil.TestEnable = Info->stencilTestEnable != VK_FALSE;
  if (StencilOpDynamic) {
    // `Info->front`/`Info->back`'s op/compare fields are ignored per the
    // comment above; only the reference/compare/write masks (each its own,
    // separately-dynamic state -- `translateDynamicState`'s existing six)
    // still come from here when *they* are static. The op fields
    // themselves always resolve from `DynamicGraphicsState::StencilOps`.
    Out.Stencil.Front.CompareMask =
        static_cast<uint8_t>(Info->front.compareMask);
    Out.Stencil.Front.WriteMask = static_cast<uint8_t>(Info->front.writeMask);
    Out.Stencil.Front.Reference = static_cast<uint8_t>(Info->front.reference);
    Out.Stencil.Back.CompareMask = static_cast<uint8_t>(Info->back.compareMask);
    Out.Stencil.Back.WriteMask = static_cast<uint8_t>(Info->back.writeMask);
    Out.Stencil.Back.Reference = static_cast<uint8_t>(Info->back.reference);
    return Error::success();
  }
  auto translateFace = [](const VkStencilOpState &Src,
                          StencilFaceState &Dst) -> Error {
    std::optional<CompareOp> Compare = mapCompareOp(Src.compareOp);
    std::optional<StencilOp> Fail = mapStencilOp(Src.failOp);
    std::optional<StencilOp> DepthFail = mapStencilOp(Src.depthFailOp);
    std::optional<StencilOp> Pass = mapStencilOp(Src.passOp);
    if (!Compare || !Fail || !DepthFail || !Pass)
      return createStringError(inconvertibleErrorCode(),
                               "unrecognized stencil compare/operation");
    Dst.Compare = *Compare;
    Dst.FailOp = *Fail;
    Dst.DepthFailOp = *DepthFail;
    Dst.PassOp = *Pass;
    Dst.CompareMask = static_cast<uint8_t>(Src.compareMask);
    Dst.WriteMask = static_cast<uint8_t>(Src.writeMask);
    Dst.Reference = static_cast<uint8_t>(Src.reference);
    return Error::success();
  };
  if (Error E = translateFace(Info->front, Out.Stencil.Front))
    return E;
  return translateFace(Info->back, Out.Stencil.Back);
}

/// \p HasFragmentStage is false for a pipeline that legally omitted its
/// fragment stage (roadmap H2j, no longer tied to \p Targets having no
/// color attachments as of roadmap H9a -- a fragment-less pipeline may now
/// legally have color attachments too): per the Vulkan spec, a pipeline
/// with no fragment shader has no fragment output interface, so
/// `pColorBlendState` -- including its own `attachmentCount` -- is
/// entirely ignored rather than validated against `Targets.Colors`, exactly
/// like `Info` being null below.
///
/// (roadmap H9a) Separately, `VUID-VkGraphicsPipelineCreateInfo-renderPass-
/// 07609` only requires `pColorBlendState->attachmentCount` to match
/// `Targets.Colors.size()` when "the subpass uses color attachments" --
/// when it has none at all (a depth-only render target, `Targets.Colors`
/// empty), the whole `attachmentCount` check, along with everything else
/// `pColorBlendState` configures, is simply never consulted, regardless of
/// whether a fragment stage is present. This is `GeometryShaderTestInstance`
/// /`TessellationShaderTestInstance`/`TessellationGeometryShaderTestInstance`
/// 's own shape in `dEQP-VK.query_pool.statistics_query.*`'s own
/// `noColorAttachments` variants: unlike `VertexShaderTestInstance`'s own
/// `vertexOnlyPipe` (which omits the fragment stage entirely), these keep a
/// real fragment stage but still hardcode `ColorBlendState(1,
/// &attachmentState)` unconditionally, even when the render target itself
/// has zero color attachments.
Error translateColorBlendState(const VkPipelineColorBlendStateCreateInfo *Info,
                               const PipelineRenderTargets &Targets,
                               bool HasFragmentStage,
                               GraphicsPipelineState &Out) {
  Out.ColorBlends.assign(Targets.Colors.size(), BlendState{});
  // (roadmap L382) As above (`translateDepthStencilState`'s own comment):
  // `pColorBlendState` is unused, and may be a garbage pointer, whenever
  // rasterization is statically disabled -- checked before touching
  // `Info` at all, alongside (not in place of) the pre-existing
  // `!HasFragmentStage` reason for ignoring it.
  if ((Out.DynamicStates & DynamicStateRasterizerDiscardEnable) == 0 &&
      Out.Raster.DiscardEnable)
    return Error::success();
  if (!Info || !HasFragmentStage || Targets.Colors.empty())
    return Error::success();
  if (Info->attachmentCount != Targets.Colors.size())
    return createStringError(inconvertibleErrorCode(),
                             "the pipeline declares %u color blend state(s) "
                             "but its render target has %zu color "
                             "attachment(s)",
                             Info->attachmentCount, Targets.Colors.size());
  if (Info->logicOpEnable) {
    std::optional<LogicOp> Logic = mapLogicOp(Info->logicOp);
    if (!Logic)
      return createStringError(inconvertibleErrorCode(),
                               "unrecognized logic operation");
    Out.LogicOpEnable = true;
    Out.Logic = *Logic;
  }
  for (uint32_t I = 0; I != Info->attachmentCount; ++I) {
    const VkPipelineColorBlendAttachmentState &Src = Info->pAttachments[I];
    BlendState &Dst = Out.ColorBlends[I];
    Dst.BlendEnable = Src.blendEnable != VK_FALSE;
    Dst.WriteMask = static_cast<uint8_t>(Src.colorWriteMask & 0xF);
    if (!Dst.BlendEnable)
      continue;
    std::optional<BlendFactor> SrcColor =
        mapBlendFactor(Src.srcColorBlendFactor);
    std::optional<BlendFactor> DstColor =
        mapBlendFactor(Src.dstColorBlendFactor);
    std::optional<BlendFactor> SrcAlpha =
        mapBlendFactor(Src.srcAlphaBlendFactor);
    std::optional<BlendFactor> DstAlpha =
        mapBlendFactor(Src.dstAlphaBlendFactor);
    std::optional<BlendOp> ColorOp = mapBlendOp(Src.colorBlendOp);
    std::optional<BlendOp> AlphaOp = mapBlendOp(Src.alphaBlendOp);
    if (!SrcColor || !DstColor || !SrcAlpha || !DstAlpha || !ColorOp ||
        !AlphaOp)
      return createStringError(inconvertibleErrorCode(),
                               "color attachment %u names a blend factor or "
                               "operation that is not implemented",
                               I);
    Dst.SrcColorFactor = *SrcColor;
    Dst.DstColorFactor = *DstColor;
    Dst.SrcAlphaFactor = *SrcAlpha;
    Dst.DstAlphaFactor = *DstAlpha;
    Dst.ColorOp = *ColorOp;
    Dst.AlphaOp = *AlphaOp;
  }
  for (unsigned I = 0; I != 4; ++I)
    Out.BlendConstants[I] = Info->blendConstants[I];
  return Error::success();
}

Error translateViewportState(const VkPipelineViewportStateCreateInfo *Info,
                             const VkPhysicalDeviceLimits &Limits,
                             GraphicsPipelineState &Out) {
  // (roadmap L382) Statically-disabled rasterization makes
  // `pViewportState` entirely unused -- and, per
  // `VUID-VkGraphicsPipelineCreateInfo-rasterizerDiscardEnable-00750`,
  // legally a garbage/unreadable pointer, not just legally null -- so
  // this must be checked (and `Info` left completely untouched) before
  // even the `!Info` branch below, which only ever handled the
  // already-null case.
  if ((Out.DynamicStates & DynamicStateRasterizerDiscardEnable) == 0 &&
      Out.Raster.DiscardEnable)
    return Error::success();
  if (!Info) {
    // (roadmap L218) Per `VUID-VkGraphicsPipelineCreateInfo-
    // rasterizerDiscardEnable-00750`, `pViewportState` may be null
    // entirely -- not just "ignored but still required to point at a
    // structure" -- whenever rasterization is *statically* disabled
    // (handled just above now; this ICD still requires a real viewport
    // state when `VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE` is in play
    // instead, since the static value is unknowable here, matching this
    // function's pre-existing behavior for that case). There is no
    // viewport/scissor state left to translate in the disabled case:
    // `Executor.cpp`'s `RasterState::DiscardEnable` (set from the very
    // `rasterizerDiscardEnable` bit this depends on) already
    // short-circuits every consumer of `Out.Viewports`/`Out.Scissors`
    // before they would ever be read, so leaving both empty here is
    // safe. Found via a real `dEQP-VK.tessellation.tesscoord.*`
    // reproduction (18/18 cases): its shared `GraphicsPipelineBuilder`
    // util builds a tessellation-only, rasterization-disabled pipeline
    // (no fragment stage) with a null `pViewportState` exactly as the
    // spec allows, which this function previously rejected
    // unconditionally.
    return createStringError(inconvertibleErrorCode(),
                             "a graphics pipeline needs viewport state");
  }
  // (roadmap C4c) `VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT`/`_SCISSOR_WITH_
  // COUNT`: per `VK_EXT_extended_dynamic_state`, `Info->viewportCount`/
  // `scissorCount` are ignored (not just an initial value) whenever the
  // matching state is dynamic, so this function must not gate on them --
  // matching the depth/stencil dynamic states' own "ignore the static
  // field entirely" treatment (see `translateDepthStencilState`).
  bool ViewportDynamic = (Out.DynamicStates & DynamicStateViewport) != 0;
  bool ScissorDynamic = (Out.DynamicStates & DynamicStateScissor) != 0;

  auto validateCount = [&](uint32_t Count, const char *Name) -> Error {
    if (Count == 0 || Count > Limits.maxViewports)
      return createStringError(inconvertibleErrorCode(),
                               "%s count %u is out of range for maxViewports "
                               "(%u)",
                               Name, Count, Limits.maxViewports);
    return Error::success();
  };

  if (!ViewportDynamic) {
    if (Error E = validateCount(Info->viewportCount, "viewport"))
      return E;
    if (!Info->pViewports)
      return createStringError(inconvertibleErrorCode(),
                               "static viewport state needs pViewports");
    Out.Viewports.clear();
    Out.Viewports.reserve(Info->viewportCount);
    for (uint32_t I = 0; I != Info->viewportCount; ++I) {
      const VkViewport &Src = Info->pViewports[I];
      if (Src.width > float(Limits.maxViewportDimensions[0]) ||
          Src.height > float(Limits.maxViewportDimensions[1]))
        return createStringError(inconvertibleErrorCode(),
                                 "viewport %u exceeds maxViewportDimensions",
                                 I);
      Out.Viewports.push_back(feme::graphics::ViewportState{
          Src.x, Src.y, Src.width, Src.height, Src.minDepth, Src.maxDepth});
    }
  }
  if (!ScissorDynamic) {
    if (Error E = validateCount(Info->scissorCount, "scissor"))
      return E;
    if (!Info->pScissors)
      return createStringError(inconvertibleErrorCode(),
                               "static scissor state needs pScissors");
    Out.Scissors.clear();
    Out.Scissors.reserve(Info->scissorCount);
    for (uint32_t I = 0; I != Info->scissorCount; ++I) {
      const VkRect2D &Src = Info->pScissors[I];
      Out.Scissors.push_back(feme::graphics::ScissorRect{
          Src.offset.x, Src.offset.y, Src.extent.width, Src.extent.height});
    }
  }
  return Error::success();
}

Error translateDynamicState(const VkPipelineDynamicStateCreateInfo *Info,
                            GraphicsPipelineState &Out) {
  if (!Info)
    return Error::success();
  for (uint32_t I = 0; I != Info->dynamicStateCount; ++I) {
    std::optional<DynamicStateBits> Bit =
        mapDynamicState(Info->pDynamicStates[I]);
    if (!Bit)
      return createStringError(inconvertibleErrorCode(),
                               "dynamic state %u is not implemented",
                               unsigned(Info->pDynamicStates[I]));
    Out.DynamicStates |= *Bit;
  }
  return Error::success();
}

//===----------------------------------------------------------------------===//
// Pipeline cache key
//===----------------------------------------------------------------------===//

/// Appends \p V's raw bytes to \p Out. Only ever called on a scalar
/// (integer, float, or enum) field, never a whole aggregate: an aggregate's
/// inter-member padding is indeterminate for a plain (non-value-initialized)
/// local, and hashing it would make an identical logical pipeline state
/// hash differently run to run.
template <typename T> void appendScalar(std::vector<uint8_t> &Out, T V) {
  const auto *Bytes = reinterpret_cast<const uint8_t *>(&V);
  Out.insert(Out.end(), Bytes, Bytes + sizeof(T));
}

void appendVertexBinding(std::vector<uint8_t> &Out,
                         const VertexInputBinding &B) {
  appendScalar(Out, B.Binding);
  appendScalar(Out, B.Stride);
  appendScalar(Out, B.PerInstance);
  appendScalar(Out, B.Divisor);
}

void appendVertexAttribute(std::vector<uint8_t> &Out,
                           const VertexInputAttribute &A) {
  appendScalar(Out, A.Location);
  appendScalar(Out, A.Binding);
  appendScalar(Out, A.Offset);
  appendScalar(Out, A.Format);
}

void appendStencilFace(std::vector<uint8_t> &Out,
                       const feme::graphics::StencilFaceState &F) {
  appendScalar(Out, F.Compare);
  appendScalar(Out, F.FailOp);
  appendScalar(Out, F.DepthFailOp);
  appendScalar(Out, F.PassOp);
  appendScalar(Out, F.CompareMask);
  appendScalar(Out, F.WriteMask);
  appendScalar(Out, F.Reference);
}

void appendBlendState(std::vector<uint8_t> &Out,
                      const feme::graphics::BlendState &B) {
  appendScalar(Out, B.BlendEnable);
  appendScalar(Out, B.SrcColorFactor);
  appendScalar(Out, B.DstColorFactor);
  appendScalar(Out, B.ColorOp);
  appendScalar(Out, B.SrcAlphaFactor);
  appendScalar(Out, B.DstAlphaFactor);
  appendScalar(Out, B.AlphaOp);
  appendScalar(Out, B.WriteMask);
}

void appendAttachmentFormat(std::vector<uint8_t> &Out,
                            const AttachmentFormat &A) {
  appendScalar(Out, A.Format);
  appendScalar(Out, A.Width);
  appendScalar(Out, A.Height);
}

/// Serializes every piece of \p State a draw through the resulting pipeline
/// could observe, field by field, for `computeGraphicsPipelineCacheKey`
/// (PipelineCache.h): a cache hit must be identical in all of it, not only
/// in the two stages' SPIR-V, since a key covering less than the whole
/// normalized pipeline description is worse than none (see this file's
/// header comment and "Pipeline Cache" in feme/docs/FeMeVulkanDesign.md).
std::vector<uint8_t>
serializeFixedFunctionState(const GraphicsPipelineState &State) {
  std::vector<uint8_t> Out;
  appendScalar(Out, State.Topology);
  appendScalar(Out, State.PrimitiveRestartEnable);
  appendScalar(Out, State.SampleCount);
  appendScalar(Out, State.SampleShadingEnable);
  appendScalar(Out, State.AlphaToOneEnable);
  appendScalar(Out, State.AlphaToCoverageEnable);
  appendScalar(Out, State.DynamicStates);
  appendScalar(Out, State.LogicOpEnable);
  appendScalar(Out, State.Logic);
  for (float C : State.BlendConstants)
    appendScalar(Out, C);
  appendScalar(Out, State.Raster.Cull);
  appendScalar(Out, State.Raster.Front);
  appendScalar(Out, State.Depth.TestEnable);
  appendScalar(Out, State.Depth.WriteEnable);
  appendScalar(Out, State.Depth.Compare);
  appendScalar(Out, State.Stencil.TestEnable);
  appendStencilFace(Out, State.Stencil.Front);
  appendStencilFace(Out, State.Stencil.Back);
  appendScalar(Out, State.Viewports.size());
  for (const feme::graphics::ViewportState &Viewport : State.Viewports) {
    appendScalar(Out, Viewport.X);
    appendScalar(Out, Viewport.Y);
    appendScalar(Out, Viewport.Width);
    appendScalar(Out, Viewport.Height);
    appendScalar(Out, Viewport.MinDepth);
    appendScalar(Out, Viewport.MaxDepth);
  }
  appendScalar(Out, State.Scissors.size());
  for (const feme::graphics::ScissorRect &Scissor : State.Scissors) {
    appendScalar(Out, Scissor.X);
    appendScalar(Out, Scissor.Y);
    appendScalar(Out, Scissor.Width);
    appendScalar(Out, Scissor.Height);
  }
  appendScalar(Out, State.VertexBindings.size());
  for (const VertexInputBinding &B : State.VertexBindings)
    appendVertexBinding(Out, B);
  appendScalar(Out, State.VertexAttributes.size());
  for (const VertexInputAttribute &A : State.VertexAttributes)
    appendVertexAttribute(Out, A);
  appendScalar(Out, State.ColorBlends.size());
  for (const feme::graphics::BlendState &B : State.ColorBlends)
    appendBlendState(Out, B);
  appendScalar(Out, State.Attachments.size());
  for (const AttachmentFormat &A : State.Attachments)
    appendAttachmentFormat(Out, A);
  // (roadmap H4b) Only meaningful for a tessellation-enabled pipeline, but
  // cheap to always fold in: a non-tessellating pipeline's
  // `InputControlPointCount` is always the same default value.
  appendScalar(Out, State.Tessellation.InputControlPointCount);
  return Out;
}

/// Translates every piece of `VkGraphicsPipelineCreateInfo` fixed-function
/// state into \p Result (everything but the compiled stages themselves,
/// `Result.Artifact`), and resolves which stage is which: none of it reads
/// the compiled stages, so it runs -- and a pipeline-cache key can be
/// computed from its result -- before paying for stage compilation.
///
/// \p PrecomputedRenderTargets (roadmap L381), when non-null, is used in
/// place of resolving \p CreateInfo.renderPass via `getRenderTargets`
/// below -- see `compileGraphicsPipeline`'s own parameter of the same name
/// for why.
Error translateFixedFunctionState(
    const VkGraphicsPipelineCreateInfo &CreateInfo,
    const PhysicalDeviceInfo &DeviceInfo, GraphicsPipelineState &Result,
    const VkPipelineShaderStageCreateInfo *&VertexInfo,
    const VkPipelineShaderStageCreateInfo *&FragmentInfo,
    const VkPipelineShaderStageCreateInfo *&TessControlInfo,
    const VkPipelineShaderStageCreateInfo *&TessEvalInfo,
    const VkPipelineShaderStageCreateInfo *&GeometryInfo,
    const VkPipelineShaderStageCreateInfo *&MeshInfo,
    const VkPipelineShaderStageCreateInfo *&TaskInfo,
    const PipelineRenderTargets *PrecomputedRenderTargets) {
  VertexInfo = nullptr;
  FragmentInfo = nullptr;
  TessControlInfo = nullptr;
  TessEvalInfo = nullptr;
  GeometryInfo = nullptr;
  MeshInfo = nullptr;
  TaskInfo = nullptr;
  for (uint32_t I = 0; I != CreateInfo.stageCount; ++I) {
    const VkPipelineShaderStageCreateInfo &Stage = CreateInfo.pStages[I];
    switch (Stage.stage) {
    case VK_SHADER_STAGE_VERTEX_BIT:
      VertexInfo = &Stage;
      break;
    case VK_SHADER_STAGE_FRAGMENT_BIT:
      FragmentInfo = &Stage;
      break;
    case VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT:
      TessControlInfo = &Stage;
      break;
    case VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT:
      TessEvalInfo = &Stage;
      break;
    case VK_SHADER_STAGE_GEOMETRY_BIT:
      // (roadmap H5e) `compileAndValidateStages` compiles this module
      // once, tagged `feme::ShaderStage::Geometry`, and merges its
      // reflected `feme::graphics::GeometryState` into `Result.Geometry`,
      // exactly the way the two tessellation stages above merge theirs
      // into `Result.Tessellation`.
      GeometryInfo = &Stage;
      break;
    case VK_SHADER_STAGE_MESH_BIT_EXT:
      // (roadmap H6f) `compileAndValidateStages` compiles this module
      // once, tagged `feme::ShaderStage::Mesh`, and merges its reflected
      // `feme::graphics::MeshState` into `Result.Mesh`, mirroring how the
      // geometry stage's own reflection is merged into `Result.Geometry`
      // above.
      MeshInfo = &Stage;
      break;
    case VK_SHADER_STAGE_TASK_BIT_EXT:
      // (roadmap H6f) Compiled tagged `feme::ShaderStage::Amplification`;
      // only legal alongside a mesh stage (checked below).
      TaskInfo = &Stage;
      break;
    default:
      return createStringError(inconvertibleErrorCode(),
                               "only the vertex, fragment, tessellation, "
                               "geometry, mesh and task stages are "
                               "implemented (V6/H4b/H5e/H6f)");
    }
  }
  // (roadmap H6f) A mesh pipeline has no vertex stage at all -- mesh and
  // vertex input are mutually exclusive ways to originate a pipeline's
  // vertices (`VUID-VkGraphicsPipelineCreateInfo-stage-02096`/neighbors).
  if (MeshInfo && VertexInfo)
    return createStringError(
        inconvertibleErrorCode(),
        "a graphics pipeline may not declare both a mesh stage and a "
        "vertex stage");
  if (!VertexInfo && !MeshInfo)
    return createStringError(
        inconvertibleErrorCode(),
        "a graphics pipeline needs a vertex stage or a mesh stage");
  // (roadmap H6f) A mesh pipeline has no input-assembly stage for
  // tessellation/geometry to attach to either -- both are entirely
  // vertex-pipeline concepts.
  if (MeshInfo && (TessControlInfo || TessEvalInfo || GeometryInfo))
    return createStringError(
        inconvertibleErrorCode(),
        "a mesh pipeline may not declare tessellation or geometry stages");
  // (roadmap H6f) The task stage only ever drives a mesh stage's dispatch
  // (`EmitMeshTasksEXT`); it is meaningless without one.
  if (TaskInfo && !MeshInfo)
    return createStringError(
        inconvertibleErrorCode(),
        "a graphics pipeline may not declare a task stage without a mesh "
        "stage");
  // (roadmap H4b) The two tessellation stages are only ever legal together:
  // a hull shader with no domain shader (or vice versa) has no tessellator
  // state to run with (`VUID-VkGraphicsPipelineCreateInfo-pStages-00736`/
  // neighbors).
  if ((TessControlInfo != nullptr) != (TessEvalInfo != nullptr))
    return createStringError(
        inconvertibleErrorCode(),
        "a graphics pipeline naming a tessellation-control stage needs a "
        "tessellation-evaluation stage too, and vice versa");

  // (roadmap F10) `VK_EXT_pipeline_robustness`: each stage's own
  // `VkPipelineRobustnessCreateInfo` (falling back to the pipeline-level
  // one, see `PipelineRobustness`'s own comment) is resolved and validated
  // independently, since the extension's own spec text scopes it "to all
  // accesses emanating from the shader code of this shader stage". A
  // fragment-less pipeline (below) has no fragment-stage `pNext` to
  // resolve, so `Result.FragmentRobustness` is left at its default. A mesh
  // pipeline (roadmap H6f) has no vertex stage either, so
  // `Result.VertexRobustness` is likewise left at its default in that
  // case.
  if (VertexInfo) {
    Expected<PipelineRobustness> VertexRobustness =
        resolvePipelineRobustness(CreateInfo.pNext, VertexInfo->pNext);
    if (!VertexRobustness)
      return VertexRobustness.takeError();
    Result.VertexRobustness = *VertexRobustness;
  }
  if (FragmentInfo) {
    Expected<PipelineRobustness> FragmentRobustness =
        resolvePipelineRobustness(CreateInfo.pNext, FragmentInfo->pNext);
    if (!FragmentRobustness)
      return FragmentRobustness.takeError();
    Result.FragmentRobustness = *FragmentRobustness;
  }

  Expected<PipelineRenderTargets> Targets =
      PrecomputedRenderTargets ? Expected<PipelineRenderTargets>(*PrecomputedRenderTargets)
                               : getRenderTargets(CreateInfo);
  if (!Targets)
    return Targets.takeError();
  // (roadmap L4xx) A subpass with no real color/depth-stencil attachment
  // at all has no attachment sample count of its own to disagree with --
  // `getRenderTargets` already trusts the pipeline's own
  // `rasterizationSamples` for this shape (see its own H7n/H7s comments),
  // but only when *that* call's own `CreateInfo` happened to carry a
  // `pMultisampleState`. A `VK_EXT_graphics_pipeline_library` linked
  // pipeline's `PrecomputedRenderTargets` was captured from whichever
  // library part first supplied the render pass -- for
  // `dEQP-VK.pipeline.fast_linked_library.multisample.mixed_count.*`'s own
  // no-attachment subpass, that is the pre-rasterization-shader-state
  // library, which never carries multisample state at all (it isn't part
  // of that library's own state per the spec's "Dividing A Monolithic
  // Pipeline" table) -- so `PrecomputedRenderTargets->SampleCount` is left
  // at its single-sample default, stale relative to this (final, fully
  // merged) call's own real `CreateInfo.pMultisampleState`. Re-resolve the
  // trust here, against *this* call's own `CreateInfo`, rather than only
  // inside `getRenderTargets`'s single-call view, so a linked pipeline's
  // genuinely multisampled no-attachment subpass isn't rejected as
  // "disagreeing" with a sample count no attachment of its ever actually
  // specified.
  bool HasRealColorAttachment =
      llvm::any_of(Targets->Colors, [](feme::cpu::ResourceFormat F) {
        return F != feme::cpu::ResourceFormat::Unknown;
      });
  if (!HasRealColorAttachment && !Targets->DepthStencil &&
      CreateInfo.pMultisampleState &&
      !isRasterizationStaticallyDiscarded(CreateInfo))
    Targets->SampleCount =
        static_cast<uint32_t>(CreateInfo.pMultisampleState->rasterizationSamples);
  // A depth-only render target -- no color attachments at all -- is legal
  // Vulkan (`dEQP-VK.multiview.depth_without_fragment_shader`'s own shape,
  // roadmap H2b); nothing below this point assumes a nonempty `Colors`.
  if (Targets->Colors.size() > DeviceInfo.Properties.limits.maxColorAttachments)
    return createStringError(inconvertibleErrorCode(),
                             "the render target exceeds maxColorAttachments");
  // (roadmap H2j, loosened by H9a) A fragment shader is always optional,
  // regardless of how many color attachments the render target has: per
  // the spec's own "Valid Combinations of Stages for Graphics Pipelines"
  // text, "If a fragment shader is omitted, fragment color outputs have
  // undefined values" -- there is no VUID conditioning that on an empty
  // attachment list. This was originally rejected outright
  // (`VK_ERROR_INITIALIZATION_FAILED`), which was stricter than the spec
  // allows and broke every otherwise-valid `vertexOnlyPipe`-shaped
  // pipeline that still declares a (necessarily unwritten) color
  // attachment, such as the `dEQP-VK.query_pool.statistics_query.*`
  // suite's own `VertexShaderTestInstance` shape -- fixed by simply not
  // requiring a fragment stage here at all. `Executor.cpp`'s
  // `!Pipeline.hasFragmentStage()` early-return (roadmap H2j) already
  // leaves every color attachment untouched in this case, which is a
  // valid realization of "undefined values" (the spec permits any
  // value, including whatever was already there).

  const VkPipelineInputAssemblyStateCreateInfo *InputAssembly =
      CreateInfo.pInputAssemblyState;
  // Input-assembly validation must know whether primitive restart is dynamic:
  // when it is, the static create-info member is ignored.
  if (Error E = translateDynamicState(CreateInfo.pDynamicState, Result))
    return E;
  // (roadmap H6g-b) A mesh pipeline originates its own vertices/primitives
  // entirely from the mesh stage's own emitted output -- it has neither a
  // vertex-input stage nor a fixed input-assembly topology to configure.
  // Per spec, `pVertexInputState`/`pInputAssemblyState` are simply
  // *ignored* if the pipeline includes a mesh shader stage (see the
  // `VK_EXT_mesh_shader`/`VK_NV_mesh_shader` carve-out on both members'
  // own doc comments) -- unlike a vertex-stage pipeline, neither is
  // required to be null, and a real caller may well pass a non-null,
  // otherwise-default one anyway (as the common `vkObjUtil.cpp`
  // `makeGraphicsPipeline` helper `dEQP-VK.mesh_shader.*` itself builds on
  // does, unconditionally, with no mesh-aware carve-out of its own).
  // Originally this rejected any non-null pointer outright
  // (`VK_ERROR_INITIALIZATION_FAILED`), which was stricter than the spec
  // allows and broke every one of those otherwise-valid pipelines -- fixed
  // by simply not reading either pointer below, exactly as the spec's own
  // "ignored" wording requires. None of the topology/tessellation/
  // adjacency checks below apply; `Result.Topology`/
  // `Result.PrimitiveRestartEnable` are left at their defaults, unused
  // (`Executor.cpp`'s mesh path drives entirely off `MeshState::
  // OutputTopology` instead -- see `Pipeline.h`'s `hasMeshStages`).
  if (MeshInfo) {
    Result.SampleCount = Targets->SampleCount;
  } else {
    if (!InputAssembly)
      return createStringError(
          inconvertibleErrorCode(),
          "a graphics pipeline needs input assembly state");
    std::optional<PrimitiveTopology> Topology =
        mapTopology(InputAssembly->topology);
    if (!Topology)
      return createStringError(inconvertibleErrorCode(),
                               "primitive topology %u is not implemented",
                               unsigned(InputAssembly->topology));
    // (roadmap H5e-b, narrowed by L241) `Executor.cpp`'s `executeDraws`
    // only honors `primitiveRestartEnable` for the strip/fan topologies
    // `topologySupportsPrimitiveRestart` lists -- every list topology has
    // no notion of restarting an assembly in progress in the first place
    // (`VUID-VkPipelineInputAssemblyStateCreateInfo-topology-00428`/
    // neighbors, since this ICD does not implement
    // `VK_EXT_primitive_topology_list_restart`). This used to be rejected
    // outright at creation time instead of silently ignored at draw time,
    // but a VUID is a validation-layer-only concern, not something a
    // conformant ICD itself must detect and error on -- the spec leaves an
    // application that violates one to undefined behavior, of which
    // `executeDraws`'s own "just don't restart" is a perfectly legal
    // choice. `dEQP-VK.pipeline.monolithic.creation_cache_control.
    // graphics_pipelines.*`'s own shared pipeline shape does exactly this
    // (`primitiveRestartEnable=VK_TRUE` on a `TRIANGLE_LIST` topology,
    // never gated on `VK_EXT_primitive_topology_list_restart` support) on
    // an otherwise-unrelated cache-control test, relying on real
    // conformant drivers accepting it -- this creation-time check was
    // needlessly turning that into a hard failure. No longer rejected;
    // `Result.PrimitiveRestartEnable` is simply left as-is; the draw-time
    // topology check already makes it a no-op wherever it would not apply.
    // (roadmap H4b) A tessellation-enabled pipeline must use
    // `VK_PRIMITIVE_TOPOLOGY_PATCH_LIST` -- it is the only topology the
    // tessellator can patch-assemble from -- and, symmetrically, that
    // topology is meaningless without a tessellator to feed it to
    // (`VUID-VkGraphicsPipelineCreateInfo-topology-08889`/neighbors).
    bool HasTessellationStages = TessControlInfo != nullptr;
    if (HasTessellationStages != (*Topology == PrimitiveTopology::PatchList))
      return createStringError(
          inconvertibleErrorCode(),
          "VK_PRIMITIVE_TOPOLOGY_PATCH_LIST requires a tessellation-control/"
          "evaluation stage pair, and vice versa");
    // (roadmap H7l) The four adjacency topologies' own adjacency vertices
    // are only ever *visible* to a geometry stage -- but per
    // `VUID-VkGraphicsPipelineCreateInfo-topology-00738`/neighbors, what
    // that requires is the `geometryShader` *device feature* being
    // enabled (`PhysicalDeviceInfo.cpp` always advertises it, unconditio-
    // nally, since H5e), not that *this* pipeline itself binds a geometry
    // stage. H5e's own check here was stricter than the spec requires --
    // found via a real `dEQP-VK.clipping.clip_volume.depth_clamp.
    // {triangle,line}_*_with_adjacency` reproduction, whose own vertex/
    // fragment-only pipelines are exactly this legal, geometry-stage-free
    // combination. A pipeline with no geometry stage simply never sees
    // the adjacency vertices at all (`Executor.cpp`'s own primitive
    // assembly now rasterizes such a pipeline's `stripAdjacency(Topology)`
    // core vertices only, per the spec's own "Primitive Topologies" text:
    // "if there is no geometry shader, ... adjacency ... is ignored").

    if (HasTessellationStages) {
      const VkPipelineTessellationStateCreateInfo *Tessellation =
          CreateInfo.pTessellationState;
      if (!Tessellation)
        return createStringError(
            inconvertibleErrorCode(),
            "a tessellation-enabled graphics pipeline needs "
            "VkPipelineTessellationStateCreateInfo");
      if (Tessellation->patchControlPoints == 0 ||
          Tessellation->patchControlPoints >
              DeviceInfo.Properties.limits.maxTessellationPatchSize)
        return createStringError(
            inconvertibleErrorCode(),
            "patchControlPoints %u exceeds maxTessellationPatchSize %u",
            Tessellation->patchControlPoints,
            DeviceInfo.Properties.limits.maxTessellationPatchSize);
      Result.Tessellation.InputControlPointCount =
          Tessellation->patchControlPoints;
    }

    Result.Topology = *Topology;
    if ((Result.DynamicStates & DynamicStatePrimitiveRestartEnable) == 0)
      Result.PrimitiveRestartEnable = InputAssembly->primitiveRestartEnable;
    Result.SampleCount = Targets->SampleCount;
  }

  const VkPhysicalDeviceLimits &Limits = DeviceInfo.Properties.limits;
  // (roadmap H6f) A mesh pipeline has no vertex-input state to translate
  // (checked above); `translateVertexInput` is skipped entirely rather
  // than called with a null `pVertexInputState`, which would instead
  // translate to "zero bindings/attributes" for a vertex pipeline.
  if (!MeshInfo)
    if (Error E =
            translateVertexInput(CreateInfo.pVertexInputState, Limits, Result))
      return E;
  if (Error E = translateRasterState(CreateInfo.pRasterizationState, Result))
    return E;
  if (Error E =
          translateViewportState(CreateInfo.pViewportState, Limits, Result))
    return E;
  if (Error E = translateDepthStencilState(CreateInfo.pDepthStencilState,
                                           *Targets, Result))
    return E;
  if (Error E = translateColorBlendState(CreateInfo.pColorBlendState, *Targets,
                                         FragmentInfo != nullptr, Result))
    return E;

  // (roadmap L382) `pMultisampleState` joins `pViewportState`/
  // `pDepthStencilState`/`pColorBlendState` as entirely unused -- and
  // potentially a garbage pointer -- whenever rasterization is statically
  // disabled; see `translateViewportState`'s own comment.
  bool RasterizationStaticallyDiscarded =
      (Result.DynamicStates & DynamicStateRasterizerDiscardEnable) == 0 &&
      Result.Raster.DiscardEnable;
  if (const VkPipelineMultisampleStateCreateInfo *Multisample =
          RasterizationStaticallyDiscarded ? nullptr
                                           : CreateInfo.pMultisampleState) {
    uint32_t Samples = static_cast<uint32_t>(Multisample->rasterizationSamples);
    if (!isSupportedAttachmentSampleCount(Samples))
      return createStringError(inconvertibleErrorCode(),
                               "rasterization sample count %u is not "
                               "implemented (1, 2, 4 and 8 are)",
                               Samples);
    if (Samples != Targets->SampleCount)
      return createStringError(inconvertibleErrorCode(),
                               "the pipeline's rasterization sample count "
                               "disagrees with its render target's");
    // (roadmap H7n) `alphaToCoverageEnable` has no `VkPhysicalDeviceFeatures`
    // gate of its own in the spec -- unlike `alphaToOneEnable`, which is
    // gated by its own feature bit, this one is always legal to enable
    // whenever multisampling itself is -- so no rejection here; see
    // `Executor.cpp`'s own per-sample coverage-mask handling.
    Result.AlphaToCoverageEnable =
        Multisample->alphaToCoverageEnable != VK_FALSE;
    // (roadmap H7f) `sampleShadingEnable`: this ICD always shades at the
    // full sample rate when set, regardless of `minSampleShading`'s own
    // fractional value -- see `GraphicsPipeline::getSampleShadingEnable`'s
    // comment in Pipeline.h for why that's spec-conformant and why
    // `minSampleShading` itself is never stored.
    Result.SampleShadingEnable = Multisample->sampleShadingEnable != VK_FALSE;
    Result.AlphaToOneEnable = Multisample->alphaToOneEnable != VK_FALSE;
    // (roadmap L113) A static `pSampleMask` narrows per-sample coverage
    // exactly like the fragment shader's own `gl_SampleMask` output
    // (roadmap L111(b)) -- see `Executor.cpp`'s shared `BaseCoverage &=`
    // handling. Only the first word is representable/needed: this ICD's
    // supported sample counts (1/2/4/8) never exceed 32.
    if (Multisample->pSampleMask)
      Result.SampleMask = *Multisample->pSampleMask;
  }

  // A pipeline's attachment identity is its formats; the extent is a
  // per-draw property of the render-target binding, and the executor reads
  // this list as cache identity only.
  for (feme::cpu::ResourceFormat Format : Targets->Colors)
    Result.Attachments.push_back(AttachmentFormat{Format, 0, 0});
  return Error::success();
}

/// Finds a `VkPipelineTessellationDomainOriginStateCreateInfo` chained off
/// \p Tessellation's own `pNext`, if any. Shared by
/// `hasLowerLeftTessellationDomainOrigin` (below) and
/// `captureGraphicsPipelineLibraryState`'s own `PRE_RASTERIZATION_SHADERS_
/// BIT` capture, which needs the raw `VkTessellationDomainOrigin` (not
/// just the lower-left/upper-left boolean) so a graphics-pipeline-library
/// part can carry it independently of `TessellationState`'s own
/// `pNext`-stripped copy (see `GraphicsPipelineLibraryState::
/// TessellationDomainOrigin`'s own comment for why).
std::optional<VkTessellationDomainOrigin> findTessellationDomainOrigin(
    const VkPipelineTessellationStateCreateInfo &Tessellation) {
  for (const VkBaseInStructure *Next =
           reinterpret_cast<const VkBaseInStructure *>(Tessellation.pNext);
       Next; Next = Next->pNext) {
    if (Next->sType !=
        VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_DOMAIN_ORIGIN_STATE_CREATE_INFO)
      continue;
    const auto *DomainOrigin = reinterpret_cast<
        const VkPipelineTessellationDomainOriginStateCreateInfo *>(Next);
    return DomainOrigin->domainOrigin;
  }
  return std::nullopt;
}

/// Finds a `VkPipelineRasterizationStateStreamCreateInfoEXT` chained off
/// \p Rasterization's own `pNext`, if any -- mirrors
/// `findTessellationDomainOrigin` just above, for the same reason: a
/// graphics-pipeline-library part needs this value independently of
/// `RasterizationState`'s own `pNext`-stripped copy (see
/// `GraphicsPipelineLibraryState::RasterizationStream`'s own comment).
std::optional<uint32_t> findRasterizationStream(
    const VkPipelineRasterizationStateCreateInfo &Rasterization) {
  for (const VkBaseInStructure *Next =
           reinterpret_cast<const VkBaseInStructure *>(Rasterization.pNext);
       Next; Next = Next->pNext) {
    if (Next->sType !=
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_STREAM_CREATE_INFO_EXT)
      continue;
    const auto *StreamState = reinterpret_cast<
        const VkPipelineRasterizationStateStreamCreateInfoEXT *>(Next);
    return StreamState->rasterizationStream;
  }
  return std::nullopt;
}

/// Finds a `VkPipelineRasterizationLineStateCreateInfoKHR` chained off
/// \p Rasterization's own `pNext`, if any -- mirrors `findRasterizationStream`
/// just above, for the same reason: a graphics-pipeline-library part needs
/// this struct's contents independently of `RasterizationState`'s own
/// `pNext`-stripped copy (see
/// `GraphicsPipelineLibraryState::LineRasterizationState`'s own comment).
/// Returns the struct with its own `pNext` nulled out, since nothing further
/// is chained off of it today.
std::optional<VkPipelineRasterizationLineStateCreateInfoKHR>
findLineRasterizationState(
    const VkPipelineRasterizationStateCreateInfo &Rasterization) {
  for (const VkBaseInStructure *Next =
           reinterpret_cast<const VkBaseInStructure *>(Rasterization.pNext);
       Next; Next = Next->pNext) {
    if (Next->sType !=
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO_KHR)
      continue;
    VkPipelineRasterizationLineStateCreateInfoKHR Copy =
        *reinterpret_cast<
            const VkPipelineRasterizationLineStateCreateInfoKHR *>(Next);
    Copy.pNext = nullptr;
    return Copy;
  }
  return std::nullopt;
}

/// Whether \p Tessellation's own `pNext` chains a
/// `VkPipelineTessellationDomainOriginStateCreateInfo` requesting
/// `VK_TESSELLATION_DOMAIN_ORIGIN_LOWER_LEFT` -- the only domain origin
/// `flipTessellationWindingForDomainOrigin` (below) needs to know about.
/// Absent entirely, a pipeline keeps the spec's own default,
/// `VK_TESSELLATION_DOMAIN_ORIGIN_UPPER_LEFT`.
bool hasLowerLeftTessellationDomainOrigin(
    const VkPipelineTessellationStateCreateInfo &Tessellation) {
  return findTessellationDomainOrigin(Tessellation) ==
         VK_TESSELLATION_DOMAIN_ORIGIN_LOWER_LEFT;
}

/// (roadmap H4i) `feme::graphics::TessOutputPrimitive::TriangleCw`/
/// `TriangleCcw` are derived purely from the domain shader's own
/// `VertexOrderCw`/`VertexOrderCcw` execution mode
/// (`ConvertSPIRVToLLVMPass.cpp`), which says nothing about
/// `VkTessellationDomainOrigin`: the tessellator's own fixed winding
/// convention (`Tessellator.cpp`'s `appendTriangle`) is only correct
/// relative to the spec's default domain origin,
/// `VK_TESSELLATION_DOMAIN_ORIGIN_UPPER_LEFT`. Selecting
/// `VK_TESSELLATION_DOMAIN_ORIGIN_LOWER_LEFT` mirrors the domain's own
/// coordinate frame, which reverses every generated triangle's winding as
/// a side effect (a mirror transform always reverses 2D orientation) --
/// so a `VertexOrderCw`-declaring shader under a lower-left domain origin
/// needs the *opposite* of what the tessellator would emit for it under
/// the (assumed) upper-left one, and vice versa. This flips which of the
/// two winding senses the tessellator is told to use to compensate,
/// restoring the shader's own declared vertex order relative to
/// whichever domain origin the pipeline actually requested rather than
/// always relative to the upper-left one the tessellator itself assumes.
/// `Point`/`Line` have no winding to flip.
feme::graphics::TessOutputPrimitive flipTessellationWindingForDomainOrigin(
    feme::graphics::TessOutputPrimitive Primitive) {
  switch (Primitive) {
  case feme::graphics::TessOutputPrimitive::TriangleCw:
    return feme::graphics::TessOutputPrimitive::TriangleCcw;
  case feme::graphics::TessOutputPrimitive::TriangleCcw:
    return feme::graphics::TessOutputPrimitive::TriangleCw;
  case feme::graphics::TessOutputPrimitive::Point:
  case feme::graphics::TessOutputPrimitive::Line:
    return Primitive;
  }
  llvm_unreachable("unhandled TessOutputPrimitive");
}

/// Compiles both stages, validates them against \p Layout and each other,
/// and builds the shareable artifact -- everything a pipeline-cache miss
/// still has to do that a hit skips entirely.
///
/// \p FragmentInfo is `nullptr` for a pipeline that legally omitted its
/// fragment stage (roadmap H2j): fragment-stage compilation, its root-
/// constant/bound-range validation, and its half of cross-stage interface
/// validation are all skipped in that case, and the returned artifact's own
/// `FragmentStage` is left `nullptr` too.
///
/// \p TessControlInfo/\p TessEvalInfo are `nullptr` together for a
/// pipeline with no tessellation stages (roadmap H4b) -- see
/// `translateFixedFunctionState`'s "both or neither" check -- in which case
/// the returned artifact's `HullStage`/`PatchConstantStage`/`DomainStage`
/// are all left `nullptr` too, and \p Tessellation (already carrying
/// `InputControlPointCount` from `translateFixedFunctionState`) is left
/// otherwise untouched. Otherwise, the tessellation-control module is
/// compiled twice -- once selecting its own entry point for the
/// control-point phase (`ShaderStage::Hull`), once selecting the
/// `<entry>.patchconstant` entry `feme::graphics::
/// splitTessellationControlEntry` (CanonicalizeStage.cpp) split out of it
/// for the patch-constant phase (also `ShaderStage::Hull`; the two phases
/// are only ever told apart by entry-point name, see
/// `compileGraphicsStage`'s own comment) -- and the tessellation-evaluation
/// module is compiled once for the domain phase (`ShaderStage::Domain`),
/// with \p Tessellation filled in from all three compiles' own
/// `feme.tessellation.*` reflection and validated once complete.
///
/// \p GeometryInfo is `nullptr` for a pipeline with no geometry stage
/// (roadmap H5e), in which case the returned artifact's `GeometryStage` is
/// left `nullptr` too and \p Geometry is left untouched. Otherwise the
/// module is compiled once (`ShaderStage::Geometry`), with \p Geometry
/// filled in from its own `feme.geometry.*` reflection.
///
/// \p MeshInfo is `nullptr` for a "primitive" pipeline (vertex, optionally
/// tessellation/geometry) and non-null for a mesh pipeline (roadmap H6f) --
/// `translateFixedFunctionState` already established the two are mutually
/// exclusive with \p VertexInfo, so exactly one of them is non-null on
/// entry. When \p MeshInfo is set, the module is compiled once
/// (`ShaderStage::Mesh`), \p Mesh is filled in from its own `feme.mesh.*`
/// reflection and validated against \p MeshOutputLimits (`maxMeshOutput
/// Vertices`/`maxMeshOutputPrimitives`, mirroring how \p Geometry's own
/// `Invocations`/`MaxOutputVertices` are validated against \p Limits
/// above), and the returned artifact's `VertexStage`/`HullStage`/
/// `PatchConstantStage`/`DomainStage`/`GeometryStage` are all left
/// `nullptr`. \p TaskInfo is `nullptr` for a mesh pipeline with no task
/// stage (also legal, see `graphics::GraphicsPipeline::hasTaskStage`) and
/// otherwise compiled once too (`ShaderStage::Amplification`), with no
/// reflected state of its own to validate (`Mesh.h`'s own comment: a task
/// entry declares no shape beyond its workgroup size).
Expected<std::shared_ptr<GraphicsPipelineArtifact>> compileAndValidateStages(
    const VkPipelineShaderStageCreateInfo *VertexInfo,
    const VkPipelineShaderStageCreateInfo *FragmentInfo,
    const VkPipelineShaderStageCreateInfo *TessControlInfo,
    const VkPipelineShaderStageCreateInfo *TessEvalInfo,
    const VkPipelineShaderStageCreateInfo *GeometryInfo,
    const VkPipelineShaderStageCreateInfo *MeshInfo,
    const VkPipelineShaderStageCreateInfo *TaskInfo,
    const PipelineLayout &Layout, const VkPhysicalDeviceLimits &Limits,
    llvm::ArrayRef<AttachmentFormat> ColorAttachments,
    llvm::ArrayRef<VertexInputAttribute> VertexAttributes,
    feme::graphics::TessellationState &Tessellation,
    feme::graphics::GeometryState &Geometry, feme::graphics::MeshState &Mesh,
    bool RasterizerDiscardEnable,
    llvm::ArrayRef<uint32_t> ColorAttachmentLocations) {
  auto Ctx = std::make_unique<feme::Context>();
  Ctx->setDiagnosticHandler([](const feme::Diagnostic &) {});

  // (roadmap H6f) A mesh pipeline has no vertex stage at all (see this
  // function's own comment above); the whole "primitive" pipeline half
  // below (vertex/tessellation/geometry) is skipped for one, and a
  // separate mesh/task-only path runs instead further down.
  std::shared_ptr<feme::cpu::CompiledStage> VertexStageCompiled;
  if (VertexInfo) {
    Expected<std::shared_ptr<feme::cpu::CompiledStage>> Compiled =
        compileGraphicsStage(*Ctx, *VertexInfo, feme::ShaderStage::Vertex,
                             Layout);
    if (!Compiled)
      return Compiled.takeError();
    VertexStageCompiled = std::move(*Compiled);
  }
  std::shared_ptr<feme::cpu::CompiledStage> FragmentStage;
  if (FragmentInfo) {
    Expected<std::shared_ptr<feme::cpu::CompiledStage>> Compiled =
        compileGraphicsStage(*Ctx, *FragmentInfo, feme::ShaderStage::Fragment,
                             Layout);
    if (!Compiled)
      return Compiled.takeError();
    FragmentStage = std::move(*Compiled);
  }

  std::shared_ptr<feme::cpu::CompiledStage> HullStage;
  std::shared_ptr<feme::cpu::CompiledStage> PatchConstantStage;
  std::shared_ptr<feme::cpu::CompiledStage> DomainStage;
  if (TessControlInfo) {
    std::string ControlEntry =
        TessControlInfo->pName ? TessControlInfo->pName : "main";
    std::string PatchConstantEntry = ControlEntry + ".patchconstant";

    std::optional<feme::graphics::TessellationState> ControlPointState;
    Expected<std::shared_ptr<feme::cpu::CompiledStage>> HullCompiled =
        compileGraphicsStage(*Ctx, *TessControlInfo, feme::ShaderStage::Hull,
                             Layout, ControlEntry, &ControlPointState);
    if (!HullCompiled)
      return HullCompiled.takeError();
    HullStage = std::move(*HullCompiled);

    Expected<std::shared_ptr<feme::cpu::CompiledStage>> PatchConstantCompiled =
        compileGraphicsStage(*Ctx, *TessControlInfo, feme::ShaderStage::Hull,
                             Layout, PatchConstantEntry);
    if (!PatchConstantCompiled)
      return PatchConstantCompiled.takeError();
    PatchConstantStage = std::move(*PatchConstantCompiled);

    std::optional<feme::graphics::TessellationState> DomainState;
    Expected<std::shared_ptr<feme::cpu::CompiledStage>> DomainCompiled =
        compileGraphicsStage(*Ctx, *TessEvalInfo, feme::ShaderStage::Domain,
                             Layout, {}, &DomainState);
    if (!DomainCompiled)
      return DomainCompiled.takeError();
    DomainStage = std::move(*DomainCompiled);

    // (roadmap H4b) Each half's own `feme.tessellation.*` reflection is
    // independently optional (see `feme::graphics::getTessellationState`'s
    // own comment); a module that failed to set the execution mode(s) its
    // half is responsible for has nothing sensible to merge in here, and
    // fails now rather than tessellating with silently-defaulted state.
    if (!ControlPointState)
      return createStringError(
          inconvertibleErrorCode(),
          "the tessellation-control stage's entry point '%s' declares no "
          "OutputVertices execution mode",
          ControlEntry.c_str());
    // (roadmap L77) The domain-shape execution modes (Triangles/Quads/
    // Isolines + spacing + vertex-order/point-mode) are not reliably on
    // the tessellation-evaluation entry point alone: real DXC output
    // declares the full group on the tessellation-control entry point
    // instead, only duplicating `Triangles` onto the tessellation-
    // evaluation one, so `DomainState` alone is incomplete for that real
    // shape even though its own entry point is not malformed. Prefer
    // `DomainState`'s own domain shape when it has one (the
    // Khronos-spec-implied split this code originally assumed, still
    // valid for a module that really does declare it there), falling
    // back to `ControlPointState`'s when it doesn't; only reject the
    // pipeline if neither half declares a domain shape at all.
    const feme::graphics::TessellationState *DomainShape = nullptr;
    if (DomainState && DomainState->HasDomainShape)
      DomainShape = &*DomainState;
    else if (ControlPointState->HasDomainShape)
      DomainShape = &*ControlPointState;
    if (!DomainShape)
      return createStringError(
          inconvertibleErrorCode(),
          "neither the tessellation-control stage's entry point '%s' nor "
          "the tessellation-evaluation stage declares a tessellation "
          "domain execution mode (Triangles/Quads/Isolines)",
          ControlEntry.c_str());
    Tessellation.OutputControlPointCount =
        ControlPointState->OutputControlPointCount;
    Tessellation.Domain = DomainShape->Domain;
    Tessellation.Partitioning = DomainShape->Partitioning;
    Tessellation.OutputPrimitive = DomainShape->OutputPrimitive;

    std::string ValidationError;
    llvm::raw_string_ostream ErrOS(ValidationError);
    if (!feme::graphics::validatePatchControlPointCounts(
            Tessellation.InputControlPointCount,
            Tessellation.OutputControlPointCount, &ErrOS)) {
      ErrOS.flush();
      return createStringError(inconvertibleErrorCode(), "%s",
                               ValidationError.c_str());
    }
  }

  std::shared_ptr<feme::cpu::CompiledStage> GeometryStageCompiled;
  if (GeometryInfo) {
    std::optional<feme::graphics::GeometryState> GeomState;
    Expected<std::shared_ptr<feme::cpu::CompiledStage>> Compiled =
        compileGraphicsStage(*Ctx, *GeometryInfo, feme::ShaderStage::Geometry,
                             Layout, {}, nullptr, &GeomState);
    if (!Compiled)
      return Compiled.takeError();
    GeometryStageCompiled = std::move(*Compiled);

    // (roadmap H5e) Mirrors the tessellation halves' own "declares no
    // execution mode" check just above: a geometry entry point that failed
    // to declare its input/output primitive class has nothing sensible to
    // run the executor's assembly/rasterization against.
    if (!GeomState)
      return createStringError(
          inconvertibleErrorCode(),
          "the geometry stage declares no input/output primitive class "
          "execution mode");
    // (roadmap H5e) Mirrors `validatePatchControlPointCounts`'s own role
    // for the tessellation halves above: `Invocations`/`MaxOutputVertices`
    // are the two geometry-stage limits with a single declared scalar to
    // check them against (`maxGeometryShaderInvocations`/
    // `maxGeometryOutputVertices`); the remaining `maxGeometry*` limits
    // are per-signature component-count sums with no counterpart
    // enforcement yet on the tessellation side either (its own
    // `maxTessellationControlPer{Vertex,Patch}*Components` limits are
    // likewise advertised, honest ceilings that are not independently
    // re-checked here).
    if (GeomState->Invocations > Limits.maxGeometryShaderInvocations)
      return createStringError(
          inconvertibleErrorCode(),
          "the geometry stage's Invocations execution mode (%u) exceeds "
          "maxGeometryShaderInvocations (%u)",
          GeomState->Invocations, Limits.maxGeometryShaderInvocations);
    if (GeomState->MaxOutputVertices > Limits.maxGeometryOutputVertices)
      return createStringError(
          inconvertibleErrorCode(),
          "the geometry stage's OutputVertices execution mode (%u) exceeds "
          "maxGeometryOutputVertices (%u)",
          GeomState->MaxOutputVertices, Limits.maxGeometryOutputVertices);
    Geometry = *GeomState;
  }

  // (roadmap H6f) `MeshInfo`/`TaskInfo` are set exactly for a mesh pipeline
  // (`translateFixedFunctionState` already established `VertexInfo`/
  // `MeshInfo` are mutually exclusive); `TaskInfo` is separately optional
  // even then (see this function's own comment above).
  std::shared_ptr<feme::cpu::CompiledStage> MeshStageCompiled;
  std::shared_ptr<feme::cpu::CompiledStage> TaskStageCompiled;
  if (MeshInfo) {
    std::optional<feme::graphics::MeshState> MeshShapeState;
    Expected<std::shared_ptr<feme::cpu::CompiledStage>> Compiled =
        compileGraphicsStage(*Ctx, *MeshInfo, feme::ShaderStage::Mesh,
                             Layout, {}, nullptr, nullptr, &MeshShapeState);
    if (!Compiled)
      return Compiled.takeError();
    MeshStageCompiled = std::move(*Compiled);

    // (roadmap H6f) Mirrors the geometry stage's own "declares no
    // execution mode" check above: a mesh entry point that failed to
    // declare its output topology/counts has nothing sensible to run the
    // executor's meshlet assembly against.
    if (!MeshShapeState)
      return createStringError(
          inconvertibleErrorCode(),
          "the mesh stage declares no output topology/count execution "
          "mode (OutputPoints/OutputLinesEXT/OutputTrianglesEXT, "
          "OutputVertices, OutputPrimitivesEXT)");
    // (roadmap H6f) The two mesh-stage limits with a single declared
    // scalar to check them against, mirroring the geometry stage's own
    // `Invocations`/`MaxOutputVertices` check above.
    if (MeshShapeState->MaxOutputVertices > MaxMeshOutputVertices)
      return createStringError(
          inconvertibleErrorCode(),
          "the mesh stage's OutputVertices execution mode (%u) exceeds "
          "maxMeshOutputVertices (%u)",
          MeshShapeState->MaxOutputVertices, MaxMeshOutputVertices);
    if (MeshShapeState->MaxOutputPrimitives > MaxMeshOutputPrimitives)
      return createStringError(
          inconvertibleErrorCode(),
          "the mesh stage's OutputPrimitivesEXT execution mode (%u) "
          "exceeds maxMeshOutputPrimitives (%u)",
          MeshShapeState->MaxOutputPrimitives, MaxMeshOutputPrimitives);
    Mesh = *MeshShapeState;

    if (Error Err = validateMeshOrTaskGroupSize(
            *MeshInfo, feme::vulkan::MaxMeshWorkGroupSize,
            feme::vulkan::MaxMeshWorkGroupInvocations, "mesh",
            "maxMeshWorkGroupSize/Invocations"))
      return std::move(Err);

    if (TaskInfo) {
      Expected<std::shared_ptr<feme::cpu::CompiledStage>> TaskCompiled =
          compileGraphicsStage(*Ctx, *TaskInfo,
                               feme::ShaderStage::Amplification, Layout);
      if (!TaskCompiled)
        return TaskCompiled.takeError();
      TaskStageCompiled = std::move(*TaskCompiled);

      if (Error Err = validateMeshOrTaskGroupSize(
              *TaskInfo, feme::vulkan::MaxTaskWorkGroupSize,
              feme::vulkan::MaxTaskWorkGroupInvocations, "task",
              "maxTaskWorkGroupSize/Invocations"))
        return std::move(Err);
    }
  }

  std::shared_ptr<feme::cpu::CompiledStage> VertexStage =
      std::move(VertexStageCompiled);
  if (VertexStage) {
    const feme::cpu::ResourceInfo &VSInfo = VertexStage->getResourceInfo();
    if (!pushConstantsCoverRootConstantSize(Layout, VSInfo.RootConstantSize,
                                            VSInfo.RootConstantMinOffset,
                                            Limits.maxPushConstantsSize,
                                            VK_SHADER_STAGE_VERTEX_BIT))
      return createStringError(
          inconvertibleErrorCode(),
          "a stage's root-constant span is not fully covered by a "
          "VkPushConstantRange visible to it in its VkPipelineLayout");
    if (Error E = validateBoundRanges(VSInfo, Layout))
      return std::move(E);
  }
  if (FragmentStage) {
    const feme::cpu::ResourceInfo &FSInfo = FragmentStage->getResourceInfo();
    if (!pushConstantsCoverRootConstantSize(Layout, FSInfo.RootConstantSize,
                                            FSInfo.RootConstantMinOffset,
                                            Limits.maxPushConstantsSize,
                                            VK_SHADER_STAGE_FRAGMENT_BIT))
      return createStringError(
          inconvertibleErrorCode(),
          "a stage's root-constant span is not fully covered by a "
          "VkPushConstantRange visible to it in its VkPipelineLayout");
    if (Error E = validateBoundRanges(FSInfo, Layout))
      return std::move(E);
  }
  if (HullStage) {
    const feme::cpu::ResourceInfo &HSInfo = HullStage->getResourceInfo();
    if (!pushConstantsCoverRootConstantSize(
            Layout, HSInfo.RootConstantSize, HSInfo.RootConstantMinOffset,
            Limits.maxPushConstantsSize,
            VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT))
      return createStringError(
          inconvertibleErrorCode(),
          "a stage's root-constant span is not fully covered by a "
          "VkPushConstantRange visible to it in its VkPipelineLayout");
    if (Error E = validateBoundRanges(HSInfo, Layout))
      return std::move(E);
    const feme::cpu::ResourceInfo &DSInfo = DomainStage->getResourceInfo();
    if (!pushConstantsCoverRootConstantSize(
            Layout, DSInfo.RootConstantSize, DSInfo.RootConstantMinOffset,
            Limits.maxPushConstantsSize,
            VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT))
      return createStringError(
          inconvertibleErrorCode(),
          "a stage's root-constant span is not fully covered by a "
          "VkPushConstantRange visible to it in its VkPipelineLayout");
    if (Error E = validateBoundRanges(DSInfo, Layout))
      return std::move(E);
  }
  if (GeometryStageCompiled) {
    const feme::cpu::ResourceInfo &GSInfo =
        GeometryStageCompiled->getResourceInfo();
    if (!pushConstantsCoverRootConstantSize(Layout, GSInfo.RootConstantSize,
                                            GSInfo.RootConstantMinOffset,
                                            Limits.maxPushConstantsSize,
                                            VK_SHADER_STAGE_GEOMETRY_BIT))
      return createStringError(
          inconvertibleErrorCode(),
          "a stage's root-constant span is not fully covered by a "
          "VkPushConstantRange visible to it in its VkPipelineLayout");
    if (Error E = validateBoundRanges(GSInfo, Layout))
      return std::move(E);
  }
  if (MeshStageCompiled) {
    const feme::cpu::ResourceInfo &MSInfo =
        MeshStageCompiled->getResourceInfo();
    if (!pushConstantsCoverRootConstantSize(Layout, MSInfo.RootConstantSize,
                                            MSInfo.RootConstantMinOffset,
                                            Limits.maxPushConstantsSize,
                                            VK_SHADER_STAGE_MESH_BIT_EXT))
      return createStringError(
          inconvertibleErrorCode(),
          "a stage's root-constant span is not fully covered by a "
          "VkPushConstantRange visible to it in its VkPipelineLayout");
    if (Error E = validateBoundRanges(MSInfo, Layout))
      return std::move(E);
  }
  if (TaskStageCompiled) {
    const feme::cpu::ResourceInfo &TSInfo =
        TaskStageCompiled->getResourceInfo();
    if (!pushConstantsCoverRootConstantSize(Layout, TSInfo.RootConstantSize,
                                            TSInfo.RootConstantMinOffset,
                                            Limits.maxPushConstantsSize,
                                            VK_SHADER_STAGE_TASK_BIT_EXT))
      return createStringError(
          inconvertibleErrorCode(),
          "a stage's root-constant span is not fully covered by a "
          "VkPushConstantRange visible to it in its VkPipelineLayout");
    if (Error E = validateBoundRanges(TSInfo, Layout))
      return std::move(E);
  }

  // (roadmap H6f) A mesh pipeline's entry points have no reflected
  // `feme::EntrySignature` to validate a cross-stage interface against yet
  // (`compileGraphicsStage`'s own comment on `feme::graphics::
  // CanonicalizeStagePass` not touching mesh/task entries -- that is
  // roadmap H6i's job); `validateStageInterfaces` is entirely a "primitive"
  // pipeline concept, skipped here rather than called against a vertex
  // stage that does not exist for one.
  std::vector<uint32_t> UsedVertexInputLocations;
  if (VertexStage) {
    if (Error E = validateStageInterfaces(
            *VertexStage, FragmentStage.get(), DomainStage.get(),
            GeometryStageCompiled.get(), ColorAttachments,
            VertexAttributes, ColorAttachmentLocations,
            &UsedVertexInputLocations))
      return std::move(E);
  }

  auto Artifact = std::make_shared<GraphicsPipelineArtifact>();
  Artifact->Ctx = std::move(Ctx);
  Artifact->UsedVertexInputLocations = std::move(UsedVertexInputLocations);
  Artifact->VertexStage = std::move(VertexStage);
  Artifact->FragmentStage = std::move(FragmentStage);
  Artifact->HullStage = std::move(HullStage);
  Artifact->PatchConstantStage = std::move(PatchConstantStage);
  Artifact->DomainStage = std::move(DomainStage);
  Artifact->GeometryStage = std::move(GeometryStageCompiled);
  Artifact->MeshStage = std::move(MeshStageCompiled);
  Artifact->TaskStage = std::move(TaskStageCompiled);
  // (roadmap H29o) Carry the state reflected above into the artifact, so a
  // later pipeline satisfied from the cache -- which never re-runs this
  // function, and so never sees the un-JIT-ed modules reflection needs --
  // recovers it instead of silently keeping its defaults.
  Artifact->Tessellation = Tessellation;
  Artifact->Geometry = Geometry;
  Artifact->Mesh = Mesh;
  return Artifact;
}

/// (Roadmap L134(g)) `VK_KHR_maintenance5`'s `VkPipelineCreateFlags2CreateInfo`
/// (chained onto `VkGraphicsPipelineCreateInfo::pNext`) supersedes that same
/// struct's own legacy 32-bit `flags` field whenever present -- see
/// `feme::vulkan::resolvePipelineCreateFlags2` (Pipeline.h/.cpp, roadmap
/// L241) this forwards to, shared with `vkCreateComputePipelines`'s own
/// use of it.
VkPipelineCreateFlags2
getEffectivePipelineCreateFlags(const VkGraphicsPipelineCreateInfo &CreateInfo) {
  return resolvePipelineCreateFlags2(CreateInfo.flags, CreateInfo.pNext);
}

/// \p PrecomputedRenderTargets (roadmap L381), when non-null, is used in
/// place of resolving \p CreateInfo.renderPass via `getRenderTargets`
/// below -- the caller (`vkCreateGraphicsPipelines`'s own link-call path)
/// supplies this whenever \p CreateInfo's `renderPass`/`subpass` were
/// synthesized from an already-linked `VK_EXT_graphics_pipeline_library`
/// library rather than freshly supplied by the application itself, since
/// that library's own `VkRenderPass` handle may already have been
/// destroyed by the time this call runs (see
/// `GraphicsPipelineLibraryState::RenderTargets`'s own comment).
///
/// \p PrecomputedColorAttachmentLocations (roadmap L388), when non-null,
/// is used in place of searching \p CreateInfo.pNext for a chained
/// `VkRenderingAttachmentLocationInfo` -- the caller supplies this
/// whenever that remap was captured from a linked fragment-output-
/// interface library part rather than chained directly onto this call's
/// own \p CreateInfo, since a pure-link call's synthesized create info
/// never carries that chain forward itself; see
/// `GraphicsPipelineLibraryState::ColorAttachmentLocations`'s own
/// comment.
Expected<std::optional<GraphicsPipelineState>>
compileGraphicsPipeline(const VkGraphicsPipelineCreateInfo &CreateInfo,
                        const PhysicalDeviceInfo &DeviceInfo,
                        PipelineCache *Cache, PipelineCache &ImplicitCache,
                        bool &CacheHit,
                        bool PreRasterViewIndexIsDeviceIndex,
                        bool FragmentViewIndexIsDeviceIndex,
                        const PipelineRenderTargets *PrecomputedRenderTargets,
                        const std::vector<uint32_t>
                            *PrecomputedColorAttachmentLocations = nullptr) {
  CacheHit = false;
  if (!CreateInfo.layout)
    return createStringError(inconvertibleErrorCode(),
                             "graphics pipeline requires a VkPipelineLayout");

  GraphicsPipelineState Result;
  Result.PreRasterViewIndexIsDeviceIndex = PreRasterViewIndexIsDeviceIndex;
  Result.FragmentViewIndexIsDeviceIndex = FragmentViewIndexIsDeviceIndex;
  const VkPipelineShaderStageCreateInfo *VertexInfo = nullptr;
  const VkPipelineShaderStageCreateInfo *FragmentInfo = nullptr;
  const VkPipelineShaderStageCreateInfo *TessControlInfo = nullptr;
  const VkPipelineShaderStageCreateInfo *TessEvalInfo = nullptr;
  const VkPipelineShaderStageCreateInfo *GeometryInfo = nullptr;
  const VkPipelineShaderStageCreateInfo *MeshInfo = nullptr;
  const VkPipelineShaderStageCreateInfo *TaskInfo = nullptr;
  if (Error E = translateFixedFunctionState(
          CreateInfo, DeviceInfo, Result, VertexInfo, FragmentInfo,
          TessControlInfo, TessEvalInfo, GeometryInfo, MeshInfo, TaskInfo,
          PrecomputedRenderTargets))
    return std::move(E);

  const PipelineLayout &Layout = *fromHandle<PipelineLayout>(CreateInfo.layout);
  // (roadmap H6f) `VertexInfo` is `nullptr` for a mesh pipeline; the module
  // (and the words/entry point fed into the cache key below) follows it to
  // a null/empty state the same way `FragmentModule` already does for a
  // fragment-less pipeline.
  auto *VertexModule =
      VertexInfo ? fromHandle<ShaderModule>(VertexInfo->module) : nullptr;
  // (roadmap H2j) `FragmentInfo` is `nullptr` for a pipeline that legally
  // omitted its fragment stage; `FragmentModule` (and the words/entry point
  // fed into the cache key below) follow it to a null/empty state rather
  // than dereferencing a stage that was never named.
  auto *FragmentModule =
      FragmentInfo ? fromHandle<ShaderModule>(FragmentInfo->module) : nullptr;
  // (roadmap H4b) `TessControlInfo`/`TessEvalInfo` are `nullptr` together
  // for a pipeline with no tessellation stages; the modules (and the
  // words/entry points fed into the cache key below) follow them to a
  // null/empty state the same way.
  auto *TessControlModule =
      TessControlInfo ? fromHandle<ShaderModule>(TessControlInfo->module)
                      : nullptr;
  auto *TessEvalModule =
      TessEvalInfo ? fromHandle<ShaderModule>(TessEvalInfo->module) : nullptr;
  // (roadmap H5e) `GeometryInfo` is `nullptr` for a pipeline with no
  // geometry stage; the module (and the words/entry point fed into the
  // cache key below) follows it to a null/empty state the same way.
  auto *GeometryModule =
      GeometryInfo ? fromHandle<ShaderModule>(GeometryInfo->module) : nullptr;
  // (roadmap H6f) `MeshInfo` is `nullptr` for a "primitive" pipeline;
  // `TaskInfo` is separately `nullptr` for a mesh pipeline with no task
  // stage. Both modules (and their words/entry points fed into the cache
  // key below) follow them to a null/empty state the same way.
  auto *MeshModule =
      MeshInfo ? fromHandle<ShaderModule>(MeshInfo->module) : nullptr;
  auto *TaskModule =
      TaskInfo ? fromHandle<ShaderModule>(TaskInfo->module) : nullptr;

  // A cache key needs the whole normalized pipeline description (see
  // "Pipeline Cache" in feme/docs/FeMeVulkanDesign.md): computed here, it
  // can be checked *before* paying for stage compilation, unlike a key
  // computed from the compiled result. (roadmap H29d) A stage using inline
  // shader-module creation (`VkPipelineShaderStageCreateInfo::module ==
  // VK_NULL_HANDLE`) has no `ShaderModule` handle for `fromHandle` to
  // resolve, so its `*Module` stays null and the condition below is false
  // for that stage -- caching is simply skipped for such a pipeline rather
  // than keying on the inline `VkShaderModuleCreateInfo`'s own bytes, an
  // honest (if not maximally performant) simplification.
  std::optional<PipelineCacheKey> Key;
  if ((VertexInfo ? VertexModule : MeshModule) &&
      (!FragmentInfo || FragmentModule) &&
      (!TessControlInfo || (TessControlModule && TessEvalModule)) &&
      (!GeometryInfo || GeometryModule) && (!MeshInfo || MeshModule) &&
      (!TaskInfo || TaskModule)) {
    std::vector<uint8_t> FixedFunctionState =
        serializeFixedFunctionState(Result);
    llvm::ArrayRef<uint32_t> VertexWords =
        VertexModule ? VertexModule->words() : llvm::ArrayRef<uint32_t>();
    llvm::StringRef VertexEntry =
        VertexInfo ? (VertexInfo->pName ? VertexInfo->pName : "main")
                   : llvm::StringRef();
    llvm::ArrayRef<uint32_t> FragmentWords =
        FragmentModule ? FragmentModule->words() : llvm::ArrayRef<uint32_t>();
    llvm::StringRef FragmentEntry =
        FragmentInfo ? (FragmentInfo->pName ? FragmentInfo->pName : "main")
                     : llvm::StringRef();
    llvm::ArrayRef<uint32_t> TessControlWords =
        TessControlModule ? TessControlModule->words()
                          : llvm::ArrayRef<uint32_t>();
    llvm::StringRef TessControlEntry =
        TessControlInfo
            ? (TessControlInfo->pName ? TessControlInfo->pName : "main")
            : llvm::StringRef();
    llvm::ArrayRef<uint32_t> TessEvalWords =
        TessEvalModule ? TessEvalModule->words() : llvm::ArrayRef<uint32_t>();
    llvm::StringRef TessEvalEntry =
        TessEvalInfo ? (TessEvalInfo->pName ? TessEvalInfo->pName : "main")
                     : llvm::StringRef();
    llvm::ArrayRef<uint32_t> GeometryWords =
        GeometryModule ? GeometryModule->words() : llvm::ArrayRef<uint32_t>();
    llvm::StringRef GeometryEntry =
        GeometryInfo ? (GeometryInfo->pName ? GeometryInfo->pName : "main")
                     : llvm::StringRef();
    llvm::ArrayRef<uint32_t> MeshWords =
        MeshModule ? MeshModule->words() : llvm::ArrayRef<uint32_t>();
    llvm::StringRef MeshEntry =
        MeshInfo ? (MeshInfo->pName ? MeshInfo->pName : "main")
                 : llvm::StringRef();
    llvm::ArrayRef<uint32_t> TaskWords =
        TaskModule ? TaskModule->words() : llvm::ArrayRef<uint32_t>();
    llvm::StringRef TaskEntry =
        TaskInfo ? (TaskInfo->pName ? TaskInfo->pName : "main")
                 : llvm::StringRef();
    // (roadmap L125(o)) Each stage's own specialization data is folded into
    // the compiled code by `compileGraphicsStage` below, exactly like a
    // compute stage's; the cache key must include it too, or two pipelines
    // sharing a module/entry point but differing `VkSpecializationInfo`
    // collide on the same cached artifact. A stage with no info (a null
    // `*Info`) or a malformed `VkSpecializationInfo` (an `Expected` error,
    // which `compileGraphicsStage` will independently surface as a real
    // pipeline-creation failure once it gets there) both fall back to an
    // empty override list here -- for the error case this only means
    // caching is skipped for that malformed creation, the same honest
    // simplification already used above for an inline shader module.
    auto StageOverrides =
        [](const VkPipelineShaderStageCreateInfo *Info)
        -> SmallVector<SpecializationOverride, 4> {
      if (!Info)
        return {};
      Expected<SmallVector<SpecializationOverride, 4>> Overrides =
          buildSpecializationOverrides(Info->pSpecializationInfo);
      if (!Overrides) {
        consumeError(Overrides.takeError());
        return {};
      }
      return std::move(*Overrides);
    };
    SmallVector<SpecializationOverride, 4> VertexSpecOverrides =
        StageOverrides(VertexInfo);
    SmallVector<SpecializationOverride, 4> FragmentSpecOverrides =
        StageOverrides(FragmentInfo);
    SmallVector<SpecializationOverride, 4> TessControlSpecOverrides =
        StageOverrides(TessControlInfo);
    SmallVector<SpecializationOverride, 4> TessEvalSpecOverrides =
        StageOverrides(TessEvalInfo);
    SmallVector<SpecializationOverride, 4> GeometrySpecOverrides =
        StageOverrides(GeometryInfo);
    SmallVector<SpecializationOverride, 4> MeshSpecOverrides =
        StageOverrides(MeshInfo);
    SmallVector<SpecializationOverride, 4> TaskSpecOverrides =
        StageOverrides(TaskInfo);
    Key = computeGraphicsPipelineCacheKey(
        DeviceInfo.Properties.pipelineCacheUUID, VertexWords, VertexEntry,
        VertexSpecOverrides, FragmentWords, FragmentEntry,
        FragmentSpecOverrides, Layout.setLayouts(),
        Layout.pushConstantRanges(), FixedFunctionState, TessControlWords,
        TessControlEntry, TessControlSpecOverrides, TessEvalWords,
        TessEvalEntry, TessEvalSpecOverrides, GeometryWords, GeometryEntry,
        GeometrySpecOverrides, MeshWords, MeshEntry, MeshSpecOverrides,
        TaskWords, TaskEntry, TaskSpecOverrides);
  }

  // (roadmap L89c) The app's own cache is consulted first and is the only
  // one whose hit may be reported through
  // `VK_EXT_pipeline_creation_feedback`; the device's implicit cache backs
  // it up on every creation, including the common one that supplied no
  // cache at all. See `Device::getImplicitPipelineCache`.
  std::shared_ptr<GraphicsPipelineArtifact> Artifact =
      Key && Cache ? Cache->lookupGraphics(*Key) : nullptr;
  CacheHit = Artifact != nullptr;
  if (!Artifact && Key) {
    Artifact = ImplicitCache.lookupGraphics(*Key);
    // An implicit hit still populates the app's cache, so a later creation
    // through it reports the application-cache hit the app is entitled to
    // expect after having created one.
    if (Artifact && Cache)
      Cache->insertGraphics(*Key, Artifact);
  }
  if (!Artifact) {
    // (roadmap E9) `VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_
    // BIT`: this pipeline missed the cache (or none was given), and the
    // caller asked to be told rather than pay for a real compile here.
    // (roadmap L134(g)) Consult `VK_KHR_maintenance5`'s own flags2
    // override, not just the legacy field, per
    // `getEffectivePipelineCreateFlags`'s own comment.
    if (getEffectivePipelineCreateFlags(CreateInfo) &
        VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT)
      return std::nullopt;
    // (roadmap L387) See `validateStageInterfaces`'s own comment: this
    // pipeline's static attachment-index-to-fragment-output-location
    // remap, if any, chained onto its own create info rather than derived
    // from `Result.Attachments` (which stays attachment-index-ordered for
    // every other consumer, e.g. `ColorBlends`/`Executor.cpp`'s own
    // attachment binding).
    //
    // (roadmap L388) A library-linked pipeline's synthesized `CreateInfo`
    // never itself carries this chain forward (see
    // `PrecomputedColorAttachmentLocations`'s own comment above), so it
    // takes precedence over searching this call's own `CreateInfo.pNext`
    // when the caller supplied one.
    llvm::SmallVector<uint32_t, 4> ColorAttachmentLocations;
    if (PrecomputedColorAttachmentLocations)
      ColorAttachmentLocations.assign(
          PrecomputedColorAttachmentLocations->begin(),
          PrecomputedColorAttachmentLocations->end());
    else if (const VkRenderingAttachmentLocationInfo *LocationInfo =
                 findRenderingAttachmentLocationInfo(CreateInfo.pNext))
      // A null `pColorAttachmentLocations` means the identity mapping (no
      // remap) per the spec -- leave `ColorAttachmentLocations` empty in
      // that case (see the `L388`-era capture-side fix for the same bug).
      if (LocationInfo->pColorAttachmentLocations)
        ColorAttachmentLocations.assign(
            LocationInfo->pColorAttachmentLocations,
            LocationInfo->pColorAttachmentLocations +
                LocationInfo->colorAttachmentCount);
    Expected<std::shared_ptr<GraphicsPipelineArtifact>> Compiled =
        compileAndValidateStages(
            VertexInfo, FragmentInfo, TessControlInfo, TessEvalInfo,
            GeometryInfo, MeshInfo, TaskInfo, Layout,
            DeviceInfo.Properties.limits,
            llvm::ArrayRef(Result.Attachments),
            Result.VertexAttributes, Result.Tessellation, Result.Geometry,
            Result.Mesh, Result.Raster.DiscardEnable,
            ColorAttachmentLocations);
    if (!Compiled)
      return Compiled.takeError();
    Artifact = std::move(*Compiled);
    if (Key) {
      ImplicitCache.insertGraphics(*Key, Artifact);
      if (Cache)
        Cache->insertGraphics(*Key, Artifact);
    }
  }
  Result.Artifact = std::move(Artifact);
  // (roadmap H29o) On a cache hit `compileAndValidateStages` never ran, so
  // `Result.Tessellation`/`Geometry`/`Mesh` are still default-constructed
  // -- a geometry stage would claim a `Points` input primitive and a zero
  // `MaxOutputVertices` regardless of what it actually declared. Take them
  // from the artifact, which carries the values reflected when these same
  // modules were really compiled. Assigning unconditionally is safe on a
  // miss too: the artifact was just built from these very variables.
  Result.Tessellation = Result.Artifact->Tessellation;
  Result.Geometry = Result.Artifact->Geometry;
  Result.Mesh = Result.Artifact->Mesh;
  // (roadmap H4i) `VkTessellationDomainOrigin` is a pipeline-level create
  // parameter, not something a compiled shader's own reflection carries
  // (`compileAndValidateStages`'s `Result.Tessellation.OutputPrimitive`
  // above says nothing about it) -- and, for a cache hit, isn't repeated
  // per compile at all -- so it is applied once here, unconditionally,
  // against whatever `OutputPrimitive` this pipeline ended up with either
  // way. `CreateInfo.pTessellationState` is non-null whenever
  // `TessControlInfo` is (`translateFixedFunctionState` already required
  // it above).
  if (TessControlInfo &&
      hasLowerLeftTessellationDomainOrigin(*CreateInfo.pTessellationState))
    Result.Tessellation.OutputPrimitive =
        flipTessellationWindingForDomainOrigin(
            Result.Tessellation.OutputPrimitive);
  return Result;
}

} // namespace

namespace feme::vulkan {

/// (roadmap H29b) Deep-copies one `VkPipelineShaderStageCreateInfo` for
/// `GraphicsPipelineLibraryState`'s own `PreRasterizationStages`/
/// `FragmentStage` -- see that struct's own comment.
static GraphicsPipelineLibraryStage
captureLibraryStage(const VkPipelineShaderStageCreateInfo &Stage) {
  GraphicsPipelineLibraryStage Out;
  Out.Stage = Stage.stage;
  Out.Module = Stage.module;
  Out.Name = Stage.pName ? Stage.pName : "main";
  if (const VkSpecializationInfo *Spec = Stage.pSpecializationInfo) {
    Out.SpecMapEntries.assign(Spec->pMapEntries,
                              Spec->pMapEntries + Spec->mapEntryCount);
    const auto *Data = static_cast<const uint8_t *>(Spec->pData);
    Out.SpecData.assign(Data, Data + Spec->dataSize);
  }
  // (roadmap H29i) A null `Module` may still carry real shader code via
  // H29d's own inline-shader-module path (a chained
  // `VkShaderModuleCreateInfo`); that struct's own `pCode` needs deep
  // copying too, exactly like everything else this function captures,
  // since `Stage.pNext` need not outlive this call either. Leaving
  // `InlineModuleWords` empty when no such struct is chained (an
  // application error either way) lets the existing "null module and no
  // chained info" diagnostic fire later at link/compile time instead of
  // duplicating it here.
  if (!Out.Module) {
    for (const auto *Header =
             static_cast<const VkBaseInStructure *>(Stage.pNext);
         Header; Header = Header->pNext) {
      if (Header->sType != VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO)
        continue;
      const auto *Info =
          reinterpret_cast<const VkShaderModuleCreateInfo *>(Header);
      if (Info->codeSize != 0 && Info->codeSize % sizeof(uint32_t) == 0) {
        const auto *Code = static_cast<const uint32_t *>(Info->pCode);
        Out.InlineModuleWords.assign(Code,
                                     Code + Info->codeSize / sizeof(uint32_t));
      }
      break;
    }
  }
  return Out;
}

/// (roadmap H29n) Folds \p Child's own captured state into \p Out for every
/// `VkGraphicsPipelineLibraryFlagBitsEXT` part \p Child provides that \p Out
/// does not already provide itself, flattening a nested pipeline-library
/// tree one level at a time. `VK_EXT_graphics_pipeline_library` lets a
/// library be built by linking *other* libraries (a library create call may
/// chain its own `VkPipelineLibraryCreateInfoKHR`), and a library whose
/// parts all come from its children legitimately declares no
/// `VkGraphicsPipelineLibraryCreateInfoEXT::flags` of its own at all.
/// Since each part may be provided exactly once across a whole link, a bit
/// \p Out already has can never also be owned by a child, so "own state
/// wins" is a total order rather than a tie-break policy.
static void foldLinkedLibraryState(GraphicsPipelineLibraryState &Out,
                                   const GraphicsPipelineLibraryState &Child) {
  if (!Out.Layout)
    Out.Layout = Child.Layout;
  if (!Out.RenderPass) {
    Out.RenderPass = Child.RenderPass;
    Out.Subpass = Child.Subpass;
    Out.RenderTargets = Child.RenderTargets;
  }
  for (VkDynamicState State : Child.DynamicStates)
    if (llvm::find(Out.DynamicStates, State) == Out.DynamicStates.end())
      Out.DynamicStates.push_back(State);

  const VkGraphicsPipelineLibraryFlagsEXT New = Child.Flags & ~Out.Flags;
  if (New & VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT) {
    Out.VertexBindings = Child.VertexBindings;
    Out.VertexAttributes = Child.VertexAttributes;
    Out.InputAssembly = Child.InputAssembly;
  }
  if (New & VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT) {
    Out.PreRasterizationStages = Child.PreRasterizationStages;
    Out.Viewports = Child.Viewports;
    Out.Scissors = Child.Scissors;
    Out.ViewportState = Child.ViewportState;
    Out.RasterizationState = Child.RasterizationState;
    Out.RasterizationStream = Child.RasterizationStream;
    Out.LineRasterizationState = Child.LineRasterizationState;
    Out.TessellationState = Child.TessellationState;
    Out.TessellationDomainOrigin = Child.TessellationDomainOrigin;
  }
  if (New & VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT) {
    Out.FragmentStage = Child.FragmentStage;
    Out.DepthStencilState = Child.DepthStencilState;
  }
  if (New & VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT) {
    Out.ColorBlendAttachments = Child.ColorBlendAttachments;
    Out.ColorBlendState = Child.ColorBlendState;
    Out.ColorAttachmentFormats = Child.ColorAttachmentFormats;
    Out.RenderingCreateInfo = Child.RenderingCreateInfo;
    Out.ColorAttachmentLocations = Child.ColorAttachmentLocations;
  }
  // Multisample state is shared by the fragment-shader/fragment-output
  // parts alike, so it is not owned by a single bit and cannot be folded
  // by the `New` mask above: take a child's whenever this level has none.
  if (!Out.MultisampleState && Child.MultisampleState) {
    Out.SampleMask = Child.SampleMask;
    Out.MultisampleState = Child.MultisampleState;
  }

  Out.Flags |= Child.Flags;
}

GraphicsPipelineLibraryState captureGraphicsPipelineLibraryState(
    const VkGraphicsPipelineCreateInfo &CreateInfo,
    VkGraphicsPipelineLibraryFlagsEXT Flags) {
  GraphicsPipelineLibraryState Out;
  Out.Flags = Flags;
  Out.Layout = CreateInfo.layout;
  // (roadmap L381) Only captured when this library actually owns one of
  // the three render-pass-consuming parts -- mirroring `RenderTargets`'s
  // own gating below, and for the same reason: a part that owns none of
  // them (e.g. a vertex-input-interface-only library) may still have its
  // own `VkGraphicsPipelineCreateInfo::renderPass` populated by a caller
  // that (legally) reuses one shared, fully-populated create-info struct
  // across every library part, but that value is not this library's to
  // give -- capturing it unconditionally let a non-owning library "win"
  // `synthesizeLinkedGraphicsPipelineCreateInfo`'s own "first library
  // with a `RenderPass`" search ahead of the actual owning library, whose
  // `RenderTargets` was the only one actually computed, leaving the
  // linked pipeline's `PrecomputedRenderTargets` empty and
  // `translateFixedFunctionState` falling back to dereferencing a
  // `renderPass` handle that may by then be dangling -- exactly this
  // test file's own `LinksAfterOriginalRenderPassIsDestroyed`.
  if (Flags &
      (VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT |
       VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT |
       VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT)) {
    Out.RenderPass = CreateInfo.renderPass;
    Out.Subpass = CreateInfo.subpass;
  }
  if (const auto *DS = CreateInfo.pDynamicState)
    Out.DynamicStates.assign(DS->pDynamicStates,
                             DS->pDynamicStates + DS->dynamicStateCount);

  if (Flags & VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT) {
    if (const auto *VI = CreateInfo.pVertexInputState) {
      Out.VertexBindings.assign(VI->pVertexBindingDescriptions,
                                VI->pVertexBindingDescriptions +
                                    VI->vertexBindingDescriptionCount);
      Out.VertexAttributes.assign(VI->pVertexAttributeDescriptions,
                                  VI->pVertexAttributeDescriptions +
                                      VI->vertexAttributeDescriptionCount);
    }
    if (const auto *IA = CreateInfo.pInputAssemblyState) {
      VkPipelineInputAssemblyStateCreateInfo Copy = *IA;
      Copy.pNext = nullptr;
      Out.InputAssembly = Copy;
    }
  }

  if (Flags & VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT) {
    for (uint32_t I = 0; I != CreateInfo.stageCount; ++I)
      if (CreateInfo.pStages[I].stage != VK_SHADER_STAGE_FRAGMENT_BIT)
        Out.PreRasterizationStages.push_back(
            captureLibraryStage(CreateInfo.pStages[I]));
    if (const auto *VP = CreateInfo.pViewportState) {
      VkPipelineViewportStateCreateInfo Copy = *VP;
      if (Copy.pViewports)
        Out.Viewports.assign(Copy.pViewports,
                             Copy.pViewports + Copy.viewportCount);
      if (Copy.pScissors)
        Out.Scissors.assign(Copy.pScissors, Copy.pScissors + Copy.scissorCount);
      Copy.pNext = nullptr;
      Copy.pViewports = nullptr;
      Copy.pScissors = nullptr;
      Out.ViewportState = Copy;
    }
    if (const auto *RS = CreateInfo.pRasterizationState) {
      Out.RasterizationStream = findRasterizationStream(*RS);
      Out.LineRasterizationState = findLineRasterizationState(*RS);
      VkPipelineRasterizationStateCreateInfo Copy = *RS;
      Copy.pNext = nullptr;
      Out.RasterizationState = Copy;
    }
    if (const auto *TS = CreateInfo.pTessellationState) {
      Out.TessellationDomainOrigin = findTessellationDomainOrigin(*TS);
      VkPipelineTessellationStateCreateInfo Copy = *TS;
      Copy.pNext = nullptr;
      Out.TessellationState = Copy;
    }
  }

  if (Flags & VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT) {
    for (uint32_t I = 0; I != CreateInfo.stageCount; ++I)
      if (CreateInfo.pStages[I].stage == VK_SHADER_STAGE_FRAGMENT_BIT)
        Out.FragmentStage = captureLibraryStage(CreateInfo.pStages[I]);
    if (const auto *DS = CreateInfo.pDepthStencilState) {
      VkPipelineDepthStencilStateCreateInfo Copy = *DS;
      Copy.pNext = nullptr;
      Out.DepthStencilState = Copy;
    }
  }

  if (Flags & VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT) {
    if (const auto *CB = CreateInfo.pColorBlendState) {
      VkPipelineColorBlendStateCreateInfo Copy = *CB;
      if (Copy.pAttachments)
        Out.ColorBlendAttachments.assign(
            Copy.pAttachments, Copy.pAttachments + Copy.attachmentCount);
      Copy.pNext = nullptr;
      Copy.pAttachments = nullptr;
      Out.ColorBlendState = Copy;
    }
    // (roadmap L388) See `ColorAttachmentLocations`'s own comment: only
    // this part owns the attachment-location remap, so only this part's
    // own chained `VkRenderingAttachmentLocationInfo` is captured. Per the
    // spec, a null `pColorAttachmentLocations` means the identity mapping
    // (no remap) -- leave `ColorAttachmentLocations` empty in that case,
    // the same way its absence is already treated downstream.
    if (const VkRenderingAttachmentLocationInfo *LocationInfo =
            findRenderingAttachmentLocationInfo(CreateInfo.pNext))
      if (LocationInfo->pColorAttachmentLocations)
        Out.ColorAttachmentLocations.assign(
            LocationInfo->pColorAttachmentLocations,
            LocationInfo->pColorAttachmentLocations +
                LocationInfo->colorAttachmentCount);
    // (roadmap H29m) Only this part owns the render target's attachment
    // formats, so only this part's own chained
    // `VkPipelineRenderingCreateInfo` is captured -- see
    // `GraphicsPipelineLibraryState::RenderingCreateInfo`'s own comment for
    // why reading one from any other part would be a real bug rather than
    // merely redundant.
    if (const VkPipelineRenderingCreateInfo *RI =
            findRenderingCreateInfo(CreateInfo.pNext)) {
      VkPipelineRenderingCreateInfo Copy = *RI;
      if (Copy.pColorAttachmentFormats)
        Out.ColorAttachmentFormats.assign(Copy.pColorAttachmentFormats,
                                          Copy.pColorAttachmentFormats +
                                              Copy.colorAttachmentCount);
      Copy.pNext = nullptr;
      Copy.pColorAttachmentFormats = nullptr;
      Out.RenderingCreateInfo = Copy;
    }
  }

  // (roadmap H29b) `pMultisampleState` is shared by `FRAGMENT_SHADER_BIT`/
  // `FRAGMENT_OUTPUT_INTERFACE_BIT` alike (the spec's own "Multiple
  // Pipeline Creation" table lists it under both), so it is captured
  // whenever either bit is set rather than gated on just one.
  if ((Flags &
       (VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT |
        VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT)) &&
      CreateInfo.pMultisampleState) {
    VkPipelineMultisampleStateCreateInfo Copy = *CreateInfo.pMultisampleState;
    if (Copy.pSampleMask) {
      uint32_t MaskWords =
          (static_cast<uint32_t>(Copy.rasterizationSamples) + 31) / 32;
      Out.SampleMask.assign(Copy.pSampleMask, Copy.pSampleMask + MaskWords);
    }
    Copy.pNext = nullptr;
    Copy.pSampleMask = nullptr;
    Out.MultisampleState = Copy;
  }

  // (roadmap L381) Eagerly resolve this library's own render target shape
  // right now, while `CreateInfo.renderPass` (if any) is still guaranteed
  // valid -- see `RenderTargets`'s own comment for why a linked pipeline
  // must not defer this to link time instead. Gated on owning one of the
  // three render-pass-consuming parts (not merely on `CreateInfo.
  // renderPass` being non-null): a part that owns none of them may legally
  // chain an arbitrary/garbage render-pass-shaped `pNext` the spec
  // requires a driver to ignore outright (see `RenderingCreateInfo`'s own
  // comment on `bad_rendering_create_info`), so resolving one here for
  // such a part could itself manufacture a spurious error.
  //
  // A *second*, narrower condition further guards the dynamic-rendering
  // case specifically (`CreateInfo.renderPass == VK_NULL_HANDLE`):
  // `getRenderTargets` resolves that case by searching `CreateInfo.pNext`
  // for *any* `VkPipelineRenderingCreateInfo`, with no way to tell a
  // legitimate one (chained on the fragment-output-interface part, the
  // only part the spec actually gives ownership of it) apart from a
  // garbage one some *other* part illegally chains -- exactly
  // `IgnoresARenderingCreateInfoOnANonOutputLibrary`'s own
  // `bad_rendering_create_info` shape, which this capture call must not
  // read at all. A real `VkRenderPass` handle has no such ambiguity (only
  // one may ever be chained, and it is this library's own), so it alone
  // is resolved unconditionally; the dynamic-rendering case is narrowed
  // to only the one part actually entitled to supply it.
  if ((Flags &
       (VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT |
        VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT |
        VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT)) &&
      (CreateInfo.renderPass ||
       (Flags &
        VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT))) {
    if (Expected<PipelineRenderTargets> Targets = getRenderTargets(CreateInfo))
      Out.RenderTargets = *Targets;
    else
      consumeError(Targets.takeError());
  }

  // (roadmap H29n) This library may itself be built by linking other
  // libraries. Flatten their state in now, at capture time, so that every
  // consumer of a `GraphicsPipelineLibraryState` -- above all
  // `synthesizeLinkedGraphicsPipelineCreateInfo` -- sees one library's
  // complete subtree without having to walk a tree of its own.
  for (const auto *Next =
           static_cast<const VkBaseInStructure *>(CreateInfo.pNext);
       Next; Next = Next->pNext) {
    if (Next->sType != VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR)
      continue;
    const auto *LinkInfo =
        reinterpret_cast<const VkPipelineLibraryCreateInfoKHR *>(Next);
    for (uint32_t I = 0; I != LinkInfo->libraryCount; ++I) {
      auto *P = fromHandle<Pipeline>(LinkInfo->pLibraries[I]);
      if (P && P->kind() == Pipeline::Kind::GraphicsLibrary)
        foldLinkedLibraryState(
            Out, static_cast<const GraphicsPipelineLibrary *>(P)->state());
    }
    break;
  }

  return Out;
}

namespace {

/// (roadmap H29c) Every piece of storage a synthesized
/// `VkGraphicsPipelineCreateInfo` built by
/// `synthesizeLinkedGraphicsPipelineCreateInfo` points into. Owned by that
/// function's caller for exactly as long as the synthesized CreateInfo is
/// used (a single `compileGraphicsPipeline` call), mirroring the lifetime
/// contract a real, directly-supplied `VkGraphicsPipelineCreateInfo` and
/// everything it points to already have to satisfy for that same call.
/// `SpecInfos` is a `std::deque` (not a `std::vector`) specifically so
/// appending to it can never invalidate the address of an entry an earlier
/// `Stages` element's `pSpecializationInfo` already points to.
struct LinkedPipelineStorage {
  SmallVector<VkPipelineShaderStageCreateInfo, 4> Stages;
  SmallVector<VkDynamicState, 8> DynamicStates;
  VkPipelineDynamicStateCreateInfo DynamicStateInfo{};
  std::deque<VkSpecializationInfo> SpecInfos;
  /// (roadmap H29i) One entry per linked stage that used H29d's own
  /// inline-shader-module path; `std::deque` for the same
  /// address-stability reason `SpecInfos` is, since each entry's own
  /// `pCode` points at the *owning* `GraphicsPipelineLibraryStage`'s
  /// `InlineModuleWords` (stable for this call's duration) while the
  /// struct itself is what a `Stages` element's `pNext` points to.
  std::deque<VkShaderModuleCreateInfo> InlineModuleInfos;

  VkPipelineVertexInputStateCreateInfo VertexInputState{};
  VkPipelineInputAssemblyStateCreateInfo InputAssemblyState{};
  VkPipelineViewportStateCreateInfo ViewportState{};
  VkPipelineRasterizationStateCreateInfo RasterizationState{};
  VkPipelineTessellationStateCreateInfo TessellationState{};
  /// Re-chained onto `TessellationState.pNext` when the captured part's
  /// own `GraphicsPipelineLibraryState::TessellationDomainOrigin` is set;
  /// see that field's own comment.
  VkPipelineTessellationDomainOriginStateCreateInfo
      TessellationDomainOriginState{};
  /// (roadmap L419(s)) Re-chained onto `RasterizationState.pNext` when the
  /// captured part's own `GraphicsPipelineLibraryState::RasterizationStream`
  /// is set; mirrors `TessellationDomainOriginState` immediately above.
  VkPipelineRasterizationStateStreamCreateInfoEXT
      RasterizationStateStreamState{};
  /// (roadmap ENV6(b)) Re-chained onto `RasterizationState.pNext` (ahead of
  /// `RasterizationStateStreamState`, if both are present) when the
  /// captured part's own
  /// `GraphicsPipelineLibraryState::LineRasterizationState` is set; mirrors
  /// `RasterizationStateStreamState` immediately above.
  VkPipelineRasterizationLineStateCreateInfoKHR LineRasterizationState{};
  VkPipelineDepthStencilStateCreateInfo DepthStencilState{};
  VkPipelineColorBlendStateCreateInfo ColorBlendState{};
  VkPipelineMultisampleStateCreateInfo MultisampleState{};
  /// (roadmap H29m) Rebuilt from the fragment-output-interface library
  /// part's own captured `VkPipelineRenderingCreateInfo`, and chained onto
  /// the synthesized create info's `pNext` so `getRenderTargets` can find
  /// it. Held here rather than pointed at in the library part directly
  /// because its `pColorAttachmentFormats` must be re-aimed at that part's
  /// own owned format array.
  VkPipelineRenderingCreateInfo RenderingState{};
};

} // namespace

/// Appends one shader-stage entry to \p Storage's `Stages`, referencing \p
/// Stage's own already-owned `Name`/specialization storage directly --
/// valid for as long as the `GraphicsPipelineLibrary` object \p Stage was
/// captured from stays alive, guaranteed for the duration of the single
/// `vkCreateGraphicsPipelines` call this storage exists for.
static void addLinkedStage(LinkedPipelineStorage &Storage,
                           const GraphicsPipelineLibraryStage &Stage) {
  VkPipelineShaderStageCreateInfo Info{};
  Info.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  Info.stage = Stage.Stage;
  Info.module = Stage.Module;
  Info.pName = Stage.Name.c_str();
  // (roadmap H29i) A null `Stage.Module` may still carry real shader code
  // this library part captured from H29d's own inline-shader-module path
  // (`captureLibraryStage`'s own `InlineModuleWords`); reconstruct the
  // equivalent chained `VkShaderModuleCreateInfo` so
  // `resolveShaderStageModule` compiles it exactly as it would have from
  // the application's own (by now possibly destroyed) original chain.
  if (!Stage.Module && !Stage.InlineModuleWords.empty()) {
    VkShaderModuleCreateInfo ModuleInfo{};
    ModuleInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    ModuleInfo.codeSize = Stage.InlineModuleWords.size() * sizeof(uint32_t);
    ModuleInfo.pCode = Stage.InlineModuleWords.data();
    Storage.InlineModuleInfos.push_back(ModuleInfo);
    Info.pNext = &Storage.InlineModuleInfos.back();
  }
  if (!Stage.SpecMapEntries.empty()) {
    VkSpecializationInfo Spec{};
    Spec.mapEntryCount = static_cast<uint32_t>(Stage.SpecMapEntries.size());
    Spec.pMapEntries = Stage.SpecMapEntries.data();
    Spec.dataSize = Stage.SpecData.size();
    Spec.pData = Stage.SpecData.data();
    Storage.SpecInfos.push_back(Spec);
    Info.pSpecializationInfo = &Storage.SpecInfos.back();
  }
  Storage.Stages.push_back(Info);
}

/// Finds the linked library among \p Libraries whose own captured
/// `GraphicsPipelineLibraryState::Flags` includes \p Bit, or `nullptr` if
/// none does -- that part's state must then come directly from this
/// call's own `VkGraphicsPipelineCreateInfo` instead (the "partially
/// monolithic/partially library" mix the spec permits; see
/// `synthesizeLinkedGraphicsPipelineCreateInfo`'s own comment).
static const GraphicsPipelineLibrary *
findLinkedLibraryForBit(ArrayRef<GraphicsPipelineLibrary *> Libraries,
                        VkGraphicsPipelineLibraryFlagBitsEXT Bit) {
  for (const GraphicsPipelineLibrary *Lib : Libraries)
    if (Lib->state().Flags & Bit)
      return Lib;
  return nullptr;
}

/// (roadmap H29c) Synthesizes one complete `VkGraphicsPipelineCreateInfo`-
/// equivalent state for a non-library `vkCreateGraphicsPipelines` call
/// that links one or more `VK_EXT_graphics_pipeline_library` libraries via
/// a chained `VkPipelineLibraryCreateInfoKHR::pLibraries`, gathering each
/// of the four `VkGraphicsPipelineLibraryFlagBitsEXT` parts' state from
/// whichever linked library (roadmap H29b's own `GraphicsPipelineLibrary`
/// objects) provides it, or -- for a pipeline that is partially monolithic
/// and partially library, which the spec permits -- from \p CreateInfo's
/// own fields directly when no linked library supplies that part.
/// `PIPELINE_CONSTRUCTION_TYPE_LINK_TIME_OPTIMIZED_LIBRARY` and
/// `FAST_LINKED_LIBRARY` are treated identically: this CPU-emulated ICD
/// has no genuine fast-vs-optimized-link tradeoff for either to honor, so
/// nothing here distinguishes them. The caller passes the result to the
/// existing, unmodified `compileGraphicsPipeline`, exactly as it already
/// does for a directly-supplied monolithic `VkGraphicsPipelineCreateInfo`.
///
/// The returned `VkGraphicsPipelineCreateInfo`'s pointers reference only
/// \p Storage (owned by the caller for the scope of a single
/// `compileGraphicsPipeline` call) and each linked library's own already-
/// owned state (valid for as long as that pipeline handle exists,
/// guaranteed for the duration of this call) -- never \p CreateInfo's own
/// pointers reinterpreted into longer-lived storage, so nothing here
/// depends on \p CreateInfo outliving this function beyond its own,
/// already-existing lifetime guarantee.
///
/// \p PreRasterViewIndexIsDeviceIndex/\p FragmentViewIndexIsDeviceIndex
/// (roadmap L110) are out-parameters, not part of the synthesized
/// `VkGraphicsPipelineCreateInfo` itself (there is no single field for
/// them in real Vulkan -- `VK_PIPELINE_CREATE_VIEW_INDEX_FROM_DEVICE_
/// INDEX_BIT` is a per-library-part creation flag, resolved here to
/// whichever library provided each of the pre-rasterization/fragment-
/// shader parts, falling back to \p CreateInfo's own flags for a part
/// not supplied by any linked library).
///
/// \p PrecomputedRenderTargets (roadmap L381) is set whenever `RenderPass`/
/// `Subpass` above were inherited from a linked library rather than
/// \p CreateInfo's own fields -- the caller must then pass it through to
/// `compileGraphicsPipeline` instead of letting it recompute the render
/// target shape from the (possibly already-destroyed) `VkRenderPass`
/// handle this function put into the synthesized `renderPass` field; see
/// `GraphicsPipelineLibraryState::RenderTargets`'s own comment.
///
/// \p PrecomputedColorAttachmentLocations (roadmap L388) is set whenever
/// the linked fragment-output-interface library part captured its own
/// `VkRenderingAttachmentLocationInfo` -- the synthesized `CreateInfo`
/// this function returns never itself carries that chain forward (CTS
/// chains it onto the owning library part's own create info, never onto
/// a pure-link call's), so the caller must pass this through to
/// `compileGraphicsPipeline` in place of its own
/// `findRenderingAttachmentLocationInfo(CreateInfo.pNext)` search, which
/// would otherwise always come up empty for a linked pipeline; see
/// `GraphicsPipelineLibraryState::ColorAttachmentLocations`'s own comment.
static Expected<VkGraphicsPipelineCreateInfo>
synthesizeLinkedGraphicsPipelineCreateInfo(
    const VkGraphicsPipelineCreateInfo &CreateInfo,
    ArrayRef<VkPipeline> LibraryHandles, LinkedPipelineStorage &Storage,
    bool &PreRasterViewIndexIsDeviceIndex,
    bool &FragmentViewIndexIsDeviceIndex,
    std::optional<PipelineRenderTargets> &PrecomputedRenderTargets,
    std::optional<std::vector<uint32_t>> &PrecomputedColorAttachmentLocations) {
  SmallVector<GraphicsPipelineLibrary *, 4> Libraries;
  for (VkPipeline Handle : LibraryHandles) {
    auto *P = fromHandle<Pipeline>(Handle);
    if (!P || P->kind() != Pipeline::Kind::GraphicsLibrary)
      return createStringError(
          inconvertibleErrorCode(),
          "VkPipelineLibraryCreateInfoKHR::pLibraries must each name a "
          "VK_EXT_graphics_pipeline_library pipeline library");
    Libraries.push_back(static_cast<GraphicsPipelineLibrary *>(P));
  }

  VkGraphicsPipelineCreateInfo Result{};
  Result.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  // (roadmap L134(g)) `Result` itself never carries a chained
  // `VkPipelineCreateFlags2CreateInfo` (nothing downstream of this
  // synthesis point looks for one), so resolve `CreateInfo`'s own
  // flags2-vs-legacy value once here and store the *effective* result --
  // every bit this file currently interprets fits within the legacy
  // field's 32 bits, so this truncation loses nothing any call site
  // reads today.
  Result.flags =
      static_cast<VkPipelineCreateFlags>(getEffectivePipelineCreateFlags(CreateInfo));

  // Layout/RenderPass/Subpass are shared by every part per the spec's own
  // "Multiple Pipeline Creation" table; prefer this call's own value when
  // it supplies one non-null, since the final link is the one call that
  // must name the pipeline's real, complete VkPipelineLayout regardless of
  // which parts came from libraries -- falling back to a linked library's
  // own captured value only covers a pure-link call that supplies none of
  // its own state directly.
  //
  // RenderPass/Subpass get the opposite precedence: whichever linked
  // library supplies one of the three RenderPass-consuming parts (pre-
  // rasterization shaders, fragment shader, fragment output interface) is
  // always authoritative for it, never this call's own `CreateInfo.
  // renderPass` -- unlike `layout`, whose handle stays live for as long as
  // the pipeline that names it exists, a `VkRenderPass` is explicitly
  // permitted to be destroyed as soon as every library/pipeline that needs
  // it has been built (see "Render Pass Compatibility"), which a pure-link
  // call like this one always runs after. `CreateInfo.renderPass` here is
  // not a *fresh* value in that case -- it is merely whatever stale handle
  // a test harness's own internal state tracking happened to still be
  // carrying from an earlier per-library setup call -- so trusting it
  // unconditionally re-dereferences an already-destroyed `VkRenderPass`
  // via `getRenderTargets` below (`dEQP-VK.pipeline.fast_linked_library.
  // misc.compatible_render_pass`/`pipeline_library.misc.
  // compatible_render_pass`'s own genuine `SIGSEGV`, which destroys the
  // original render pass once every library needing it has been built,
  // and links against a *different*, merely format-compatible one for the
  // final executable pipeline). `CreateInfo.renderPass` is only trusted
  // when no linked library supplies any of those three parts -- i.e. this
  // call is itself directly supplying all of them, the one case the
  // comment above already covers for `layout`.
  constexpr VkGraphicsPipelineLibraryFlagsEXT RenderPassOwningParts =
      VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT |
      VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT |
      VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT;
  VkGraphicsPipelineLibraryFlagsEXT LibraryProvidedParts = 0;
  for (const GraphicsPipelineLibrary *Lib : Libraries)
    LibraryProvidedParts |= Lib->state().Flags;

  Result.layout = CreateInfo.layout;
  if (!(LibraryProvidedParts & RenderPassOwningParts)) {
    Result.renderPass = CreateInfo.renderPass;
    Result.subpass = CreateInfo.subpass;
  }
  auto addDynamicStates = [&](const VkPipelineDynamicStateCreateInfo *Info) {
    if (!Info)
      return;
    for (uint32_t I = 0; I != Info->dynamicStateCount; ++I)
      if (llvm::find(Storage.DynamicStates, Info->pDynamicStates[I]) ==
          Storage.DynamicStates.end())
        Storage.DynamicStates.push_back(Info->pDynamicStates[I]);
  };
  addDynamicStates(CreateInfo.pDynamicState);
  for (const GraphicsPipelineLibrary *Lib : Libraries) {
    if (!Result.layout)
      Result.layout = Lib->state().Layout;
    // (roadmap L249) `Subpass` is meaningless without the `RenderPass` it
    // names, so it must be inherited from the very same library
    // `RenderPass` was, in the same step -- not merely defaulted from
    // `CreateInfo.subpass` above, which a pure-link call (no state of its
    // own) always zero-initializes to `0` regardless of which subpass its
    // linked libraries actually named. Leaving this unpaired left a
    // linked pipeline bound to any subpass other than `0` silently
    // re-resolving `getRenderTargets` against subpass `0`'s own
    // attachment counts instead
    // (`dEQP-VK.pipeline.fast_linked_library.depth.depth_only.
    // subpasses_postpass`'s own genuine `DeviceLost`, a depth-only
    // subpass 1 pipeline linked against a render pass whose subpass 0 has
    // a real color attachment).
    if (!Result.renderPass) {
      Result.renderPass = Lib->state().RenderPass;
      Result.subpass = Lib->state().Subpass;
      // (roadmap L381) This library is the authoritative source for the
      // render target shape too, not just the raw handle -- see
      // `PrecomputedRenderTargets`'s own comment above.
      PrecomputedRenderTargets = Lib->state().RenderTargets;
    }
    for (VkDynamicState State : Lib->state().DynamicStates)
      if (llvm::find(Storage.DynamicStates, State) ==
          Storage.DynamicStates.end())
        Storage.DynamicStates.push_back(State);
  }
  if (!Storage.DynamicStates.empty()) {
    Storage.DynamicStateInfo.sType =
        VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    Storage.DynamicStateInfo.dynamicStateCount =
        static_cast<uint32_t>(Storage.DynamicStates.size());
    Storage.DynamicStateInfo.pDynamicStates = Storage.DynamicStates.data();
    Result.pDynamicState = &Storage.DynamicStateInfo;
  }

  // Vertex input interface.
  if (const GraphicsPipelineLibrary *Lib = findLinkedLibraryForBit(
          Libraries,
          VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT)) {
    const GraphicsPipelineLibraryState &S = Lib->state();
    Storage.VertexInputState.sType =
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    Storage.VertexInputState.vertexBindingDescriptionCount =
        static_cast<uint32_t>(S.VertexBindings.size());
    Storage.VertexInputState.pVertexBindingDescriptions =
        S.VertexBindings.empty() ? nullptr : S.VertexBindings.data();
    Storage.VertexInputState.vertexAttributeDescriptionCount =
        static_cast<uint32_t>(S.VertexAttributes.size());
    Storage.VertexInputState.pVertexAttributeDescriptions =
        S.VertexAttributes.empty() ? nullptr : S.VertexAttributes.data();
    Result.pVertexInputState = &Storage.VertexInputState;
    if (S.InputAssembly) {
      Storage.InputAssemblyState = *S.InputAssembly;
      Result.pInputAssemblyState = &Storage.InputAssemblyState;
    }
  } else {
    Result.pVertexInputState = CreateInfo.pVertexInputState;
    Result.pInputAssemblyState = CreateInfo.pInputAssemblyState;
  }

  // Pre-rasterization shaders.
  if (const GraphicsPipelineLibrary *Lib = findLinkedLibraryForBit(
          Libraries,
          VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT)) {
    const GraphicsPipelineLibraryState &S = Lib->state();
    for (const GraphicsPipelineLibraryStage &Stage : S.PreRasterizationStages)
      addLinkedStage(Storage, Stage);
    if (S.ViewportState) {
      Storage.ViewportState = *S.ViewportState;
      Storage.ViewportState.viewportCount =
          static_cast<uint32_t>(S.Viewports.size());
      Storage.ViewportState.pViewports =
          S.Viewports.empty() ? nullptr : S.Viewports.data();
      Storage.ViewportState.scissorCount =
          static_cast<uint32_t>(S.Scissors.size());
      Storage.ViewportState.pScissors =
          S.Scissors.empty() ? nullptr : S.Scissors.data();
      Result.pViewportState = &Storage.ViewportState;
    }
    if (S.RasterizationState) {
      Storage.RasterizationState = *S.RasterizationState;
      // (roadmap L419(s)) Re-chain this part's own captured rasterization
      // stream, same reasoning and shape as `TessellationDomainOrigin`'s
      // own re-chain just below: `captureGraphicsPipelineLibraryState`
      // nulled out `RasterizationState.pNext` when it deep-copied this
      // part's `VkPipelineRasterizationStateCreateInfo`, so a chained
      // `VkPipelineRasterizationStateStreamCreateInfoEXT` naming a
      // non-zero stream would otherwise be silently lost once linked,
      // leaving `translateRasterState`'s own `pNext` walk with nothing to
      // find and `RasterState::RasterizationStream` stuck at its default
      // (stream 0) for every `VK_EXT_graphics_pipeline_library`-
      // constructed pipeline.
      //
      // (roadmap ENV6(b)) Likewise re-chain this part's own captured
      // `VkPipelineRasterizationLineStateCreateInfoKHR`, for the same
      // reason and against the same loss -- without it, every
      // `VK_EXT_graphics_pipeline_library`-constructed pipeline whose
      // pre-rasterization-shaders part requested a non-default line
      // rasterization mode or stipple pattern silently lost it once
      // linked. Both structs may be chained at once, so build the list
      // explicitly (via `pNext`'s own `void*` type, rather than
      // `VkBaseOutStructure*`, which would cast away `pNext`'s `const`)
      // rather than having each independently overwrite
      // `RasterizationState.pNext`.
      Storage.RasterizationState.pNext = nullptr;
      const void **NextSlot = &Storage.RasterizationState.pNext;
      if (S.LineRasterizationState) {
        Storage.LineRasterizationState = *S.LineRasterizationState;
        Storage.LineRasterizationState.pNext = nullptr;
        *NextSlot = &Storage.LineRasterizationState;
        NextSlot = &Storage.LineRasterizationState.pNext;
      }
      if (S.RasterizationStream) {
        Storage.RasterizationStateStreamState.sType =
            VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_STREAM_CREATE_INFO_EXT;
        Storage.RasterizationStateStreamState.rasterizationStream =
            *S.RasterizationStream;
        *NextSlot = &Storage.RasterizationStateStreamState;
      }
      Result.pRasterizationState = &Storage.RasterizationState;
    }
    if (S.TessellationState) {
      Storage.TessellationState = *S.TessellationState;
      // (roadmap L340) Re-chain this part's own captured domain origin,
      // lost from `TessellationState` itself when it was captured (see
      // `GraphicsPipelineLibraryState::TessellationDomainOrigin`'s own
      // comment) -- without this, a pre-rasterization-shaders library
      // part created with a non-default `VkPipelineTessellationDomain
      // OriginStateCreateInfo` silently reverts to the spec's default
      // (`UPPER_LEFT`) once linked into a full pipeline.
      if (S.TessellationDomainOrigin) {
        Storage.TessellationDomainOriginState.sType =
            VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_DOMAIN_ORIGIN_STATE_CREATE_INFO;
        Storage.TessellationDomainOriginState.domainOrigin =
            *S.TessellationDomainOrigin;
        Storage.TessellationState.pNext =
            &Storage.TessellationDomainOriginState;
      }
      Result.pTessellationState = &Storage.TessellationState;
    }
    // (roadmap L110) This part's own creation-time flags -- not
    // `CreateInfo.flags` (the top-level link call's own flags, which
    // never carries this bit for a pipeline that is fully split into
    // libraries) -- are what
    // `VK_PIPELINE_CREATE_VIEW_INDEX_FROM_DEVICE_INDEX_BIT` was actually
    // set on for this stage group.
    PreRasterViewIndexIsDeviceIndex =
        (Lib->createFlags() &
         VK_PIPELINE_CREATE_VIEW_INDEX_FROM_DEVICE_INDEX_BIT) != 0;
  } else {
    for (uint32_t I = 0; I != CreateInfo.stageCount; ++I)
      if (CreateInfo.pStages[I].stage != VK_SHADER_STAGE_FRAGMENT_BIT)
        Storage.Stages.push_back(CreateInfo.pStages[I]);
    Result.pViewportState = CreateInfo.pViewportState;
    Result.pRasterizationState = CreateInfo.pRasterizationState;
    Result.pTessellationState = CreateInfo.pTessellationState;
    PreRasterViewIndexIsDeviceIndex =
        (getEffectivePipelineCreateFlags(CreateInfo) &
         VK_PIPELINE_CREATE_VIEW_INDEX_FROM_DEVICE_INDEX_BIT) != 0;
  }

  // Fragment shader.
  const GraphicsPipelineLibrary *FragLib = findLinkedLibraryForBit(
      Libraries, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT);
  if (FragLib) {
    const GraphicsPipelineLibraryState &S = FragLib->state();
    if (S.FragmentStage)
      addLinkedStage(Storage, *S.FragmentStage);
    if (S.DepthStencilState) {
      Storage.DepthStencilState = *S.DepthStencilState;
      Result.pDepthStencilState = &Storage.DepthStencilState;
    }
    // (roadmap L110) Same reasoning as the pre-rasterization group above,
    // for the fragment-shader library part's own flags.
    FragmentViewIndexIsDeviceIndex =
        (FragLib->createFlags() &
         VK_PIPELINE_CREATE_VIEW_INDEX_FROM_DEVICE_INDEX_BIT) != 0;
  } else {
    for (uint32_t I = 0; I != CreateInfo.stageCount; ++I)
      if (CreateInfo.pStages[I].stage == VK_SHADER_STAGE_FRAGMENT_BIT)
        Storage.Stages.push_back(CreateInfo.pStages[I]);
    Result.pDepthStencilState = CreateInfo.pDepthStencilState;
    FragmentViewIndexIsDeviceIndex =
        (getEffectivePipelineCreateFlags(CreateInfo) &
         VK_PIPELINE_CREATE_VIEW_INDEX_FROM_DEVICE_INDEX_BIT) != 0;
  }

  // Fragment output interface.
  const GraphicsPipelineLibrary *OutLib = findLinkedLibraryForBit(
      Libraries,
      VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT);
  if (OutLib) {
    const GraphicsPipelineLibraryState &S = OutLib->state();
    if (S.ColorBlendState) {
      Storage.ColorBlendState = *S.ColorBlendState;
      Storage.ColorBlendState.attachmentCount =
          static_cast<uint32_t>(S.ColorBlendAttachments.size());
      Storage.ColorBlendState.pAttachments =
          S.ColorBlendAttachments.empty() ? nullptr
                                          : S.ColorBlendAttachments.data();
      Result.pColorBlendState = &Storage.ColorBlendState;
    }
    // (roadmap H29m) Re-chain this part's own captured
    // `VkPipelineRenderingCreateInfo`, the dynamic-rendering counterpart of
    // the `RenderPass` handle merged above. Without this a linked pipeline
    // whose render target was declared only through dynamic rendering
    // reaches `getRenderTargets` with neither a render pass nor a rendering
    // create info and is rejected outright, even though the
    // fragment-output-interface part named its formats perfectly well.
    if (S.RenderingCreateInfo) {
      Storage.RenderingState = *S.RenderingCreateInfo;
      Storage.RenderingState.colorAttachmentCount =
          static_cast<uint32_t>(S.ColorAttachmentFormats.size());
      Storage.RenderingState.pColorAttachmentFormats =
          S.ColorAttachmentFormats.empty() ? nullptr
                                           : S.ColorAttachmentFormats.data();
      Result.pNext = &Storage.RenderingState;
    }
    // (roadmap L388) This library is the authoritative source for the
    // attachment-location remap too -- see
    // `PrecomputedColorAttachmentLocations`'s own comment above.
    if (!S.ColorAttachmentLocations.empty())
      PrecomputedColorAttachmentLocations = S.ColorAttachmentLocations;
  } else {
    Result.pColorBlendState = CreateInfo.pColorBlendState;
  }

  // Multisample state is shared by the fragment-shader/fragment-output-
  // interface parts alike (same spec table); prefer whichever of the two
  // linked libraries actually captured one, falling back to this call's
  // own directly-supplied state when neither did.
  const GraphicsPipelineLibrary *MultisampleLib =
      (FragLib && FragLib->state().MultisampleState) ? FragLib
      : (OutLib && OutLib->state().MultisampleState) ? OutLib
                                                     : nullptr;
  if (MultisampleLib) {
    const GraphicsPipelineLibraryState &S = MultisampleLib->state();
    Storage.MultisampleState = *S.MultisampleState;
    Storage.MultisampleState.pSampleMask =
        S.SampleMask.empty() ? nullptr : S.SampleMask.data();
    Result.pMultisampleState = &Storage.MultisampleState;
  } else {
    Result.pMultisampleState = CreateInfo.pMultisampleState;
  }

  Result.stageCount = static_cast<uint32_t>(Storage.Stages.size());
  Result.pStages = Storage.Stages.empty() ? nullptr : Storage.Stages.data();
  return Result;
}

feme::graphics::GraphicsPipeline GraphicsPipeline::buildExecutorPipeline(
    const DynamicGraphicsState &Dynamic) const {
  feme::graphics::StencilState ResolvedStencil = State.Stencil;
  feme::graphics::StencilFaceState *Resolved[2] = {&ResolvedStencil.Front,
                                                   &ResolvedStencil.Back};
  for (unsigned I = 0; I != 2; ++I) {
    if (isDynamic(DynamicStateStencilReference))
      Resolved[I]->Reference =
          static_cast<uint8_t>(Dynamic.StencilReference[I]);
    if (isDynamic(DynamicStateStencilCompareMask))
      Resolved[I]->CompareMask =
          static_cast<uint8_t>(Dynamic.StencilCompareMask[I]);
    if (isDynamic(DynamicStateStencilWriteMask))
      Resolved[I]->WriteMask =
          static_cast<uint8_t>(Dynamic.StencilWriteMask[I]);
    if (isDynamic(DynamicStateStencilOp)) {
      const DynamicGraphicsState::StencilOpState &Op = Dynamic.StencilOps[I];
      Resolved[I]->FailOp = Op.FailOp;
      Resolved[I]->PassOp = Op.PassOp;
      Resolved[I]->DepthFailOp = Op.DepthFailOp;
      Resolved[I]->Compare = Op.Compare;
    }
  }
  if (isDynamic(DynamicStateStencilTestEnable))
    ResolvedStencil.TestEnable = Dynamic.StencilTestEnable;

  feme::graphics::RasterState ResolvedRaster = State.Raster;
  if (isDynamic(DynamicStateCullMode))
    ResolvedRaster.Cull = Dynamic.Cull;
  if (isDynamic(DynamicStateFrontFace))
    ResolvedRaster.Front = Dynamic.Front;
  if (isDynamic(DynamicStateLineWidth))
    ResolvedRaster.LineWidth = Dynamic.LineWidth;
  if (isDynamic(DynamicStateLineStipple)) {
    ResolvedRaster.StippleFactor = Dynamic.StippleFactor;
    ResolvedRaster.StipplePattern = Dynamic.StipplePattern;
  }
  if (isDynamic(DynamicStateDepthBiasEnable))
    ResolvedRaster.DepthBiasEnable = Dynamic.DepthBiasEnable;
  if (isDynamic(DynamicStateRasterizerDiscardEnable))
    ResolvedRaster.DiscardEnable = Dynamic.RasterizerDiscardEnable;
  // (roadmap H7d) `VK_DYNAMIC_STATE_DEPTH_BIAS`: like `LineWidth` above,
  // this is `RasterState::DepthBiasEnable`'s own static path made dynamic,
  // not a new feature.
  if (isDynamic(DynamicStateDepthBias)) {
    ResolvedRaster.DepthBiasConstantFactor = Dynamic.DepthBiasConstantFactor;
    ResolvedRaster.DepthBiasClamp = Dynamic.DepthBiasClamp;
    ResolvedRaster.DepthBiasSlopeFactor = Dynamic.DepthBiasSlopeFactor;
  }

  feme::graphics::DepthState ResolvedDepth = State.Depth;
  if (isDynamic(DynamicStateDepthTestEnable))
    ResolvedDepth.TestEnable = Dynamic.DepthTestEnable;
  if (isDynamic(DynamicStateDepthWriteEnable))
    ResolvedDepth.WriteEnable = Dynamic.DepthWriteEnable;
  if (isDynamic(DynamicStateDepthCompareOp))
    ResolvedDepth.Compare = Dynamic.DepthCompare;
  // (roadmap H7d) `Dynamic.DepthBoundsTestEnable` is now consulted for
  // real: `translateDepthStencilState` leaves `State.Depth.BoundsTestEnable`
  // at its default (`false`) whenever this state is dynamic, exactly like
  // `DepthCompareOp`'s own `CompareDynamic` handling above.
  if (isDynamic(DynamicStateDepthBoundsTestEnable))
    ResolvedDepth.BoundsTestEnable = Dynamic.DepthBoundsTestEnable;
  if (isDynamic(DynamicStateDepthBounds)) {
    ResolvedDepth.MinDepthBounds = Dynamic.MinDepthBounds;
    ResolvedDepth.MaxDepthBounds = Dynamic.MaxDepthBounds;
  }

  feme::graphics::PrimitiveTopology ResolvedTopology =
      (isDynamic(DynamicStatePrimitiveTopology) && Dynamic.Topology)
          ? *Dynamic.Topology
          : State.Topology;

  feme::graphics::GraphicsPipeline Result(
      State.Artifact->VertexStage, State.Artifact->FragmentStage,
      ResolvedTopology, ResolvedRaster, ResolvedDepth,
      feme::graphics::BlendMode::Replace, State.SampleCount, State.Attachments,
      ResolvedStencil, State.ColorBlends, State.LogicOpEnable, State.Logic,
      isDynamic(DynamicStateBlendConstants) ? Dynamic.BlendConstants
                                            : State.BlendConstants,
      isDynamic(DynamicStatePrimitiveRestartEnable)
          ? Dynamic.PrimitiveRestartEnable
          : State.PrimitiveRestartEnable,
      State.SampleShadingEnable,
      State.AlphaToOneEnable, State.AlphaToCoverageEnable,
      State.PreRasterViewIndexIsDeviceIndex,
      State.FragmentViewIndexIsDeviceIndex);
  // (roadmap L113) A static `VkSampleMask` narrows per-sample coverage
  // exactly like the fragment shader's own `gl_SampleMask` output.
  Result.setSampleMask(State.SampleMask);
  // (roadmap H4b) `Artifact->HullStage` is set exactly when this pipeline
  // declared tessellation stages (see `compileAndValidateStages`'s own
  // comment); `PatchConstantStage`/`DomainStage` are always set alongside
  // it, and `State.Tessellation` was filled in and validated there too.
  if (State.Artifact->HullStage)
    Result.setTessellationStages(
        State.Artifact->HullStage, State.Artifact->PatchConstantStage,
        State.Artifact->DomainStage, State.Tessellation);
  // (roadmap H5e) `Artifact->GeometryStage` is set exactly when this
  // pipeline declared a geometry stage (see `compileAndValidateStages`'s
  // own comment), and `State.Geometry` was filled in and validated there
  // too.
  if (State.Artifact->GeometryStage)
    Result.setGeometryStage(State.Artifact->GeometryStage, State.Geometry);
  // (roadmap H6f) `Artifact->MeshStage` is set exactly when this pipeline
  // is a mesh pipeline (see `compileAndValidateStages`'s own comment), and
  // `State.Mesh` was filled in and validated there too. `Artifact->
  // TaskStage` is separately optional even for a mesh pipeline (a mesh
  // shader may be dispatched with no task stage driving it).
  // `MaxMeshWorkGroupCount`/`MaxMeshWorkGroupTotalCount` and their task
  // counterparts are this ICD's own honest, enforced dispatch ceilings
  // (`GraphicsPipeline.h`'s own comment), advertised verbatim by
  // `VkPhysicalDeviceMeshShaderPropertiesEXT` (`EntryPoints.cpp`) so the
  // two can never disagree.
  if (State.Artifact->MeshStage)
    Result.setMeshStage(
        State.Artifact->TaskStage, State.Artifact->MeshStage, State.Mesh,
        feme::graphics::AmplificationDispatchLimits{MaxMeshWorkGroupCount,
                                                    MaxMeshWorkGroupTotalCount},
        feme::graphics::AmplificationDispatchLimits{MaxTaskWorkGroupCount,
                                                    MaxTaskWorkGroupTotalCount},
        MaxTaskPayloadBytes);
  return Result;
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreateGraphicsPipelines(
    VkDevice device, VkPipelineCache pipelineCache, uint32_t createInfoCount,
    const VkGraphicsPipelineCreateInfo *pCreateInfos,
    const VkAllocationCallbacks *pAllocator, VkPipeline *pPipelines) {
  // (Roadmap L418) Times this whole call -- shader translation/
  // compilation plus every cache lookup/insert -- as one phase for a
  // slow CTS case's own profiling breakdown; see PhaseTiming.h.
  feme::vulkan::ScopedPhaseTimer PhaseTimer(
      feme::vulkan::Phase::PipelineCompile);
  const PhysicalDeviceInfo &DeviceInfo =
      fromHandle<Device>(device)->getPhysicalDevice().getInfo();
  auto *Cache =
      pipelineCache ? fromHandle<PipelineCache>(pipelineCache) : nullptr;
  // (roadmap L89c) Consulted whether or not the app supplied a cache.
  PipelineCache &ImplicitCache =
      fromHandle<Device>(device)->getImplicitPipelineCache();
  Allocator Alloc(pAllocator);

  VkResult Result = VK_SUCCESS;
  for (uint32_t I = 0; I != createInfoCount; ++I) {
    pPipelines[I] = VK_NULL_HANDLE;
    // (roadmap L134(g)) `VK_KHR_maintenance5`'s flags2 override, resolved
    // once per call and used everywhere this loop body would otherwise
    // read `pCreateInfos[I].flags` directly -- see
    // `getEffectivePipelineCreateFlags`'s own comment.
    VkPipelineCreateFlags2 EffectiveFlags =
        getEffectivePipelineCreateFlags(pCreateInfos[I]);
    // (roadmap L241) `VK_PIPELINE_CREATE_EARLY_RETURN_ON_FAILURE_BIT`: see
    // the identical lambda's own comment in `vkCreateComputePipelines`
    // (Pipeline.cpp) -- shared behavior, not sharable code, since each
    // function's own failure sites differ.
    auto FailBatch = [&](VkResult FailureResult) -> bool {
      if (Result == VK_SUCCESS || FailureResult != VK_PIPELINE_COMPILE_REQUIRED)
        Result = FailureResult;
      if (EffectiveFlags & VK_PIPELINE_CREATE_2_EARLY_RETURN_ON_FAILURE_BIT) {
        for (uint32_t J = I; J != createInfoCount; ++J)
          pPipelines[J] = VK_NULL_HANDLE;
        return true;
      }
      return false;
    };
    // (roadmap H29b) `VK_PIPELINE_CREATE_LIBRARY_BIT_KHR` marks this call
    // as creating a `VK_EXT_graphics_pipeline_library` pipeline library
    // rather than a complete, executable pipeline: capture whichever
    // `VkGraphicsPipelineLibraryCreateInfoEXT::flags` parts this call
    // provides (deep-copied, since `pCreateInfos[I]` need not outlive this
    // call) into a `GraphicsPipelineLibrary` object instead of running the
    // full `compileGraphicsPipeline` path below, which requires a
    // pipeline's *complete* state to be present all at once. Not yet
    // linkable into anything executable (roadmap H29c); still safe to
    // recognize unconditionally the same way every other H21-series
    // "decoder complete but unwired" struct was, since the extension
    // itself stays unadvertised (H29a) regardless of what this call
    // recognizes.
    if (EffectiveFlags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) {
      VkGraphicsPipelineLibraryFlagsEXT LibraryFlags = 0;
      for (const auto *Next =
               static_cast<const VkBaseInStructure *>(pCreateInfos[I].pNext);
           Next; Next = Next->pNext) {
        if (Next->sType !=
            VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT)
          continue;
        LibraryFlags =
            reinterpret_cast<const VkGraphicsPipelineLibraryCreateInfoEXT *>(
                Next)
                ->flags;
        break;
      }
      fillPipelineCreationFeedback(pCreateInfos[I].pNext,
                                   pCreateInfos[I].stageCount,
                                   /*CacheHit=*/false);
      GraphicsPipelineLibrary *Obj = Alloc.create<GraphicsPipelineLibrary>(
          VK_SYSTEM_ALLOCATION_SCOPE_OBJECT,
          captureGraphicsPipelineLibraryState(pCreateInfos[I], LibraryFlags),
          static_cast<VkPipelineCreateFlags>(EffectiveFlags));
      if (!Obj) {
        if (FailBatch(VK_ERROR_OUT_OF_HOST_MEMORY))
          return Result;
        continue;
      }
      pPipelines[I] = toHandle<VkPipeline>(static_cast<Pipeline *>(Obj));
      continue;
    }
    // (roadmap H29c) A non-library call may chain a
    // `VkPipelineLibraryCreateInfoKHR` naming one or more of roadmap
    // H29b's own `GraphicsPipelineLibrary` objects to link against,
    // instead of (or alongside) supplying every part's state directly.
    // `LinkedInfo`'s own storage must outlive the `compileGraphicsPipeline`
    // call below, so both live in this same loop iteration's scope.
    const VkPipelineLibraryCreateInfoKHR *LinkInfo = nullptr;
    for (const auto *Next =
             static_cast<const VkBaseInStructure *>(pCreateInfos[I].pNext);
         Next; Next = Next->pNext) {
      if (Next->sType != VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR)
        continue;
      LinkInfo = reinterpret_cast<const VkPipelineLibraryCreateInfoKHR *>(Next);
      break;
    }
    LinkedPipelineStorage LinkedStorage;
    VkGraphicsPipelineCreateInfo LinkedInfo{};
    const VkGraphicsPipelineCreateInfo *EffectiveInfo = &pCreateInfos[I];
    // (roadmap L110) Resolved per stage group below -- either directly
    // from this call's own flags (a monolithic pipeline, or a pipeline
    // with no linked library at all), or per-library-part when a
    // `VkPipelineLibraryCreateInfoKHR` links one or more `VK_EXT_graphics_
    // pipeline_library` parts (see `synthesizeLinkedGraphicsPipelineCreateInfo`'s
    // own comment).
    bool PreRasterViewIndexIsDeviceIndex =
        (EffectiveFlags &
         VK_PIPELINE_CREATE_VIEW_INDEX_FROM_DEVICE_INDEX_BIT) != 0;
    bool FragmentViewIndexIsDeviceIndex = PreRasterViewIndexIsDeviceIndex;
    std::optional<PipelineRenderTargets> PrecomputedRenderTargets;
    std::optional<std::vector<uint32_t>> PrecomputedColorAttachmentLocations;
    if (LinkInfo && LinkInfo->libraryCount != 0) {
      Expected<VkGraphicsPipelineCreateInfo> Synthesized =
          synthesizeLinkedGraphicsPipelineCreateInfo(
              pCreateInfos[I],
              ArrayRef(LinkInfo->pLibraries, LinkInfo->libraryCount),
              LinkedStorage, PreRasterViewIndexIsDeviceIndex,
              FragmentViewIndexIsDeviceIndex, PrecomputedRenderTargets,
              PrecomputedColorAttachmentLocations);
      if (!Synthesized) {
        logCreationFailure(Synthesized.takeError(),
                           "vkCreateGraphicsPipelines");
        if (FailBatch(VK_ERROR_INITIALIZATION_FAILED))
          return Result;
        continue;
      }
      LinkedInfo = *Synthesized;
      EffectiveInfo = &LinkedInfo;
    }
    bool CacheHit = false;
    Expected<std::optional<GraphicsPipelineState>> Compiled =
        compileGraphicsPipeline(*EffectiveInfo, DeviceInfo, Cache,
                                ImplicitCache, CacheHit,
                                PreRasterViewIndexIsDeviceIndex,
                                FragmentViewIndexIsDeviceIndex,
                                PrecomputedRenderTargets ? &*PrecomputedRenderTargets
                                                         : nullptr,
                                PrecomputedColorAttachmentLocations
                                    ? &*PrecomputedColorAttachmentLocations
                                    : nullptr);
    if (!Compiled) {
      logCreationFailure(Compiled.takeError(), "vkCreateGraphicsPipelines");
      if (FailBatch(VK_ERROR_INITIALIZATION_FAILED))
        return Result;
      continue;
    }
    if (!*Compiled) {
      // (roadmap E9) A cache miss with
      // `VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT` set --
      // see `compileGraphicsPipeline`'s own comment. Not an error a more
      // severe one (a real compile failure, or out-of-memory below) should
      // ever be masked by.
      if (FailBatch(VK_PIPELINE_COMPILE_REQUIRED))
        return Result;
      continue;
    }
    // (roadmap E19) `VK_EXT_pipeline_creation_feedback`: one feedback slot
    // per `pStages` entry.
    fillPipelineCreationFeedback(pCreateInfos[I].pNext,
                                 pCreateInfos[I].stageCount, CacheHit);
    GraphicsPipeline *Obj = Alloc.create<GraphicsPipeline>(
        VK_SYSTEM_ALLOCATION_SCOPE_OBJECT, std::move(**Compiled),
        static_cast<VkPipelineCreateFlags>(EffectiveFlags));
    if (!Obj) {
      if (FailBatch(VK_ERROR_OUT_OF_HOST_MEMORY))
        return Result;
      continue;
    }
    pPipelines[I] = toHandle<VkPipeline>(static_cast<Pipeline *>(Obj));
  }
  return Result;
}

} // namespace feme::vulkan
