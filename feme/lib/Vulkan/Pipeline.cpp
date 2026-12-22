//===- Pipeline.cpp - Shader module / pipeline layout / pipeline ---------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Pipeline.h"
#include "Descriptor.h"
#include "Diagnostics.h"
#include "GroupSize.h"
#include "SpecializationPatch.h"
#include "Icd.h"
#include "Objects.h"
#include "PhaseTiming.h"
#include "PipelineCache.h"

#include "feme/Core/Context.h"
#include "feme/Core/Module.h"
#include "feme/Import/SPIRV/SPIRVImporter.h"
#include "feme/Target/CPU/CompiledStage.h"
#include "feme/Target/CPU/JITEngine.h"
#include "feme/Target/CPU/ResourceInfo.h"
#include "feme/Translate/SPIRV/SPIRVToLLVMTranslator.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/ScalarEvolutionExpressions.h"
#include "llvm/Analysis/TargetLibraryInfo.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/IntrinsicsSPIRV.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/MemoryBufferRef.h"
#include "llvm/TargetParser/Triple.h"
#include "llvm/Transforms/Utils/PromoteMemToReg.h"

#include <algorithm>
#include <cassert>
#include <cstring>

using namespace feme::vulkan;
using namespace llvm;

namespace {

/// Clears the module-level attributes SPIR-V import/translation leaves
/// that have no meaning to `feme::cpu`'s JIT -- the same normalization
/// `feme-run`'s `clearHostAgnosticMetadata` applies (see that tool's own
/// comment): the FeMe CPU target compiles against the host, not whatever
/// SPIR-V's own addressing-model-derived triple happened to be.
///
/// (Roadmap H82) Unlike `feme-run`'s own helper, this module's `DataLayout`
/// is deliberately left untouched here (only its target triple/module
/// flags are cleared): `feme::graphics::CanonicalizeStagePass`, which runs
/// on this same module shortly after import (`GraphicsPipeline.cpp`'s
/// `compileGraphicsStage`, then again from `feme::cpu::runPipeline`),
/// resolves each stage-IO struct member's byte offset (baked into a
/// SPIR-V-derived `getelementptr` using *this* `DataLayout`, by
/// `SPIRVToLLVMTranslator`'s own SPIR-V-triple-derived one --
/// see `setTargetAttributes`, ConvertSPIRVToLLVMPass.cpp) back to its
/// declared `SignatureElement` via `DL.getStructLayout(...)
/// ->getElementContainingOffset(...)`. Replacing that `DataLayout` with a
/// *different* one before `CanonicalizeStagePass` runs (this function
/// used to reset it to an empty, default one) re-derives those same
/// offsets against different (or, for the empty case, alignment-free)
/// struct-layout math than what actually produced them, silently
/// misresolving any alignment-sensitive stage-IO shape (e.g. a
/// `struct { float; vec3; float; }`-shaped `PerPrimitiveEXT` interface
/// block) onto the wrong `SignatureElement`, and surfacing later,
/// confusingly, as `ValidateStagePass`'s own "component ... is out of
/// range" diagnostic. `feme::cpu::runPipeline` is responsible for
/// substituting the real host `DataLayout` once `CanonicalizeStagePass`/
/// `ValidateStagePass` have both finished consuming this one (see its own
/// comment), before anything past that point -- `feme::cpu::PreparePass`,
/// codegen, and JIT linking against `libFeMeRuntimeCPU` -- runs.
void clearHostAgnosticMetadata(llvm::Module &M) {
  M.setTargetTriple(llvm::Triple());
  if (NamedMDNode *ModuleFlags = M.getNamedMetadata("llvm.module.flags"))
    M.eraseNamedMetadata(ModuleFlags);
}

} // namespace

namespace feme::vulkan {

/// (roadmap L134(g)/L241) `VK_KHR_maintenance5`'s `VkPipelineCreateFlags2
/// CreateInfo` (chained onto a pipeline create-info struct's own `pNext`)
/// supersedes that same struct's own legacy 32-bit `flags` field whenever
/// present -- the whole point of the newer, 64-bit `VkPipelineCreateFlags2`
/// type this extension introduces is to let an application populate the
/// wider field once `flags` itself runs out of room, with `flags` then
/// free to hold any legacy-compatible/placeholder value (real CTS
/// coverage, `dEQP-VK.draw.*.basic_draw.misc.maintenance5`, deliberately
/// sets `flags` to `VK_PIPELINE_CREATE_LIBRARY_BIT_KHR` -- a value that
/// would otherwise wrongly divert a graphics pipeline into
/// `vkCreateGraphicsPipelines`'s own pipeline-library branch -- while
/// chaining the *real* `VK_PIPELINE_CREATE_2_ALLOW_DERIVATIVES_BIT_KHR` via
/// this struct). Takes \p Flags/\p pNext directly (rather than a specific
/// `VkGraphicsPipelineCreateInfo`/`VkComputePipelineCreateInfo`) so both
/// `vkCreateComputePipelines` (this file) and `vkCreateGraphicsPipelines`
/// (`GraphicsPipeline.cpp`, whose own `getEffectivePipelineCreateFlags`
/// overload, taking a `VkGraphicsPipelineCreateInfo`, forwards here) share
/// one implementation.
/// Returns \p Flags, widened, when no such struct is chained.
VkPipelineCreateFlags2 resolvePipelineCreateFlags2(VkPipelineCreateFlags Flags,
                                                   const void *pNext) {
  for (const auto *Next = static_cast<const VkBaseInStructure *>(pNext); Next;
       Next = Next->pNext) {
    if (Next->sType != VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO)
      continue;
    return reinterpret_cast<const VkPipelineCreateFlags2CreateInfo *>(Next)
        ->flags;
  }
  return static_cast<VkPipelineCreateFlags2>(Flags);
}

/// Builds the `GroupSize.h` override list from \p Info
/// (`VkSpecializationInfo`), validating every map entry's `(offset, size)`
/// against the supplied data blob before reading it (see "Error Handling
/// and Security": malformed/hostile sizes must fail cleanly, not read out
/// of bounds). A map entry's `size` matches the host-side C type of the
/// specialization constant it overrides (e.g. 2 bytes for an `int16_t`/
/// `uint16_t` spec constant, 4 for `int32_t`/`float`/`VkBool32`), so an
/// entry smaller than `sizeof(uint32_t)` is zero-extended into \p Value's
/// low bytes rather than skipped -- every `SpecializationOverride::Value`
/// this file and `SpecializationPatch.cpp` consume is always a single
/// native-endian 32-bit word (matching `OpSpecConstant`'s own one-word
/// literal encoding for any scalar type that fits in 32 bits, see
/// SpecializationPatch.h's own file comment for this narrowed scope), so
/// reading fewer than 4 bytes still produces the right value as long as
/// the unread high bytes are zero. An entry larger than `sizeof(uint32_t)`
/// (e.g. a 64-bit spec constant) only has its first word read, matching
/// this same 32-bit-only scope; `resolveComputeGroupSize`/
/// `patchSpecializationConstants` only ever consult an override for a
/// `SpecId` they actually depend on, so an override that's only partially
/// read but never consulted is harmless.
Expected<SmallVector<SpecializationOverride, 4>>
buildSpecializationOverrides(const VkSpecializationInfo *Info) {
  SmallVector<SpecializationOverride, 4> Overrides;
  if (!Info)
    return Overrides;
  const auto *Data = static_cast<const uint8_t *>(Info->pData);
  for (uint32_t I = 0; I != Info->mapEntryCount; ++I) {
    const VkSpecializationMapEntry &Entry = Info->pMapEntries[I];
    if (Entry.offset > Info->dataSize ||
        Entry.size > Info->dataSize - Entry.offset)
      return createStringError(inconvertibleErrorCode(),
                               "VkSpecializationMapEntry %u is out of bounds "
                               "of its VkSpecializationInfo::dataSize",
                               I);
    uint32_t Value = 0;
    std::memcpy(&Value, Data + Entry.offset,
                std::min<size_t>(Entry.size, sizeof(uint32_t)));
    Overrides.push_back(SpecializationOverride{Entry.constantID, Value});
  }
  return Overrides;
}

} // namespace feme::vulkan

