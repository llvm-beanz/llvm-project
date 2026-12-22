//===- PhysicalDeviceInfo.h - Truthful device capabilities -----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Computes the one software `VkPhysicalDevice`'s immutable capabilities (see
// "Physical Device and Capabilities" in feme/docs/FeMeVulkanDesign.md):
// device identity, properties, limits, features, memory properties, and the
// single compute/transfer queue family. Nothing here is process-global
// mutable state -- `computePhysicalDeviceInfo` is a pure function of the
// host it runs on, called once per `VkInstance` (see "Goals": "multiple
// devices, queues, and pipeline compilations without mutable process-global
// FeMe state").
//
//===----------------------------------------------------------------------===//

#ifndef FEME_LIB_VULKAN_PHYSICALDEVICEINFO_H
#define FEME_LIB_VULKAN_PHYSICALDEVICEINFO_H

#include "llvm/ADT/ArrayRef.h"

#include <vulkan/vulkan_core.h>

#include <cstdint>
#include <vector>

// (roadmap SM-D4) `VK_EXT_cooperative_matrix_maintenance1` is newer than the
// Vulkan SDK headers this ICD builds against; these definitions match the
// registry's (VK-GL-CTS's vk.xml) and give way to the real ones once the
// headers catch up.
#ifndef VK_EXT_cooperative_matrix_maintenance1
#define VK_EXT_cooperative_matrix_maintenance1 1
#define VK_EXT_COOPERATIVE_MATRIX_MAINTENANCE_1_SPEC_VERSION 1
#define VK_EXT_COOPERATIVE_MATRIX_MAINTENANCE_1_EXTENSION_NAME                 \
  "VK_EXT_cooperative_matrix_maintenance1"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_MAINTENANCE_1_FEATURES_EXT \
  static_cast<VkStructureType>(1000659000)
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_INFO_2_EXT        \
  static_cast<VkStructureType>(1000659001)
#define VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_2_EXT                  \
  static_cast<VkStructureType>(1000659002)

typedef enum VkCooperativeMatrixFlagBitsEXT {
  VK_COOPERATIVE_MATRIX_SATURATING_ACCUMULATION_BIT_EXT = 0x00000001,
  VK_COOPERATIVE_MATRIX_FLAG_BITS_MAX_ENUM_EXT = 0x7FFFFFFF
} VkCooperativeMatrixFlagBitsEXT;
typedef VkFlags VkCooperativeMatrixFlagsEXT;

typedef struct VkPhysicalDeviceCooperativeMatrixInfo2EXT {
  VkStructureType sType;
  const void *pNext;
  VkScopeKHR scope;
  uint32_t invocations;
  uint32_t subgroupSize;
  VkCooperativeMatrixFlagsEXT flags;
} VkPhysicalDeviceCooperativeMatrixInfo2EXT;

typedef struct VkCooperativeMatrixProperties2EXT {
  VkStructureType sType;
  void *pNext;
  uint32_t MGranularity;
  uint32_t NGranularity;
  uint32_t KGranularity;
  VkComponentTypeKHR AType;
  VkComponentTypeKHR BType;
  VkComponentTypeKHR CType;
  VkComponentTypeKHR ResultType;
} VkCooperativeMatrixProperties2EXT;

typedef struct VkPhysicalDeviceCooperativeMatrixMaintenance1FeaturesEXT {
  VkStructureType sType;
  void *pNext;
  VkBool32 cooperativeMatrixProperties2;
  VkBool32 cooperativeMatrixReductions;
  VkBool32 cooperativeMatrixConversions;
  VkBool32 cooperativeMatrixPerElementOperations;
  VkBool32 cooperativeMatrixGetCoordinate;
} VkPhysicalDeviceCooperativeMatrixMaintenance1FeaturesEXT;
#endif

