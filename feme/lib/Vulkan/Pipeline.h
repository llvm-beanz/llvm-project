//===- Pipeline.h - Shader module / pipeline layout / pipeline -*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The shader/pipeline object model (see "Object Model" and "Shader and
// Pipeline Compilation" in feme/docs/FeMeVulkanDesign.md): `VkShaderModule`
// (owned SPIR-V words), `VkPipelineLayout` (an ordered list of
// `VkDescriptorSetLayout`s -- push constants are still V3), and `VkPipeline`
// (a compiled compute kernel).
//
//===----------------------------------------------------------------------===//

#ifndef FEME_LIB_VULKAN_PIPELINE_H
#define FEME_LIB_VULKAN_PIPELINE_H

#include "Descriptor.h"
#include "ExecutionLifetime.h"
#include "GroupSize.h"

#include "feme/Core/ShaderStage.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/thread.h"

#include <vulkan/vulkan_core.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace llvm {
class Module;
} // namespace llvm

namespace feme {
class Context;
class Module;
namespace cpu {
class CompiledStage;
struct ResourceInfo;
} // namespace cpu
} // namespace feme

namespace feme::vulkan {

struct PhysicalDeviceInfo;

/// A `VkShaderModule`: a validated, owned copy of the application's SPIR-V
/// words (see "Input and specialization": "`vkCreateShaderModule` copies
/// the SPIR-V and performs cheap structural checks").
class ShaderModule {
public:
  explicit ShaderModule(std::vector<uint32_t> Words)
      : Words(std::move(Words)) {}

  llvm::ArrayRef<uint32_t> words() const { return Words; }

private:
  std::vector<uint32_t> Words;
};

/// Resolves \p StageInfo's shader module for compilation, honoring
/// `VK_EXT_graphics_pipeline_library`'s inline shader-module creation
/// (roadmap H29d): a null `StageInfo.module` with a chained
/// `VkShaderModuleCreateInfo` in `StageInfo.pNext` compiles an equivalent
/// in-memory `ShaderModule` without requiring a separate
/// `vkCreateShaderModule` call, exactly as if the application had made one
/// -- legal for *any* pipeline stage once the extension is enabled, not
/// just a graphics-pipeline-library part. On success, returns a pointer to
/// the resolved module: either \p StageInfo.module's own handle (unowned;
/// the application's `VkShaderModule` object outlives this call), or
/// \p InlineStorage (freshly populated and owned by the caller) when the
/// inline path is taken. Callers must keep \p InlineStorage alive for
/// exactly as long as the returned pointer is used. Shared by the compute
/// (`compileComputePipeline`, Pipeline.cpp) and graphics
/// (`compileGraphicsStage`/`validateMeshOrTaskGroupSize`,
/// GraphicsPipeline.cpp) stage-compilation paths.
llvm::Expected<const ShaderModule *>
resolveShaderStageModule(const VkPipelineShaderStageCreateInfo &StageInfo,
                         std::unique_ptr<ShaderModule> &InlineStorage);

/// A `VkPipelineLayout`: an ordered list of `VkDescriptorSetLayout`s, plus
/// the declared push-constant ranges (V3: "map Vulkan push constants onto
/// [FeMe root constants]", see "Descriptor Model" in
/// feme/docs/FeMeVulkanDesign.md) -- see the file comment. A (descriptor
/// set, binding) identity is exactly `feme::cpu::BoundResourceRange`'s
/// `(Space, BaseRegister)`, with `Space` equal to the set's index in this
/// list, so no translation table is needed between the two -- see
/// `compileComputePipeline`'s use of this list to validate a shader's
/// bound-resource requirements against it.
///
/// Stores a deep copy of each `VkDescriptorSetLayout`'s bindings (roadmap
/// L305), not the handle's own `DescriptorSetLayout *`: per spec, an
/// application may call `vkDestroyDescriptorSetLayout` immediately after
/// `vkCreatePipelineLayout` returns (the layout object itself need not
/// outlive pipeline-layout creation), so retaining the original pointer
/// would dangle by the time a later `vkCreateComputePipelines`/
/// `vkCreateGraphicsPipelines` call walked `setLayouts()` --
/// `dEQP-VK.api.descriptor_set.descriptor_set_layout_lifetime.*` exercises
/// exactly this sequence and crashed before this fix.
class PipelineLayout {
public:
  PipelineLayout(std::vector<std::optional<DescriptorSetLayout>> SetLayouts,
                 std::vector<VkPushConstantRange> PushConstantRanges)
      : OwnedSetLayouts(std::move(SetLayouts)),
        PushConstantRanges(std::move(PushConstantRanges)) {
    SetLayoutPtrs.reserve(OwnedSetLayouts.size());
    for (const std::optional<DescriptorSetLayout> &Layout : OwnedSetLayouts)
      SetLayoutPtrs.push_back(Layout ? &*Layout : nullptr);
  }

