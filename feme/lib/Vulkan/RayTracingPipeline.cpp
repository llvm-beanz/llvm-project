//===- RayTracingPipeline.cpp - VK_KHR_ray_tracing_pipeline ---------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "RayTracingPipeline.h"
#include "DeferredOperation.h"
#include "Diagnostics.h"
#include "EntryPoints.h"
#include "Icd.h"
#include "Objects.h"
#include "PhaseTiming.h"
#include "Pipeline.h"
#include "PipelineCache.h"
#include "SpecializationPatch.h"

#include "feme/Core/Context.h"
#include "feme/Core/Module.h"
#include "feme/RayTracing/Traversal.h"
#include "feme/Target/CPU/CompiledStage.h"
#include "feme/Target/CPU/Pipeline.h"
#include "feme/Target/CPU/ResourceInfo.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Module.h"

#include <atomic>
#include <cstring>
#include <string>

using namespace feme::vulkan;
using namespace llvm;
namespace rt = feme::raytracing;

namespace {

/// Mixed into a handle's check word; see the header comment.
constexpr uint64_t HandleCheckKey = 0x9e3779b97f4a7c15ULL;

/// Ids are never reused, so a handle from a destroyed pipeline never names
/// a group of a later one.
std::atomic<uint64_t> NextGroupId{1};

/// Native-stack estimate `vkGetRayTracingShaderGroupStackSizeKHR` reports
/// for any present shader.
constexpr VkDeviceSize StageStackSizeEstimate = 4096;

std::optional<feme::ShaderStage> rayShaderStage(VkShaderStageFlagBits Bit) {
  switch (Bit) {
  case VK_SHADER_STAGE_RAYGEN_BIT_KHR:
    return feme::ShaderStage::RayGeneration;
  case VK_SHADER_STAGE_ANY_HIT_BIT_KHR:
    return feme::ShaderStage::AnyHit;
  case VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR:
    return feme::ShaderStage::ClosestHit;
  case VK_SHADER_STAGE_MISS_BIT_KHR:
    return feme::ShaderStage::Miss;
  case VK_SHADER_STAGE_INTERSECTION_BIT_KHR:
    return feme::ShaderStage::Intersection;
  case VK_SHADER_STAGE_CALLABLE_BIT_KHR:
    return feme::ShaderStage::Callable;
  default:
    return std::nullopt;
  }
}

/// The pipeline-cache key of one ray stage. The stage bit is folded into the
/// entry point name, so the same module and entry compiled as two different
/// stages never share an artifact.
std::optional<PipelineCacheKey>
rayStageCacheKey(const VkPipelineShaderStageCreateInfo &StageInfo,
                 const PipelineLayout &Layout,
                 const PhysicalDeviceInfo &DeviceInfo) {
  if (!StageInfo.module)
    return std::nullopt;
  Expected<SmallVector<SpecializationOverride, 4>> Overrides =
      buildSpecializationOverrides(StageInfo.pSpecializationInfo);
  if (!Overrides) {
    consumeError(Overrides.takeError());
    return std::nullopt;
  }
  std::string Entry = ("ray:" + Twine(uint32_t(StageInfo.stage)) + ":" +
                       (StageInfo.pName ? StageInfo.pName : "main"))
                          .str();
  return computePipelineCacheKey(
      DeviceInfo.Properties.pipelineCacheUUID,
      fromHandle<feme::vulkan::ShaderModule>(StageInfo.module)->words(), Entry,
      *Overrides, Layout.setLayouts(), Layout.pushConstantRanges(),
      /*RequiredSubgroupSize=*/0, StageInfo.flags);
}

/// Compiles one ray tracing stage, following `compileComputePipeline`
/// (Pipeline.cpp) minus the workgroup-shape handling ray stages do not have.
Expected<std::shared_ptr<CachedPipelineArtifact>>
compileRayStage(const VkPipelineShaderStageCreateInfo &StageInfo,
                const PipelineLayout &Layout,
                const PhysicalDeviceInfo &DeviceInfo) {
  std::optional<feme::ShaderStage> Stage = rayShaderStage(StageInfo.stage);
  if (!Stage)
    return createStringError(inconvertibleErrorCode(),
                             "ray tracing pipeline stage %#x is not a ray "
                             "tracing shader stage",
                             unsigned(StageInfo.stage));
  std::unique_ptr<feme::vulkan::ShaderModule> InlineModuleStorage;
  Expected<const feme::vulkan::ShaderModule *> ModuleOrErr =
      resolveShaderStageModule(StageInfo, InlineModuleStorage);
  if (!ModuleOrErr)
    return ModuleOrErr.takeError();
  std::string EntryPoint = StageInfo.pName ? StageInfo.pName : "main";

  Expected<SmallVector<SpecializationOverride, 4>> Overrides =
      buildSpecializationOverrides(StageInfo.pSpecializationInfo);
  if (!Overrides)
    return Overrides.takeError();

  auto Ctx = std::make_unique<feme::Context>();
  Ctx->setDiagnosticHandler([](const feme::Diagnostic &) {});
  SmallVector<uint32_t, 0> PatchedWords((*ModuleOrErr)->words());
  patchSpecializationConstants(PatchedWords, *Overrides);
  Expected<feme::Module> AsLLVMIR = importShaderModule(*Ctx, PatchedWords);
  if (!AsLLVMIR)
    return AsLLVMIR.takeError();
  patchUnboundedResourceRanges(AsLLVMIR->getLLVMModule(), Layout);

  feme::cpu::StageCompileOptions Opts;
  Opts.Stage = *Stage;
  Opts.EntryPoint = EntryPoint;
  Expected<std::unique_ptr<feme::cpu::CompiledStage>> Compiled =
      runOnCompileStack([&] {
        return feme::cpu::CompiledStage::create(*Ctx, std::move(*AsLLVMIR),
                                                Opts);
      });
  if (!Compiled)
    return Compiled.takeError();

  const feme::cpu::ResourceInfo &Info = (*Compiled)->getResourceInfo();
  if (!pushConstantsCoverRootConstantSize(
          Layout, Info.RootConstantSize, Info.RootConstantMinOffset,
          DeviceInfo.Properties.limits.maxPushConstantsSize, StageInfo.stage))
    return createStringError(inconvertibleErrorCode(),
                             "ray stage's root-constant span is not fully "
                             "covered by a VkPushConstantRange visible to its "
                             "stage");
  if (Error E = validateBoundRanges(Info, Layout))
    return std::move(E);
  return std::make_shared<CachedPipelineArtifact>(
      CachedPipelineArtifact{std::move(Ctx), std::move(*Compiled)});
}

template <typename T>
const T *findInChain(const void *Next, VkStructureType S) {
  for (const auto *Header = static_cast<const VkBaseInStructure *>(Next);
       Header; Header = Header->pNext)
    if (Header->sType == S)
      return reinterpret_cast<const T *>(Header);
  return nullptr;
}

/// Checks that \p Index names a stage whose bit is in \p Allowed (or is
/// unused when \p Optional).
bool validGroupStage(uint32_t Index, ArrayRef<RayTracingPipeline::Stage> Stages,
                     VkShaderStageFlags Allowed, bool Optional) {
  if (Index == VK_SHADER_UNUSED_KHR)
    return Optional;
  return Index < Stages.size() && (Stages[Index].StageBit & Allowed);
}

struct CreateOutcome {
  VkResult Result = VK_SUCCESS;
  RayTracingPipeline *Pipeline = nullptr;
};

CreateOutcome createOne(Device &Dev, PipelineCache *Cache,
                        const VkRayTracingPipelineCreateInfoKHR &CreateInfo,
                        VkPipelineCreateFlags2 EffectiveFlags,
                        const Allocator &Alloc) {
  const PhysicalDeviceInfo &DeviceInfo = Dev.getPhysicalDevice().getInfo();
  PipelineCache &ImplicitCache = Dev.getImplicitPipelineCache();
  if (!CreateInfo.layout ||
      CreateInfo.maxPipelineRayRecursionDepth > MaxRayRecursionDepth)
    return {VK_ERROR_INITIALIZATION_FAILED};
  const PipelineLayout &Layout = *fromHandle<PipelineLayout>(CreateInfo.layout);

  // Look every stage up first so a FAIL_ON_PIPELINE_COMPILE_REQUIRED
  // creation fails before compiling anything.
  std::vector<RayTracingPipeline::Stage> Stages(CreateInfo.stageCount);
  std::vector<std::optional<PipelineCacheKey>> Keys(CreateInfo.stageCount);
  bool AllAppCacheHits = CreateInfo.stageCount != 0;
  for (uint32_t I = 0; I != CreateInfo.stageCount; ++I) {
    const VkPipelineShaderStageCreateInfo &StageInfo = CreateInfo.pStages[I];
    Stages[I].StageBit = StageInfo.stage;
    Keys[I] = rayStageCacheKey(StageInfo, Layout, DeviceInfo);
    if (!Keys[I]) {
      AllAppCacheHits = false;
      continue;
    }
    if (Cache)
      Stages[I].Artifact = Cache->lookup(*Keys[I]);
    if (Stages[I].Artifact)
      continue;
    AllAppCacheHits = false;
    Stages[I].Artifact = ImplicitCache.lookup(*Keys[I]);
    if (Stages[I].Artifact && Cache)
      Cache->insert(*Keys[I], Stages[I].Artifact);
  }
  bool NeedsCompile = llvm::any_of(
      Stages, [](const RayTracingPipeline::Stage &S) { return !S.Artifact; });
  if (NeedsCompile &&
      (EffectiveFlags &
       VK_PIPELINE_CREATE_2_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT))
    return {VK_PIPELINE_COMPILE_REQUIRED};
  for (uint32_t I = 0; I != CreateInfo.stageCount; ++I) {
    if (Stages[I].Artifact)
      continue;
    Expected<std::shared_ptr<CachedPipelineArtifact>> Compiled =
        compileRayStage(CreateInfo.pStages[I], Layout, DeviceInfo);
    if (!Compiled) {
      logCreationFailure(Compiled.takeError(),
                         "vkCreateRayTracingPipelinesKHR");
      return {VK_ERROR_INITIALIZATION_FAILED};
    }
    Stages[I].Artifact = std::move(*Compiled);
    if (Keys[I]) {
      ImplicitCache.insert(*Keys[I], Stages[I].Artifact);
      if (Cache)
        Cache->insert(*Keys[I], Stages[I].Artifact);
    }
  }

  // Libraries' stages and groups follow this pipeline's own, in
  // `pLibraries` order; group ids (and so handles) are kept. The stages are
  // appended before this pipeline's groups are validated, since those
  // groups may name library stages by their index in that concatenation.
  std::vector<RayTracingPipeline::Group> LibraryGroups;
  if (CreateInfo.pLibraryInfo) {
    for (uint32_t L = 0; L != CreateInfo.pLibraryInfo->libraryCount; ++L) {
      auto *Library =
          fromHandle<Pipeline>(CreateInfo.pLibraryInfo->pLibraries[L]);
      if (!Library || Library->kind() != Pipeline::Kind::RayTracingLibrary)
        return {VK_ERROR_INITIALIZATION_FAILED};
      const auto &Lib = static_cast<const RayTracingPipeline &>(*Library);
      uint32_t StageBase = Stages.size();
      auto Offset = [&](uint32_t Index) {
        return Index == VK_SHADER_UNUSED_KHR ? Index : Index + StageBase;
      };
      Stages.insert(Stages.end(), Lib.stages().begin(), Lib.stages().end());
      for (RayTracingPipeline::Group G : Lib.groups()) {
        G.General = Offset(G.General);
        G.ClosestHit = Offset(G.ClosestHit);
        G.AnyHit = Offset(G.AnyHit);
        G.Intersection = Offset(G.Intersection);
        LibraryGroups.push_back(G);
      }
    }
  }

  std::vector<RayTracingPipeline::Group> Groups;
  Groups.reserve(CreateInfo.groupCount + LibraryGroups.size());
  constexpr VkShaderStageFlags GeneralStages = VK_SHADER_STAGE_RAYGEN_BIT_KHR |
                                               VK_SHADER_STAGE_MISS_BIT_KHR |
                                               VK_SHADER_STAGE_CALLABLE_BIT_KHR;
  for (uint32_t I = 0; I != CreateInfo.groupCount; ++I) {
    const VkRayTracingShaderGroupCreateInfoKHR &Info = CreateInfo.pGroups[I];
    RayTracingPipeline::Group G{NextGroupId.fetch_add(1), Info.type};
    bool Valid = false;
    switch (Info.type) {
    case VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR:
      Valid =
          validGroupStage(Info.generalShader, Stages, GeneralStages, false) &&
          Info.closestHitShader == VK_SHADER_UNUSED_KHR &&
          Info.anyHitShader == VK_SHADER_UNUSED_KHR &&
          Info.intersectionShader == VK_SHADER_UNUSED_KHR;
      G.General = Info.generalShader;
      break;
    case VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR:
    case VK_RAY_TRACING_SHADER_GROUP_TYPE_PROCEDURAL_HIT_GROUP_KHR: {
      bool Procedural =
          Info.type ==
          VK_RAY_TRACING_SHADER_GROUP_TYPE_PROCEDURAL_HIT_GROUP_KHR;
      Valid =
          Info.generalShader == VK_SHADER_UNUSED_KHR &&
          validGroupStage(Info.closestHitShader, Stages,
                          VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, true) &&
          validGroupStage(Info.anyHitShader, Stages,
                          VK_SHADER_STAGE_ANY_HIT_BIT_KHR, true) &&
          validGroupStage(Info.intersectionShader, Stages,
                          VK_SHADER_STAGE_INTERSECTION_BIT_KHR, !Procedural) &&
          (Procedural || Info.intersectionShader == VK_SHADER_UNUSED_KHR);
      G.ClosestHit = Info.closestHitShader;
      G.AnyHit = Info.anyHitShader;
      G.Intersection = Info.intersectionShader;
      break;
    }
    default:
      break;
    }
    if (!Valid)
      return {VK_ERROR_INITIALIZATION_FAILED};
    Groups.push_back(G);
  }
  llvm::append_range(Groups, LibraryGroups);

  rt::RayPipelineLimits Limits;
  Limits.MaxRecursionDepth = CreateInfo.maxPipelineRayRecursionDepth;
  if (CreateInfo.pLibraryInterface)
    Limits.MaxAttributeSize =
        CreateInfo.pLibraryInterface->maxPipelineRayHitAttributeSize;
  uint32_t RayFlags = 0;
  if (EffectiveFlags & VK_PIPELINE_CREATE_2_RAY_TRACING_SKIP_TRIANGLES_BIT_KHR)
    RayFlags |= rt::RayFlagSkipTriangles;
  if (EffectiveFlags & VK_PIPELINE_CREATE_2_RAY_TRACING_SKIP_AABBS_BIT_KHR)
    RayFlags |= rt::RayFlagSkipProceduralPrimitives;

  fillPipelineCreationFeedback(CreateInfo.pNext, CreateInfo.stageCount,
                               AllAppCacheHits);
  bool IsLibrary = EffectiveFlags & VK_PIPELINE_CREATE_2_LIBRARY_BIT_KHR;
  auto *Obj = Alloc.create<RayTracingPipeline>(
      VK_SYSTEM_ALLOCATION_SCOPE_OBJECT, IsLibrary, CreateInfo.flags,
      std::move(Stages), std::move(Groups), Limits, RayFlags);
  if (!Obj)
    return {VK_ERROR_OUT_OF_HOST_MEMORY};
  return {VK_SUCCESS, Obj};
}

VkResult createPipelines(VkDevice device, VkPipelineCache pipelineCache,
                         uint32_t createInfoCount,
                         const VkRayTracingPipelineCreateInfoKHR *pCreateInfos,
                         const VkAllocationCallbacks *pAllocator,
                         VkPipeline *pPipelines) {
  ScopedPhaseTimer PhaseTimer(Phase::PipelineCompile);
  Device &Dev = *fromHandle<Device>(device);
  auto *Cache =
      pipelineCache ? fromHandle<PipelineCache>(pipelineCache) : nullptr;
  Allocator Alloc(pAllocator);
  VkResult Result = VK_SUCCESS;
  for (uint32_t I = 0; I != createInfoCount; ++I)
    pPipelines[I] = VK_NULL_HANDLE;
  for (uint32_t I = 0; I != createInfoCount; ++I) {
    const VkRayTracingPipelineCreateInfoKHR &CreateInfo = pCreateInfos[I];
    VkPipelineCreateFlags2 EffectiveFlags =
        resolvePipelineCreateFlags2(CreateInfo.flags, CreateInfo.pNext);
    CreateOutcome Outcome =
        createOne(Dev, Cache, CreateInfo, EffectiveFlags, Alloc);
    if (Outcome.Pipeline) {
      pPipelines[I] = toHandle<VkPipeline>(Outcome.Pipeline);
      continue;
    }
    if (Result == VK_SUCCESS || Outcome.Result != VK_PIPELINE_COMPILE_REQUIRED)
      Result = Outcome.Result;
    if (EffectiveFlags & VK_PIPELINE_CREATE_2_EARLY_RETURN_ON_FAILURE_BIT)
      break;
  }
  return Result;
}

} // namespace