namespace feme::vulkan {

/// (roadmap J2/K5) The update-after-bind descriptor limit reported for every
/// descriptor class without a smaller non-update-after-bind limit to mirror
/// (see `fillDescriptorIndexingProperties` in EntryPoints.cpp).
inline constexpr uint32_t MaxUpdateAfterBindDescriptors = 1u << 20;

/// Roadmap H3 implements exactly Vulkan's mandatory `maxViewports` floor.
constexpr uint32_t MaxViewportCount = 16;

/// Every value this ICD needs to answer `vkGetPhysicalDevice*` with, computed
/// once and held immutably by the `PhysicalDevice` object. See "Physical
/// Device and Capabilities" for the truthfulness rules each field follows.
struct PhysicalDeviceInfo {
  VkPhysicalDeviceProperties Properties{};
  VkPhysicalDeviceFeatures Features{};
  VkPhysicalDeviceMemoryProperties MemoryProperties{};

  /// Every queue family this ICD reports, in `vkGetPhysicalDeviceQueue
  /// FamilyProperties` order (see "Queue families" and "Graphics queue
  /// family"). Family 0 is always the universal
  /// `GRAPHICS | COMPUTE | TRANSFER` family a software device with one
  /// worker pool truthfully has (adding graphics does *not* add a second
  /// family for that reason). Families 1 and 2 are narrower, restricted
  /// families (roadmap C7, "Queue family capability combinations"):
  /// `TRANSFER`-only and `COMPUTE | TRANSFER`-only (excluding `GRAPHICS`)
  /// respectively. Several mandatory CTS cases require a queue that
  /// excludes `GRAPHICS`/`COMPUTE` (e.g.
  /// `dEQP-VK.pipeline.*.timestamp.transfer_tests.*_transfer_queue`) or
  /// excludes only `GRAPHICS` (e.g. `dEQP-VK.api.buffer_marker.compute.*`),
  /// which the universal family can never satisfy by definition. Unlike the
  /// rejected "separate graphics family" alternative (see
  /// FeMeVulkanDesign.md's "Expose a separate graphics queue family"),
  /// neither claims an independent execution engine that does not exist --
  /// each only *restricts* what one logical submission queue promises to
  /// accept, which every worker-pool executor can honor regardless of how
  /// many engines back it.
  static constexpr uint32_t NumQueueFamilies = 3;
  VkQueueFamilyProperties QueueFamilies[NumQueueFamilies]{};

  /// The `VkPhysicalDeviceIDProperties::deviceUUID` value (a Vulkan 1.1
  /// core `Properties2` pNext struct); kept alongside
  /// `Properties.pipelineCacheUUID` rather than inside it since the two
  /// UUIDs are logically distinct even though both currently derive from
  /// the same inputs (see "Device identity").
  uint8_t DeviceUUID[VK_UUID_SIZE]{};

  /// Roadmap F11 (`VK_EXT_host_image_copy`/`hostImageCopy`):
  /// `VkPhysicalDeviceHostImageCopyProperties::optimalTilingLayoutUUID`,
  /// which "must be equal for two physical devices... if and only if" the
  /// same `VkImageCreateInfo` produces the same optimal-tiling memory
  /// layout on both -- derived the same way as `DeviceUUID` above (see
  /// "Device identity"), since `VK_IMAGE_TILING_OPTIMAL`/`_LINEAR` already
  /// resolve to the identical packed layout on this software rasterizer
  /// (Image.h's own file comment), making this ICD its own, and only,
  /// point of comparison today.
  uint8_t OptimalTilingLayoutUUID[VK_UUID_SIZE]{};

  /// Pinned device-wide wave size (see "Subgroup size"): FeMe's wave size is
  /// a compile-time constant chosen once per compilation from
  /// `{4, 8, 16, 32, 64, 128}`; Vulkan 1.1 requires a single
  /// `subgroupSize` for the whole device, so this is derived once here
  /// rather than per pipeline.
  uint32_t SubgroupSize = 0;
  /// The stages and operations this ICD truthfully supports for subgroup
  /// operations, reported through both `VkPhysicalDeviceSubgroupProperties`
  /// and the promoted `VkPhysicalDeviceVulkan11Properties`.
  VkShaderStageFlags SubgroupSupportedStages = 0;
  VkSubgroupFeatureFlags SubgroupSupportedOperations = 0;

