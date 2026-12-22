//===- PhysicalDeviceInfoTest.cpp - Truthful capability tests --*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#define VK_NO_PROTOTYPES
#include "PhysicalDeviceInfo.h"
#include "EntryPoints.h"

#include "feme/Graphics/Patch.h"
#include "feme/Graphics/Tessellator.h"

#include "gtest/gtest.h"

#include <cstddef>
#include <cstring>
#include <iterator>
#include <limits>
#include <utility>
#include <vector>

using namespace feme::vulkan;

namespace {

TEST(PhysicalDeviceInfo, ReportsHonestVersionAndIdentity) {
  PhysicalDeviceInfo Info = computePhysicalDeviceInfo();

  EXPECT_EQ(Info.Properties.apiVersion, VK_API_VERSION_1_4);

  // The Khronos "not yet assigned an official vendor ID" reserved value
  // (see "Device identity").
  EXPECT_EQ(Info.Properties.vendorID, 0x10000u);
  EXPECT_EQ(Info.DriverId, VK_DRIVER_ID_MAX_ENUM);

  // Zero `VkConformanceVersion` is the truthful value for a non-conformant
  // development ICD; the driver strings, however, must still be non-empty and
  // null-terminated once driver properties are queryable.
  EXPECT_EQ(Info.ConformanceVersion.major, 0u);
  EXPECT_EQ(Info.ConformanceVersion.minor, 0u);
  EXPECT_EQ(Info.ConformanceVersion.subminor, 0u);
  EXPECT_EQ(Info.ConformanceVersion.patch, 0u);
  EXPECT_STREQ(Info.DriverName, "FeMe Vulkan Driver");
  EXPECT_STREQ(Info.DriverInfo,
               "LLVM in-tree development ICD; no Khronos conformance claim");
  EXPECT_EQ(Info.Properties.deviceType, VK_PHYSICAL_DEVICE_TYPE_CPU);
}

TEST(PhysicalDeviceInfo, SubgroupSizeIsAPowerOfTwoInRange) {
  PhysicalDeviceInfo Info = computePhysicalDeviceInfo();
  EXPECT_GE(Info.SubgroupSize, 4u);
  EXPECT_LE(Info.SubgroupSize, 128u);
  EXPECT_EQ(Info.SubgroupSize & (Info.SubgroupSize - 1), 0u)
      << "subgroup size must be a power of two";
  // (roadmap L414(a)) Fragment now joins Compute: `FragmentWrapper.cpp`
  // lowers every barrier reaching a fragment shader to a plain `fence`
  // (no splitting needed, see that file's own comment), so the stage is
  // safe to advertise.
  EXPECT_EQ(Info.SubgroupSupportedStages,
            static_cast<VkShaderStageFlags>(VK_SHADER_STAGE_COMPUTE_BIT |
                                            VK_SHADER_STAGE_FRAGMENT_BIT));
  EXPECT_TRUE(Info.SubgroupSupportedOperations & VK_SUBGROUP_FEATURE_BASIC_BIT);
  // (roadmap L7t) `VOTE_BIT` is now safe to advertise (see
  // PhysicalDeviceInfo.cpp's own comment). (roadmap L85) `BALLOT_BIT` is
  // now also safe to advertise (`GroupNonUniformBallot`'s whole family is
  // implemented and CTS-verified). (roadmap L89f) `SHUFFLE_BIT` now joins
  // them, once L89b's compile-time blowup and L89d's vector-typed
  // `wave.readlane` gap were both fixed.
  EXPECT_TRUE(Info.SubgroupSupportedOperations & VK_SUBGROUP_FEATURE_VOTE_BIT);
  EXPECT_TRUE(Info.SubgroupSupportedOperations &
              VK_SUBGROUP_FEATURE_BALLOT_BIT);
  EXPECT_TRUE(Info.SubgroupSupportedOperations &
              VK_SUBGROUP_FEATURE_SHUFFLE_BIT);
  // (roadmap L90) `SHUFFLE_RELATIVE_BIT` -- a separate bit gating
  // `subgroupShuffleUp`/`Down` -- now joins them too, now that
  // `ShuffleUpConversionPattern`/`ShuffleDownConversionPattern` exist.
  EXPECT_TRUE(Info.SubgroupSupportedOperations &
              VK_SUBGROUP_FEATURE_SHUFFLE_RELATIVE_BIT);
  // (roadmap L412(c)) `ROTATE_BIT`/`ROTATE_CLUSTERED_BIT` must agree with
  // `shaderSubgroupRotate`/`shaderSubgroupRotateClustered` (both advertised
  // `VK_TRUE` since `OpGroupNonUniformRotateKHR` converts, roadmap F2) --
  // `dEQP-VK.api.info...shader_subgroup_rotate_property_consistency_khr`
  // enforces exactly this.
  EXPECT_TRUE(Info.SubgroupSupportedOperations &
              VK_SUBGROUP_FEATURE_ROTATE_BIT_KHR);
  EXPECT_TRUE(Info.SubgroupSupportedOperations &
              VK_SUBGROUP_FEATURE_ROTATE_CLUSTERED_BIT_KHR);
}

TEST(PhysicalDeviceInfo, UniversalQueueFamilyIsGraphicsComputeAndTransfer) {
  PhysicalDeviceInfo Info = computePhysicalDeviceInfo();
  const VkQueueFamilyProperties &Family = Info.QueueFamilies[0];
  EXPECT_TRUE(Family.queueFlags & VK_QUEUE_COMPUTE_BIT);
  EXPECT_TRUE(Family.queueFlags & VK_QUEUE_TRANSFER_BIT);
  // (V6) Graphics joins the one existing universal family rather than
  // adding a second one (see "Graphics queue family").
  EXPECT_TRUE(Family.queueFlags & VK_QUEUE_GRAPHICS_BIT);
  EXPECT_GE(Family.queueCount, 1u);
  // (roadmap L414a) Timestamp queries now sample a real monotonic clock
  // (`QueryPool::writeTimestamp`, see QueryPool.h's file comment), so this
  // graphics/compute-capable family reports a real, non-zero
  // `timestampValidBits` -- required for `timestampComputeAndGraphics`
  // (`PhysicalDeviceInfo.cpp`) to honestly be `VK_TRUE`.
  EXPECT_EQ(Family.timestampValidBits, 64u);
}

TEST(PhysicalDeviceInfo,
     DedicatedTransferQueueFamilyExcludesGraphicsAndCompute) {
  // Roadmap C7 ("Queue family capability combinations"): a second family
  // exists purely so a `TRANSFER`-only, `GRAPHICS`/`COMPUTE`-excluding
  // queue is coverable, which the universal family can never be by
  // definition.
  PhysicalDeviceInfo Info = computePhysicalDeviceInfo();
  ASSERT_EQ(PhysicalDeviceInfo::NumQueueFamilies, 3u);
  const VkQueueFamilyProperties &Family = Info.QueueFamilies[1];
  EXPECT_TRUE(Family.queueFlags & VK_QUEUE_TRANSFER_BIT);
  EXPECT_FALSE(Family.queueFlags & VK_QUEUE_GRAPHICS_BIT);
  EXPECT_FALSE(Family.queueFlags & VK_QUEUE_COMPUTE_BIT);
  EXPECT_GE(Family.queueCount, 1u);
}

TEST(PhysicalDeviceInfo, DedicatedComputeQueueFamilyExcludesGraphics) {
  // Roadmap C7: a third family covers the mandatory CTS combination that
  // needs `COMPUTE` while excluding `GRAPHICS` (e.g.
  // `dEQP-VK.api.buffer_marker.compute.*`).
  PhysicalDeviceInfo Info = computePhysicalDeviceInfo();
  ASSERT_EQ(PhysicalDeviceInfo::NumQueueFamilies, 3u);
  const VkQueueFamilyProperties &Family = Info.QueueFamilies[2];
  EXPECT_TRUE(Family.queueFlags & VK_QUEUE_COMPUTE_BIT);
  EXPECT_FALSE(Family.queueFlags & VK_QUEUE_GRAPHICS_BIT);
  EXPECT_GE(Family.queueCount, 1u);
}

TEST(PhysicalDeviceInfo, MemoryHeapReflectsRealHostMemory) {
  PhysicalDeviceInfo Info = computePhysicalDeviceInfo();
  ASSERT_GE(Info.MemoryProperties.memoryHeapCount, 1u);
  EXPECT_GT(Info.MemoryProperties.memoryHeaps[0].size, 0u);
  ASSERT_GE(Info.MemoryProperties.memoryTypeCount, 1u);
  VkMemoryPropertyFlags Flags =
      Info.MemoryProperties.memoryTypes[0].propertyFlags;
  EXPECT_TRUE(Flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
  EXPECT_TRUE(Flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
}

TEST(PhysicalDeviceInfo,
     OnlyRobustBufferAccessDualSrcBlendASTCLDRAndMultiViewportAreAdvertised) {
  // (V4/C4/E22/H3/H4b/H5e/H7a/H7b-a/H7c/H7d/H7e/H7f/H7g/H7i/H7o/H7p)
  // `robustBufferAccess`/`dualSrcBlend`/`textureCompressionASTC_LDR`/
  // `multiViewport`/`tessellationShader`/`geometryShader`/
  // `independentBlend`/`logicOp`/`occlusionQueryPrecise`/
  // `multiDrawIndirect`/`drawIndirectFirstInstance`/`imageCubeArray`/
  // `fillModeNonSolid`/`depthClamp`/`depthBiasClamp`/`depthBounds`/
  // `wideLines`/`largePoints`/`alphaToOne`/`sampleRateShading`/
  // `vertexPipelineStoresAndAtomics`/`fragmentStoresAndAtomics` are the
  // only core features this milestone can honestly claim (see
  // PhysicalDeviceInfo.cpp's comment); every other `VkBool32` stays
  // false, since nothing else has been implemented that could back one
  // yet. `sampleRateShading` flips to `VK_TRUE` as of roadmap H7p, once
  // both roadmap H7o pipeline-creation-time blockers (a `SIMDize.cpp`
  // divergent-load gap and a `RootConstantLowering.cpp`/
  // `SPIRVPushConstantLowering.cpp` metadata-copy bug) and H7p's own
  // functional gap (`Executor.cpp`'s per-sample pass loop not varying
  // `gl_FragCoord` per sample position) were all fixed.
  // `vertexPipelineStoresAndAtomics`/`fragmentStoresAndAtomics` flip to
  // `VK_TRUE` as of roadmap H7g: an investigation of the CPU lowering
  // pipeline found no stage-conditioned gate on a storage-buffer store
  // anywhere, confirmed by a real vertex/fragment-stage storage-buffer
  // write draw (`DrawTest.cpp`'s `VertexStageWritesStorageBuffer`/
  // `FragmentStageWritesStorageBuffer`). Roadmap H7h implemented a real
  // `gl_ClipDistance`/`gl_CullDistance` vertex-stage, static-index
  // consumer (`Executor.cpp`'s `clipTriangle`/`RasterizePrimitives`,
  // confirmed by `ExecutorTest.cpp`'s new
  // `ClipsATriangleAgainstAWrittenClipDistance`/
  // `CullsATriangleWhenCullDistanceIsNegativeForEveryVertex`) but left
  // `shaderClipDistance`/`shaderCullDistance` at `VK_FALSE`: a real CTS
  // re-run shows only 16 of this feature's ~330 mandatory cases passing
  // (the vertex-stage, static-index, non-fragment-shader-read subset);
  // dynamic indexing, fragment-shader read-back, and tessellation/
  // geometry-stage clip/cull-distance are all real, separate gaps (see
  // PhysicalDeviceInfo.cpp's own comment and roadmap H7w/H7x/H7y).
  // Roadmap H7i implemented a real screen-space-derivative-based
  // implicit-LOD computation plus a genuine bounded multi-tap anisotropic
  // filter for the plain `sampler2D` shape (`FeMeRuntimeCPU.c`'s
  // `femeRTPlanImplicitLod`), but left `samplerAnisotropy` at `VK_FALSE`:
  // real re-verification found every real `dEQP-VK.texture.filtering.2d.*`
  // graphics-pipeline case (anisotropy included) blocked by an unrelated,
  // pre-existing `SPIRVResourceLoweringPass` gap (roadmap H13d), so the
  // filter kernel was never actually reached by any real CTS case. H13d,
  // and the further sampling-correctness gaps its own closure exposed
  // (roadmap H14 through H18), are now all closed -- `dEQP-VK.texture.
  // filtering.2d.*` is fully clean, and a real re-run of `dEQP-VK.texture.
  // filtering_anisotropy.*` confirms the filter kernel is now genuinely
  // reached and passes, so `samplerAnisotropy` now flips to `VK_TRUE`
  // (see PhysicalDeviceInfo.cpp's own comment and "Roadmap H7i: measured
  // impact" in VulkanCTSReport.md for the full reproduction).
  PhysicalDeviceInfo Info = computePhysicalDeviceInfo();
  EXPECT_EQ(Info.Features.robustBufferAccess, VK_TRUE);
  EXPECT_EQ(Info.Features.fullDrawIndexUint32, VK_TRUE);
  EXPECT_EQ(Info.Features.shaderUniformBufferArrayDynamicIndexing, VK_TRUE);
  EXPECT_EQ(Info.Features.shaderSampledImageArrayDynamicIndexing, VK_TRUE);
  EXPECT_EQ(Info.Features.shaderStorageBufferArrayDynamicIndexing, VK_TRUE);
  EXPECT_EQ(Info.Features.shaderStorageImageArrayDynamicIndexing, VK_TRUE);
  EXPECT_EQ(Info.Features.shaderInt16, VK_TRUE);
  EXPECT_EQ(Info.Features.dualSrcBlend, VK_TRUE);
  EXPECT_EQ(Info.Features.textureCompressionASTC_LDR, VK_TRUE);
  // (Roadmap H8o) `textureCompressionBC`: flips to `VK_TRUE` alongside
  // `textureCompressionASTC_LDR` above once `ImageOps.cpp`'s blit-source
  // support and `feme::graphics::unpackColor`/`packClearColor` cover
  // every one of the 16 `VK_FORMAT_BC*` formats' own sampling-bridge
  // targets (see PhysicalDeviceInfo.cpp's own comment).
  EXPECT_EQ(Info.Features.textureCompressionBC, VK_TRUE);
  // (Roadmap H8j) `textureCompressionETC2`: flips to `VK_TRUE` alongside
  // `textureCompressionBC` above once `ETC2SamplingBridge.h`/
  // `CommandBuffer.cpp`/`ImageOps.cpp` wire `ETC2Decode.h`'s own decoder
  // into a real consumer for every one of the 10
  // `VK_FORMAT_ETC2_*`/`VK_FORMAT_EAC_*` formats (see
  // PhysicalDeviceInfo.cpp's own comment).
  EXPECT_EQ(Info.Features.textureCompressionETC2, VK_TRUE);
  EXPECT_EQ(Info.Features.multiViewport, VK_TRUE);
  EXPECT_EQ(Info.Features.tessellationShader, VK_TRUE);
  EXPECT_EQ(Info.Features.geometryShader, VK_TRUE);
  EXPECT_EQ(Info.Features.independentBlend, VK_TRUE);
  EXPECT_EQ(Info.Features.logicOp, VK_TRUE);
  EXPECT_EQ(Info.Features.occlusionQueryPrecise, VK_TRUE);
  // Roadmap H9: all 11 `VkQueryPipelineStatisticFlagBits` counters are now
  // honestly accumulated (see PhysicalDeviceInfo.cpp's own comment).
  EXPECT_EQ(Info.Features.pipelineStatisticsQuery, VK_TRUE);
  EXPECT_EQ(Info.Features.multiDrawIndirect, VK_TRUE);
  EXPECT_EQ(Info.Features.drawIndirectFirstInstance, VK_TRUE);
  EXPECT_EQ(Info.Features.imageCubeArray, VK_TRUE);
  EXPECT_EQ(Info.Features.fillModeNonSolid, VK_TRUE);
  EXPECT_EQ(Info.Features.depthClamp, VK_TRUE);
  EXPECT_EQ(Info.Features.depthBiasClamp, VK_TRUE);
  EXPECT_EQ(Info.Features.depthBounds, VK_TRUE);
  EXPECT_EQ(Info.Features.wideLines, VK_TRUE);
  EXPECT_EQ(Info.Features.largePoints, VK_TRUE);
  EXPECT_EQ(Info.Features.alphaToOne, VK_TRUE);
  EXPECT_EQ(Info.Features.sampleRateShading, VK_TRUE);
  EXPECT_EQ(Info.Features.vertexPipelineStoresAndAtomics, VK_TRUE);
  EXPECT_EQ(Info.Features.fragmentStoresAndAtomics, VK_TRUE);
  EXPECT_EQ(Info.Features.samplerAnisotropy, VK_TRUE);
  EXPECT_EQ(Info.Features.shaderStorageImageMultisample, VK_TRUE);
  // `shaderStorageImageExtendedFormats` list is now materially complete
  // (see PhysicalDeviceInfo.cpp's own comment for the full H19a-H19o
  // chain).
  EXPECT_EQ(Info.Features.shaderStorageImageExtendedFormats, VK_TRUE);
  // (Roadmap H19i) `SPIRVResourceLowering.cpp` never inspected a storage
  // image handle's compile-time SPIR-V `Format` operand, so a
  // `Format == Unknown` handle already lowered identically to a
  // declared-format one -- the only real gap was this advertisement plus
  // `EntryPoints.cpp`'s per-format `VK_FORMAT_FEATURE_2_STORAGE_
  // {READ,WRITE}_WITHOUT_FORMAT_BIT` computation.
  EXPECT_EQ(Info.Features.shaderStorageImageReadWithoutFormat, VK_TRUE);
  EXPECT_EQ(Info.Features.shaderStorageImageWriteWithoutFormat, VK_TRUE);
  // (Roadmap L66) a real, regression-free flip/measure/revert re-run
  // across all four `shaderResourceMinLod`-gated CTS groups (plus a full
  // `dEQP-VK.glsl.texture_functions.*` before/after diff) found every
  // previously-`NotSupported` case now either genuinely passes or fails
  // only for the same pre-existing, by-design integer-sampler exclusion
  // every other shape already has -- see PhysicalDeviceInfo.cpp's own
  // comment for the full measured breakdown.
  EXPECT_EQ(Info.Features.shaderResourceMinLod, VK_TRUE);
  // (Roadmap H7w/H7x) `Tessellator.cpp`'s triangle-domain tessellator no
  // longer synthesizes a spurious 7-triangle subdivision out of a fully
  // unsubdivided (`TessLevelInner/Outer == 1`) patch, which used to let
  // `gl_CullDistance`'s whole-primitive culling rule spuriously cull a
  // sliver along one real edge -- see PhysicalDeviceInfo.cpp's own
  // comment for the full measured breakdown (256/256 real
  // `dEQP-VK.clipping.user_defined.*` cases now passing).
  EXPECT_EQ(Info.Features.shaderClipDistance, VK_TRUE);
  EXPECT_EQ(Info.Features.shaderCullDistance, VK_TRUE);
  // (Roadmap L125(g)) `ImageGatherPattern`'s own MLIR-to-LLVM lowering
  // already forwards `OpImageGather`'s `Component` operand as a fully
  // generic runtime value, and `femeCpuImageGather2DV4F32`/
  // `Array2DV4F32`/`CubeV4F32` already handle any of the four channels
  // unconditionally -- see PhysicalDeviceInfo.cpp's own comment.
  EXPECT_EQ(Info.Features.shaderImageGatherExtended, VK_TRUE);

  VkPhysicalDeviceFeatures Cleared = Info.Features;
  Cleared.robustBufferAccess = VK_FALSE;
  Cleared.fullDrawIndexUint32 = VK_FALSE;
  Cleared.shaderUniformBufferArrayDynamicIndexing = VK_FALSE;
  Cleared.shaderSampledImageArrayDynamicIndexing = VK_FALSE;
  Cleared.shaderStorageBufferArrayDynamicIndexing = VK_FALSE;
  Cleared.shaderStorageImageArrayDynamicIndexing = VK_FALSE;
  Cleared.shaderInt16 = VK_FALSE;
  Cleared.dualSrcBlend = VK_FALSE;
  Cleared.textureCompressionASTC_LDR = VK_FALSE;
  Cleared.textureCompressionBC = VK_FALSE;
  Cleared.textureCompressionETC2 = VK_FALSE;
  Cleared.multiViewport = VK_FALSE;
  Cleared.tessellationShader = VK_FALSE;
  Cleared.geometryShader = VK_FALSE;
  Cleared.independentBlend = VK_FALSE;
  Cleared.logicOp = VK_FALSE;
  Cleared.occlusionQueryPrecise = VK_FALSE;
  Cleared.pipelineStatisticsQuery = VK_FALSE;
  Cleared.multiDrawIndirect = VK_FALSE;
  Cleared.drawIndirectFirstInstance = VK_FALSE;
  Cleared.imageCubeArray = VK_FALSE;
  Cleared.fillModeNonSolid = VK_FALSE;
  Cleared.depthClamp = VK_FALSE;
  Cleared.depthBiasClamp = VK_FALSE;
  Cleared.depthBounds = VK_FALSE;
  Cleared.wideLines = VK_FALSE;
  Cleared.largePoints = VK_FALSE;
  Cleared.alphaToOne = VK_FALSE;
  Cleared.sampleRateShading = VK_FALSE;
  Cleared.vertexPipelineStoresAndAtomics = VK_FALSE;
  Cleared.fragmentStoresAndAtomics = VK_FALSE;
  Cleared.samplerAnisotropy = VK_FALSE;
  Cleared.shaderStorageImageMultisample = VK_FALSE;
  Cleared.shaderStorageImageExtendedFormats = VK_FALSE;
  Cleared.shaderStorageImageReadWithoutFormat = VK_FALSE;
  Cleared.shaderStorageImageWriteWithoutFormat = VK_FALSE;
  Cleared.shaderResourceMinLod = VK_FALSE;
  Cleared.shaderClipDistance = VK_FALSE;
  Cleared.shaderCullDistance = VK_FALSE;
  Cleared.shaderImageGatherExtended = VK_FALSE;
  VkPhysicalDeviceFeatures Zero{};
  EXPECT_EQ(std::memcmp(&Cleared, &Zero, sizeof(Zero)), 0);
}

// Roadmap H7e: `lineWidthRange`/`pointSizeRange` must be raised beyond the
// degenerate `[1.0, 1.0]` floor alongside `wideLines`/`largePoints` -- a
// device advertising either feature but not a supported width/size beyond
// 1.0 pixel would make the feature bit meaningless (every real
// `dEQP-VK.rasterization.primitive_size.points.*`/wide-line case requests
// a size well beyond 1.0).
TEST(PhysicalDeviceInfo, LineWidthAndPointSizeRangesSupportWideLinesAndLargePoints) {
  PhysicalDeviceInfo Info = computePhysicalDeviceInfo();
  const VkPhysicalDeviceLimits &Limits = Info.Properties.limits;
  EXPECT_EQ(Limits.lineWidthRange[0], 1.0f);
  EXPECT_GT(Limits.lineWidthRange[1], 1.0f);
  EXPECT_EQ(Limits.pointSizeRange[0], 1.0f);
  EXPECT_GT(Limits.pointSizeRange[1], 1.0f);
  EXPECT_GT(Limits.lineWidthGranularity, 0.0f);
  EXPECT_GT(Limits.pointSizeGranularity, 0.0f);
}

// Roadmap L316: `subTexelPrecisionBits`/`mipmapPrecisionBits` tell
// `VK-GL-CTS`'s own `vktSampleVerifier.cpp` how coarsely to quantize its
// own tolerance band around an ideal filtered-sample weight -- this
// target's runtime (`FeMeRuntimeCPU.c`'s `femeRTComputeBilinearSupport`/
// `femeRTSelectMipLevels`) never quantizes its own interpolation weights
// at all (every weight is a genuine unquantized `float` fraction), so
// advertising the spec-mandated *minimum* of 4 bits here made the
// verifier's own tolerance band narrower than what this target actually
// delivers -- confirmed broken by a real `dEQP-VK.texture.explicit_lod.
// 2d.sizes.31x55_linear_linear_mipmap_linear_repeat` failure whose ideal
// mip-level-2 bilinear weight (0.9727) fell between 4-bit's only two
// nearby quantization candidates (0.9375, 0.0). Raised to 8, the value
// real CPU Vulkan implementations that also compute unquantized float
// weights (Mesa's `lavapipe`, SwiftShader) report for the same reason.
TEST(PhysicalDeviceInfo, TexelAndMipmapPrecisionBitsReflectUnquantizedFiltering) {
  PhysicalDeviceInfo Info = computePhysicalDeviceInfo();
  const VkPhysicalDeviceLimits &Limits = Info.Properties.limits;
  EXPECT_GE(Limits.subTexelPrecisionBits, 8u);
  EXPECT_GE(Limits.mipmapPrecisionBits, 8u);
}

// Roadmap H7a: `maxDrawIndirectCount` must be raised alongside
// `multiDrawIndirect` -- a spec-required floor of 1 whenever the feature is
// false would make an indirect `drawCount > 1` call illegal even though
// `CommandBuffer.cpp`'s own indirect-draw readers already support it.
TEST(PhysicalDeviceInfo, MaxDrawIndirectCountAllowsMultiDraw) {
  PhysicalDeviceInfo Info = computePhysicalDeviceInfo();
  EXPECT_GT(Info.Properties.limits.maxDrawIndirectCount, 1u);
}

// Roadmap H4b: `maxTessellationPatchSize`/`maxTessellationGenerationLevel`
// must never be advertised higher than this implementation's own honest
// ceilings, `feme::graphics::MaxPatchControlPoints` (32, Graphics/Patch.h)
// and `feme::graphics::DefaultMaxTessFactor` (64, Graphics/Tessellator.h)
// respectively -- exceeding either would silently misreport what a real
// pipeline creation/draw can actually do.
TEST(PhysicalDeviceInfo, TessellationLimitsMatchImplementationCeilings) {
  PhysicalDeviceInfo Info = computePhysicalDeviceInfo();
  EXPECT_EQ(Info.Properties.limits.maxTessellationPatchSize,
            feme::graphics::MaxPatchControlPoints);
  EXPECT_EQ(Info.Properties.limits.maxTessellationGenerationLevel,
            feme::graphics::DefaultMaxTessFactor);
}

// Roadmap H5e: `maxGeometryShaderInvocations`/`maxGeometryInputComponents`/
// `maxGeometryOutputComponents`/`maxGeometryOutputVertices`/
// `maxGeometryTotalOutputComponents` are exactly core 1.0's own mandatory
// minimums (PhysicalDeviceInfo.cpp's own comment explains why there is no
// smaller real ceiling to report), and must never regress below them now
// that `geometryShader` is `VK_TRUE`.
TEST(PhysicalDeviceInfo, GeometryLimitsMeetCore10Minimums) {
  PhysicalDeviceInfo Info = computePhysicalDeviceInfo();
  const VkPhysicalDeviceLimits &Limits = Info.Properties.limits;
  EXPECT_GE(Limits.maxGeometryShaderInvocations, 32u);
  EXPECT_GE(Limits.maxGeometryInputComponents, 64u);
  EXPECT_GE(Limits.maxGeometryOutputComponents, 64u);
  EXPECT_GE(Limits.maxGeometryOutputVertices, 256u);
  EXPECT_GE(Limits.maxGeometryTotalOutputComponents, 1024u);
}

// Roadmap H5e: `multiviewGeometryShader` is also reported through the
// aggregate `VkPhysicalDeviceVulkan11Features` struct (the dedicated
// `VkPhysicalDeviceMultiviewFeatures` struct is covered by
// `MultiviewFeaturesReportMultiviewTrueAmplificationFalse` below), and
// must agree with it now that a geometry stage exists at all.
TEST(PhysicalDeviceInfo,
     AggregateVulkan11FeaturesReportMultiviewGeometryShader) {
  VkInstance Instance = VK_NULL_HANDLE;
  VkInstanceCreateInfo InstInfo{};
  ASSERT_EQ(vkCreateInstance(&InstInfo, nullptr, &Instance), VK_SUCCESS);
  uint32_t Count = 1;
  VkPhysicalDevice Physical = VK_NULL_HANDLE;
  ASSERT_EQ(vkEnumeratePhysicalDevices(Instance, &Count, &Physical),
            VK_SUCCESS);

  VkPhysicalDeviceVulkan11Features Vulkan11{};
  Vulkan11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &Vulkan11;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);
  EXPECT_EQ(Vulkan11.multiview, VK_TRUE);
  EXPECT_EQ(Vulkan11.multiviewGeometryShader, VK_TRUE);
  EXPECT_EQ(Vulkan11.multiviewTessellationShader, VK_FALSE);

  vkDestroyInstance(Instance, nullptr);
}

TEST(PhysicalDeviceInfo, TextureCompressionASTCLDRIsAdvertised) {
  // Roadmap E22: `vkCreateImage` now accepts a block-compressed
  // `VkFormat`, and `ImageOps.cpp`'s `runBlitImage` decodes an LDR ASTC
  // source through `ASTCDecode.h`'s `decodeASTCBlock` -- this Vulkan 1.0
  // core feature bit (tracked explicitly since roadmap E20, the same way
  // `textureCompressionASTC_HDR` is tracked in EntryPoints.cpp's
  // aggregate feature struct case) can now honestly flip to `VK_TRUE`.
  PhysicalDeviceInfo Info = computePhysicalDeviceInfo();
  EXPECT_EQ(Info.Features.textureCompressionASTC_LDR, VK_TRUE);
}

TEST(PhysicalDeviceInfo, TextureCompressionBCIsAdvertised) {
  // Roadmap H8o: all 16 `VK_FORMAT_BC*` formats now sample
  // (`materializeImageDescriptor`, roadmap H8n) and blit-source
  // (`runBlitImage`'s own `bcSamplingTarget`/`decodeBCBlock` dispatch,
  // this row) correctly, and a real `deqp-vk` run confirms the mandatory
  // `dEQP-VK.api.info.format_properties.compressed_formats` check --
  // which requires `VK_FORMAT_FEATURE_BLIT_SRC_BIT` on every BC format
  // once this bit reads `VK_TRUE` -- now passes, so this bit can honestly
  // flip too, the same "advertise once the pipeline actually works, not
  // before" gate `TextureCompressionASTCLDRIsAdvertised` above already
  // established.
  PhysicalDeviceInfo Info = computePhysicalDeviceInfo();
  EXPECT_EQ(Info.Features.textureCompressionBC, VK_TRUE);
}

TEST(PhysicalDeviceInfo, TextureCompressionETC2IsAdvertised) {
  // Roadmap H8j: all 10 `VK_FORMAT_ETC2_*`/`VK_FORMAT_EAC_*` formats now
  // sample (`materializeImageDescriptor`'s new `isETC2Format` branch) and
  // blit-source (`runBlitImage`'s own `etc2SamplingTarget`/
  // `decodeETC2FormatBlock` dispatch) correctly, and a real `deqp-vk` run
  // confirms the mandatory `dEQP-VK.api.info.format_properties.
  // compressed_formats` check -- which requires
  // `VK_FORMAT_FEATURE_BLIT_SRC_BIT` on every ETC2/EAC format once this
  // bit reads `VK_TRUE` -- now passes, the same "advertise once the
  // pipeline actually works, not before" gate `TextureCompressionBC
  // IsAdvertised` above already established.
  PhysicalDeviceInfo Info = computePhysicalDeviceInfo();
  EXPECT_EQ(Info.Features.textureCompressionETC2, VK_TRUE);
}

TEST(PhysicalDeviceInfo, DeviceAndPipelineCacheUUIDsDiffer) {
  PhysicalDeviceInfo Info = computePhysicalDeviceInfo();
  EXPECT_NE(std::memcmp(Info.DeviceUUID, Info.Properties.pipelineCacheUUID,
                        VK_UUID_SIZE),
            0);
}

class PhysicalDeviceProperties2Test : public ::testing::Test {
protected:
  void SetUp() override {
    VkInstanceCreateInfo InstInfo{};
    ASSERT_EQ(vkCreateInstance(&InstInfo, nullptr, &Instance), VK_SUCCESS);
    uint32_t Count = 1;
    ASSERT_EQ(vkEnumeratePhysicalDevices(Instance, &Count, &Physical),
              VK_SUCCESS);
  }

  void TearDown() override { vkDestroyInstance(Instance, nullptr); }

  VkInstance Instance = VK_NULL_HANDLE;
  VkPhysicalDevice Physical = VK_NULL_HANDLE;
};

TEST_F(PhysicalDeviceProperties2Test, ShaderViewportIndexLayerFeaturesAreTrue) {
  // Roadmap H3: `VK_EXT_shader_viewport_index_layer`'s core-1.2-promoted
  // feature pair, queried through the aggregate `VkPhysicalDeviceVulkan12
  // Features` struct (see EntryPoints.cpp's `vkGetPhysicalDeviceFeatures2`
  // case), must both be `VK_TRUE` now that the executor resolves
  // `ViewportIndex`/`Layer` stage outputs from any stage that writes them.
  VkPhysicalDeviceVulkan12Features Vulkan12Features{};
  Vulkan12Features.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &Vulkan12Features;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);

  EXPECT_EQ(Vulkan12Features.shaderOutputViewportIndex, VK_TRUE);
  EXPECT_EQ(Vulkan12Features.shaderOutputLayer, VK_TRUE);
}

TEST_F(PhysicalDeviceProperties2Test, SamplerMirrorClampToEdgeFeatureIsTrue) {
  // Roadmap K6b: `samplerMirrorClampToEdge`'s address mode
  // (VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE) was already fully
  // implemented (Image.cpp's enum mapping, FeMeRuntimeCPU.c's
  // femeRTApplyAddressMode mode 4); only the feature bit's advertisement
  // was missing.
  VkPhysicalDeviceVulkan12Features Vulkan12Features{};
  Vulkan12Features.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &Vulkan12Features;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);