  llvm::ArrayRef<const DescriptorSetLayout *> setLayouts() const {
    return SetLayoutPtrs;
  }
  llvm::ArrayRef<VkPushConstantRange> pushConstantRanges() const {
    return PushConstantRanges;
  }

private:
  /// This layout's own copy of every set's bindings; `std::nullopt` for an
  /// unused set (`VK_NULL_HANDLE`, see "Descriptor Model"'s independent-sets
  /// note). Declared before `SetLayoutPtrs` so it is fully constructed
  /// first -- `SetLayoutPtrs`' entries point into it.
  std::vector<std::optional<DescriptorSetLayout>> OwnedSetLayouts;
  /// One pointer per `OwnedSetLayouts` entry (or null), rebuilt once in the
  /// constructor so `setLayouts()` can keep returning a flat
  /// `ArrayRef<const DescriptorSetLayout *>` -- every existing consumer
  /// (`hashSetLayoutsAndPushConstants`, `validateBoundRanges`,
  /// `patchUnboundedResourceRanges`) stays unchanged.
  std::vector<const DescriptorSetLayout *> SetLayoutPtrs;
  std::vector<VkPushConstantRange> PushConstantRanges;
};

/// The shareable, compiled part of a `VkPipeline` compute pipeline: the
/// `feme::Context` its compiled code was JIT-ed into (so the code, and the
/// `llvm::LLVMContext` behind it, stay alive as long as anything references
/// this artifact) and the compiled kernel itself. Factored out of
/// `ComputePipeline` (V4) so a `PipelineCache` hit can share one already-
/// compiled artifact between multiple `VkPipeline` handles instead of
/// recompiling -- see PipelineCache.h.
struct CachedPipelineArtifact {
  std::unique_ptr<feme::Context> Ctx;
  std::unique_ptr<feme::cpu::CompiledStage> Stage;
};

/// (roadmap F10) One `VkPipelineRobustnessCreateInfo`'s four per-binding-
/// class fields, recorded verbatim -- like `Pipeline::createFlags()` -- for
/// whichever of a pipeline's own `pNext` chain or (taking precedence, per
/// the extension's own spec text: "If `VkPipelineRobustnessCreateInfo` is
/// specified for both a pipeline and a pipeline stage, the ... pipeline
/// stage will take precedence") an individual stage's own chain named one.
/// Every field defaults to `..._DEVICE_DEFAULT`, matching an application
/// that never chains this struct at all.
///
/// Not yet consulted for any behavioral difference: this ICD's actual
/// bounds checking is already unconditionally at least as strong as
/// `..._ROBUST_BUFFER_ACCESS`/`..._ROBUST_IMAGE_ACCESS` regardless of what
/// a pipeline requests here (see `PhysicalDeviceInfo.cpp`'s
/// `robustBufferAccess` comment, `Executor.cpp`'s vertex-attribute fetch,
/// and this row's own `VkPhysicalDevicePipelineRobustnessProperties` case
/// in EntryPoints.cpp), so honoring a weaker request -- even
/// `..._DISABLED` -- with a strictly stronger, still-conformant guarantee
/// is always legal.
struct PipelineRobustness {
  VkPipelineRobustnessBufferBehavior StorageBuffers =
      VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DEVICE_DEFAULT;
  VkPipelineRobustnessBufferBehavior UniformBuffers =
      VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DEVICE_DEFAULT;
  VkPipelineRobustnessBufferBehavior VertexInputs =
      VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DEVICE_DEFAULT;
  VkPipelineRobustnessImageBehavior Images =
      VK_PIPELINE_ROBUSTNESS_IMAGE_BEHAVIOR_DEVICE_DEFAULT;
};

/// Resolves the effective `PipelineRobustness` for one pipeline stage from
/// \p PipelinePNext (a `VkGraphicsPipelineCreateInfo`/
/// `VkComputePipelineCreateInfo::pNext`) and \p StagePNext (that stage's
/// own `VkPipelineShaderStageCreateInfo::pNext`, precedence per the file
/// comment above on `PipelineRobustness`). Fails if either chain names an
/// out-of-range `VkPipelineRobustnessBufferBehavior`/
/// `VkPipelineRobustnessImageBehavior` value, matching this codebase's
/// existing "malformed input fails cleanly" convention (see
/// `buildSpecializationOverrides`'s own comment in Pipeline.cpp).
llvm::Expected<PipelineRobustness>
resolvePipelineRobustness(const void *PipelinePNext, const void *StagePNext);

/// The common base of every `VkPipeline` object, so the single Vulkan
/// handle type can carry either bind point (V6 adds the graphics one) and
/// `vkDestroyPipeline` can free either without knowing which it holds.
class Pipeline : public PendingExecutionRefCounted {
public:
  enum class Kind : uint8_t {
    Compute,
    Graphics,
    /// (roadmap H29b) A `VK_EXT_graphics_pipeline_library` pipeline
    /// library: one or more of the four `VkGraphicsPipelineLibraryFlag
    /// BitsEXT` parts' own deep-copied create-info state, captured but not
    /// yet compiled or linkable into anything executable (see
    /// `GraphicsPipeline.h`'s `GraphicsPipelineLibrary`). Never a legal
    /// `vkCmdBindPipeline` target -- see that command's own guard in
    /// `CommandBuffer.cpp`.
    GraphicsLibrary,
    /// (roadmap J6) A `VK_KHR_ray_tracing_pipeline` pipeline
    /// (RayTracingPipeline.h).
    RayTracing,
    /// A ray tracing pipeline created with
    /// `VK_PIPELINE_CREATE_LIBRARY_BIT_KHR`: linkable and queryable for
    /// group handles, never bindable.
    RayTracingLibrary,
  };