  /// `VkDriverId` this build reports through
  /// `VkPhysicalDeviceDriverProperties`/`VkPhysicalDeviceVulkan12Properties`.
  /// Still `VK_DRIVER_ID_MAX_ENUM` until FeMe has a Khronos-assigned driver
  /// ID of its own (see "Device identity").
  VkDriverId DriverId = VK_DRIVER_ID_MAX_ENUM;
  VkConformanceVersion ConformanceVersion{};
  char DriverName[VK_MAX_DRIVER_NAME_SIZE]{};
  char DriverInfo[VK_MAX_DRIVER_INFO_SIZE]{};

  /// Roadmap C6 ("Mandatory 1.2 features and limits"): a device advertising
  /// apiVersion 1.2 must report these regardless of whether `multiview`
  /// itself is advertised (`dEQP-VK.api.info.vulkan1p2_limits_validation`
  /// checks them unconditionally once the API version is >= 1.2). They are
  /// derived host state, like `SubgroupSize` above, so they belong here
  /// rather than as another literal in `EntryPoints.cpp`'s `pNext` chain
  /// filler.
  ///
  /// `MaxMemoryAllocationSize` mirrors the single memory heap's real size
  /// (see `detectHostMemorySize`): a `malloc`-backed heap can satisfy one
  /// allocation as large as the whole heap, so this is honest rather than
  /// merely the spec's 1 GiB floor. `MaxTimelineSemaphoreValueDifference`
  /// is `UINT64_MAX`: a timeline semaphore's counter is a plain in-memory
  /// `uint64_t` compare (see `feme::vulkan::Semaphore`), so nothing about
  /// this ICD's implementation caps the difference between two values
  /// below the type's own range. (Roadmap H2) `MaxMultiviewViewCount` is
  /// 6, `MaxMultiviewInstanceIndex` is `2^27 - 1` -- both the spec's
  /// required minimum, since `multiview` (now advertised: see
  /// `RenderPass.cpp`'s `SubpassDescription::ViewMask` and
  /// `CommandBuffer.cpp`'s `runDraw` per-view loop) imposes no lower
  /// implementation-side cap of its own; `EntryPoints.cpp`'s
  /// `fillFeatures2Chain`/`VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_
  /// FEATURES` case is the feature bit itself.
  VkDeviceSize MaxMemoryAllocationSize = 0;
  uint32_t MaxPerSetDescriptors = 0;
  uint32_t MaxMultiviewViewCount = 0;
  uint32_t MaxMultiviewInstanceIndex = 0;
  uint64_t MaxTimelineSemaphoreValueDifference = 0;

  /// Roadmap E7 (`VK_EXT_subgroup_size_control`/`subgroupSizeControl` +
  /// `computeFullSubgroups`): unlike `SubgroupSize` above (the one pinned
  /// device-wide default), a compute pipeline may request any power-of-two
  /// wave size in `[MinSubgroupSize, MaxSubgroupSize]` through a
  /// `VkPipelineShaderStageRequiredSubgroupSizeCreateInfo` chained onto its
  /// `VkComputePipelineCreateInfo` -- `Pipeline.cpp`'s
  /// `compileComputePipeline` forwards it straight to
  /// `feme::cpu::JITOptions::WaveSize`, which `feme::cpu::resolveWaveSize`
  /// already validates against exactly this range (see WaveSize.h), so
  /// `MinSubgroupSize`/`MaxSubgroupSize` are simply
  /// `feme::cpu::MinWaveSize`/`MaxWaveSize` reported through the Vulkan API.
  /// `MaxComputeWorkgroupSubgroups` is the worst case (every subgroup at the
  /// smallest allowed size) that still fits within one compute workgroup's
  /// `maxComputeWorkGroupInvocations`. `RequiredSubgroupSizeStages` is
  /// `VK_SHADER_STAGE_COMPUTE_BIT` only: no other stage's pipeline creation
  /// consults a required-subgroup-size override yet.
  uint32_t MinSubgroupSize = 0;
  uint32_t MaxSubgroupSize = 0;
  uint32_t MaxComputeWorkgroupSubgroups = 0;
  VkShaderStageFlags RequiredSubgroupSizeStages = 0;

