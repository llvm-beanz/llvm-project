//===- EntryPointsTest.cpp - vkGetPhysicalDevice*FormatProperties tests -===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Roadmap E24: `vkGetPhysicalDeviceFormatProperties`/
// `vkGetPhysicalDeviceImageFormatProperties` used to unconditionally report
// "nothing is supported" for every format -- these tests confirm the real
// replacement actually reflects what this ICD implements, since a stale
// stub answer here is exactly what silently failed every
// `dEQP-VK.texture.*` CTS case regardless of ASTC support (roadmap E22's
// own CTS run).
//
//===----------------------------------------------------------------------===//

#define VK_NO_PROTOTYPES
#include "EntryPoints.h"
#include "Icd.h"

#include "gtest/gtest.h"

#include <cstring>

using namespace feme::vulkan;

namespace {

class EntryPointsTest : public ::testing::Test {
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

TEST_F(EntryPointsTest, FormatPropertiesRejectsUnrecognizedFormat) {
  VkFormatProperties Props{};
  vkGetPhysicalDeviceFormatProperties(
      Physical, VK_FORMAT_PVRTC1_2BPP_UNORM_BLOCK_IMG, &Props);
  EXPECT_EQ(Props.linearTilingFeatures, VkFormatFeatureFlags(0));
  EXPECT_EQ(Props.optimalTilingFeatures, VkFormatFeatureFlags(0));
  EXPECT_EQ(Props.bufferFeatures, VkFormatFeatureFlags(0));
}

TEST_F(EntryPointsTest, FormatPropertiesReportsSampledAndAttachmentFormat) {
  // `R8G8B8A8_UNORM` is both a sampled-image and Vulkan 1.2 mandatory
  // color-attachment format (RenderPass.cpp's
  // `isSupportedColorAttachmentFormat`).
  VkFormatProperties Props{};
  vkGetPhysicalDeviceFormatProperties(Physical, VK_FORMAT_R8G8B8A8_UNORM,
                                      &Props);
  EXPECT_TRUE(Props.optimalTilingFeatures &
              VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT);
  EXPECT_TRUE(Props.optimalTilingFeatures &
              VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT);
  // `VK_IMAGE_TILING_LINEAR`/`_OPTIMAL` are not distinguished anywhere in
  // this ICD (see Image.h's file comment), so both tiling fields match.
  EXPECT_EQ(Props.linearTilingFeatures, Props.optimalTilingFeatures);
  EXPECT_TRUE(Props.bufferFeatures &
              VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT);
  EXPECT_TRUE(Props.bufferFeatures &
              VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT);
}

TEST_F(EntryPointsTest, FormatPropertiesReportsVertexBufferBit) {
  // (Roadmap H8) `R32_SFLOAT`/`R8G8B8A8_UNORM` are both formats
  // `isVertexBufferFormatSupported` (Format.h) reports supported --
  // `bufferFeatures` must carry `VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT` for
  // each, matching `GraphicsPipeline.cpp`'s own
  // `isSupportedVertexAttributeFormat` acceptance.
  VkFormatProperties Props{};
  vkGetPhysicalDeviceFormatProperties(Physical, VK_FORMAT_R32_SFLOAT, &Props);
  EXPECT_TRUE(Props.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT);

  VkFormatProperties Props2{};
  vkGetPhysicalDeviceFormatProperties(Physical, VK_FORMAT_R8G8B8A8_UNORM,
                                      &Props2);
  EXPECT_TRUE(Props2.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT);

  // (Roadmap H8t) `B8G8R8A8_UNORM` now decodes as a vertex attribute too
  // (see Executor.cpp's `decodeAttribute`, which reorders the B/G/R/A
  // memory bytes to logical R/G/B/A) -- must claim the bit.
  VkFormatProperties Props3{};
  vkGetPhysicalDeviceFormatProperties(Physical, VK_FORMAT_B8G8R8A8_UNORM,
                                      &Props3);
  EXPECT_TRUE(Props3.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT);

  // (Roadmap H8h) `A2B10G10R10_UNORM_PACK32` now decodes as a vertex
  // attribute too (see Executor.cpp's `decodeAttribute`, which unpacks the
  // single packed 32-bit word) -- must claim the bit.
  VkFormatProperties Props4{};
  vkGetPhysicalDeviceFormatProperties(
      Physical, VK_FORMAT_A2B10G10R10_UNORM_PACK32, &Props4);
  EXPECT_TRUE(Props4.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT);
}

TEST_F(EntryPointsTest, FormatPropertiesNeverReportsStorageImage) {
  // (Roadmap H8s) `R8G8B8A8_UNORM` itself gained a real
  // `VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT` this row (a genuine CTS-mandated
  // gap fix, `femeRTPackImageTexel` already encoding it losslessly) -- its
  // `_SRGB` sibling is not a valid storage-image format for any Vulkan
  // device (sRGB decode/encode is undefined for `OpImageRead`/`Write`),
  // so it remains the honest "never storage-capable" example here.
  VkFormatProperties Props{};
  vkGetPhysicalDeviceFormatProperties(Physical, VK_FORMAT_R8G8B8A8_SRGB,
                                      &Props);
  EXPECT_FALSE(Props.optimalTilingFeatures &
               VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT);
}

TEST_F(EntryPointsTest, FormatProperties2MatchesFormatProperties) {
  VkFormatProperties Props{};
  vkGetPhysicalDeviceFormatProperties(Physical, VK_FORMAT_R8G8B8A8_UNORM,
                                      &Props);
  VkFormatProperties2 Props2{};
  vkGetPhysicalDeviceFormatProperties2(Physical, VK_FORMAT_R8G8B8A8_UNORM,
                                       &Props2);
  EXPECT_EQ(Props2.formatProperties.optimalTilingFeatures,
            Props.optimalTilingFeatures);
  EXPECT_EQ(Props2.formatProperties.bufferFeatures, Props.bufferFeatures);
}

TEST_F(EntryPointsTest, ImageFormatPropertiesRejectsUnrecognizedFormat) {
  VkImageFormatProperties Props{};
  EXPECT_EQ(vkGetPhysicalDeviceImageFormatProperties(
                Physical, VK_FORMAT_PVRTC1_2BPP_UNORM_BLOCK_IMG,
                VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                VK_IMAGE_USAGE_SAMPLED_BIT, 0, &Props),
            VK_ERROR_FORMAT_NOT_SUPPORTED);
}

TEST_F(EntryPointsTest, ImageFormatPropertiesRejectsUnsupportedUsage) {
  // (Roadmap H8s) `R32G32B32_UINT` is a 3-component 32-bit integer format
  // `formatFeatureFlags` never grants any image-usable bit for at all (no
  // real GPU image hardware supports a 3-component 96-bit-per-texel
  // layout; it exists only as a vertex-buffer/storage-buffer format), so
  // requesting `SAMPLED_BIT` for it must still fail rather than silently
  // succeed with a descriptor that would sample as all-zero.
  VkImageFormatProperties Props{};
  EXPECT_EQ(vkGetPhysicalDeviceImageFormatProperties(
                Physical, VK_FORMAT_R32G32B32_UINT, VK_IMAGE_TYPE_2D,
                VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT, 0, &Props),
            VK_ERROR_FORMAT_NOT_SUPPORTED);
}

TEST_F(EntryPointsTest, ImageFormatPropertiesAcceptsMandatoryIntegerFormat) {
  // (Roadmap E26) `R8G8B8A8_UINT` -- one of the mandatory-sampled integer
  // formats `feme.cpu.image.load.2d.v4i32` can now actually fetch -- must
  // be accepted for `SAMPLED_BIT`, unlike `R32_UINT` above.
  VkImageFormatProperties Props{};
  EXPECT_EQ(vkGetPhysicalDeviceImageFormatProperties(
                Physical, VK_FORMAT_R8G8B8A8_UINT, VK_IMAGE_TYPE_2D,
                VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT, 0, &Props),
            VK_SUCCESS);
}

TEST_F(EntryPointsTest, ImageFormatPropertiesRejectsStorageUsage) {
  // (Roadmap H8s) `R8G8B8A8_UNORM` itself gained real
  // `VK_IMAGE_USAGE_STORAGE_BIT` support this row -- its `_SRGB` sibling
  // never supports storage-image usage on any Vulkan device, so it stays
  // the honest "storage not supported" example here.
  VkImageFormatProperties Props{};
  EXPECT_EQ(vkGetPhysicalDeviceImageFormatProperties(
                Physical, VK_FORMAT_R8G8B8A8_SRGB, VK_IMAGE_TYPE_2D,
                VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_STORAGE_BIT, 0, &Props),
            VK_ERROR_FORMAT_NOT_SUPPORTED);
}

TEST_F(EntryPointsTest, ImageFormatPropertiesRejectsUnsupportedCreateFlags) {
  // Sparse binding remains out of scope (see "V5: Images and sampling"'s
  // scope) -- unlike `VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT`/
  // `_2D_ARRAY_COMPATIBLE_BIT`/`_MUTABLE_FORMAT_BIT`/`_EXTENDED_USAGE_BIT`
  // (see Image.cpp's `isValidImageShape`), which are all now accepted.
  VkImageFormatProperties Props{};
  EXPECT_EQ(vkGetPhysicalDeviceImageFormatProperties(
                Physical, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TYPE_2D,
                VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT,
                VK_IMAGE_CREATE_SPARSE_BINDING_BIT, &Props),
            VK_ERROR_FORMAT_NOT_SUPPORTED);
}

// Roadmap L235/L244: `VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT` used to be
// rejected outright by `isValidImageShape`'s flags gate, so any
// otherwise-valid format/type/tiling/usage combination failed this query
// the moment an application declared it wanted a mutable-format image --
// `dEQP-VK.api.info.image_format_properties.*`'s own 221-case residual (see
// Roadmap.md's own L235 entry) was exactly this.
TEST_F(EntryPointsTest, ImageFormatPropertiesAcceptsMutableFormatBit) {
  VkImageFormatProperties Props{};
  EXPECT_EQ(vkGetPhysicalDeviceImageFormatProperties(
                Physical, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TYPE_2D,
                VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT,
                VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT, &Props),
            VK_SUCCESS);
}

// Roadmap L244: `VK_IMAGE_CREATE_EXTENDED_USAGE_BIT` used to be rejected
// outright too, for the same reason. Beyond `isValidImageShape`'s own flags
// gate, this flag also defers the usual usage-vs-format-feature validation
// entirely (a view created through such an image need not itself use the
// image's own declared `format` -- only a format-compatible-class one, per
// `VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT`'s own semantics -- so the base
// format/usage combination queried here need not itself support `usage`).
// `dEQP-VK.image.extended_usage_bit_compatibility.*` queries exactly this
// for a format (`R32G32B32_UINT`) with zero image-usable format-feature
// bits of its own (see `ImageFormatPropertiesRejectsUnsupportedUsage`
// above) but a compatible view format that supports `SAMPLED_BIT`.
TEST_F(EntryPointsTest, ImageFormatPropertiesExtendedUsageBitDefersUsageCheck) {
  VkImageFormatProperties Props{};
  EXPECT_EQ(vkGetPhysicalDeviceImageFormatProperties(
                Physical, VK_FORMAT_R32G32B32_UINT, VK_IMAGE_TYPE_2D,
                VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT,
                VK_IMAGE_CREATE_EXTENDED_USAGE_BIT, &Props),
            VK_SUCCESS);
  // Without the flag, the same combination is still rejected -- confirms
  // the deferral is scoped to the flag, not a general loosening.
  VkImageFormatProperties PropsNoFlag{};
  EXPECT_EQ(vkGetPhysicalDeviceImageFormatProperties(
                Physical, VK_FORMAT_R32G32B32_UINT, VK_IMAGE_TYPE_2D,
                VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT, 0,
                &PropsNoFlag),
            VK_ERROR_FORMAT_NOT_SUPPORTED);
}

TEST_F(EntryPointsTest, ImageFormatPropertiesReportsRealLimitsFor2DSampled) {
  VkImageFormatProperties Props{};
  ASSERT_EQ(vkGetPhysicalDeviceImageFormatProperties(
                Physical, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TYPE_2D,
                VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT, 0, &Props),
            VK_SUCCESS);
  EXPECT_GT(Props.maxExtent.width, 1u);
  EXPECT_GT(Props.maxExtent.height, 1u);
  EXPECT_EQ(Props.maxExtent.depth, 1u);
  EXPECT_GT(Props.maxMipLevels, 1u);
  EXPECT_GT(Props.maxArrayLayers, 1u);
  EXPECT_TRUE(Props.sampleCounts & VK_SAMPLE_COUNT_1_BIT);
  EXPECT_GT(Props.maxResourceSize, VkDeviceSize(0));
}

// Roadmap E29: this query's own sampleCounts result was gated on
// MaxProbe.mipLevels != 1 -- the *maximal, single-sample* image's own mip
// chain length, which is unrelated to whether *a* single-mip multisample
// image of this type/usage can exist -- so it collapsed to
// VK_SAMPLE_COUNT_1_BIT for essentially every 2D format (whose maximal
// image always has more than one mip level), permanently hiding every
// wider sample count PhysicalDeviceInfo.cpp's own limits already advertise.
// dEQP-VK.glsl.texture_functions.query.texturesamples.* SIGSEGV'd on this:
// it assumes a 2D sampled image can report more than one sample and
// indexes an empty vector (an omitted `DE_ASSERT(false)`, compiled out in
// this build) when none is offered.
TEST_F(EntryPointsTest, ImageFormatPropertiesReportsMultisampleFor2DSampled) {
  VkImageFormatProperties Props{};
  ASSERT_EQ(vkGetPhysicalDeviceImageFormatProperties(
                Physical, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TYPE_2D,
                VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT, 0, &Props),
            VK_SUCCESS);
  EXPECT_TRUE(Props.sampleCounts & VK_SAMPLE_COUNT_2_BIT);
  EXPECT_TRUE(Props.sampleCounts & VK_SAMPLE_COUNT_4_BIT);
}

// (Roadmap L233) `VK_IMAGE_TILING_LINEAR` must always report
// `VK_SAMPLE_COUNT_1_BIT`, never a wider mask -- unlike the identical
// `VK_IMAGE_TILING_OPTIMAL` request just above, which does report
// multisample support for this same format/type/usage. This used to
// ignore `tiling` entirely and only exclude non-2D types, so a linear 2D
// image incorrectly inherited the same wide `sampleCounts` mask an
// optimal 2D image reports (`dEQP-VK.api.info.image_format_properties.
// 2d.linear.r32_sfloat`'s own "sampleCounts != VK_SAMPLE_COUNT_1_BIT").
TEST_F(EntryPointsTest, ImageFormatPropertiesReportsSingleSampleForLinear2D) {
  VkImageFormatProperties Props{};
  ASSERT_EQ(vkGetPhysicalDeviceImageFormatProperties(
                Physical, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TYPE_2D,
                VK_IMAGE_TILING_LINEAR, VK_IMAGE_USAGE_SAMPLED_BIT, 0, &Props),
            VK_SUCCESS);
  EXPECT_EQ(Props.sampleCounts, VkSampleCountFlags(VK_SAMPLE_COUNT_1_BIT));
}

// (Roadmap L233) A cube-compatible 2D image can never be multisampled
// either (real Vulkan's own `VUID-VkImageCreateInfo-flags-02259`), same
// class of gap as the linear-tiling case above -- both were previously
// missed by a gate that only excluded non-2D types.
TEST_F(EntryPointsTest,
       ImageFormatPropertiesReportsSingleSampleForCubeCompatible2D) {
  VkImageFormatProperties Props{};
  ASSERT_EQ(vkGetPhysicalDeviceImageFormatProperties(
                Physical, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TYPE_2D,
                VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT,
                VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT, &Props),
            VK_SUCCESS);
  EXPECT_EQ(Props.sampleCounts, VkSampleCountFlags(VK_SAMPLE_COUNT_1_BIT));
}

// (Roadmap L233) A `VK_IMAGE_TYPE_1D` image's own `height`/`depth` must
// always be exactly 1 (`VUID-VkImageCreateInfo-imageType-00956`), never
// `maxImageDimension1D` -- the previous `{MaxExtentXY, MaxExtentXY,
// MaxDepth}` triple incorrectly set `height` to the same wide value as
// `width` for every 1D format (`dEQP-VK.api.info.image_format_properties.
// 1d.*`'s own "Invalid dimensions for 1D image" check, which every 1D
// case failed).
TEST_F(EntryPointsTest, ImageFormatProperties1DReportsUnitHeightAndDepth) {
  VkImageFormatProperties Props{};
  ASSERT_EQ(vkGetPhysicalDeviceImageFormatProperties(
                Physical, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TYPE_1D,
                VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT, 0, &Props),
            VK_SUCCESS);
  EXPECT_GT(Props.maxExtent.width, 1u);
  EXPECT_EQ(Props.maxExtent.height, 1u);
  EXPECT_EQ(Props.maxExtent.depth, 1u);
}

// (Roadmap L233) The spec requires `maxResourceSize` to be at least 2^31
// for every supported combination, regardless of what the real maximal
// image of that shape would occupy -- a 3D image is capped at
// `maxImageDimension3D` (512 on this device, roadmap L414) on every axis
// with no array layers to multiply by, so even a comparatively wide
// format's real dimension-based byte count never reaches 2^31
// (`dEQP-VK.api.info.image_format_properties.3d.linear.d16_unorm`'s own
// "maxResourceSize smaller than minimum required size").
TEST_F(EntryPointsTest, ImageFormatPropertiesReportsMinimumResourceSizeFor3D) {
  VkImageFormatProperties Props{};
  ASSERT_EQ(vkGetPhysicalDeviceImageFormatProperties(
                Physical, VK_FORMAT_D16_UNORM, VK_IMAGE_TYPE_3D,
                VK_IMAGE_TILING_LINEAR, VK_IMAGE_USAGE_SAMPLED_BIT, 0, &Props),
            VK_SUCCESS);
  EXPECT_GE(Props.maxResourceSize, VkDeviceSize(1) << 31);
}

// (Roadmap L233) The spec requires every field of `*pImageFormatProperties`
// to be zero whenever `VK_ERROR_FORMAT_NOT_SUPPORTED` is returned -- this
// used to leave the caller's own buffer untouched, so a caller (like the
// CTS itself) that pre-fills its buffer with a recognizable pattern before
// the call sees that pattern leak straight through on the error path.
TEST_F(EntryPointsTest, ImageFormatPropertiesZeroesOutputOnFormatNotSupported) {
  VkImageFormatProperties Props;
  std::memset(&Props, 0xcd, sizeof(Props));
  ASSERT_EQ(vkGetPhysicalDeviceImageFormatProperties(
                Physical, VK_FORMAT_PVRTC1_2BPP_UNORM_BLOCK_IMG,
                VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                VK_IMAGE_USAGE_SAMPLED_BIT, 0, &Props),
            VK_ERROR_FORMAT_NOT_SUPPORTED);
  EXPECT_EQ(Props.maxExtent.width, 0u);
  EXPECT_EQ(Props.maxExtent.height, 0u);
  EXPECT_EQ(Props.maxExtent.depth, 0u);
  EXPECT_EQ(Props.maxMipLevels, 0u);
  EXPECT_EQ(Props.maxArrayLayers, 0u);
  EXPECT_EQ(Props.sampleCounts, VkSampleCountFlags(0));
  EXPECT_EQ(Props.maxResourceSize, VkDeviceSize(0));
}

// (Roadmap H8f) A sampled depth format used to intersect the *color*
// sample-count limit here too (`sampledImageColorSampleCounts`, 1|2|4|8),
// same over-report bug `ImageTest.cpp`'s
// `RejectsMultisampleSampledDepthImage` exercises at the `vkCreateImage`
// layer -- `D16_UNORM` is the one depth format with a real
// `SAMPLED_IMAGE_BIT` (roadmap H8e), so it is the only one this query
// itself does not already reject before ever computing `sampleCounts`.
// (Roadmap L309) `sampledImageDepthSampleCounts` is no longer
// `VK_SAMPLE_COUNT_1_BIT`-only -- see `ImageTest.cpp`'s
// `AcceptsMultisampleSampledDepthImage` for why.
TEST_F(EntryPointsTest, ImageFormatPropertiesReportsMultisampleForSampledDepth) {
  VkImageFormatProperties Props{};
  ASSERT_EQ(vkGetPhysicalDeviceImageFormatProperties(
                Physical, VK_FORMAT_D16_UNORM, VK_IMAGE_TYPE_2D,
                VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT, 0, &Props),
            VK_SUCCESS);
  EXPECT_EQ(Props.sampleCounts,
            VkSampleCountFlags(VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_2_BIT |
                               VK_SAMPLE_COUNT_4_BIT | VK_SAMPLE_COUNT_8_BIT));
}

// A 1D/3D image can never be multisampled in real Vulkan
// (`VUID-VkImageCreateInfo-samples-02257`, `isValidImageShape`'s own
// check), unlike 2D above.
TEST_F(EntryPointsTest, ImageFormatPropertiesReportsSingleSampleFor3D) {
  VkImageFormatProperties Props{};
  ASSERT_EQ(vkGetPhysicalDeviceImageFormatProperties(
                Physical, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TYPE_3D,
                VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT, 0, &Props),
            VK_SUCCESS);
  EXPECT_EQ(Props.sampleCounts, VkSampleCountFlags(VK_SAMPLE_COUNT_1_BIT));
}

TEST_F(EntryPointsTest, ImageFormatProperties3DReportsSingleArrayLayer) {
  VkImageFormatProperties Props{};
  ASSERT_EQ(vkGetPhysicalDeviceImageFormatProperties(
                Physical, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TYPE_3D,
                VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT, 0, &Props),
            VK_SUCCESS);
  // A 3D image may never have more than one array layer (Vulkan itself
  // does not allow one; see FeMeVulkanDesign.md's V5 status note).
  EXPECT_EQ(Props.maxArrayLayers, 1u);
  EXPECT_GT(Props.maxExtent.depth, 1u);
}

TEST_F(EntryPointsTest, ImageFormatPropertiesAcceptsASTCLDRSampled) {
  // Roadmap E22/E23 wired ASTC LDR image creation and shader sampling all
  // the way through; this query must now agree, unblocking
  // `dEQP-VK.texture.*`'s own capability probe for this format.
  VkImageFormatProperties Props{};
  EXPECT_EQ(vkGetPhysicalDeviceImageFormatProperties(
                Physical, VK_FORMAT_ASTC_4x4_UNORM_BLOCK, VK_IMAGE_TYPE_2D,
                VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT, 0, &Props),
            VK_SUCCESS);
}

TEST_F(EntryPointsTest, ImageFormatPropertiesRejectsASTCHDRSampled) {
  // An HDR ASTC format samples as all-zero (the RGBA8 sampling bridge is
  // LDR-only), so requesting `SAMPLED_BIT` for one must still fail.
  VkImageFormatProperties Props{};
  EXPECT_EQ(vkGetPhysicalDeviceImageFormatProperties(
                Physical, VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK_EXT, VK_IMAGE_TYPE_2D,
                VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT, 0, &Props),
            VK_ERROR_FORMAT_NOT_SUPPORTED);
}

TEST_F(EntryPointsTest, ImageFormatPropertiesAcceptsASTCLDRTransferOnly) {
  // A copy never decodes (roadmap E22), so an ASTC format -- LDR or HDR --
  // is still a legal transfer-only image regardless of its sampling
  // support.
  VkImageFormatProperties Props{};
  EXPECT_EQ(
      vkGetPhysicalDeviceImageFormatProperties(
          Physical, VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK_EXT, VK_IMAGE_TYPE_2D,
          VK_IMAGE_TILING_OPTIMAL,
          VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0,
          &Props),
      VK_SUCCESS);
}

TEST_F(EntryPointsTest, FormatProperties2FillsChainedFormatProperties3) {
  // Roadmap E25: a chained `VkFormatProperties3` (core since Vulkan 1.3,
  // so `dEQP-VK.api.info.unsupported_image_usage.*`'s own `Context::
  // getFormatProperties` helper chains one onto every query once this
  // ICD's advertised `apiVersion` implies it's always available) used to
  // be left entirely untouched -- silently discarding every bit
  // `formatFeatureFlags` reports for any caller that chained one.
  VkFormatProperties3 Props3{};
  Props3.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3;
  VkFormatProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
  Props2.pNext = &Props3;
  vkGetPhysicalDeviceFormatProperties2(Physical, VK_FORMAT_R8G8B8A8_UNORM,
                                       &Props2);
  // (roadmap F11) `VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT` has no
  // 32-bit `VkFormatFeatureFlags` equivalent, so `Props3` carries it in
  // addition to every bit the widened 32-bit `Props2.formatProperties`
  // already reports, rather than being exactly equal to it. (Roadmap H8s)
  // `R8G8B8A8_UNORM` itself gained a real `VK_FORMAT_FEATURE_STORAGE_
  // IMAGE_BIT` this row (the storage-image pack/unpack switch in
  // `Format.cpp` now recognizes it, same as its `_SNORM`/`_SINT`
  // siblings already did), so its tiling features now carry
  // `VK_FORMAT_FEATURE_2_STORAGE_{READ,WRITE}_WITHOUT_FORMAT_BIT`
  // (roadmap H19i) too.
  EXPECT_EQ(
      Props3.linearTilingFeatures,
      (VkFormatFeatureFlags2)Props2.formatProperties.linearTilingFeatures |
          VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT |
          VK_FORMAT_FEATURE_2_STORAGE_READ_WITHOUT_FORMAT_BIT |
          VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT);
  EXPECT_EQ(
      Props3.optimalTilingFeatures,
      (VkFormatFeatureFlags2)Props2.formatProperties.optimalTilingFeatures |
          VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT |
          VK_FORMAT_FEATURE_2_STORAGE_READ_WITHOUT_FORMAT_BIT |
          VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT);
  // (Roadmap H19i) `R8G8B8A8_UNORM` *is* one of the identity 4-component
  // formats `isTexelBufferFormatSupported` recognizes, so unlike the two
  // tiling-feature fields above, `bufferFeatures` does carry both
  // `VK_FORMAT_FEATURE_2_STORAGE_{READ,WRITE}_WITHOUT_FORMAT_BIT` in
  // addition to the widened 32-bit result.
  EXPECT_EQ(Props3.bufferFeatures,
            (VkFormatFeatureFlags2)Props2.formatProperties.bufferFeatures |
                VK_FORMAT_FEATURE_2_STORAGE_READ_WITHOUT_FORMAT_BIT |
                VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT);
  EXPECT_TRUE(Props3.optimalTilingFeatures &
              VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT);
}

TEST_F(EntryPointsTest,
       FormatProperties3ReportsHostImageTransferForRecognizedFormatOnly) {
  // Roadmap F11: `vkCopyMemoryToImage`/`vkCopyImageToMemory`/
  // `vkCopyImageToImage` (HostImageCopy.cpp) reuse the identical
  // format-agnostic byte copy every other transfer command already
  // supports, so this bit must track `VK_FORMAT_FEATURE_TRANSFER_SRC_BIT`/
  // `_DST_BIT` exactly: set for a recognized format, unset for one
  // `mapVkFormat` does not recognize.
  VkFormatProperties3 Props3{};
  Props3.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3;
  VkFormatProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
  Props2.pNext = &Props3;
  vkGetPhysicalDeviceFormatProperties2(Physical, VK_FORMAT_R8G8B8A8_UNORM,
                                       &Props2);
  EXPECT_TRUE(Props3.linearTilingFeatures &
              VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT);
  EXPECT_TRUE(Props3.optimalTilingFeatures &
              VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT);

  Props3 = VkFormatProperties3{};
  Props3.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3;
  vkGetPhysicalDeviceFormatProperties2(Physical, VK_FORMAT_UNDEFINED, &Props2);
  EXPECT_FALSE(Props3.linearTilingFeatures &
               VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT);
  EXPECT_FALSE(Props3.optimalTilingFeatures &
               VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT);
}

TEST_F(EntryPointsTest,
       FormatProperties3ReportsStorageWithoutFormatForStorageCapableFormat) {
  // (Roadmap H19i) `shaderStorageImageReadWithoutFormat`/
  // `WriteWithoutFormat`: any format already reporting
  // `VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT` also gets both
  // `VK_FORMAT_FEATURE_2_STORAGE_{READ,WRITE}_WITHOUT_FORMAT_BIT` on its
  // tiling features -- `SPIRVResourceLowering.cpp`'s storage-image handle
  // classification never inspects a handle's compile-time SPIR-V `Format`
  // operand, so a `Format == Unknown` handle for any already-storage-
  // capable format lowers identically to a declared-format one.
  // `R10G10B10A2_SNORM` (roadmap H19o's storage-image format floor) is
  // deliberately excluded from `isStorageTexelBufferFormatSupported`'s own
  // scope (roadmap H8d) even though it is `isTexelBufferFormatSupported`
  // (read-only) capable -- `femeRTPackImageTexel`'s write-side dispatch
  // has no `R10G10B10A2_SNORM` case at all -- so `bufferFeatures` must
  // *not* pick up either bit here. (Unlike `R32_UINT`, which is both
  // storage-image *and* storage-texel-buffer capable -- see the sibling
  // `FormatProperties3ReportsStorageWithoutFormatForScalarTexelBufferFormat`
  // test below, which now covers that shape too.)
  VkFormatProperties3 Props3{};
  Props3.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3;
  VkFormatProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
  Props2.pNext = &Props3;
  vkGetPhysicalDeviceFormatProperties2(
      Physical, VK_FORMAT_A2B10G10R10_SNORM_PACK32, &Props2);
  EXPECT_TRUE(Props3.linearTilingFeatures &
              VK_FORMAT_FEATURE_2_STORAGE_READ_WITHOUT_FORMAT_BIT);
  EXPECT_TRUE(Props3.linearTilingFeatures &
              VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT);
  EXPECT_TRUE(Props3.optimalTilingFeatures &
              VK_FORMAT_FEATURE_2_STORAGE_READ_WITHOUT_FORMAT_BIT);
  EXPECT_TRUE(Props3.optimalTilingFeatures &
              VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT);
  EXPECT_FALSE(Props3.bufferFeatures &
               VK_FORMAT_FEATURE_2_STORAGE_READ_WITHOUT_FORMAT_BIT);
  EXPECT_FALSE(Props3.bufferFeatures &
               VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT);
}

TEST_F(EntryPointsTest,
       FormatProperties3ReportsStorageWithoutFormatForScalarTexelBufferFormat) {
  // (Roadmap L9) `R32_UINT` is now one of the single-channel 32-bit
  // identity formats `isTexelBufferFormatSupported` recognizes (`Format.
  // cpp`), *and* part of the mandatory storage-image format floor
  // (roadmap H19a) -- so unlike `R16G16B16A16_UINT` above, it must gain
  // both `VK_FORMAT_FEATURE_2_STORAGE_{READ,WRITE}_WITHOUT_FORMAT_BIT` on
  // every one of its linear-, optimal-tiling, *and* buffer feature
  // fields.
  VkFormatProperties3 Props3{};
  Props3.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3;
  VkFormatProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
  Props2.pNext = &Props3;
  vkGetPhysicalDeviceFormatProperties2(Physical, VK_FORMAT_R32_UINT, &Props2);
  EXPECT_TRUE(Props3.linearTilingFeatures &
              VK_FORMAT_FEATURE_2_STORAGE_READ_WITHOUT_FORMAT_BIT);
  EXPECT_TRUE(Props3.linearTilingFeatures &
              VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT);
  EXPECT_TRUE(Props3.optimalTilingFeatures &
              VK_FORMAT_FEATURE_2_STORAGE_READ_WITHOUT_FORMAT_BIT);
  EXPECT_TRUE(Props3.optimalTilingFeatures &
              VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT);
  EXPECT_TRUE(Props3.bufferFeatures &
              VK_FORMAT_FEATURE_2_STORAGE_READ_WITHOUT_FORMAT_BIT);
  EXPECT_TRUE(Props3.bufferFeatures &
              VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT);
}

TEST_F(EntryPointsTest,
       FormatProperties3ReportsStorageWithoutFormatForTexelBufferFormat) {
  // (Roadmap H8s) `R16_UNORM` is one of the formats the storage-image
  // pack/unpack switch in `Format.cpp` recognizes (roadmap H19n), so it
  // must gain both `VK_FORMAT_FEATURE_2_STORAGE_{READ,WRITE}_WITHOUT_
  // FORMAT_BIT` on its tiling features -- but it is *not* one of the
  // identity formats `isTexelBufferFormatSupported` recognizes (only its
  // `_FLOAT`/`_UINT`/`_SINT` siblings are, `Format.cpp`), so
  // `bufferFeatures` must not pick up either bit (this row's own fixes
  // widened the storage-image switch until every remaining
  // `isStorageTexelBufferFormatSupported` format was also a
  // storage-image format, so no format now demonstrates the converse
  // pairing this test used to use, `R8G8B8A8_UINT`).
  VkFormatProperties3 Props3{};
  Props3.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3;
  VkFormatProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
  Props2.pNext = &Props3;
  vkGetPhysicalDeviceFormatProperties2(Physical, VK_FORMAT_R16_UNORM, &Props2);
  EXPECT_TRUE(Props3.linearTilingFeatures &
              VK_FORMAT_FEATURE_2_STORAGE_READ_WITHOUT_FORMAT_BIT);
  EXPECT_TRUE(Props3.linearTilingFeatures &
              VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT);
  EXPECT_TRUE(Props3.optimalTilingFeatures &
              VK_FORMAT_FEATURE_2_STORAGE_READ_WITHOUT_FORMAT_BIT);
  EXPECT_TRUE(Props3.optimalTilingFeatures &
              VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT);
  EXPECT_FALSE(Props3.bufferFeatures &
               VK_FORMAT_FEATURE_2_STORAGE_READ_WITHOUT_FORMAT_BIT);
  EXPECT_FALSE(Props3.bufferFeatures &
               VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT);
}

TEST_F(EntryPointsTest,
       FormatProperties3OmitsStorageWithoutFormatForNonStorageFormat) {
  // `B8G8R8A8_UNORM` is sampled- and attachment-capable, and (roadmap H8d)
  // now `isTexelBufferFormatSupported` (read-only) capable too -- but it
  // is neither a storage-image-capable format nor an
  // `isStorageTexelBufferFormatSupported` one (`femeRTPackImageTexel` has
  // no write-side case for it at all), so none of the three feature
  // fields should pick up either
  // `VK_FORMAT_FEATURE_2_STORAGE_{READ,WRITE}_WITHOUT_FORMAT_BIT`.
  VkFormatProperties3 Props3{};
  Props3.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3;
  VkFormatProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
  Props2.pNext = &Props3;
  vkGetPhysicalDeviceFormatProperties2(Physical, VK_FORMAT_B8G8R8A8_UNORM,
                                       &Props2);
  EXPECT_TRUE(Props3.optimalTilingFeatures &
              VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT);
  EXPECT_FALSE(Props3.linearTilingFeatures &
               (VK_FORMAT_FEATURE_2_STORAGE_READ_WITHOUT_FORMAT_BIT |
                VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT));
  EXPECT_FALSE(Props3.optimalTilingFeatures &
               (VK_FORMAT_FEATURE_2_STORAGE_READ_WITHOUT_FORMAT_BIT |
                VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT));
  EXPECT_FALSE(Props3.bufferFeatures &
               (VK_FORMAT_FEATURE_2_STORAGE_READ_WITHOUT_FORMAT_BIT |
                VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT));
}

/// Roadmap E19 (`VK_EXT_tooling_info`): this ICD wraps no debugging tool,
/// so it truthfully reports zero, following the same "enumerate" query
/// convention (`pToolProperties == nullptr` reports the true count) as
/// every other `vkEnumerate*`/`vkGetPhysicalDevice*Properties*` command.
TEST_F(EntryPointsTest, ToolPropertiesReportsNoTools) {
  uint32_t Count = 1234;
  EXPECT_EQ(vkGetPhysicalDeviceToolProperties(Physical, &Count, nullptr),
            VK_SUCCESS);
  EXPECT_EQ(Count, 0u);

  Count = 1;
  VkPhysicalDeviceToolProperties Tool{};
  EXPECT_EQ(vkGetPhysicalDeviceToolProperties(Physical, &Count, &Tool),
            VK_SUCCESS);
  EXPECT_EQ(Count, 0u);
}

/// Roadmap H10c: `vkEnumeratePhysicalDeviceGroups` (core Vulkan 1.1) was
/// never implemented, leaving `vkGetInstanceProcAddr` return null for it
/// despite this ICD advertising `apiVersion = VK_API_VERSION_1_4` -- a
/// real CTS-facing ICD conformance bug (see EntryPoints.h's own comment),
/// only discovered once H10a's real xcb surface let
/// `dEQP-VK.wsi.xcb.surface.query_devgroup_present_capabilities` reach it
/// for the first time and crash on the resulting null-pointer call. This
/// ICD has exactly one physical device, so the correct answer is always
/// exactly one group of size one.
TEST_F(EntryPointsTest, EnumeratePhysicalDeviceGroupsReportsOneGroup) {
  uint32_t Count = 1234;
  EXPECT_EQ(vkEnumeratePhysicalDeviceGroups(Instance, &Count, nullptr),
            VK_SUCCESS);
  EXPECT_EQ(Count, 1u);

  Count = 1;
  VkPhysicalDeviceGroupProperties Group{};
  EXPECT_EQ(vkEnumeratePhysicalDeviceGroups(Instance, &Count, &Group),
            VK_SUCCESS);
  EXPECT_EQ(Count, 1u);
  EXPECT_EQ(Group.physicalDeviceCount, 1u);
  EXPECT_EQ(Group.physicalDevices[0], Physical);
  EXPECT_EQ(Group.subsetAllocation, VK_FALSE);
}

/// Every legal call has `localDeviceIndex != remoteDeviceIndex`, which a
/// single-physical-device group (confirmed above) can never satisfy --
/// there is no remote device to report a peer-memory capability toward.
TEST_F(EntryPointsTest, GetDeviceGroupPeerMemoryFeaturesReportsNone) {
  float Priority = 1.0f;
  VkDeviceQueueCreateInfo QueueInfo{};
  QueueInfo.queueFamilyIndex = 0;
  QueueInfo.queueCount = 1;
  QueueInfo.pQueuePriorities = &Priority;
  VkDeviceCreateInfo DevInfo{};
  DevInfo.queueCreateInfoCount = 1;
  DevInfo.pQueueCreateInfos = &QueueInfo;
  VkDevice Device = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDevice(Physical, &DevInfo, nullptr, &Device), VK_SUCCESS);