  EXPECT_EQ(Vulkan12Features.samplerMirrorClampToEdge, VK_TRUE);
}

TEST_F(PhysicalDeviceProperties2Test, DrawIndirectCountFeatureIsTrue) {
  // Roadmap K6h: `vkCmdDrawIndirectCount`/`vkCmdDrawIndexedIndirectCount`
  // (CommandBuffer.cpp) reuse the existing `readIndirectDrawCount` helper
  // built for `vkCmdDrawMeshTasksIndirectCountEXT` (roadmap H6f).
  VkPhysicalDeviceVulkan12Features Vulkan12Features{};
  Vulkan12Features.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &Vulkan12Features;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);

  EXPECT_EQ(Vulkan12Features.drawIndirectCount, VK_TRUE);
}

TEST_F(PhysicalDeviceProperties2Test,
       SubgroupBasicBitMatchesPromotedVulkan11Properties) {
  VkPhysicalDeviceSubgroupProperties Subgroup{};
  Subgroup.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES;
  VkPhysicalDeviceVulkan11Properties Props11{};
  Props11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES;
  Subgroup.pNext = &Props11;

  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &Subgroup;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);

  EXPECT_TRUE(Subgroup.supportedOperations & VK_SUBGROUP_FEATURE_BASIC_BIT);
  EXPECT_TRUE(Props11.subgroupSupportedOperations &
              VK_SUBGROUP_FEATURE_BASIC_BIT);
  EXPECT_EQ(Subgroup.subgroupSize, Props11.subgroupSize);
  EXPECT_EQ(Subgroup.supportedStages, Props11.subgroupSupportedStages);
}

TEST_F(PhysicalDeviceProperties2Test,
       DriverPropertiesReportTruthfulStringsAndZeroConformance) {
  VkPhysicalDeviceDriverProperties DriverProps{};
  DriverProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
  VkPhysicalDeviceVulkan12Properties Props12{};
  Props12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES;
  DriverProps.pNext = &Props12;

  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &DriverProps;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);

  EXPECT_EQ(DriverProps.driverID, VK_DRIVER_ID_MAX_ENUM);
  EXPECT_EQ(Props12.driverID, DriverProps.driverID);
  EXPECT_NE(std::strlen(DriverProps.driverName), 0u);
  EXPECT_NE(std::strlen(DriverProps.driverInfo), 0u);
  EXPECT_NE(
      std::memchr(DriverProps.driverName, '\0', sizeof(DriverProps.driverName)),
      nullptr);
  EXPECT_NE(
      std::memchr(DriverProps.driverInfo, '\0', sizeof(DriverProps.driverInfo)),
      nullptr);
  EXPECT_STREQ(Props12.driverName, DriverProps.driverName);
  EXPECT_STREQ(Props12.driverInfo, DriverProps.driverInfo);
  EXPECT_EQ(DriverProps.conformanceVersion.major, 0u);
  EXPECT_EQ(DriverProps.conformanceVersion.minor, 0u);
  EXPECT_EQ(DriverProps.conformanceVersion.subminor, 0u);
  EXPECT_EQ(DriverProps.conformanceVersion.patch, 0u);
  EXPECT_EQ(Props12.conformanceVersion.major,
            DriverProps.conformanceVersion.major);
  EXPECT_EQ(Props12.conformanceVersion.minor,
            DriverProps.conformanceVersion.minor);
  EXPECT_EQ(Props12.conformanceVersion.subminor,
            DriverProps.conformanceVersion.subminor);
  EXPECT_EQ(Props12.conformanceVersion.patch,
            DriverProps.conformanceVersion.patch);
}

TEST_F(
    PhysicalDeviceProperties2Test,
    RobustBufferAccessUpdateAfterBindIsTrueAndMatchesDescriptorIndexingProperties) {
  // Roadmap H136: `robustBufferAccess` is unconditional, software
  // bounds-checked descriptor access (see the `Info.Features.
  // robustBufferAccess` comment in PhysicalDeviceInfo.cpp) that applies
  // identically whether a descriptor was bound normally or via
  // update-after-bind, so this device can honestly advertise
  // `robustBufferAccessUpdateAfterBind = VK_TRUE`. Leaving it `VK_FALSE`
  // while also advertising both `robustBufferAccess` and any
  // `descriptorBinding*UpdateAfterBind` feature made any device-creation
  // request enabling every advertised feature illegal per
  // `VUID-VkDeviceCreateInfo-robustBufferAccess-10247`.
  VkPhysicalDeviceDescriptorIndexingPropertiesEXT DescIndexProps{};
  DescIndexProps.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES_EXT;
  VkPhysicalDeviceVulkan12Properties Props12{};
  Props12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES;
  DescIndexProps.pNext = &Props12;

  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &DescIndexProps;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);

  EXPECT_EQ(DescIndexProps.robustBufferAccessUpdateAfterBind, VK_TRUE);
  EXPECT_EQ(Props12.robustBufferAccessUpdateAfterBind, VK_TRUE);
}
/// Applies `Check(Member)` to every `VkPhysicalDeviceDescriptorIndexing
/// Features` member, which `VkPhysicalDeviceVulkan12Features` repeats under
/// the same names.
#define FEME_FOR_EACH_DESCRIPTOR_INDEXING_FEATURE(Check)                       \
  Check(shaderInputAttachmentArrayDynamicIndexing);                            \
  Check(shaderUniformTexelBufferArrayDynamicIndexing);                         \
  Check(shaderStorageTexelBufferArrayDynamicIndexing);                         \
  Check(shaderUniformBufferArrayNonUniformIndexing);                           \
  Check(shaderSampledImageArrayNonUniformIndexing);                            \
  Check(shaderStorageBufferArrayNonUniformIndexing);                           \
  Check(shaderStorageImageArrayNonUniformIndexing);                            \
  Check(shaderInputAttachmentArrayNonUniformIndexing);                         \
  Check(shaderUniformTexelBufferArrayNonUniformIndexing);                      \
  Check(shaderStorageTexelBufferArrayNonUniformIndexing);                      \
  Check(descriptorBindingUniformBufferUpdateAfterBind);                        \
  Check(descriptorBindingSampledImageUpdateAfterBind);                         \
  Check(descriptorBindingStorageImageUpdateAfterBind);                         \
  Check(descriptorBindingStorageBufferUpdateAfterBind);                        \
  Check(descriptorBindingUniformTexelBufferUpdateAfterBind);                   \
  Check(descriptorBindingStorageTexelBufferUpdateAfterBind);                   \
  Check(descriptorBindingUpdateUnusedWhilePending);                            \
  Check(descriptorBindingPartiallyBound);                                      \
  Check(descriptorBindingVariableDescriptorCount);                             \
  Check(runtimeDescriptorArray)

