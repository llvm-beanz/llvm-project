//===- EntryPoints.cpp - Vulkan command implementations --------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "EntryPoints.h"
#include "AccelerationStructure.h"
#include "DeviceAddress.h"
#include "Format.h"
#include "GraphicsPipeline.h"
#include "HostImageCopy.h"
#include "Icd.h"
#include "Image.h"
#include "Objects.h"
#include "ProcAddr.h"
#include "RayTracingPipeline.h"
#include "Surface.h"

#include "feme/Graphics/LineRasterization.h"
#include "feme/RayTracing/AccelerationStructure.h"

#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/MathExtras.h"

#include <algorithm>
#include <cstring>

using namespace feme::vulkan;

namespace {

/// Implements the standard Vulkan "enumerate" pattern shared by every
/// `vkEnumerate*`/`vkGetPhysicalDevice*QueueFamilyProperties*` command: a
/// null `pProperties` reports the true count; a non-null one copies up to
/// `*pPropertyCount` entries and reports `VK_INCOMPLETE` if there were more.
template <typename T>
VkResult enumerate(uint32_t TrueCount, const T *Source, uint32_t *pCount,
                   T *pOut) {
  if (!pOut) {
    *pCount = TrueCount;
    return VK_SUCCESS;
  }
  uint32_t ToCopy = *pCount < TrueCount ? *pCount : TrueCount;
  for (uint32_t I = 0; I < ToCopy; ++I)
    pOut[I] = Source[I];
  *pCount = ToCopy;
  return ToCopy < TrueCount ? VK_INCOMPLETE : VK_SUCCESS;
}

/// (roadmap J2/K5) The single source of truth for every
/// `VkPhysicalDeviceDescriptorIndexingFeatures` member. Both the aggregate
/// `VkPhysicalDeviceVulkan12Features` struct and the pre-promotion
/// `VK_EXT_descriptor_indexing` struct use these exact member names, and
/// `dEQP-VK.api.info.vulkan1p2.feature_extensions_consistency` requires the
/// two to agree, so both cases fill through this one template.
///
/// Every member is `VK_TRUE`, which (together with
/// `VkPhysicalDeviceVulkan12Features::descriptorIndexing`, set separately by
/// its caller) satisfies the spec's "Feature Requirements" list for the
/// aggregate `descriptorIndexing` feature, required by
/// `VK_KHR_acceleration_structure`:
///  - Dynamic and non-uniform array indexing: a resource-array index is
///    carried as an ordinary SSA value into the bound-resource heap lookup
///    (`SPIRVResourceLowering.cpp`'s `BoundHandle`). In a SIMD stage,
///    `WaveUniformity` classifies that index (and therefore every resource
///    access fed by it) by its own data dependences, independently of the
///    SPIR-V `NonUniform` decoration, and `SIMDizePass` scalarizes a
///    resource/image call with any divergent operand per lane, so each lane
///    resolves its own descriptor (FeMeVulkanDesign.md "Descriptor Model").
///  - Update-after-bind / update-unused-while-pending: descriptor sets are
///    read when a submission executes, not when commands are recorded, and
///    `DescriptorSet` storage is mutex-guarded (roadmap L228(j)).
///  - Partially bound / variable count / runtime arrays: unwritten
///    descriptors are zero-filled and never dereferenced unless dynamically
///    used; `materializeHeap` clamps to the real element count (L12c).
template <typename T> void fillDescriptorIndexingFeatures(T &Features) {
  Features.shaderInputAttachmentArrayDynamicIndexing = VK_TRUE;
  Features.shaderUniformTexelBufferArrayDynamicIndexing = VK_TRUE;
  Features.shaderStorageTexelBufferArrayDynamicIndexing = VK_TRUE;
  Features.shaderUniformBufferArrayNonUniformIndexing = VK_TRUE;
  Features.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
  Features.shaderStorageBufferArrayNonUniformIndexing = VK_TRUE;
  Features.shaderStorageImageArrayNonUniformIndexing = VK_TRUE;
  Features.shaderInputAttachmentArrayNonUniformIndexing = VK_TRUE;
  Features.shaderUniformTexelBufferArrayNonUniformIndexing = VK_TRUE;
  Features.shaderStorageTexelBufferArrayNonUniformIndexing = VK_TRUE;
  Features.descriptorBindingUniformBufferUpdateAfterBind = VK_TRUE;
  Features.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
  Features.descriptorBindingStorageImageUpdateAfterBind = VK_TRUE;
  Features.descriptorBindingStorageBufferUpdateAfterBind = VK_TRUE;
  Features.descriptorBindingUniformTexelBufferUpdateAfterBind = VK_TRUE;
  Features.descriptorBindingStorageTexelBufferUpdateAfterBind = VK_TRUE;
  Features.descriptorBindingUpdateUnusedWhilePending = VK_TRUE;
  Features.descriptorBindingPartiallyBound = VK_TRUE;
  Features.descriptorBindingVariableDescriptorCount = VK_TRUE;
  Features.runtimeDescriptorArray = VK_TRUE;
}

/// (roadmap J2/K5) The single source of truth for every
/// `VkPhysicalDeviceDescriptorIndexingProperties` member, shared (like
/// `fillDescriptorIndexingFeatures`) by the aggregate
/// `VkPhysicalDeviceVulkan12Properties` struct and the pre-promotion
/// `VK_EXT_descriptor_indexing` struct, which
/// `dEQP-VK.api.info.vulkan1p2.property_extensions_consistency` requires to
/// agree.
///
/// Once `descriptorIndexing` is advertised, the spec's "Required Limits"
/// table raises most update-after-bind limits to at least 500000 and every
/// one of them must also be at least its non-update-after-bind counterpart
/// in `VkPhysicalDeviceLimits` (`PhysicalDeviceInfo.cpp`). This ICD has no
/// fixed-size descriptor heap: a set's bindings are ordinary host vectors
/// and the per-dispatch FeMe heap is sized from the pipeline's own binding
/// map, so `MaxUpdateAfterBind` (2^20) is a genuine, uncapped answer for the
/// unbounded classes. The small classes report exactly their
/// non-update-after-bind limits.
///
/// Every `*NonUniformIndexingNative` bit is `VK_FALSE`: a non-uniform index
/// is honored by per-lane scalarization, not natively. `quadDivergent
/// ImplicitLod` is `VK_FALSE` too: no test establishes well-defined
/// implicit-LOD results when the lanes of one quad select different
/// image/sampler descriptors, so the spec's always-conformant "undefined"
/// answer is the honest one.
template <typename T>
void fillDescriptorIndexingProperties(const VkPhysicalDeviceLimits &Limits,
                                      T &Props) {
  constexpr uint32_t MaxUpdateAfterBind = MaxUpdateAfterBindDescriptors;
  Props.maxUpdateAfterBindDescriptorsInAllPools = MaxUpdateAfterBind;
  Props.shaderUniformBufferArrayNonUniformIndexingNative = VK_FALSE;
  Props.shaderSampledImageArrayNonUniformIndexingNative = VK_FALSE;
  Props.shaderStorageBufferArrayNonUniformIndexingNative = VK_FALSE;
  Props.shaderStorageImageArrayNonUniformIndexingNative = VK_FALSE;
  Props.shaderInputAttachmentArrayNonUniformIndexingNative = VK_FALSE;
  // (roadmap H136) `robustBufferAccess` is unconditional, software
  // bounds-checked descriptor access with no per-pipeline opt-out, used
  // regardless of whether the descriptor was bound normally or via
  // update-after-bind. Leaving this `VK_FALSE` while advertising both
  // `robustBufferAccess` and update-after-bind would make enabling every
  // advertised feature illegal (`VUID-VkDeviceCreateInfo-robustBufferAccess-
  // 10247`).
  Props.robustBufferAccessUpdateAfterBind = VK_TRUE;
  Props.quadDivergentImplicitLod = VK_FALSE;
  Props.maxPerStageDescriptorUpdateAfterBindSamplers = MaxUpdateAfterBind;
  Props.maxPerStageDescriptorUpdateAfterBindUniformBuffers =
      Limits.maxPerStageDescriptorUniformBuffers;
  Props.maxPerStageDescriptorUpdateAfterBindStorageBuffers = MaxUpdateAfterBind;
  Props.maxPerStageDescriptorUpdateAfterBindSampledImages = MaxUpdateAfterBind;
  Props.maxPerStageDescriptorUpdateAfterBindStorageImages = MaxUpdateAfterBind;
  Props.maxPerStageDescriptorUpdateAfterBindInputAttachments =
      Limits.maxPerStageDescriptorInputAttachments;
  Props.maxPerStageUpdateAfterBindResources = MaxUpdateAfterBind;
  Props.maxDescriptorSetUpdateAfterBindSamplers = MaxUpdateAfterBind;
  Props.maxDescriptorSetUpdateAfterBindUniformBuffers =
      Limits.maxDescriptorSetUniformBuffers;
  Props.maxDescriptorSetUpdateAfterBindUniformBuffersDynamic =
      Limits.maxDescriptorSetUniformBuffersDynamic;
  Props.maxDescriptorSetUpdateAfterBindStorageBuffers = MaxUpdateAfterBind;
  Props.maxDescriptorSetUpdateAfterBindStorageBuffersDynamic =
      Limits.maxDescriptorSetStorageBuffersDynamic;
  Props.maxDescriptorSetUpdateAfterBindSampledImages = MaxUpdateAfterBind;
  Props.maxDescriptorSetUpdateAfterBindStorageImages = MaxUpdateAfterBind;
  Props.maxDescriptorSetUpdateAfterBindInputAttachments =
      Limits.maxDescriptorSetInputAttachments;
}

} // namespace