RayTracingPipeline::RayTracingPipeline(bool IsLibrary,
                                       VkPipelineCreateFlags CreateFlags,
                                       std::vector<Stage> Stages,
                                       std::vector<Group> Groups,
                                       rt::RayPipelineLimits Limits,
                                       uint32_t RayFlags)
    : Pipeline(IsLibrary ? Kind::RayTracingLibrary : Kind::RayTracing,
               CreateFlags),
      Stages(std::move(Stages)), Groups(std::move(Groups)), Limits(Limits),
      RayFlags(RayFlags) {
  for (uint32_t I = 0; I != this->Groups.size(); ++I)
    GroupById.emplace(this->Groups[I].Id, I);
}

void feme::vulkan::encodeRayShaderGroupHandle(uint64_t Id, uint8_t *Out) {
  std::memset(Out, 0, RayShaderGroupHandleSize);
  uint64_t Check = Id ^ HandleCheckKey;
  std::memcpy(Out, &Id, sizeof(Id));
  std::memcpy(Out + sizeof(Id), &Check, sizeof(Check));
}

std::optional<uint64_t>
feme::vulkan::decodeRayShaderGroupHandle(const uint8_t *Handle) {
  uint64_t Words[RayShaderGroupHandleSize / sizeof(uint64_t)];
  std::memcpy(Words, Handle, RayShaderGroupHandleSize);
  if (llvm::all_of(Words, [](uint64_t W) { return W == 0; }))
    return 0;
  if (Words[0] == 0 || Words[1] != (Words[0] ^ HandleCheckKey) ||
      Words[2] != 0 || Words[3] != 0)
    return std::nullopt;
  return Words[0];
}