TEST_F(PhysicalDeviceProperties2Test,
       DescriptorIndexingIsFullyAdvertisedForAccelerationStructure) {
  // (roadmap J2/K5/L7) `VK_KHR_acceleration_structure` requires the
  // aggregate Vulkan 1.2 `descriptorIndexing` feature, which in turn
  // requires every sub-feature in the spec's "Feature Requirements" list
  // (`dEQP-VK.info.device_mandatory_features`). This ICD advertises all of
  // them, including the two optional ones the list leaves out
  // (`shaderInputAttachmentArrayNonUniformIndexing`,
  // `descriptorBindingUniformBufferUpdateAfterBind`). The pre-promotion
  // `VK_EXT_descriptor_indexing` struct must agree member-for-member
  // (`dEQP-VK.api.info.vulkan1p2.feature_extensions_consistency`), and the
  // extension itself must be enumerated.
  VkPhysicalDeviceDescriptorIndexingFeatures ExtFeatures{};
  ExtFeatures.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES;
  VkPhysicalDeviceVulkan12Features Features12{};
  Features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
  ExtFeatures.pNext = &Features12;
  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &ExtFeatures;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);

  EXPECT_EQ(Features12.descriptorIndexing, VK_TRUE);
#define CHECK_FEATURE(Member)                                                  \
  EXPECT_EQ(Features12.Member, VK_TRUE) << #Member;                            \
  EXPECT_EQ(ExtFeatures.Member, VK_TRUE) << #Member
  FEME_FOR_EACH_DESCRIPTOR_INDEXING_FEATURE(CHECK_FEATURE);
#undef CHECK_FEATURE

  bool FoundExtension = false;
  for (const VkExtensionProperties &Extension :
       feme::vulkan::getSupportedDeviceExtensions())
    if (std::strcmp(Extension.extensionName,
                    VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME) == 0)
      FoundExtension = true;
  EXPECT_TRUE(FoundExtension);
}

TEST_F(PhysicalDeviceProperties2Test,
       DescriptorIndexingPropertiesMeetRequiredLimitsAndMatchExtension) {
  // With `descriptorIndexing` advertised, the spec's "Required Limits"
  // table (checked by `dEQP-VK.api.info.vulkan1p2_limits_validation`)
  // raises most update-after-bind limits to 500000, sets small floors for
  // the rest, and requires each one to be at least its
  // non-update-after-bind counterpart in `VkPhysicalDeviceLimits`.
  VkPhysicalDeviceDescriptorIndexingProperties ExtProps{};
  ExtProps.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES;
  VkPhysicalDeviceVulkan12Properties Props12{};
  Props12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES;
  ExtProps.pNext = &Props12;
  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &ExtProps;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);
  const VkPhysicalDeviceLimits &L = Props2.properties.limits;
  const VkPhysicalDeviceVulkan12Properties &P = Props12;

  EXPECT_GE(P.maxUpdateAfterBindDescriptorsInAllPools, 500000u);
  EXPECT_GE(P.maxPerStageDescriptorUpdateAfterBindSamplers, 500000u);
  EXPECT_GE(P.maxPerStageDescriptorUpdateAfterBindUniformBuffers, 12u);
  EXPECT_GE(P.maxPerStageDescriptorUpdateAfterBindStorageBuffers, 500000u);
  EXPECT_GE(P.maxPerStageDescriptorUpdateAfterBindSampledImages, 500000u);
  EXPECT_GE(P.maxPerStageDescriptorUpdateAfterBindStorageImages, 500000u);
  EXPECT_GE(P.maxPerStageDescriptorUpdateAfterBindInputAttachments, 4u);
  EXPECT_GE(P.maxPerStageUpdateAfterBindResources, 500000u);
  EXPECT_GE(P.maxDescriptorSetUpdateAfterBindSamplers, 500000u);
  EXPECT_GE(P.maxDescriptorSetUpdateAfterBindUniformBuffers, 72u);
  EXPECT_GE(P.maxDescriptorSetUpdateAfterBindUniformBuffersDynamic, 8u);
  EXPECT_GE(P.maxDescriptorSetUpdateAfterBindStorageBuffers, 500000u);
  EXPECT_GE(P.maxDescriptorSetUpdateAfterBindStorageBuffersDynamic, 4u);
  EXPECT_GE(P.maxDescriptorSetUpdateAfterBindSampledImages, 500000u);
  EXPECT_GE(P.maxDescriptorSetUpdateAfterBindStorageImages, 500000u);
  EXPECT_GE(P.maxDescriptorSetUpdateAfterBindInputAttachments, 4u);

  EXPECT_GE(P.maxPerStageDescriptorUpdateAfterBindSamplers,
            L.maxPerStageDescriptorSamplers);
  EXPECT_GE(P.maxPerStageDescriptorUpdateAfterBindUniformBuffers,
            L.maxPerStageDescriptorUniformBuffers);
  EXPECT_GE(P.maxPerStageDescriptorUpdateAfterBindStorageBuffers,
            L.maxPerStageDescriptorStorageBuffers);
  EXPECT_GE(P.maxPerStageDescriptorUpdateAfterBindSampledImages,
            L.maxPerStageDescriptorSampledImages);
  EXPECT_GE(P.maxPerStageDescriptorUpdateAfterBindStorageImages,
            L.maxPerStageDescriptorStorageImages);
  EXPECT_GE(P.maxPerStageDescriptorUpdateAfterBindInputAttachments,
            L.maxPerStageDescriptorInputAttachments);
  EXPECT_GE(P.maxPerStageUpdateAfterBindResources, L.maxPerStageResources);
  EXPECT_GE(P.maxDescriptorSetUpdateAfterBindSamplers,
            L.maxDescriptorSetSamplers);
  EXPECT_GE(P.maxDescriptorSetUpdateAfterBindUniformBuffers,
            L.maxDescriptorSetUniformBuffers);
  EXPECT_GE(P.maxDescriptorSetUpdateAfterBindUniformBuffersDynamic,
            L.maxDescriptorSetUniformBuffersDynamic);
  EXPECT_GE(P.maxDescriptorSetUpdateAfterBindStorageBuffers,
            L.maxDescriptorSetStorageBuffers);
  EXPECT_GE(P.maxDescriptorSetUpdateAfterBindStorageBuffersDynamic,
            L.maxDescriptorSetStorageBuffersDynamic);
  EXPECT_GE(P.maxDescriptorSetUpdateAfterBindSampledImages,
            L.maxDescriptorSetSampledImages);
  EXPECT_GE(P.maxDescriptorSetUpdateAfterBindStorageImages,
            L.maxDescriptorSetStorageImages);
  EXPECT_GE(P.maxDescriptorSetUpdateAfterBindInputAttachments,
            L.maxDescriptorSetInputAttachments);

  // Non-uniform indexing is emulated by per-lane scalarization, never
  // native, and implicit LOD across a quad whose lanes select different
  // descriptors is not guaranteed.
  EXPECT_EQ(P.shaderSampledImageArrayNonUniformIndexingNative, VK_FALSE);
  EXPECT_EQ(P.quadDivergentImplicitLod, VK_FALSE);

  // The `VK_EXT_descriptor_indexing` struct must agree field-for-field
  // (`dEQP-VK.api.info.vulkan1p2.property_extensions_consistency`). Both
  // structs lay these members out in the same order, starting at
  // `maxUpdateAfterBindDescriptorsInAllPools`.
  constexpr size_t ExtBegin =
      offsetof(VkPhysicalDeviceDescriptorIndexingProperties,
               maxUpdateAfterBindDescriptorsInAllPools);
  constexpr size_t Size =
      offsetof(VkPhysicalDeviceDescriptorIndexingProperties,
               maxDescriptorSetUpdateAfterBindInputAttachments) +
      sizeof(uint32_t) - ExtBegin;
  EXPECT_EQ(std::memcmp(reinterpret_cast<const char *>(&ExtProps) + ExtBegin,
                        &P.maxUpdateAfterBindDescriptorsInAllPools, Size),
            0);
}

namespace {
VkPhysicalDeviceCooperativeMatrixInfo2EXT
coopMatInfo2(VkScopeKHR Scope, uint32_t SubgroupSize, bool Saturating) {
  VkPhysicalDeviceCooperativeMatrixInfo2EXT Info{};
  Info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_INFO_2_EXT;
  Info.scope = Scope;
  Info.subgroupSize = SubgroupSize;
  Info.flags =
      Saturating ? VK_COOPERATIVE_MATRIX_SATURATING_ACCUMULATION_BIT_EXT : 0;
  return Info;
}
} // namespace

// (roadmap SM-D4) Only subgroup-scope matrices are implemented, so a
// workgroup-scope query reports nothing.
TEST(PhysicalDeviceInfo, CooperativeMatrixProperties2HasNoWorkgroupScope) {
  EXPECT_TRUE(getCooperativeMatrixProperties2(
                  coopMatInfo2(VK_SCOPE_WORKGROUP_KHR, 0, false))
                  .empty());
}

// A subgroup size no pipeline can run with supports nothing; zero ("any")
// and the device default support every combination.
TEST(PhysicalDeviceInfo, CooperativeMatrixProperties2ChecksSubgroupSize) {
  PhysicalDeviceInfo Info = computePhysicalDeviceInfo();
  for (uint32_t Bad : {3u, 2u, 256u, 0x80000000u})
    EXPECT_TRUE(getCooperativeMatrixProperties2(
                    coopMatInfo2(VK_SCOPE_SUBGROUP_KHR, Bad, false))
                    .empty())
        << Bad;
  size_t All = getCooperativeMatrixProperties2(
                   coopMatInfo2(VK_SCOPE_SUBGROUP_KHR, 0, false))
                   .size();
  EXPECT_GT(All, 0u);
  EXPECT_EQ(getCooperativeMatrixProperties2(
                coopMatInfo2(VK_SCOPE_SUBGROUP_KHR, Info.SubgroupSize, false))
                .size(),
            All);
}

// The flag selects exactly the saturating (or non-saturating) half of the
// VK_KHR_cooperative_matrix list. Each combination is reported first at the
// KHR 16x16x16 shape and then at the extra exact shapes, all with K = 16.
TEST(PhysicalDeviceInfo, CooperativeMatrixProperties2MatchesKHRList) {
  const std::pair<uint32_t, uint32_t> Shapes[] = {
      {16, 16}, {32, 32}, {48, 16}, {16, 48}, {48, 48}};
  constexpr size_t NumShapes = std::size(Shapes);
  for (bool Saturating : {false, true}) {
    std::vector<VkCooperativeMatrixProperties2EXT> P2 =
        getCooperativeMatrixProperties2(
            coopMatInfo2(VK_SCOPE_SUBGROUP_KHR, 0, Saturating));
    std::vector<const VkCooperativeMatrixPropertiesKHR *> P;
    for (const VkCooperativeMatrixPropertiesKHR &KHR :
         getCooperativeMatrixProperties())
      if ((KHR.saturatingAccumulation == VK_TRUE) == Saturating)
        P.push_back(&KHR);
    ASSERT_EQ(P2.size(), P.size() * NumShapes) << Saturating;
    for (size_t I = 0; I != P.size(); ++I) {
      for (size_t S = 0; S != NumShapes; ++S) {
        const VkCooperativeMatrixProperties2EXT &E = P2[I * NumShapes + S];
        EXPECT_EQ(E.sType,
                  VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_2_EXT);
        EXPECT_EQ(E.MGranularity, Shapes[S].first);
        EXPECT_EQ(E.NGranularity, Shapes[S].second);
        EXPECT_EQ(E.KGranularity, 16u);
        EXPECT_EQ(E.AType, P[I]->AType);
        EXPECT_EQ(E.BType, P[I]->BType);
        EXPECT_EQ(E.CType, P[I]->CType);
        EXPECT_EQ(E.ResultType, P[I]->ResultType);
      }
    }
  }
}

// A cooperative matrix is distributed across up to 128 lanes as a flat
// vector, so every A (MxK), B (KxN) and C (MxN) element count reported must
// be a multiple of 128.
TEST(PhysicalDeviceInfo, CooperativeMatrixProperties2ShapesFillTheWave) {
  for (const VkCooperativeMatrixProperties2EXT &P :
       getCooperativeMatrixProperties2(
           coopMatInfo2(VK_SCOPE_SUBGROUP_KHR, 0, false))) {
    EXPECT_EQ(P.MGranularity * P.KGranularity % 128, 0u);
    EXPECT_EQ(P.KGranularity * P.NGranularity % 128, 0u);
    EXPECT_EQ(P.MGranularity * P.NGranularity % 128, 0u);
  }
}

// VK_EXT_cooperative_matrix_maintenance1 requires these combinations for
// subgroupSize 0 and the default subgroup size (the CTS's
// maintenance1.required_type_combinations).
TEST(PhysicalDeviceInfo, CooperativeMatrixProperties2HasRequiredCombinations) {
  PhysicalDeviceInfo Info = computePhysicalDeviceInfo();
  const VkComponentTypeKHR Required[][3] = {
      {VK_COMPONENT_TYPE_FLOAT16_KHR, VK_COMPONENT_TYPE_FLOAT16_KHR,
       VK_COMPONENT_TYPE_FLOAT16_KHR},
      {VK_COMPONENT_TYPE_FLOAT16_KHR, VK_COMPONENT_TYPE_FLOAT32_KHR,
       VK_COMPONENT_TYPE_FLOAT32_KHR},
      {VK_COMPONENT_TYPE_UINT8_KHR, VK_COMPONENT_TYPE_UINT32_KHR,
       VK_COMPONENT_TYPE_UINT32_KHR},
      {VK_COMPONENT_TYPE_UINT8_KHR, VK_COMPONENT_TYPE_SINT32_KHR,
       VK_COMPONENT_TYPE_SINT32_KHR},
      {VK_COMPONENT_TYPE_SINT8_KHR, VK_COMPONENT_TYPE_SINT32_KHR,
       VK_COMPONENT_TYPE_SINT32_KHR},
  };
  for (uint32_t Size : {0u, Info.SubgroupSize}) {
    std::vector<VkCooperativeMatrixProperties2EXT> P2 =
        getCooperativeMatrixProperties2(
            coopMatInfo2(VK_SCOPE_SUBGROUP_KHR, Size, false));
    for (const auto &R : Required) {
      bool Found = false;
      for (const VkCooperativeMatrixProperties2EXT &P : P2)
        Found |= P.AType == R[0] && P.BType == R[0] && P.CType == R[1] &&
                 P.ResultType == R[2];
      EXPECT_TRUE(Found) << Size << " " << R[0] << " " << R[1];
    }
  }
}

TEST(PhysicalDeviceInfo, CooperativeMatrixPropertiesCombinations) {
  auto Has = [](VkComponentTypeKHR AB, VkComponentTypeKHR CR, bool Sat) {
    for (const VkCooperativeMatrixPropertiesKHR &P :
         getCooperativeMatrixProperties())
      if (P.AType == AB && P.CType == CR && P.ResultType == CR &&
          (P.saturatingAccumulation == VK_TRUE) == Sat)
        return true;
    return false;
  };
  for (bool Sat : {false, true}) {
    EXPECT_TRUE(
        Has(VK_COMPONENT_TYPE_SINT16_KHR, VK_COMPONENT_TYPE_SINT16_KHR, Sat));
    EXPECT_TRUE(
        Has(VK_COMPONENT_TYPE_UINT16_KHR, VK_COMPONENT_TYPE_UINT32_KHR, Sat));
    EXPECT_TRUE(
        Has(VK_COMPONENT_TYPE_SINT32_KHR, VK_COMPONENT_TYPE_SINT8_KHR, Sat));
    EXPECT_TRUE(
        Has(VK_COMPONENT_TYPE_UINT32_KHR, VK_COMPONENT_TYPE_UINT8_KHR, Sat));
  }
  // float8 accumulators are deliberately not reported (see
  // getCooperativeMatrixProperties).
  for (const VkCooperativeMatrixPropertiesKHR &P :
       getCooperativeMatrixProperties()) {
    EXPECT_NE(P.ResultType, VK_COMPONENT_TYPE_FLOAT8_E4M3_EXT);
    EXPECT_NE(P.ResultType, VK_COMPONENT_TYPE_FLOAT8_E5M2_EXT);
  }
}

TEST(PhysicalDeviceInfo, IsDeterministic) {
  PhysicalDeviceInfo A = computePhysicalDeviceInfo();
  PhysicalDeviceInfo B = computePhysicalDeviceInfo();
  EXPECT_EQ(A.SubgroupSize, B.SubgroupSize);
  EXPECT_EQ(std::memcmp(A.DeviceUUID, B.DeviceUUID, VK_UUID_SIZE), 0);
  EXPECT_EQ(std::memcmp(A.Properties.pipelineCacheUUID,
                        B.Properties.pipelineCacheUUID, VK_UUID_SIZE),
            0);
}

TEST(PhysicalDeviceInfo, ReportsMandatory1p2LimitsAtOrAboveTheRequiredMinimum) {
  // Roadmap C6: `dEQP-VK.api.info.vulkan1p2_limits_validation` checks
  // these unconditionally once the advertised API version is >= 1.2, even
  // though the features they are nominally attached to
  // (`multiview`/`timelineSemaphore`) may not themselves be advertised.
  PhysicalDeviceInfo Info = computePhysicalDeviceInfo();
  EXPECT_GE(Info.MaxMemoryAllocationSize, VkDeviceSize{1} << 30);
  EXPECT_GE(Info.MaxPerSetDescriptors, 1024u);
  EXPECT_GE(Info.MaxMultiviewViewCount, 6u);
  EXPECT_GE(Info.MaxMultiviewInstanceIndex, (1u << 27) - 1);
  // A timeline semaphore's counter is a plain `uint64_t` compare (see
  // `feme::vulkan::Semaphore`), so the honest value is the type's own
  // maximum, not merely the spec's `2^31-1` floor.
  EXPECT_EQ(Info.MaxTimelineSemaphoreValueDifference,
            std::numeric_limits<uint64_t>::max());
}

TEST_F(PhysicalDeviceProperties2Test,
       MultiviewAndMaintenance3PropertiesMatchPromotedVulkan11Properties) {
  VkPhysicalDeviceMultiviewProperties Multiview{};
  Multiview.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_PROPERTIES;
  VkPhysicalDeviceMaintenance3Properties Maintenance3{};
  Maintenance3.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES;
  Multiview.pNext = &Maintenance3;
  VkPhysicalDeviceVulkan11Properties Props11{};
  Props11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES;
  Props11.pNext = &Multiview;

  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &Props11;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);

  EXPECT_EQ(Multiview.maxMultiviewViewCount, Props11.maxMultiviewViewCount);
  EXPECT_EQ(Multiview.maxMultiviewInstanceIndex,
            Props11.maxMultiviewInstanceIndex);
  EXPECT_EQ(Maintenance3.maxPerSetDescriptors, Props11.maxPerSetDescriptors);
  EXPECT_EQ(Maintenance3.maxMemoryAllocationSize,
            Props11.maxMemoryAllocationSize);
  EXPECT_GE(Props11.maxMultiviewViewCount, 6u);
  EXPECT_GE(Props11.maxMemoryAllocationSize, VkDeviceSize{1} << 30);
}