VKAPI_ATTR VkResult VKAPI_CALL feme::vulkan::vkCreateInstance(
    const VkInstanceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkInstance *pInstance) {
  // (roadmap H10) Only an extension this driver actually implements at the
  // instance level (`getSupportedInstanceExtensions`, Surface.h) may be
  // enabled -- mirroring `vkCreateDevice`'s own per-name validation loop
  // below for device-level extensions -- rather than V0's original blanket
  // "any nonzero count is refused" rule, now that a genuine instance
  // extension exists to validate against.
  for (uint32_t I = 0; I != pCreateInfo->enabledExtensionCount; ++I) {
    bool Supported = false;
    for (const VkExtensionProperties &Extension :
         getSupportedInstanceExtensions())
      Supported |= std::strcmp(Extension.extensionName,
                               pCreateInfo->ppEnabledExtensionNames[I]) == 0;
    if (!Supported)
      return VK_ERROR_EXTENSION_NOT_PRESENT;
  }

  Allocator Alloc(pAllocator);
  Instance *Obj =
      Alloc.create<Instance>(VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE, Alloc);
  if (!Obj)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  *pInstance = toHandle<VkInstance>(Obj);
  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL feme::vulkan::vkDestroyInstance(
    VkInstance instance, const VkAllocationCallbacks *pAllocator) {
  (void)pAllocator; // The instance's own allocator (recorded at creation) is
                    // authoritative, matching Vulkan's free-with-the-same-
                    // callbacks-used-to-allocate convention.
  if (!instance)
    return;
  Instance *Obj = fromHandle<Instance>(instance);
  Allocator Alloc = Obj->getAllocator();
  Alloc.destroy(Obj);
}

VKAPI_ATTR VkResult VKAPI_CALL
feme::vulkan::vkEnumerateInstanceVersion(uint32_t *pApiVersion) {
  // Roadmap D0 bumped this from 1.2 to 1.4 (see Roadmap.md §1.9.2). This
  // ICD still implements only a growing subset of 1.4's full mandatory
  // surface, exactly as it already did advertising 1.1 and then 1.2 --
  // VulkanCTSReport.md's "Roadmap D0: measured impact" records what
  // advertising the higher version costs against a stock CTS.
  *pApiVersion = VK_API_VERSION_1_4;
  return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
feme::vulkan::vkEnumerateInstanceExtensionProperties(
    const char *pLayerName, uint32_t *pPropertyCount,
    VkExtensionProperties *pProperties) {
  if (pLayerName)
    return VK_ERROR_LAYER_NOT_PRESENT;
  // (roadmap H10) Was `getSupportedDeviceExtensions()` -- every extension
  // that function lists is `type="device"` in `vk.xml` and belongs only in
  // `vkEnumerateDeviceExtensionProperties`'s answer; `VK_KHR_surface`/
  // `VK_EXT_headless_surface` (Surface.h) are this ICD's first
  // `type="instance"` extensions, so the two lists must finally differ.
  llvm::ArrayRef<VkExtensionProperties> Extensions =
      getSupportedInstanceExtensions();
  return enumerate<VkExtensionProperties>(
      static_cast<uint32_t>(Extensions.size()), Extensions.data(),
      pPropertyCount, pProperties);
}

VKAPI_ATTR VkResult VKAPI_CALL feme::vulkan::vkEnumerateInstanceLayerProperties(
    uint32_t *pPropertyCount, VkLayerProperties *pProperties) {
  return enumerate<VkLayerProperties>(0, nullptr, pPropertyCount, pProperties);
}

VKAPI_ATTR VkResult VKAPI_CALL feme::vulkan::vkEnumeratePhysicalDevices(
    VkInstance instance, uint32_t *pPhysicalDeviceCount,
    VkPhysicalDevice *pPhysicalDevices) {
  Instance *Obj = fromHandle<Instance>(instance);
  VkPhysicalDevice Handle =
      toHandle<VkPhysicalDevice>(&Obj->getPhysicalDevice());
  return enumerate<VkPhysicalDevice>(1, &Handle, pPhysicalDeviceCount,
                                     pPhysicalDevices);
}

VKAPI_ATTR VkResult VKAPI_CALL feme::vulkan::vkEnumeratePhysicalDeviceGroups(
    VkInstance instance, uint32_t *pPhysicalDeviceGroupCount,
    VkPhysicalDeviceGroupProperties *pPhysicalDeviceGroupProperties) {
  Instance *Obj = fromHandle<Instance>(instance);
  VkPhysicalDeviceGroupProperties Group{};
  Group.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GROUP_PROPERTIES;
  Group.physicalDeviceCount = 1;
  Group.physicalDevices[0] =
      toHandle<VkPhysicalDevice>(&Obj->getPhysicalDevice());
  Group.subsetAllocation = VK_FALSE;
  return enumerate<VkPhysicalDeviceGroupProperties>(
      1, &Group, pPhysicalDeviceGroupCount, pPhysicalDeviceGroupProperties);
}

VKAPI_ATTR void VKAPI_CALL feme::vulkan::vkGetDeviceGroupPeerMemoryFeatures(
    VkDevice, uint32_t, uint32_t, uint32_t,
    VkPeerMemoryFeatureFlags *pPeerMemoryFeatures) {
  // Every legal call has `localDeviceIndex != remoteDeviceIndex` (a Vulkan
  // valid-usage requirement), which this ICD's single-physical-device
  // group (`vkEnumeratePhysicalDeviceGroups` above) can never actually
  // satisfy -- there is no second, remote device to report a peer-memory
  // capability toward, so the correct answer is always "none".
  *pPeerMemoryFeatures = 0;
}

VKAPI_ATTR void VKAPI_CALL feme::vulkan::vkGetPhysicalDeviceProperties(
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties *pProperties) {
  *pProperties =
      fromHandle<PhysicalDevice>(physicalDevice)->getInfo().Properties;
}

namespace {

void fillDriverProperties(const PhysicalDeviceInfo &Info,
                          VkPhysicalDeviceDriverProperties &Props) {
  Props.driverID = Info.DriverId;
  Props.conformanceVersion = Info.ConformanceVersion;
  std::memcpy(Props.driverName, Info.DriverName, sizeof(Info.DriverName));
  std::memcpy(Props.driverInfo, Info.DriverInfo, sizeof(Info.DriverInfo));
}

/// Fills every Vulkan 1.1 core `pNext` extension struct this ICD recognizes
/// in a `VkPhysicalDeviceProperties2`/`Features2` chain. An application must
/// not chain a struct for a feature/extension it didn't enable, so any
/// unrecognized `sType` is left untouched, per the Vulkan specification.
void fillProperties2Chain(const PhysicalDeviceInfo &Info, void *pNext) {
  for (auto *Base = static_cast<VkBaseOutStructure *>(pNext); Base;
       Base = Base->pNext) {
    switch (Base->sType) {
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES: {
      auto *Subgroup =
          reinterpret_cast<VkPhysicalDeviceSubgroupProperties *>(Base);
      Subgroup->subgroupSize = Info.SubgroupSize;
      Subgroup->supportedStages = Info.SubgroupSupportedStages;
      Subgroup->supportedOperations = Info.SubgroupSupportedOperations;
      Subgroup->quadOperationsInAllStages = VK_FALSE;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES: {
      auto *Props11 =
          reinterpret_cast<VkPhysicalDeviceVulkan11Properties *>(Base);
      // (roadmap C6) The promoted twin of
      // `VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES` below; both must
      // agree (`dEQP-VK.api.info.vulkan1p2.property_extensions_consistency`).
      std::memcpy(Props11->deviceUUID, Info.DeviceUUID, VK_UUID_SIZE);
      std::memcpy(Props11->driverUUID, Info.Properties.pipelineCacheUUID,
                  VK_UUID_SIZE);
      std::memset(Props11->deviceLUID, 0, VK_LUID_SIZE);
      Props11->deviceLUIDValid = VK_FALSE;
      Props11->deviceNodeMask = 1;
      Props11->subgroupSize = Info.SubgroupSize;
      Props11->subgroupSupportedStages = Info.SubgroupSupportedStages;
      Props11->subgroupSupportedOperations = Info.SubgroupSupportedOperations;
      Props11->subgroupQuadOperationsInAllStages = VK_FALSE;
      // (roadmap H2) `multiview` is now advertised, but
      // `maxMultiviewViewCount`/`maxMultiviewInstanceIndex` still just
      // report their required minimum -- see PhysicalDeviceInfo.h's field
      // comment. `maxMemoryAllocationSize`/`maxPerSetDescriptors` are
      // `VK_KHR_maintenance3`'s own fields, promoted here unchanged; see
      // the `VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES`
      // case below for the dedicated-struct twin these must agree with.
      Props11->maxMultiviewViewCount = Info.MaxMultiviewViewCount;
      Props11->maxMultiviewInstanceIndex = Info.MaxMultiviewInstanceIndex;
      Props11->maxMemoryAllocationSize = Info.MaxMemoryAllocationSize;
      Props11->maxPerSetDescriptors = Info.MaxPerSetDescriptors;
      // (roadmap C6) Explicitly written, not merely left at whatever the
      // caller's own buffer held: `dEQP-VK.api.info.vulkan1p2.properties`
      // fills every promoted-struct buffer with a guard pattern before the
      // call and fails if any field the offset table lists is
      // unmodified. `pointClippingBehavior`'s default (`0`, "all clip
      // planes") is already correct for a device advertising no user clip
      // planes; `protectedNoFault` is false since protected memory is not
      // advertised.
      Props11->pointClippingBehavior =
          VK_POINT_CLIPPING_BEHAVIOR_ALL_CLIP_PLANES;
      Props11->protectedNoFault = VK_FALSE;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_PROPERTIES: {
      auto *Multiview =
          reinterpret_cast<VkPhysicalDeviceMultiviewProperties *>(Base);
      Multiview->maxMultiviewViewCount = Info.MaxMultiviewViewCount;
      Multiview->maxMultiviewInstanceIndex = Info.MaxMultiviewInstanceIndex;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES: {
      auto *Maintenance3 =
          reinterpret_cast<VkPhysicalDeviceMaintenance3Properties *>(Base);
      Maintenance3->maxPerSetDescriptors = Info.MaxPerSetDescriptors;
      Maintenance3->maxMemoryAllocationSize = Info.MaxMemoryAllocationSize;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_PROPERTIES: {
      auto *TimelineSemaphore =
          reinterpret_cast<VkPhysicalDeviceTimelineSemaphoreProperties *>(Base);
      TimelineSemaphore->maxTimelineSemaphoreValueDifference =
          Info.MaxTimelineSemaphoreValueDifference;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES: {
      auto *IdProps = reinterpret_cast<VkPhysicalDeviceIDProperties *>(Base);
      std::memcpy(IdProps->deviceUUID, Info.DeviceUUID, VK_UUID_SIZE);
      std::memcpy(IdProps->driverUUID, Info.Properties.pipelineCacheUUID,
                  VK_UUID_SIZE);
      // Only meaningful when `deviceLUIDValid` is true (it is not), but
      // still explicitly zeroed rather than left as whatever the caller's
      // own buffer held -- see the guard-pattern comment on
      // `VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES` above.
      std::memset(IdProps->deviceLUID, 0, VK_LUID_SIZE);
      IdProps->deviceLUIDValid = VK_FALSE;
      IdProps->deviceNodeMask = 1;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROTECTED_MEMORY_PROPERTIES: {
      // (roadmap C6) The promoted twin of `Vulkan11Properties.protectedNoFault`
      // above; both must agree (protected memory is not advertised).
      auto *ProtectedMemory =
          reinterpret_cast<VkPhysicalDeviceProtectedMemoryProperties *>(Base);
      ProtectedMemory->protectedNoFault = VK_FALSE;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES: {
      auto *DriverProps =
          reinterpret_cast<VkPhysicalDeviceDriverProperties *>(Base);
      fillDriverProperties(Info, *DriverProps);
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_POINT_CLIPPING_PROPERTIES: {
      // (roadmap C6) The promoted twin of
      // `Vulkan11Properties.pointClippingBehavior` above; both must agree.
      auto *PointClipping =
          reinterpret_cast<VkPhysicalDevicePointClippingProperties *>(Base);
      PointClipping->pointClippingBehavior =
          VK_POINT_CLIPPING_BEHAVIOR_ALL_CLIP_PLANES;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FLOAT_CONTROLS_PROPERTIES: {
      // (roadmap C6, F3, F15a, F15b, L414(a)) The promoted twin of the
      // float-controls half of `VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_
      // PROPERTIES` below; both must agree. `DenormPreserve`/
      // `RoundingModeRTE`/`SignedZeroInfNanPreserve` execution modes are
      // honored by construction (see `ExecutionModePattern`/
      // `collectEntryPoints` in feme/lib/Conversion/SPIRVToLLVM: no FP op
      // conversion pattern ever sets a fast-math flag that would let LLVM
      // codegen discard a signed zero, an infinity, or a NaN), and
      // `FloatControlArithmeticPattern` (SPIRVToLLVMPatterns.cpp) now
      // actually produces truncating-rounding-mode code for `RoundingModeRTZ`
      // and flushed-denormal code for `DenormFlushToZero`, at every width,
      // rather than only diagnosing (or, for `DenormFlushToZero`, rejecting
      // outright) a shader that asks for either -- but `RoundingModeRTZ`/
      // `DenormFlushToZero`/`RoundingModeRTE`/`DenormPreserve` stay
      // conservatively `VK_FALSE` at every width: a targeted CTS run
      // flipping them to `VK_TRUE` found every
      // `dEQP-VK.spirv_assembly.instruction.compute.float_controls.fp32.*`
      // case that reaches pipeline creation (i.e. is not already
      // `NotSupported` on an unrelated missing feature) fails there instead
      // of passing, on a completely unrelated, pre-existing gap:
      // `feme::cpu`'s resource-lowering cannot yet raise the small,
      // 2-element runtime-sized storage-buffer bindings these generated
      // shaders declare ("register-bound resource handle ... cannot
      // normalize into a heap access or the root-constant block") --
      // nothing to do with float controls at all. Advertising `VK_TRUE`
      // for those fields would trade a graceful `NotSupported` skip for an
      // outright CTS `Fail` until that gap closes; see agent_thoughts.md's
      // F15a and F15b entries.
      //
      // `SignedZeroInfNanPreserve` does not share that risk: unlike the
      // other four execution modes above, it describes behavior FeMe's
      // codegen gives unconditionally (see this comment's first paragraph),
      // not a conditionally-lowered one, so there is no resource-lowering
      // path for it to trip over. Verified empirically (`L414(a)`): flipping
      // `shaderSignedZeroInfNanPreserveFloat{16,32}` to `VK_TRUE` alone (
      // `RoundingModeRTZ`/`DenormFlushToZero`/etc. left untouched) makes
      // every previously-`NotSupported`-only-on-this-property
      // `dEQP-VK.spirv_assembly.instruction.compute.float_controls.
      // {fp16,fp32}.*signed_zero*` case reach pipeline creation and pass --
      // 0 new Fails across the full `fp16`/`fp32` `float_controls.*` buckets
      // (1,925 cases total). `Float64` stays `VK_FALSE`: `shaderFloat64`
      // itself is not advertised (no `case` sets it `VK_TRUE` anywhere in
      // this file), so there is no shader that could even declare this
      // execution mode at that width, and the Vulkan-1.4-roadmap-profile
      // validation this was raised for (`vulkan1p4_limits_validation.
      // general`) never flagged `Float64` in the first place -- raising it
      // would be an unrequested, untested change with zero behavioral
      // effect, not a conformance fix.
      auto *FloatControls =
          reinterpret_cast<VkPhysicalDeviceFloatControlsProperties *>(Base);
      FloatControls->denormBehaviorIndependence =
          VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_NONE;
      FloatControls->roundingModeIndependence =
          VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_NONE;
      FloatControls->shaderSignedZeroInfNanPreserveFloat16 = VK_TRUE;
      FloatControls->shaderSignedZeroInfNanPreserveFloat32 = VK_TRUE;
      FloatControls->shaderSignedZeroInfNanPreserveFloat64 = VK_FALSE;
      FloatControls->shaderDenormPreserveFloat16 = VK_FALSE;
      FloatControls->shaderDenormPreserveFloat32 = VK_FALSE;
      FloatControls->shaderDenormPreserveFloat64 = VK_FALSE;
      FloatControls->shaderDenormFlushToZeroFloat16 = VK_FALSE;
      FloatControls->shaderDenormFlushToZeroFloat32 = VK_FALSE;
      FloatControls->shaderDenormFlushToZeroFloat64 = VK_FALSE;
      FloatControls->shaderRoundingModeRTEFloat16 = VK_FALSE;
      FloatControls->shaderRoundingModeRTEFloat32 = VK_FALSE;
      FloatControls->shaderRoundingModeRTEFloat64 = VK_FALSE;
      FloatControls->shaderRoundingModeRTZFloat16 = VK_FALSE;
      FloatControls->shaderRoundingModeRTZFloat32 = VK_FALSE;
      FloatControls->shaderRoundingModeRTZFloat64 = VK_FALSE;
      break;
    }
    // (roadmap L412(b)) The promoted twin of the filter-minmax half of
    // `VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES` above;
    // both must agree
    // (`dEQP-VK.api.info.get_physical_device_properties2.properties.basic`).
    // This dedicated struct had no `case` of its own at all -- see
    // `fillFeatures2Chain`'s own, now-fixed version of this exact bug
    // (roadmap L412(a)) for the general mechanism (an unmatched `sType`
    // falls through this `switch` untouched, caught by the same
    // double-query/byte-pattern-pre-fill consistency-check technique).
    // (roadmap K6g) Both fields now `VK_TRUE`: `filterMinmaxSingleComponentFormats`
    // is truthful because `formatFeatureFlags` (Format.cpp) advertises
    // `SAMPLED_IMAGE_FILTER_MINMAX_BIT` for every linearly-filterable
    // format, a strict superset of the single-component-only minimum the
    // spec requires; `filterMinmaxImageComponentMapping` is truthful
    // because every per-tap texel fetch already applies the image view's
    // component swizzle (`ApplySwizzle=1`) *before* the min/max reduction
    // runs, so a non-identity mapping and reduction compose correctly
    // (both are per-component operations, applied independently per
    // channel -- there is no order-of-operations hazard between them).
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_FILTER_MINMAX_PROPERTIES: {
      auto *SamplerFilterMinmax =
          reinterpret_cast<VkPhysicalDeviceSamplerFilterMinmaxProperties *>(
              Base);
      SamplerFilterMinmax->filterMinmaxSingleComponentFormats = VK_TRUE;
      SamplerFilterMinmax->filterMinmaxImageComponentMapping = VK_TRUE;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_STENCIL_RESOLVE_PROPERTIES: {
      // (roadmap K6) The promoted twin of the resolve-mode half of
      // `VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES` below;
      // both must agree. Only `VK_RESOLVE_MODE_SAMPLE_ZERO_BIT` is
      // implemented (`RenderPass.cpp`'s `vkCreateRenderPass2`/
      // `Executor.cpp`'s depth/stencil resolve step) -- the one mode every
      // `VK_KHR_depth_stencil_resolve` implementation must support, so
      // advertising only it is truthful even though `AVERAGE`/`MIN`/`MAX`
      // remain unimplemented. `independentResolveNone`/`independentResolve`
      // stay `VK_FALSE`: with only one non-`NONE` mode to choose from,
      // this ICD never lets the stencil resolve mode differ from the
      // depth one when both are requested, the most conservative legal
      // answer.
      auto *DepthStencilResolve =
          reinterpret_cast<VkPhysicalDeviceDepthStencilResolveProperties *>(
              Base);
      DepthStencilResolve->supportedDepthResolveModes =
          VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
      DepthStencilResolve->supportedStencilResolveModes =
          VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
      DepthStencilResolve->independentResolveNone = VK_FALSE;
      DepthStencilResolve->independentResolve = VK_FALSE;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES: {
      auto *Props12 =
          reinterpret_cast<VkPhysicalDeviceVulkan12Properties *>(Base);
      Props12->driverID = Info.DriverId;
      Props12->conformanceVersion = Info.ConformanceVersion;
      std::memcpy(Props12->driverName, Info.DriverName,
                  sizeof(Info.DriverName));
      std::memcpy(Props12->driverInfo, Info.DriverInfo,
                  sizeof(Info.DriverInfo));
      // (roadmap C6/K6/L414(a)) Every remaining field is written explicitly,
      // for the same guard-pattern reason `VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_
      // VULKAN_1_2_FEATURES` documents. Most of these reflect no real
      // capability this ICD implements (no explicit SPIR-V float-controls
      // handling beyond the two exceptions below), so every one of those is the
      // conservative "least capable, always-safe" value rather than an
      // aspirational one -- `VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_NONE`
      // (every bit width must share the same float-controls execution
      // mode). Two exceptions: `supportedDepthResolveModes`/
      // `supportedStencilResolveModes` below (`VK_KHR_depth_stencil_resolve`,
      // roadmap K6, implemented for `VK_RESOLVE_MODE_SAMPLE_ZERO_BIT` -- see
      // `VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_STENCIL_RESOLVE_PROPERTIES`
      // above's comment, which both structs must agree with), and
      // `shaderSignedZeroInfNanPreserveFloat{16,32}` just below
      // (`VK_KHR_shader_float_controls`, roadmap L414(a): genuinely honored
      // at every width FeMe advertises a float type for -- see
      // `VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FLOAT_CONTROLS_PROPERTIES`
      // above's comment, which both structs must agree with). See that same
      // comment for why `shaderRoundingModeRTZFloat{16,32,64}`/
      // `shaderDenormFlushToZeroFloat{16,32,64}` stay `VK_FALSE` too, despite
      // roadmap F15a/F15b's `FloatControlArithmeticPattern` now genuinely
      // producing that code.
      Props12->denormBehaviorIndependence =
          VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_NONE;
      Props12->roundingModeIndependence =
          VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_NONE;
      Props12->shaderSignedZeroInfNanPreserveFloat16 = VK_TRUE;
      Props12->shaderSignedZeroInfNanPreserveFloat32 = VK_TRUE;
      Props12->shaderSignedZeroInfNanPreserveFloat64 = VK_FALSE;
      Props12->shaderDenormPreserveFloat16 = VK_FALSE;
      Props12->shaderDenormPreserveFloat32 = VK_FALSE;
      Props12->shaderDenormPreserveFloat64 = VK_FALSE;
      Props12->shaderDenormFlushToZeroFloat16 = VK_FALSE;
      Props12->shaderDenormFlushToZeroFloat32 = VK_FALSE;
      Props12->shaderDenormFlushToZeroFloat64 = VK_FALSE;
      Props12->shaderRoundingModeRTEFloat16 = VK_FALSE;
      Props12->shaderRoundingModeRTEFloat32 = VK_FALSE;
      Props12->shaderRoundingModeRTEFloat64 = VK_FALSE;
      Props12->shaderRoundingModeRTZFloat16 = VK_FALSE;
      Props12->shaderRoundingModeRTZFloat32 = VK_FALSE;
      Props12->shaderRoundingModeRTZFloat64 = VK_FALSE;
      fillDescriptorIndexingProperties(Info.Properties.limits, *Props12);
      Props12->supportedDepthResolveModes = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
      Props12->supportedStencilResolveModes = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
      Props12->independentResolveNone = VK_FALSE;
      Props12->independentResolve = VK_FALSE;
      // (roadmap K6g) Must agree with the dedicated
      // `VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_FILTER_MINMAX_PROPERTIES`
      // case's own identical comment above.
      Props12->filterMinmaxSingleComponentFormats = VK_TRUE;
      Props12->filterMinmaxImageComponentMapping = VK_TRUE;
      // (roadmap C6) The promoted twin of
      // `VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_PROPERTIES`
      // above; both must agree; see PhysicalDeviceInfo.h's field comment
      // for why this is `UINT64_MAX` rather than the spec's `2^31-1` floor.
      Props12->maxTimelineSemaphoreValueDifference =
          Info.MaxTimelineSemaphoreValueDifference;
      // (roadmap C6) Required unconditionally once apiVersion >= 1.2
      // (`dEQP-VK.api.info.vulkan1p2_limits_validation.general`). (Roadmap
      // H8f) This used to be honest at the trivial `VK_SAMPLE_COUNT_1_BIT`
      // minimum because no integer color format was an accepted
      // color-attachment format at all -- stale since H8p added real
      // fragment-output write support for 7 of them
      // (`isIntegerColorAttachmentFormat`, RuntimeABI.h;
      // `isSupportedColorAttachmentFormat`, RenderPass.cpp). Nothing in
      // the multisample render path (`Executor.cpp`'s `executeDraws`,
      // whose per-sample color/depth/stencil writes never branch on a
      // format's integer-ness) limits a multisample integer-format
      // attachment differently from a multisample float one, so this now
      // matches `framebufferColorSampleCounts` above exactly.
      Props12->framebufferIntegerColorSampleCounts =
          VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_2_BIT |
          VK_SAMPLE_COUNT_4_BIT | VK_SAMPLE_COUNT_8_BIT;
      break;
    }
    // (roadmap L12b) `VK_EXT_descriptor_indexing`'s own pre-promotion
    // properties struct: `dEQP-VK.api.info.vulkan1p2.property_extensions_
    // consistency` cross-checks every field here against the aggregate
    // `VkPhysicalDeviceVulkan12Properties` case above, so every field must
    // agree exactly with its counterpart there.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES_EXT: {
      auto *Props =
          reinterpret_cast<VkPhysicalDeviceDescriptorIndexingPropertiesEXT *>(
              Base);
      fillDescriptorIndexingProperties(Info.Properties.limits, *Props);
      break;
    }
    // (roadmap E2) The aggregate `VkPhysicalDeviceVulkan13Properties`
    // struct: every one of its 46 limit fields is written explicitly, for
    // the same guard-pattern reason `VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_
    // VULKAN_1_2_PROPERTIES` above documents. Every field here is a
    // conservative, honest `0`/`VK_FALSE`: `dEQP-VK.api.info.vulkan1p3.
    // property_extensions_consistency` cross-checks *each one* of them
    // against its own pre-promotion, per-extension dedicated struct (e.g.
    // `VkPhysicalDeviceSubgroupSizeControlProperties`,
    // `VkPhysicalDeviceTexelBufferAlignmentProperties`,
    // `VkPhysicalDeviceMaintenance4Properties`) once apiVersion >= 1.3,
    // the same way `dEQP-VK.api.info.vulkan1p3.feature_extensions_
    // consistency` cross-checked `dynamicRendering` before E1. None of
    // those dedicated structs has a `vkGetPhysicalDeviceProperties2` case
    // of its own yet, so they all still read as zero -- claiming a real,
    // nonzero value here (e.g. this ICD's actual `minTexelBufferOffset
    // Alignment` for `storageTexelBufferOffsetAlignmentBytes`) would
    // *disagree* with that zero and regress a currently-passing
    // consistency case rather than close one. Each field's own later row
    // (E7's `subgroupSizeControl`, E8's `shaderIntegerDotProduct`, E18's
    // `VK_EXT_texel_buffer_alignment`, E4's `VK_KHR_maintenance4`, ...) is
    // therefore the one that gets to raise it, in lockstep with adding
    // that row's own dedicated-struct case so the two stay honestly in
    // sync -- exactly how `dynamicRendering`'s dedicated
    // `VkPhysicalDeviceDynamicRenderingFeatures` case and the aggregate
    // `VkPhysicalDeviceVulkan13Features` case above agree today.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES: {
      auto *Props13 =
          reinterpret_cast<VkPhysicalDeviceVulkan13Properties *>(Base);
      // (roadmap E7) `subgroupSizeControl` is implemented (Pipeline.cpp's
      // `compileComputePipeline` honors a chained
      // `VkPipelineShaderStageRequiredSubgroupSizeCreateInfo`), so these
      // four agree with the dedicated
      // `VkPhysicalDeviceSubgroupSizeControlProperties` case below, exactly
      // like `maxCombinedImageSamplerDescriptorCount`/E6 already does for
      // its own field.
      Props13->minSubgroupSize = Info.MinSubgroupSize;
      Props13->maxSubgroupSize = Info.MaxSubgroupSize;
      Props13->maxComputeWorkgroupSubgroups = Info.MaxComputeWorkgroupSubgroups;
      Props13->requiredSubgroupSizeStages = Info.RequiredSubgroupSizeStages;
      // (roadmap E14) `inlineUniformBlock` is implemented (Descriptor.{h,cpp}'s
      // byte-blob descriptor storage); these six limits agree with the
      // dedicated `VkPhysicalDeviceInlineUniformBlockProperties` case
      // below, exactly like `subgroupSizeControl`'s four fields above. The
      // two `UpdateAfterBind` variants equal their non-`UpdateAfterBind`
      // counterparts (rather than `0`): per spec, both are required limits
      // independent of `descriptorBindingInlineUniformBlockUpdateAfterBind`
      // --
      // `dEQP-VK.api.info.vulkan1p2_limits_validation.ext_inline_uniform_
      // block` enforces the same `>= 4` floor on them unconditionally
      // once this extension is advertised, `0` or not.
      Props13->maxInlineUniformBlockSize = Info.MaxInlineUniformBlockSize;
      Props13->maxPerStageDescriptorInlineUniformBlocks =
          Info.MaxPerStageDescriptorInlineUniformBlocks;
      Props13->maxPerStageDescriptorUpdateAfterBindInlineUniformBlocks =
          Info.MaxPerStageDescriptorInlineUniformBlocks;
      Props13->maxDescriptorSetInlineUniformBlocks =
          Info.MaxDescriptorSetInlineUniformBlocks;
      Props13->maxDescriptorSetUpdateAfterBindInlineUniformBlocks =
          Info.MaxDescriptorSetInlineUniformBlocks;
      Props13->maxInlineUniformTotalSize = Info.MaxInlineUniformTotalSize;
      // (roadmap E8) All 36 `integerDotProduct*Accelerated` bits: no
      // `OpSDot`/`OpUDot`/`OpSUDot`-family lowering exists yet, so every
      // one is honestly `VK_FALSE` until that row lands.
      Props13->integerDotProduct8BitUnsignedAccelerated = VK_FALSE;
      Props13->integerDotProduct8BitSignedAccelerated = VK_FALSE;
      Props13->integerDotProduct8BitMixedSignednessAccelerated = VK_FALSE;
      Props13->integerDotProduct4x8BitPackedUnsignedAccelerated = VK_FALSE;
      Props13->integerDotProduct4x8BitPackedSignedAccelerated = VK_FALSE;
      Props13->integerDotProduct4x8BitPackedMixedSignednessAccelerated =
          VK_FALSE;
      Props13->integerDotProduct16BitUnsignedAccelerated = VK_FALSE;
      Props13->integerDotProduct16BitSignedAccelerated = VK_FALSE;
      Props13->integerDotProduct16BitMixedSignednessAccelerated = VK_FALSE;
      Props13->integerDotProduct32BitUnsignedAccelerated = VK_FALSE;
      Props13->integerDotProduct32BitSignedAccelerated = VK_FALSE;
      Props13->integerDotProduct32BitMixedSignednessAccelerated = VK_FALSE;
      Props13->integerDotProduct64BitUnsignedAccelerated = VK_FALSE;
      Props13->integerDotProduct64BitSignedAccelerated = VK_FALSE;
      Props13->integerDotProduct64BitMixedSignednessAccelerated = VK_FALSE;
      Props13->integerDotProductAccumulatingSaturating8BitUnsignedAccelerated =
          VK_FALSE;
      Props13->integerDotProductAccumulatingSaturating8BitSignedAccelerated =
          VK_FALSE;
      Props13
          ->integerDotProductAccumulatingSaturating8BitMixedSignednessAccelerated =
          VK_FALSE;
      Props13
          ->integerDotProductAccumulatingSaturating4x8BitPackedUnsignedAccelerated =
          VK_FALSE;
      Props13
          ->integerDotProductAccumulatingSaturating4x8BitPackedSignedAccelerated =
          VK_FALSE;
      Props13
          ->integerDotProductAccumulatingSaturating4x8BitPackedMixedSignednessAccelerated =
          VK_FALSE;
      Props13->integerDotProductAccumulatingSaturating16BitUnsignedAccelerated =
          VK_FALSE;
      Props13->integerDotProductAccumulatingSaturating16BitSignedAccelerated =
          VK_FALSE;
      Props13
          ->integerDotProductAccumulatingSaturating16BitMixedSignednessAccelerated =
          VK_FALSE;
      Props13->integerDotProductAccumulatingSaturating32BitUnsignedAccelerated =
          VK_FALSE;
      Props13->integerDotProductAccumulatingSaturating32BitSignedAccelerated =
          VK_FALSE;
      Props13
          ->integerDotProductAccumulatingSaturating32BitMixedSignednessAccelerated =
          VK_FALSE;
      Props13->integerDotProductAccumulatingSaturating64BitUnsignedAccelerated =
          VK_FALSE;
      Props13->integerDotProductAccumulatingSaturating64BitSignedAccelerated =
          VK_FALSE;
      Props13
          ->integerDotProductAccumulatingSaturating64BitMixedSignednessAccelerated =
          VK_FALSE;
      // (roadmap E18) `VK_EXT_texel_buffer_alignment`: `vkCreateBufferView`
      // (Buffer.cpp) never enforces an offset alignment stricter than the
      // core 1.0 `minTexelBufferOffsetAlignment` limit already does, and
      // the CPU runtime's typed texel buffer load/store helpers
      // (`femeCpuResourceLoadTypedV4*`/`StoreTypedV4*`,
      // FeMeRuntimeCPU.c) read and write through `__builtin_memcpy`, which
      // imposes no stricter alignment of its own -- so both the storage
      // and uniform variants genuinely need no more than that same
      // byte alignment, and a single-texel-sized offset (e.g. 4 bytes for
      // `R32_UINT`) is always sufficient too. These four agree with the
      // dedicated `VkPhysicalDeviceTexelBufferAlignmentProperties` case
      // below, exactly like `subgroupSizeControl`'s four fields above.
      Props13->storageTexelBufferOffsetAlignmentBytes =
          Info.Properties.limits.minTexelBufferOffsetAlignment;
      Props13->storageTexelBufferOffsetSingleTexelAlignment = VK_TRUE;
      Props13->uniformTexelBufferOffsetAlignmentBytes =
          Info.Properties.limits.minTexelBufferOffsetAlignment;
      Props13->uniformTexelBufferOffsetSingleTexelAlignment = VK_TRUE;
      // (roadmap E4) `VK_KHR_maintenance4`: the largest single buffer
      // allocation this ICD can create is bounded by the same host memory
      // size `VkPhysicalDeviceMaintenance3Properties::maxMemoryAllocationSize`
      // already reports (there is no further, buffer-specific limit to
      // enforce beyond that), so this must agree with that field and with
      // the dedicated `VkPhysicalDeviceMaintenance4Properties` case below.
      Props13->maxBufferSize = Info.MaxMemoryAllocationSize;
      break;
    }
    // (roadmap E4) `VK_KHR_maintenance4`'s own properties struct, whose 1.3
    // core and `KHR` spellings share one `sType`, agreeing with the
    // aggregate `VkPhysicalDeviceVulkan13Properties::maxBufferSize` case
    // above exactly like `VkPhysicalDeviceMaintenance3Properties` (1.1)
    // already does for its own `maxMemoryAllocationSize`.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_PROPERTIES: {
      auto *Maintenance4 =
          reinterpret_cast<VkPhysicalDeviceMaintenance4Properties *>(Base);
      Maintenance4->maxBufferSize = Info.MaxMemoryAllocationSize;
      break;
    }
    // (roadmap E2) The aggregate `VkPhysicalDeviceVulkan14Properties`
    // struct: every one of its 25 limit fields is written explicitly, for
    // the same reason the 1.3 case above documents -- `dEQP-VK.api.info.
    // vulkan1p4.property_extensions_consistency` cross-checks every one of
    // them against its own dedicated struct
    // (`VkPhysicalDeviceLineRasterizationPropertiesKHR`,
    // `VkPhysicalDeviceMaintenance5PropertiesKHR`,
    // `VkPhysicalDeviceMaintenance6PropertiesKHR`,
    // `VkPhysicalDevicePushDescriptorPropertiesKHR`,
    // `VkPhysicalDeviceVertexAttributeDivisorPropertiesKHR`,
    // `VkPhysicalDevicePipelineRobustnessPropertiesEXT`), most of which
    // this ICD does not implement yet -- each unimplemented field stays
    // the conservative, honest `0`/`VK_FALSE`/`nullptr` that agrees with
    // its own still-unfilled dedicated struct, for each later row (F5, F6,
    // F8, F10, F12, E6) to raise together with its own dedicated-struct
    // case. F11's own six `hostImageCopy` fields (below) and
    // `VkPhysicalDeviceHostImageCopyProperties` are implemented, agreeing
    // with each other already.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_PROPERTIES: {
      auto *Props14 =
          reinterpret_cast<VkPhysicalDeviceVulkan14Properties *>(Base);
      // (roadmap F5) `VK_KHR_line_rasterization` is implemented;
      // `feme::graphics::LineSubPixelPrecisionBits` is the same
      // conservative, honest floor `subPixelPrecisionBits`/
      // `subTexelPrecisionBits` (`PhysicalDeviceInfo.cpp`) already use --
      // this software rasterizer's line positions are full `float`
      // screen-space coordinates with no separate fixed-point snapping
      // grid of their own, so no higher bit count is independently
      // verified. Must agree with the dedicated
      // `VkPhysicalDeviceLineRasterizationPropertiesKHR` case below.
      Props14->lineSubPixelPrecisionBits =
          feme::graphics::LineSubPixelPrecisionBits;
      // (roadmap F6) `maxVertexAttribDivisor` is a real, verified limit --
      // the fetch-index division it bounds is a plain 32-bit integer
      // divide with no narrower bound of its own (see
      // `GraphicsPipeline.h`'s `MaxVertexAttribDivisor`) -- and
      // `supportsNonZeroFirstInstance` is genuinely `VK_TRUE`: the fetch
      // formula both `GraphicsPipeline.cpp`/`Executor.cpp` implement is
      // `firstInstance + (instanceIndex - firstInstance) / divisor`, not
      // the simpler `instanceIndex / divisor` a driver restricted to
      // `firstInstance == 0` could get away with. Must agree with the
      // dedicated `VkPhysicalDeviceVertexAttributeDivisorPropertiesKHR`
      // case below.
      Props14->maxVertexAttribDivisor = MaxVertexAttribDivisor;
      Props14->supportsNonZeroFirstInstance = VK_TRUE;
      // (roadmap F12) `vkCmdPushDescriptorSet`/`vkCmdPushDescriptorSetWith
      // Template` (CommandBuffer.cpp) are implemented, reusing
      // `Descriptor.{h,cpp}`'s own binding-to-heap-slot translation
      // through `bindDescriptorSets`; `32` is the spec-mandated minimum
      // `maxPushDescriptors`, matching every other per-descriptor-type
      // limit above (`maxDescriptorSetSamplers`, ...) that is a real,
      // enforced value equal to its own mandatory floor rather than a
      // larger, unverified one -- this ICD's push descriptor set is an
      // ordinary `DescriptorSet` object with no smaller heap of its own to
      // cap it further. Must agree with the dedicated
      // `VkPhysicalDevicePushDescriptorProperties` case below.
      Props14->maxPushDescriptors = 32;
      // (roadmap F8b) `buildSubpassInputHeap` (CommandBuffer.cpp) feeds a
      // depth (`D16_UNORM`/`D32_FLOAT`) or stencil (`S8_UINT`) attachment
      // into `feme.stage.subpass.load` exactly like a color one, and the
      // CPU runtime's texel-unpack table now decodes all three
      // (FeMeRuntimeCPU.c) -- proven end to end by DrawTest's
      // `SubpassLoadReadsBackTheDepthAttachmentItWrote`/
      // `SubpassLoadReadsBackTheStencilAttachmentItWrote`. (roadmap F8c)
      // Multisample local-read coverage is real too now: `feme::StageOpKind
      // ::SubpassLoad` gained a `sample` operand, `SubpassLoadPattern`
      // (SPIRVToLLVMPatterns.cpp) reads a real `Sample` image operand
      // instead of rejecting one, and `lowerFragmentSubpassLoad`/the CPU
      // runtime's `femeRTFetchTexel2D` thread that sample index into the
      // texel address `buildSubpassInputHeap`'s own multisample layout
      // (F8b) already supports -- proven end to end by DrawTest's
      // `SubpassLoadReadsBackAnExplicitSampleOfTheColorAttachmentItWrote`.
      Props14->dynamicRenderingLocalReadDepthStencilAttachments = VK_TRUE;
      Props14->dynamicRenderingLocalReadMultisampledAttachments = VK_TRUE;
      // (roadmap E5's `VK_KHR_maintenance5`) None of this group's fixed-
      // function guarantees have been verified for this software
      // rasterizer yet -- E5 itself only lands a null dynamic-rendering
      // attachment view, two new formats, and `vkCmdBindIndexBuffer2`,
      // none of which this properties group's own fields describe; see
      // the dedicated `VkPhysicalDeviceMaintenance5PropertiesKHR` case
      // below, which this must agree with.
      Props14->earlyFragmentMultisampleCoverageAfterSampleCounting = VK_FALSE;
      Props14->earlyFragmentSampleMaskTestBeforeSampleCounting = VK_FALSE;
      Props14->depthStencilSwizzleOneSupport = VK_FALSE;
      Props14->polygonModePointSize = VK_FALSE;
      // (roadmap L333) These two *are* a real, verified guarantee, unlike
      // this group's other fields above: `GraphicsPipeline.cpp`'s
      // `RasterState::LineMode` defaults to `Rectangular` (the
      // parallelogram-style algorithm) whenever no
      // `VkPipelineRasterizationLineStateCreateInfo` is chained at
      // pipeline-creation time -- which is exactly the case these two
      // properties describe (non-strict lines with no explicit line
      // rasterization mode requested). `VK_TRUE` here means "parallelogram",
      // matching `Executor.cpp`'s actual `emitLineSegment` behavior for
      // both single-pixel-wide and wide lines.
      Props14->nonStrictSinglePixelWideLinesUseParallelogram = VK_TRUE;
      Props14->nonStrictWideLinesUseParallelogram = VK_TRUE;
      // (roadmap E6's `VK_KHR_maintenance6`) `blockTexelViewCompatibleMultiple
      // Layers` and `fragmentShadingRateClampCombinerInputs` describe
      // fixed-function guarantees this ICD hasn't verified (out of this
      // row's own scope; block-compressed multi-layer texel views and
      // fragment shading rate combiners are each their own separate,
      // unimplemented feature), so they stay the conservative `VK_FALSE`.
      // Converted YCbCr views materialize one RGBA image, so even a
      // multi-planar combined sampler consumes one descriptor slot.
      Props14->blockTexelViewCompatibleMultipleLayers = VK_FALSE;
      Props14->maxCombinedImageSamplerDescriptorCount = 1;
      Props14->fragmentShadingRateClampCombinerInputs = VK_FALSE;
      // (roadmap F10) `VK_EXT_pipeline_robustness` is now implemented
      // (`Pipeline.h`'s `PipelineRobustness`/`resolvePipelineRobustness`,
      // `Pipeline.cpp`/`GraphicsPipeline.cpp`); these four fields describe
      // this device's own out-of-bounds behavior "when no robustness
      // features are enabled" (the struct's own spec text) -- not
      // `..._DEVICE_DEFAULT`, which would be circular here. Buffer bounds
      // checking is unconditionally on for every storage/uniform buffer
      // and (since this row's own vertex-fetch fix, Executor.cpp) vertex
      // input regardless of any feature (see the Vulkan 1.0 core feature
      // comment above), always reading zero rather than "zero or any
      // in-bounds value" -- a strictly stronger guarantee than
      // `..._ROBUST_BUFFER_ACCESS` requires, but `..._ROBUST_BUFFER_
      // ACCESS_2` additionally requires a null descriptor to read as zero
      // too (`VK_EXT_robustness2`, unimplemented), which this ICD has not
      // verified, so the weaker, honest value is claimed instead of
      // over-claiming. The same reasoning applies to
      // `defaultRobustnessImages`: `Image.cpp`'s shader-visible texel
      // fetch already returns all-zero for any out-of-range access
      // (roadmap E16), one of `..._ROBUST_IMAGE_ACCESS`'s own explicitly
      // permitted "(0,0,0,0) or (0,0,0,1)" results, but its null-
      // descriptor guarantee is equally unverified. Must agree with the
      // dedicated `VkPhysicalDevicePipelineRobustnessProperties` case
      // below.
      Props14->defaultRobustnessStorageBuffers =
          VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS;
      Props14->defaultRobustnessUniformBuffers =
          VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS;
      Props14->defaultRobustnessVertexInputs =
          VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS;
      Props14->defaultRobustnessImages =
          VK_PIPELINE_ROBUSTNESS_IMAGE_BEHAVIOR_ROBUST_IMAGE_ACCESS;
      // (roadmap F11) `HostImageCopy.cpp` implements `hostImageCopy`'s own
      // four commands: `getSupportedHostImageCopySrcLayouts`/`DstLayouts`
      // (HostImageCopy.h) are this list's single source of truth, reused
      // verbatim by the dedicated `VkPhysicalDeviceHostImageCopyProperties`
      // case below. `identicalMemoryTypeRequirements` is a real, honest
      // `VK_TRUE`: this ICD has exactly one memory type
      // (`vkGetPhysicalDeviceMemoryProperties`, PhysicalDeviceInfo.cpp), so
      // "the same memory type(s) support both an image created with `VK_
      // IMAGE_CREATE_HOST_IMAGE_COPY_BIT` and one without it" trivially
      // holds.
      Props14->copySrcLayoutCount =
          static_cast<uint32_t>(getSupportedHostImageCopySrcLayouts().size());
      Props14->pCopySrcLayouts = const_cast<VkImageLayout *>(
          getSupportedHostImageCopySrcLayouts().data());
      Props14->copyDstLayoutCount =
          static_cast<uint32_t>(getSupportedHostImageCopyDstLayouts().size());
      Props14->pCopyDstLayouts = const_cast<VkImageLayout *>(
          getSupportedHostImageCopyDstLayouts().data());
      std::memcpy(Props14->optimalTilingLayoutUUID,
                  Info.OptimalTilingLayoutUUID, VK_UUID_SIZE);
      Props14->identicalMemoryTypeRequirements = VK_TRUE;
      break;
    }
    // (roadmap F5) `VK_KHR_line_rasterization`'s own properties struct,
    // whose 1.4 core and `KHR` spellings share one `sType`, agreeing with
    // the aggregate `VkPhysicalDeviceVulkan14Properties` case above
    // exactly like `VkPhysicalDeviceMaintenance4Properties` already does
    // for its own field.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_PROPERTIES: {
      auto *LineRasterization =
          reinterpret_cast<VkPhysicalDeviceLineRasterizationPropertiesKHR *>(
              Base);
      LineRasterization->lineSubPixelPrecisionBits =
          feme::graphics::LineSubPixelPrecisionBits;
      break;
    }
    // (roadmap F6) `VK_KHR_vertex_attribute_divisor`'s own properties
    // struct, agreeing with the aggregate `VkPhysicalDeviceVulkan14Properties`
    // case above exactly like `VkPhysicalDeviceLineRasterizationPropertiesKHR`
    // already does for its own field.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES: {
      auto *VertexAttributeDivisor =
          reinterpret_cast<VkPhysicalDeviceVertexAttributeDivisorProperties *>(
              Base);
      VertexAttributeDivisor->maxVertexAttribDivisor = MaxVertexAttribDivisor;
      VertexAttributeDivisor->supportsNonZeroFirstInstance = VK_TRUE;
      break;
    }
    // (roadmap E5) `VK_KHR_maintenance5`'s own properties struct, agreeing
    // with the aggregate `VkPhysicalDeviceVulkan14Properties` case above
    // exactly like `VkPhysicalDeviceMaintenance4Properties` (1.3) already
    // does for its own fields: most of this group's fixed-function
    // rasterizer guarantees remain an honest `VK_FALSE` -- E5 itself adds
    // a null dynamic-rendering attachment view, two new formats, and
    // `vkCmdBindIndexBuffer2`, none of which this struct's own fields
    // describe. The two `nonStrict*LinesUseParallelogram` fields are the
    // one exception (roadmap L333): see their own comment below.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_PROPERTIES_KHR: {
      auto *Maintenance5 =
          reinterpret_cast<VkPhysicalDeviceMaintenance5PropertiesKHR *>(Base);
      Maintenance5->earlyFragmentMultisampleCoverageAfterSampleCounting =
          VK_FALSE;
      Maintenance5->earlyFragmentSampleMaskTestBeforeSampleCounting = VK_FALSE;
      Maintenance5->depthStencilSwizzleOneSupport = VK_FALSE;
      Maintenance5->polygonModePointSize = VK_FALSE;
      // (roadmap L333) `RasterState::LineMode` defaults to `Rectangular`
      // (the parallelogram-style algorithm) whenever no
      // `VkPipelineRasterizationLineStateCreateInfo` is chained -- the
      // actual, verified behavior for both single-pixel-wide and wide
      // non-strict lines; must agree with the aggregate 1.4 properties
      // case above.
      Maintenance5->nonStrictSinglePixelWideLinesUseParallelogram = VK_TRUE;
      Maintenance5->nonStrictWideLinesUseParallelogram = VK_TRUE;
      break;
    }
    // (roadmap E6) `VK_KHR_maintenance6`'s own properties struct, whose
    // 1.4 core and `KHR` spellings share one `sType`, agreeing with the
    // aggregate `VkPhysicalDeviceVulkan14Properties` case above exactly
    // like `VkPhysicalDeviceMaintenance5PropertiesKHR` already does for
    // its own fields.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_6_PROPERTIES: {
      auto *Maintenance6 =
          reinterpret_cast<VkPhysicalDeviceMaintenance6Properties *>(Base);
      Maintenance6->blockTexelViewCompatibleMultipleLayers = VK_FALSE;
      Maintenance6->maxCombinedImageSamplerDescriptorCount = 1;
      Maintenance6->fragmentShadingRateClampCombinerInputs = VK_FALSE;
      break;
    }
    // (roadmap F10) `VK_EXT_pipeline_robustness`'s own properties struct,
    // whose 1.4 core and `EXT` spellings share one `sType`, agreeing with
    // the aggregate `VkPhysicalDeviceVulkan14Properties` case above exactly
    // like `VkPhysicalDeviceMaintenance6Properties` already does for its
    // own fields -- see that case's own comment for why each value here is
    // the weaker, honest `..._ROBUST_BUFFER_ACCESS`/`..._ROBUST_IMAGE_
    // ACCESS` rather than the stronger `..._2` siblings.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_ROBUSTNESS_PROPERTIES: {
      auto *PipelineRobustness =
          reinterpret_cast<VkPhysicalDevicePipelineRobustnessProperties *>(
              Base);
      PipelineRobustness->defaultRobustnessStorageBuffers =
          VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS;
      PipelineRobustness->defaultRobustnessUniformBuffers =
          VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS;
      PipelineRobustness->defaultRobustnessVertexInputs =
          VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS;
      PipelineRobustness->defaultRobustnessImages =
          VK_PIPELINE_ROBUSTNESS_IMAGE_BEHAVIOR_ROBUST_IMAGE_ACCESS;
      break;
    }
    // (roadmap F11) `VK_EXT_host_image_copy`'s own properties struct, whose
    // 1.4 core and `EXT` spellings share one `sType`, agreeing with the
    // aggregate `VkPhysicalDeviceVulkan14Properties` case above exactly
    // like `VkPhysicalDevicePipelineRobustnessProperties` already does for
    // its own fields -- see that struct's own comment for each field's
    // reasoning.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_PROPERTIES: {
      auto *HostImageCopy =
          reinterpret_cast<VkPhysicalDeviceHostImageCopyProperties *>(Base);
      HostImageCopy->copySrcLayoutCount =
          static_cast<uint32_t>(getSupportedHostImageCopySrcLayouts().size());
      HostImageCopy->pCopySrcLayouts = const_cast<VkImageLayout *>(
          getSupportedHostImageCopySrcLayouts().data());
      HostImageCopy->copyDstLayoutCount =
          static_cast<uint32_t>(getSupportedHostImageCopyDstLayouts().size());
      HostImageCopy->pCopyDstLayouts = const_cast<VkImageLayout *>(
          getSupportedHostImageCopyDstLayouts().data());
      std::memcpy(HostImageCopy->optimalTilingLayoutUUID,
                  Info.OptimalTilingLayoutUUID, VK_UUID_SIZE);
      HostImageCopy->identicalMemoryTypeRequirements = VK_TRUE;
      break;
    }
    // (roadmap F12) `VK_KHR_push_descriptor`'s own properties struct, whose
    // 1.4 core and `KHR` spellings share one `sType`, agreeing with the
    // aggregate `VkPhysicalDeviceVulkan14Properties` case above exactly
    // like `VkPhysicalDeviceHostImageCopyProperties` already does for its
    // own fields.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES: {
      auto *PushDescriptor =
          reinterpret_cast<VkPhysicalDevicePushDescriptorProperties *>(Base);
      PushDescriptor->maxPushDescriptors = 32;
      break;
    }
    // (roadmap E7) `VK_EXT_subgroup_size_control`'s own properties struct,
    // whose 1.3 core and `EXT` spellings share one `sType`, agreeing with
    // the aggregate `VkPhysicalDeviceVulkan13Properties` case above exactly
    // like `VkPhysicalDeviceMaintenance6Properties` already does for its
    // own fields.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES: {
      auto *SubgroupSizeControl =
          reinterpret_cast<VkPhysicalDeviceSubgroupSizeControlProperties *>(
              Base);
      SubgroupSizeControl->minSubgroupSize = Info.MinSubgroupSize;
      SubgroupSizeControl->maxSubgroupSize = Info.MaxSubgroupSize;
      SubgroupSizeControl->maxComputeWorkgroupSubgroups =
          Info.MaxComputeWorkgroupSubgroups;
      SubgroupSizeControl->requiredSubgroupSizeStages =
          Info.RequiredSubgroupSizeStages;
      break;
    }
    // (roadmap E14) `VK_EXT_inline_uniform_block`'s own properties struct,
    // whose 1.3 core and `EXT` spellings share one `sType`, agreeing with
    // the aggregate `VkPhysicalDeviceVulkan13Properties` case above exactly
    // like `VkPhysicalDeviceSubgroupSizeControlProperties` already does for
    // its own fields.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INLINE_UNIFORM_BLOCK_PROPERTIES: {
      auto *InlineUniformBlock =
          reinterpret_cast<VkPhysicalDeviceInlineUniformBlockProperties *>(
              Base);
      InlineUniformBlock->maxInlineUniformBlockSize =
          Info.MaxInlineUniformBlockSize;
      InlineUniformBlock->maxPerStageDescriptorInlineUniformBlocks =
          Info.MaxPerStageDescriptorInlineUniformBlocks;
      // Equal to the non-`UpdateAfterBind` field above, not `0`: per spec
      // these two are required limits independent of
      // `descriptorBindingInlineUniformBlockUpdateAfterBind` (see the
      // aggregate `VkPhysicalDeviceVulkan13Properties` case above).
      InlineUniformBlock
          ->maxPerStageDescriptorUpdateAfterBindInlineUniformBlocks =
          Info.MaxPerStageDescriptorInlineUniformBlocks;
      InlineUniformBlock->maxDescriptorSetInlineUniformBlocks =
          Info.MaxDescriptorSetInlineUniformBlocks;
      InlineUniformBlock->maxDescriptorSetUpdateAfterBindInlineUniformBlocks =
          Info.MaxDescriptorSetInlineUniformBlocks;
      break;
    }
    // (roadmap E8) `VK_KHR_shader_integer_dot_product`'s own properties
    // struct, whose 1.3 core and `KHR` spellings share one `sType`,
    // agreeing with the aggregate `VkPhysicalDeviceVulkan13Properties`
    // case above exactly like `VkPhysicalDeviceSubgroupSizeControlProperties`
    // already does for its own fields: every one of these 36 bits stays
    // `VK_FALSE` -- a genuine `spirv`->`llvm` lowering exists (see
    // SPIRVToLLVMPatterns.cpp), but it is an ordinary per-lane multiply-add
    // sequence, not a hardware-accelerated one, on this CPU target.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_PROPERTIES: {
      auto *ShaderIntegerDotProduct =
          reinterpret_cast<VkPhysicalDeviceShaderIntegerDotProductProperties *>(
              Base);
      ShaderIntegerDotProduct->integerDotProduct8BitUnsignedAccelerated =
          VK_FALSE;
      ShaderIntegerDotProduct->integerDotProduct8BitSignedAccelerated =
          VK_FALSE;
      ShaderIntegerDotProduct->integerDotProduct8BitMixedSignednessAccelerated =
          VK_FALSE;
      ShaderIntegerDotProduct
          ->integerDotProduct4x8BitPackedUnsignedAccelerated = VK_FALSE;
      ShaderIntegerDotProduct->integerDotProduct4x8BitPackedSignedAccelerated =
          VK_FALSE;
      ShaderIntegerDotProduct
          ->integerDotProduct4x8BitPackedMixedSignednessAccelerated = VK_FALSE;
      ShaderIntegerDotProduct->integerDotProduct16BitUnsignedAccelerated =
          VK_FALSE;
      ShaderIntegerDotProduct->integerDotProduct16BitSignedAccelerated =
          VK_FALSE;
      ShaderIntegerDotProduct
          ->integerDotProduct16BitMixedSignednessAccelerated = VK_FALSE;
      ShaderIntegerDotProduct->integerDotProduct32BitUnsignedAccelerated =
          VK_FALSE;
      ShaderIntegerDotProduct->integerDotProduct32BitSignedAccelerated =
          VK_FALSE;
      ShaderIntegerDotProduct
          ->integerDotProduct32BitMixedSignednessAccelerated = VK_FALSE;
      ShaderIntegerDotProduct->integerDotProduct64BitUnsignedAccelerated =
          VK_FALSE;
      ShaderIntegerDotProduct->integerDotProduct64BitSignedAccelerated =
          VK_FALSE;
      ShaderIntegerDotProduct
          ->integerDotProduct64BitMixedSignednessAccelerated = VK_FALSE;
      ShaderIntegerDotProduct
          ->integerDotProductAccumulatingSaturating8BitUnsignedAccelerated =
          VK_FALSE;
      ShaderIntegerDotProduct
          ->integerDotProductAccumulatingSaturating8BitSignedAccelerated =
          VK_FALSE;
      ShaderIntegerDotProduct
          ->integerDotProductAccumulatingSaturating8BitMixedSignednessAccelerated =
          VK_FALSE;
      ShaderIntegerDotProduct
          ->integerDotProductAccumulatingSaturating4x8BitPackedUnsignedAccelerated =
          VK_FALSE;
      ShaderIntegerDotProduct
          ->integerDotProductAccumulatingSaturating4x8BitPackedSignedAccelerated =
          VK_FALSE;
      ShaderIntegerDotProduct
          ->integerDotProductAccumulatingSaturating4x8BitPackedMixedSignednessAccelerated =
          VK_FALSE;
      ShaderIntegerDotProduct
          ->integerDotProductAccumulatingSaturating16BitUnsignedAccelerated =
          VK_FALSE;
      ShaderIntegerDotProduct
          ->integerDotProductAccumulatingSaturating16BitSignedAccelerated =
          VK_FALSE;
      ShaderIntegerDotProduct
          ->integerDotProductAccumulatingSaturating16BitMixedSignednessAccelerated =
          VK_FALSE;
      ShaderIntegerDotProduct
          ->integerDotProductAccumulatingSaturating32BitUnsignedAccelerated =
          VK_FALSE;
      ShaderIntegerDotProduct
          ->integerDotProductAccumulatingSaturating32BitSignedAccelerated =
          VK_FALSE;
      ShaderIntegerDotProduct
          ->integerDotProductAccumulatingSaturating32BitMixedSignednessAccelerated =
          VK_FALSE;
      ShaderIntegerDotProduct
          ->integerDotProductAccumulatingSaturating64BitUnsignedAccelerated =
          VK_FALSE;
      ShaderIntegerDotProduct
          ->integerDotProductAccumulatingSaturating64BitSignedAccelerated =
          VK_FALSE;
      ShaderIntegerDotProduct
          ->integerDotProductAccumulatingSaturating64BitMixedSignednessAccelerated =
          VK_FALSE;
      break;
    }
    // (roadmap E18) `VK_EXT_texel_buffer_alignment`'s own properties
    // struct, whose 1.3 core and `EXT` spellings share one `sType`,
    // agreeing with the aggregate `VkPhysicalDeviceVulkan13Properties`
    // case above exactly like `VkPhysicalDeviceSubgroupSizeControlProperties`
    // already does for its own fields.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TEXEL_BUFFER_ALIGNMENT_PROPERTIES: {
      auto *TexelBufferAlignment =
          reinterpret_cast<VkPhysicalDeviceTexelBufferAlignmentProperties *>(
              Base);
      TexelBufferAlignment->storageTexelBufferOffsetAlignmentBytes =
          Info.Properties.limits.minTexelBufferOffsetAlignment;
      TexelBufferAlignment->storageTexelBufferOffsetSingleTexelAlignment =
          VK_TRUE;
      TexelBufferAlignment->uniformTexelBufferOffsetAlignmentBytes =
          Info.Properties.limits.minTexelBufferOffsetAlignment;
      TexelBufferAlignment->uniformTexelBufferOffsetSingleTexelAlignment =
          VK_TRUE;
      break;
    }
    // (roadmap H6f) `VK_EXT_mesh_shader`'s own properties struct. The
    // work-group *count* fields mirror `feme::vulkan::MaxMeshWorkGroupCount`/
    // `MaxTaskWorkGroupCount`/`MaxMeshWorkGroupTotalCount`/
    // `MaxTaskWorkGroupTotalCount` (`GraphicsPipeline.h`), the same
    // constants `AmplificationDispatchLimits` enforces at draw time
    // (`Executor.cpp`), so validation and advertisement can never
    // disagree. The work-group *size*/*invocations* fields mirror
    // `feme::vulkan::MaxMeshWorkGroupSize`/`MaxMeshWorkGroupInvocations`/
    // `MaxTaskWorkGroupSize`/`MaxTaskWorkGroupInvocations`
    // (`GraphicsPipeline.h`), which `compileAndValidateStages`
    // (`GraphicsPipeline.cpp`) genuinely enforces against a mesh/task
    // entry's own declared group size at pipeline-creation time
    // (`validateMeshOrTaskGroupSize`) -- unlike an earlier revision of this
    // code, these are *not* mirrors of `maxComputeWorkGroupSize`/
    // `Invocations`, since that pair's dimension-2 component (64) sits
    // below `VK_EXT_mesh_shader`'s own specification-mandated floor (128
    // for every dimension); see `MaxMeshWorkGroupSize`'s own comment for
    // why advertising the higher, spec-mandated floor here is honest
    // rather than inflated. `maxTaskPayloadSize` mirrors
    // `feme::vulkan::MaxTaskPayloadBytes` (`GraphicsPipeline.h`), shared
    // with `feme::cpu::TaskPayloadWrapperPass`'s own runtime bound
    // (roadmap H6c-a-b) so the two can never disagree -- the specification's
    // own floor (16384 bytes), chosen because no execution-mode or
    // captured attribute exists yet for a task shader's own declared
    // `TaskPayloadWorkgroupEXT` byte size to mirror more tightly (a future
    // roadmap row), the same "advertise no more than what's genuinely
    // bounded" discipline `maxGeometryOutputVertices` above already
    // follows. `maxMeshOutputVertices`/`Primitives` mirror
    // `feme::vulkan::MaxMeshOutputVertices`/`MaxMeshOutputPrimitives`
    // (`GraphicsPipeline.h`), this implementation's own enforced ceiling,
    // matching `maxGeometryOutputVertices`'s own precedent (H5e) of no
    // larger fixed buffer existing. `maxMeshOutputComponents`,
    // `maxMeshOutputMemorySize`, `maxMeshPayloadAndOutputMemorySize`, and
    // `maxMeshOutputLayers` are each set to `VK_EXT_mesh_shader`'s own
    // specification-mandated floor (128, 32768, 48128, and 8
    // respectively, `vktMeshShaderPropertyTestsEXT.cpp`'s
    // `CHECK_LIMITS_MIN`) rather than a smaller, unverified guess: this
    // implementation's actual per-vertex/per-primitive output storage
    // (`feme::graphics::MeshOutputBuilder`, `Graphics/MeshOutput.h`) is a
    // dynamically-sized `std::vector<float>` per row with no fixed
    // component-count or memory-size ceiling of its own to mirror below
    // the specification's floor, and layered framebuffer rendering is
    // already generally supported (`maxFramebufferLayers` above, roadmap
    // H2) even though no mesh entry can yet select a layer per primitive
    // (blocked on H6h/H6i) -- so advertising the floor is the honest
    // choice here, not an inflated one, matching `maxMeshOutputVertices`'s
    // own "advertise a genuinely-unbounded quantity at the specification's
    // floor" precedent one section up. Every invocation-indexed-output
    // "prefers*" optimization and `maxMeshMultiviewViewCount` are not
    // implemented, so those stay at the specification's own floor (0 or
    // `VK_FALSE` as applicable) rather than a value this driver cannot
    // honor.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_PROPERTIES_EXT: {
      auto *MeshShader =
          reinterpret_cast<VkPhysicalDeviceMeshShaderPropertiesEXT *>(Base);
      MeshShader->maxTaskWorkGroupTotalCount =
          feme::vulkan::MaxTaskWorkGroupTotalCount;
      MeshShader->maxTaskWorkGroupCount[0] =
          feme::vulkan::MaxTaskWorkGroupCount[0];
      MeshShader->maxTaskWorkGroupCount[1] =
          feme::vulkan::MaxTaskWorkGroupCount[1];
      MeshShader->maxTaskWorkGroupCount[2] =
          feme::vulkan::MaxTaskWorkGroupCount[2];
      MeshShader->maxTaskWorkGroupInvocations =
          feme::vulkan::MaxTaskWorkGroupInvocations;
      MeshShader->maxTaskWorkGroupSize[0] =
          feme::vulkan::MaxTaskWorkGroupSize[0];
      MeshShader->maxTaskWorkGroupSize[1] =
          feme::vulkan::MaxTaskWorkGroupSize[1];
      MeshShader->maxTaskWorkGroupSize[2] =
          feme::vulkan::MaxTaskWorkGroupSize[2];
      MeshShader->maxTaskPayloadSize = feme::vulkan::MaxTaskPayloadBytes;
      MeshShader->maxTaskSharedMemorySize =
          Info.Properties.limits.maxComputeSharedMemorySize;
      MeshShader->maxTaskPayloadAndSharedMemorySize =
          MeshShader->maxTaskPayloadSize + MeshShader->maxTaskSharedMemorySize;
      MeshShader->maxMeshWorkGroupTotalCount =
          feme::vulkan::MaxMeshWorkGroupTotalCount;
      MeshShader->maxMeshWorkGroupCount[0] =
          feme::vulkan::MaxMeshWorkGroupCount[0];
      MeshShader->maxMeshWorkGroupCount[1] =
          feme::vulkan::MaxMeshWorkGroupCount[1];
      MeshShader->maxMeshWorkGroupCount[2] =
          feme::vulkan::MaxMeshWorkGroupCount[2];
      MeshShader->maxMeshWorkGroupInvocations =
          feme::vulkan::MaxMeshWorkGroupInvocations;
      MeshShader->maxMeshWorkGroupSize[0] =
          feme::vulkan::MaxMeshWorkGroupSize[0];
      MeshShader->maxMeshWorkGroupSize[1] =
          feme::vulkan::MaxMeshWorkGroupSize[1];
      MeshShader->maxMeshWorkGroupSize[2] =
          feme::vulkan::MaxMeshWorkGroupSize[2];
      MeshShader->maxMeshSharedMemorySize =
          Info.Properties.limits.maxComputeSharedMemorySize;
      MeshShader->maxMeshPayloadAndSharedMemorySize =
          MeshShader->maxTaskPayloadSize + MeshShader->maxMeshSharedMemorySize;
      MeshShader->maxMeshOutputMemorySize = 32768;
      MeshShader->maxMeshPayloadAndOutputMemorySize = 48128;
      MeshShader->maxMeshOutputComponents = 128;
      MeshShader->maxMeshOutputVertices = feme::vulkan::MaxMeshOutputVertices;
      MeshShader->maxMeshOutputPrimitives =
          feme::vulkan::MaxMeshOutputPrimitives;
      MeshShader->maxMeshOutputLayers = 8;
      MeshShader->maxMeshMultiviewViewCount = 0;
      MeshShader->meshOutputPerVertexGranularity = 1;
      MeshShader->meshOutputPerPrimitiveGranularity = 1;
      MeshShader->maxPreferredTaskWorkGroupInvocations =
          MeshShader->maxTaskWorkGroupInvocations;
      MeshShader->maxPreferredMeshWorkGroupInvocations =
          MeshShader->maxMeshWorkGroupInvocations;
      MeshShader->prefersLocalInvocationVertexOutput = VK_FALSE;
      MeshShader->prefersLocalInvocationPrimitiveOutput = VK_FALSE;
      MeshShader->prefersCompactVertexOutput = VK_FALSE;
      MeshShader->prefersCompactPrimitiveOutput = VK_FALSE;
      break;
    }
    // (roadmap H21c/H173(b)) `VK_EXT_transform_feedback`'s own properties
    // struct. `maxTransformFeedbackStreams` is 16 -- every stream with an
    // `XfbBuffer`-tagged element now captures independently and
    // simultaneously (`Executor.cpp`'s `flattenStream`/per-stream capture
    // loop, roadmap H173(b)), so this is no longer clamped to the
    // single-stream spec floor; 16 covers VK-GL-CTS's own
    // `TEST_TYPE_MULTISTREAMS` `usedStreamId` values (up to 14).
    // `maxTransformFeedbackBuffers`/every size/stride limit below is each
    // set to its own Vulkan-spec-mandated minimum: this implementation
    // enforces none of them itself (`CommandBuffer.cpp`'s
    // `GraphicsState::XfbBuffers` grows to fit any binding index/buffer
    // size/stride a real caller uses), so the spec floor is the only
    // truthful, always-honored answer, exactly like
    // `VK_KHR_shader_integer_dot_product`'s own "supported but not
    // accelerated" precedent above. `transformFeedbackQueries` (the
    // dedicated `VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT` query type)
    // and `transformFeedbackStreamsLinesTriangles` are still unimplemented
    // and stay false; `transformFeedbackRasterizationStreamSelect` is now
    // true -- `GraphicsPipeline.cpp` already parses
    // `VkPipelineRasterizationStateStreamCreateInfoEXT` and `Executor.cpp`
    // honors `RasterState::RasterizationStream` when selecting which
    // stream's own records reach the rasterizer (roadmap H21e), and
    // independently captures every other XFB-tagged stream regardless
    // (roadmap H173(b)). `transformFeedbackDraw`
    // (`vkCmdDrawIndirectByteCountEXT`) is real and already tested
    // (`DrawIndirectByteCountComputesVertexCount FromCounterBuffer`,
    // DrawTest.cpp), so it is true.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_PROPERTIES_EXT: {
      auto *XfbProps =
          reinterpret_cast<VkPhysicalDeviceTransformFeedbackPropertiesEXT *>(
              Base);
      XfbProps->maxTransformFeedbackStreams = 16;
      XfbProps->maxTransformFeedbackBuffers = 4;
      XfbProps->maxTransformFeedbackBufferSize = 1u << 27;
      XfbProps->maxTransformFeedbackStreamDataSize = 512;
      XfbProps->maxTransformFeedbackBufferDataSize = 512;
      XfbProps->maxTransformFeedbackBufferDataStride = 512;
      XfbProps->transformFeedbackQueries = VK_FALSE;
      XfbProps->transformFeedbackStreamsLinesTriangles = VK_FALSE;
      XfbProps->transformFeedbackRasterizationStreamSelect = VK_TRUE;
      XfbProps->transformFeedbackDraw = VK_TRUE;
      break;
    }
    // (roadmap H29a/H29c) `VK_EXT_graphics_pipeline_library`'s own
    // properties struct: `graphicsPipelineLibraryFastLinking` stays false
    // even now that linking is implemented (H29c) -- this CPU-emulated
    // ICD's own "link" is a full `compileGraphicsPipeline` recompile of
    // the merged state (`synthesizeLinkedGraphicsPipelineCreateInfo` in
    // GraphicsPipeline.cpp), not a genuinely cheaper path, so promising a
    // fast-link guarantee would be false.
    // (roadmap L97) `graphicsPipelineLibraryIndependentInterpolationDecoration`
    // is now VK_TRUE: this property promises that mismatched Flat/
    // NoPerspective interpolation decorations between independently-
    // compiled pipeline-library stages (e.g. a vertex-output `Location`
    // with no decoration linked against a fragment-input at the same
    // `Location` decorated `flat`) still behave exactly as the
    // corresponding monolithic pipeline would. Since H29c's own "link" is
    // a full `compileGraphicsPipeline` recompile of the merged state
    // (`synthesizeLinkedGraphicsPipelineCreateInfo`), not a genuinely
    // separate per-library-stage compilation, every SPIR-V module's own
    // interpolation decorations are always visible together at the point
    // `CanonicalizeStage.cpp` computes each `SignatureElement`'s
    // `Interpolation` mode -- there is no code path in this ICD that
    // treats a pipeline-library-constructed pipeline any differently from
    // a monolithic one here. Confirmed via `dEQP-VK.pipeline.
    // {pipeline_library,monolithic}.interface_matching.decoration_
    // mismatch.out_flat_in_none_loose_variable_vert_out_frag_in`, which
    // rendered identically (and passed) under both construction types
    // even before this property was set true (the monolithic variant was
    // never gated on it), and by the newly-supported `decoration_
    // mismatch.*` pipeline-library family now passing in full.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_PROPERTIES_EXT: {
      auto *GplProps = reinterpret_cast<
          VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT *>(Base);
      GplProps->graphicsPipelineLibraryFastLinking = VK_FALSE;
      GplProps->graphicsPipelineLibraryIndependentInterpolationDecoration =
          VK_TRUE;
      break;
    }
    // (roadmap L69) `VK_KHR_compute_shader_derivatives`'s own properties
    // struct: `meshAndTaskShaderDerivatives` stays false since the fix
    // this row landed (`CanonicalizeStage.cpp`'s stage-filter list, wired
    // through `compileComputePipeline`) was scoped to the `_compute`
    // stage's own dedicated pipeline-creation entry point only --
    // `compileGraphicsPipeline`'s mesh/task-stage path does not resolve or
    // validate a `DerivativeGroupLinearKHR`/`QuadsKHR` execution mode at
    // all yet, so claiming this bit would be false advertising.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_PROPERTIES_KHR: {
      auto *Props = reinterpret_cast<
          VkPhysicalDeviceComputeShaderDerivativesPropertiesKHR *>(Base);
      Props->meshAndTaskShaderDerivatives = VK_FALSE;
      break;
    }
    // (roadmap SM-D4) Cooperative matrices are compute-only.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_PROPERTIES_KHR: {
      if (!isCooperativeMatrixExposed())
        break;
      auto *Props =
          reinterpret_cast<VkPhysicalDeviceCooperativeMatrixPropertiesKHR *>(
              Base);
      Props->cooperativeMatrixSupportedStages = VK_SHADER_STAGE_COMPUTE_BIT;
      break;
    }
    // (roadmap J4) `VK_KHR_acceleration_structure`: the shared builder's
    // own limits (feme/RayTracing/AccelerationStructure.h). Scratch memory
    // is never touched (the builder allocates on the host), so its
    // alignment only has to be a plausible power of two.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR: {
      auto *Props = reinterpret_cast<
          VkPhysicalDeviceAccelerationStructurePropertiesKHR *>(Base);
      Props->maxGeometryCount = feme::raytracing::MaxGeometryCount;
      Props->maxInstanceCount = feme::raytracing::MaxInstanceCount;
      Props->maxPrimitiveCount = feme::raytracing::MaxPrimitiveCount;
      Props->maxPerStageDescriptorAccelerationStructures = 16;
      // Update-after-bind AS descriptors share the descriptor-indexing
      // limit (the spec's 500000 minimum).
      Props->maxPerStageDescriptorUpdateAfterBindAccelerationStructures =
          MaxUpdateAfterBindDescriptors;
      Props->maxDescriptorSetAccelerationStructures = 16;
      Props->maxDescriptorSetUpdateAfterBindAccelerationStructures =
          MaxUpdateAfterBindDescriptors;
      Props->minAccelerationStructureScratchOffsetAlignment = 128;
      break;
    }
    // (roadmap J6) `VK_KHR_ray_tracing_pipeline`: see RayTracingPipeline.h.
    // Stages run on the native stack, so the only real recursion limit is the
    // shared executor's own stack budget.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR: {
      auto *Props =
          reinterpret_cast<VkPhysicalDeviceRayTracingPipelinePropertiesKHR *>(
              Base);
      Props->shaderGroupHandleSize = RayShaderGroupHandleSize;
      Props->maxRayRecursionDepth = MaxRayRecursionDepth;
      Props->maxShaderGroupStride = 4096;
      Props->shaderGroupBaseAlignment = 64;
      Props->shaderGroupHandleCaptureReplaySize = RayShaderGroupHandleSize;
      Props->maxRayDispatchInvocationCount = MaxRayDispatchInvocationCount;
      // Handles and shader records are read with unaligned loads (shader
      // record accesses are relaxed to byte alignment, see
      // SPIRVRayRaising), so records may be packed at any stride.
      Props->shaderGroupHandleAlignment = 1;
      Props->maxRayHitAttributeSize = 32;
      break;
    }
    default:
      break;
    }
  }
}
} // namespace

