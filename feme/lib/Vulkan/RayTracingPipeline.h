//===- RayTracingPipeline.h - VK_KHR_ray_tracing_pipeline -------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Ray tracing pipelines and pipeline libraries (roadmap J6/J7); see "Ray
// tracing pipelines" in feme/docs/FeMeVulkanDesign.md.
//
// Every stage compiles on its own into a `CachedPipelineArtifact` (shared
// through the pipeline caches like a compute stage). A pipeline holds its own
// stages and groups followed by every linked library's, flattened, so a
// linked pipeline never refers back to the library objects.
//
// Shader group handles are 32 bytes: a process-unique group id, the same id
// mixed with a constant (so a stray or forged handle is very unlikely to
// resolve), and zeros. A group keeps its id when its library is linked into
// another pipeline, so handles queried from a library stay valid in every
// pipeline that links it. An all-zero handle is the spec's null shader.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_LIB_VULKAN_RAYTRACINGPIPELINE_H
#define FEME_LIB_VULKAN_RAYTRACINGPIPELINE_H

#include "Pipeline.h"

#include "feme/RayTracing/Executor.h"

#include "llvm/ADT/ArrayRef.h"

#include <vulkan/vulkan_core.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

namespace feme::vulkan {

/// Size of a shader group handle (`shaderGroupHandleSize`).
constexpr uint32_t RayShaderGroupHandleSize = 32;
/// `maxRayRecursionDepth`.
constexpr uint32_t MaxRayRecursionDepth = 31;
/// `maxRayDispatchInvocationCount`.
constexpr uint32_t MaxRayDispatchInvocationCount = 1u << 30;

/// `VkShaderStageFlags` of every ray tracing stage.
constexpr VkShaderStageFlags RayTracingShaderStages =
    VK_SHADER_STAGE_RAYGEN_BIT_KHR | VK_SHADER_STAGE_ANY_HIT_BIT_KHR |
    VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR | VK_SHADER_STAGE_MISS_BIT_KHR |
    VK_SHADER_STAGE_INTERSECTION_BIT_KHR | VK_SHADER_STAGE_CALLABLE_BIT_KHR;

class RayTracingPipeline : public Pipeline,
                           public feme::raytracing::ShaderRecordResolver {
public:
  struct Stage {
    std::shared_ptr<CachedPipelineArtifact> Artifact;
    VkShaderStageFlagBits StageBit;
  };

  /// One shader group. Stage indices index `stages()`, or are
  /// `VK_SHADER_UNUSED_KHR`.
  struct Group {
    uint64_t Id;
    VkRayTracingShaderGroupTypeKHR Type;
    uint32_t General = VK_SHADER_UNUSED_KHR;
    uint32_t ClosestHit = VK_SHADER_UNUSED_KHR;
    uint32_t AnyHit = VK_SHADER_UNUSED_KHR;
    uint32_t Intersection = VK_SHADER_UNUSED_KHR;
  };

  RayTracingPipeline(bool IsLibrary, VkPipelineCreateFlags CreateFlags,
                     std::vector<Stage> Stages, std::vector<Group> Groups,
                     feme::raytracing::RayPipelineLimits Limits,
                     uint32_t RayFlags);

  llvm::ArrayRef<Stage> stages() const { return Stages; }
  llvm::ArrayRef<Group> groups() const { return Groups; }
  const feme::raytracing::RayPipelineLimits &limits() const { return Limits; }
  /// Ray flags forced onto every trace by the pipeline's skip flags.
  uint32_t rayFlags() const { return RayFlags; }

  /// Writes group \p Index's handle to \p Out (`RayShaderGroupHandleSize`
  /// bytes).
  void writeHandle(uint32_t Index, uint8_t *Out) const;

  /// `ShaderRecordResolver`: the group a record's handle names, `nullopt`
  /// for an all-zero handle, or `UINT32_MAX` (which the executor reports
  /// as an out-of-range group) for anything this pipeline does not
  /// recognize.
  std::optional<uint32_t>
  resolveShaderGroup(const uint8_t *Record) const override;

  /// `vkGetRayTracingShaderGroupStackSizeKHR`. Stages run on the native
  /// stack, so this is a fixed, conservative per-stage estimate.
  VkDeviceSize groupStackSize(uint32_t Group,
                              VkShaderGroupShaderKHR Shader) const;

private:
  std::vector<Stage> Stages;
  std::vector<Group> Groups;
  feme::raytracing::RayPipelineLimits Limits;
  uint32_t RayFlags;
  std::unordered_map<uint64_t, uint32_t> GroupById;
};

/// Builds the bytes of a handle naming group id \p Id.
void encodeRayShaderGroupHandle(uint64_t Id, uint8_t *Out);
/// The group id \p Handle names: 0 for an all-zero handle, `nullopt` for a
/// malformed one.
std::optional<uint64_t> decodeRayShaderGroupHandle(const uint8_t *Handle);

} // namespace feme::vulkan

#endif // FEME_LIB_VULKAN_RAYTRACINGPIPELINE_H