TEST_F(PhysicalDeviceProperties2Test,
       TimelineSemaphorePropertiesMatchPromotedVulkan12Properties) {
  VkPhysicalDeviceTimelineSemaphoreProperties TimelineSemaphore{};
  TimelineSemaphore.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_PROPERTIES;
  VkPhysicalDeviceVulkan12Properties Props12{};
  Props12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES;
  TimelineSemaphore.pNext = &Props12;

  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &TimelineSemaphore;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);

  EXPECT_EQ(TimelineSemaphore.maxTimelineSemaphoreValueDifference,
            Props12.maxTimelineSemaphoreValueDifference);
  EXPECT_EQ(Props12.maxTimelineSemaphoreValueDifference,
            std::numeric_limits<uint64_t>::max());
}

TEST_F(PhysicalDeviceProperties2Test,
       Vulkan13PropertiesEnumerateEveryMandatoryLimitConservatively) {
  // Roadmap E2: every one of the aggregate `VkPhysicalDeviceVulkan13
  // Properties` struct's 46 limit fields must be explicitly written, for
  // the same unwritten-field guard reason
  // `MultiviewFeaturesReportMultiviewTrueAmplificationFalse` below uses (a
  // 0xAA fill pattern would otherwise leave an unset field looking like a
  // plausible, but coincidental, non-zero value). Every field but
  // `maxBufferSize` (roadmap E4), the four `subgroupSizeControl` fields
  // (roadmap E7), and the six `inlineUniformBlock` fields (roadmap E14,
  // all real once their own extension landed, see below) is
  // `0`/`VK_FALSE`: each one is cross-checked by
  // `dEQP-VK.api.info.vulkan1p3.property_extensions_consistency` against
  // its own still-unimplemented dedicated-extension struct (see
  // EntryPoints.cpp's case comment), so a real, nonzero value here would
  // regress that currently-passing case rather than close one.
  VkPhysicalDeviceVulkan13Properties Props13;
  std::memset(&Props13, 0xAA, sizeof(Props13));
  Props13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES;
  Props13.pNext = nullptr;

  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &Props13;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);

  // (roadmap E7) Real once `VK_EXT_subgroup_size_control` landed: see
  // `SubgroupSizeControlPropertiesMatchDedicatedStruct` below for the
  // dedicated-struct cross-check these must agree with.
  EXPECT_EQ(Props13.minSubgroupSize, 4u);
  EXPECT_EQ(Props13.maxSubgroupSize, 128u);
  EXPECT_EQ(Props13.maxComputeWorkgroupSubgroups, 256u);
  EXPECT_EQ(Props13.requiredSubgroupSizeStages,
            static_cast<VkShaderStageFlags>(VK_SHADER_STAGE_COMPUTE_BIT));
  // (roadmap E14) Real once `VK_EXT_inline_uniform_block` landed: see
  // `InlineUniformBlockPropertiesMatchDedicatedStruct` below for the
  // dedicated-struct cross-check these must agree with. The two
  // `UpdateAfterBind` variants equal their non-`UpdateAfterBind`
  // counterparts, not `0`: per spec both are required limits independent
  // of `descriptorBindingInlineUniformBlockUpdateAfterBind` -- found by a
  // targeted CTS run of
  // `dEQP-VK.api.info.vulkan1p2_limits_validation.ext_inline_uniform_block`,
  // which enforces the same `>= 4` floor on them unconditionally once
  // this extension is advertised.
  EXPECT_EQ(Props13.maxInlineUniformBlockSize, 256u);
  EXPECT_EQ(Props13.maxPerStageDescriptorInlineUniformBlocks, 4u);
  EXPECT_EQ(Props13.maxPerStageDescriptorUpdateAfterBindInlineUniformBlocks,
            4u);
  EXPECT_EQ(Props13.maxDescriptorSetInlineUniformBlocks, 4u);
  EXPECT_EQ(Props13.maxDescriptorSetUpdateAfterBindInlineUniformBlocks, 4u);
  EXPECT_EQ(Props13.maxInlineUniformTotalSize, 1024u);
  // (roadmap E8) All 36 `integerDotProduct*Accelerated` bits stay
  // `VK_FALSE`: a real `spirv`->`llvm` lowering exists
  // (SPIRVToLLVMPatterns.cpp), but it is an ordinary CPU multiply-add
  // sequence, not a hardware-accelerated one.
  EXPECT_EQ(Props13.integerDotProduct8BitUnsignedAccelerated, VK_FALSE);
  EXPECT_EQ(Props13.integerDotProduct8BitSignedAccelerated, VK_FALSE);
  EXPECT_EQ(Props13.integerDotProduct8BitMixedSignednessAccelerated, VK_FALSE);
  EXPECT_EQ(Props13.integerDotProduct4x8BitPackedUnsignedAccelerated, VK_FALSE);
  EXPECT_EQ(Props13.integerDotProduct4x8BitPackedSignedAccelerated, VK_FALSE);
  EXPECT_EQ(Props13.integerDotProduct4x8BitPackedMixedSignednessAccelerated,
            VK_FALSE);
  EXPECT_EQ(Props13.integerDotProduct16BitUnsignedAccelerated, VK_FALSE);
  EXPECT_EQ(Props13.integerDotProduct16BitSignedAccelerated, VK_FALSE);
  EXPECT_EQ(Props13.integerDotProduct16BitMixedSignednessAccelerated, VK_FALSE);
  EXPECT_EQ(Props13.integerDotProduct32BitUnsignedAccelerated, VK_FALSE);
  EXPECT_EQ(Props13.integerDotProduct32BitSignedAccelerated, VK_FALSE);
  EXPECT_EQ(Props13.integerDotProduct32BitMixedSignednessAccelerated, VK_FALSE);
  EXPECT_EQ(Props13.integerDotProduct64BitUnsignedAccelerated, VK_FALSE);
  EXPECT_EQ(Props13.integerDotProduct64BitSignedAccelerated, VK_FALSE);
  EXPECT_EQ(Props13.integerDotProduct64BitMixedSignednessAccelerated, VK_FALSE);
  EXPECT_EQ(
      Props13.integerDotProductAccumulatingSaturating8BitUnsignedAccelerated,
      VK_FALSE);
  EXPECT_EQ(
      Props13.integerDotProductAccumulatingSaturating8BitSignedAccelerated,
      VK_FALSE);
  EXPECT_EQ(
      Props13
          .integerDotProductAccumulatingSaturating8BitMixedSignednessAccelerated,
      VK_FALSE);
  EXPECT_EQ(
      Props13
          .integerDotProductAccumulatingSaturating4x8BitPackedUnsignedAccelerated,
      VK_FALSE);
  EXPECT_EQ(
      Props13
          .integerDotProductAccumulatingSaturating4x8BitPackedSignedAccelerated,
      VK_FALSE);
  EXPECT_EQ(
      Props13
          .integerDotProductAccumulatingSaturating4x8BitPackedMixedSignednessAccelerated,
      VK_FALSE);
  EXPECT_EQ(
      Props13.integerDotProductAccumulatingSaturating16BitUnsignedAccelerated,
      VK_FALSE);
  EXPECT_EQ(
      Props13.integerDotProductAccumulatingSaturating16BitSignedAccelerated,
      VK_FALSE);
  EXPECT_EQ(
      Props13
          .integerDotProductAccumulatingSaturating16BitMixedSignednessAccelerated,
      VK_FALSE);
  EXPECT_EQ(
      Props13.integerDotProductAccumulatingSaturating32BitUnsignedAccelerated,
      VK_FALSE);
  EXPECT_EQ(
      Props13.integerDotProductAccumulatingSaturating32BitSignedAccelerated,
      VK_FALSE);
  EXPECT_EQ(
      Props13
          .integerDotProductAccumulatingSaturating32BitMixedSignednessAccelerated,
      VK_FALSE);
  EXPECT_EQ(
      Props13.integerDotProductAccumulatingSaturating64BitUnsignedAccelerated,
      VK_FALSE);
  EXPECT_EQ(
      Props13.integerDotProductAccumulatingSaturating64BitSignedAccelerated,
      VK_FALSE);
  EXPECT_EQ(
      Props13
          .integerDotProductAccumulatingSaturating64BitMixedSignednessAccelerated,
      VK_FALSE);
  // Roadmap E18: real once `VK_EXT_texel_buffer_alignment` landed --
  // `vkCreateBufferView` never enforces an offset alignment stricter than
  // the core 1.0 `minTexelBufferOffsetAlignment` limit, and a
  // single-texel-sized offset is always sufficient too. Must agree with
  // the dedicated `VkPhysicalDeviceTexelBufferAlignmentProperties` case
  // below.
  EXPECT_EQ(Props13.storageTexelBufferOffsetAlignmentBytes, 256u);
  EXPECT_EQ(Props13.storageTexelBufferOffsetSingleTexelAlignment, VK_TRUE);
  EXPECT_EQ(Props13.uniformTexelBufferOffsetAlignmentBytes, 256u);
  EXPECT_EQ(Props13.uniformTexelBufferOffsetSingleTexelAlignment, VK_TRUE);
  // (roadmap E4) Real once `VK_KHR_maintenance4` landed: agrees with
  // `VkPhysicalDeviceMaintenance3Properties::maxMemoryAllocationSize`
  // (there is no further, buffer-specific limit beyond the host memory
  // size both report).
  EXPECT_GE(Props13.maxBufferSize, VkDeviceSize{1} << 30);
}

TEST_F(PhysicalDeviceProperties2Test,
       Vulkan14PropertiesEnumerateEveryMandatoryLimitConservatively) {
  // Roadmap E2: every one of the aggregate `VkPhysicalDeviceVulkan14
  // Properties` struct's 25 limit fields must be explicitly written,
  // guarded the same way the 1.3 test above guards its own struct, and for
  // the same "stay in sync with each still-unimplemented dedicated
  // extension struct" reason.
  VkPhysicalDeviceVulkan14Properties Props14;
  std::memset(&Props14, 0xAA, sizeof(Props14));
  Props14.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_PROPERTIES;
  Props14.pNext = nullptr;

  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &Props14;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);

  // (roadmap F5) Real once `VK_KHR_line_rasterization` landed: agrees
  // with `VkPhysicalDeviceLineRasterizationPropertiesKHR::
  // lineSubPixelPrecisionBits`'s own dedicated-struct test below.
  EXPECT_EQ(Props14.lineSubPixelPrecisionBits, 8u);
  // (roadmap F6) Real once `VK_KHR_vertex_attribute_divisor` landed: agrees
  // with `VkPhysicalDeviceVertexAttributeDivisorPropertiesKHR`'s own
  // dedicated-struct test below.
  EXPECT_EQ(Props14.maxVertexAttribDivisor, 0xFFFFFFFFu);
  EXPECT_EQ(Props14.supportsNonZeroFirstInstance, VK_TRUE);
  // (roadmap F12) Real once `VK_KHR_push_descriptor` landed: agrees with
  // `VkPhysicalDevicePushDescriptorProperties`'s own dedicated-struct test
  // below.
  EXPECT_EQ(Props14.maxPushDescriptors, 32u);
  // (roadmap F8c) `dynamicRenderingLocalRead` now covers a depth/stencil
  // attachment (F8b) and a multisample one (F8c, agrees with the
  // dedicated-struct feature bit's own comment) -- both flip to `VK_TRUE`.
  EXPECT_EQ(Props14.dynamicRenderingLocalReadDepthStencilAttachments, VK_TRUE);
  EXPECT_EQ(Props14.dynamicRenderingLocalReadMultisampledAttachments, VK_TRUE);
  EXPECT_EQ(Props14.earlyFragmentMultisampleCoverageAfterSampleCounting,
            VK_FALSE);
  EXPECT_EQ(Props14.earlyFragmentSampleMaskTestBeforeSampleCounting, VK_FALSE);
  EXPECT_EQ(Props14.depthStencilSwizzleOneSupport, VK_FALSE);
  EXPECT_EQ(Props14.polygonModePointSize, VK_FALSE);
  // (roadmap L333) `Rectangular` (parallelogram-style) is this driver's
  // real default line-rasterization algorithm, agreeing with
  // `GraphicsPipeline.cpp`'s `RasterState::LineMode` default.
  EXPECT_EQ(Props14.nonStrictSinglePixelWideLinesUseParallelogram, VK_TRUE);
  EXPECT_EQ(Props14.nonStrictWideLinesUseParallelogram, VK_TRUE);
  EXPECT_EQ(Props14.blockTexelViewCompatibleMultipleLayers, VK_FALSE);
  // Roadmap E6: a real value -- with no multi-planar/YCbCr sampler support,
  // a combined image sampler descriptor always consumes exactly one
  // descriptor slot.
  EXPECT_EQ(Props14.maxCombinedImageSamplerDescriptorCount, 1u);
  EXPECT_EQ(Props14.fragmentShadingRateClampCombinerInputs, VK_FALSE);
  // (roadmap F10) Real once `VK_EXT_pipeline_robustness` landed: agrees
  // with `VkPhysicalDevicePipelineRobustnessProperties`'s own
  // dedicated-struct test below.
  EXPECT_EQ(Props14.defaultRobustnessStorageBuffers,
            VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS);
  EXPECT_EQ(Props14.defaultRobustnessUniformBuffers,
            VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS);
  EXPECT_EQ(Props14.defaultRobustnessVertexInputs,
            VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS);
  EXPECT_EQ(Props14.defaultRobustnessImages,
            VK_PIPELINE_ROBUSTNESS_IMAGE_BEHAVIOR_ROBUST_IMAGE_ACCESS);
  // (roadmap F11) Real once `VK_EXT_host_image_copy` landed: agrees with
  // `VkPhysicalDeviceHostImageCopyProperties`'s own dedicated-struct test
  // below.
  EXPECT_EQ(Props14.copySrcLayoutCount, 2u);
  ASSERT_NE(Props14.pCopySrcLayouts, nullptr);
  EXPECT_EQ(Props14.pCopySrcLayouts[0], VK_IMAGE_LAYOUT_GENERAL);
  EXPECT_EQ(Props14.pCopySrcLayouts[1], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
  EXPECT_EQ(Props14.copyDstLayoutCount, 2u);
  ASSERT_NE(Props14.pCopyDstLayouts, nullptr);
  EXPECT_EQ(Props14.pCopyDstLayouts[0], VK_IMAGE_LAYOUT_GENERAL);
  EXPECT_EQ(Props14.pCopyDstLayouts[1], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
  uint8_t ZeroUUID[VK_UUID_SIZE] = {};
  EXPECT_NE(
      std::memcmp(Props14.optimalTilingLayoutUUID, ZeroUUID, VK_UUID_SIZE), 0);
  EXPECT_EQ(Props14.identicalMemoryTypeRequirements, VK_TRUE);
}

TEST_F(PhysicalDeviceProperties2Test,
       Roadmap6FeaturesAreAdvertisedThroughDedicatedAndVulkan12Chains) {
  // Roadmap C6: each of these is truthfully implemented (see
  // EntryPoints.cpp's `fillFeatures2Chain` case comments), so both the
  // dedicated feature struct and the aggregate `VkPhysicalDeviceVulkan12
  // Features` must agree once chained.
  VkPhysicalDeviceHostQueryResetFeatures HostQueryReset{};
  HostQueryReset.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES;
  VkPhysicalDeviceUniformBufferStandardLayoutFeatures UniformBufferLayout{};
  UniformBufferLayout.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFORM_BUFFER_STANDARD_LAYOUT_FEATURES;
  HostQueryReset.pNext = &UniformBufferLayout;
  VkPhysicalDeviceSeparateDepthStencilLayoutsFeatures SeparateDSLayouts{};
  SeparateDSLayouts.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SEPARATE_DEPTH_STENCIL_LAYOUTS_FEATURES;
  UniformBufferLayout.pNext = &SeparateDSLayouts;
  VkPhysicalDeviceShaderSubgroupExtendedTypesFeatures ExtendedTypes{};
  ExtendedTypes.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_EXTENDED_TYPES_FEATURES;
  SeparateDSLayouts.pNext = &ExtendedTypes;
  VkPhysicalDeviceVulkan12Features Features12{};
  Features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
  ExtendedTypes.pNext = &Features12;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &HostQueryReset;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);

  EXPECT_EQ(HostQueryReset.hostQueryReset, VK_TRUE);
  EXPECT_EQ(UniformBufferLayout.uniformBufferStandardLayout, VK_TRUE);
  EXPECT_EQ(SeparateDSLayouts.separateDepthStencilLayouts, VK_TRUE);
  EXPECT_EQ(ExtendedTypes.shaderSubgroupExtendedTypes, VK_TRUE);
  EXPECT_EQ(Features12.hostQueryReset, HostQueryReset.hostQueryReset);
  EXPECT_EQ(Features12.uniformBufferStandardLayout,
            UniformBufferLayout.uniformBufferStandardLayout);
  EXPECT_EQ(Features12.separateDepthStencilLayouts,
            SeparateDSLayouts.separateDepthStencilLayouts);
  EXPECT_EQ(Features12.shaderSubgroupExtendedTypes,
            ExtendedTypes.shaderSubgroupExtendedTypes);
  EXPECT_EQ(Features12.subgroupBroadcastDynamicId, VK_TRUE);
}