VKAPI_ATTR void VKAPI_CALL feme::vulkan::vkGetPhysicalDeviceProperties2(
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties2 *pProperties) {
  const PhysicalDeviceInfo &Info =
      fromHandle<PhysicalDevice>(physicalDevice)->getInfo();
  pProperties->properties = Info.Properties;
  fillProperties2Chain(Info, pProperties->pNext);
}

VKAPI_ATTR void VKAPI_CALL feme::vulkan::vkGetPhysicalDeviceFeatures(
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceFeatures *pFeatures) {
  *pFeatures = fromHandle<PhysicalDevice>(physicalDevice)->getInfo().Features;
}

namespace {
/// Fills every `pNext` extension struct `vkGetPhysicalDeviceFeatures2` this
/// ICD recognizes with truthful values -- V3: `timelineSemaphore` (see
/// "Queues, Scheduling, and Synchronization"); roadmap C6:
/// `hostQueryReset`, `uniformBufferStandardLayout`,
/// `separateDepthStencilLayouts`, `shaderSubgroupExtendedTypes`, and
/// `subgroupBroadcastDynamicId` (see each case's own comment for why every
/// one is honest rather than a bare mandatory-floor claim); roadmap H2:
/// `multiview` (layered rendering/multiview, `RenderPass.cpp`/
/// `CommandBuffer.cpp`) -- each reported through either its dedicated 1.1/
/// 1.2 feature struct or the aggregate `VkPhysicalDeviceVulkan1{1,2}Features`
/// struct, matching whichever one an application chained.
/// `multiviewGeometryShader` is real too (roadmap H5e): multiview
/// amplification is `CommandBuffer.cpp`'s `runDraw` simply re-executing the
/// whole bound pipeline -- geometry stage included -- once per set view
/// bit, so it needs no geometry-specific amplification logic of its own.
/// `multiviewTessellationShader` stays `VK_FALSE`: a tessellation-evaluation
/// stage's own multiview interaction (`gl_Layer`/`gl_ViewportIndex` written
/// from a domain shader rather than a vertex/geometry one) has not been
/// independently verified yet (roadmap H4's own remaining rows).
void fillFeatures2Chain(void *pNext) {
  for (auto *Base = static_cast<VkBaseOutStructure *>(pNext); Base;
       Base = Base->pNext) {
    switch (Base->sType) {
    // (Roadmap H2) `multiview` itself is real: `vkCreateFramebuffer`
    // accepts `layers > 1` and `vkCreateRenderPass`/`vkCreateRenderPass2`
    // accept a nonzero `viewMask`, each set view bit running the bound
    // pipeline once per `CommandBuffer.cpp`'s `runDraw`.
    // (Roadmap H5e) `multiviewGeometryShader` is real for the same reason:
    // a bound geometry stage runs as part of that same per-view
    // re-execution, with no separate amplification path of its own.
    // `multiviewTessellationShader` stays `VK_FALSE` -- see the file
    // comment above.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceMultiviewFeatures *>(Base);
      Features->multiview = VK_TRUE;
      Features->multiviewGeometryShader = VK_TRUE;
      Features->multiviewTessellationShader = VK_FALSE;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceTimelineSemaphoreFeatures *>(Base);
      Features->timelineSemaphore = VK_TRUE;
      break;
    }
    // (roadmap C6) `vkResetQueryPool` (`QueryPool.cpp`) already implements
    // the host-side reset `VK_EXT_host_query_reset`/core 1.2 promotes, so
    // this is unconditionally true, not merely a floor.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceHostQueryResetFeatures *>(Base);
      Features->hostQueryReset = VK_TRUE;
      break;
    }
    // (roadmap C6) `uniformBufferStandardLayout`/`separateDepthStencilLayouts`:
    // both relax a *default* Vulkan restriction (std140 array/matrix
    // stride; a single combined layout for a depth/stencil image) that
    // this ICD never enforced in the first place -- `getUniformBlockElement`
    // (`SPIRVToLLVMPatterns.cpp`) reads whatever offset/stride the SPIR-V
    // decorations already carry rather than recomputing or validating
    // std140 layout, and no image-layout transition path
    // (`CommandBuffer.cpp`/`Image.cpp`) distinguishes a depth-only from a
    // stencil-only layout value in the first place. Advertising both is
    // therefore honest, not merely a relaxed floor.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFORM_BUFFER_STANDARD_LAYOUT_FEATURES: {
      auto *Features = reinterpret_cast<
          VkPhysicalDeviceUniformBufferStandardLayoutFeatures *>(Base);
      Features->uniformBufferStandardLayout = VK_TRUE;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SEPARATE_DEPTH_STENCIL_LAYOUTS_FEATURES: {
      auto *Features = reinterpret_cast<
          VkPhysicalDeviceSeparateDepthStencilLayoutsFeatures *>(Base);
      Features->separateDepthStencilLayouts = VK_TRUE;
      break;
    }
    // (roadmap C6) `vkCreateFramebuffer`/`vkCmdBeginRenderPass`
    // (`RenderPass.cpp`/`CommandBuffer.cpp`) implement
    // `VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT`: a framebuffer created with it
    // defers its attachment views to `VkRenderPassAttachmentBeginInfo` at
    // each render-pass instance instead of binding concrete image views at
    // creation time.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGELESS_FRAMEBUFFER_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceImagelessFramebufferFeatures *>(
              Base);
      Features->imagelessFramebuffer = VK_TRUE;
      break;
    }
    // (roadmap C6) `shaderSubgroupExtendedTypes` only relaxes the *type*
    // restriction on `OpGroupNonUniform*` operations; this ICD converts
    // none of them at all yet (`SPIRVToLLVMPatterns.cpp` wires up only the
    // basic subgroup builtins -- see `SubgroupSupportedOperations`'s
    // `VK_SUBGROUP_FEATURE_BASIC_BIT`-only value), so there is no
    // extended-type operation this bit could let through incorrectly: it
    // is vacuously true, the same reasoning `subgroupBroadcastDynamicId`
    // below uses.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_EXTENDED_TYPES_FEATURES: {
      auto *Features = reinterpret_cast<
          VkPhysicalDeviceShaderSubgroupExtendedTypesFeatures *>(Base);
      Features->shaderSubgroupExtendedTypes = VK_TRUE;
      break;
    }
    // (roadmap L412) The following fourteen dedicated, pre-1.1/1.2/1.3-
    // promotion feature structs had no `case` of their own at all -- only
    // their aggregate `VkPhysicalDeviceVulkan1{1,2,3}Features` equivalent
    // below was ever filled in. Since this function's caller
    // (`vkGetPhysicalDeviceFeatures2`) walks the whole `pNext` chain once
    // and relies entirely on this `switch` to decide what to overwrite, an
    // unmatched `sType` falls through with every field left exactly as the
    // caller passed it in -- invisible to any ordinary single-query caller
    // (who typically zero-initializes the struct first and therefore
    // reads back all-`VK_FALSE`, matching every one of these bits'
    // genuinely-unimplemented `VK_FALSE` value by coincidence), but caught
    // by `dEQP-VK.api.info.get_physical_device_properties2.features.*`'s
    // own consistency check (`vkDeviceFeatures2.inl`), which deliberately
    // pre-fills the struct with two different non-zero/zero byte patterns
    // across two back-to-back queries and asserts both agree. Every field
    // below is written explicitly, matching its counterpart in the
    // aggregate struct case further down. Supported capabilities are
    // documented at their assignments; neither true nor false fields may
    // retain the caller's fill pattern.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDevice16BitStorageFeatures *>(Base);
      Features->storageBuffer16BitAccess = VK_TRUE;
      Features->uniformAndStorageBuffer16BitAccess = VK_TRUE;
      Features->storagePushConstant16 = VK_FALSE;
      Features->storageInputOutput16 = VK_TRUE;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDevice8BitStorageFeatures *>(Base);
      Features->storageBuffer8BitAccess = VK_TRUE;
      Features->uniformAndStorageBuffer8BitAccess = VK_TRUE;
      Features->storagePushConstant8 = VK_FALSE;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES: {
      auto *Features = reinterpret_cast<
          VkPhysicalDeviceBufferDeviceAddressFeatures *>(Base);
      Features->bufferDeviceAddress = VK_TRUE;
      Features->bufferDeviceAddressCaptureReplay = VK_FALSE;
      Features->bufferDeviceAddressMultiDevice = VK_FALSE;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_ROBUSTNESS_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceImageRobustnessFeatures *>(Base);
      // Image runtime loads/atomics check view mip/coordinate/layer/sample
      // bounds; stores discard out-of-range writes.
      Features->robustImageAccess = VK_TRUE;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROTECTED_MEMORY_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceProtectedMemoryFeatures *>(Base);
      Features->protectedMemory = VK_FALSE;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES: {
      auto *Features = reinterpret_cast<
          VkPhysicalDeviceSamplerYcbcrConversionFeatures *>(Base);
      Features->samplerYcbcrConversion = VK_TRUE;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceScalarBlockLayoutFeatures *>(Base);
      // (Roadmap K6a) Confirmed against a real CTS run:
      // `dEQP-VK.ubo.{single_basic_array,2_level_array,3_level_array}.
      // scalar.*` (1512 cases total) now pass 100% of their supported
      // cases, and `dEQP-VK.ubo.*` overall regresses from 0 to only 25
      // residual failures (out of 13240), every one of them a
      // `single_nested_struct`/`random.scalar` case hitting a *separate*,
      // already-tracked nested-struct scalar-layout gap (see
      // VulkanCTSReport.md/Roadmap.md's own K6a follow-up entry) rather
      // than anything this flag's own vector/matrix-array substitution
      // fix addresses.
      Features->scalarBlockLayout = VK_TRUE;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceShaderAtomicInt64Features *>(Base);
      Features->shaderBufferInt64Atomics = VK_FALSE;
      Features->shaderSharedInt64Atomics = VK_FALSE;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES: {
      auto *Features = reinterpret_cast<
          VkPhysicalDeviceShaderDrawParametersFeatures *>(Base);
      // (roadmap K6c) gl_BaseVertex/gl_BaseInstance/gl_DrawID are all real:
      // CanonicalizeStage.cpp maps the three SPIR-V builtins,
      // VertexWrapper.cpp's loadVertexSystemValue reads each from the
      // compiled per-invocation struct, and Executor.cpp populates that
      // struct's BaseVertex/BaseInstance/DrawID fields from the real draw
      // command (including each indirect draw's own position for
      // gl_DrawID, see DrawCommand::DrawID's own comment).
      Features->shaderDrawParameters = VK_TRUE;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceShaderFloat16Int8Features *>(Base);
      Features->shaderFloat16 = VK_TRUE;
      Features->shaderInt8 = VK_TRUE;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT_CONTROLS_2_FEATURES: {
      auto *Features = reinterpret_cast<
          VkPhysicalDeviceShaderFloatControls2Features *>(Base);
      Features->shaderFloatControls2 = VK_TRUE;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TEXTURE_COMPRESSION_ASTC_HDR_FEATURES: {
      auto *Features = reinterpret_cast<
          VkPhysicalDeviceTextureCompressionASTCHDRFeatures *>(Base);
      Features->textureCompressionASTC_HDR = VK_FALSE;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VARIABLE_POINTERS_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceVariablePointersFeatures *>(Base);
      Features->variablePointersStorageBuffer = VK_TRUE;
      Features->variablePointers = VK_TRUE;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceVulkanMemoryModelFeatures *>(Base);
      Features->vulkanMemoryModel = VK_TRUE;
      Features->vulkanMemoryModelDeviceScope = VK_TRUE;
      Features->vulkanMemoryModelAvailabilityVisibilityChains = VK_FALSE;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES: {
      // (roadmap H2/H5e) `multiview`/`multiviewGeometryShader` are real
      // (see the dedicated-struct case above); every other 1.1-promoted
      // bit stays `VK_FALSE`, still explicitly written for the same
      // guard-pattern reason that case documents.
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceVulkan11Features *>(Base);
      Features->storageBuffer16BitAccess = VK_TRUE;
      Features->uniformAndStorageBuffer16BitAccess = VK_TRUE;
      Features->storagePushConstant16 = VK_FALSE;
      // (roadmap L98(a)) `storageInputOutput16` is real: a `float16_t`/
      // `f16vec*` shader-stage-IO varying is widened to a genuine
      // `float32` at the compiled wrapper's own stage-storage load/store
      // boundary (`VertexWrapper.cpp` et al.'s `stageStorageLoadType`/
      // `narrowStageStorageLoad`/`widenForStageStorageStore`), so every
      // existing stage-storage consumer -- most importantly
      // `Executor.cpp`'s `lerpVertex`, which interpolates any `Float`-
      // typed varying as a real `float32` bit pattern -- needs no change
      // and remains correct. Buffer storage uses the separate byte-addressed
      // resource helpers rather than this stage-IO representation.
      Features->storageInputOutput16 = VK_TRUE;
      Features->multiview = VK_TRUE;
      Features->multiviewGeometryShader = VK_TRUE;
      Features->multiviewTessellationShader = VK_FALSE;
      Features->variablePointersStorageBuffer = VK_TRUE;
      Features->variablePointers = VK_TRUE;
      Features->protectedMemory = VK_FALSE;
      Features->samplerYcbcrConversion = VK_TRUE;
      // (roadmap K6c) see the dedicated VK_PHYSICAL_DEVICE_SHADER_DRAW_
      // PARAMETERS_FEATURES case above for why this is real.
      Features->shaderDrawParameters = VK_TRUE;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceVulkan12Features *>(Base);
      // (roadmap C6) Every field is written explicitly, true or false, for
      // the same guard-pattern reason `VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_
      // VULKAN_1_1_FEATURES` above documents -- this struct has no
      // "leave everything else zeroed" shortcut since some of its fields
      // are true.
      // (roadmap K6b) `VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE` is
      // already a fully-implemented per-axis addressing mode: `Image.cpp`
      // maps the enum to `SamplerAddressMode::MirrorClampToEdge`, and the
      // CPU runtime's `femeRTApplyAddressMode` (FeMeRuntimeCPU.c) already
      // handles mode 4 (`M = Coord < 0 ? -1 - Coord : Coord; return M >=
      // Size ? Size - 1 : M;`), identically to every other address mode.
      // This feature bit only gates *advertising* that pre-existing
      // support, not implementing new behavior.
      Features->samplerMirrorClampToEdge = VK_TRUE;
      // (roadmap K6h) `vkCmdDrawIndirectCount`/`vkCmdDrawIndexedIndirectCount`
      // (`VK_KHR_draw_indirect_count`, core in 1.2) are now implemented --
      // see `CommandBuffer.cpp`'s `drawIndirectCount` and the merged
      // `DrawIndirect`/`DrawIndirectCount` execution-switch case.
      Features->drawIndirectCount = VK_TRUE;
      Features->storageBuffer8BitAccess = VK_TRUE;
      Features->uniformAndStorageBuffer8BitAccess = VK_TRUE;
      Features->storagePushConstant8 = VK_FALSE;
      Features->shaderBufferInt64Atomics = VK_FALSE;
      Features->shaderSharedInt64Atomics = VK_FALSE;
      // (roadmap L98(a)) See `storageInputOutput16`'s own comment above
      // for the stage-IO half of this feature; `half`-typed *arithmetic*
      // (not just stage-IO) needs no dedicated FeMe support either --
      // SPIR-V-to-LLVM conversion already maps `OpTypeFloat 16` to LLVM's
      // own `half` type generically, and the CPU JIT's target lowering
      // already legalizes `half` arithmetic (via software emulation where
      // the host lacks native `_Float16` support), the same way it does
      // for any other LLVM-native scalar type.
      Features->shaderFloat16 = VK_TRUE;
      Features->shaderInt8 = VK_TRUE;
      // (roadmap J2/K5) Every sub-feature the spec's "Feature Requirements"
      // list for `descriptorIndexing` names is genuinely supported -- see
      // `fillDescriptorIndexingFeatures`.
      Features->descriptorIndexing = VK_TRUE;
      fillDescriptorIndexingFeatures(*Features);
      // (roadmap K6g) `Sampler`'s constructor (Image.cpp) now parses a
      // chained `VkSamplerReductionModeCreateInfo` and the CPU runtime's
      // own bilinear/trilinear (and cube-seamless) blend sites
      // (`femeRTSampleLinear{1D,2D,3D}`/`Filtered{1D,2D,3D}`/
      // `CubeLinearAtLevel`/`FilteredCube`, FeMeRuntimeCPU.c) reduce via
      // component-wise min/max instead of blending whenever `Samp`'s
      // `ReductionMode` requests it -- confirmed against a real CTS run
      // (`dEQP-VK.pipeline.monolithic.sampler.view_type.*.mag_reduce`/
      // `min_reduce`).
      Features->samplerFilterMinmax = VK_TRUE;
      // (Roadmap K6a) See the VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_
      // BLOCK_LAYOUT_FEATURES case above for the CTS evidence backing
      // this flip.
      Features->scalarBlockLayout = VK_TRUE;
      Features->imagelessFramebuffer = VK_TRUE;
      Features->uniformBufferStandardLayout = VK_TRUE;
      Features->shaderSubgroupExtendedTypes = VK_TRUE;
      Features->separateDepthStencilLayouts = VK_TRUE;
      Features->hostQueryReset = VK_TRUE;
      Features->timelineSemaphore = VK_TRUE;
      Features->bufferDeviceAddress = VK_TRUE;
      Features->bufferDeviceAddressCaptureReplay = VK_FALSE;
      Features->bufferDeviceAddressMultiDevice = VK_FALSE;
      Features->vulkanMemoryModel = VK_TRUE;
      Features->vulkanMemoryModelDeviceScope = VK_TRUE;
      Features->vulkanMemoryModelAvailabilityVisibilityChains = VK_FALSE;
      // Roadmap H3: `VK_EXT_shader_viewport_index_layer`'s core-1.2-promoted
      // feature pair -- gates whether a non-geometry shader stage (e.g. the
      // vertex stage) may itself write `gl_ViewportIndex`/`gl_Layer` (rather
      // than requiring a geometry shader, which this ICD does not
      // implement). The executor now resolves `ViewportIndex`/`Layer` stage
      // outputs from any stage that writes them (`Executor.cpp`'s
      // `resolvePrimitiveState`), so both can honestly flip to `VK_TRUE`.
      Features->shaderOutputViewportIndex = VK_TRUE;
      Features->shaderOutputLayer = VK_TRUE;
      // (roadmap C6) No `OpGroupNonUniformBroadcast` conversion exists at
      // all (see the dedicated-struct case above), so there is no
      // non-dynamic-index broadcast this bit could be lying about: every
      // broadcast operation this ICD implements (none) supports a dynamic
      // id, vacuously.
      Features->subgroupBroadcastDynamicId = VK_TRUE;
      break;
    }
    // (roadmap L12b) `VK_EXT_descriptor_indexing`'s own pre-promotion
    // feature struct: `dEQP-VK.api.info.vulkan1p2.feature_extensions_
    // consistency` cross-checks every field here against the aggregate
    // `VkPhysicalDeviceVulkan12Features` case above, so every field must
    // agree exactly with its counterpart there.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES_EXT: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceDescriptorIndexingFeaturesEXT *>(
              Base);
      fillDescriptorIndexingFeatures(*Features);
      break;
    }
    // (roadmap E1) The aggregate `VkPhysicalDeviceVulkan13Features` struct:
    // every member is written explicitly, true or false, for the same
    // guard-pattern reason `VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_
    // FEATURES` above documents. Each value must agree with its dedicated
    // feature struct, including the image runtime's robust access above.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceVulkan13Features *>(Base);
      Features->robustImageAccess = VK_TRUE;
      // (roadmap E14) `Descriptor.{h,cpp}`'s byte-blob descriptor storage
      // implements `VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK`, so this bit
      // -- like `dynamicRendering` above -- must agree with the dedicated
      // `VkPhysicalDeviceInlineUniformBlockFeatures` struct case below.
      // `descriptorBindingInlineUniformBlockUpdateAfterBind` is required
      // once both `inlineUniformBlock` and `descriptorIndexing` are
      // advertised (`dEQP-VK.info.device_mandatory_features`). An inline
      // block's bytes are snapshotted by `buildBoundResources` when a
      // submission executes, exactly like every other descriptor, so a
      // write after binding is honored the same way.
      Features->inlineUniformBlock = VK_TRUE;
      Features->descriptorBindingInlineUniformBlockUpdateAfterBind = VK_TRUE;
      // (roadmap E9) `Pipeline.cpp`/`GraphicsPipeline.cpp` honor
      // `VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT`, and
      // `PipelineCache.{h,cpp}` honors `VK_PIPELINE_CACHE_CREATE_
      // EXTERNALLY_SYNCHRONIZED_BIT`, so this bit -- like `dynamicRendering`/
      // `synchronization2` -- must agree with the dedicated
      // `VkPhysicalDevicePipelineCreationCacheControlFeatures` struct case
      // below.
      Features->pipelineCreationCacheControl = VK_TRUE;
      // (roadmap E10) `PrivateData.{h,cpp}` implements
      // `vkCreatePrivateDataSlot`/`vkSetPrivateData`/`vkGetPrivateData`/
      // `vkDestroyPrivateDataSlot`, so this bit -- like
      // `pipelineCreationCacheControl` above -- must agree with the
      // dedicated `VkPhysicalDevicePrivateDataFeatures` struct case below.
      Features->privateData = VK_TRUE;
      // (roadmap E11) SPIR-V's `OpDemoteToHelperInvocation` now converts
      // (SPIRVToLLVMPatterns.cpp/CanonicalizeStage.cpp) to
      // `feme.stage.demote`, whose reference/SIMD lowering
      // (ReferenceLowering.cpp/Linearize.cpp/SIMDize.cpp) already existed,
      // so this bit -- like `pipelineCreationCacheControl`/`privateData`
      // above -- must agree with the dedicated
      // `VkPhysicalDeviceShaderDemoteToHelperInvocationFeatures` struct
      // case below.
      Features->shaderDemoteToHelperInvocation = VK_TRUE;
      // (roadmap E12) SPIR-V's `OpTerminateInvocation` -- a true
      // terminator, unlike `OpDemoteToHelperInvocation` above -- now
      // converts (SPIRVToLLVMPatterns.cpp) to an unconditional
      // discard-and-return reusing `feme.stage.discard`'s own existing
      // reference/SIMD lowering, so this bit -- like
      // `shaderDemoteToHelperInvocation` above -- must agree with the
      // dedicated `VkPhysicalDeviceShaderTerminateInvocationFeatures`
      // struct case below.
      Features->shaderTerminateInvocation = VK_TRUE;
      // (roadmap E7) `Pipeline.cpp`'s `compileComputePipeline` honors both
      // a chained `VkPipelineShaderStageRequiredSubgroupSizeCreateInfo` and
      // `VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT`, so
      // these two bits -- like `synchronization2`/`maintenance4` below --
      // must agree with the dedicated
      // `VkPhysicalDeviceSubgroupSizeControlFeatures` struct case below.
      Features->subgroupSizeControl = VK_TRUE;
      Features->computeFullSubgroups = VK_TRUE;
      // (roadmap E3) `vkCmdPipelineBarrier2`/`vkCmdWriteTimestamp2`/
      // `vkQueueSubmit2`/`vkCmdSetEvent2`/`vkCmdResetEvent2`/
      // `vkCmdWaitEvents2` (CommandBuffer.cpp/Sync.cpp) translate
      // `VkDependencyInfo`'s 2-mask shape down to the existing 1-mask
      // model, so this bit -- like `dynamicRendering` -- must agree with
      // the dedicated `VK_KHR_synchronization2` feature struct case below.
      Features->synchronization2 = VK_TRUE;
      Features->textureCompressionASTC_HDR = VK_FALSE;
      // (roadmap E13) `feme::spirv::WorkgroupGlobalVariablePattern`
      // (SPIRVToLLVMPatterns.cpp) imports a `zero_initializer`'d
      // `Workgroup` variable's own `#llvm.zero`, and
      // `feme::cpu::EntryWrapperPass` zeros the whole groupshared buffer
      // once per group whenever one is present
      // (`GroupSharedLayout::NeedsZeroInit`, GroupShared.h/EntryWrapper.cpp),
      // so this bit -- like `shaderTerminateInvocation` above -- must
      // agree with the dedicated
      // `VkPhysicalDeviceZeroInitializeWorkgroupMemoryFeatures` struct
      // case below.
      Features->shaderZeroInitializeWorkgroupMemory = VK_TRUE;
      Features->dynamicRendering = VK_TRUE;
      // (roadmap E8) `spirv.SDot`/`spirv.UDot`/`spirv.SUDot`/`*AccSat`
      // (SPIRVToLLVMPatterns.cpp) are implemented, so this bit -- like
      // `dynamicRendering`/`synchronization2` -- must agree with the
      // dedicated `VK_KHR_shader_integer_dot_product` feature struct case
      // below. None of the 36 `integerDotProduct*Accelerated` limit bits
      // (`VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES` above)
      // follow from this: this feature bit only claims the operations are
      // supported, not that any of them run faster than the equivalent
      // scalar sequence on this CPU target.
      Features->shaderIntegerDotProduct = VK_TRUE;
      // (roadmap E4) `vkGetDeviceBufferMemoryRequirements`/
      // `vkGetDeviceImageMemoryRequirements`/
      // `vkGetDeviceImageSparseMemoryRequirements` (Buffer.cpp/Image.cpp)
      // are implemented, so this bit -- like `dynamicRendering`/
      // `synchronization2` -- must agree with the dedicated
      // `VK_KHR_maintenance4` feature struct case below.
      Features->maintenance4 = VK_TRUE;
      break;
    }
    // (roadmap E1) The aggregate `VkPhysicalDeviceVulkan14Features` struct:
    // every member is written explicitly, true or false, for the same
    // guard-pattern reason `VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_
    // FEATURES` above documents. (roadmap E5) `maintenance5` is the one bit
    // this ICD genuinely implements (a null dynamic-rendering attachment
    // view, `VK_FORMAT_A8_UNORM`/`A1B5G5R5_UNORM_PACK16`, and
    // `vkCmdBindIndexBuffer2`) -- see the dedicated
    // `VkPhysicalDeviceMaintenance5FeaturesKHR` struct case below, which
    // this must agree with; every other 1.4 bit remains unimplemented.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceVulkan14Features *>(Base);
      // (roadmap F1) `vkGetPhysicalDeviceQueueFamilyProperties2`'s
      // `VkQueueFamilyGlobalPriorityProperties` chain now reports the full
      // mandatory priority list for every queue family (see
      // `fillQueueFamilyGlobalPriorityProperties` below), so this bit --
      // like `maintenance5`/`maintenance6` above -- must agree with the
      // dedicated `VkPhysicalDeviceGlobalPriorityQueryFeatures` struct case
      // below.
      Features->globalPriorityQuery = VK_TRUE;
      // (roadmap F2) `spirv.GroupNonUniformRotateKHR` now converts
      // (SPIRVToLLVMPatterns.cpp's `RotateConversionPattern`), covering both
      // the plain and `cluster_size` (clustered) forms with the same
      // pattern, so these two bits -- like `globalPriorityQuery` above --
      // must agree with the dedicated
      // `VkPhysicalDeviceShaderSubgroupRotateFeatures` struct case below.
      Features->shaderSubgroupRotate = VK_TRUE;
      Features->shaderSubgroupRotateClustered = VK_TRUE;
      Features->shaderFloatControls2 = VK_TRUE;
      // (roadmap F4) `spirv.KHR.AssumeTrue`/`spirv.KHR.Expect` now convert
      // directly to `llvm.assume`/`llvm.expect` (SPIRVToLLVMPatterns.cpp's
      // `AssumeTrueConversionPattern`/`ExpectConversionPattern`), so this
      // bit -- like `shaderSubgroupRotate` above -- must agree with the
      // dedicated `VkPhysicalDeviceShaderExpectAssumeFeaturesKHR` struct
      // case below.
      Features->shaderExpectAssume = VK_TRUE;
      // (roadmap F5) `VkPipelineRasterizationLineStateCreateInfoKHR`'s
      // `lineRasterizationMode`/stipple fields now translate
      // (`GraphicsPipeline.cpp`'s `translateRasterState`), and
      // `feme::graphics::executeDraws`' line-topology quad expansion
      // implements all three styles plus stippling (Executor.cpp), so
      // these six bits -- like `shaderExpectAssume` above -- must agree
      // with the dedicated `VkPhysicalDeviceLineRasterizationFeaturesKHR`
      // struct case below.
      Features->rectangularLines = VK_TRUE;
      Features->bresenhamLines = VK_TRUE;
      Features->smoothLines = VK_TRUE;
      Features->stippledRectangularLines = VK_TRUE;
      Features->stippledBresenhamLines = VK_TRUE;
      Features->stippledSmoothLines = VK_TRUE;
      // (roadmap F6) `VkPipelineVertexInputDivisorStateCreateInfo`'s
      // per-binding divisor -- including the `0` case, "every instance
      // reads `firstInstance`" -- is now honored by both
      // `GraphicsPipeline.cpp`'s `translateVertexInput` and the executor's
      // fetch-index formula (Executor.cpp), so these two bits -- like
      // `rectangularLines` above -- must agree with the dedicated
      // `VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR` struct case
      // below.
      Features->vertexAttributeInstanceRateDivisor = VK_TRUE;
      Features->vertexAttributeInstanceRateZeroDivisor = VK_TRUE;
      // (roadmap F7) `vkCmdBindIndexBuffer`'s index read (CommandBuffer.cpp)
      // and the executor's fetch (Executor.cpp) both gained an 8-bit case,
      // so this bit -- like `vertexAttributeInstanceRateDivisor` above --
      // must agree with the dedicated `VkPhysicalDeviceIndexTypeUint8
      // FeaturesKHR` struct case below.
      Features->indexTypeUint8 = VK_TRUE;
      // (roadmap F8a) `feme::spirv::SubpassLoadPattern` (SPIRVToLLVMPatterns
      // .cpp) plus FragmentWrapper.cpp's `lowerFragmentSubpassLoad` give a
      // fragment shader's `subpassInput` local read real pixels, resolved
      // through `vkCmdSetRenderingInputAttachmentIndices`'s mapping
      // (CommandBuffer.cpp's `buildSubpassInputHeap`) -- proven end to end
      // by DrawTest's `SubpassLoadReadsBackTheColorAttachmentItWrote` -- so
      // this bit, like `indexTypeUint8` above, must agree with the
      // dedicated `VkPhysicalDeviceDynamicRenderingLocalReadFeatures` case
      // below. Roadmap F8b then proved the same true for a depth/stencil
      // attachment too (`SubpassLoadReadsBackTheDepthAttachmentItWrote`/
      // `SubpassLoadReadsBackTheStencilAttachmentItWrote`), and F8c a
      // multisample one (`SubpassLoadReadsBackAnExplicitSampleOfThe
      // ColorAttachmentItWrote`) -- this feature bit's own `dynamicRendering
      // LocalReadMultisampledAttachments` limit field agrees, now `VK_TRUE`
      // below too.
      Features->dynamicRenderingLocalRead = VK_TRUE;
      Features->maintenance5 = VK_TRUE;
      // (roadmap E6) `vkCmdBindDescriptorSets2`/`vkCmdPushConstants2`
      // (CommandBuffer.cpp) are implemented, so this bit -- like
      // `maintenance5` -- must agree with the dedicated
      // `VkPhysicalDeviceMaintenance6Features` struct case below.
      Features->maintenance6 = VK_TRUE;
      // (roadmap F9) `vkCmdBindPipeline` (CommandBuffer.cpp) now honors
      // `VK_PIPELINE_CREATE_PROTECTED_ACCESS_ONLY_BIT`/`VK_PIPELINE_CREATE_
      // NO_PROTECTED_ACCESS_BIT` (`Pipeline::createFlags`), so this bit --
      // like `maintenance6` above -- must agree with the dedicated
      // `VkPhysicalDevicePipelineProtectedAccessFeatures` struct case below.
      // This ICD has no protected-memory model at all (`protectedMemory`
      // stays `VK_FALSE` below), so enabling this feature is "ineffective,
      // but... nevertheless not incorrect" (the extension's own spec text);
      // what it *does* honestly implement is the per-pipeline restriction
      // those two flags describe -- see `vkCmdBindPipeline`'s own comment.
      Features->pipelineProtectedAccess = VK_TRUE;
      // (roadmap F10) `VkPipelineRobustnessCreateInfo` is now accepted and
      // validated at both compute and graphics pipeline creation
      // (`Pipeline.cpp`'s `resolvePipelineRobustness`, called from
      // `vkCreateComputePipelines`/`GraphicsPipeline.cpp`'s
      // `translateFixedFunctionState`), so this bit -- like
      // `pipelineProtectedAccess` above -- must agree with the dedicated
      // `VkPhysicalDevicePipelineRobustnessFeatures` struct case below.
      Features->pipelineRobustness = VK_TRUE;
      // (roadmap F11) `vkCopyMemoryToImage`/`vkCopyImageToMemory`/
      // `vkCopyImageToImage`/`vkTransitionImageLayout` (HostImageCopy.cpp)
      // are implemented, so this bit -- like `pipelineRobustness` above --
      // must agree with the dedicated `VkPhysicalDeviceHostImageCopyFeatures`
      // struct case below.
      Features->hostImageCopy = VK_TRUE;
      // (roadmap F12) `vkCmdPushDescriptorSet`/`vkCmdPushDescriptorSetWith
      // Template` (CommandBuffer.cpp) are implemented, so this bit -- like
      // `hostImageCopy` above -- is now `VK_TRUE`. Unlike every other
      // feature bit this aggregate case sets, `pushDescriptor` has no
      // dedicated `VkPhysicalDevicePushDescriptor*Features` struct of its
      // own to agree with (`VK_KHR_push_descriptor`'s own promotion added
      // only a dedicated *properties* struct, `VkPhysicalDevicePush
      // DescriptorProperties` -- see its case below -- since the feature
      // bit itself is new as of this 1.4 promotion, not carried forward
      // from a pre-existing extension-specific features struct the way
      // `hostImageCopy`/`pipelineRobustness` above were).
      Features->pushDescriptor = VK_TRUE;
      break;
    }
    // (V6) `VK_KHR_dynamic_rendering`'s own feature struct, whose 1.3 core
    // and `KHR` spellings share one `sType`.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceDynamicRenderingFeatures *>(Base);
      Features->dynamicRendering = VK_TRUE;
      break;
    }
    // (roadmap E3) `VK_KHR_synchronization2`'s own feature struct, whose
    // 1.3 core and `KHR` spellings share one `sType`, exactly like
    // `dynamicRendering` above.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceSynchronization2Features *>(Base);
      Features->synchronization2 = VK_TRUE;
      break;
    }
    // (roadmap E4) `VK_KHR_maintenance4`'s own feature struct, whose 1.3
    // core and `KHR` spellings share one `sType`, exactly like
    // `synchronization2` above.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceMaintenance4Features *>(Base);
      Features->maintenance4 = VK_TRUE;
      break;
    }
    // (roadmap E7) `VK_EXT_subgroup_size_control`'s own feature struct,
    // whose 1.3 core and `EXT` spellings share one `sType`, exactly like
    // `maintenance4` above.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceSubgroupSizeControlFeatures *>(Base);
      Features->subgroupSizeControl = VK_TRUE;
      Features->computeFullSubgroups = VK_TRUE;
      break;
    }
    // (roadmap E14) `VK_EXT_inline_uniform_block`'s own feature struct,
    // whose 1.3 core and `EXT` spellings share one `sType`, exactly like
    // `subgroupSizeControl` above.
    // `descriptorBindingInlineUniformBlockUpdateAfterBind` matches the
    // aggregate `VkPhysicalDeviceVulkan13Features` case.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INLINE_UNIFORM_BLOCK_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceInlineUniformBlockFeatures *>(Base);
      Features->inlineUniformBlock = VK_TRUE;
      Features->descriptorBindingInlineUniformBlockUpdateAfterBind = VK_TRUE;
      break;
    }
    // (roadmap E5) `VK_KHR_maintenance5`'s own feature struct. Unlike
    // `dynamicRendering`/`synchronization2`/`maintenance4` above, this
    // extension's core promotion added no core-spelled alias struct of its
    // own, so only the `KHR`-suffixed `sType`/type exist.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceMaintenance5FeaturesKHR *>(Base);
      Features->maintenance5 = VK_TRUE;
      break;
    }
    // (roadmap E6) `VK_KHR_maintenance6`'s own feature struct, whose 1.4
    // core and `KHR` spellings share one `sType` (unlike `maintenance5`
    // above, this extension's core promotion did add a core-spelled
    // alias), agreeing with the aggregate `VkPhysicalDeviceVulkan14Features`
    // case above.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_6_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceMaintenance6Features *>(Base);
      Features->maintenance6 = VK_TRUE;
      break;
    }
    // (roadmap F1) `VK_KHR_global_priority`'s own feature struct, whose 1.4
    // core and `KHR` spellings share one `sType`, exactly like
    // `maintenance6` above, agreeing with the aggregate
    // `VkPhysicalDeviceVulkan14Features` case above.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GLOBAL_PRIORITY_QUERY_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceGlobalPriorityQueryFeatures *>(Base);
      Features->globalPriorityQuery = VK_TRUE;
      break;
    }
    // (roadmap F2) `VK_KHR_shader_subgroup_rotate`'s own feature struct,
    // whose 1.4 core and `KHR` spellings share one `sType`, exactly like
    // `globalPriorityQuery` above, agreeing with the aggregate
    // `VkPhysicalDeviceVulkan14Features` case above.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_ROTATE_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceShaderSubgroupRotateFeatures *>(
              Base);
      Features->shaderSubgroupRotate = VK_TRUE;
      Features->shaderSubgroupRotateClustered = VK_TRUE;
      break;
    }
    // (roadmap F4) `VK_KHR_shader_expect_assume`'s own feature struct,
    // whose 1.4 core and `KHR` spellings share one `sType`, exactly like
    // `shaderSubgroupRotate` above, agreeing with the aggregate
    // `VkPhysicalDeviceVulkan14Features` case above.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_EXPECT_ASSUME_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceShaderExpectAssumeFeatures *>(Base);
      Features->shaderExpectAssume = VK_TRUE;
      break;
    }
    // (roadmap F5) `VK_KHR_line_rasterization`'s own feature struct, whose
    // 1.4 core and `KHR` spellings share one `sType`, exactly like
    // `shaderExpectAssume` above, agreeing with the aggregate
    // `VkPhysicalDeviceVulkan14Features` case above.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceLineRasterizationFeatures *>(Base);
      Features->rectangularLines = VK_TRUE;
      Features->bresenhamLines = VK_TRUE;
      Features->smoothLines = VK_TRUE;
      Features->stippledRectangularLines = VK_TRUE;
      Features->stippledBresenhamLines = VK_TRUE;
      Features->stippledSmoothLines = VK_TRUE;
      break;
    }
    // (roadmap F6) `VK_KHR_vertex_attribute_divisor`'s own feature struct,
    // whose 1.4 core and `KHR` spellings share one `sType`, exactly like
    // `rectangularLines` above, agreeing with the aggregate
    // `VkPhysicalDeviceVulkan14Features` case above.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceVertexAttributeDivisorFeatures *>(
              Base);
      Features->vertexAttributeInstanceRateDivisor = VK_TRUE;
      Features->vertexAttributeInstanceRateZeroDivisor = VK_TRUE;
      break;
    }
    // (roadmap F7) `VK_KHR_index_type_uint8`'s own feature struct, whose
    // 1.4 core and `KHR`/`EXT` spellings share one `sType`, exactly like
    // `vertexAttributeInstanceRateDivisor` above, agreeing with the
    // aggregate `VkPhysicalDeviceVulkan14Features` case above.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INDEX_TYPE_UINT8_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceIndexTypeUint8Features *>(Base);
      Features->indexTypeUint8 = VK_TRUE;
      break;
    }
    // (roadmap F8a) `VK_KHR_dynamic_rendering_local_read`'s own feature
    // struct, whose 1.4 core and `KHR` spellings share one `sType`, exactly
    // like `indexTypeUint8` above, agreeing with the aggregate
    // `VkPhysicalDeviceVulkan14Features` case above.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceDynamicRenderingLocalReadFeatures *>(
              Base);
      Features->dynamicRenderingLocalRead = VK_TRUE;
      break;
    }
    // (roadmap F9) `VK_EXT_pipeline_protected_access`'s own feature struct,
    // whose 1.4 core and `EXT` spellings share one `sType`, exactly like
    // `dynamicRenderingLocalRead` above, agreeing with the aggregate
    // `VkPhysicalDeviceVulkan14Features` case above.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_PROTECTED_ACCESS_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDevicePipelineProtectedAccessFeatures *>(
              Base);
      Features->pipelineProtectedAccess = VK_TRUE;
      break;
    }
    // (roadmap F10) `VK_EXT_pipeline_robustness`'s own feature struct,
    // whose 1.4 core and `EXT` spellings share one `sType`, exactly like
    // `pipelineProtectedAccess` above, agreeing with the aggregate
    // `VkPhysicalDeviceVulkan14Features` case above.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_ROBUSTNESS_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDevicePipelineRobustnessFeatures *>(Base);
      Features->pipelineRobustness = VK_TRUE;
      break;
    }
    // (roadmap F11) `VK_EXT_host_image_copy`'s own feature struct, whose
    // 1.4 core and `EXT` spellings share one `sType`, exactly like
    // `pipelineRobustness` above, agreeing with the aggregate
    // `VkPhysicalDeviceVulkan14Features` case above.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceHostImageCopyFeatures *>(Base);
      Features->hostImageCopy = VK_TRUE;
      break;
    }
    // (roadmap E8) `VK_KHR_shader_integer_dot_product`'s own feature
    // struct, whose 1.3 core and `KHR` spellings share one `sType`, exactly
    // like `maintenance4` above.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceShaderIntegerDotProductFeatures *>(
              Base);
      Features->shaderIntegerDotProduct = VK_TRUE;
      break;
    }
    // (roadmap E9) `VK_EXT_pipeline_creation_cache_control`'s own feature
    // struct, whose 1.3 core and `EXT` spellings share one `sType`, exactly
    // like `subgroupSizeControl` above.
    // `vkCreateComputePipelines`/`vkCreateGraphicsPipelines` (Pipeline.cpp/
    // GraphicsPipeline.cpp) honor `VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_
    // COMPILE_REQUIRED_BIT`, and `vkCreatePipelineCache` (Pipeline.cpp)
    // honors `VK_PIPELINE_CACHE_CREATE_EXTERNALLY_SYNCHRONIZED_BIT`
    // (PipelineCache.{h,cpp}), so this bit -- like `maintenance4`/
    // `subgroupSizeControl` above -- must agree with the aggregate
    // `VkPhysicalDeviceVulkan13Features` case above.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES: {
      auto *Features = reinterpret_cast<
          VkPhysicalDevicePipelineCreationCacheControlFeatures *>(Base);
      Features->pipelineCreationCacheControl = VK_TRUE;
      break;
    }
    // (roadmap E10) `VK_EXT_private_data`'s own feature struct, whose 1.3
    // core and `EXT` spellings share one `sType`, exactly like
    // `pipelineCreationCacheControl` above. `PrivateData.{h,cpp}` implements
    // all four entrypoints unconditionally, so this bit is unconditionally
    // true.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIVATE_DATA_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDevicePrivateDataFeatures *>(Base);
      Features->privateData = VK_TRUE;
      break;
    }
    // (roadmap E11) `VK_EXT_shader_demote_to_helper_invocation`'s own
    // feature struct, whose 1.3 core and `EXT` spellings share one
    // `sType`, exactly like `pipelineCreationCacheControl`/`privateData`
    // above. `SPIRVToLLVMPatterns.cpp`/`CanonicalizeStage.cpp` convert
    // `OpDemoteToHelperInvocation` to `feme.stage.demote` unconditionally,
    // so this bit -- like those above -- must agree with the aggregate
    // `VkPhysicalDeviceVulkan13Features` case above.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES: {
      auto *Features = reinterpret_cast<
          VkPhysicalDeviceShaderDemoteToHelperInvocationFeatures *>(Base);
      Features->shaderDemoteToHelperInvocation = VK_TRUE;
      break;
    }
    // (roadmap E12) `VK_KHR_shader_terminate_invocation`'s own feature
    // struct, whose 1.3 core and `KHR` spellings share one `sType`, exactly
    // like `shaderDemoteToHelperInvocation` above.
    // `SPIRVToLLVMPatterns.cpp` converts `OpTerminateInvocation` to an
    // unconditional discard-and-return, so this bit -- like the one above
    // -- must agree with the aggregate `VkPhysicalDeviceVulkan13Features`
    // case above.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_TERMINATE_INVOCATION_FEATURES: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceShaderTerminateInvocationFeatures *>(
              Base);
      Features->shaderTerminateInvocation = VK_TRUE;
      break;
    }
    // (roadmap E13) `VK_KHR_zero_initialize_workgroup_memory`'s own
    // feature struct, whose 1.3 core and `KHR` spellings share one
    // `sType`, exactly like `shaderTerminateInvocation` above. A
    // `zero_initializer`'d SPIR-V `Workgroup` variable's groupshared
    // buffer is zeroed once per group (GroupShared.h/EntryWrapper.cpp),
    // so this bit -- like the one above -- must agree with the aggregate
    // `VkPhysicalDeviceVulkan13Features` case above.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ZERO_INITIALIZE_WORKGROUP_MEMORY_FEATURES: {
      auto *Features = reinterpret_cast<
          VkPhysicalDeviceZeroInitializeWorkgroupMemoryFeatures *>(Base);
      Features->shaderZeroInitializeWorkgroupMemory = VK_TRUE;
      break;
    }
    // (roadmap C4c) `VK_EXT_extended_dynamic_state`'s own feature struct:
    // all 12 dynamic states it adds are implemented (GraphicsPipeline.cpp/
    // CommandBuffer.cpp), so this is unconditionally true, exactly like
    // `dynamicRendering` above.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceExtendedDynamicStateFeaturesEXT *>(
              Base);
      Features->extendedDynamicState = VK_TRUE;
      break;
    }
    // (roadmap E18) `VK_EXT_texel_buffer_alignment`'s own feature struct
    // (there is no aggregate 1.3/1.4 feature-struct field to agree with --
    // only this extension's *properties* struct was promoted to core
    // 1.3, per the Vulkan specification -- unlike every other row's
    // feature bit above). `vkCreateBufferView` (Buffer.cpp) needs no
    // stricter offset alignment than the dedicated
    // `VkPhysicalDeviceTexelBufferAlignmentProperties` case
    // (`fillProperties2Chain` above) already reports, so this is
    // unconditionally true, exactly like `extendedDynamicState` above.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TEXEL_BUFFER_ALIGNMENT_FEATURES_EXT: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceTexelBufferAlignmentFeaturesEXT *>(
              Base);
      Features->texelBufferAlignment = VK_TRUE;
      break;
    }
    // (roadmap E19) `VK_EXT_4444_formats`'s own feature struct; like
    // `maintenance5` above, this extension's core promotion added no
    // core-spelled alias struct of its own, only the `EXT`-suffixed one.
    // Both formats it names (`Format.cpp`'s `mapVkFormat`) are recognized
    // `VkFormat` values, so both bits are unconditionally true.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_4444_FORMATS_FEATURES_EXT: {
      auto *Features =
          reinterpret_cast<VkPhysicalDevice4444FormatsFeaturesEXT *>(Base);
      Features->formatA4R4G4B4 = VK_TRUE;
      Features->formatA4B4G4R4 = VK_TRUE;
      break;
    }
    // (roadmap H6f) `VK_EXT_mesh_shader`'s own feature struct:
    // `GraphicsPipeline.cpp`'s `vkCreateGraphicsPipelines` genuinely
    // accepts and compiles both a mesh stage (required) and a task stage
    // (optional), and `CommandBuffer.cpp`'s `vkCmdDrawMeshTasksEXT`/
    // `vkCmdDrawMeshTasksIndirectEXT`/`vkCmdDrawMeshTasksIndirectCountEXT`
    // dispatch them through the same prepared-draw path `vkCmdDraw*`
    // already uses, so `taskShader`/`meshShader` are unconditionally true
    // -- mirroring `geometryShader`/`tessellationShader`'s own "advertise
    // the wiring, not unimplemented content" precedent (PhysicalDeviceInfo.
    // cpp): real mesh/task shader *content* generation is still blocked on
    // roadmap H6h/H6i, exactly as those two stages' own bodies are today.
    // Every other bit here names a feature this implementation does not
    // have (multiview mesh output, primitive-shading-rate-from-mesh, and
    // the mesh/task query pool counters), so those stay `VK_FALSE`.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceMeshShaderFeaturesEXT *>(Base);
      Features->taskShader = VK_TRUE;
      Features->meshShader = VK_TRUE;
      Features->multiviewMeshShader = VK_FALSE;
      Features->primitiveFragmentShadingRateMeshShader = VK_FALSE;
      Features->meshShaderQueries = VK_FALSE;
      break;
    }
    // (roadmap H21c/H173(b)) `VK_EXT_transform_feedback`'s own feature
    // struct: real single-stream, vertex-shader-only capture now exists
    // (Executor.cpp's "Transform feedback capture", CommandBuffer.cpp's
    // `EndTransformFeedback`), so `transformFeedback` is true; multiple
    // simultaneous output streams (every stream with its own
    // `XfbBuffer`-tagged element, captured independently regardless of
    // `VkPipelineRasterizationStateStreamCreateInfoEXT`'s own
    // rasterization-only stream selection) now also capture correctly
    // (`Executor.cpp`'s `flattenStream`/per-stream capture loop, roadmap
    // H173(b)), so `geometryStreams` is now true too.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceTransformFeedbackFeaturesEXT *>(
              Base);
      Features->transformFeedback = VK_TRUE;
      Features->geometryStreams = VK_TRUE;
      break;
    }
    // (roadmap H21d/H173(b)) `VK_EXT_primitives_generated_query`'s own
    // feature struct: the query type counts the same quantity as `CLIPPING_
    // INVOCATIONS_BIT` (`QueryPool.h`'s file comment), which this ICD
    // already computes honestly for every draw shape, so
    // `primitivesGeneratedQuery` is true. `primitivesGeneratedQueryWith
    // RasterizerDiscard` stays false since `rasterizerDiscardEnable`
    // itself is not implemented yet (roadmap H21g -- any pipeline
    // requesting it is rejected outright at pipeline-creation time, so no
    // query could ever observe the distinction this bit exists to cover).
    // `primitivesGeneratedQueryWithNonZeroStreams` is now true, mirroring
    // `geometryStreams` above -- `Executor.cpp`'s own
    // `GeometryShaderPrimitives`/`ClippingInvocations` accounting already
    // counts every emitted primitive regardless of which stream
    // rasterization selects, so a non-zero-stream primitives-generated
    // query already reads a real, correct count.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIMITIVES_GENERATED_QUERY_FEATURES_EXT: {
      auto *Features = reinterpret_cast<
          VkPhysicalDevicePrimitivesGeneratedQueryFeaturesEXT *>(Base);
      Features->primitivesGeneratedQuery = VK_TRUE;
      Features->primitivesGeneratedQueryWithRasterizerDiscard = VK_FALSE;
      Features->primitivesGeneratedQueryWithNonZeroStreams = VK_TRUE;
      break;
    }
    // (roadmap H29b/H29c) `VK_EXT_graphics_pipeline_library`'s own feature
    // struct: `vkCreateGraphicsPipelines` now recognizes
    // `VK_PIPELINE_CREATE_LIBRARY_BIT_KHR` (building a real, self-owned
    // `GraphicsPipelineLibrary` object per H29b) and a chained
    // `VkPipelineLibraryCreateInfoKHR::pLibraries` on a non-library call
    // (merging every linked library's own state, plus any this call
    // supplies directly, into one complete pipeline through the existing,
    // unmodified `compileGraphicsPipeline` -- H29c,
    // `synthesizeLinkedGraphicsPipelineCreateInfo` in
    // GraphicsPipeline.cpp), so `graphicsPipelineLibrary` is genuinely
    // true now.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT: {
      auto *Features = reinterpret_cast<
          VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT *>(Base);
      Features->graphicsPipelineLibrary = VK_TRUE;
      break;
    }
    // (roadmap L69/L69(a)) `VK_KHR_compute_shader_derivatives`'s own feature
    // struct: `compileComputePipeline` (Pipeline.cpp) accepts an entry point
    // declaring either `DerivativeGroupLinearKHR` (this CPU target's
    // already-`LocalInvocationIndex`-ordered compute-stage lane assignment
    // matches this mode's own spec-defined grouping exactly) or
    // `DerivativeGroupQuadsKHR` (its physical lane assignment is
    // reinterpreted into real 2x2 spatial tiles, see `WaveLowering.cpp`'s
    // `decomposeQuadTiledComponent`), so both feature bits are genuinely
    // true.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR: {
      auto *Features = reinterpret_cast<
          VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR *>(Base);
      Features->computeDerivativeGroupQuads = VK_TRUE;
      Features->computeDerivativeGroupLinear = VK_TRUE;
      break;
    }
    // (roadmap J4) Builds, copies, queries and host commands
    // (AccelerationStructure.cpp). Capture/replay is not implemented.
    // Update-after-bind is mandatory with the extension and already holds:
    // an AS descriptor is just an address in the set, which
    // `buildBoundResources` reads at execution time like every other
    // update-after-bind descriptor (see `DescriptorSet`).
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceAccelerationStructureFeaturesKHR *>(
              Base);
      Features->accelerationStructure = VK_TRUE;
      Features->accelerationStructureCaptureReplay = VK_FALSE;
      Features->accelerationStructureIndirectBuild = VK_TRUE;
      Features->accelerationStructureHostCommands = VK_TRUE;
      Features->descriptorBindingAccelerationStructureUpdateAfterBind = VK_TRUE;
      break;
    }
    // (roadmap J5) Inline ray queries.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceRayQueryFeaturesKHR *>(Base);
      Features->rayQuery = VK_TRUE;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_POSITION_FETCH_FEATURES_KHR: {
      auto *Features = reinterpret_cast<
          VkPhysicalDeviceRayTracingPositionFetchFeaturesKHR *>(Base);
      Features->rayTracingPositionFetch = VK_TRUE;
      break;
    }
    // (roadmap J6/J7) Ray tracing pipelines. Capture/replay is left false:
    // handles name groups by a per-device id, not a stable replayable value.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceRayTracingPipelineFeaturesKHR *>(
              Base);
      Features->rayTracingPipeline = VK_TRUE;
      Features->rayTracingPipelineShaderGroupHandleCaptureReplay = VK_FALSE;
      Features->rayTracingPipelineShaderGroupHandleCaptureReplayMixed =
          VK_FALSE;
      Features->rayTracingPipelineTraceRaysIndirect = VK_TRUE;
      Features->rayTraversalPrimitiveCulling = VK_TRUE;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_MAINTENANCE_1_FEATURES_KHR: {
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceRayTracingMaintenance1FeaturesKHR *>(
              Base);
      Features->rayTracingMaintenance1 = VK_TRUE;
      Features->rayTracingPipelineTraceRaysIndirect2 = VK_TRUE;
      break;
    }
    // (roadmap SM-D4) Cooperative matrices: see "Cooperative matrices" in
    // FeMeVulkanDesign.md. Robust buffer access for cooperative matrix
    // loads/stores is not claimed.
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR: {
      if (!isCooperativeMatrixExposed())
        break;
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceCooperativeMatrixFeaturesKHR *>(
              Base);
      Features->cooperativeMatrix = VK_TRUE;
      Features->cooperativeMatrixRobustBufferAccess = VK_FALSE;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_BFLOAT16_FEATURES_KHR: {
      if (!isCooperativeMatrixExposed())
        break;
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceShaderBfloat16FeaturesKHR *>(Base);
      Features->shaderBFloat16Type = VK_TRUE;
      Features->shaderBFloat16DotProduct = VK_TRUE;
      Features->shaderBFloat16CooperativeMatrix = VK_TRUE;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT: {
      if (!isCooperativeMatrixExposed())
        break;
      auto *Features =
          reinterpret_cast<VkPhysicalDeviceShaderFloat8FeaturesEXT *>(Base);
      Features->shaderFloat8 = VK_TRUE;
      Features->shaderFloat8CooperativeMatrix = VK_TRUE;
      break;
    }
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_MAINTENANCE_1_FEATURES_EXT: {
      if (!isCooperativeMatrixExposed())
        break;
      auto *Features = reinterpret_cast<
          VkPhysicalDeviceCooperativeMatrixMaintenance1FeaturesEXT *>(Base);
      Features->cooperativeMatrixProperties2 = VK_TRUE;
      Features->cooperativeMatrixReductions = VK_TRUE;
      Features->cooperativeMatrixConversions = VK_TRUE;
      Features->cooperativeMatrixPerElementOperations = VK_TRUE;
      Features->cooperativeMatrixGetCoordinate = VK_TRUE;
      break;
    }
    default:
      break;
    }
  }
}