  explicit Pipeline(Kind PipelineKind, VkPipelineCreateFlags CreateFlags = 0)
      : PipelineKind(PipelineKind), CreateFlags(CreateFlags) {}
  virtual ~Pipeline();

  Kind kind() const { return PipelineKind; }

  /// (roadmap F9) `VkPipelineCreateInfo::flags` (or the equivalent field of
  /// its `VkComputePipelineCreateInfo`/`VkGraphicsPipelineCreateInfo`
  /// subtype), recorded verbatim at creation. Currently only consulted for
  /// `VK_EXT_pipeline_protected_access`'s two restriction bits (see
  /// `vkCmdBindPipeline` in CommandBuffer.cpp), but kept generic (not a
  /// dedicated bool) since it is a property of every `VkPipeline`, not just
  /// a graphics or compute one.
  VkPipelineCreateFlags createFlags() const { return CreateFlags; }

private:
  Kind PipelineKind;
  VkPipelineCreateFlags CreateFlags;
};

/// A `VkPipeline` compute pipeline: a handle sharing ownership of a
/// `CachedPipelineArtifact` -- see "Compilation flow": "the JIT-compiled
/// code object and the `llvm::LLVMContext` behind it stay alive as long as
/// the `VkPipeline` does" (true of every handle sharing the artifact, not
/// just the first one compiled).
class ComputePipeline : public Pipeline {
public:
  explicit ComputePipeline(std::shared_ptr<CachedPipelineArtifact> Artifact,
                           VkPipelineCreateFlags CreateFlags = 0,
                           PipelineRobustness Robustness = {})
      : Pipeline(Kind::Compute, CreateFlags), Artifact(std::move(Artifact)),
        Robustness(Robustness) {}