TEST_F(PhysicalDeviceProperties2Test,
       DynamicRenderingIsAdvertisedThroughAggregateVulkan13Features) {
  // Roadmap E1: `VkPhysicalDeviceVulkan13Features.dynamicRendering` must
  // agree with the dedicated `VK_KHR_dynamic_rendering` struct case above
  // it -- pre-filled with a non-zero pattern first (the same
  // unwritten-field guard
  // `MultiviewFeaturesReportMultiviewTrueAmplificationFalse` below uses) so
  // every other 1.3 bit's explicit `VK_FALSE` is verified rather than merely a
  // pre-existing zero.
  VkPhysicalDeviceVulkan13Features Features13;
  std::memset(&Features13, 0xAA, sizeof(Features13));
  Features13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
  Features13.pNext = nullptr;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &Features13;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);

  EXPECT_EQ(Features13.dynamicRendering, VK_TRUE);
  EXPECT_EQ(Features13.robustImageAccess, VK_TRUE);
  // Roadmap E14: now genuinely implemented (Descriptor.{h,cpp}'s byte-blob
  // descriptor storage), and must agree with the dedicated
  // `VK_EXT_inline_uniform_block` struct case below.
  // `descriptorBindingInlineUniformBlockUpdateAfterBind` is mandatory once
  // `descriptorIndexing` is also advertised
  // (`dEQP-VK.info.device_mandatory_features`).
  EXPECT_EQ(Features13.inlineUniformBlock, VK_TRUE);
  EXPECT_EQ(Features13.descriptorBindingInlineUniformBlockUpdateAfterBind,
            VK_TRUE);
  // Roadmap E9: now genuinely implemented (Pipeline.cpp/GraphicsPipeline.cpp
  // honor VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT,
  // PipelineCache.{h,cpp} honors VK_PIPELINE_CACHE_CREATE_EXTERNALLY_
  // SYNCHRONIZED_BIT), and must agree with the dedicated
  // `VK_EXT_pipeline_creation_cache_control` struct case below.
  EXPECT_EQ(Features13.pipelineCreationCacheControl, VK_TRUE);
  // Roadmap E10: now genuinely implemented (PrivateData.{h,cpp}), and must
  // agree with the dedicated `VK_EXT_private_data` struct case below.
  EXPECT_EQ(Features13.privateData, VK_TRUE);
  // Roadmap E11: now genuinely implemented (SPIRVToLLVMPatterns.cpp/
  // CanonicalizeStage.cpp convert OpDemoteToHelperInvocation to
  // feme.stage.demote), and must agree with the dedicated
  // `VK_EXT_shader_demote_to_helper_invocation` struct case below.
  EXPECT_EQ(Features13.shaderDemoteToHelperInvocation, VK_TRUE);
  // Roadmap E12: now genuinely implemented (SPIRVToLLVMPatterns.cpp
  // converts OpTerminateInvocation to an unconditional discard-and-return),
  // and must agree with the dedicated `VK_KHR_shader_terminate_invocation`
  // struct case below.
  EXPECT_EQ(Features13.shaderTerminateInvocation, VK_TRUE);
  // Roadmap E7: now genuinely implemented (Pipeline.cpp honors a chained
  // `VkPipelineShaderStageRequiredSubgroupSizeCreateInfo` and
  // `VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT`), and must
  // agree with the dedicated `VK_EXT_subgroup_size_control` struct case
  // below.
  EXPECT_EQ(Features13.subgroupSizeControl, VK_TRUE);
  EXPECT_EQ(Features13.computeFullSubgroups, VK_TRUE);
  // Roadmap E3: now genuinely implemented (CommandBuffer.cpp/Sync.cpp),
  // and must agree with the dedicated `VK_KHR_synchronization2` struct
  // case below.
  EXPECT_EQ(Features13.synchronization2, VK_TRUE);
  EXPECT_EQ(Features13.textureCompressionASTC_HDR, VK_FALSE);
  // Roadmap E13: now genuinely implemented
  // (WorkgroupGlobalVariablePattern/GroupSharedLayout::NeedsZeroInit), and
  // must agree with the dedicated
  // `VK_KHR_zero_initialize_workgroup_memory` struct case below.
  EXPECT_EQ(Features13.shaderZeroInitializeWorkgroupMemory, VK_TRUE);
  // Roadmap E8: now genuinely implemented (SPIRVToLLVMPatterns.cpp's
  // OpSDot/OpUDot/OpSUDot-family patterns), and must agree with the
  // dedicated `VK_KHR_shader_integer_dot_product` struct case below. This
  // does not raise any of the 36 `integerDotProduct*Accelerated` limit
  // bits (`Vulkan13PropertiesEnumerateEveryMandatoryLimitConservatively`
  // above): a real lowering exists, but it is an ordinary CPU multiply-add
  // sequence, not a hardware-accelerated one.
  EXPECT_EQ(Features13.shaderIntegerDotProduct, VK_TRUE);
  // Roadmap E4: now genuinely implemented (Buffer.cpp/Image.cpp), and must
  // agree with the dedicated `VK_KHR_maintenance4` struct case below.
  EXPECT_EQ(Features13.maintenance4, VK_TRUE);
}

TEST_F(
    PhysicalDeviceProperties2Test,
    SubgroupSizeControlIsAdvertisedThroughItsOwnDedicatedFeatureAndPropertyStructs) {
  // Roadmap E7: `VK_EXT_subgroup_size_control`'s own dedicated
  // feature/properties structs must agree with the aggregate
  // `VkPhysicalDeviceVulkan13Features`/`Properties` cases above, exactly
  // like `VK_KHR_maintenance4`'s own structs do.
  VkPhysicalDeviceSubgroupSizeControlFeatures SubgroupSizeControlFeatures{};
  SubgroupSizeControlFeatures.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &SubgroupSizeControlFeatures;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);
  EXPECT_EQ(SubgroupSizeControlFeatures.subgroupSizeControl, VK_TRUE);
  EXPECT_EQ(SubgroupSizeControlFeatures.computeFullSubgroups, VK_TRUE);

  VkPhysicalDeviceSubgroupSizeControlProperties SubgroupSizeControlProps{};
  SubgroupSizeControlProps.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES;

  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &SubgroupSizeControlProps;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);
  EXPECT_EQ(SubgroupSizeControlProps.minSubgroupSize, 4u);
  EXPECT_EQ(SubgroupSizeControlProps.maxSubgroupSize, 128u);
  EXPECT_EQ(SubgroupSizeControlProps.maxComputeWorkgroupSubgroups, 256u);
  EXPECT_EQ(SubgroupSizeControlProps.requiredSubgroupSizeStages,
            static_cast<VkShaderStageFlags>(VK_SHADER_STAGE_COMPUTE_BIT));

  VkPhysicalDeviceVulkan13Properties Props13{};
  Props13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES;
  Props2.pNext = &Props13;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);
  EXPECT_EQ(SubgroupSizeControlProps.minSubgroupSize, Props13.minSubgroupSize);
  EXPECT_EQ(SubgroupSizeControlProps.maxSubgroupSize, Props13.maxSubgroupSize);
  EXPECT_EQ(SubgroupSizeControlProps.maxComputeWorkgroupSubgroups,
            Props13.maxComputeWorkgroupSubgroups);
  EXPECT_EQ(SubgroupSizeControlProps.requiredSubgroupSizeStages,
            Props13.requiredSubgroupSizeStages);
}

TEST_F(
    PhysicalDeviceProperties2Test,
    InlineUniformBlockIsAdvertisedThroughItsOwnDedicatedFeatureAndPropertyStructs) {
  // Roadmap E14: `VK_EXT_inline_uniform_block`'s own dedicated
  // feature/properties structs must agree with the aggregate
  // `VkPhysicalDeviceVulkan13Features`/`Properties` cases above, exactly
  // like `VK_EXT_subgroup_size_control`'s own structs do.
  VkPhysicalDeviceInlineUniformBlockFeatures InlineUniformBlockFeatures{};
  InlineUniformBlockFeatures.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INLINE_UNIFORM_BLOCK_FEATURES;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &InlineUniformBlockFeatures;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);
  EXPECT_EQ(InlineUniformBlockFeatures.inlineUniformBlock, VK_TRUE);
  EXPECT_EQ(InlineUniformBlockFeatures
                .descriptorBindingInlineUniformBlockUpdateAfterBind,
            VK_TRUE);

  VkPhysicalDeviceInlineUniformBlockProperties InlineUniformBlockProps{};
  InlineUniformBlockProps.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INLINE_UNIFORM_BLOCK_PROPERTIES;

  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &InlineUniformBlockProps;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);
  EXPECT_EQ(InlineUniformBlockProps.maxInlineUniformBlockSize, 256u);
  EXPECT_EQ(InlineUniformBlockProps.maxPerStageDescriptorInlineUniformBlocks,
            4u);
  // Equal to the non-`UpdateAfterBind` field above, not `0`: per spec
  // these two are required limits independent of
  // `descriptorBindingInlineUniformBlockUpdateAfterBind` (see the
  // aggregate-struct test above).
  EXPECT_EQ(InlineUniformBlockProps
                .maxPerStageDescriptorUpdateAfterBindInlineUniformBlocks,
            4u);
  EXPECT_EQ(InlineUniformBlockProps.maxDescriptorSetInlineUniformBlocks, 4u);
  EXPECT_EQ(InlineUniformBlockProps
                .maxDescriptorSetUpdateAfterBindInlineUniformBlocks,
            4u);

  VkPhysicalDeviceVulkan13Properties Props13{};
  Props13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES;
  Props2.pNext = &Props13;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);
  EXPECT_EQ(InlineUniformBlockProps.maxInlineUniformBlockSize,
            Props13.maxInlineUniformBlockSize);
  EXPECT_EQ(InlineUniformBlockProps.maxPerStageDescriptorInlineUniformBlocks,
            Props13.maxPerStageDescriptorInlineUniformBlocks);
  EXPECT_EQ(InlineUniformBlockProps.maxDescriptorSetInlineUniformBlocks,
            Props13.maxDescriptorSetInlineUniformBlocks);
}

TEST_F(PhysicalDeviceProperties2Test,
       TexelBufferAlignmentIsAdvertisedThroughItsOwnDedicatedFeatureStruct) {
  // Roadmap E18: `VK_EXT_texel_buffer_alignment`'s own dedicated feature
  // struct is unconditionally `VK_TRUE` -- unlike every other row's
  // feature bit, this extension has no aggregate 1.3/1.4 feature-struct
  // field to agree with, since only its *properties* struct was promoted
  // to core 1.3.
  VkPhysicalDeviceTexelBufferAlignmentFeaturesEXT
      TexelBufferAlignmentFeatures{};
  TexelBufferAlignmentFeatures.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TEXEL_BUFFER_ALIGNMENT_FEATURES_EXT;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &TexelBufferAlignmentFeatures;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);
  EXPECT_EQ(TexelBufferAlignmentFeatures.texelBufferAlignment, VK_TRUE);
}

TEST_F(PhysicalDeviceProperties2Test,
       TexelBufferAlignmentIsAdvertisedThroughItsOwnDedicatedPropertyStruct) {
  // Roadmap E18: `VK_EXT_texel_buffer_alignment`'s own dedicated
  // properties struct must agree with the aggregate
  // `VkPhysicalDeviceVulkan13Properties` case above, exactly like
  // `VK_EXT_inline_uniform_block`'s own struct does.
  VkPhysicalDeviceTexelBufferAlignmentProperties TexelBufferAlignmentProps{};
  TexelBufferAlignmentProps.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TEXEL_BUFFER_ALIGNMENT_PROPERTIES;

  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &TexelBufferAlignmentProps;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);
  EXPECT_EQ(TexelBufferAlignmentProps.storageTexelBufferOffsetAlignmentBytes,
            256u);
  EXPECT_EQ(
      TexelBufferAlignmentProps.storageTexelBufferOffsetSingleTexelAlignment,
      VK_TRUE);
  EXPECT_EQ(TexelBufferAlignmentProps.uniformTexelBufferOffsetAlignmentBytes,
            256u);
  EXPECT_EQ(
      TexelBufferAlignmentProps.uniformTexelBufferOffsetSingleTexelAlignment,
      VK_TRUE);

  VkPhysicalDeviceVulkan13Properties Props13{};
  Props13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES;
  Props2.pNext = &Props13;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);
  EXPECT_EQ(TexelBufferAlignmentProps.storageTexelBufferOffsetAlignmentBytes,
            Props13.storageTexelBufferOffsetAlignmentBytes);
  EXPECT_EQ(
      TexelBufferAlignmentProps.storageTexelBufferOffsetSingleTexelAlignment,
      Props13.storageTexelBufferOffsetSingleTexelAlignment);
  EXPECT_EQ(TexelBufferAlignmentProps.uniformTexelBufferOffsetAlignmentBytes,
            Props13.uniformTexelBufferOffsetAlignmentBytes);
  EXPECT_EQ(
      TexelBufferAlignmentProps.uniformTexelBufferOffsetSingleTexelAlignment,
      Props13.uniformTexelBufferOffsetSingleTexelAlignment);
}

TEST_F(
    PhysicalDeviceProperties2Test,
    PipelineCreationCacheControlIsAdvertisedThroughItsOwnDedicatedFeatureStruct) {
  // Roadmap E9: `VK_EXT_pipeline_creation_cache_control`'s own dedicated
  // feature struct must agree with the aggregate
  // `VkPhysicalDeviceVulkan13Features` case above, exactly like
  // `VK_KHR_maintenance4`'s own struct does.
  VkPhysicalDevicePipelineCreationCacheControlFeatures CacheControlFeatures{};
  CacheControlFeatures.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &CacheControlFeatures;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);
  EXPECT_EQ(CacheControlFeatures.pipelineCreationCacheControl, VK_TRUE);
}

TEST_F(PhysicalDeviceProperties2Test,
       PrivateDataIsAdvertisedThroughItsOwnDedicatedFeatureStruct) {
  // Roadmap E10: `VK_EXT_private_data`'s own dedicated feature struct must
  // agree with the aggregate `VkPhysicalDeviceVulkan13Features` case above,
  // exactly like `VK_EXT_pipeline_creation_cache_control`'s own struct does.
  VkPhysicalDevicePrivateDataFeatures PrivateDataFeatures{};
  PrivateDataFeatures.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIVATE_DATA_FEATURES;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &PrivateDataFeatures;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);
  EXPECT_EQ(PrivateDataFeatures.privateData, VK_TRUE);
}

TEST_F(
    PhysicalDeviceProperties2Test,
    ShaderDemoteToHelperInvocationIsAdvertisedThroughItsOwnDedicatedFeatureStruct) {
  // Roadmap E11: `VK_EXT_shader_demote_to_helper_invocation`'s own dedicated
  // feature struct must agree with the aggregate
  // `VkPhysicalDeviceVulkan13Features` case above, exactly like
  // `VK_EXT_private_data`'s own struct does.
  VkPhysicalDeviceShaderDemoteToHelperInvocationFeatures DemoteFeatures{};
  DemoteFeatures.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &DemoteFeatures;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);
  EXPECT_EQ(DemoteFeatures.shaderDemoteToHelperInvocation, VK_TRUE);
}

TEST_F(
    PhysicalDeviceProperties2Test,
    ShaderTerminateInvocationIsAdvertisedThroughItsOwnDedicatedFeatureStruct) {
  // Roadmap E12: `VK_KHR_shader_terminate_invocation`'s own dedicated
  // feature struct must agree with the aggregate
  // `VkPhysicalDeviceVulkan13Features` case above, exactly like
  // `VK_EXT_shader_demote_to_helper_invocation`'s own struct does.
  VkPhysicalDeviceShaderTerminateInvocationFeatures TerminateFeatures{};
  TerminateFeatures.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_TERMINATE_INVOCATION_FEATURES;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &TerminateFeatures;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);
  EXPECT_EQ(TerminateFeatures.shaderTerminateInvocation, VK_TRUE);
}

TEST_F(
    PhysicalDeviceProperties2Test,
    ShaderZeroInitializeWorkgroupMemoryIsAdvertisedThroughItsOwnDedicatedFeatureStruct) {
  // Roadmap E13: `VK_KHR_zero_initialize_workgroup_memory`'s own dedicated
  // feature struct must agree with the aggregate
  // `VkPhysicalDeviceVulkan13Features` case above, exactly like
  // `VK_KHR_shader_terminate_invocation`'s own struct does.
  VkPhysicalDeviceZeroInitializeWorkgroupMemoryFeatures ZeroInitFeatures{};
  ZeroInitFeatures.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ZERO_INITIALIZE_WORKGROUP_MEMORY_FEATURES;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &ZeroInitFeatures;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);
  EXPECT_EQ(ZeroInitFeatures.shaderZeroInitializeWorkgroupMemory, VK_TRUE);
}

TEST_F(PhysicalDeviceProperties2Test,
       Synchronization2IsAdvertisedThroughItsOwnDedicatedFeatureStruct) {
  // Roadmap E3: `VK_KHR_synchronization2`'s own dedicated feature struct
  // must agree with the aggregate `VkPhysicalDeviceVulkan13Features` case
  // above, exactly like `VK_KHR_dynamic_rendering`'s own struct does for
  // `dynamicRendering`.
  VkPhysicalDeviceSynchronization2Features Sync2{};
  Sync2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &Sync2;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);

  EXPECT_EQ(Sync2.synchronization2, VK_TRUE);
}

TEST_F(
    PhysicalDeviceProperties2Test,
    Maintenance4IsAdvertisedThroughItsOwnDedicatedFeatureAndPropertyStructs) {
  // Roadmap E4: `VK_KHR_maintenance4`'s own dedicated feature/properties
  // structs must agree with the aggregate `VkPhysicalDeviceVulkan13
  // Features`/`Properties` cases above, exactly like `VK_KHR_
  // synchronization2`'s own structs do above.
  VkPhysicalDeviceMaintenance4Features Maintenance4Features{};
  Maintenance4Features.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &Maintenance4Features;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);
  EXPECT_EQ(Maintenance4Features.maintenance4, VK_TRUE);

  VkPhysicalDeviceMaintenance4Properties Maintenance4Props{};
  Maintenance4Props.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_PROPERTIES;

  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &Maintenance4Props;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);
  EXPECT_GE(Maintenance4Props.maxBufferSize, VkDeviceSize{1} << 30);

  VkPhysicalDeviceVulkan13Properties Props13{};
  Props13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES;
  Props2.pNext = &Props13;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);
  EXPECT_EQ(Maintenance4Props.maxBufferSize, Props13.maxBufferSize);
}

TEST_F(
    PhysicalDeviceProperties2Test,
    ShaderIntegerDotProductIsAdvertisedThroughItsOwnDedicatedFeatureAndPropertyStructs) {
  // Roadmap E8: `VK_KHR_shader_integer_dot_product`'s own dedicated
  // feature/properties structs must agree with the aggregate
  // `VkPhysicalDeviceVulkan13Features`/`Properties` cases above, exactly
  // like `VK_KHR_maintenance4`'s own structs do above. The feature bit is
  // genuinely `VK_TRUE` (a real `spirv`->`llvm` lowering exists), but
  // every `integerDotProduct*Accelerated` limit stays `VK_FALSE`: this CPU
  // target executes the lowering as an ordinary multiply-add sequence,
  // not a hardware-accelerated one, and a truthful "supported but not
  // accelerated" answer is fully conformant.
  VkPhysicalDeviceShaderIntegerDotProductFeatures DotProductFeatures{};
  DotProductFeatures.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &DotProductFeatures;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);
  EXPECT_EQ(DotProductFeatures.shaderIntegerDotProduct, VK_TRUE);

  VkPhysicalDeviceShaderIntegerDotProductProperties DotProductProps;
  std::memset(&DotProductProps, 0xAA, sizeof(DotProductProps));
  DotProductProps.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_PROPERTIES;
  DotProductProps.pNext = nullptr;

  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &DotProductProps;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);
  EXPECT_EQ(DotProductProps.integerDotProduct8BitUnsignedAccelerated, VK_FALSE);
  EXPECT_EQ(DotProductProps.integerDotProduct8BitSignedAccelerated, VK_FALSE);
  EXPECT_EQ(DotProductProps.integerDotProduct8BitMixedSignednessAccelerated,
            VK_FALSE);
  EXPECT_EQ(DotProductProps.integerDotProduct4x8BitPackedUnsignedAccelerated,
            VK_FALSE);
  EXPECT_EQ(DotProductProps.integerDotProduct4x8BitPackedSignedAccelerated,
            VK_FALSE);
  EXPECT_EQ(
      DotProductProps.integerDotProduct4x8BitPackedMixedSignednessAccelerated,
      VK_FALSE);
  EXPECT_EQ(DotProductProps.integerDotProduct16BitUnsignedAccelerated,
            VK_FALSE);
  EXPECT_EQ(DotProductProps.integerDotProduct16BitSignedAccelerated, VK_FALSE);
  EXPECT_EQ(DotProductProps.integerDotProduct16BitMixedSignednessAccelerated,
            VK_FALSE);
  EXPECT_EQ(DotProductProps.integerDotProduct32BitUnsignedAccelerated,
            VK_FALSE);
  EXPECT_EQ(DotProductProps.integerDotProduct32BitSignedAccelerated, VK_FALSE);
  EXPECT_EQ(DotProductProps.integerDotProduct32BitMixedSignednessAccelerated,
            VK_FALSE);
  EXPECT_EQ(DotProductProps.integerDotProduct64BitUnsignedAccelerated,
            VK_FALSE);
  EXPECT_EQ(DotProductProps.integerDotProduct64BitSignedAccelerated, VK_FALSE);
  EXPECT_EQ(DotProductProps.integerDotProduct64BitMixedSignednessAccelerated,
            VK_FALSE);
  EXPECT_EQ(DotProductProps
                .integerDotProductAccumulatingSaturating8BitUnsignedAccelerated,
            VK_FALSE);
  EXPECT_EQ(DotProductProps
                .integerDotProductAccumulatingSaturating8BitSignedAccelerated,
            VK_FALSE);
  EXPECT_EQ(
      DotProductProps
          .integerDotProductAccumulatingSaturating8BitMixedSignednessAccelerated,
      VK_FALSE);
  EXPECT_EQ(
      DotProductProps
          .integerDotProductAccumulatingSaturating4x8BitPackedUnsignedAccelerated,
      VK_FALSE);
  EXPECT_EQ(
      DotProductProps
          .integerDotProductAccumulatingSaturating4x8BitPackedSignedAccelerated,
      VK_FALSE);
  EXPECT_EQ(
      DotProductProps
          .integerDotProductAccumulatingSaturating4x8BitPackedMixedSignednessAccelerated,
      VK_FALSE);
  EXPECT_EQ(
      DotProductProps
          .integerDotProductAccumulatingSaturating16BitUnsignedAccelerated,
      VK_FALSE);
  EXPECT_EQ(DotProductProps
                .integerDotProductAccumulatingSaturating16BitSignedAccelerated,
            VK_FALSE);
  EXPECT_EQ(
      DotProductProps
          .integerDotProductAccumulatingSaturating16BitMixedSignednessAccelerated,
      VK_FALSE);
  EXPECT_EQ(
      DotProductProps
          .integerDotProductAccumulatingSaturating32BitUnsignedAccelerated,
      VK_FALSE);
  EXPECT_EQ(DotProductProps
                .integerDotProductAccumulatingSaturating32BitSignedAccelerated,
            VK_FALSE);
  EXPECT_EQ(
      DotProductProps
          .integerDotProductAccumulatingSaturating32BitMixedSignednessAccelerated,
      VK_FALSE);
  EXPECT_EQ(
      DotProductProps
          .integerDotProductAccumulatingSaturating64BitUnsignedAccelerated,
      VK_FALSE);
  EXPECT_EQ(DotProductProps
                .integerDotProductAccumulatingSaturating64BitSignedAccelerated,
            VK_FALSE);
  EXPECT_EQ(
      DotProductProps
          .integerDotProductAccumulatingSaturating64BitMixedSignednessAccelerated,
      VK_FALSE);
}