/// Returns true if any `VkBool32` field in `[HeaderBytes, TotalBytes)` of
/// `Requested` is `VK_TRUE` while the same field in `Supported` is
/// `VK_FALSE` (roadmap H139, found by this session's VK-GL-CTS
/// `dEQP-VK.api.device_init.create_device_unsupported_features.*` spot
/// check: `vkCreateDevice` never validated a requested feature against
/// what this ICD actually supports, so forcibly enabling an unsupported
/// feature bit silently succeeded instead of failing with
/// `VK_ERROR_FEATURE_NOT_PRESENT` per spec). Every
/// `VkPhysicalDeviceXFeatures` structure this ICD recognizes is, per the
/// Vulkan spec's own naming convention, always laid out as either a bare
/// sequence of `VkBool32` fields (the plain `VkPhysicalDeviceFeatures`
/// structure, which has no `sType`/`pNext` of its own -- `HeaderBytes ==
/// 0`) or that same sequence following an `sType`/`pNext` header matching
/// `VkBaseOutStructure` (`HeaderBytes == sizeof(VkBaseOutStructure)`).
bool hasUnsupportedEnabledFeature(const void *Requested, const void *Supported,
                                  size_t HeaderBytes, size_t TotalBytes) {
  auto *ReqBits = reinterpret_cast<const VkBool32 *>(
      static_cast<const char *>(Requested) + HeaderBytes);
  auto *SupBits = reinterpret_cast<const VkBool32 *>(
      static_cast<const char *>(Supported) + HeaderBytes);
  size_t NumBits = (TotalBytes - HeaderBytes) / sizeof(VkBool32);
  for (size_t I = 0; I != NumBits; ++I)
    if (ReqBits[I] && !SupBits[I])
      return true;
  return false;
}