namespace {

/// The explicit subgroup size a `VkPipelineShaderStageRequiredSubgroupSize
/// CreateInfo` chained onto \p Next requests (roadmap E7,
/// `VK_EXT_subgroup_size_control`/`subgroupSizeControl`), or 0 if none is
/// chained -- the same "0 resolves from the shader/host, else forces this
/// value" convention `feme::cpu::JITOptions::WaveSize` already uses.
uint32_t findRequiredSubgroupSize(const void *Next) {
  for (const auto *Header = static_cast<const VkBaseInStructure *>(Next);
       Header; Header = Header->pNext)
    if (Header->sType ==
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO)
      return reinterpret_cast<
                 const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo *>(
                 Header)
          ->requiredSubgroupSize;
  return 0;
}

/// The `VkPipelineRobustnessCreateInfo` chained onto \p Next, or `nullptr`
/// if none is -- the same pNext-walk shape `findRequiredSubgroupSize` above
/// uses.
const VkPipelineRobustnessCreateInfo *
findPipelineRobustnessCreateInfo(const void *Next) {
  for (const auto *Header = static_cast<const VkBaseInStructure *>(Next);
       Header; Header = Header->pNext)
    if (Header->sType == VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO)
      return reinterpret_cast<const VkPipelineRobustnessCreateInfo *>(Header);
  return nullptr;
}

/// (roadmap H29d) The `VkShaderModuleCreateInfo` chained onto \p Next, or
/// `nullptr` if none is -- the same pNext-walk shape `findRequiredSubgroup
/// Size`/`findPipelineRobustnessCreateInfo` above use. A
/// `VkPipelineShaderStageCreateInfo` with a null `module` chains this
/// struct instead once `VK_EXT_graphics_pipeline_library` legalizes
/// compiling a shader directly at pipeline-creation time.
const VkShaderModuleCreateInfo *findShaderModuleCreateInfo(const void *Next) {
  for (const auto *Header = static_cast<const VkBaseInStructure *>(Next);
       Header; Header = Header->pNext)
    if (Header->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO)
      return reinterpret_cast<const VkShaderModuleCreateInfo *>(Header);
  return nullptr;
}

/// Validates and copies \p Info's SPIR-V words -- the same check
/// `vkCreateShaderModule` has always applied (`codeSize` must be nonzero
/// and a multiple of 4, per the spec's own requirement on that field),
/// factored out so `resolveShaderStageModule`'s (roadmap H29d) inline-
/// module path can share it instead of duplicating the copy/validate
/// logic.
Expected<std::vector<uint32_t>>
copyShaderModuleWords(const VkShaderModuleCreateInfo &Info) {
  if (Info.codeSize == 0 || Info.codeSize % sizeof(uint32_t) != 0)
    return createStringError(inconvertibleErrorCode(),
                             "VkShaderModuleCreateInfo::codeSize must be "
                             "nonzero and a multiple of 4");
  std::vector<uint32_t> Words(Info.codeSize / sizeof(uint32_t));
  std::memcpy(Words.data(), Info.pCode, Info.codeSize);
  return Words;
}

bool isValidRobustnessBufferBehavior(VkPipelineRobustnessBufferBehavior V) {
  switch (V) {
  case VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DEVICE_DEFAULT:
  case VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED:
  case VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS:
  case VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_2:
    return true;
  default:
    return false;
  }
}

bool isValidRobustnessImageBehavior(VkPipelineRobustnessImageBehavior V) {
  switch (V) {
  case VK_PIPELINE_ROBUSTNESS_IMAGE_BEHAVIOR_DEVICE_DEFAULT:
  case VK_PIPELINE_ROBUSTNESS_IMAGE_BEHAVIOR_DISABLED:
  case VK_PIPELINE_ROBUSTNESS_IMAGE_BEHAVIOR_ROBUST_IMAGE_ACCESS:
  case VK_PIPELINE_ROBUSTNESS_IMAGE_BEHAVIOR_ROBUST_IMAGE_ACCESS_2:
    return true;
  default:
    return false;
  }
}

} // namespace