TEST_F(PhysicalDeviceProperties2Test,
       Maintenance5IsAdvertisedThroughAggregateVulkan14Features) {
  // Roadmap E5: `VkPhysicalDeviceVulkan14Features.maintenance5` must agree
  // with the dedicated `VK_KHR_maintenance5` struct case below it -- every
  // other 1.4 bit remains an explicit `VK_FALSE`, pre-filled with a
  // non-zero pattern first (the same unwritten-field guard
  // `MultiviewFeaturesReportMultiviewTrueAmplificationFalse` below uses) so
  // each one is verified rather than merely a pre-existing zero.
  VkPhysicalDeviceVulkan14Features Features14;
  std::memset(&Features14, 0xAA, sizeof(Features14));
  Features14.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES;
  Features14.pNext = nullptr;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &Features14;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);

  // Roadmap F1: now genuinely implemented (a full, mandatory priority list
  // reported for every queue family through `VkQueueFamilyGlobalPriority
  // Properties`), and must agree with the dedicated
  // `VkPhysicalDeviceGlobalPriorityQueryFeatures` struct case below.
  EXPECT_EQ(Features14.globalPriorityQuery, VK_TRUE);
  // Roadmap F2: `spirv.GroupNonUniformRotateKHR` now converts
  // (SPIRVToLLVMPatterns.cpp's `RotateConversionPattern`), covering both
  // forms with the same pattern, and must agree with the dedicated
  // `VkPhysicalDeviceShaderSubgroupRotateFeatures` struct case below.
  EXPECT_EQ(Features14.shaderSubgroupRotate, VK_TRUE);
  EXPECT_EQ(Features14.shaderSubgroupRotateClustered, VK_TRUE);
  EXPECT_EQ(Features14.shaderFloatControls2, VK_TRUE);
  // Roadmap F4: `spirv.KHR.AssumeTrue`/`spirv.KHR.Expect` now convert
  // (SPIRVToLLVMPatterns.cpp's `AssumeTrueConversionPattern`/
  // `ExpectConversionPattern`), and must agree with the dedicated
  // `VkPhysicalDeviceShaderExpectAssumeFeatures` struct case below.
  EXPECT_EQ(Features14.shaderExpectAssume, VK_TRUE);
  // Roadmap F5: `VkPipelineRasterizationLineStateCreateInfoKHR` now
  // translates (`GraphicsPipeline.cpp`) and `feme::graphics::executeDraws`
  // implements all three line styles plus stippling (Executor.cpp), and
  // must agree with the dedicated
  // `VkPhysicalDeviceLineRasterizationFeaturesKHR` struct case below.
  EXPECT_EQ(Features14.rectangularLines, VK_TRUE);
  EXPECT_EQ(Features14.bresenhamLines, VK_TRUE);
  EXPECT_EQ(Features14.smoothLines, VK_TRUE);
  EXPECT_EQ(Features14.stippledRectangularLines, VK_TRUE);
  EXPECT_EQ(Features14.stippledBresenhamLines, VK_TRUE);
  EXPECT_EQ(Features14.stippledSmoothLines, VK_TRUE);
  // Roadmap F6: `VkPipelineVertexInputDivisorStateCreateInfo`'s per-binding
  // divisor is now honored (`GraphicsPipeline.cpp`'s `translateVertexInput`,
  // Executor.cpp's fetch-index formula), and must agree with the dedicated
  // `VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR` struct case below.
  EXPECT_EQ(Features14.vertexAttributeInstanceRateDivisor, VK_TRUE);
  EXPECT_EQ(Features14.vertexAttributeInstanceRateZeroDivisor, VK_TRUE);
  // Roadmap F7: `vkCmdBindIndexBuffer`'s index read (CommandBuffer.cpp) and
  // the executor's fetch (Executor.cpp) both gained an 8-bit case, and must
  // agree with the dedicated `VkPhysicalDeviceIndexTypeUint8FeaturesKHR`
  // struct case below.
  EXPECT_EQ(Features14.indexTypeUint8, VK_TRUE);
  // Roadmap F8a: `feme::spirv::SubpassLoadPattern`/FragmentWrapper.cpp's
  // `lowerFragmentSubpassLoad` give a fragment shader's `subpassInput`
  // local read real pixels, and must agree with the dedicated
  // `VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR` struct case
  // below.
  EXPECT_EQ(Features14.dynamicRenderingLocalRead, VK_TRUE);
  // Roadmap E5: now genuinely implemented (RenderPass.cpp/
  // CommandBuffer.cpp/Format.cpp), and must agree with the dedicated
  // `VK_KHR_maintenance5` struct case below.
  EXPECT_EQ(Features14.maintenance5, VK_TRUE);
  // Roadmap E6: now genuinely implemented (vkCmdBindDescriptorSets2/
  // vkCmdPushConstants2 in CommandBuffer.cpp), and must agree with the
  // dedicated `VK_KHR_maintenance6` struct case below.
  EXPECT_EQ(Features14.maintenance6, VK_TRUE);
  // Roadmap F9: `vkCmdBindPipeline` (CommandBuffer.cpp) now honors
  // `VK_PIPELINE_CREATE_PROTECTED_ACCESS_ONLY_BIT`/`VK_PIPELINE_CREATE_
  // NO_PROTECTED_ACCESS_BIT`, and must agree with the dedicated
  // `VkPhysicalDevicePipelineProtectedAccessFeatures` struct case below.
  EXPECT_EQ(Features14.pipelineProtectedAccess, VK_TRUE);
  // Roadmap F10: `VkPipelineRobustnessCreateInfo` now accepted/validated
  // at both compute and graphics pipeline creation, and must agree with
  // the dedicated `VkPhysicalDevicePipelineRobustnessFeatures` struct case
  // below.
  EXPECT_EQ(Features14.pipelineRobustness, VK_TRUE);
  // Roadmap F11: `vkCopyMemoryToImage`/`vkCopyImageToMemory`/
  // `vkCopyImageToImage`/`vkTransitionImageLayout` (HostImageCopy.cpp) are
  // now implemented, and must agree with the dedicated
  // `VkPhysicalDeviceHostImageCopyFeatures` struct case below.
  EXPECT_EQ(Features14.hostImageCopy, VK_TRUE);
  // Roadmap F12: `vkCmdPushDescriptorSet`/`vkCmdPushDescriptorSetWith
  // Template` (CommandBuffer.cpp) are now implemented; unlike the fields
  // above, `pushDescriptor` has no dedicated features struct of its own to
  // agree with (see `EntryPoints.cpp`'s own comment) -- only the dedicated
  // `VkPhysicalDevicePushDescriptorProperties` limit struct exists.
  EXPECT_EQ(Features14.pushDescriptor, VK_TRUE);
}

TEST_F(
    PhysicalDeviceProperties2Test,
    Maintenance5IsAdvertisedThroughItsOwnDedicatedFeatureAndPropertyStructs) {
  // Roadmap E5: `VK_KHR_maintenance5`'s own dedicated feature/properties
  // structs must agree with the aggregate `VkPhysicalDeviceVulkan14
  // Features`/`Properties` cases above, exactly like `VK_KHR_maintenance4`'s
  // own structs do for the 1.3 aggregate.
  VkPhysicalDeviceMaintenance5FeaturesKHR Maintenance5Features{};
  Maintenance5Features.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &Maintenance5Features;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);
  EXPECT_EQ(Maintenance5Features.maintenance5, VK_TRUE);

  // None of `VkPhysicalDeviceMaintenance5PropertiesKHR`'s fixed-function
  // rasterizer guarantees are verified for this software rasterizer yet,
  // matching the aggregate `VkPhysicalDeviceVulkan14Properties` case.
  VkPhysicalDeviceMaintenance5PropertiesKHR Maintenance5Props{};
  Maintenance5Props.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_PROPERTIES_KHR;

  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &Maintenance5Props;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);
  EXPECT_EQ(
      Maintenance5Props.earlyFragmentMultisampleCoverageAfterSampleCounting,
      VK_FALSE);
  EXPECT_EQ(Maintenance5Props.earlyFragmentSampleMaskTestBeforeSampleCounting,
            VK_FALSE);
  EXPECT_EQ(Maintenance5Props.depthStencilSwizzleOneSupport, VK_FALSE);
  EXPECT_EQ(Maintenance5Props.polygonModePointSize, VK_FALSE);
  // (roadmap L333) Agrees with the aggregate 1.4 properties test above.
  EXPECT_EQ(Maintenance5Props.nonStrictSinglePixelWideLinesUseParallelogram,
            VK_TRUE);
  EXPECT_EQ(Maintenance5Props.nonStrictWideLinesUseParallelogram, VK_TRUE);
}

TEST_F(PhysicalDeviceProperties2Test,
       Maintenance6IsAdvertisedThroughItsOwnDedicatedFeatureStruct) {
  // Roadmap E6: `VK_KHR_maintenance6`'s own dedicated feature struct must
  // agree with the aggregate `VkPhysicalDeviceVulkan14Features` case above,
  // exactly like `VK_KHR_maintenance5`'s own struct does.
  VkPhysicalDeviceMaintenance6Features Maintenance6Features{};
  Maintenance6Features.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_6_FEATURES;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &Maintenance6Features;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);
  EXPECT_EQ(Maintenance6Features.maintenance6, VK_TRUE);
}

TEST_F(PhysicalDeviceProperties2Test,
       GlobalPriorityQueryIsAdvertisedThroughItsOwnDedicatedFeatureStruct) {
  // Roadmap F1: `VK_KHR_global_priority`'s own dedicated feature struct
  // must agree with the aggregate `VkPhysicalDeviceVulkan14Features` case
  // above, exactly like `VK_KHR_maintenance6`'s own struct does.
  VkPhysicalDeviceGlobalPriorityQueryFeatures GlobalPriorityQueryFeatures{};
  GlobalPriorityQueryFeatures.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GLOBAL_PRIORITY_QUERY_FEATURES;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &GlobalPriorityQueryFeatures;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);
  EXPECT_EQ(GlobalPriorityQueryFeatures.globalPriorityQuery, VK_TRUE);
}

TEST_F(PhysicalDeviceProperties2Test,
       ShaderSubgroupRotateIsAdvertisedThroughItsOwnDedicatedFeatureStruct) {
  // Roadmap F2: `VK_KHR_shader_subgroup_rotate`'s own dedicated feature
  // struct must agree with the aggregate `VkPhysicalDeviceVulkan14Features`
  // case above, exactly like `VK_KHR_global_priority`'s own struct does.
  VkPhysicalDeviceShaderSubgroupRotateFeatures ShaderSubgroupRotateFeatures{};
  ShaderSubgroupRotateFeatures.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_ROTATE_FEATURES;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &ShaderSubgroupRotateFeatures;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);
  EXPECT_EQ(ShaderSubgroupRotateFeatures.shaderSubgroupRotate, VK_TRUE);
  EXPECT_EQ(ShaderSubgroupRotateFeatures.shaderSubgroupRotateClustered,
            VK_TRUE);
}

TEST_F(PhysicalDeviceProperties2Test,
       ShaderExpectAssumeIsAdvertisedThroughItsOwnDedicatedFeatureStruct) {
  // Roadmap F4: `VK_KHR_shader_expect_assume`'s own dedicated feature
  // struct must agree with the aggregate `VkPhysicalDeviceVulkan14Features`
  // case above, exactly like `VK_KHR_shader_subgroup_rotate`'s own struct
  // does.
  VkPhysicalDeviceShaderExpectAssumeFeatures ShaderExpectAssumeFeatures{};
  ShaderExpectAssumeFeatures.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_EXPECT_ASSUME_FEATURES;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &ShaderExpectAssumeFeatures;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);
  EXPECT_EQ(ShaderExpectAssumeFeatures.shaderExpectAssume, VK_TRUE);
}

TEST_F(PhysicalDeviceProperties2Test,
       LineRasterizationIsAdvertisedThroughItsOwnDedicatedStructs) {
  // Roadmap F5: `VK_KHR_line_rasterization`'s own dedicated feature and
  // properties structs must agree with the aggregate
  // `VkPhysicalDeviceVulkan14Features`/`...Vulkan14Properties` cases
  // above, exactly like `VK_KHR_shader_expect_assume`'s own structs do.
  VkPhysicalDeviceLineRasterizationFeaturesKHR LineFeatures{};
  LineFeatures.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_FEATURES_KHR;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &LineFeatures;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);
  EXPECT_EQ(LineFeatures.rectangularLines, VK_TRUE);
  EXPECT_EQ(LineFeatures.bresenhamLines, VK_TRUE);
  EXPECT_EQ(LineFeatures.smoothLines, VK_TRUE);
  EXPECT_EQ(LineFeatures.stippledRectangularLines, VK_TRUE);
  EXPECT_EQ(LineFeatures.stippledBresenhamLines, VK_TRUE);
  EXPECT_EQ(LineFeatures.stippledSmoothLines, VK_TRUE);

  VkPhysicalDeviceLineRasterizationPropertiesKHR LineProperties{};
  LineProperties.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_PROPERTIES_KHR;

  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &LineProperties;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);
  EXPECT_EQ(LineProperties.lineSubPixelPrecisionBits, 8u);
}

TEST_F(PhysicalDeviceProperties2Test,
       VertexAttributeDivisorIsAdvertisedThroughItsOwnDedicatedStructs) {
  // Roadmap F6: `VK_KHR_vertex_attribute_divisor`'s own dedicated feature
  // and properties structs must agree with the aggregate
  // `VkPhysicalDeviceVulkan14Features`/`...Vulkan14Properties` cases above,
  // exactly like `VK_KHR_line_rasterization`'s own structs do.
  VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR DivisorFeatures{};
  DivisorFeatures.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_KHR;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &DivisorFeatures;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);
  EXPECT_EQ(DivisorFeatures.vertexAttributeInstanceRateDivisor, VK_TRUE);
  EXPECT_EQ(DivisorFeatures.vertexAttributeInstanceRateZeroDivisor, VK_TRUE);

  VkPhysicalDeviceVertexAttributeDivisorPropertiesKHR DivisorProperties{};
  DivisorProperties.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_KHR;

  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &DivisorProperties;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);
  EXPECT_EQ(DivisorProperties.maxVertexAttribDivisor, 0xFFFFFFFFu);
  EXPECT_EQ(DivisorProperties.supportsNonZeroFirstInstance, VK_TRUE);
}

TEST_F(PhysicalDeviceProperties2Test,
       IndexTypeUint8IsAdvertisedThroughItsOwnDedicatedFeatureStruct) {
  // Roadmap F7: `VK_KHR_index_type_uint8`'s own dedicated feature struct
  // must agree with the aggregate `VkPhysicalDeviceVulkan14Features` case
  // above, exactly like `VK_KHR_vertex_attribute_divisor`'s own struct does.
  VkPhysicalDeviceIndexTypeUint8FeaturesKHR IndexTypeUint8Features{};
  IndexTypeUint8Features.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INDEX_TYPE_UINT8_FEATURES_KHR;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &IndexTypeUint8Features;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);
  EXPECT_EQ(IndexTypeUint8Features.indexTypeUint8, VK_TRUE);
}

TEST_F(
    PhysicalDeviceProperties2Test,
    DynamicRenderingLocalReadIsAdvertisedThroughItsOwnDedicatedFeatureStruct) {
  // Roadmap F8a: `VK_KHR_dynamic_rendering_local_read`'s own dedicated
  // feature struct must agree with the aggregate
  // `VkPhysicalDeviceVulkan14Features` case above, exactly like
  // `VK_KHR_index_type_uint8`'s own struct does.
  VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR LocalReadFeatures{};
  LocalReadFeatures.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES_KHR;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &LocalReadFeatures;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);
  EXPECT_EQ(LocalReadFeatures.dynamicRenderingLocalRead, VK_TRUE);
}

TEST_F(PhysicalDeviceProperties2Test,
       EveryQueueFamilyReportsTheFullMandatoryGlobalPriorityList) {
  // Roadmap F1: this ICD has one worker pool with no real OS-level
  // scheduling priority, so every queue family reports every priority
  // level the spec defines as supported, sorted ascending -- the same
  // "single logical queue, narrowed by capability flags only" precedent
  // roadmap C7 set for `queueFlags` applies equally here: there is no real
  // per-priority distinction for this executor to narrow.
  uint32_t Count = 0;
  vkGetPhysicalDeviceQueueFamilyProperties2(Physical, &Count, nullptr);
  ASSERT_EQ(Count, PhysicalDeviceInfo::NumQueueFamilies);

  std::vector<VkQueueFamilyGlobalPriorityProperties> Priorities(Count);
  std::vector<VkQueueFamilyProperties2> Families(Count);
  for (uint32_t I = 0; I < Count; ++I) {
    Priorities[I].sType =
        VK_STRUCTURE_TYPE_QUEUE_FAMILY_GLOBAL_PRIORITY_PROPERTIES;
    Priorities[I].pNext = nullptr;
    Families[I].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2;
    Families[I].pNext = &Priorities[I];
  }
  vkGetPhysicalDeviceQueueFamilyProperties2(Physical, &Count, Families.data());

  for (uint32_t I = 0; I < Count; ++I) {
    ASSERT_EQ(Priorities[I].priorityCount, 4u);
    EXPECT_EQ(Priorities[I].priorities[0], VK_QUEUE_GLOBAL_PRIORITY_LOW);
    EXPECT_EQ(Priorities[I].priorities[1], VK_QUEUE_GLOBAL_PRIORITY_MEDIUM);
    EXPECT_EQ(Priorities[I].priorities[2], VK_QUEUE_GLOBAL_PRIORITY_HIGH);
    EXPECT_EQ(Priorities[I].priorities[3], VK_QUEUE_GLOBAL_PRIORITY_REALTIME);
  }
}