/// Returns true if `pCreateInfo` enables any feature bit this ICD does not
/// actually support -- either through the legacy `pEnabledFeatures`
/// pointer, a chained `VkPhysicalDeviceFeatures2`'s own `features` member,
/// or one of the extension/1.{1,2,3,4}-promoted feature structures this
/// session's VK-GL-CTS spot check found unvalidated (roadmap H139).
///
/// **Deliberately scoped to only these structures, not every one
/// `fillFeatures2Chain` recognizes**: every other recognized structure's
/// fields are either all `VK_TRUE` (nothing to validate: this ICD reports
/// full support already) or gated behind an extension name this ICD does
/// not advertise at all (already rejected earlier in `vkCreateDevice`'s
/// own extension-name loop) -- confirmed by this session's full
/// `dEQP-VK.api.device_init.create_device_unsupported_features.*` sweep,
/// where exactly these 8 sub-cases (of ~200) failed. Extending this list
/// is safe and mechanical if a future structure gains a real `VK_FALSE`
/// field that is also reachable without an unsupported extension name.
bool hasUnsupportedEnabledFeature(const PhysicalDeviceInfo &Info,
                                  const VkDeviceCreateInfo *pCreateInfo) {
  if (pCreateInfo->pEnabledFeatures &&
      hasUnsupportedEnabledFeature(pCreateInfo->pEnabledFeatures,
                                   &Info.Features, 0,
                                   sizeof(VkPhysicalDeviceFeatures)))
    return true;

  for (auto *Base = static_cast<const VkBaseInStructure *>(pCreateInfo->pNext);
       Base; Base = Base->pNext) {
    switch (Base->sType) {
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2: {
      auto *F2 = reinterpret_cast<const VkPhysicalDeviceFeatures2 *>(Base);
      if (hasUnsupportedEnabledFeature(&F2->features, &Info.Features, 0,
                                       sizeof(VkPhysicalDeviceFeatures)))
        return true;
      break;
    }
#define FEME_VALIDATE_FEATURE_STRUCT(Type, StructureTypeEnum)                  \
  case StructureTypeEnum: {                                                    \
    Type Supported{};                                                          \
    Supported.sType = StructureTypeEnum;                                       \
    fillFeatures2Chain(&Supported);                                            \
    if (hasUnsupportedEnabledFeature(                                          \
            Base, &Supported, sizeof(VkBaseOutStructure), sizeof(Supported)))  \
      return true;                                                             \
    break;                                                                     \
  }
      FEME_VALIDATE_FEATURE_STRUCT(
          VkPhysicalDeviceVulkan11Features,
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES)
      FEME_VALIDATE_FEATURE_STRUCT(
          VkPhysicalDeviceVulkan12Features,
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES)
      FEME_VALIDATE_FEATURE_STRUCT(
          VkPhysicalDeviceVulkan13Features,
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES)
      FEME_VALIDATE_FEATURE_STRUCT(
          VkPhysicalDeviceVulkan14Features,
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES)
      FEME_VALIDATE_FEATURE_STRUCT(
          VkPhysicalDeviceMeshShaderFeaturesEXT,
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT)
      FEME_VALIDATE_FEATURE_STRUCT(
          VkPhysicalDevicePrimitivesGeneratedQueryFeaturesEXT,
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIMITIVES_GENERATED_QUERY_FEATURES_EXT)
      FEME_VALIDATE_FEATURE_STRUCT(
          VkPhysicalDeviceTransformFeedbackFeaturesEXT,
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT)
      FEME_VALIDATE_FEATURE_STRUCT(
          VkPhysicalDeviceAccelerationStructureFeaturesKHR,
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR)
      FEME_VALIDATE_FEATURE_STRUCT(
          VkPhysicalDeviceRayQueryFeaturesKHR,
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR)
      FEME_VALIDATE_FEATURE_STRUCT(
          VkPhysicalDeviceRayTracingPositionFetchFeaturesKHR,
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_POSITION_FETCH_FEATURES_KHR)
      FEME_VALIDATE_FEATURE_STRUCT(
          VkPhysicalDeviceRayTracingPipelineFeaturesKHR,
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR)
      FEME_VALIDATE_FEATURE_STRUCT(
          VkPhysicalDeviceRayTracingMaintenance1FeaturesKHR,
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_MAINTENANCE_1_FEATURES_KHR)
      FEME_VALIDATE_FEATURE_STRUCT(
          VkPhysicalDeviceCooperativeMatrixFeaturesKHR,
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR)
      FEME_VALIDATE_FEATURE_STRUCT(
          VkPhysicalDeviceShaderBfloat16FeaturesKHR,
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_BFLOAT16_FEATURES_KHR)
      FEME_VALIDATE_FEATURE_STRUCT(
          VkPhysicalDeviceShaderFloat8FeaturesEXT,
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT)
      FEME_VALIDATE_FEATURE_STRUCT(
          VkPhysicalDeviceCooperativeMatrixMaintenance1FeaturesEXT,
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_MAINTENANCE_1_FEATURES_EXT)
#undef FEME_VALIDATE_FEATURE_STRUCT
          default : break;
    }
  }
  return false;
}