void RayTracingPipeline::writeHandle(uint32_t Index, uint8_t *Out) const {
  encodeRayShaderGroupHandle(Groups[Index].Id, Out);
}

std::optional<uint32_t>
RayTracingPipeline::resolveShaderGroup(const uint8_t *Record) const {
  std::optional<uint64_t> Id = decodeRayShaderGroupHandle(Record);
  if (Id && *Id == 0)
    return std::nullopt;
  if (Id) {
    auto It = GroupById.find(*Id);
    if (It != GroupById.end())
      return It->second;
  }
  return UINT32_MAX;
}

VkDeviceSize
RayTracingPipeline::groupStackSize(uint32_t Index,
                                   VkShaderGroupShaderKHR Shader) const {
  if (Index >= Groups.size())
    return 0;
  const Group &G = Groups[Index];
  uint32_t Stage = VK_SHADER_UNUSED_KHR;
  switch (Shader) {
  case VK_SHADER_GROUP_SHADER_GENERAL_KHR:
    Stage = G.General;
    break;
  case VK_SHADER_GROUP_SHADER_CLOSEST_HIT_KHR:
    Stage = G.ClosestHit;
    break;
  case VK_SHADER_GROUP_SHADER_ANY_HIT_KHR:
    Stage = G.AnyHit;
    break;
  case VK_SHADER_GROUP_SHADER_INTERSECTION_KHR:
    Stage = G.Intersection;
    break;
  default:
    break;
  }
  return Stage == VK_SHADER_UNUSED_KHR ? 0 : StageStackSizeEstimate;
}