TEST_F(PhysicalDeviceProperties2Test,
       Maintenance6PropertiesReportARealCombinedImageSamplerCount) {
  // Roadmap E6: `VK_KHR_maintenance6`'s own dedicated properties struct
  // must agree with the aggregate `VkPhysicalDeviceVulkan14Properties`
  // case above. `maxCombinedImageSamplerDescriptorCount` is a real value
  // (1, since this ICD supports no multi-planar/YCbCr samplers); the other
  // two fields describe unrelated, still-unimplemented fixed-function
  // guarantees and stay `VK_FALSE`.
  VkPhysicalDeviceMaintenance6Properties Maintenance6Props{};
  Maintenance6Props.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_6_PROPERTIES;

  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &Maintenance6Props;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);
  EXPECT_EQ(Maintenance6Props.blockTexelViewCompatibleMultipleLayers, VK_FALSE);
  EXPECT_EQ(Maintenance6Props.maxCombinedImageSamplerDescriptorCount, 1u);
  EXPECT_EQ(Maintenance6Props.fragmentShadingRateClampCombinerInputs, VK_FALSE);

  VkPhysicalDeviceVulkan14Properties Props14{};
  Props14.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_PROPERTIES;
  Props2.pNext = &Props14;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);
  EXPECT_EQ(Maintenance6Props.maxCombinedImageSamplerDescriptorCount,
            Props14.maxCombinedImageSamplerDescriptorCount);
}

TEST_F(PhysicalDeviceProperties2Test,
       PipelineRobustnessIsAdvertisedThroughItsOwnDedicatedFeatureStruct) {
  // Roadmap F10: `VK_EXT_pipeline_robustness`'s own dedicated feature
  // struct must agree with the aggregate `VkPhysicalDeviceVulkan14Features`
  // case, exactly like `VK_KHR_global_priority`'s own struct does.
  VkPhysicalDevicePipelineRobustnessFeatures PipelineRobustnessFeatures{};
  PipelineRobustnessFeatures.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_ROBUSTNESS_FEATURES;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &PipelineRobustnessFeatures;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);
  EXPECT_EQ(PipelineRobustnessFeatures.pipelineRobustness, VK_TRUE);
}

TEST_F(PhysicalDeviceProperties2Test,
       PipelineRobustnessPropertiesReportRealDefaultBehaviors) {
  // Roadmap F10: `VK_EXT_pipeline_robustness`'s own dedicated properties
  // struct must agree with the aggregate `VkPhysicalDeviceVulkan14Properties`
  // case above, exactly like `VK_KHR_maintenance6`'s own struct does. Every
  // field is a real, non-`..._DEVICE_DEFAULT` value describing this
  // device's actual out-of-bounds behavior with no robustness feature
  // enabled (see EntryPoints.cpp's own comment for why `..._ROBUST_BUFFER_
  // ACCESS`/`..._ROBUST_IMAGE_ACCESS` rather than their stronger `..._2`
  // siblings).
  VkPhysicalDevicePipelineRobustnessProperties PipelineRobustnessProps{};
  PipelineRobustnessProps.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_ROBUSTNESS_PROPERTIES;

  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &PipelineRobustnessProps;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);
  EXPECT_EQ(PipelineRobustnessProps.defaultRobustnessStorageBuffers,
            VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS);
  EXPECT_EQ(PipelineRobustnessProps.defaultRobustnessUniformBuffers,
            VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS);
  EXPECT_EQ(PipelineRobustnessProps.defaultRobustnessVertexInputs,
            VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS);
  EXPECT_EQ(PipelineRobustnessProps.defaultRobustnessImages,
            VK_PIPELINE_ROBUSTNESS_IMAGE_BEHAVIOR_ROBUST_IMAGE_ACCESS);

  VkPhysicalDeviceVulkan14Properties Props14{};
  Props14.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_PROPERTIES;
  Props2.pNext = &Props14;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);
  EXPECT_EQ(PipelineRobustnessProps.defaultRobustnessStorageBuffers,
            Props14.defaultRobustnessStorageBuffers);
  EXPECT_EQ(PipelineRobustnessProps.defaultRobustnessUniformBuffers,
            Props14.defaultRobustnessUniformBuffers);
  EXPECT_EQ(PipelineRobustnessProps.defaultRobustnessVertexInputs,
            Props14.defaultRobustnessVertexInputs);
  EXPECT_EQ(PipelineRobustnessProps.defaultRobustnessImages,
            Props14.defaultRobustnessImages);
}

TEST_F(PhysicalDeviceProperties2Test,
       HostImageCopyIsAdvertisedThroughItsOwnDedicatedFeatureStruct) {
  // Roadmap F11: `VK_EXT_host_image_copy`'s own dedicated feature struct
  // must agree with the aggregate `VkPhysicalDeviceVulkan14Features` case,
  // exactly like `VK_EXT_pipeline_robustness`'s own struct does.
  VkPhysicalDeviceHostImageCopyFeatures HostImageCopyFeatures{};
  HostImageCopyFeatures.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_FEATURES;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &HostImageCopyFeatures;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);
  EXPECT_EQ(HostImageCopyFeatures.hostImageCopy, VK_TRUE);
}

TEST_F(PhysicalDeviceProperties2Test,
       HostImageCopyPropertiesReportSupportedLayoutsAndRealDefaults) {
  // Roadmap F11: `VK_EXT_host_image_copy`'s own dedicated properties struct
  // must agree with the aggregate `VkPhysicalDeviceVulkan14Properties` case
  // above, exactly like `VK_EXT_pipeline_robustness`'s own struct does.
  VkPhysicalDeviceHostImageCopyProperties HostImageCopyProps{};
  HostImageCopyProps.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_PROPERTIES;

  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &HostImageCopyProps;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);
  ASSERT_EQ(HostImageCopyProps.copySrcLayoutCount, 2u);
  ASSERT_NE(HostImageCopyProps.pCopySrcLayouts, nullptr);
  EXPECT_EQ(HostImageCopyProps.pCopySrcLayouts[0], VK_IMAGE_LAYOUT_GENERAL);
  EXPECT_EQ(HostImageCopyProps.pCopySrcLayouts[1],
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
  ASSERT_EQ(HostImageCopyProps.copyDstLayoutCount, 2u);
  ASSERT_NE(HostImageCopyProps.pCopyDstLayouts, nullptr);
  EXPECT_EQ(HostImageCopyProps.pCopyDstLayouts[0], VK_IMAGE_LAYOUT_GENERAL);
  EXPECT_EQ(HostImageCopyProps.pCopyDstLayouts[1],
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
  // This ICD has exactly one memory type, so an image created with or
  // without `VK_IMAGE_CREATE_HOST_IMAGE_COPY_BIT` always has identical
  // memory type requirements.
  EXPECT_EQ(HostImageCopyProps.identicalMemoryTypeRequirements, VK_TRUE);
  uint8_t ZeroUUID[VK_UUID_SIZE] = {};
  EXPECT_NE(std::memcmp(HostImageCopyProps.optimalTilingLayoutUUID, ZeroUUID,
                        VK_UUID_SIZE),
            0);

  VkPhysicalDeviceVulkan14Properties Props14{};
  Props14.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_PROPERTIES;
  Props2.pNext = &Props14;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);
  EXPECT_EQ(HostImageCopyProps.copySrcLayoutCount, Props14.copySrcLayoutCount);
  EXPECT_EQ(HostImageCopyProps.pCopySrcLayouts, Props14.pCopySrcLayouts);
  EXPECT_EQ(HostImageCopyProps.copyDstLayoutCount, Props14.copyDstLayoutCount);
  EXPECT_EQ(HostImageCopyProps.pCopyDstLayouts, Props14.pCopyDstLayouts);
  EXPECT_EQ(std::memcmp(HostImageCopyProps.optimalTilingLayoutUUID,
                        Props14.optimalTilingLayoutUUID, VK_UUID_SIZE),
            0);
  EXPECT_EQ(HostImageCopyProps.identicalMemoryTypeRequirements,
            Props14.identicalMemoryTypeRequirements);
}

TEST_F(PhysicalDeviceProperties2Test,
       PushDescriptorPropertiesReportTheMandatoryMinimum) {
  // Roadmap F12: `VK_KHR_push_descriptor`'s own dedicated properties
  // struct must agree with the aggregate `VkPhysicalDeviceVulkan14Properties`
  // case above, exactly like `VK_EXT_host_image_copy`'s own struct does.
  VkPhysicalDevicePushDescriptorProperties PushDescriptorProps{};
  PushDescriptorProps.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES;

  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &PushDescriptorProps;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);
  // 32 is the spec-mandated minimum `maxPushDescriptors`; this ICD's push
  // descriptor set is an ordinary `DescriptorSet` with no smaller heap of
  // its own to cap it further, so the minimum is also the real value.
  EXPECT_EQ(PushDescriptorProps.maxPushDescriptors, 32u);

  VkPhysicalDeviceVulkan14Properties Props14{};
  Props14.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_PROPERTIES;
  Props2.pNext = &Props14;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);
  EXPECT_EQ(PushDescriptorProps.maxPushDescriptors, Props14.maxPushDescriptors);
}

TEST_F(PhysicalDeviceProperties2Test,
       MultiviewFeaturesReportMultiviewTrueAmplificationFalse) {
  // Roadmap H2/H5e: `multiview`/`multiviewGeometryShader` are now real
  // (layered rendering/multiview, `RenderPass.cpp`/`CommandBuffer.cpp`;
  // geometry stages, `GraphicsPipeline.cpp`) and reported `VK_TRUE`;
  // `multiviewTessellationShader` stays an explicit `VK_FALSE` -- guarded
  // here by pre-filling with a non-zero pattern before the call, the same
  // pattern `dEQP-VK.api.info.vulkan1p2.features`/`multiview_features` use
  // to catch an unwritten field -- since no tessellation-evaluation
  // stage's own multiview interaction has been independently verified yet
  // (roadmap H4's own remaining rows).
  VkPhysicalDeviceMultiviewFeatures Multiview;
  std::memset(&Multiview, 0xAA, sizeof(Multiview));
  Multiview.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES;
  Multiview.pNext = nullptr;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &Multiview;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);

  EXPECT_EQ(Multiview.multiview, VK_TRUE);
  EXPECT_EQ(Multiview.multiviewGeometryShader, VK_TRUE);
  EXPECT_EQ(Multiview.multiviewTessellationShader, VK_FALSE);
}

TEST_F(PhysicalDeviceProperties2Test,
       IdPropertiesMatchPromotedVulkan11Properties) {
  // Roadmap C6: closing this promoted-struct disagreement was a
  // prerequisite for `vulkan1p2.property_extensions_consistency` (see
  // EntryPoints.cpp's `VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES`
  // case comment).
  VkPhysicalDeviceIDProperties IdProps{};
  IdProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
  VkPhysicalDeviceVulkan11Properties Props11{};
  Props11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES;
  IdProps.pNext = &Props11;

  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &IdProps;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);

  EXPECT_EQ(std::memcmp(IdProps.deviceUUID, Props11.deviceUUID, VK_UUID_SIZE),
            0);
  EXPECT_EQ(std::memcmp(IdProps.driverUUID, Props11.driverUUID, VK_UUID_SIZE),
            0);
  EXPECT_EQ(IdProps.deviceLUIDValid, Props11.deviceLUIDValid);
  EXPECT_EQ(IdProps.deviceLUIDValid, VK_FALSE);
}

TEST_F(PhysicalDeviceProperties2Test,
       GraphicsPipelineLibraryIsImplementedAndAdvertised) {
  // Roadmap H29b/H29c: `vkCreateGraphicsPipelines` now recognizes
  // `VK_PIPELINE_CREATE_LIBRARY_BIT_KHR` (building a real
  // `GraphicsPipelineLibrary` object, H29b) and links one or more such
  // libraries named by a chained `VkPipelineLibraryCreateInfoKHR::
  // pLibraries` on a non-library call into one complete, executable
  // pipeline through the existing `compileGraphicsPipeline` (H29c), so
  // `graphicsPipelineLibrary` is genuinely advertised now -- see
  // `GraphicsPipelineTest.cpp`'s own link-time-merge tests for the real
  // pipeline-creation coverage.
  VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT GplFeatures{};
  GplFeatures.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &GplFeatures;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);
  EXPECT_EQ(GplFeatures.graphicsPipelineLibrary, VK_TRUE);

  // `graphicsPipelineLibraryFastLinking` stays false: this CPU-emulated
  // ICD's own "link" is a full `compileGraphicsPipeline` recompile of the
  // merged state, not a genuinely cheaper path.
  // (Roadmap L97) `graphicsPipelineLibraryIndependentInterpolationDecoration`
  // is VK_TRUE: since that same full-recompile "link" always sees every
  // linked stage's own SPIR-V module together before computing any
  // `SignatureElement`'s interpolation mode, a mismatched Flat/
  // NoPerspective decoration between independently-compiled
  // pipeline-library stages behaves identically to the same mismatch in
  // a monolithic pipeline -- there is no code path here that could regress
  // by depending on which construction type produced the pipeline.
  VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT GplProps{};
  GplProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_PROPERTIES_EXT;

  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &GplProps;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);
  EXPECT_EQ(GplProps.graphicsPipelineLibraryFastLinking, VK_FALSE);
  EXPECT_EQ(GplProps.graphicsPipelineLibraryIndependentInterpolationDecoration,
            VK_TRUE);

  bool FoundGpl = false;
  bool FoundPipelineLibrary = false;
  for (const VkExtensionProperties &Extension :
       feme::vulkan::getSupportedDeviceExtensions()) {
    if (std::strcmp(Extension.extensionName,
                    VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME) == 0)
      FoundGpl = true;
    if (std::strcmp(Extension.extensionName,
                    VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME) == 0)
      FoundPipelineLibrary = true;
  }
  EXPECT_TRUE(FoundGpl);
  // (roadmap H29c) `VK_KHR_pipeline_library` is `VK_EXT_graphics_pipeline_
  // library`'s own required dependency (`vk.xml`'s `depends=`); it must be
  // advertised alongside it.
  EXPECT_TRUE(FoundPipelineLibrary);
}

TEST_F(PhysicalDeviceProperties2Test,
       ComputeShaderDerivativesBothModesAreImplementedAndAdvertised) {
  // Roadmap L69/L69(a): `compileComputePipeline` (Pipeline.cpp) resolves
  // and validates a `DerivativeGroupLinearKHR`/`QuadsKHR` execution mode
  // via `resolveComputeDerivativeGroupMode` (GroupSize.cpp); this CPU
  // target's compute-stage lane assignment either already matches
  // (`Linear`, see `WaveLowering.cpp`'s `lowerDerivative`) or is
  // reinterpreted into real 2x2 spatial tiles to match (`Quads`, see
  // `decomposeQuadTiledComponent`) each mode's own spec-defined grouping,
  // so both `computeDerivativeGroupLinear` and `computeDerivativeGroupQuads`
  // are genuinely advertised true -- see `PipelineTest.cpp`'s own
  // `AcceptsDerivativeGroupQuads*`/`AcceptsDerivativeGroupLinear*` tests
  // for the real pipeline-creation coverage.
  VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR DerivFeatures{};
  DerivFeatures.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &DerivFeatures;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);
  EXPECT_EQ(DerivFeatures.computeDerivativeGroupQuads, VK_TRUE);
  EXPECT_EQ(DerivFeatures.computeDerivativeGroupLinear, VK_TRUE);

  // `meshAndTaskShaderDerivatives` stays false: this fix was scoped to the
  // `_compute` stage's own dedicated pipeline-creation entry point only,
  // not the mesh/task-stage path.
  VkPhysicalDeviceComputeShaderDerivativesPropertiesKHR DerivProps{};
  DerivProps.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_PROPERTIES_KHR;

  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &DerivProps;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);
  EXPECT_EQ(DerivProps.meshAndTaskShaderDerivatives, VK_FALSE);

  bool FoundExtension = false;
  for (const VkExtensionProperties &Extension :
       feme::vulkan::getSupportedDeviceExtensions()) {
    if (std::strcmp(Extension.extensionName,
                    VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME) == 0)
      FoundExtension = true;
  }
  EXPECT_TRUE(FoundExtension);
}

// (roadmap SM-D4) The cooperative matrix extensions and their narrow float
// types are advertised unconditionally, with every feature implemented
// except robust buffer access for cooperative matrix loads and stores.
TEST_F(PhysicalDeviceProperties2Test,
       CooperativeMatrixExtensionsAreAdvertised) {
  VkPhysicalDeviceCooperativeMatrixMaintenance1FeaturesEXT Maint1{};
  Maint1.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_MAINTENANCE_1_FEATURES_EXT;
  VkPhysicalDeviceShaderFloat8FeaturesEXT Float8{};
  Float8.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT;
  Float8.pNext = &Maint1;
  VkPhysicalDeviceShaderBfloat16FeaturesKHR BFloat16{};
  BFloat16.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_BFLOAT16_FEATURES_KHR;
  BFloat16.pNext = &Float8;
  VkPhysicalDeviceCooperativeMatrixFeaturesKHR CoopMat{};
  CoopMat.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR;
  CoopMat.pNext = &BFloat16;
  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &CoopMat;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);
  EXPECT_EQ(CoopMat.cooperativeMatrix, VK_TRUE);
  EXPECT_EQ(CoopMat.cooperativeMatrixRobustBufferAccess, VK_FALSE);
  EXPECT_EQ(BFloat16.shaderBFloat16Type, VK_TRUE);
  EXPECT_EQ(BFloat16.shaderBFloat16DotProduct, VK_TRUE);
  EXPECT_EQ(BFloat16.shaderBFloat16CooperativeMatrix, VK_TRUE);
  EXPECT_EQ(Float8.shaderFloat8, VK_TRUE);
  EXPECT_EQ(Float8.shaderFloat8CooperativeMatrix, VK_TRUE);
  EXPECT_EQ(Maint1.cooperativeMatrixProperties2, VK_TRUE);
  EXPECT_EQ(Maint1.cooperativeMatrixReductions, VK_TRUE);
  EXPECT_EQ(Maint1.cooperativeMatrixConversions, VK_TRUE);
  EXPECT_EQ(Maint1.cooperativeMatrixPerElementOperations, VK_TRUE);
  EXPECT_EQ(Maint1.cooperativeMatrixGetCoordinate, VK_TRUE);

  VkPhysicalDeviceCooperativeMatrixPropertiesKHR CoopMatProps{};
  CoopMatProps.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_PROPERTIES_KHR;
  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &CoopMatProps;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);
  EXPECT_EQ(CoopMatProps.cooperativeMatrixSupportedStages,
            VkShaderStageFlags(VK_SHADER_STAGE_COMPUTE_BIT));

  uint32_t Count = 0;
  EXPECT_EQ(feme::vulkan::vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR(
                Physical, &Count, nullptr),
            VK_SUCCESS);
  EXPECT_EQ(Count, feme::vulkan::getCooperativeMatrixProperties().size());
  EXPECT_GT(Count, 0u);

  for (const char *Name :
       {VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME,
        VK_EXT_COOPERATIVE_MATRIX_MAINTENANCE_1_EXTENSION_NAME,
        VK_KHR_SHADER_BFLOAT16_EXTENSION_NAME,
        VK_EXT_SHADER_FLOAT8_EXTENSION_NAME}) {
    bool Found = false;
    for (const VkExtensionProperties &Extension :
         feme::vulkan::getSupportedDeviceExtensions())
      Found |= std::strcmp(Extension.extensionName, Name) == 0;
    EXPECT_TRUE(Found) << Name;
  }
}