namespace feme::vulkan {

llvm::Expected<PipelineRobustness>
resolvePipelineRobustness(const void *PipelinePNext, const void *StagePNext) {
  const VkPipelineRobustnessCreateInfo *Info =
      findPipelineRobustnessCreateInfo(StagePNext);
  if (!Info)
    Info = findPipelineRobustnessCreateInfo(PipelinePNext);
  if (!Info)
    return PipelineRobustness{};
  if (!isValidRobustnessBufferBehavior(Info->storageBuffers) ||
      !isValidRobustnessBufferBehavior(Info->uniformBuffers) ||
      !isValidRobustnessBufferBehavior(Info->vertexInputs) ||
      !isValidRobustnessImageBehavior(Info->images))
    return createStringError(
        inconvertibleErrorCode(),
        "VkPipelineRobustnessCreateInfo names an out-of-range "
        "VkPipelineRobustnessBufferBehavior/VkPipelineRobustnessImageBehavior "
        "value");
  PipelineRobustness Result;
  Result.StorageBuffers = Info->storageBuffers;
  Result.UniformBuffers = Info->uniformBuffers;
  Result.VertexInputs = Info->vertexInputs;
  Result.Images = Info->images;
  return Result;
}

llvm::Expected<const ShaderModule *>
resolveShaderStageModule(const VkPipelineShaderStageCreateInfo &StageInfo,
                         std::unique_ptr<ShaderModule> &InlineStorage) {
  if (StageInfo.module)
    return fromHandle<ShaderModule>(StageInfo.module);

  // (roadmap H29d) `VK_EXT_graphics_pipeline_library` legalizes a null
  // `module` with a chained `VkShaderModuleCreateInfo` instead -- compile
  // it the same way `vkCreateShaderModule` would, but without a separate
  // `VkShaderModule` object for the application to manage.
  const VkShaderModuleCreateInfo *Info =
      findShaderModuleCreateInfo(StageInfo.pNext);
  if (!Info)
    return createStringError(
        inconvertibleErrorCode(),
        "pipeline stage has a null VkShaderModule and no chained "
        "VkShaderModuleCreateInfo to compile inline");
  Expected<std::vector<uint32_t>> Words = copyShaderModuleWords(*Info);
  if (!Words)
    return Words.takeError();
  InlineStorage = std::make_unique<ShaderModule>(std::move(*Words));
  return InlineStorage.get();
}

void fillPipelineCreationFeedback(const void *pNext, uint32_t StageCount,
                                  bool CacheHit) {
  for (const auto *Header = static_cast<const VkBaseInStructure *>(pNext);
       Header; Header = Header->pNext) {
    if (Header->sType !=
        VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO)
      continue;
    const auto *Info =
        reinterpret_cast<const VkPipelineCreationFeedbackCreateInfo *>(Header);
    VkPipelineCreationFeedbackFlags Flags =
        VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT;
    if (CacheHit)
      Flags |= VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT;
    if (Info->pPipelineCreationFeedback) {
      Info->pPipelineCreationFeedback->flags = Flags;
      Info->pPipelineCreationFeedback->duration = 0;
    }
    uint32_t StageFeedbackCount =
        std::min(Info->pipelineStageCreationFeedbackCount, StageCount);
    for (uint32_t I = 0; I != StageFeedbackCount; ++I) {
      Info->pPipelineStageCreationFeedbacks[I].flags =
          VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT;
      Info->pPipelineStageCreationFeedbacks[I].duration = 0;
    }
    return;
  }
}

Pipeline::~Pipeline() = default;

void patchUnboundedResourceRanges(llvm::Module &M,
                                  const PipelineLayout &Layout) {
  llvm::ArrayRef<const DescriptorSetLayout *> SetLayouts =
      Layout.setLayouts();
  for (Function &F : M) {
    for (Instruction &I : instructions(F)) {
      auto *CI = dyn_cast<CallInst>(&I);
      if (!CI || !CI->getCalledFunction() ||
          CI->getCalledFunction()->getIntrinsicID() !=
              Intrinsic::spv_resource_handlefrombinding)
        continue;

      auto *SetC = dyn_cast<ConstantInt>(CI->getArgOperand(0));
      auto *BindingC = dyn_cast<ConstantInt>(CI->getArgOperand(1));
      auto *RangeSizeC = dyn_cast<ConstantInt>(CI->getArgOperand(2));
      if (!SetC || !BindingC || !RangeSizeC ||
          !RangeSizeC->getValue().isZero())
        continue; // Not an unbounded-range handle: nothing to patch.

      uint64_t Set = SetC->getZExtValue();
      uint32_t Binding = static_cast<uint32_t>(BindingC->getZExtValue());
      if (Set >= SetLayouts.size() || !SetLayouts[Set])
        continue; // Layout does not declare this set, or declares it as
                  // unused (`VK_NULL_HANDLE`, see PipelineLayout's own
                  // comment): leave unpatched, `validateBoundRanges` reports
                  // the real error later.
      const DescriptorSetLayoutBinding *Decl =
          SetLayouts[Set]->find(Binding);
      if (!Decl || Decl->Count == 0)
        continue; // Ditto for an undeclared/zero-length binding.

      CI->setArgOperand(
          2, ConstantInt::get(RangeSizeC->getType(), Decl->Count));
    }
  }
}

Expected<feme::Module> importShaderModule(feme::Context &Ctx,
                                          llvm::ArrayRef<uint32_t> Words) {
  MemoryBufferRef Buffer(StringRef(reinterpret_cast<const char *>(Words.data()),
                                   Words.size() * sizeof(uint32_t)),
                         "shader-module");
  feme::SPIRVImporter Importer;
  feme::ImportOptions ImportOpts;
  Expected<feme::Module> Imported = Importer.import(Buffer, ImportOpts, Ctx);
  if (!Imported)
    return Imported.takeError();

  feme::SPIRVToLLVMTranslator ToLLVMIR;
  Expected<feme::Module> AsLLVMIR =
      ToLLVMIR.translate(std::move(*Imported), Ctx);
  if (!AsLLVMIR)
    return AsLLVMIR.takeError();

  clearHostAgnosticMetadata(AsLLVMIR->getLLVMModule());
  return AsLLVMIR;
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreateShaderModule(
    VkDevice, const VkShaderModuleCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkShaderModule *pShaderModule) {
  Expected<std::vector<uint32_t>> Words = copyShaderModuleWords(*pCreateInfo);
  if (!Words) {
    consumeError(Words.takeError());
    return VK_ERROR_INITIALIZATION_FAILED;
  }

  Allocator Alloc(pAllocator);
  vulkan::ShaderModule *Obj = Alloc.create<vulkan::ShaderModule>(
      VK_SYSTEM_ALLOCATION_SCOPE_OBJECT, std::move(*Words));
  if (!Obj)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  *pShaderModule = toHandle<VkShaderModule>(Obj);
  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
vkDestroyShaderModule(VkDevice, VkShaderModule shaderModule,
                      const VkAllocationCallbacks *pAllocator) {
  if (!shaderModule)
    return;
  Allocator Alloc(pAllocator);
  Alloc.destroy(fromHandle<vulkan::ShaderModule>(shaderModule));
}

VKAPI_ATTR VkResult VKAPI_CALL
vkCreatePipelineLayout(VkDevice, const VkPipelineLayoutCreateInfo *pCreateInfo,
                       const VkAllocationCallbacks *pAllocator,
                       VkPipelineLayout *pPipelineLayout) {
  // Deep-copy each set's bindings rather than keeping `pSetLayouts[I]`'s own
  // `DescriptorSetLayout *` -- see `PipelineLayout`'s own comment for why
  // (the application may legally destroy that handle right after this call
  // returns).
  std::vector<std::optional<DescriptorSetLayout>> SetLayouts;
  SetLayouts.reserve(pCreateInfo->setLayoutCount);
  for (uint32_t I = 0; I != pCreateInfo->setLayoutCount; ++I) {
    const DescriptorSetLayout *Src =
        fromHandle<DescriptorSetLayout>(pCreateInfo->pSetLayouts[I]);
    SetLayouts.push_back(Src ? std::optional<DescriptorSetLayout>(*Src)
                             : std::nullopt);
  }

  std::vector<VkPushConstantRange> PushConstantRanges(
      pCreateInfo->pPushConstantRanges,
      pCreateInfo->pPushConstantRanges + pCreateInfo->pushConstantRangeCount);

  Allocator Alloc(pAllocator);
  PipelineLayout *Obj = Alloc.create<PipelineLayout>(
      VK_SYSTEM_ALLOCATION_SCOPE_OBJECT, std::move(SetLayouts),
      std::move(PushConstantRanges));
  if (!Obj)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  *pPipelineLayout = toHandle<VkPipelineLayout>(Obj);
  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
vkDestroyPipelineLayout(VkDevice, VkPipelineLayout pipelineLayout,
                        const VkAllocationCallbacks *pAllocator) {
  if (!pipelineLayout)
    return;
  Allocator Alloc(pAllocator);
  Alloc.destroy(fromHandle<PipelineLayout>(pipelineLayout));
}

/// Whether \p Layout's \p StageFlags-visible push-constant ranges fully
/// cover `[RootConstantMinOffset, RootConstantSize)` with no gap -- see
/// "Descriptor Model": "reject a shader whose accessed range is not fully
/// covered by a range declared in the layout with the compute stage bit
/// set". `RootConstantSize` is always a shader's *full* advertised
/// root-constant span (roadmap R25 for DXIL;
/// `feme::cpu::SPIRVPushConstantLoweringPass` for SPIR-V), but its span
/// does not always *start* at byte 0: \p RootConstantMinOffset (roadmap
/// H6u) is the lowest byte the shader's own reflected access actually
/// reaches, nonzero exactly when a SPIR-V push-constant block declares a
/// nonzero leading `layout(offset=N)` (a real, legal shape whenever
/// multiple stages share one push-constant block, each reading only its
/// own, increasing-offset portion) -- always 0 for a DXIL root constant,
/// whose register-bound view always starts at byte 0. Coverage is checked
/// byte-by-byte rather than merely comparing against a single range's own
/// offset/size -- multiple declared ranges (e.g. one per shader stage in a
/// shared layout) may jointly cover it with gaps only a full walk catches.
bool pushConstantsCoverRootConstantSize(const PipelineLayout &Layout,
                                        uint32_t RootConstantSize,
                                        uint32_t RootConstantMinOffset,
                                        uint32_t MaxPushConstantsSize,
                                        VkShaderStageFlags StageFlags) {
  assert(RootConstantMinOffset <= RootConstantSize &&
         "a shader's own accessed span cannot start after it ends");
  if (RootConstantSize == 0)
    return true;
  if (RootConstantSize > MaxPushConstantsSize)
    return false;
  std::vector<bool> Covered(RootConstantSize - RootConstantMinOffset, false);
  for (const VkPushConstantRange &Range : Layout.pushConstantRanges()) {
    if ((Range.stageFlags & StageFlags) == 0)
      continue;
    uint32_t Begin =
        std::clamp(Range.offset, RootConstantMinOffset, RootConstantSize);
    uint32_t End = std::clamp(Range.offset + Range.size, RootConstantMinOffset,
                              RootConstantSize);
    for (uint32_t I = Begin; I != End; ++I)
      Covered[I - RootConstantMinOffset] = true;
  }
  return llvm::all_of(Covered, [](bool B) { return B; });
}

namespace {

/// Whether a binding declared as \p Type can serve a bound range the
/// compiler assigned to \p Class's heap. A buffer range accepts every
/// non-image, non-sampler supported type (the buffer heap holds all of
/// them); an image or sampler range accepts only a descriptor type that
/// actually carries one, so a shader that samples through (set, binding)
/// cannot be handed a storage buffer there. A `COMBINED_IMAGE_SAMPLER`
/// satisfies both an image and a sampler range, matching how
/// `runDispatch` materializes one into both heaps.
bool descriptorTypeMatchesClass(VkDescriptorType Type,
                                feme::cpu::BoundResourceClass Class) {
  switch (Class) {
  case feme::cpu::BoundResourceClass::Buffer:
    return !isImageDescriptorType(Type) && !isSamplerDescriptorType(Type);
  case feme::cpu::BoundResourceClass::Image:
    return isImageDescriptorType(Type);
  case feme::cpu::BoundResourceClass::Sampler:
    return isSamplerDescriptorType(Type);
  }
  return false;
}

} // namespace

// Every bound range the shader reads must have a compatible binding in the
// pipeline layout's descriptor set layouts: the same (set, binding)
// identity (see PipelineLayout's own comment), a descriptor type of the
// matching *class* (a shader that samples through (set, binding) must not
// be handed a storage buffer there), and a declared array big enough to
// cover the shader's range (see "Descriptor Model": "Descriptor arrays
// whose length exceeds what the reserved heap can represent must fail
// pipeline creation rather than silently truncate").
Error validateBoundRanges(const feme::cpu::ResourceInfo &Info,
                          const PipelineLayout &Layout) {
  llvm::ArrayRef<const DescriptorSetLayout *> SetLayouts = Layout.setLayouts();
  for (const feme::cpu::BoundResourceRange &Range : Info.BoundRanges) {
    if (Range.Space >= SetLayouts.size())
      return createStringError(inconvertibleErrorCode(),
                               "shader binds descriptor set %u, which "
                               "VkPipelineLayout does not declare",
                               Range.Space);
    if (!SetLayouts[Range.Space])
      return createStringError(inconvertibleErrorCode(),
                               "shader binds descriptor set %u, whose "
                               "VkPipelineLayout declares it unused "
                               "(VK_NULL_HANDLE layout)",
                               Range.Space);
    const DescriptorSetLayoutBinding *Binding =
        SetLayouts[Range.Space]->find(Range.BaseRegister);
    if (!Binding || !isSupportedDescriptorType(Binding->Type) ||
        Binding->Count < Range.RangeSize ||
        !descriptorTypeMatchesClass(Binding->Type, Range.Class))
      return createStringError(
          inconvertibleErrorCode(),
          "shader's (set %u, binding %u) requirement is not satisfied by "
          "its VkPipelineLayout",
          Range.Space, Range.BaseRegister);
  }
  return Error::success();
}

namespace {

/// Compiles one `VkComputePipelineCreateInfo` end to end: imports its
/// shader module's SPIR-V, translates it to LLVM IR, resolves and stamps
/// its group size (see GroupSize.h), and compiles it with the FeMe CPU
/// pipeline. See "Compilation flow" in feme/docs/FeMeVulkanDesign.md.
Expected<std::shared_ptr<CachedPipelineArtifact>>
compileComputePipeline(const VkComputePipelineCreateInfo &CreateInfo,
                       const PhysicalDeviceInfo &DeviceInfo) {
  if (CreateInfo.stage.stage != VK_SHADER_STAGE_COMPUTE_BIT)
    return createStringError(inconvertibleErrorCode(),
                             "compute pipeline stage must be "
                             "VK_SHADER_STAGE_COMPUTE_BIT");
  if (!CreateInfo.layout)
    return createStringError(inconvertibleErrorCode(),
                             "compute pipeline requires a VkPipelineLayout");

  // (roadmap H29d) Resolves `stage.module`, honoring
  // `VK_EXT_graphics_pipeline_library`'s inline shader-module creation
  // (a null `module` with a chained `VkShaderModuleCreateInfo`) the same
  // way `compileGraphicsStage`'s own call does -- see that function's
  // shared helper, `resolveShaderStageModule` (Pipeline.h).
  std::unique_ptr<vulkan::ShaderModule> InlineModuleStorage;
  Expected<const vulkan::ShaderModule *> ModuleOrErr =
      resolveShaderStageModule(CreateInfo.stage, InlineModuleStorage);
  if (!ModuleOrErr)
    return ModuleOrErr.takeError();
  const vulkan::ShaderModule *Module = *ModuleOrErr;
  std::string EntryPoint =
      CreateInfo.stage.pName ? CreateInfo.stage.pName : "main";

  Expected<SmallVector<SpecializationOverride, 4>> Overrides =
      buildSpecializationOverrides(CreateInfo.stage.pSpecializationInfo);
  if (!Overrides)
    return Overrides.takeError();

  Expected<std::array<uint32_t, 3>> GroupSize =
      resolveComputeGroupSize(Module->words(), EntryPoint, *Overrides);
  if (!GroupSize)
    return GroupSize.takeError();

  const VkPhysicalDeviceLimits &Limits = DeviceInfo.Properties.limits;
  uint64_t Invocations =
      uint64_t(GroupSize->at(0)) * GroupSize->at(1) * GroupSize->at(2);
  if ((*GroupSize)[0] > Limits.maxComputeWorkGroupSize[0] ||
      (*GroupSize)[1] > Limits.maxComputeWorkGroupSize[1] ||
      (*GroupSize)[2] > Limits.maxComputeWorkGroupSize[2] ||
      Invocations > Limits.maxComputeWorkGroupInvocations)
    return createStringError(inconvertibleErrorCode(),
                             "resolved group size exceeds "
                             "maxComputeWorkGroupSize/Invocations");

  // (roadmap L69/L69(a)) `VK_KHR_compute_shader_derivatives`: an entry point
  // that declares `DerivativeGroupLinearKHR` gets real support (see
  // `WaveLowering.cpp`'s `lowerDerivative`, whose existing fragment-quad
  // shuffle math already computes this mode's own spec-defined answer
  // unchanged, since this CPU target's compute-stage lane assignment is
  // already `LocalInvocationIndex`-ordered -- the exact grouping this mode
  // itself uses), gated only by the same "total invocation count is a
  // multiple of 4" requirement the Vulkan specification itself imposes on
  // this mode (every 4-lane group this mode forms must be wholly contained
  // in one workgroup). `DerivativeGroupQuadsKHR` also gets real support (see
  // `WaveLowering.cpp`'s `decomposeQuadTiledComponent`/
  // `buildQuadTiledFlattenedThreadIdInGroup`, which reinterpret the physical
  // per-lane index into real 2x2 spatial tiles so the same fragment-quad
  // shuffle math applies here too), gated by this mode's own spec
  // precondition that the group size's X and Y dimensions are both even
  // (which also implies `Invocations % 4 == 0`, so no separate check of that
  // is needed for this mode).
  Expected<ComputeDerivativeGroupMode> DerivativeGroupMode =
      resolveComputeDerivativeGroupMode(Module->words(), EntryPoint);
  if (!DerivativeGroupMode)
    return DerivativeGroupMode.takeError();
  if (*DerivativeGroupMode == ComputeDerivativeGroupMode::Quads &&
      ((*GroupSize)[0] % 2 != 0 || (*GroupSize)[1] % 2 != 0))
    return createStringError(
        inconvertibleErrorCode(),
        "DerivativeGroupQuadsKHR requires the entry point's group size X "
        "(%u) and Y (%u) dimensions to both be even",
        (*GroupSize)[0], (*GroupSize)[1]);
  if (*DerivativeGroupMode == ComputeDerivativeGroupMode::Linear &&
      Invocations % 4 != 0)
    return createStringError(
        inconvertibleErrorCode(),
        "DerivativeGroupLinearKHR requires the entry point's total "
        "invocation count (%llu) to be a multiple of 4",
        static_cast<unsigned long long>(Invocations));

  const PipelineLayout &Layout = *fromHandle<PipelineLayout>(CreateInfo.layout);

  auto Ctx = std::make_unique<feme::Context>();
  Ctx->setDiagnosticHandler([](const feme::Diagnostic &) {});

  // (roadmap L7p) Apply the real, pipeline-creation-time specialization
  // overrides to a private copy of this shader module's own words *before*
  // deserialization, so any specialization-constant-dependent value the
  // deserializer itself resolves at import time (most notably an
  // `OpTypeArray` length derived from a spec constant, roadmap L7k) sees
  // the real value rather than the module's own compile-time default --
  // see SpecializationPatch.h's own file comment. A private copy is used
  // (never `Module->words()` itself) since a single `VkShaderModule` may be
  // reused by multiple pipelines, each with its own, potentially different,
  // `VkSpecializationInfo`.
  SmallVector<uint32_t, 0> PatchedWords(Module->words());
  patchSpecializationConstants(PatchedWords, *Overrides);

  Expected<feme::Module> AsLLVMIR = importShaderModule(*Ctx, PatchedWords);
  if (!AsLLVMIR)
    return AsLLVMIR.takeError();

  llvm::Module &LLVMMod = AsLLVMIR->getLLVMModule();
  // Proven finite kernels retain their existing execution and cost. Unknown
  // bounds need cooperative polls so native execution cannot prevent teardown.
  for (llvm::Function &F : LLVMMod) {
    if (F.isDeclaration())
      continue;
    DominatorTree DT(F);
    SmallVector<Instruction *, 8> Locals;
    for (Instruction &I : F.getEntryBlock())
      if (auto *Local = dyn_cast<AllocaInst>(&I);
          Local && isAllocaPromotable(Local))
        Locals.push_back(Local);
    // glslang represents induction variables with function-local memory.
    // Promote only ordinary eligible locals before asking about loop bounds.
    if (!Locals.empty())
      PromoteMemToReg(Locals, DT);
    LoopInfo LI(DT);
    if (LI.empty())
      continue;
    AssumptionCache AC(F);
    TargetLibraryInfoImpl TLIImpl(Triple(LLVMMod.getTargetTriple()));
    TargetLibraryInfo TLI(TLIImpl);
    ScalarEvolution SE(F, TLI, AC, DT, LI);
    bool NeedsGuard = llvm::any_of(LI.getLoopsInPreorder(), [&](Loop *L) {
      if (isa<SCEVConstant>(SE.getConstantMaxBackedgeTakenCount(L)))
        return false;
      auto *Branch = dyn_cast<CondBrInst>(L->getHeader()->getTerminator());
      if (!Branch || !L->contains(Branch->getSuccessor(0)) ||
          L->contains(Branch->getSuccessor(1)))
        return true;
      auto *Compare = dyn_cast<ICmpInst>(Branch->getCondition());
      if (!Compare || (Compare->getPredicate() != ICmpInst::ICMP_SLT &&
                       Compare->getPredicate() != ICmpInst::ICMP_ULT))
        return true;
      auto *Counter =
          dyn_cast<SCEVAddRecExpr>(SE.getSCEV(Compare->getOperand(0)));
      if (!Counter || Counter->getLoop() != L || !Counter->isAffine())
        return true;
      auto *Start = dyn_cast<SCEVConstant>(Counter->getStart());
      auto *Step = dyn_cast<SCEVConstant>(Counter->getStepRecurrence(SE));
      // Zero-based unit increments cannot wrap while less than any bound of
      // the same integer type, even when the resource-derived bound changes.
      return !Start || !Start->getAPInt().isZero() || !Step ||
             !Step->getAPInt().isOne();
    });
    if (NeedsGuard) {
      LLVMMod.addModuleFlag(llvm::Module::Warning,
                            "feme.cpu.cooperative_execution", 1);
      break;
    }
  }

  // (roadmap L12c) Resolve any unbounded (`RuntimeDescriptorArray`) resource
  // range against this pipeline's own layout before compiling -- see that
  // function's comment.
  patchUnboundedResourceRanges(LLVMMod, Layout);

  // Stamp the spec-resolved group size onto the entry point, overriding
  // whatever (if anything) the plain `LocalSize` execution mode already
  // produced -- authoritative for `LocalSizeId`/`BuiltIn WorkgroupSize`,
  // which `feme::spirv::createConvertSPIRVToLLVMPass` does not resolve on
  // its own (see GroupSize.h's file comment).
  if (llvm::Function *EntryFn = LLVMMod.getFunction(EntryPoint)) {
    std::string NumThreads =
        (Twine(GroupSize->at(0)) + "," + Twine(GroupSize->at(1)) + "," +
         Twine(GroupSize->at(2)))
            .str();
    EntryFn->addFnAttr("hlsl.numthreads", NumThreads);
    // (roadmap L69(a)) Read by `SIMDize.cpp`'s
    // `functionUsesQuadTiledComputeDerivatives`, which threads it through to
    // `WaveLowering.cpp`'s quad-tiled lane decomposition for this entry
    // point's identity builtins.
    if (*DerivativeGroupMode == ComputeDerivativeGroupMode::Quads)
      EntryFn->addFnAttr("feme.compute.derivative.group", "quads");
  }

  feme::cpu::JITOptions Opts;
  Opts.EntryPoint = EntryPoint;
  // (roadmap E7) A chained
  // `VkPipelineShaderStageRequiredSubgroupSizeCreateInfo` forces this pipeline
  // to compile at that explicit subgroup size instead of the host-derived
  // default `feme::cpu::resolveWaveSize` would otherwise pick;
  // `resolveWaveSize` itself validates it (power of two, in
  // `[MinSubgroupSize, MaxSubgroupSize]`), so no separate check is needed
  // here.
  Opts.WaveSize = findRequiredSubgroupSize(CreateInfo.stage.pNext);
  Expected<std::unique_ptr<feme::cpu::CompiledStage>> Stage =
      runOnCompileStack([&] {
        return feme::cpu::CompiledStage::create(*Ctx, std::move(*AsLLVMIR),
                                                Opts);
      });
  if (!Stage)
    return Stage.takeError();

  // (roadmap E7) `VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT`
  // promises every subgroup launched in this stage is fully populated (no
  // masked-off lane); the only way this CPU target's SIMD-widened dispatch
  // can honor that promise is for the workgroup's X dimension to itself be
  // a multiple of the resolved subgroup size, so pipeline creation must
  // reject anything that isn't rather than silently mask partial groups.
  if ((CreateInfo.stage.flags &
       VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT) &&
      GroupSize->at(0) % (*Stage)->getWaveSize() != 0)
    return createStringError(
        inconvertibleErrorCode(),
        "VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT requires "
        "the workgroup's local size in the X dimension (%u) to be a "
        "multiple of the resolved subgroup size (%u)",
        GroupSize->at(0), (*Stage)->getWaveSize());

  // (V5, completed by roadmap R30's SPIR-V image lowering) A shader that
  // samples an image is no longer rejected here: `feme::cpu::
  // SPIRVResourceLoweringPass` now assigns a descriptor-set-bound image and
  // sampler slots in the image and sampler heaps, and `runDispatch`
  // materializes both from the bound sets, exactly as it already did for a
  // bound buffer. What each bound range needs from the pipeline layout is
  // checked per class below instead.
  const feme::cpu::ResourceInfo &Info = (*Stage)->getResourceInfo();

  if (!pushConstantsCoverRootConstantSize(
          Layout, Info.RootConstantSize, Info.RootConstantMinOffset,
          DeviceInfo.Properties.limits.maxPushConstantsSize,
          VK_SHADER_STAGE_COMPUTE_BIT))
    return createStringError(
        inconvertibleErrorCode(),
        "shader's root-constant span is not fully covered by a "
        "VK_SHADER_STAGE_COMPUTE_BIT VkPushConstantRange in its "
        "VkPipelineLayout");

  if (Error E = validateBoundRanges(Info, Layout))
    return std::move(E);

  return std::make_shared<CachedPipelineArtifact>(
      CachedPipelineArtifact{std::move(Ctx), std::move(*Stage)});
}

} // namespace

VKAPI_ATTR VkResult VKAPI_CALL vkCreateComputePipelines(
    VkDevice device, VkPipelineCache pipelineCache, uint32_t createInfoCount,
    const VkComputePipelineCreateInfo *pCreateInfos,
    const VkAllocationCallbacks *pAllocator, VkPipeline *pPipelines) {
  // (Roadmap L418) See `vkCreateGraphicsPipelines`'s own identical timer
  // (GraphicsPipeline.cpp); shares the same `Phase::PipelineCompile`
  // bucket since both answer the same "how much of a slow case's time
  // is shader/pipeline compilation" question.
  feme::vulkan::ScopedPhaseTimer PhaseTimer(
      feme::vulkan::Phase::PipelineCompile);
  Device &Dev = *fromHandle<Device>(device);
  const PhysicalDeviceInfo &DeviceInfo = Dev.getPhysicalDevice().getInfo();
  auto *Cache =
      pipelineCache ? fromHandle<PipelineCache>(pipelineCache) : nullptr;
  // (roadmap L89c) Consulted whether or not the app supplied a cache; see
  // `Device::getImplicitPipelineCache`.
  PipelineCache &ImplicitCache = Dev.getImplicitPipelineCache();
  Allocator Alloc(pAllocator);

  VkResult Result = VK_SUCCESS;
  for (uint32_t I = 0; I != createInfoCount; ++I) {
    pPipelines[I] = VK_NULL_HANDLE;
    const VkComputePipelineCreateInfo &CreateInfo = pCreateInfos[I];
    // (roadmap L241) `VK_KHR_maintenance5`'s flags2 override, resolved once
    // per pipeline and used everywhere this iteration would otherwise read
    // `CreateInfo.flags` directly -- see `resolvePipelineCreateFlags2`'s
    // own comment.
    VkPipelineCreateFlags2 EffectiveFlags =
        resolvePipelineCreateFlags2(CreateInfo.flags, CreateInfo.pNext);
    // (roadmap L241) `VK_PIPELINE_CREATE_EARLY_RETURN_ON_FAILURE_BIT`: this
    // pipeline's own creation asked that, should it fail, the whole batch
    // stop immediately rather than continuing on to attempt the remaining
    // create infos -- a VUID is a validation-layer-only concern, so this
    // ICD is free to keep going regardless, but the spec requires every
    // `pPipelines` entry from the failure point onward (this one included)
    // to be left/set to `VK_NULL_HANDLE` when a caller opts into this
    // behavior, which plain `continue`, as every other failure path below
    // already does, would violate for every index after this one (never
    // written at all, not just left at whatever `pPipelines[I]` already
    // held). `FailBatch` is called from every one of this iteration's own
    // failure paths in place of a bare `continue`.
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

    std::optional<PipelineCacheKey> Key;
    if (CreateInfo.layout && CreateInfo.stage.module) {
      auto *Module = fromHandle<vulkan::ShaderModule>(CreateInfo.stage.module);
      Expected<SmallVector<SpecializationOverride, 4>> Overrides =
          buildSpecializationOverrides(CreateInfo.stage.pSpecializationInfo);
      if (Overrides) {
        const PipelineLayout &Layout =
            *fromHandle<PipelineLayout>(CreateInfo.layout);
        Key = computePipelineCacheKey(
            DeviceInfo.Properties.pipelineCacheUUID, Module->words(),
            CreateInfo.stage.pName ? CreateInfo.stage.pName : "main",
            *Overrides, Layout.setLayouts(), Layout.pushConstantRanges(),
            findRequiredSubgroupSize(CreateInfo.stage.pNext),
            CreateInfo.stage.flags);
      } else {
        consumeError(Overrides.takeError());
      }
    }

    // Only an *application* cache hit may be reported as one through
    // `VK_EXT_pipeline_creation_feedback` below; an implicit hit is
    // reported exactly like a compile, since the app's own cache did not
    // supply it.
    std::shared_ptr<CachedPipelineArtifact> Artifact =
        Key && Cache ? Cache->lookup(*Key) : nullptr;
    bool CacheHit = Artifact != nullptr;
    if (!Artifact && Key) {
      Artifact = ImplicitCache.lookup(*Key);
      // An implicit hit still populates the app's cache, so a later
      // creation through it reports the application-cache hit the app is
      // entitled to expect after having created one.
      if (Artifact && Cache)
        Cache->insert(*Key, Artifact);
    }
    if (!Artifact) {
      // (roadmap E9) `VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_
      // BIT`: this pipeline missed the cache (or none was given), and the
      // caller asked to be told rather than pay for a real compile here.
      if (EffectiveFlags &
          VK_PIPELINE_CREATE_2_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT) {
        if (FailBatch(VK_PIPELINE_COMPILE_REQUIRED))
          return Result;
        continue;
      }
      Expected<std::shared_ptr<CachedPipelineArtifact>> Compiled =
          compileComputePipeline(CreateInfo, DeviceInfo);
      if (!Compiled) {
        logCreationFailure(Compiled.takeError(), "vkCreateComputePipelines");
        if (FailBatch(VK_ERROR_INITIALIZATION_FAILED))
          return Result;
        continue;
      }
      Artifact = std::move(*Compiled);
      if (Key) {
        ImplicitCache.insert(*Key, Artifact);
        if (Cache)
          Cache->insert(*Key, Artifact);
      }
    }

    // (roadmap F10) `VK_EXT_pipeline_robustness`: validated (and, for a
    // cache hit, still validated -- unlike the compile above, this is
    // cheap and independent of the cached artifact) regardless of whether
    // this pipeline missed the cache.
    Expected<PipelineRobustness> Robustness = resolvePipelineRobustness(
        CreateInfo.pNext, CreateInfo.stage.pNext);
    if (!Robustness) {
      consumeError(Robustness.takeError());
      if (FailBatch(VK_ERROR_INITIALIZATION_FAILED))
        return Result;
      continue;
    }

    // (roadmap E19) `VK_EXT_pipeline_creation_feedback`: a compute pipeline
    // has exactly one stage.
    fillPipelineCreationFeedback(CreateInfo.pNext, /*StageCount=*/1, CacheHit);

    ComputePipeline *Obj = Alloc.create<ComputePipeline>(
        VK_SYSTEM_ALLOCATION_SCOPE_OBJECT, Artifact, CreateInfo.flags,
        *Robustness);
    if (!Obj) {
      if (FailBatch(VK_ERROR_OUT_OF_HOST_MEMORY))
        return Result;
      continue;
    }
    pPipelines[I] = toHandle<VkPipeline>(Obj);
  }
  return Result;
}

VKAPI_ATTR void VKAPI_CALL vkDestroyPipeline(
    VkDevice, VkPipeline pipeline, const VkAllocationCallbacks *pAllocator) {
  if (!pipeline)
    return;
  // Either bind point's object is freed through the common `Pipeline` base,
  // whose destructor is virtual precisely so this call site does not have to
  // know which kind it holds.
  Pipeline *P = fromHandle<Pipeline>(pipeline);
  // (Roadmap L409) If a `QueueExecutor` task enqueued for a submission
  // referencing this pipeline (`vkCmdBindPipeline`) has not finished
  // running yet, defer freeing `P` until it does instead of freeing
  // memory that task might still be reading -- see
  // `PendingExecutionRefCounted`'s own comment (`ExecutionLifetime.h`).
  if (!P->requestDestroy(pAllocator))
    return;
  Allocator(pAllocator).destroy(P);
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreatePipelineCache(
    VkDevice device, const VkPipelineCacheCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkPipelineCache *pPipelineCache) {
  const PhysicalDeviceInfo &DeviceInfo =
      fromHandle<Device>(device)->getPhysicalDevice().getInfo();

  std::vector<PipelineCacheKey> InitialKeys;
  if (pipelineCacheDataIsTrusted() && pCreateInfo->initialDataSize != 0) {
    ArrayRef<uint8_t> Data(
        static_cast<const uint8_t *>(pCreateInfo->pInitialData),
        pCreateInfo->initialDataSize);
    if (std::optional<std::vector<PipelineCacheKey>> Parsed =
            parsePipelineCacheBlob(
                Data, DeviceInfo.Properties.pipelineCacheUUID,
                DeviceInfo.Properties.vendorID, DeviceInfo.Properties.deviceID))
      InitialKeys = std::move(*Parsed);
    // Any validation failure is silently treated as an empty cache -- see
    // "Pipeline Cache": "never as an error and never as a partial load".
  }

  // (roadmap E9) `VK_PIPELINE_CACHE_CREATE_EXTERNALLY_SYNCHRONIZED_BIT`:
  // see PipelineCache.h's class comment for what this changes.
  bool ExternallySynchronized =
      pCreateInfo->flags & VK_PIPELINE_CACHE_CREATE_EXTERNALLY_SYNCHRONIZED_BIT;

  Allocator Alloc(pAllocator);
  PipelineCache *Obj = Alloc.create<PipelineCache>(
      VK_SYSTEM_ALLOCATION_SCOPE_OBJECT, std::move(InitialKeys),
      ExternallySynchronized);
  if (!Obj)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  *pPipelineCache = toHandle<VkPipelineCache>(Obj);
  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
vkDestroyPipelineCache(VkDevice, VkPipelineCache pipelineCache,
                       const VkAllocationCallbacks *pAllocator) {
  if (!pipelineCache)
    return;
  Allocator Alloc(pAllocator);
  Alloc.destroy(fromHandle<PipelineCache>(pipelineCache));
}

VKAPI_ATTR VkResult VKAPI_CALL
vkGetPipelineCacheData(VkDevice device, VkPipelineCache pipelineCache,
                       size_t *pDataSize, void *pData) {
  const PhysicalDeviceInfo &DeviceInfo =
      fromHandle<Device>(device)->getPhysicalDevice().getInfo();
  std::vector<uint8_t> Blob = serializePipelineCacheBlob(
      fromHandle<PipelineCache>(pipelineCache)->keys(),
      DeviceInfo.Properties.pipelineCacheUUID, DeviceInfo.Properties.vendorID,
      DeviceInfo.Properties.deviceID);

  if (!pData) {
    *pDataSize = Blob.size();
    return VK_SUCCESS;
  }
  // The spec's `vkGetPipelineCacheData` wording draws a hard line at the
  // serialized `VkPipelineCacheHeaderVersionOne` header's own size (the
  // blob's first `uint32_t`, `serializePipelineCacheBlob`'s own
  // `appendPOD(Out, kHeaderSize)`): "If the value of pDataSize is less
  // than what is necessary to store this header, nothing will be written
  // to pData and zero will be written to pDataSize." -- a *stronger*
  // guarantee than the ordinary "copy min(pDataSize, blob size) bytes and
  // report VK_INCOMPLETE" case just below, which would otherwise still
  // write a short, header-truncated prefix and report that same
  // (non-zero) short size back. `Blob` always contains a complete header
  // (`serializePipelineCacheBlob` never emits less), so reading its
  // leading `uint32_t` directly is safe regardless of `*pDataSize`.
  uint32_t HeaderSize = 0;
  std::memcpy(&HeaderSize, Blob.data(), sizeof(HeaderSize));
  if (*pDataSize < HeaderSize) {
    *pDataSize = 0;
    return VK_INCOMPLETE;
  }
  size_t CopySize = std::min(*pDataSize, Blob.size());
  std::memcpy(pData, Blob.data(), CopySize);
  *pDataSize = CopySize;
  return CopySize == Blob.size() ? VK_SUCCESS : VK_INCOMPLETE;
}

VKAPI_ATTR VkResult VKAPI_CALL vkMergePipelineCaches(
    VkDevice, VkPipelineCache dstCache, uint32_t srcCacheCount,
    const VkPipelineCache *pSrcCaches) {
  auto *Dst = fromHandle<PipelineCache>(dstCache);
  for (uint32_t I = 0; I != srcCacheCount; ++I)
    Dst->merge(*fromHandle<PipelineCache>(pSrcCaches[I]));
  return VK_SUCCESS;
}

} // namespace feme::vulkan