  feme::cpu::CompiledStage &getStage() const { return *Artifact->Stage; }

  /// (roadmap F10) This pipeline's resolved `PipelineRobustness` -- see
  /// that struct's own comment.
  const PipelineRobustness &robustness() const { return Robustness; }

private:
  std::shared_ptr<CachedPipelineArtifact> Artifact;
  PipelineRobustness Robustness;
};

/// Imports \p Words (a `VkShaderModule`'s SPIR-V) into \p Ctx and translates
/// it to LLVM IR, normalizing away the module-level attributes SPIR-V import
/// leaves that have no meaning to `feme::cpu`'s JIT. Shared by the compute
/// and graphics pipeline compilation paths (see "Compilation flow" in
/// feme/docs/FeMeVulkanDesign.md).
llvm::Expected<feme::Module> importShaderModule(feme::Context &Ctx,
                                                llvm::ArrayRef<uint32_t> Words);

/// Stack reserved for compiling one shader stage. LLVM's optimizer and code
/// generator recurse along long def-use chains (e.g. the thousand-element
/// vectors of a 32x32 cooperative matrix) and can need several MB, but
/// `vkCreate*Pipelines` may be called on an application thread with only
/// the platform default (1MB on Windows).
constexpr unsigned CompileStackSize = 16 * 1024 * 1024;

/// Runs \p Compile (a `feme::cpu::CompiledStage::create` call) on a fresh
/// thread with `CompileStackSize` of stack, blocking until it returns.
template <typename Fn>
auto runOnCompileStack(Fn &&Compile) -> decltype(Compile()) {
  std::optional<decltype(Compile())> Result;
  llvm::thread Compiler(std::optional<unsigned>(CompileStackSize),
                        [&] { Result.emplace(Compile()); });
  Compiler.join();
  return std::move(*Result);
}

/// (roadmap L12c) Resolves every unbounded (SPIR-V `RuntimeDescriptorArray`,
/// i.e. `spirv.rtarray`-shaped) resource-handle declaration in \p M against
/// \p Layout before compilation, so `feme::cpu::SPIRVResourceLoweringPass`
/// -- which requires a resource range's element count to already be a
/// compile-time constant, see that pass's own `collectHandles` comment --
/// never has to special-case one. An `llvm.spv.resource.handlefrombinding`
/// call's range-size operand (its 3rd) is `0` exactly when the shader's own
/// SPIR-V type left the array length unbounded (see
/// `getArrayedResourceCount` in SPIRVToLLVMPatterns.cpp); this rewrites that
/// operand in place to the matching (descriptor set, binding)'s declared
/// `DescriptorSetLayoutBinding::Count` in \p Layout -- the array's real
/// maximum length, chosen by the application when it built the pipeline
/// layout -- if \p Layout declares one. A `handlefrombinding` call whose
/// (set, binding) is not declared by \p Layout at all is left unpatched
/// (still `0`), so `feme::cpu` still rejects it exactly as it does today:
/// the shader references a binding this pipeline's layout does not provide,
/// which is a real, reportable pipeline-creation error, not something this
/// rewrite can silently resolve. Shared by the compute and graphics pipeline
/// compilation paths.
void patchUnboundedResourceRanges(llvm::Module &M, const PipelineLayout &Layout);

/// (roadmap L134(g)/L241) `VK_KHR_maintenance5`'s `VkPipelineCreateFlags2
/// CreateInfo` (chained onto a pipeline create-info struct's own `pNext`)
/// widened-flags override -- see its definition in Pipeline.cpp for the
/// full doc comment. Shared by `vkCreateComputePipelines` (this file's own
/// `Pipeline.cpp`) and `vkCreateGraphicsPipelines`
/// (`GraphicsPipeline.cpp`'s own `getEffectivePipelineCreateFlags`
/// overload, taking a `VkGraphicsPipelineCreateInfo` directly, forwards
/// here).
VkPipelineCreateFlags2 resolvePipelineCreateFlags2(VkPipelineCreateFlags Flags,
                                                   const void *pNext);

/// Builds the `GroupSize.h` override list from \p Info
/// (`VkSpecializationInfo`), validating every map entry's `(offset, size)`
/// against the supplied data blob before reading it. Shared by the compute
/// (`compileComputePipeline`) and graphics (`compileGraphicsStage`,
/// roadmap H74) stage-compilation paths -- see its definition in
/// Pipeline.cpp for the full doc comment.
llvm::Expected<llvm::SmallVector<SpecializationOverride, 4>>
buildSpecializationOverrides(const VkSpecializationInfo *Info);

/// Whether \p Layout's push-constant ranges visible to \p StageFlags fully
/// cover `[RootConstantMinOffset, RootConstantSize)` with no gap -- see
/// "Descriptor Model": "reject a shader whose accessed range is not fully
/// covered by a range declared in the layout with the [shader] stage bit
/// set". \p RootConstantMinOffset (roadmap H6u) is the lowest byte the
/// shader's own reflected access actually reaches -- nonzero exactly when a
/// SPIR-V push-constant block declares a nonzero leading
/// `layout(offset=N)` (a real, legal shape whenever multiple stages share
/// one push-constant block, each stage reading only its own, increasing-
/// offset portion) -- so bytes below it, which the shader never reads, do
/// not need to be covered by any range visible to \p StageFlags at all; see
/// `feme::cpu::ResourceInfo::RootConstantMinOffset`'s own comment.
bool pushConstantsCoverRootConstantSize(const PipelineLayout &Layout,
                                        uint32_t RootConstantSize,
                                        uint32_t RootConstantMinOffset,
                                        uint32_t MaxPushConstantsSize,
                                        VkShaderStageFlags StageFlags);

/// Checks that every bound range \p Info reports has a compatible binding in
/// \p Layout's descriptor set layouts: the same (set, binding) identity, a
/// descriptor type of the matching class, and a declared array big enough to
/// cover the shader's range. Shared by compute and graphics pipeline
/// creation.
llvm::Error validateBoundRanges(const feme::cpu::ResourceInfo &Info,
                                const PipelineLayout &Layout);

/// Fills a `VkPipelineCreationFeedbackCreateInfo` chained onto \p pNext (if
/// any), for `VK_EXT_pipeline_creation_feedback`/its core-1.3 promotion
/// (roadmap E19). This ICD has no real per-stage compile-timing
/// instrumentation, so every `duration` is honestly reported as `0` rather
/// than a fabricated estimate; `VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT` is
/// always set (a pipeline that reaches this call always finished
/// successfully -- an error return skips it entirely), with
/// `VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT` added
/// when \p CacheHit reflects a `VkPipelineCache` hit. \p StageCount is
/// `VkGraphicsPipelineCreateInfo::stageCount` (one call per stage) or `1`
/// for a compute pipeline's single stage; a chained
/// `pipelineStageCreationFeedbackCount` that disagrees with it is clamped
/// to the smaller of the two, matching the specification's own "must be
/// stageCount" requirement being an application bug this ICD survives
/// rather than crashes on.
void fillPipelineCreationFeedback(const void *pNext, uint32_t StageCount,
                                  bool CacheHit);

} // namespace feme::vulkan

#endif // FEME_LIB_VULKAN_PIPELINE_H