/// Fills a queue family's `VkQueueFamilyGlobalPriorityProperties` chain
/// entry (roadmap F1, `VK_KHR_global_priority`/`globalPriorityQuery`): this
/// ICD has one worker pool with no real OS-level scheduling priority (see
/// "Queue families" in FeMeVulkanDesign.md), so every priority level the
/// spec defines is reported as supported for every queue family, the same
/// "single logical queue, narrowed by capability flags only" precedent
/// roadmap C7 set for `queueFlags` itself -- there is no real per-priority
/// distinction for this executor to narrow. An application must not chain
/// a struct for a feature it didn't enable, so any unrecognized `sType` is
/// left untouched, matching `fillProperties2Chain`/`fillFeatures2Chain`
/// above.
void fillQueueFamilyGlobalPriorityProperties(void *pNext) {
  for (auto *Base = static_cast<VkBaseOutStructure *>(pNext); Base;
       Base = Base->pNext) {
    if (Base->sType !=
        VK_STRUCTURE_TYPE_QUEUE_FAMILY_GLOBAL_PRIORITY_PROPERTIES)
      continue;
    auto *Priority =
        reinterpret_cast<VkQueueFamilyGlobalPriorityProperties *>(Base);
    Priority->priorityCount = 4;
    Priority->priorities[0] = VK_QUEUE_GLOBAL_PRIORITY_LOW;
    Priority->priorities[1] = VK_QUEUE_GLOBAL_PRIORITY_MEDIUM;
    Priority->priorities[2] = VK_QUEUE_GLOBAL_PRIORITY_HIGH;
    Priority->priorities[3] = VK_QUEUE_GLOBAL_PRIORITY_REALTIME;
  }
}

} // namespace