TEST_F(PhysicalDeviceProperties2Test,
       PreVulkan11PromotionDedicatedFeatureStructsAreFullyOverwritten) {
  // Roadmap L412(a): `fillFeatures2Chain` (EntryPoints.cpp) previously had
  // no `case` at all for these dedicated, pre-1.1-promotion feature
  // structs -- only their aggregate `VkPhysicalDeviceVulkan11Features`
  // equivalent was ever filled in, so an unmatched `sType` fell straight
  // through the `switch` with every field left exactly as passed in.
  // `dEQP-VK.api.info.get_physical_device_properties2.features.*` catches
  // this by pre-filling with a non-zero byte pattern (`0xFF` here, mirroring
  // the real test) across two back-to-back queries and asserting both
  // agree -- a pattern already used above
  // (`DynamicRenderingIsAdvertisedThroughAggregateVulkan13Features`) to
  // verify a field's explicit `VK_FALSE` write is real, not a pre-existing
  // zero.
  VkPhysicalDevice16BitStorageFeatures Storage16{};
  std::memset(&Storage16, 0xFF, sizeof(Storage16));
  Storage16.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES;
  VkPhysicalDeviceVariablePointersFeatures VariablePointers{};
  std::memset(&VariablePointers, 0xFF, sizeof(VariablePointers));
  VariablePointers.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VARIABLE_POINTERS_FEATURES;
  Storage16.pNext = &VariablePointers;
  VkPhysicalDeviceProtectedMemoryFeatures ProtectedMemory{};
  std::memset(&ProtectedMemory, 0xFF, sizeof(ProtectedMemory));
  ProtectedMemory.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROTECTED_MEMORY_FEATURES;
  VariablePointers.pNext = &ProtectedMemory;
  VkPhysicalDeviceSamplerYcbcrConversionFeatures SamplerYcbcr{};
  std::memset(&SamplerYcbcr, 0xFF, sizeof(SamplerYcbcr));
  SamplerYcbcr.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES;
  ProtectedMemory.pNext = &SamplerYcbcr;
  VkPhysicalDeviceShaderDrawParametersFeatures ShaderDrawParams{};
  std::memset(&ShaderDrawParams, 0xFF, sizeof(ShaderDrawParams));
  ShaderDrawParams.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES;
  SamplerYcbcr.pNext = &ShaderDrawParams;
  VkPhysicalDeviceVulkan11Features Features11{};
  std::memset(&Features11, 0xFF, sizeof(Features11));
  Features11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
  Features11.pNext = nullptr;
  ShaderDrawParams.pNext = &Features11;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &Storage16;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);

  EXPECT_EQ(Storage16.storageBuffer16BitAccess, VK_TRUE);
  EXPECT_EQ(Storage16.uniformAndStorageBuffer16BitAccess, VK_TRUE);
  EXPECT_EQ(Storage16.storagePushConstant16, VK_FALSE);
  EXPECT_EQ(Storage16.storageInputOutput16, VK_TRUE);
  EXPECT_EQ(VariablePointers.variablePointersStorageBuffer, VK_TRUE);
  EXPECT_EQ(VariablePointers.variablePointers, VK_TRUE);
  EXPECT_EQ(ProtectedMemory.protectedMemory, VK_FALSE);
  EXPECT_EQ(SamplerYcbcr.samplerYcbcrConversion, VK_TRUE);
  EXPECT_EQ(ShaderDrawParams.shaderDrawParameters, VK_TRUE);

  // Each dedicated struct's value must also agree with its bit in the
  // aggregate `VkPhysicalDeviceVulkan11Features` view of the same feature,
  // per `vulkan1p2.feature_extensions_consistency`'s own cross-check.
  EXPECT_EQ(Features11.storageBuffer16BitAccess,
            Storage16.storageBuffer16BitAccess);
  EXPECT_EQ(Features11.uniformAndStorageBuffer16BitAccess,
            Storage16.uniformAndStorageBuffer16BitAccess);
  EXPECT_EQ(Features11.storagePushConstant16, Storage16.storagePushConstant16);
  EXPECT_EQ(Features11.storageInputOutput16, Storage16.storageInputOutput16);
  EXPECT_EQ(Features11.variablePointersStorageBuffer,
            VariablePointers.variablePointersStorageBuffer);
  EXPECT_EQ(Features11.variablePointers, VariablePointers.variablePointers);
  EXPECT_EQ(Features11.protectedMemory, ProtectedMemory.protectedMemory);
  EXPECT_EQ(Features11.samplerYcbcrConversion,
            SamplerYcbcr.samplerYcbcrConversion);
  EXPECT_EQ(Features11.shaderDrawParameters,
            ShaderDrawParams.shaderDrawParameters);
}

TEST_F(PhysicalDeviceProperties2Test,
       PreVulkan12PromotionDedicatedFeatureStructsAreFullyOverwritten) {
  // Roadmap L412(a): the same missing-`case` bug as the test above, for the
  // pre-1.2-promotion dedicated structs instead.
  VkPhysicalDevice8BitStorageFeatures Storage8{};
  std::memset(&Storage8, 0xFF, sizeof(Storage8));
  Storage8.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES;
  VkPhysicalDeviceShaderAtomicInt64Features AtomicInt64{};
  std::memset(&AtomicInt64, 0xFF, sizeof(AtomicInt64));
  AtomicInt64.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES;
  Storage8.pNext = &AtomicInt64;
  VkPhysicalDeviceShaderFloat16Int8Features Float16Int8{};
  std::memset(&Float16Int8, 0xFF, sizeof(Float16Int8));
  Float16Int8.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES;
  AtomicInt64.pNext = &Float16Int8;
  VkPhysicalDeviceScalarBlockLayoutFeatures ScalarBlockLayout{};
  std::memset(&ScalarBlockLayout, 0xFF, sizeof(ScalarBlockLayout));
  ScalarBlockLayout.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES;
  Float16Int8.pNext = &ScalarBlockLayout;
  VkPhysicalDeviceBufferDeviceAddressFeatures BufferDeviceAddress{};
  std::memset(&BufferDeviceAddress, 0xFF, sizeof(BufferDeviceAddress));
  BufferDeviceAddress.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES;
  ScalarBlockLayout.pNext = &BufferDeviceAddress;
  VkPhysicalDeviceVulkanMemoryModelFeatures MemoryModel{};
  std::memset(&MemoryModel, 0xFF, sizeof(MemoryModel));
  MemoryModel.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES;
  BufferDeviceAddress.pNext = &MemoryModel;
  VkPhysicalDeviceVulkan12Features Features12{};
  std::memset(&Features12, 0xFF, sizeof(Features12));
  Features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
  Features12.pNext = nullptr;
  MemoryModel.pNext = &Features12;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &Storage8;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);

  EXPECT_EQ(Storage8.storageBuffer8BitAccess, VK_TRUE);
  EXPECT_EQ(Storage8.uniformAndStorageBuffer8BitAccess, VK_TRUE);
  EXPECT_EQ(Storage8.storagePushConstant8, VK_FALSE);
  EXPECT_EQ(AtomicInt64.shaderBufferInt64Atomics, VK_FALSE);
  EXPECT_EQ(AtomicInt64.shaderSharedInt64Atomics, VK_FALSE);
  EXPECT_EQ(Float16Int8.shaderFloat16, VK_TRUE);
  EXPECT_EQ(Float16Int8.shaderInt8, VK_TRUE);
  EXPECT_EQ(ScalarBlockLayout.scalarBlockLayout, VK_TRUE);
  EXPECT_EQ(BufferDeviceAddress.bufferDeviceAddress, VK_TRUE);
  EXPECT_EQ(BufferDeviceAddress.bufferDeviceAddressCaptureReplay, VK_FALSE);
  EXPECT_EQ(BufferDeviceAddress.bufferDeviceAddressMultiDevice, VK_FALSE);
  EXPECT_EQ(MemoryModel.vulkanMemoryModel, VK_TRUE);
  EXPECT_EQ(MemoryModel.vulkanMemoryModelDeviceScope, VK_TRUE);
  EXPECT_EQ(MemoryModel.vulkanMemoryModelAvailabilityVisibilityChains,
            VK_FALSE);

  EXPECT_EQ(Features12.storageBuffer8BitAccess,
            Storage8.storageBuffer8BitAccess);
  EXPECT_EQ(Features12.uniformAndStorageBuffer8BitAccess,
            Storage8.uniformAndStorageBuffer8BitAccess);
  EXPECT_EQ(Features12.storagePushConstant8, Storage8.storagePushConstant8);
  EXPECT_EQ(Features12.shaderBufferInt64Atomics,
            AtomicInt64.shaderBufferInt64Atomics);
  EXPECT_EQ(Features12.shaderSharedInt64Atomics,
            AtomicInt64.shaderSharedInt64Atomics);
  EXPECT_EQ(Features12.shaderFloat16, Float16Int8.shaderFloat16);
  EXPECT_EQ(Features12.shaderInt8, Float16Int8.shaderInt8);
  EXPECT_EQ(Features12.scalarBlockLayout, ScalarBlockLayout.scalarBlockLayout);
  EXPECT_EQ(Features12.bufferDeviceAddress,
            BufferDeviceAddress.bufferDeviceAddress);
  EXPECT_EQ(Features12.bufferDeviceAddressCaptureReplay,
            BufferDeviceAddress.bufferDeviceAddressCaptureReplay);
  EXPECT_EQ(Features12.bufferDeviceAddressMultiDevice,
            BufferDeviceAddress.bufferDeviceAddressMultiDevice);
  EXPECT_EQ(Features12.vulkanMemoryModel, MemoryModel.vulkanMemoryModel);
  EXPECT_EQ(Features12.vulkanMemoryModelDeviceScope,
            MemoryModel.vulkanMemoryModelDeviceScope);
  EXPECT_EQ(Features12.vulkanMemoryModelAvailabilityVisibilityChains,
            MemoryModel.vulkanMemoryModelAvailabilityVisibilityChains);
}

TEST_F(PhysicalDeviceProperties2Test,
       RemainingPreVulkan13PromotionDedicatedFeatureStructsAreOverwritten) {
  // Roadmap L412(a): the remaining three dedicated structs not covered by
  // the two tests above -- `VkPhysicalDeviceImageRobustnessFeatures` and
  // `VkPhysicalDeviceTextureCompressionASTCHDRFeatures` (both promoted into
  // core 1.3) and `VkPhysicalDeviceShaderFloatControls2Features` (a
  // `VK_KHR_shader_float_controls2` extension struct, promoted into
  // the Vulkan 1.4 aggregate).
  VkPhysicalDeviceImageRobustnessFeatures ImageRobustness{};
  std::memset(&ImageRobustness, 0xFF, sizeof(ImageRobustness));
  ImageRobustness.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_ROBUSTNESS_FEATURES;
  VkPhysicalDeviceTextureCompressionASTCHDRFeatures ASTCHDR{};
  std::memset(&ASTCHDR, 0xFF, sizeof(ASTCHDR));
  ASTCHDR.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TEXTURE_COMPRESSION_ASTC_HDR_FEATURES;
  ImageRobustness.pNext = &ASTCHDR;
  VkPhysicalDeviceShaderFloatControls2Features FloatControls2{};
  std::memset(&FloatControls2, 0xFF, sizeof(FloatControls2));
  FloatControls2.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT_CONTROLS_2_FEATURES;
  ASTCHDR.pNext = &FloatControls2;
  VkPhysicalDeviceVulkan13Features Features13{};
  std::memset(&Features13, 0xFF, sizeof(Features13));
  Features13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
  VkPhysicalDeviceVulkan14Features Features14{};
  std::memset(&Features14, 0xFF, sizeof(Features14));
  Features14.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES;
  Features14.pNext = nullptr;
  Features13.pNext = &Features14;
  FloatControls2.pNext = &Features13;

  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &ImageRobustness;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);

  EXPECT_EQ(ImageRobustness.robustImageAccess, VK_TRUE);
  EXPECT_EQ(ASTCHDR.textureCompressionASTC_HDR, VK_FALSE);
  EXPECT_EQ(FloatControls2.shaderFloatControls2, VK_TRUE);
  EXPECT_EQ(Features14.shaderFloatControls2,
            FloatControls2.shaderFloatControls2);
  EXPECT_EQ(Features13.robustImageAccess, ImageRobustness.robustImageAccess);
  EXPECT_EQ(Features13.textureCompressionASTC_HDR,
            ASTCHDR.textureCompressionASTC_HDR);
}

TEST_F(PhysicalDeviceProperties2Test,
       SamplerFilterMinmaxPropertiesIsFullyOverwritten) {
  // Roadmap L412(b): `fillProperties2Chain` had no `case` at all for this
  // dedicated struct -- the exact same missing-case bug `L412(a)` fixed in
  // `fillFeatures2Chain`, just in the properties-chain counterpart
  // function, and caught the same way:
  // `dEQP-VK.api.info.get_physical_device_properties2.properties.basic`
  // pre-fills every promoted-struct buffer with a guard pattern and fails
  // if either `VkPhysicalDeviceVulkan12Properties`'s promoted view or this
  // dedicated struct's own view disagrees or is left unmodified.
  VkPhysicalDeviceSamplerFilterMinmaxProperties SamplerFilterMinmax{};
  std::memset(&SamplerFilterMinmax, 0xFF, sizeof(SamplerFilterMinmax));
  SamplerFilterMinmax.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_FILTER_MINMAX_PROPERTIES;
  VkPhysicalDeviceVulkan12Properties Props12{};
  std::memset(&Props12, 0xFF, sizeof(Props12));
  Props12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES;
  Props12.pNext = nullptr;
  SamplerFilterMinmax.pNext = &Props12;

  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &SamplerFilterMinmax;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);

  // Roadmap K6g: samplerFilterMinmax is now implemented (CPU runtime does
  // real min/max reduction, FILTER_MINMAX_BIT is advertised alongside
  // FILTER_LINEAR_BIT), so both properties are truthfully VK_TRUE rather
  // than the VK_FALSE placeholder this test originally guarded.
  EXPECT_EQ(SamplerFilterMinmax.filterMinmaxSingleComponentFormats, VK_TRUE);
  EXPECT_EQ(SamplerFilterMinmax.filterMinmaxImageComponentMapping, VK_TRUE);
  EXPECT_EQ(Props12.filterMinmaxSingleComponentFormats,
            SamplerFilterMinmax.filterMinmaxSingleComponentFormats);
  EXPECT_EQ(Props12.filterMinmaxImageComponentMapping,
            SamplerFilterMinmax.filterMinmaxImageComponentMapping);
}

TEST_F(PhysicalDeviceProperties2Test,
       FloatControlsPropertiesSignedZeroInfNanPreserveMatchesBothWidths) {
  // Roadmap L414(a): `vulkan1p4_limits_validation.general` flagged
  // `vk12Properties.shaderSignedZeroInfNanPreserveFloat16`/`Float32` as
  // below the Vulkan-1.4-roadmap-profile minimum (both previously
  // `VK_FALSE`). Unlike `RoundingModeRTZ`/`DenormFlushToZero` (which stay
  // `VK_FALSE` -- see `EntryPoints.cpp`'s own comment -- because flipping
  // them trips an unrelated resource-lowering gap at pipeline creation),
  // `SignedZeroInfNanPreserve` is honored unconditionally by every FP op
  // conversion pattern already (no fast-math flag ever discards a signed
  // zero/Inf/NaN), so it is safe to advertise `VK_TRUE` at both widths this
  // ICD advertises a float type for (`Float16`/`Float32`; `Float64` stays
  // `VK_FALSE` -- `shaderFloat64` itself is never advertised, so there is no
  // shader that could declare this execution mode at that width, and it was
  // never flagged by the CTS check this fixes). Checks both the dedicated
  // `VkPhysicalDeviceFloatControlsProperties` struct and its promoted
  // `VkPhysicalDeviceVulkan12Properties` twin agree, per `EntryPoints.cpp`'s
  // own "both must agree" contract.
  VkPhysicalDeviceFloatControlsProperties FloatControls{};
  FloatControls.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FLOAT_CONTROLS_PROPERTIES;
  VkPhysicalDeviceVulkan12Properties Props12{};
  Props12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES;
  FloatControls.pNext = &Props12;

  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &FloatControls;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);

  EXPECT_EQ(FloatControls.shaderSignedZeroInfNanPreserveFloat16, VK_TRUE);
  EXPECT_EQ(FloatControls.shaderSignedZeroInfNanPreserveFloat32, VK_TRUE);
  EXPECT_EQ(FloatControls.shaderSignedZeroInfNanPreserveFloat64, VK_FALSE);
  EXPECT_EQ(Props12.shaderSignedZeroInfNanPreserveFloat16,
            FloatControls.shaderSignedZeroInfNanPreserveFloat16);
  EXPECT_EQ(Props12.shaderSignedZeroInfNanPreserveFloat32,
            FloatControls.shaderSignedZeroInfNanPreserveFloat32);
  EXPECT_EQ(Props12.shaderSignedZeroInfNanPreserveFloat64,
            FloatControls.shaderSignedZeroInfNanPreserveFloat64);
  // `RoundingModeRTZ`/`DenormFlushToZero`/etc. are untouched by this fix --
  // still conservatively `VK_FALSE`, per `EntryPoints.cpp`'s own comment.
  EXPECT_EQ(FloatControls.shaderRoundingModeRTZFloat32, VK_FALSE);
  EXPECT_EQ(FloatControls.shaderDenormFlushToZeroFloat32, VK_FALSE);
}

// Roadmap L414: `dEQP-VK.api.info.vulkan1p4_limits_validation.general`
// enforces the Vulkan-1.4-roadmap-profile minima (stricter than the bare
// 1.0/1.1 "Required Limits" floor this ICD originally advertised for
// these 23 fields), not just the type's own valid range -- each of these
// was individually audited to confirm no backend table/buffer is sized
// off the previous, lower value before being raised (see
// PhysicalDeviceInfo.cpp's own comment immediately above the block this
// test covers).
TEST(PhysicalDeviceInfo, LimitsMeetVulkan14RoadmapProfileMinima) {
  PhysicalDeviceInfo Info = computePhysicalDeviceInfo();
  const VkPhysicalDeviceLimits &Limits = Info.Properties.limits;
  EXPECT_GE(Limits.maxImageDimension1D, 8192u);
  EXPECT_GE(Limits.maxImageDimension2D, 8192u);
  EXPECT_GE(Limits.maxImageDimension3D, 512u);
  EXPECT_GE(Limits.maxImageDimensionCube, 8192u);
  EXPECT_GE(Limits.maxImageArrayLayers, 2048u);
  EXPECT_GE(Limits.maxUniformBufferRange, 65536u);
  EXPECT_GE(Limits.maxPushConstantsSize, 256u);
  EXPECT_LE(Limits.bufferImageGranularity, VkDeviceSize(4096));
  EXPECT_GE(Limits.maxBoundDescriptorSets, 7u);
  EXPECT_GE(Limits.maxPerStageDescriptorUniformBuffers, 15u);
  EXPECT_GE(Limits.maxPerStageResources, 200u);
  EXPECT_GE(Limits.maxDescriptorSetUniformBuffers, 90u);
  EXPECT_GE(Limits.maxDescriptorSetStorageBuffers, 96u);
  EXPECT_GE(Limits.maxDescriptorSetStorageImages, 144u);
  EXPECT_GE(Limits.maxFragmentCombinedOutputResources, 16u);
  EXPECT_GE(Limits.maxSamplerLodBias, 14.0f);
  EXPECT_GE(Limits.maxViewportDimensions[0], 7680u);
  EXPECT_GE(Limits.maxViewportDimensions[1], 7680u);
  EXPECT_LE(Limits.viewportBoundsRange[0], -15360.0f);
  EXPECT_GE(Limits.viewportBoundsRange[1], 15359.0f);
  EXPECT_GE(Limits.maxFramebufferWidth, 7680u);
  EXPECT_GE(Limits.maxFramebufferHeight, 7680u);
  EXPECT_GE(Limits.maxColorAttachments, 8u);
  // Vulkan-1.4-roadmap-profile minimum is actually 255.875, not 255.0.
  EXPECT_GE(Limits.pointSizeRange[1], 255.875f);
  EXPECT_LE(Limits.pointSizeGranularity, 0.125f);
  EXPECT_LE(Limits.lineWidthGranularity, 0.5f);
}

} // namespace