  VkPeerMemoryFeatureFlags Features = 0xFFFFFFFFu;
  vkGetDeviceGroupPeerMemoryFeatures(Device, /*heapIndex=*/0,
                                     /*localDeviceIndex=*/0,
                                     /*remoteDeviceIndex=*/1, &Features);
  EXPECT_EQ(Features, VkPeerMemoryFeatureFlags(0));

  vkDestroyDevice(Device, nullptr);
}

/// Roadmap H139: `vkCreateDevice` used to never validate a requested
/// feature against what this ICD actually supports, so forcibly enabling
/// an unsupported feature (via the legacy `pEnabledFeatures` pointer, a
/// chained `VkPhysicalDeviceFeatures2`, or a 1.{1,2,3,4}-promoted/
/// extension feature structure) silently succeeded instead of failing
/// with `VK_ERROR_FEATURE_NOT_PRESENT` per spec -- found by a VK-GL-CTS
/// `dEQP-VK.api.device_init.create_device_unsupported_features.*` spot
/// check. `shaderResourceResidency` is never set `VK_TRUE`
/// (`PhysicalDeviceInfo.cpp`), making it a stable "known unsupported"
/// probe bit for the plain `VkPhysicalDeviceFeatures` structure.
TEST_F(EntryPointsTest, CreateDeviceRejectsUnsupportedLegacyPEnabledFeatures) {
  float Priority = 1.0f;
  VkDeviceQueueCreateInfo QueueInfo{};
  QueueInfo.queueFamilyIndex = 0;
  QueueInfo.queueCount = 1;
  QueueInfo.pQueuePriorities = &Priority;
  VkPhysicalDeviceFeatures Requested{};
  Requested.shaderResourceResidency = VK_TRUE;
  VkDeviceCreateInfo DevInfo{};
  DevInfo.queueCreateInfoCount = 1;
  DevInfo.pQueueCreateInfos = &QueueInfo;
  DevInfo.pEnabledFeatures = &Requested;
  VkDevice Device = VK_NULL_HANDLE;
  EXPECT_EQ(vkCreateDevice(Physical, &DevInfo, nullptr, &Device),
            VK_ERROR_FEATURE_NOT_PRESENT);
}

/// Same probe bit, via a chained `VkPhysicalDeviceFeatures2` instead of
/// the legacy `pEnabledFeatures` pointer -- the two are validated by
/// separate code paths in `hasUnsupportedEnabledFeature`.
TEST_F(EntryPointsTest, CreateDeviceRejectsUnsupportedChainedFeatures2) {
  float Priority = 1.0f;
  VkDeviceQueueCreateInfo QueueInfo{};
  QueueInfo.queueFamilyIndex = 0;
  QueueInfo.queueCount = 1;
  QueueInfo.pQueuePriorities = &Priority;
  VkPhysicalDeviceFeatures2 Requested{};
  Requested.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Requested.features.shaderResourceResidency = VK_TRUE;
  VkDeviceCreateInfo DevInfo{};
  DevInfo.queueCreateInfoCount = 1;
  DevInfo.pQueueCreateInfos = &QueueInfo;
  DevInfo.pNext = &Requested;
  VkDevice Device = VK_NULL_HANDLE;
  EXPECT_EQ(vkCreateDevice(Physical, &DevInfo, nullptr, &Device),
            VK_ERROR_FEATURE_NOT_PRESENT);
}

TEST_F(EntryPointsTest, CreateDeviceAcceptsFullUint32Indices) {
  float Priority = 1.0f;
  VkDeviceQueueCreateInfo QueueInfo{};
  QueueInfo.queueFamilyIndex = 0;
  QueueInfo.queueCount = 1;
  QueueInfo.pQueuePriorities = &Priority;
  VkPhysicalDeviceFeatures2 Requested{};
  Requested.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Requested.features.fullDrawIndexUint32 = VK_TRUE;
  for (bool Chained : {false, true}) {
    SCOPED_TRACE(Chained);
    VkDeviceCreateInfo DevInfo{};
    DevInfo.queueCreateInfoCount = 1;
    DevInfo.pQueueCreateInfos = &QueueInfo;
    if (Chained)
      DevInfo.pNext = &Requested;
    else
      DevInfo.pEnabledFeatures = &Requested.features;
    VkDevice Device = VK_NULL_HANDLE;
    ASSERT_EQ(vkCreateDevice(Physical, &DevInfo, nullptr, &Device), VK_SUCCESS);
    vkDestroyDevice(Device, nullptr);
  }
}

/// `protectedMemory` stays `VK_FALSE` in
/// `VkPhysicalDeviceVulkan11Features` (`EntryPoints.cpp`'s
/// `fillFeatures2Chain`), making it a stable probe bit for the
/// 1.1-promoted feature structure specifically.
TEST_F(EntryPointsTest, CreateDeviceRejectsUnsupportedVulkan11Features) {
  float Priority = 1.0f;
  VkDeviceQueueCreateInfo QueueInfo{};
  QueueInfo.queueFamilyIndex = 0;
  QueueInfo.queueCount = 1;
  QueueInfo.pQueuePriorities = &Priority;
  VkPhysicalDeviceVulkan11Features Requested{};
  Requested.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
  Requested.protectedMemory = VK_TRUE;
  VkDeviceCreateInfo DevInfo{};
  DevInfo.queueCreateInfoCount = 1;
  DevInfo.pQueueCreateInfos = &QueueInfo;
  DevInfo.pNext = &Requested;
  VkDevice Device = VK_NULL_HANDLE;
  EXPECT_EQ(vkCreateDevice(Physical, &DevInfo, nullptr, &Device),
            VK_ERROR_FEATURE_NOT_PRESENT);
}

/// Requesting only already-supported feature bits must still succeed --
/// confirms the new validation isn't simply rejecting every chained
/// feature structure outright.
TEST_F(EntryPointsTest, CreateDeviceAcceptsOnlySupportedVulkan11Features) {
  float Priority = 1.0f;
  VkDeviceQueueCreateInfo QueueInfo{};
  QueueInfo.queueFamilyIndex = 0;
  QueueInfo.queueCount = 1;
  QueueInfo.pQueuePriorities = &Priority;
  VkPhysicalDeviceVulkan11Features Requested{};
  Requested.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
  Requested.multiview = VK_TRUE;
  VkDeviceCreateInfo DevInfo{};
  DevInfo.queueCreateInfoCount = 1;
  DevInfo.pQueueCreateInfos = &QueueInfo;
  DevInfo.pNext = &Requested;
  VkDevice Device = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDevice(Physical, &DevInfo, nullptr, &Device), VK_SUCCESS);
  vkDestroyDevice(Device, nullptr);
}