VKAPI_ATTR void VKAPI_CALL feme::vulkan::vkGetPhysicalDeviceFeatures2(
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceFeatures2 *pFeatures) {
  pFeatures->features =
      fromHandle<PhysicalDevice>(physicalDevice)->getInfo().Features;
  fillFeatures2Chain(pFeatures->pNext);
}

VKAPI_ATTR void VKAPI_CALL feme::vulkan::vkGetPhysicalDeviceMemoryProperties(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceMemoryProperties *pMemoryProperties) {
  *pMemoryProperties =
      fromHandle<PhysicalDevice>(physicalDevice)->getInfo().MemoryProperties;
}

VKAPI_ATTR void VKAPI_CALL feme::vulkan::vkGetPhysicalDeviceMemoryProperties2(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceMemoryProperties2 *pMemoryProperties) {
  pMemoryProperties->memoryProperties =
      fromHandle<PhysicalDevice>(physicalDevice)->getInfo().MemoryProperties;
}

VKAPI_ATTR void VKAPI_CALL
feme::vulkan::vkGetPhysicalDeviceQueueFamilyProperties(
    VkPhysicalDevice physicalDevice, uint32_t *pQueueFamilyPropertyCount,
    VkQueueFamilyProperties *pQueueFamilyProperties) {
  const PhysicalDeviceInfo &Info =
      fromHandle<PhysicalDevice>(physicalDevice)->getInfo();
  enumerate<VkQueueFamilyProperties>(
      PhysicalDeviceInfo::NumQueueFamilies, Info.QueueFamilies,
      pQueueFamilyPropertyCount, pQueueFamilyProperties);
}

VKAPI_ATTR void VKAPI_CALL
feme::vulkan::vkGetPhysicalDeviceQueueFamilyProperties2(
    VkPhysicalDevice physicalDevice, uint32_t *pQueueFamilyPropertyCount,
    VkQueueFamilyProperties2 *pQueueFamilyProperties) {
  const PhysicalDeviceInfo &Info =
      fromHandle<PhysicalDevice>(physicalDevice)->getInfo();
  constexpr uint32_t TrueCount = PhysicalDeviceInfo::NumQueueFamilies;
  if (!pQueueFamilyProperties) {
    *pQueueFamilyPropertyCount = TrueCount;
    return;
  }
  uint32_t ToCopy = *pQueueFamilyPropertyCount < TrueCount
                        ? *pQueueFamilyPropertyCount
                        : TrueCount;
  for (uint32_t I = 0; I < ToCopy; ++I) {
    pQueueFamilyProperties[I].queueFamilyProperties = Info.QueueFamilies[I];
    fillQueueFamilyGlobalPriorityProperties(pQueueFamilyProperties[I].pNext);
  }
  *pQueueFamilyPropertyCount = ToCopy;
}

VKAPI_ATTR void VKAPI_CALL feme::vulkan::vkGetPhysicalDeviceFormatProperties(
    VkPhysicalDevice, VkFormat format, VkFormatProperties *pFormatProperties) {
  // Roadmap E24: this used to unconditionally report an all-zero
  // `VkFormatProperties` for every format ("no image is supported yet"),
  // stale since V5 added real image support. `formatFeatureFlags`
  // (Format.h) now reports the real, already-implemented feature set for
  // any format `mapVkFormat` recognizes; an unrecognized format still gets
  // the honest all-zero result. `VK_IMAGE_TILING_LINEAR`/`_OPTIMAL` are not
  // distinguished anywhere in this ICD (see Image.h's file comment), so
  // both tiling fields are identical.
  std::optional<feme::cpu::ResourceFormat> Format = mapVkFormat(format);
  VkFormatFeatureFlags ImageFeatures =
      Format ? formatFeatureFlags(*Format) : VkFormatFeatureFlags(0);
  pFormatProperties->linearTilingFeatures = ImageFeatures;
  pFormatProperties->optimalTilingFeatures = ImageFeatures;
  // (Roadmap H8d) `isTexelBufferFormatSupported` (Format.h) gates
  // `vkCreateBufferView` (Descriptor.h's file comment) and the read-only
  // `UNIFORM_TEXEL_BUFFER_BIT`; the narrower
  // `isStorageTexelBufferFormatSupported` gates `STORAGE_TEXEL_BUFFER_BIT`
  // specifically, since a real device's mandatory format table does not
  // require every uniform-texel-buffer-capable format to also support a
  // read+write (storage) texel buffer view (e.g. `B8G8R8A8_UNORM`, whose
  // CPU runtime pack/write side is not implemented at all -- see
  // `isStorageTexelBufferFormatSupported`'s own doc comment).
  pFormatProperties->bufferFeatures =
      (Format && isTexelBufferFormatSupported(*Format)
           ? VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT
           : VkFormatFeatureFlags(0)) |
      (Format && isStorageTexelBufferFormatSupported(*Format)
           ? VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT
           : VkFormatFeatureFlags(0)) |
      // (Roadmap H8w) `isStorageTexelBufferAtomicFormatSupported`
      // (Format.h) gates `STORAGE_TEXEL_BUFFER_ATOMIC_BIT` specifically,
      // the texel-buffer counterpart of `formatFeatureFlags`'s own
      // `STORAGE_IMAGE_ATOMIC_BIT` scope (roadmap H8v) -- a real
      // `SPIRVResourceLowering.cpp` atomic lowering for a
      // `HandleKind::TexelStorage` handle now backs it, verified end to
      // end by `dEQP-VK.texel_buffer.atomic_operations.*`.
      (Format && isStorageTexelBufferAtomicFormatSupported(*Format)
           ? VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_ATOMIC_BIT
           : VkFormatFeatureFlags(0));
  // (Roadmap H8) `isVertexBufferFormatSupported` (Format.h) gates
  // `vkCreateGraphicsPipelines`'s own vertex-attribute-format validation
  // (`GraphicsPipeline.cpp`'s `isSupportedVertexAttributeFormat`, which now
  // just forwards to it): the same format set is genuinely fetchable as a
  // vertex attribute, so advertise the bit here too rather than leaving
  // every one of these formats' `bufferFeatures` silently short of it.
  if (Format && isVertexBufferFormatSupported(*Format))
    pFormatProperties->bufferFeatures |= VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT;
  // (roadmap J4) Exactly the vertex formats the shared acceleration-
  // structure builder decodes (AccelerationStructure.cpp).
  if (isAccelerationStructureVertexFormat(format))
    pFormatProperties->bufferFeatures |=
        VK_FORMAT_FEATURE_ACCELERATION_STRUCTURE_VERTEX_BUFFER_BIT_KHR;
}