namespace feme::vulkan {

VKAPI_ATTR VkResult VKAPI_CALL vkCreateRayTracingPipelinesKHR(
    VkDevice device, VkDeferredOperationKHR deferredOperation,
    VkPipelineCache pipelineCache, uint32_t createInfoCount,
    const VkRayTracingPipelineCreateInfoKHR *pCreateInfos,
    const VkAllocationCallbacks *pAllocator, VkPipeline *pPipelines) {
  if (!deferredOperation)
    return createPipelines(device, pipelineCache, createInfoCount, pCreateInfos,
                           pAllocator, pPipelines);
  // The spec keeps every parameter valid until the deferred operation
  // completes, so the work may read them later.
  for (uint32_t I = 0; I != createInfoCount; ++I)
    pPipelines[I] = VK_NULL_HANDLE;
  if (!fromHandle<DeferredOperation>(deferredOperation)->defer([=] {
        return createPipelines(device, pipelineCache, createInfoCount,
                               pCreateInfos, pAllocator, pPipelines);
      }))
    return VK_ERROR_UNKNOWN;
  return VK_OPERATION_DEFERRED_KHR;
}

VKAPI_ATTR VkResult VKAPI_CALL vkGetRayTracingShaderGroupHandlesKHR(
    VkDevice, VkPipeline pipeline, uint32_t firstGroup, uint32_t groupCount,
    size_t dataSize, void *pData) {
  auto *P = fromHandle<Pipeline>(pipeline);
  if (!P || (P->kind() != Pipeline::Kind::RayTracing &&
             P->kind() != Pipeline::Kind::RayTracingLibrary))
    return VK_ERROR_UNKNOWN;
  const auto &RT = static_cast<const RayTracingPipeline &>(*P);
  uint64_t End = uint64_t(firstGroup) + groupCount;
  if (End > RT.groups().size() ||
      dataSize < uint64_t(groupCount) * RayShaderGroupHandleSize)
    return VK_ERROR_UNKNOWN;
  auto *Out = static_cast<uint8_t *>(pData);
  for (uint32_t I = 0; I != groupCount; ++I)
    RT.writeHandle(firstGroup + I, Out + I * RayShaderGroupHandleSize);
  return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
vkGetRayTracingCaptureReplayShaderGroupHandlesKHR(
    VkDevice device, VkPipeline pipeline, uint32_t firstGroup,
    uint32_t groupCount, size_t dataSize, void *pData) {
  return feme::vulkan::vkGetRayTracingShaderGroupHandlesKHR(
      device, pipeline, firstGroup, groupCount, dataSize, pData);
}

VKAPI_ATTR VkDeviceSize VKAPI_CALL vkGetRayTracingShaderGroupStackSizeKHR(
    VkDevice, VkPipeline pipeline, uint32_t group,
    VkShaderGroupShaderKHR groupShader) {
  auto *P = fromHandle<Pipeline>(pipeline);
  if (!P || (P->kind() != Pipeline::Kind::RayTracing &&
             P->kind() != Pipeline::Kind::RayTracingLibrary))
    return 0;
  return static_cast<const RayTracingPipeline &>(*P).groupStackSize(
      group, groupShader);
}

} // namespace feme::vulkan