  /// Roadmap E14 (`VK_EXT_inline_uniform_block`/`inlineUniformBlock`): an
  /// inline uniform block's storage is a plain, arbitrarily-sized byte blob
  /// inside `feme::vulkan::DescriptorSet` (see Descriptor.h's file
  /// comment), so these caps are a policy choice, not a real hardware
  /// constraint -- simple spec-minimum floors, shared between the
  /// aggregate `VkPhysicalDeviceVulkan13Properties` case and the dedicated
  /// `VkPhysicalDeviceInlineUniformBlockProperties` case (EntryPoints.cpp)
  /// so the two always agree, the same reasoning `MaxPerSetDescriptors`
  /// above already established for `VkPhysicalDeviceMaintenance3Properties`.
  /// Each of these two doubles as its own `UpdateAfterBind` limit at both
  /// use sites (`maxPerStageDescriptorUpdateAfterBindInlineUniformBlocks`/
  /// `maxDescriptorSetUpdateAfterBindInlineUniformBlocks`): per spec those
  /// are required limits independent of
  /// `descriptorBindingInlineUniformBlockUpdateAfterBind` --
  /// `dEQP-VK.api.info.vulkan1p2_limits_validation.ext_inline_uniform_block`
  /// enforces the same floor on them unconditionally once this extension
  /// is advertised.
  uint32_t MaxInlineUniformBlockSize = 0;
  uint32_t MaxPerStageDescriptorInlineUniformBlocks = 0;
  uint32_t MaxDescriptorSetInlineUniformBlocks = 0;
  uint32_t MaxInlineUniformTotalSize = 0;
};

/// Computes the one physical device's capabilities from the host this
/// process is running on. Deterministic for a given host/build (see "Device
/// identity"'s UUID requirement), and safe to call more than once (e.g. once
/// per `VkInstance`).
PhysicalDeviceInfo computePhysicalDeviceInfo();

/// The device extensions this driver implements and advertises. An
/// extension appears here only once every command and feature it declares
/// is implemented -- never merely because Vulkan-Headers declares it (see
/// "Loader Integration"). V6 adds `VK_KHR_dynamic_rendering`, whose two
/// commands are core only in Vulkan 1.3 while this driver advertises 1.2;
/// `feme/utils/vk_gen_entrypoints.py`'s `SUPPORTED_EXTENSIONS` must list
/// exactly the same set.
llvm::ArrayRef<VkExtensionProperties> getSupportedDeviceExtensions();

/// (roadmap SM-D4) Whether `VK_KHR_cooperative_matrix`,
/// `VK_EXT_cooperative_matrix_maintenance1`, `VK_KHR_shader_bfloat16` and
/// `VK_EXT_shader_float8` (and their feature bits) are exposed. See
/// "Cooperative matrices" in FeMeVulkanDesign.md.
bool isCooperativeMatrixExposed();

/// The `vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR` answer: every
/// (A/B, C/Result, saturating) combination the CPU runtime's
/// `feme.cpu.coopmat.muladd` implements, all `Subgroup` scope.
llvm::ArrayRef<VkCooperativeMatrixPropertiesKHR>
getCooperativeMatrixProperties();

/// The `vkGetPhysicalDeviceCooperativeMatrixProperties2EXT` answer for
/// \p Info: the `getCooperativeMatrixProperties` combinations matching its
/// scope, subgroup size and saturating-accumulation flag, each with exact
/// (16x16x16) granularities. A `Workgroup` scope query, or one naming a
/// subgroup size this device cannot run, matches nothing.
std::vector<VkCooperativeMatrixProperties2EXT> getCooperativeMatrixProperties2(
    const VkPhysicalDeviceCooperativeMatrixInfo2EXT &Info);

} // namespace feme::vulkan

#endif // FEME_LIB_VULKAN_PHYSICALDEVICEINFO_H