VKAPI_ATTR void VKAPI_CALL feme::vulkan::vkGetPhysicalDeviceFormatProperties2(
    VkPhysicalDevice physicalDevice, VkFormat format,
    VkFormatProperties2 *pFormatProperties) {
  feme::vulkan::vkGetPhysicalDeviceFormatProperties(
      physicalDevice, format, &pFormatProperties->formatProperties);
  // (Roadmap E25) `VkFormatProperties3` (core since Vulkan 1.3, which this
  // ICD's advertised `apiVersion` implies is always available via a
  // chained `pNext` struct, whether or not `VK_KHR_format_feature_flags2`
  // is separately listed as an advertised extension name) used to be left
  // entirely untouched here -- any caller that chained one (as
  // `dEQP-VK.api.info.unsupported_image_usage.*`'s own `Context::
  // getFormatProperties` helper does once it sees a >=1.3 device) read
  // back whatever it had zero-initialized the struct to, not this ICD's
  // real answer, silently discarding every bit `formatFeatureFlags`
  // reports. Filling it (with the same 32-bit `VkFormatFeatureFlags`
  // result widened to `VkFormatFeatureFlags2`, since every bit this ICD
  // sets today has an identical numeric value in both) fixes that for any
  // caller of this entry point, not just the format-broadening this row
  // otherwise does.
  // (roadmap F11) `VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT` has no
  // 32-bit `VkFormatFeatureFlags` equivalent at all (added to
  // `VkFormatFeatureFlagBits2` only, after the 32-bit enum had already
  // closed), so it can never be set by the widen-from-32-bit path just
  // above -- it is set here, directly, instead.
  // `vkCopyMemoryToImage`/`vkCopyImageToMemory`/`vkCopyImageToImage`
  // (HostImageCopy.cpp) reuse the identical format-agnostic byte copy
  // `vkCmdCopyBufferToImage`/`vkCmdCopyImage` already support for every
  // recognized format (`copyBufferImageRegion`/`runCopyImage`,
  // ImageOps.cpp), so this bit tracks `VK_FORMAT_FEATURE_TRANSFER_SRC_BIT`/
  // `_DST_BIT` above exactly: set together for any recognized format,
  // unset together for an unrecognized one.
  std::optional<feme::cpu::ResourceFormat> Format = mapVkFormat(format);
  VkFormatFeatureFlags2 HostImageTransfer =
      Format && !feme::cpu::isYcbcrFormat(*Format)
          ? VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT
          : VkFormatFeatureFlags2(0);
  // (Roadmap H19i) `shaderStorageImageReadWithoutFormat`/
  // `WriteWithoutFormat`: `SPIRVResourceLowering.cpp`'s storage-image
  // handle classification (`classifyStorageImage2DHandle`/
  // `hasOnlySupportedStorageImageUses`) never inspects a handle's
  // compile-time SPIR-V `Format` operand at all, so a storage image
  // declared with `Format == Unknown` (no `layout(format)` qualifier in
  // the shader) already lowers identically to a declared-format one --
  // the real, and only, gap is this advertisement. Like
  // `VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT` above, neither
  // `_STORAGE_READ_WITHOUT_FORMAT_BIT` nor `_STORAGE_WRITE_WITHOUT_FORMAT_
  // BIT` has a 32-bit `VkFormatFeatureFlags` equivalent, so they can't be
  // set by the widen-from-32-bit path either; computed here directly,
  // tracking whichever of `VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT` (images)
  // or `VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT` (texel buffers) that
  // same format already reports, since neither `checkSupport` (CTS's own
  // `vktImageLoadStoreTests.cpp`) nor this bit's own Vulkan spec
  // definition requires the format to be usable as a storage resource
  // *and* declare no format -- it must simply already be usable as one.
  VkFormatFeatureFlags2 StorageWithoutFormatImage =
      (Format &&
       (formatFeatureFlags(*Format) & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))
          ? (VK_FORMAT_FEATURE_2_STORAGE_READ_WITHOUT_FORMAT_BIT |
             VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT)
          : VkFormatFeatureFlags2(0);
  // (Roadmap H8d) Narrowed to `isStorageTexelBufferFormatSupported`: this
  // bit is specifically about *storage* (read+write) texel-buffer
  // capability, which `isTexelBufferFormatSupported` alone (the broader,
  // read-only-gating predicate `vkCreateBufferView` uses for view
  // creation) no longer implies for every format it covers.
  VkFormatFeatureFlags2 StorageWithoutFormatBuffer =
      (Format && isStorageTexelBufferFormatSupported(*Format))
          ? (VK_FORMAT_FEATURE_2_STORAGE_READ_WITHOUT_FORMAT_BIT |
             VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT)
          : VkFormatFeatureFlags2(0);
  // (Roadmap L299 continued) `VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_DEPTH_
  // COMPARISON_BIT`: CTS-confirmed genuine gap, found via
  // `dEQP-VK.api.format_features.format_feature_flags2.{d16_unorm,
  // d32_sfloat}` -- `vktTestCase.cpp`'s own `getRequiredFormatProperties`
  // mandates this bit for any depth format wherever that same tiling mode
  // already reports `SAMPLED_IMAGE_BIT` (a self-consistency rule, not a
  // hardware capability query: depth-comparison sampling is a sampler-side
  // concern layered on top of ordinary depth sampling, which this ICD's
  // `SPIRVResourceLowering.cpp`/`Executor.cpp` `OpImageSampleDrefImplicitLod`
  // handling already supports unconditionally for every depth format it
  // recognizes). Like `HOST_IMAGE_TRANSFER_BIT`/`STORAGE_{READ,WRITE}_
  // WITHOUT_FORMAT_BIT` above, this bit has no 32-bit `VkFormatFeatureFlags`
  // equivalent, so it can't be set by the widen-from-32-bit path either;
  // computed here directly, per tiling mode, from that same tiling mode's
  // own `SAMPLED_IMAGE_BIT`.
  bool IsDepthFormat =
      Format && (*Format == feme::cpu::ResourceFormat::D16_UNORM ||
                 *Format == feme::cpu::ResourceFormat::D32_FLOAT ||
                 *Format == feme::cpu::ResourceFormat::D24_UNORM_S8_UINT ||
                 *Format == feme::cpu::ResourceFormat::X8_D24_UNORM ||
                 *Format == feme::cpu::ResourceFormat::D32_FLOAT_S8X24_UINT);
  VkFormatFeatureFlags2 DepthComparisonLinear =
      (IsDepthFormat && (pFormatProperties->formatProperties.linearTilingFeatures &
                         VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
          ? VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_DEPTH_COMPARISON_BIT
          : VkFormatFeatureFlags2(0);
  VkFormatFeatureFlags2 DepthComparisonOptimal =
      (IsDepthFormat &&
       (pFormatProperties->formatProperties.optimalTilingFeatures &
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
          ? VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_DEPTH_COMPARISON_BIT
          : VkFormatFeatureFlags2(0);
  for (auto *Base = static_cast<VkBaseOutStructure *>(pFormatProperties->pNext);
       Base; Base = Base->pNext) {
    if (Base->sType != VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3)
      continue;
    auto *Props3 = reinterpret_cast<VkFormatProperties3 *>(Base);
    Props3->linearTilingFeatures =
        pFormatProperties->formatProperties.linearTilingFeatures |
        HostImageTransfer | StorageWithoutFormatImage | DepthComparisonLinear;
    Props3->optimalTilingFeatures =
        pFormatProperties->formatProperties.optimalTilingFeatures |
        HostImageTransfer | StorageWithoutFormatImage | DepthComparisonOptimal;
    Props3->bufferFeatures =
        pFormatProperties->formatProperties.bufferFeatures |
        StorageWithoutFormatBuffer;
  }
}

VKAPI_ATTR VkResult VKAPI_CALL
feme::vulkan::vkGetPhysicalDeviceImageFormatProperties(
    VkPhysicalDevice physicalDevice, VkFormat format, VkImageType type,
    VkImageTiling tiling, VkImageUsageFlags usage, VkImageCreateFlags flags,
    VkImageFormatProperties *pImageFormatProperties) {
  // Roadmap E24: this used to unconditionally return
  // `VK_ERROR_FORMAT_NOT_SUPPORTED` for every format/type/usage/flags
  // combination ("no image is supported yet"), stale since V5 added real
  // image support -- and the reason E22's own CTS run measured zero
  // headline movement despite `textureCompressionASTC_LDR` reading
  // `VK_TRUE`: `dEQP-VK.texture.*`'s own capability probe calls this
  // command before creating any image at all, of any format.
  const PhysicalDeviceInfo &Info =
      fromHandle<PhysicalDevice>(physicalDevice)->getInfo();
  // (Roadmap L233) The spec requires every field of `*pImageFormatProperties`
  // to be zero whenever this command returns `VK_ERROR_FORMAT_NOT_SUPPORTED`
  // -- zeroing unconditionally up front, before any of the below checks can
  // return that error, means every one of those early-return sites below
  // automatically satisfies it without each needing its own zeroing (the
  // eventual `VK_SUCCESS` path further down overwrites every field anyway,
  // so this is a no-op on that path). Previously left whatever the caller's
  // own buffer already held (`dEQP-VK.api.info.image_format_properties.*`'s
  // own "maxExtent.width != 0"/etc. checks on the
  // `VK_ERROR_FORMAT_NOT_SUPPORTED` path, most visibly for
  // `VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT`-flagged 2D `VK_IMAGE_TILING_LINEAR`
  // combinations, which this device does not support at all).
  *pImageFormatProperties = {};
  std::optional<feme::cpu::ResourceFormat> Format = mapVkFormat(format);
  if (!Format)
    return VK_ERROR_FORMAT_NOT_SUPPORTED;

  // A requested `usage` bit this format has no matching feature for is
  // unsupported outright -- matching real Vulkan's own
  // `VUID-vkGetPhysicalDeviceImageFormatProperties-usage-parameter`-adjacent
  // rule that an application must not use a format/usage combination this
  // query reported unsupported.
  //
  // Roadmap L244: skipped entirely when `VK_IMAGE_CREATE_EXTENDED_USAGE_BIT`
  // is set -- per spec, that flag defers usage validation to whichever
  // *view* format an image created this way is actually used through (a
  // view's own format need not equal, only be format-compatible-class
  // with, the image's own declared `format`), so the base `format`/`usage`
  // combination queried here need not itself support `usage` directly.
  // `dEQP-VK.image.extended_usage_bit_compatibility.*` queries exactly this:
  // an `imageFormat` whose own features do not support `usage` at all
  // (e.g. `VK_FORMAT_A2B10G10R10_SINT_PACK32`, no format-feature bits for
  // `COLOR_ATTACHMENT`/`INPUT_ATTACHMENT` on this device), but which shares
  // a format-compatible class with some other format that does (here,
  // `VK_FORMAT_R8G8B8A8_UNORM`) -- expecting `VK_SUCCESS` once
  // `VK_IMAGE_CREATE_EXTENDED_USAGE_BIT` is set, exactly like `vkCreateImage`
  // itself already defers to a per-view usage check no code path in this
  // ICD performs at all (see `isValidImageShape`'s own comment on why
  // accepting this flag needed no further behavioral change elsewhere).
  VkFormatFeatureFlags Features = formatFeatureFlags(*Format);
  if (!(flags & VK_IMAGE_CREATE_EXTENDED_USAGE_BIT)) {
    if ((usage & VK_IMAGE_USAGE_SAMPLED_BIT) &&
        !(Features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
      return VK_ERROR_FORMAT_NOT_SUPPORTED;
    if ((usage & VK_IMAGE_USAGE_STORAGE_BIT) &&
        !(Features & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))
      return VK_ERROR_FORMAT_NOT_SUPPORTED;
    if ((usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) &&
        !(Features & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT))
      return VK_ERROR_FORMAT_NOT_SUPPORTED;
    if ((usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) &&
        !(Features & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT))
      return VK_ERROR_FORMAT_NOT_SUPPORTED;
    if ((usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) &&
        !(Features & VK_FORMAT_FEATURE_TRANSFER_SRC_BIT))
      return VK_ERROR_FORMAT_NOT_SUPPORTED;
    if ((usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) &&
        !(Features & VK_FORMAT_FEATURE_TRANSFER_DST_BIT))
      return VK_ERROR_FORMAT_NOT_SUPPORTED;
    // An input attachment reuses the same read-only image-view + layout
    // record as a sampled color or depth/stencil attachment (see "V5:
    // Images and sampling"'s status note), so it needs one of those two
    // feature bits, not a dedicated one of its own.
    if ((usage & VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT) &&
        !(Features & (VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
                      VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)))
      return VK_ERROR_FORMAT_NOT_SUPPORTED;
  }

  // The shape (flags/type/usage) validated here is otherwise the exact
  // same check `vkCreateImage` itself applies (`isValidImageShape`,
  // Image.h) to a maximal single-mip, single-layer, single-sample image of
  // this shape -- an unsupported shape (an unadvertised `flags` bit, or a
  // `usage` this device's sample-count limits reject at 1 sample, which
  // never happens) is reported as unsupported rather than silently
  // ignored.
  VkImageCreateInfo ShapeProbe{};
  ShapeProbe.imageType = type;
  ShapeProbe.flags = flags;
  ShapeProbe.usage = usage;
  ShapeProbe.samples = VK_SAMPLE_COUNT_1_BIT;
  ShapeProbe.mipLevels = 1;
  ShapeProbe.arrayLayers = 1;
  if (!isValidImageShape(ShapeProbe, Info, Format))
    return VK_ERROR_FORMAT_NOT_SUPPORTED;

  const VkPhysicalDeviceLimits &Limits = Info.Properties.limits;
  // (Roadmap L233) `MaxWidth` is every type's own widest axis; `MaxHeight`/
  // `MaxDepth` default to 1 and are only widened for the types whose shape
  // actually has a second/third axis at all -- a 1D image's own `height`
  // and `depth` are *always* 1 (`VUID-VkImageCreateInfo-imageType-00956`),
  // never `maxImageDimension1D`, which the previous
  // `{MaxExtentXY, MaxExtentXY, MaxDepth}` triple below incorrectly
  // reported for every 1D format/tiling combination
  // (`dEQP-VK.api.info.image_format_properties.1d.*`'s own "Invalid
  // dimensions for 1D image" check, which every 1D case failed, not just
  // the linear-tiling subset a random sample happened to draw).
  uint32_t MaxWidth;
  uint32_t MaxHeight = 1;
  uint32_t MaxDepth = 1;
  switch (type) {
  case VK_IMAGE_TYPE_1D:
    MaxWidth = Limits.maxImageDimension1D;
    break;
  case VK_IMAGE_TYPE_2D:
    MaxWidth = MaxHeight = (flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT)
                               ? Limits.maxImageDimensionCube
                               : Limits.maxImageDimension2D;
    break;
  case VK_IMAGE_TYPE_3D:
    MaxWidth = MaxHeight = MaxDepth = Limits.maxImageDimension3D;
    break;
  default:
    llvm_unreachable("unhandled VkImageType");
  }

  VkImageCreateInfo MaxProbe = ShapeProbe;
  MaxProbe.extent = {MaxWidth, MaxHeight, MaxDepth};
  MaxProbe.mipLevels =
      llvm::Log2_32(std::max({MaxWidth, MaxHeight, MaxDepth})) + 1;
  MaxProbe.arrayLayers =
      type == VK_IMAGE_TYPE_3D ? 1 : Limits.maxImageArrayLayers;
  VkSampleCountFlags SampleCounts = supportedSampleCounts(Info, usage, Format);
  if (feme::cpu::isYcbcrFormat(*Format)) {
    MaxProbe.mipLevels = 1;
    MaxProbe.arrayLayers = 1;
    SampleCounts = VK_SAMPLE_COUNT_1_BIT;
  }
  // A multisample image is only ever a single-mip, non-cube-compatible,
  // *optimally*-tiled 2D one (`isValidImageShape`'s own
  // `VUID-VkImageCreateInfo-samples-02257`/`-flags-02259` checks above,
  // plus `VUID-VkImageCreateInfo-tiling-04121`, which additionally
  // disallows `VK_IMAGE_TILING_LINEAR` on a multisample image outright) --
  // every other type/tiling/flags combination must report exactly
  // `VK_SAMPLE_COUNT_1_BIT` here regardless of what `supportedSampleCounts`
  // above would otherwise allow for this format/usage alone
  // (`dEQP-VK.api.info.image_format_properties.2d.linear.*`'s own
  // "sampleCounts != VK_SAMPLE_COUNT_1_BIT" check, which every 2D *linear*
  // case failed since only `type != VK_IMAGE_TYPE_2D` was ever excluded,
  // never `tiling == VK_IMAGE_TILING_LINEAR` or a cube-compatible 2D
  // image).
  if (type != VK_IMAGE_TYPE_2D || tiling != VK_IMAGE_TILING_OPTIMAL ||
      (flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT))
    SampleCounts = VK_SAMPLE_COUNT_1_BIT;

  pImageFormatProperties->maxExtent = MaxProbe.extent;
  pImageFormatProperties->maxMipLevels = MaxProbe.mipLevels;
  pImageFormatProperties->maxArrayLayers = MaxProbe.arrayLayers;
  pImageFormatProperties->sampleCounts = SampleCounts;
  // The Vulkan spec requires `maxResourceSize` to "be at least 2^31" for
  // *every* supported format/type/tiling/usage/flags combination,
  // independent of whatever a real maximal-shape image of this format
  // would actually occupy -- a `VK_IMAGE_TYPE_3D` image is capped at
  // `maxImageDimension3D` (256 on this device) on every axis with no
  // array layers to multiply by (3D images cannot be arrayed,
  // `VUID-VkImageCreateInfo-imageType-00961`), so even the widest 3D
  // format this device maps (16 bytes/texel) never reaches 2^31 bytes by
  // real dimensions alone (`dEQP-VK.api.info.image_format_properties.3d.
  // linear.d16_unorm`'s own "maxResourceSize smaller than minimum required
  // size" check) -- `computeImageCreateInfoSize`'s real, dimension-based
  // answer is still reported whenever it is *larger* than this floor (2D
  // images with the full `maxImageArrayLayers` multiplier routinely are).
  pImageFormatProperties->maxResourceSize = std::max<VkDeviceSize>(
      computeImageCreateInfoSize(MaxProbe, *Format), VkDeviceSize(1) << 31);
  return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
feme::vulkan::vkGetPhysicalDeviceImageFormatProperties2(
    VkPhysicalDevice physicalDevice,
    const VkPhysicalDeviceImageFormatInfo2 *pInfo,
    VkImageFormatProperties2 *pProperties) {
  VkResult Result = feme::vulkan::vkGetPhysicalDeviceImageFormatProperties(
      physicalDevice, pInfo->format, pInfo->type, pInfo->tiling, pInfo->usage,
      pInfo->flags, &pProperties->imageFormatProperties);
  for (auto *Base = static_cast<const VkBaseInStructure *>(pInfo->pNext); Base;
       Base = Base->pNext)
    if (Base->sType ==
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO &&
        reinterpret_cast<const VkPhysicalDeviceExternalImageFormatInfo *>(Base)
            ->handleType) {
      pProperties->imageFormatProperties = {};
      Result = VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
  for (auto *Base = static_cast<VkBaseOutStructure *>(pProperties->pNext); Base;
       Base = Base->pNext) {
    switch (Base->sType) {
    case VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES:
      reinterpret_cast<VkExternalImageFormatProperties *>(Base)
          ->externalMemoryProperties = {};
      break;
    case VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_IMAGE_FORMAT_PROPERTIES:
      reinterpret_cast<VkSamplerYcbcrConversionImageFormatProperties *>(Base)
          ->combinedImageSamplerDescriptorCount = Result == VK_SUCCESS ? 1 : 0;
      break;
    case VK_STRUCTURE_TYPE_HOST_IMAGE_COPY_DEVICE_PERFORMANCE_QUERY: {
      auto *Performance =
          reinterpret_cast<VkHostImageCopyDevicePerformanceQuery *>(Base);
      Performance->optimalDeviceAccess = Result == VK_SUCCESS;
      Performance->identicalMemoryLayout = Result == VK_SUCCESS;
      break;
    }
    default:
      break;
    }
  }
  return Result;
}

VKAPI_ATTR void VKAPI_CALL
feme::vulkan::vkGetPhysicalDeviceSparseImageFormatProperties(
    VkPhysicalDevice, VkFormat, VkImageType, VkSampleCountFlagBits,
    VkImageUsageFlags, VkImageTiling, uint32_t *pPropertyCount,
    VkSparseImageFormatProperties *) {
  // No sparse residency is supported (see "Initial Non-Goals"); no format
  // combination reports any sparse property.
  *pPropertyCount = 0;
}

VKAPI_ATTR VkResult VKAPI_CALL
feme::vulkan::vkEnumerateDeviceExtensionProperties(
    VkPhysicalDevice, const char *pLayerName, uint32_t *pPropertyCount,
    VkExtensionProperties *pProperties) {
  if (pLayerName)
    return VK_ERROR_LAYER_NOT_PRESENT;
  llvm::ArrayRef<VkExtensionProperties> Extensions =
      getSupportedDeviceExtensions();
  return enumerate<VkExtensionProperties>(
      static_cast<uint32_t>(Extensions.size()), Extensions.data(),
      pPropertyCount, pProperties);
}

VKAPI_ATTR VkResult VKAPI_CALL feme::vulkan::vkEnumerateDeviceLayerProperties(
    VkPhysicalDevice, uint32_t *pPropertyCount,
    VkLayerProperties *pProperties) {
  return enumerate<VkLayerProperties>(0, nullptr, pPropertyCount, pProperties);
}

// (roadmap SM-D4) `VK_KHR_cooperative_matrix`: see "Cooperative matrices" in
// FeMeVulkanDesign.md for why each reported combination is 16x16x16.
VKAPI_ATTR VkResult VKAPI_CALL
feme::vulkan::vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR(
    VkPhysicalDevice, uint32_t *pPropertyCount,
    VkCooperativeMatrixPropertiesKHR *pProperties) {
  llvm::ArrayRef<VkCooperativeMatrixPropertiesKHR> Properties;
  if (isCooperativeMatrixExposed())
    Properties = getCooperativeMatrixProperties();
  uint32_t Count = static_cast<uint32_t>(Properties.size());
  if (!pProperties) {
    *pPropertyCount = Count;
    return VK_SUCCESS;
  }
  uint32_t Written = std::min(*pPropertyCount, Count);
  for (uint32_t I = 0; I != Written; ++I) {
    // Preserve the caller's own `pNext` chain.
    void *Next = pProperties[I].pNext;
    pProperties[I] = Properties[I];
    pProperties[I].pNext = Next;
  }
  *pPropertyCount = Written;
  return Written < Count ? VK_INCOMPLETE : VK_SUCCESS;
}

// (roadmap SM-D4) `VK_EXT_cooperative_matrix_maintenance1`. Not in the SDK's
// vk.xml, so it's resolved by `getPhysicalDeviceProcAddr` (ProcAddr.cpp)
// rather than the generated entrypoint table.
VKAPI_ATTR VkResult VKAPI_CALL
feme::vulkan::vkGetPhysicalDeviceCooperativeMatrixProperties2EXT(
    VkPhysicalDevice,
    const VkPhysicalDeviceCooperativeMatrixInfo2EXT *pCooperativeMatrixInfo,
    uint32_t *pPropertyCount, VkCooperativeMatrixProperties2EXT *pProperties) {
  std::vector<VkCooperativeMatrixProperties2EXT> Properties;
  if (isCooperativeMatrixExposed())
    Properties = getCooperativeMatrixProperties2(*pCooperativeMatrixInfo);
  uint32_t Count = static_cast<uint32_t>(Properties.size());
  if (!pProperties) {
    *pPropertyCount = Count;
    return VK_SUCCESS;
  }
  uint32_t Written = std::min(*pPropertyCount, Count);
  for (uint32_t I = 0; I != Written; ++I) {
    void *Next = pProperties[I].pNext;
    pProperties[I] = Properties[I];
    pProperties[I].pNext = Next;
  }
  *pPropertyCount = Written;
  return Written < Count ? VK_INCOMPLETE : VK_SUCCESS;
}

// (roadmap E19) `VK_EXT_tooling_info`: this ICD is not itself a layer or
// debugging tool, and wraps no such tool internally (unlike e.g. a
// validation-layer-aware driver, which might report the validation layer
// here), so the truthful answer is the same "zero" `vkEnumerateDeviceLayer
// Properties` above already reports for its own, differently-shaped list.
VKAPI_ATTR VkResult VKAPI_CALL feme::vulkan::vkGetPhysicalDeviceToolProperties(
    VkPhysicalDevice, uint32_t *pToolCount,
    VkPhysicalDeviceToolProperties *pToolProperties) {
  return enumerate<VkPhysicalDeviceToolProperties>(0, nullptr, pToolCount,
                                                   pToolProperties);
}

VKAPI_ATTR VkResult VKAPI_CALL feme::vulkan::vkCreateDevice(
    VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkDevice *pDevice) {
  // Only an extension this driver actually implements may be enabled (see
  // `getSupportedDeviceExtensions`); anything else is refused rather than
  // silently accepted and then not honored.
  //
  // (roadmap F1) A `VkDeviceQueueGlobalPriorityCreateInfo` chained onto a
  // `pQueueCreateInfos` entry's `pNext` is deliberately never inspected
  // here: this ICD has one worker pool with no real OS-level scheduling
  // priority to raise or lower, and every priority the mandatory list
  // permits (`fillQueueFamilyGlobalPriorityProperties` in this file) is
  // reported as supported for every queue family, so there is nothing this
  // hint could honestly cause device creation to refuse. Treating it as a
  // no-op is therefore truthful, not merely convenient -- the same
  // "single logical queue, narrowed by capability flags only" precedent
  // roadmap C7 set for `queueFlags` itself.
  for (uint32_t I = 0; I != pCreateInfo->enabledExtensionCount; ++I) {
    bool Supported = false;
    for (const VkExtensionProperties &Extension :
         getSupportedDeviceExtensions())
      Supported |= std::strcmp(Extension.extensionName,
                               pCreateInfo->ppEnabledExtensionNames[I]) == 0;
    if (!Supported)
      return VK_ERROR_EXTENSION_NOT_PRESENT;
  }

  PhysicalDevice *Physical = fromHandle<PhysicalDevice>(physicalDevice);

  // (roadmap H139) Reject any request to enable a feature bit this ICD
  // does not actually support -- see `hasUnsupportedEnabledFeature`'s own
  // comment for why this check is scoped to exactly the structures this
  // session's VK-GL-CTS spot check found were not already validated.
  if (hasUnsupportedEnabledFeature(Physical->getInfo(), pCreateInfo))
    return VK_ERROR_FEATURE_NOT_PRESENT;

  Allocator Alloc(pAllocator);
  Device *Obj =
      Alloc.create<Device>(VK_SYSTEM_ALLOCATION_SCOPE_DEVICE, *Physical, Alloc);
  if (!Obj)
    return VK_ERROR_OUT_OF_HOST_MEMORY;

  // (Roadmap L236) Recorded only after the per-name support check above
  // already passed, so this set never contains a name this driver does
  // not genuinely implement; `vkGetDeviceProcAddr` consults it to gate an
  // extension-owned command on its one owning extension actually being
  // enabled here.
  for (uint32_t I = 0; I != pCreateInfo->enabledExtensionCount; ++I)
    Obj->enableExtension(pCreateInfo->ppEnabledExtensionNames[I]);

  for (uint32_t I = 0; I < pCreateInfo->queueCreateInfoCount; ++I) {
    const VkDeviceQueueCreateInfo &QueueInfo =
        pCreateInfo->pQueueCreateInfos[I];
    // Only `PhysicalDeviceInfo::NumQueueFamilies` families exist; the
    // loader/validation layers are expected to reject any other index
    // before this point, but this ICD checks for itself rather than
    // trusting the caller.
    if (QueueInfo.queueFamilyIndex >= PhysicalDeviceInfo::NumQueueFamilies ||
        !Obj->createQueues(QueueInfo.queueFamilyIndex, QueueInfo.queueCount)) {
      Alloc.destroy(Obj);
      return VK_ERROR_INITIALIZATION_FAILED;
    }
  }

  *pDevice = toHandle<VkDevice>(Obj);
  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL feme::vulkan::vkDestroyDevice(
    VkDevice device, const VkAllocationCallbacks *pAllocator) {
  (void)pAllocator;
  if (!device)
    return;
  Device *Obj = fromHandle<Device>(device);
  Allocator Alloc = Obj->getAllocator();
  Alloc.destroy(Obj);
}

VKAPI_ATTR void VKAPI_CALL
feme::vulkan::vkGetDeviceQueue(VkDevice device, uint32_t queueFamilyIndex,
                               uint32_t queueIndex, VkQueue *pQueue) {
  Queue *Q = fromHandle<Device>(device)->getQueue(queueFamilyIndex, queueIndex);
  *pQueue = toHandle<VkQueue>(Q);
}

VKAPI_ATTR void VKAPI_CALL feme::vulkan::vkGetDeviceQueue2(
    VkDevice device, const VkDeviceQueueInfo2 *pQueueInfo, VkQueue *pQueue) {
  // No protected-memory queue exists (see "Initial Non-Goals": protected
  // memory reports false), so any protected queue request finds nothing,
  // matching the spec's "return VK_NULL_HANDLE if no queue matches".
  if (pQueueInfo->flags != 0) {
    *pQueue = VK_NULL_HANDLE;
    return;
  }
  Queue *Q = fromHandle<Device>(device)->getQueue(pQueueInfo->queueFamilyIndex,
                                                  pQueueInfo->queueIndex);
  *pQueue = toHandle<VkQueue>(Q);
}

VKAPI_ATTR VkResult VKAPI_CALL feme::vulkan::vkDeviceWaitIdle(VkDevice device) {
  // (Roadmap L228(h)/(i)) Drains every queue's own `QueueExecutor`
  // (`Sync.h`/`Objects.h`) rather than assuming everything is already
  // idle -- a `VkQueue`'s own worker thread may still be running or
  // waiting on a submission's own task.
  Device *Dev = fromHandle<Device>(device);
  if (Dev->isLost())
    return VK_ERROR_DEVICE_LOST;
  if (!Dev->waitIdle())
    return VK_TIMEOUT;
  return Dev->isLost() ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
feme::vulkan::vkGetDeviceProcAddr(VkDevice device, const char *pName) {
  // (Roadmap L236) A null `device` (not expected from a real loader/app,
  // but this parameter was previously entirely unused, so nothing here may
  // assume non-null) falls back to the original, ungated lookup rather than
  // crashing.
  if (!device)
    return getDeviceProcAddr(pName);
  return getDeviceProcAddr(pName,
                           &fromHandle<Device>(device)->getEnabledExtensions());
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
feme::vulkan::vkGetInstanceProcAddr(VkInstance instance, const char *pName) {
  return getInstanceProcAddr(instance, pName);
}