/// Roadmap L236: a device created with zero enabled extensions must
/// resolve an extension-owned command (one whose only reason for
/// existing is a single `SUPPORTED_EXTENSIONS` entry -- see
/// `vk_gen_entrypoints.py`'s `owning_extension`) to null through
/// `vkGetDeviceProcAddr`, matching
/// `dEQP-VK.api.get_device_proc_addr.non_enabled`'s expectation; a core
/// command must still resolve regardless. This is the end-to-end
/// `vkCreateDevice`-through-`vkGetDeviceProcAddr` path `ProcAddrTest.cpp`'s
/// own `getDeviceProcAddr`-level tests cannot exercise, since they call
/// the lower-level helper directly rather than through a real `VkDevice`.
TEST_F(EntryPointsTest, GetDeviceProcAddrGatesOnActuallyEnabledExtensions) {
  float Priority = 1.0f;
  VkDeviceQueueCreateInfo QueueInfo{};
  QueueInfo.queueFamilyIndex = 0;
  QueueInfo.queueCount = 1;
  QueueInfo.pQueuePriorities = &Priority;
  VkDeviceCreateInfo DevInfo{};
  DevInfo.queueCreateInfoCount = 1;
  DevInfo.pQueueCreateInfos = &QueueInfo;
  VkDevice Device = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDevice(Physical, &DevInfo, nullptr, &Device), VK_SUCCESS);

  EXPECT_EQ(vkGetDeviceProcAddr(Device, "vkCmdPushDescriptorSetKHR"), nullptr);
  EXPECT_NE(vkGetDeviceProcAddr(Device, "vkCmdPushDescriptorSet"), nullptr);
  EXPECT_NE(vkGetDeviceProcAddr(Device, "vkGetDeviceQueue"), nullptr);

  vkDestroyDevice(Device, nullptr);

  const char *ExtensionName = "VK_KHR_push_descriptor";
  VkDeviceCreateInfo DevInfoWithExt{};
  DevInfoWithExt.queueCreateInfoCount = 1;
  DevInfoWithExt.pQueueCreateInfos = &QueueInfo;
  DevInfoWithExt.enabledExtensionCount = 1;
  DevInfoWithExt.ppEnabledExtensionNames = &ExtensionName;
  VkDevice DeviceWithExt = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDevice(Physical, &DevInfoWithExt, nullptr, &DeviceWithExt),
            VK_SUCCESS);
  EXPECT_NE(vkGetDeviceProcAddr(DeviceWithExt, "vkCmdPushDescriptorSetKHR"),
            nullptr);
  vkDestroyDevice(DeviceWithExt, nullptr);
}

} // namespace
