//===- ImageTest.cpp - VkImage/VkImageView/VkSampler tests --------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#define VK_NO_PROTOTYPES
#include "Image.h"
#include "Buffer.h"
#include "CommandBuffer.h"
#include "EntryPoints.h"
#include "Icd.h"
#include "ImageOps.h"
#include "Objects.h"
#include "YcbcrConversion.h"

#include "llvm/Support/Error.h"
#include "llvm/Testing/Support/Error.h"

#include "gtest/gtest.h"

#include <cstring>
#include <vector>

using namespace feme::vulkan;

namespace {

class ImageTest : public ::testing::Test {
protected:
  void SetUp() override {
    VkInstanceCreateInfo InstInfo{};
    ASSERT_EQ(vkCreateInstance(&InstInfo, nullptr, &Instance), VK_SUCCESS);
    uint32_t Count = 1;
    ASSERT_EQ(vkEnumeratePhysicalDevices(Instance, &Count, &Physical),
              VK_SUCCESS);
    VkDeviceCreateInfo DevInfo{};
    ASSERT_EQ(vkCreateDevice(Physical, &DevInfo, nullptr, &Device), VK_SUCCESS);
  }
  void TearDown() override {
    vkDestroyDevice(Device, nullptr);
    vkDestroyInstance(Instance, nullptr);
  }

  /// Creates and binds a `Width x Height` `R8G8B8A8_UNORM` 2D image with
  /// \p Usage, \p MipLevels and \p Samples, returning its handle and (via
  /// \p OutMemory) its backing `VkDeviceMemory`, which the caller must free.
  VkImage
  createBoundImage2D(uint32_t Width, uint32_t Height, VkImageUsageFlags Usage,
                     VkDeviceMemory &OutMemory, uint32_t MipLevels = 1,
                     VkSampleCountFlagBits Samples = VK_SAMPLE_COUNT_1_BIT,
                     uint32_t ArrayLayers = 1) {
    return createBoundImage2DWithFormat(VK_FORMAT_R8G8B8A8_UNORM, Width, Height,
                                        Usage, OutMemory, MipLevels, Samples,
                                        ArrayLayers);
  }

  /// The same as `createBoundImage2D`, but for an arbitrary \p Format --
  /// used by the roadmap E22 ASTC copy tests below, which need a
  /// block-compressed format `createBoundImage2D` itself does not take.
  VkImage createBoundImage2DWithFormat(
      VkFormat Format, uint32_t Width, uint32_t Height, VkImageUsageFlags Usage,
      VkDeviceMemory &OutMemory, uint32_t MipLevels = 1,
      VkSampleCountFlagBits Samples = VK_SAMPLE_COUNT_1_BIT,
      uint32_t ArrayLayers = 1) {
    VkImageCreateInfo ImageInfo{};
    ImageInfo.imageType = VK_IMAGE_TYPE_2D;
    ImageInfo.format = Format;
    ImageInfo.extent = {Width, Height, 1};
    ImageInfo.mipLevels = MipLevels;
    ImageInfo.arrayLayers = ArrayLayers;
    ImageInfo.samples = Samples;
    ImageInfo.usage = Usage;
    VkImage Img = VK_NULL_HANDLE;
    EXPECT_EQ(vkCreateImage(Device, &ImageInfo, nullptr, &Img), VK_SUCCESS);

    VkMemoryRequirements Reqs{};
    vkGetImageMemoryRequirements(Device, Img, &Reqs);
    VkMemoryAllocateInfo AllocInfo{};
    AllocInfo.allocationSize = Reqs.size;
    AllocInfo.memoryTypeIndex = 0;
    EXPECT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &OutMemory),
              VK_SUCCESS);
    EXPECT_EQ(vkBindImageMemory(Device, Img, OutMemory, 0), VK_SUCCESS);
    return Img;
  }

  VkInstance Instance = VK_NULL_HANDLE;
  VkPhysicalDevice Physical = VK_NULL_HANDLE;
  VkDevice Device = VK_NULL_HANDLE;
};

TEST_F(ImageTest, CreateBindDestroy2D) {
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  VkImage Img = createBoundImage2D(
      4, 4, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, Memory);
  ASSERT_NE(Img, VK_NULL_HANDLE);

  auto *Obj = fromHandle<Image>(Img);
  EXPECT_TRUE(Obj->isBound());
  EXPECT_EQ(Obj->width(), 4u);
  EXPECT_EQ(Obj->height(), 4u);
  // 4x4 texels at 4 bytes/texel, tightly packed: 64 bytes.
  EXPECT_EQ(Obj->sizeInBytes(), 64u);

  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, Memory, nullptr);
}

/// Roadmap K6d: `VkImageFormatListCreateInfo` (`VK_KHR_image_format_list`,
/// core-promoted into Vulkan 1.2) is a pure hint with no commands and no
/// feature bit of its own -- `vkCreateImageView`'s own format-compatibility-
/// class check (not this struct) is what actually enforces the mutable-
/// format rule, so a mutable-format image's creation must still succeed
/// whether or not an app chains a (possibly narrower, possibly empty)
/// declared view-format list.
TEST_F(ImageTest, AcceptsImageFormatListOnMutableFormatImage) {
  VkFormat ViewFormats[] = {VK_FORMAT_R8G8B8A8_UNORM,
                           VK_FORMAT_R8G8B8A8_UINT};
  VkImageFormatListCreateInfo FormatList{};
  FormatList.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO;
  FormatList.viewFormatCount = 2;
  FormatList.pViewFormats = ViewFormats;

  VkImageCreateInfo ImageInfo{};
  ImageInfo.pNext = &FormatList;
  ImageInfo.imageType = VK_IMAGE_TYPE_2D;
  ImageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
  ImageInfo.extent = {4, 4, 1};
  ImageInfo.mipLevels = 1;
  ImageInfo.arrayLayers = 1;
  ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  ImageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
  ImageInfo.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;

  VkImage Img = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateImage(Device, &ImageInfo, nullptr, &Img), VK_SUCCESS);

  VkMemoryRequirements Reqs{};
  vkGetImageMemoryRequirements(Device, Img, &Reqs);
  VkMemoryAllocateInfo AllocInfo{};
  AllocInfo.allocationSize = Reqs.size;
  AllocInfo.memoryTypeIndex = 0;
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &Memory),
            VK_SUCCESS);
  ASSERT_EQ(vkBindImageMemory(Device, Img, Memory, 0), VK_SUCCESS);

  // The reinterpreted view format (`UINT`, not the image's own `UNORM`)
  // must also still be creatable -- the whole point of the mutable-format
  // flag, unaffected by whether the format list was chained above.
  VkImageViewCreateInfo ViewInfo{};
  ViewInfo.image = Img;
  ViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
  ViewInfo.format = VK_FORMAT_R8G8B8A8_UINT;
  ViewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  VkImageView View = VK_NULL_HANDLE;
  EXPECT_EQ(vkCreateImageView(Device, &ViewInfo, nullptr, &View), VK_SUCCESS);

  vkDestroyImageView(Device, View, nullptr);
  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, Memory, nullptr);
}

TEST_F(ImageTest, MipChainSizeIsSumOfLevels) {
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  // 4x4 with 3 mips: level 0 = 4x4 (64B), level 1 = 2x2 (16B),
  // level 2 = 1x1 (4B); total 84 bytes.
  VkImage Img = createBoundImage2D(4, 4, VK_IMAGE_USAGE_SAMPLED_BIT, Memory,
                                   /*MipLevels=*/3);
  auto *Obj = fromHandle<Image>(Img);
  EXPECT_EQ(Obj->sizeInBytes(), 84u);
  ASSERT_EQ(Obj->mipLayouts().size(), 3u);
  EXPECT_EQ(Obj->mipLayouts()[0].Offset, 0u);
  EXPECT_EQ(Obj->mipLayouts()[1].Offset, 64u);
  EXPECT_EQ(Obj->mipLayouts()[2].Offset, 80u);

  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, Memory, nullptr);
}

TEST_F(ImageTest, RejectsUnsupportedFormat) {
  VkImageCreateInfo ImageInfo{};
  ImageInfo.imageType = VK_IMAGE_TYPE_2D;
  ImageInfo.format = VK_FORMAT_R16G16B16_UNORM; // Not mapped by `mapVkFormat`.
  ImageInfo.extent = {1, 1, 1};
  ImageInfo.mipLevels = 1;
  ImageInfo.arrayLayers = 1;
  ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  VkImage Img = VK_NULL_HANDLE;
  EXPECT_EQ(vkCreateImage(Device, &ImageInfo, nullptr, &Img),
            VK_ERROR_FORMAT_NOT_SUPPORTED);
}

/// Roadmap E22: `vkCreateImage` no longer rejects a block-compressed
/// `VkFormat` outright (E20 landed the block-aware layout math;
/// `blockPointer`/`CommandBuffer.cpp`'s copy paths now address one -- see
/// Image.h's file comment). A live 4x4 ASTC_4x4 image is exactly one
/// 16-byte block.
TEST_F(ImageTest, AcceptsASTCFormat) {
  VkImageCreateInfo ImageInfo{};
  ImageInfo.imageType = VK_IMAGE_TYPE_2D;
  ImageInfo.format = VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
  ImageInfo.extent = {4, 4, 1};
  ImageInfo.mipLevels = 1;
  ImageInfo.arrayLayers = 1;
  ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  ImageInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  VkImage Img = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateImage(Device, &ImageInfo, nullptr, &Img), VK_SUCCESS);

  auto *Obj = fromHandle<Image>(Img);
  EXPECT_EQ(Obj->sizeInBytes(), 16u);

  VkMemoryRequirements Reqs{};
  vkGetImageMemoryRequirements(Device, Img, &Reqs);
  VkMemoryAllocateInfo AllocInfo{};
  AllocInfo.allocationSize = Reqs.size;
  AllocInfo.memoryTypeIndex = 0;
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &Memory), VK_SUCCESS);
  ASSERT_EQ(vkBindImageMemory(Device, Img, Memory, 0), VK_SUCCESS);
  EXPECT_TRUE(Obj->isBound());

  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, Memory, nullptr);
}

/// `blockPointer` addresses a block-compressed image's storage a whole
/// block at a time, in block-grid coordinates -- a 6x6 ASTC_4x4 image is a
/// 2x2 block grid (each block covering a 4x4 texel tile, the last column/
/// row's block only half-covered by real texels, per
/// `computeSubresourceLayouts`'s own ceiling-division rounding), so block (1,
/// 1) starts 3 blocks (48 bytes) into the image's 4-block, 64-byte storage.
TEST_F(ImageTest, BlockPointerAddressesBlockGrid) {
  VkImageCreateInfo ImageInfo{};
  ImageInfo.imageType = VK_IMAGE_TYPE_2D;
  ImageInfo.format = VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
  ImageInfo.extent = {6, 6, 1};
  ImageInfo.mipLevels = 1;
  ImageInfo.arrayLayers = 1;
  ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  ImageInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  VkImage Img = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateImage(Device, &ImageInfo, nullptr, &Img), VK_SUCCESS);
  auto *Obj = fromHandle<Image>(Img);
  ASSERT_EQ(Obj->sizeInBytes(), 64u);

  VkMemoryRequirements Reqs{};
  vkGetImageMemoryRequirements(Device, Img, &Reqs);
  VkMemoryAllocateInfo AllocInfo{};
  AllocInfo.allocationSize = Reqs.size;
  AllocInfo.memoryTypeIndex = 0;
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &Memory), VK_SUCCESS);
  ASSERT_EQ(vkBindImageMemory(Device, Img, Memory, 0), VK_SUCCESS);

  auto *Base = static_cast<uint8_t *>(Obj->data());
  EXPECT_EQ(Obj->blockPointer(0, 0, 0, 0, 0), Base);
  EXPECT_EQ(Obj->blockPointer(0, 0, 1, 0, 0), Base + 16);
  EXPECT_EQ(Obj->blockPointer(0, 0, 0, 1, 0), Base + 32);
  EXPECT_EQ(Obj->blockPointer(0, 0, 1, 1, 0), Base + 48);

  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, Memory, nullptr);
}

/// Roadmap E16 (`VK_EXT_image_robustness`/`robustImageAccess`): a texel
/// coordinate, mip level, or array layer outside the image's own declared
/// extent must not fault -- `texelPointer` returns null instead of an
/// out-of-bounds pointer.
TEST_F(ImageTest, TexelPointerReturnsNullOutOfBounds) {
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  VkImage Img = createBoundImage2D(
      4, 4, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, Memory,
      /*MipLevels=*/2);
  auto *Obj = fromHandle<Image>(Img);

  // In-bounds: level 0 is 4x4, level 1 is 2x2.
  EXPECT_NE(Obj->texelPointer(0, 0, 3, 3, 0), nullptr);
  EXPECT_NE(Obj->texelPointer(1, 0, 1, 1, 0), nullptr);

  // Out-of-bounds X/Y at level 0.
  EXPECT_EQ(Obj->texelPointer(0, 0, 4, 0, 0), nullptr);
  EXPECT_EQ(Obj->texelPointer(0, 0, 0, 4, 0), nullptr);
  // In-bounds at level 0 but out-of-bounds at level 1's smaller extent.
  EXPECT_EQ(Obj->texelPointer(1, 0, 2, 0, 0), nullptr);
  EXPECT_EQ(Obj->texelPointer(1, 0, 0, 2, 0), nullptr);
  // Out-of-bounds mip level and array layer.
  EXPECT_EQ(Obj->texelPointer(2, 0, 0, 0, 0), nullptr);
  EXPECT_EQ(Obj->texelPointer(0, 1, 0, 0, 0), nullptr);

  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, Memory, nullptr);
}

/// The block-grid peer of `TexelPointerReturnsNullOutOfBounds`: an
/// out-of-bounds block coordinate returns null rather than an
/// out-of-bounds pointer (roadmap E16).
TEST_F(ImageTest, BlockPointerReturnsNullOutOfBounds) {
  VkImageCreateInfo ImageInfo{};
  ImageInfo.imageType = VK_IMAGE_TYPE_2D;
  ImageInfo.format = VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
  ImageInfo.extent = {6, 6, 1};
  ImageInfo.mipLevels = 1;
  ImageInfo.arrayLayers = 1;
  ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  ImageInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  VkImage Img = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateImage(Device, &ImageInfo, nullptr, &Img), VK_SUCCESS);
  auto *Obj = fromHandle<Image>(Img);

  VkMemoryRequirements Reqs{};
  vkGetImageMemoryRequirements(Device, Img, &Reqs);
  VkMemoryAllocateInfo AllocInfo{};
  AllocInfo.allocationSize = Reqs.size;
  AllocInfo.memoryTypeIndex = 0;
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &Memory), VK_SUCCESS);
  ASSERT_EQ(vkBindImageMemory(Device, Img, Memory, 0), VK_SUCCESS);

  // 6x6 texels is a 2x2 ASTC_4x4 block grid: (1, 1) is the last valid
  // block, (2, *)/(*, 2) are one block past it.
  EXPECT_NE(Obj->blockPointer(0, 0, 1, 1, 0), nullptr);
  EXPECT_EQ(Obj->blockPointer(0, 0, 2, 0, 0), nullptr);
  EXPECT_EQ(Obj->blockPointer(0, 0, 0, 2, 0), nullptr);

  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, Memory, nullptr);
}

/// (Roadmap H46) `texelPointer` resolves through `dataForRange`, not
/// `data() + ByteOffset` -- exercised directly against `bindSparseRange`
/// (what `vkQueueBindSparse` would call for a currently-unreachable sparse
/// image, same precedent as `BufferTest`'s
/// `BindSparseRangeAccumulatesWithoutDisturbingData`) since no live image
/// here can actually have more than one bound range otherwise. A 4x4
/// `R8G8B8A8_UNORM` image is 64 bytes (16 texels x 4 bytes); binding only
/// its first row (16 bytes) leaves the rest of the image in an unbound
/// gap -- texel (0, 0)'s own 4 bytes are fully covered, but a texel in
/// row 1 falls entirely in that unbound remainder and must return null,
/// the same "not fully resident" rule `TexelPointerReturnsNullOutOfBounds`
/// above already exercises for an out-of-declared-extent coordinate.
TEST_F(ImageTest, TexelPointerReturnsNullForUnboundSparseGap) {
  VkImageCreateInfo ImageInfo{};
  ImageInfo.imageType = VK_IMAGE_TYPE_2D;
  ImageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
  ImageInfo.extent = {4, 4, 1};
  ImageInfo.mipLevels = 1;
  ImageInfo.arrayLayers = 1;
  ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  ImageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
  VkImage Img = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateImage(Device, &ImageInfo, nullptr, &Img), VK_SUCCESS);
  auto *Obj = fromHandle<Image>(Img);
  ASSERT_EQ(Obj->sizeInBytes(), 64u);

  VkMemoryRequirements Reqs{};
  vkGetImageMemoryRequirements(Device, Img, &Reqs);
  VkMemoryAllocateInfo AllocInfo{};
  AllocInfo.allocationSize = Reqs.size;
  AllocInfo.memoryTypeIndex = 0;
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &Memory),
           VK_SUCCESS);

  // Bind only the first row (16 bytes) directly via `bindSparseRange`,
  // bypassing `vkBindImageMemory`'s whole-image `bindWhole` -- texel (0,
  // 0) (bytes [0, 4)) is fully covered, but a texel in row 1 (byte 16
  // onward) falls in the still-unbound remainder of the image.
  Obj->bindSparseRange(0, fromHandle<DeviceMemory>(Memory), 0, 16);
  EXPECT_TRUE(Obj->isBound());

  EXPECT_NE(Obj->texelPointer(0, 0, 0, 0, 0), nullptr);
  EXPECT_NE(Obj->texelPointer(0, 0, 3, 0, 0), nullptr);
  EXPECT_EQ(Obj->texelPointer(0, 0, 0, 1, 0), nullptr);

  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, Memory, nullptr);
}

/// The block-grid peer of `TexelPointerReturnsNullForUnboundSparseGap`:
/// `blockPointer` resolves through `dataForRange` too. A 4x4 ASTC_4x4
/// image is exactly one 16-byte block; `bindSparseRange` with
/// `Memory == nullptr` (the spec-legal "unbind this range" shape --
/// `MemoryBinding.h`'s own `bindRange` comment) leaves the image's one
/// block with no real backing memory at all, exercising the same
/// null-on-gap path `blockPointer`'s own `dataForRange` call now takes.
TEST_F(ImageTest, BlockPointerReturnsNullForUnboundSparseGap) {
  VkImageCreateInfo ImageInfo{};
  ImageInfo.imageType = VK_IMAGE_TYPE_2D;
  ImageInfo.format = VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
  ImageInfo.extent = {4, 4, 1};
  ImageInfo.mipLevels = 1;
  ImageInfo.arrayLayers = 1;
  ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  ImageInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  VkImage Img = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateImage(Device, &ImageInfo, nullptr, &Img), VK_SUCCESS);
  auto *Obj = fromHandle<Image>(Img);
  ASSERT_EQ(Obj->sizeInBytes(), 16u);

  Obj->bindSparseRange(0, nullptr, 0, 16);
  EXPECT_EQ(Obj->blockPointer(0, 0, 0, 0, 0), nullptr);

  vkDestroyImage(Device, Img, nullptr);
}

/// Roadmap E20: `computeSubresourceLayouts`' block-based rework, exercised
/// both through the info-only `vkGetDeviceImageMemoryRequirements` path
/// (matching `GetDeviceImageMemoryRequirementsMatchesLiveImage`'s own
/// pattern for a non-block-compressed format) and a live `Image` (roadmap
/// E22 made one constructible). A 6x6 ASTC_4x4 image (3 mips) rounds each
/// level's *block* extent up, not its texel extent: level 0 is 6x6 texels
/// -> ceil(6/4) = 2x2 blocks (64B); level 1 is 3x3 texels -> still
/// ceil(3/4) = 1x1 block (16B), not empty; level 2 is 1x1 texels -> 1x1
/// block (16B). Total 96 bytes, every ASTC block always 16 bytes
/// regardless of footprint (`bytesPerBlock`).
TEST_F(ImageTest, GetDeviceImageMemoryRequirementsForASTCBlockLayout) {
  VkImageCreateInfo ImageInfo{};
  ImageInfo.imageType = VK_IMAGE_TYPE_2D;
  ImageInfo.format = VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
  ImageInfo.extent = {6, 6, 1};
  ImageInfo.mipLevels = 3;
  ImageInfo.arrayLayers = 1;
  ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  ImageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;

  VkDeviceImageMemoryRequirements Info{};
  Info.pCreateInfo = &ImageInfo;
  VkMemoryRequirements2 Reqs2{};
  vkGetDeviceImageMemoryRequirements(Device, &Info, &Reqs2);
  EXPECT_EQ(Reqs2.memoryRequirements.size, 96u);

  VkImage Img = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateImage(Device, &ImageInfo, nullptr, &Img), VK_SUCCESS);
  EXPECT_EQ(fromHandle<Image>(Img)->sizeInBytes(), 96u);
  vkDestroyImage(Device, Img, nullptr);
}

/// Roadmap E4 (`VK_KHR_maintenance4`): the same requirements a live
/// `VkImage` of this shape would report, computed from its
/// `VkImageCreateInfo` alone -- no `vkCreateImage` call at all.
TEST_F(ImageTest, GetDeviceImageMemoryRequirementsMatchesLiveImage) {
  VkImageCreateInfo ImageInfo{};
  ImageInfo.imageType = VK_IMAGE_TYPE_2D;
  ImageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
  ImageInfo.extent = {4, 4, 1};
  ImageInfo.mipLevels = 3;
  ImageInfo.arrayLayers = 1;
  ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  ImageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;

  VkImage Img = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateImage(Device, &ImageInfo, nullptr, &Img), VK_SUCCESS);
  VkMemoryRequirements LiveReqs{};
  vkGetImageMemoryRequirements(Device, Img, &LiveReqs);
  vkDestroyImage(Device, Img, nullptr);

  VkDeviceImageMemoryRequirements Info{};
  Info.pCreateInfo = &ImageInfo;
  VkMemoryRequirements2 Reqs2{};
  vkGetDeviceImageMemoryRequirements(Device, &Info, &Reqs2);
  EXPECT_EQ(Reqs2.memoryRequirements.size, LiveReqs.size);
  EXPECT_EQ(Reqs2.memoryRequirements.alignment, LiveReqs.alignment);
  EXPECT_EQ(Reqs2.memoryRequirements.memoryTypeBits, LiveReqs.memoryTypeBits);
  // 4x4 (64B) + 2x2 (16B) + 1x1 (4B), same as `MipChainSizeIsSumOfLevels`.
  EXPECT_EQ(Reqs2.memoryRequirements.size, 84u);
}

/// An unsupported format/shape is not fatal -- unlike `vkCreateImage`, this
/// entrypoint has no `VkResult` to report it through, so it reports an
/// all-zero result instead of asserting or reading uninitialized state.
TEST_F(ImageTest, GetDeviceImageMemoryRequirementsZeroForUnsupportedFormat) {
  VkImageCreateInfo ImageInfo{};
  ImageInfo.imageType = VK_IMAGE_TYPE_2D;
  ImageInfo.format = VK_FORMAT_R16G16B16_UNORM;
  ImageInfo.extent = {1, 1, 1};
  ImageInfo.mipLevels = 1;
  ImageInfo.arrayLayers = 1;
  ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;

  VkDeviceImageMemoryRequirements Info{};
  Info.pCreateInfo = &ImageInfo;
  VkMemoryRequirements2 Reqs2{};
  Reqs2.memoryRequirements.size = 0xdeadbeef;
  vkGetDeviceImageMemoryRequirements(Device, &Info, &Reqs2);
  EXPECT_EQ(Reqs2.memoryRequirements.size, 0u);
}

/// Roadmap E4: no sparse residency is supported, so this always reports
/// zero sparse memory requirements, mirroring
/// `vkGetPhysicalDeviceSparseImageFormatProperties`'s own empty result.
TEST_F(ImageTest, GetDeviceImageSparseMemoryRequirementsReportsNone) {
  VkImageCreateInfo ImageInfo{};
  ImageInfo.imageType = VK_IMAGE_TYPE_2D;
  ImageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
  ImageInfo.extent = {4, 4, 1};
  ImageInfo.mipLevels = 1;
  ImageInfo.arrayLayers = 1;
  ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  ImageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;

  VkDeviceImageMemoryRequirements Info{};
  Info.pCreateInfo = &ImageInfo;
  uint32_t Count = 42;
  vkGetDeviceImageSparseMemoryRequirements(Device, &Info, &Count, nullptr);
  EXPECT_EQ(Count, 0u);
}

TEST_F(ImageTest, RejectsMultisample) {
  VkImageCreateInfo ImageInfo{};
  ImageInfo.imageType = VK_IMAGE_TYPE_2D;
  ImageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
  ImageInfo.extent = {4, 4, 1};
  ImageInfo.mipLevels = 1;
  ImageInfo.arrayLayers = 1;
  ImageInfo.samples = VK_SAMPLE_COUNT_4_BIT;
  // No `VK_IMAGE_USAGE_SAMPLED_BIT`/`_STORAGE_BIT`: this ICD's device
  // limits only advertise a >1 sample count for those two usages (see
  // PhysicalDeviceInfo.cpp), so a multisample image of any other usage
  // stays rejected, same as before multisample support existed at all.
  VkImage Img = VK_NULL_HANDLE;
  EXPECT_EQ(vkCreateImage(Device, &ImageInfo, nullptr, &Img),
            VK_ERROR_INITIALIZATION_FAILED);
}

TEST_F(ImageTest, AcceptsMultisampleForSampledOrStorageUsage) {
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  // 4x4 texels, 4 samples/texel, 4 bytes/sample: 4*4*4*4 = 256 bytes.
  VkImage Img = createBoundImage2D(4, 4, VK_IMAGE_USAGE_STORAGE_BIT, Memory,
                                   /*MipLevels=*/1, VK_SAMPLE_COUNT_4_BIT);
  ASSERT_NE(Img, VK_NULL_HANDLE);
  auto *Obj = fromHandle<Image>(Img);
  EXPECT_EQ(Obj->sampleCount(), 4u);
  EXPECT_EQ(Obj->sizeInBytes(), 256u);
  EXPECT_EQ(Obj->mipLayouts()[0].SampleStride, 4u);

  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, Memory, nullptr);
}

// (Roadmap H8f) A sampled-only depth image used to be able to request up
// to 8 samples: `Image.cpp`'s `supportedSampleCounts` intersected every
// `VK_IMAGE_USAGE_SAMPLED_BIT` image against
// `sampledImageColorSampleCounts` (1|2|4|8) regardless of the image's own
// format, never `sampledImageDepthSampleCounts` (`VK_SAMPLE_COUNT_1_BIT`
// only, PhysicalDeviceInfo.cpp) -- over-reporting a capability nothing
// downstream (no per-sample depth texel fetch existed yet) could honor.
// (Roadmap L309) `sampledImageDepthSampleCounts`/
// `sampledImageStencilSampleCounts` are now the same `1|2|4|8` mask as
// every other per-usage sample-count limit: `L73`/`L307` already made a
// `Plain2DMS`/`Array2DMS` sampled image's per-sample `OpImageFetch`
// shape-classified, not format-classified, so depth/stencil sampled
// images were never actually missing support by the time this capability
// was still advertised as `VK_SAMPLE_COUNT_1_BIT`-only --
// `dEQP-VK.glsl.builtin_var.fragdepth.*_multisample_*` exercises exactly
// this shape (a `sampler2DMS`/`texelFetch(..., gl_SampleID)` validation
// pass against its own rendered depth attachment) and was failing at
// `vkCreateImage` purely because of this stale, too-conservative limit.
TEST_F(ImageTest, AcceptsMultisampleSampledDepthImage) {
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  VkImage Img = createBoundImage2DWithFormat(
      VK_FORMAT_D32_SFLOAT, 4, 4, VK_IMAGE_USAGE_SAMPLED_BIT, Memory,
      /*MipLevels=*/1, VK_SAMPLE_COUNT_4_BIT);
  EXPECT_NE(Img, VK_NULL_HANDLE);
  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, Memory, nullptr);
}

// The stencil-only counterpart of `AcceptsMultisampleSampledDepthImage`.
TEST_F(ImageTest, AcceptsMultisampleSampledStencilImage) {
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  VkImage Img = createBoundImage2DWithFormat(
      VK_FORMAT_S8_UINT, 4, 4, VK_IMAGE_USAGE_SAMPLED_BIT, Memory,
      /*MipLevels=*/1, VK_SAMPLE_COUNT_4_BIT);
  EXPECT_NE(Img, VK_NULL_HANDLE);
  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, Memory, nullptr);
}

// A single-sample sampled depth/stencil image is unaffected by H8f's own
// fix -- `VK_SAMPLE_COUNT_1_BIT` is always in every one of this device's
// per-usage sample-count masks, color or not.
TEST_F(ImageTest, AcceptsSingleSampleSampledDepthImage) {
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  VkImage Img = createBoundImage2DWithFormat(
      VK_FORMAT_D32_SFLOAT, 4, 4, VK_IMAGE_USAGE_SAMPLED_BIT, Memory);
  EXPECT_NE(Img, VK_NULL_HANDLE);
  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, Memory, nullptr);
}

// (Roadmap L311) A multisample image created with *only*
// `VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT` as its attachment-shaped usage
// (plus non-attachment `TRANSFER_SRC_BIT`/`_DST_BIT`, and deliberately no
// `COLOR_ATTACHMENT_BIT`/`DEPTH_STENCIL_ATTACHMENT_BIT` of its own) used
// to be wrongly rejected: `supportedSampleCounts` (Image.cpp) never
// checked `INPUT_ATTACHMENT_BIT` at all, so `Constrained` stayed false
// and the image fell through to the unconditional
// `VK_SAMPLE_COUNT_1_BIT`-only default -- even though this device's own
// `framebufferColorSampleCounts` is `1|2|4|8`, same as every other
// attachment-shaped usage. Found via
// `dEQP-VK.api.copy_and_blit.{copy_commands2,dedicated_allocation}.
// resolve_image.whole_copy_before_resolving_no_cab.*`, whose own
// intermediate "no barrier" copy-destination image uses exactly this
// `TRANSFER_SRC_BIT | TRANSFER_DST_BIT | INPUT_ATTACHMENT_BIT`
// combination at 2/4/8 samples.
TEST_F(ImageTest, AcceptsMultisampleInputAttachmentOnlyImage) {
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  VkImage Img = createBoundImage2D(
      4, 4,
      VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
          VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT,
      Memory, /*MipLevels=*/1, VK_SAMPLE_COUNT_4_BIT);
  EXPECT_NE(Img, VK_NULL_HANDLE);
  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, Memory, nullptr);
}

// The depth-format counterpart of
// `AcceptsMultisampleInputAttachmentOnlyImage`: an input-attachment-only
// multisample image of a depth format must be constrained by
// `framebufferDepthSampleCounts` (also `1|2|4|8`), not left unconstrained
// or constrained by the color mask instead.
TEST_F(ImageTest, AcceptsMultisampleInputAttachmentOnlyDepthImage) {
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  VkImage Img = createBoundImage2DWithFormat(
      VK_FORMAT_D32_SFLOAT, 4, 4,
      VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
          VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT,
      Memory, /*MipLevels=*/1, VK_SAMPLE_COUNT_4_BIT);
  EXPECT_NE(Img, VK_NULL_HANDLE);
  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, Memory, nullptr);
}

TEST_F(ImageTest, MultisampleImageRejectsBufferCopy) {
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  VkImage Img = createBoundImage2D(
      2, 2,
      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
          VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
      Memory, /*MipLevels=*/1, VK_SAMPLE_COUNT_2_BIT);

  VkBufferCreateInfo BufferInfo{};
  BufferInfo.size = 2 * 2 * 2 * 4; // width * height * samples * texel size.
  BufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
  VkBuffer Buf = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBuffer(Device, &BufferInfo, nullptr, &Buf), VK_SUCCESS);
  VkMemoryAllocateInfo AllocInfo{};
  AllocInfo.allocationSize = BufferInfo.size;
  AllocInfo.memoryTypeIndex = 0;
  VkDeviceMemory BufMemory = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &BufMemory),
            VK_SUCCESS);
  ASSERT_EQ(vkBindBufferMemory(Device, Buf, BufMemory, 0), VK_SUCCESS);

  VkCommandPoolCreateInfo PoolInfo{};
  VkCommandPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateCommandPool(Device, &PoolInfo, nullptr, &Pool), VK_SUCCESS);
  VkCommandBufferAllocateInfo CmdAllocInfo{};
  CmdAllocInfo.commandPool = Pool;
  CmdAllocInfo.commandBufferCount = 1;
  VkCommandBuffer CmdBuf = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateCommandBuffers(Device, &CmdAllocInfo, &CmdBuf),
            VK_SUCCESS);
  VkCommandBufferBeginInfo BeginInfo{};
  ASSERT_EQ(vkBeginCommandBuffer(CmdBuf, &BeginInfo), VK_SUCCESS);
  VkBufferImageCopy Region{};
  Region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  Region.imageExtent = {2, 2, 1};
  vkCmdCopyBufferToImage(CmdBuf, Buf, Img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         1, &Region);
  ASSERT_EQ(vkEndCommandBuffer(CmdBuf), VK_SUCCESS);

  EXPECT_THAT_ERROR(executeCommandBuffer(*fromHandle<CommandBuffer>(CmdBuf)),
                    llvm::Failed());

  vkDestroyCommandPool(Device, Pool, nullptr);
  vkDestroyBuffer(Device, Buf, nullptr);
  vkFreeMemory(Device, BufMemory, nullptr);
  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, Memory, nullptr);
}

TEST_F(ImageTest, CreateViewAndSampler) {
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  VkImage Img = createBoundImage2D(4, 4, VK_IMAGE_USAGE_SAMPLED_BIT, Memory);

  VkImageViewCreateInfo ViewInfo{};
  ViewInfo.image = Img;
  ViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
  ViewInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
  ViewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  VkImageView View = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateImageView(Device, &ViewInfo, nullptr, &View), VK_SUCCESS);
  EXPECT_EQ(fromHandle<ImageView>(View)->image(), fromHandle<Image>(Img));
  EXPECT_EQ(fromHandle<ImageView>(View)->dimension(),
            feme::cpu::ImageDimension::Texture2D);

  VkSamplerCreateInfo SamplerInfo{};
  SamplerInfo.magFilter = VK_FILTER_LINEAR;
  SamplerInfo.minFilter = VK_FILTER_NEAREST;
  SamplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  VkSampler Samp = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateSampler(Device, &SamplerInfo, nullptr, &Samp), VK_SUCCESS);
  const feme::cpu::FemeSamplerDescriptor &Desc =
      fromHandle<Sampler>(Samp)->descriptor();
  EXPECT_EQ(Desc.MagFilter,
            static_cast<uint32_t>(feme::cpu::SamplerFilter::Linear));
  EXPECT_EQ(Desc.MinFilter,
            static_cast<uint32_t>(feme::cpu::SamplerFilter::Nearest));
  EXPECT_EQ(Desc.AddressU,
            static_cast<uint32_t>(feme::cpu::SamplerAddressMode::ClampToEdge));

  vkDestroySampler(Device, Samp, nullptr);
  vkDestroyImageView(Device, View, nullptr);
  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, Memory, nullptr);
}

TEST_F(ImageTest, CreateAndDestroySamplerYcbcrConversion) {
  VkSamplerYcbcrConversionCreateInfo ConvInfo{};
  ConvInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO;
  ConvInfo.format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
  ConvInfo.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
  ConvInfo.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_NARROW;
  ConvInfo.components = {VK_COMPONENT_SWIZZLE_IDENTITY,
                          VK_COMPONENT_SWIZZLE_IDENTITY,
                          VK_COMPONENT_SWIZZLE_IDENTITY,
                          VK_COMPONENT_SWIZZLE_IDENTITY};
  ConvInfo.chromaFilter = VK_FILTER_NEAREST;

  VkSamplerYcbcrConversion Conv = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateSamplerYcbcrConversion(Device, &ConvInfo, nullptr, &Conv),
            VK_SUCCESS);
  ASSERT_NE(Conv, static_cast<VkSamplerYcbcrConversion>(VK_NULL_HANDLE));
  EXPECT_EQ(fromHandle<SamplerYcbcrConversion>(Conv)->format(),
            VK_FORMAT_G8_B8R8_2PLANE_420_UNORM);

  vkDestroySamplerYcbcrConversion(Device, Conv, nullptr);
  // VK_NULL_HANDLE is a legal, explicitly no-op argument per spec.
  vkDestroySamplerYcbcrConversion(Device, VK_NULL_HANDLE, nullptr);
}

TEST_F(ImageTest, YcbcrPlanesTransferAndReconstruct) {
  for (VkFormat Format : {VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
                          VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM}) {
    VkDeviceMemory Memory;
    VkImage Handle = createBoundImage2DWithFormat(
        Format, 4, 4,
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
            VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        Memory);
    Image &Img = *fromHandle<Image>(Handle);
    ASSERT_EQ(Img.sizeInBytes(), 24u);
    EXPECT_EQ(Img.planeLayouts()[1].Offset, 16u);
    if (Img.planeCount() == 3)
      EXPECT_EQ(Img.planeLayouts()[2].Offset, 20u);
    std::array<uint8_t, 32> Source{};
    std::fill_n(Source.begin(), 16, 16);
    std::fill(Source.begin() + 16, Source.end(), 128);
    for (unsigned Plane = 0; Plane != Img.planeCount(); ++Plane) {
      VkBufferImageCopy Copy{};
      Copy.bufferOffset = Img.planeLayouts()[Plane].Offset;
      Copy.imageSubresource = {
          VkImageAspectFlags(VK_IMAGE_ASPECT_PLANE_0_BIT << Plane), 0, 0, 1};
      Copy.imageExtent = Plane ? VkExtent3D{2, 2, 1} : VkExtent3D{4, 4, 1};
      ASSERT_THAT_ERROR(
          copyBufferImageRegion(Img, true, Source.data(), Source.size(), Copy),
          llvm::Succeeded());
      VkImageSubresource Subresource{Copy.imageSubresource.aspectMask, 0, 0};
      VkSubresourceLayout Layout{};
      vkGetImageSubresourceLayout(Device, Handle, &Subresource, &Layout);
      EXPECT_EQ(Layout.offset, Copy.bufferOffset);
      EXPECT_EQ(Layout.rowPitch, Plane ? 2u * Img.planeElementSize(Plane) : 4u);
      std::array<uint8_t, 32> Roundtrip{};
      ASSERT_THAT_ERROR(copyBufferImageRegion(Img, false, Roundtrip.data(),
                                              Roundtrip.size(), Copy),
                        llvm::Succeeded());
      EXPECT_EQ(std::memcmp(Roundtrip.data() + Layout.offset,
                            Source.data() + Layout.offset, Layout.size),
                0);
    }
    VkSamplerYcbcrConversionCreateInfo Conversion{};
    Conversion.format = Format;
    Conversion.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_601;
    Conversion.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_NARROW;
    auto Decoded = decodeYcbcrImageForSampling(Img, 0, 0, Conversion);
    ASSERT_THAT_EXPECTED(Decoded, llvm::Succeeded());
    std::array<float, 4> Color;
    std::memcpy(Color.data(), Decoded->Texels.data(), sizeof(Color));
    EXPECT_NEAR(Color[0], 0, 1e-6);
    EXPECT_NEAR(Color[1], 0, 1e-6);
    EXPECT_NEAR(Color[2], 0, 1e-6);
    EXPECT_FLOAT_EQ(Color[3], 1);
    // Nonuniform Cr distinguishes adjacent reconstructed chroma samples.
    auto *Cr = static_cast<uint8_t *>(
        Img.planePointer(Img.planeCount() == 2 ? 1 : 2, 1, 0));
    Cr[Img.planeCount() == 2 ? 1 : 0] = 240;
    Decoded = decodeYcbcrImageForSampling(Img, 0, 0, Conversion);
    ASSERT_THAT_EXPECTED(Decoded, llvm::Succeeded());
    std::memcpy(Color.data(), Decoded->Texels.data() + sizeof(Color),
                sizeof(Color));
    EXPECT_NEAR(Color[0], 0, 1e-6);
    std::memcpy(Color.data(), Decoded->Texels.data() + 2 * sizeof(Color),
                sizeof(Color));
    EXPECT_NEAR(Color[0], .701, 1e-6);
    EXPECT_NEAR(Color[2], 0, 1e-6);
    auto Invalid = decodeYcbcrImageForSampling(Img, 1, 0, Conversion);
    ASSERT_THAT_EXPECTED(Invalid, llvm::Failed());
    vkDestroyImage(Device, Handle, nullptr);
    vkFreeMemory(Device, Memory, nullptr);
  }
}

TEST(YcbcrConversion, RangeMappingAndModels) {
  VkSamplerYcbcrConversionCreateInfo Conversion{};
  Conversion.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_601;
  Conversion.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_NARROW;
  auto Color =
      convertYcbcrColor({128. / 255, 235. / 255, 128. / 255, .25}, Conversion);
  EXPECT_NEAR(Color[0], 1, 1e-12);
  EXPECT_NEAR(Color[1], 1, 1e-12);
  EXPECT_NEAR(Color[2], 1, 1e-12);
  EXPECT_EQ(Color[3], .25);
  Conversion.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_IDENTITY;
  Conversion.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
  Conversion.components.r = VK_COMPONENT_SWIZZLE_B;
  Conversion.components.b = VK_COMPONENT_SWIZZLE_R;
  Color = convertYcbcrColor({1, .25, 128. / 255, 1}, Conversion);
  EXPECT_EQ(Color[0], 0);
  EXPECT_EQ(Color[1], .25);
  EXPECT_NEAR(Color[2], 127. / 255, 1e-12);
  Conversion.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_RGB_IDENTITY;
  Conversion.components.r = VK_COMPONENT_SWIZZLE_ONE;
  Conversion.components.a = VK_COMPONENT_SWIZZLE_ZERO;
  Color = convertYcbcrColor({.1, .2, .3, .4}, Conversion);
  EXPECT_EQ(Color, (std::array<double, 4>{1, .2, .1, 0}));
}

TEST_F(ImageTest, YcbcrConversionSnapshotsSurviveObjectDestruction) {
  VkSamplerYcbcrConversionCreateInfo Conversion{};
  Conversion.sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO;
  Conversion.format = VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM;
  Conversion.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
  VkSamplerYcbcrConversion Handle;
  ASSERT_EQ(
      vkCreateSamplerYcbcrConversion(Device, &Conversion, nullptr, &Handle),
      VK_SUCCESS);
  VkSamplerYcbcrConversionInfo Info{};
  Info.sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO;
  Info.conversion = Handle;
  VkSamplerReductionModeCreateInfo Reduction{};
  Reduction.sType = VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO;
  Reduction.reductionMode = VK_SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE;
  for (bool ConversionFirst : {false, true}) {
    Info.pNext = ConversionFirst ? &Reduction : nullptr;
    Reduction.pNext = ConversionFirst ? nullptr : &Info;
    VkSamplerCreateInfo SamplerInfo{};
    SamplerInfo.pNext =
        ConversionFirst ? static_cast<void *>(&Info) : &Reduction;
    VkSampler SamplerHandle;
    ASSERT_EQ(vkCreateSampler(Device, &SamplerInfo, nullptr, &SamplerHandle),
              VK_SUCCESS);
    const auto &Snapshot = fromHandle<Sampler>(SamplerHandle)->conversion();
    ASSERT_TRUE(Snapshot);
    EXPECT_EQ(Snapshot->ycbcrModel,
              VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709);
    EXPECT_EQ(Snapshot->pNext, nullptr);
    vkDestroySampler(Device, SamplerHandle, nullptr);
  }
  VkDeviceMemory Memory;
  VkImage ImageHandle = createBoundImage2DWithFormat(
      Conversion.format, 4, 4, VK_IMAGE_USAGE_SAMPLED_BIT, Memory);
  Info.pNext = nullptr;
  VkImageViewCreateInfo ViewInfo{};
  ViewInfo.pNext = &Info;
  ViewInfo.image = ImageHandle;
  ViewInfo.format = Conversion.format;
  ViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
  ViewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  VkImageView ViewHandle;
  ASSERT_EQ(vkCreateImageView(Device, &ViewInfo, nullptr, &ViewHandle),
            VK_SUCCESS);
  vkDestroySamplerYcbcrConversion(Device, Handle, nullptr);
  ASSERT_TRUE(fromHandle<ImageView>(ViewHandle)->conversion());
  EXPECT_EQ(fromHandle<ImageView>(ViewHandle)->conversion()->format,
            Conversion.format);
  vkDestroyImageView(Device, ViewHandle, nullptr);
  vkDestroyImage(Device, ImageHandle, nullptr);
  vkFreeMemory(Device, Memory, nullptr);
}

TEST_F(ImageTest, ImageFormatProperties2ReportsConversionDescriptorCount) {
  VkPhysicalDeviceImageFormatInfo2 Info{};
  Info.format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
  Info.type = VK_IMAGE_TYPE_2D;
  Info.tiling = VK_IMAGE_TILING_OPTIMAL;
  Info.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
  VkSamplerYcbcrConversionImageFormatProperties Conversion{};
  Conversion.sType =
      VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_IMAGE_FORMAT_PROPERTIES;
  Conversion.combinedImageSamplerDescriptorCount = 0xdeadbeef;
  VkImageFormatProperties2 Properties{};
  Properties.pNext = &Conversion;
  ASSERT_EQ(
      vkGetPhysicalDeviceImageFormatProperties2(Physical, &Info, &Properties),
      VK_SUCCESS);
  EXPECT_EQ(Conversion.combinedImageSamplerDescriptorCount, 1u);
  EXPECT_EQ(Properties.imageFormatProperties.maxMipLevels, 1u);
  EXPECT_EQ(Properties.imageFormatProperties.maxArrayLayers, 1u);
  EXPECT_EQ(Properties.imageFormatProperties.sampleCounts,
            VK_SAMPLE_COUNT_1_BIT);
  Info.flags = VK_IMAGE_CREATE_DISJOINT_BIT;
  EXPECT_EQ(
      vkGetPhysicalDeviceImageFormatProperties2(Physical, &Info, &Properties),
      VK_ERROR_FORMAT_NOT_SUPPORTED);
  EXPECT_EQ(Properties.imageFormatProperties.maxExtent.width, 0u);
  EXPECT_EQ(Conversion.combinedImageSamplerDescriptorCount, 0u);
  Info.flags = 0;
  VkPhysicalDeviceExternalImageFormatInfo External{};
  External.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO;
  External.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
  Info.pNext = &External;
  VkExternalImageFormatProperties ExternalProperties{};
  ExternalProperties.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES;
  ExternalProperties.externalMemoryProperties.externalMemoryFeatures =
      VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT;
  Properties.pNext = &ExternalProperties;
  EXPECT_EQ(
      vkGetPhysicalDeviceImageFormatProperties2(Physical, &Info, &Properties),
      VK_ERROR_FORMAT_NOT_SUPPORTED);
  EXPECT_EQ(ExternalProperties.externalMemoryProperties.externalMemoryFeatures,
            0u);
}

TEST_F(ImageTest, LayoutTrackingViaPipelineBarrier) {
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  VkImage Img = createBoundImage2D(4, 4, VK_IMAGE_USAGE_STORAGE_BIT, Memory);
  auto *Obj = fromHandle<Image>(Img);
  EXPECT_EQ(Obj->layout(0, 0), VK_IMAGE_LAYOUT_UNDEFINED);

  VkCommandPoolCreateInfo PoolInfo{};
  VkCommandPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateCommandPool(Device, &PoolInfo, nullptr, &Pool), VK_SUCCESS);
  VkCommandBufferAllocateInfo AllocInfo{};
  AllocInfo.commandPool = Pool;
  AllocInfo.commandBufferCount = 1;
  VkCommandBuffer CmdBuf = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateCommandBuffers(Device, &AllocInfo, &CmdBuf), VK_SUCCESS);

  VkCommandBufferBeginInfo BeginInfo{};
  ASSERT_EQ(vkBeginCommandBuffer(CmdBuf, &BeginInfo), VK_SUCCESS);

  VkImageMemoryBarrier Barrier{};
  Barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  Barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
  Barrier.image = Img;
  Barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vkCmdPipelineBarrier(CmdBuf, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0,
                       nullptr, 1, &Barrier);
  ASSERT_EQ(vkEndCommandBuffer(CmdBuf), VK_SUCCESS);

  ASSERT_THAT_ERROR(executeCommandBuffer(*fromHandle<CommandBuffer>(CmdBuf)),
                    llvm::Succeeded());
  EXPECT_EQ(Obj->layout(0, 0), VK_IMAGE_LAYOUT_GENERAL);

  vkDestroyCommandPool(Device, Pool, nullptr);
  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, Memory, nullptr);
}

// Roadmap E3: mirrors `LayoutTrackingViaPipelineBarrier` above through
// `vkCmdPipelineBarrier2`'s `VkDependencyInfo`/`VkImageMemoryBarrier2`
// (2-stage/2-access-mask) shape, translated down to the identical
// `ImageLayoutTransition` payload.
TEST_F(ImageTest, LayoutTrackingViaPipelineBarrier2) {
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  VkImage Img = createBoundImage2D(4, 4, VK_IMAGE_USAGE_STORAGE_BIT, Memory);
  auto *Obj = fromHandle<Image>(Img);
  EXPECT_EQ(Obj->layout(0, 0), VK_IMAGE_LAYOUT_UNDEFINED);

  VkCommandPoolCreateInfo PoolInfo{};
  VkCommandPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateCommandPool(Device, &PoolInfo, nullptr, &Pool), VK_SUCCESS);
  VkCommandBufferAllocateInfo AllocInfo{};
  AllocInfo.commandPool = Pool;
  AllocInfo.commandBufferCount = 1;
  VkCommandBuffer CmdBuf = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateCommandBuffers(Device, &AllocInfo, &CmdBuf), VK_SUCCESS);

  VkCommandBufferBeginInfo BeginInfo{};
  ASSERT_EQ(vkBeginCommandBuffer(CmdBuf, &BeginInfo), VK_SUCCESS);

  VkImageMemoryBarrier2 Barrier{};
  Barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
  Barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  Barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
  Barrier.image = Img;
  Barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  VkDependencyInfo DepInfo{};
  DepInfo.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
  DepInfo.imageMemoryBarrierCount = 1;
  DepInfo.pImageMemoryBarriers = &Barrier;
  vkCmdPipelineBarrier2(CmdBuf, &DepInfo);
  ASSERT_EQ(vkEndCommandBuffer(CmdBuf), VK_SUCCESS);

  ASSERT_THAT_ERROR(executeCommandBuffer(*fromHandle<CommandBuffer>(CmdBuf)),
                    llvm::Succeeded());
  EXPECT_EQ(Obj->layout(0, 0), VK_IMAGE_LAYOUT_GENERAL);

  vkDestroyCommandPool(Device, Pool, nullptr);
  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, Memory, nullptr);
}

TEST_F(ImageTest, CopyBufferToImageAndBack) {
  VkDeviceMemory ImageMemory = VK_NULL_HANDLE;
  VkImage Img = createBoundImage2D(
      2, 2, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
      ImageMemory);

  std::vector<uint8_t> SrcPixels(2 * 2 * 4);
  for (size_t I = 0; I != SrcPixels.size(); ++I)
    SrcPixels[I] = static_cast<uint8_t>(I + 1);

  VkBufferCreateInfo BufferInfo{};
  BufferInfo.size = SrcPixels.size();
  BufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
  VkBuffer SrcBuf = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBuffer(Device, &BufferInfo, nullptr, &SrcBuf), VK_SUCCESS);
  VkMemoryAllocateInfo SrcAllocInfo{};
  SrcAllocInfo.allocationSize = SrcPixels.size();
  SrcAllocInfo.memoryTypeIndex = 0;
  VkDeviceMemory SrcMemory = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateMemory(Device, &SrcAllocInfo, nullptr, &SrcMemory),
            VK_SUCCESS);
  ASSERT_EQ(vkBindBufferMemory(Device, SrcBuf, SrcMemory, 0), VK_SUCCESS);
  std::memcpy(fromHandle<Buffer>(SrcBuf)->data(), SrcPixels.data(),
              SrcPixels.size());

  VkBufferCreateInfo DstBufferInfo{};
  DstBufferInfo.size = SrcPixels.size();
  DstBufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  VkBuffer DstBuf = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBuffer(Device, &DstBufferInfo, nullptr, &DstBuf),
            VK_SUCCESS);
  VkDeviceMemory DstMemory = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateMemory(Device, &SrcAllocInfo, nullptr, &DstMemory),
            VK_SUCCESS);
  ASSERT_EQ(vkBindBufferMemory(Device, DstBuf, DstMemory, 0), VK_SUCCESS);

  VkCommandPoolCreateInfo PoolInfo{};
  VkCommandPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateCommandPool(Device, &PoolInfo, nullptr, &Pool), VK_SUCCESS);
  VkCommandBufferAllocateInfo CmdAllocInfo{};
  CmdAllocInfo.commandPool = Pool;
  CmdAllocInfo.commandBufferCount = 1;
  VkCommandBuffer CmdBuf = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateCommandBuffers(Device, &CmdAllocInfo, &CmdBuf),
            VK_SUCCESS);

  VkCommandBufferBeginInfo BeginInfo{};
  ASSERT_EQ(vkBeginCommandBuffer(CmdBuf, &BeginInfo), VK_SUCCESS);
  VkBufferImageCopy Region{};
  Region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  Region.imageExtent = {2, 2, 1};
  vkCmdCopyBufferToImage(CmdBuf, SrcBuf, Img,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Region);
  vkCmdCopyImageToBuffer(CmdBuf, Img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         DstBuf, 1, &Region);
  ASSERT_EQ(vkEndCommandBuffer(CmdBuf), VK_SUCCESS);

  ASSERT_THAT_ERROR(executeCommandBuffer(*fromHandle<CommandBuffer>(CmdBuf)),
                    llvm::Succeeded());
  EXPECT_EQ(std::memcmp(fromHandle<Buffer>(DstBuf)->data(), SrcPixels.data(),
                        SrcPixels.size()),
            0);

  vkDestroyCommandPool(Device, Pool, nullptr);
  vkDestroyBuffer(Device, SrcBuf, nullptr);
  vkDestroyBuffer(Device, DstBuf, nullptr);
  vkFreeMemory(Device, SrcMemory, nullptr);
  vkFreeMemory(Device, DstMemory, nullptr);
  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, ImageMemory, nullptr);
}

/// Roadmap: `VK_KHR_maintenance5` (advertised -- PhysicalDeviceInfo.cpp)
/// allows `VkImageSubresourceLayers::layerCount` to be
/// `VK_REMAINING_ARRAY_LAYERS`, meaning "every layer from `baseArrayLayer`
/// to the image's own last one". `copyBufferImageRegion` (CommandBuffer.cpp)
/// used to loop `Layer != Region.imageSubresource.layerCount` directly --
/// with the sentinel's literal `0xFFFFFFFF` value, that is an effectively
/// infinite loop (confirmed hanging `deqp-vk`'s own
/// `buffer_to_image.*.array_all_remaining_layers` cases), not a large but
/// finite one. This only reaches layers 1 and 2 of a 3-layer image (never
/// layer 0, and never runs anywhere near 0xFFFFFFFF iterations), directly
/// exercising `Image::resolvedLayerCount`'s subtraction.
TEST_F(ImageTest, CopyBufferToImageWithRemainingArrayLayers) {
  VkDeviceMemory ImageMemory = VK_NULL_HANDLE;
  VkImage Img = createBoundImage2D(2, 2, VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                   ImageMemory, /*MipLevels=*/1,
                                   VK_SAMPLE_COUNT_1_BIT, /*ArrayLayers=*/3);
  auto *ImgObj = fromHandle<Image>(Img);

  std::vector<uint8_t> SrcPixels(2 * 2 * 4 * 2); // Two layers' worth.
  for (size_t I = 0; I != SrcPixels.size(); ++I)
    SrcPixels[I] = static_cast<uint8_t>(I + 1);

  VkBufferCreateInfo BufferInfo{};
  BufferInfo.size = SrcPixels.size();
  BufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
  VkBuffer SrcBuf = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBuffer(Device, &BufferInfo, nullptr, &SrcBuf), VK_SUCCESS);
  VkMemoryAllocateInfo SrcAllocInfo{};
  SrcAllocInfo.allocationSize = SrcPixels.size();
  SrcAllocInfo.memoryTypeIndex = 0;
  VkDeviceMemory SrcMemory = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateMemory(Device, &SrcAllocInfo, nullptr, &SrcMemory),
            VK_SUCCESS);
  ASSERT_EQ(vkBindBufferMemory(Device, SrcBuf, SrcMemory, 0), VK_SUCCESS);
  std::memcpy(fromHandle<Buffer>(SrcBuf)->data(), SrcPixels.data(),
              SrcPixels.size());

  VkCommandPoolCreateInfo PoolInfo{};
  VkCommandPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateCommandPool(Device, &PoolInfo, nullptr, &Pool), VK_SUCCESS);
  VkCommandBufferAllocateInfo CmdAllocInfo{};
  CmdAllocInfo.commandPool = Pool;
  CmdAllocInfo.commandBufferCount = 1;
  VkCommandBuffer CmdBuf = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateCommandBuffers(Device, &CmdAllocInfo, &CmdBuf),
            VK_SUCCESS);

  VkCommandBufferBeginInfo BeginInfo{};
  ASSERT_EQ(vkBeginCommandBuffer(CmdBuf, &BeginInfo), VK_SUCCESS);
  VkBufferImageCopy Region{};
  Region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, /*baseArrayLayer=*/1,
                             VK_REMAINING_ARRAY_LAYERS};
  Region.imageExtent = {2, 2, 1};
  vkCmdCopyBufferToImage(CmdBuf, SrcBuf, Img,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Region);
  ASSERT_EQ(vkEndCommandBuffer(CmdBuf), VK_SUCCESS);

  ASSERT_THAT_ERROR(executeCommandBuffer(*fromHandle<CommandBuffer>(CmdBuf)),
                    llvm::Succeeded());

  EXPECT_EQ(std::memcmp(ImgObj->texelPointer(0, 1, 0, 0, 0), SrcPixels.data(),
                        SrcPixels.size()),
            0);

  vkDestroyCommandPool(Device, Pool, nullptr);
  vkDestroyBuffer(Device, SrcBuf, nullptr);
  vkFreeMemory(Device, SrcMemory, nullptr);
  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, ImageMemory, nullptr);
}

TEST_F(ImageTest, CopyImageToImage) {
  VkDeviceMemory SrcMemory = VK_NULL_HANDLE;
  VkImage SrcImg =
      createBoundImage2D(2, 2, VK_IMAGE_USAGE_TRANSFER_SRC_BIT, SrcMemory);
  VkDeviceMemory DstMemory = VK_NULL_HANDLE;
  VkImage DstImg =
      createBoundImage2D(2, 2, VK_IMAGE_USAGE_TRANSFER_DST_BIT, DstMemory);

  auto *SrcObj = fromHandle<Image>(SrcImg);
  for (uint32_t I = 0; I != SrcObj->sizeInBytes(); ++I)
    static_cast<uint8_t *>(SrcObj->data())[I] = static_cast<uint8_t>(I + 5);

  VkCommandPoolCreateInfo PoolInfo{};
  VkCommandPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateCommandPool(Device, &PoolInfo, nullptr, &Pool), VK_SUCCESS);
  VkCommandBufferAllocateInfo CmdAllocInfo{};
  CmdAllocInfo.commandPool = Pool;
  CmdAllocInfo.commandBufferCount = 1;
  VkCommandBuffer CmdBuf = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateCommandBuffers(Device, &CmdAllocInfo, &CmdBuf),
            VK_SUCCESS);

  VkCommandBufferBeginInfo BeginInfo{};
  ASSERT_EQ(vkBeginCommandBuffer(CmdBuf, &BeginInfo), VK_SUCCESS);
  VkImageCopy Region{};
  Region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  Region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  Region.extent = {2, 2, 1};
  vkCmdCopyImage(CmdBuf, SrcImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, DstImg,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Region);
  ASSERT_EQ(vkEndCommandBuffer(CmdBuf), VK_SUCCESS);

  ASSERT_THAT_ERROR(executeCommandBuffer(*fromHandle<CommandBuffer>(CmdBuf)),
                    llvm::Succeeded());

  auto *DstObj = fromHandle<Image>(DstImg);
  EXPECT_EQ(std::memcmp(SrcObj->data(), DstObj->data(), SrcObj->sizeInBytes()),
            0);

  vkDestroyCommandPool(Device, Pool, nullptr);
  vkDestroyImage(Device, SrcImg, nullptr);
  vkDestroyImage(Device, DstImg, nullptr);
  vkFreeMemory(Device, SrcMemory, nullptr);
  vkFreeMemory(Device, DstMemory, nullptr);
}

/// `runCopyImage`'s own `srcSubresource.layerCount` loop had the same
/// unresolved-`VK_REMAINING_ARRAY_LAYERS` bug `runCopyBufferToImage`'s
/// regression test above documents; this is its `vkCmdCopyImage` peer,
/// copying the last two of a three-layer image's layers into a
/// same-sized two-layer destination.
TEST_F(ImageTest, CopyImageWithRemainingArrayLayers) {
  VkDeviceMemory SrcMemory = VK_NULL_HANDLE;
  VkImage SrcImg = createBoundImage2D(2, 2, VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                      SrcMemory, /*MipLevels=*/1,
                                      VK_SAMPLE_COUNT_1_BIT, /*ArrayLayers=*/3);
  VkDeviceMemory DstMemory = VK_NULL_HANDLE;
  VkImage DstImg = createBoundImage2D(2, 2, VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                      DstMemory, /*MipLevels=*/1,
                                      VK_SAMPLE_COUNT_1_BIT, /*ArrayLayers=*/2);

  auto *SrcObj = fromHandle<Image>(SrcImg);
  for (uint32_t I = 0; I != SrcObj->sizeInBytes(); ++I)
    static_cast<uint8_t *>(SrcObj->data())[I] = static_cast<uint8_t>(I + 5);

  VkCommandPoolCreateInfo PoolInfo{};
  VkCommandPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateCommandPool(Device, &PoolInfo, nullptr, &Pool), VK_SUCCESS);
  VkCommandBufferAllocateInfo CmdAllocInfo{};
  CmdAllocInfo.commandPool = Pool;
  CmdAllocInfo.commandBufferCount = 1;
  VkCommandBuffer CmdBuf = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateCommandBuffers(Device, &CmdAllocInfo, &CmdBuf),
            VK_SUCCESS);

  VkCommandBufferBeginInfo BeginInfo{};
  ASSERT_EQ(vkBeginCommandBuffer(CmdBuf, &BeginInfo), VK_SUCCESS);
  VkImageCopy Region{};
  Region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, /*baseArrayLayer=*/1,
                           VK_REMAINING_ARRAY_LAYERS};
  Region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0,
                           VK_REMAINING_ARRAY_LAYERS};
  Region.extent = {2, 2, 1};
  vkCmdCopyImage(CmdBuf, SrcImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, DstImg,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Region);
  ASSERT_EQ(vkEndCommandBuffer(CmdBuf), VK_SUCCESS);

  ASSERT_THAT_ERROR(executeCommandBuffer(*fromHandle<CommandBuffer>(CmdBuf)),
                    llvm::Succeeded());

  auto *DstObj = fromHandle<Image>(DstImg);
  EXPECT_EQ(std::memcmp(SrcObj->texelPointer(0, 1, 0, 0, 0), DstObj->data(),
                        DstObj->sizeInBytes()),
            0);

  vkDestroyCommandPool(Device, Pool, nullptr);
  vkDestroyImage(Device, SrcImg, nullptr);
  vkDestroyImage(Device, DstImg, nullptr);
  vkFreeMemory(Device, SrcMemory, nullptr);
  vkFreeMemory(Device, DstMemory, nullptr);
}

/// Real Vulkan allows copying between a 2D-array image and a 3D one: each
/// of the 3D image's `extent.depth` slices corresponds to one of the 2D
/// array's layers (`vkCmdCopyImage`'s own "Image Copies" rule) -- this
/// used to `SIGSEGV` (`runCopyImage`'s `Z`-only loop applied `srcOffset.z`
/// to the 2D array side too, walking off the end of its single depth
/// slice), confirmed hanging/crashing `deqp-vk`'s own
/// `image_to_image.3d_images.2d_to_3d_whole` case.
TEST_F(ImageTest, CopyImage2DArrayToImage3D) {
  VkDeviceMemory SrcMemory = VK_NULL_HANDLE;
  VkImage SrcImg = createBoundImage2D(2, 2, VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                      SrcMemory, /*MipLevels=*/1,
                                      VK_SAMPLE_COUNT_1_BIT, /*ArrayLayers=*/3);

  VkImageCreateInfo DstInfo{};
  DstInfo.imageType = VK_IMAGE_TYPE_3D;
  DstInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
  DstInfo.extent = {2, 2, 3};
  DstInfo.mipLevels = 1;
  DstInfo.arrayLayers = 1;
  DstInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  DstInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  VkImage DstImg = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateImage(Device, &DstInfo, nullptr, &DstImg), VK_SUCCESS);
  VkMemoryRequirements DstReqs{};
  vkGetImageMemoryRequirements(Device, DstImg, &DstReqs);
  VkMemoryAllocateInfo DstAllocInfo{};
  DstAllocInfo.allocationSize = DstReqs.size;
  DstAllocInfo.memoryTypeIndex = 0;
  VkDeviceMemory DstMemory = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateMemory(Device, &DstAllocInfo, nullptr, &DstMemory),
            VK_SUCCESS);
  ASSERT_EQ(vkBindImageMemory(Device, DstImg, DstMemory, 0), VK_SUCCESS);

  auto *SrcObj = fromHandle<Image>(SrcImg);
  for (uint32_t I = 0; I != SrcObj->sizeInBytes(); ++I)
    static_cast<uint8_t *>(SrcObj->data())[I] = static_cast<uint8_t>(I + 5);

  VkCommandPoolCreateInfo PoolInfo{};
  VkCommandPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateCommandPool(Device, &PoolInfo, nullptr, &Pool), VK_SUCCESS);
  VkCommandBufferAllocateInfo CmdAllocInfo{};
  CmdAllocInfo.commandPool = Pool;
  CmdAllocInfo.commandBufferCount = 1;
  VkCommandBuffer CmdBuf = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateCommandBuffers(Device, &CmdAllocInfo, &CmdBuf),
            VK_SUCCESS);

  VkCommandBufferBeginInfo BeginInfo{};
  ASSERT_EQ(vkBeginCommandBuffer(CmdBuf, &BeginInfo), VK_SUCCESS);
  VkImageCopy Region{};
  // Both images' own array-layer/depth counts (3 each): every layer of the
  // source maps to the correspondingly numbered slice of the destination.
  Region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 3};
  Region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  Region.extent = {2, 2, 3};
  vkCmdCopyImage(CmdBuf, SrcImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, DstImg,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Region);
  ASSERT_EQ(vkEndCommandBuffer(CmdBuf), VK_SUCCESS);

  ASSERT_THAT_ERROR(executeCommandBuffer(*fromHandle<CommandBuffer>(CmdBuf)),
                    llvm::Succeeded());

  auto *DstObj = fromHandle<Image>(DstImg);
  EXPECT_EQ(std::memcmp(SrcObj->data(), DstObj->data(), SrcObj->sizeInBytes()),
            0);

  vkDestroyCommandPool(Device, Pool, nullptr);
  vkDestroyImage(Device, SrcImg, nullptr);
  vkDestroyImage(Device, DstImg, nullptr);
  vkFreeMemory(Device, SrcMemory, nullptr);
  vkFreeMemory(Device, DstMemory, nullptr);
}

TEST_F(ImageTest, CopyImageBetweenCompatibleFormats) {
  // `vkCmdCopyImage` requires matching texel size, not matching `VkFormat`
  // (see CommandBuffer.cpp's `runCopyImage`): `R8G8B8A8_UNORM` and
  // `R8G8B8A8_UINT` are both 4 bytes/texel but distinct formats, exactly
  // the "compatible formats" case real Vulkan's own copy rule allows and
  // this ICD used to reject outright.
  VkDeviceMemory SrcMemory = VK_NULL_HANDLE;
  VkImage SrcImg =
      createBoundImage2D(2, 2, VK_IMAGE_USAGE_TRANSFER_SRC_BIT, SrcMemory);

  VkImageCreateInfo DstInfo{};
  DstInfo.imageType = VK_IMAGE_TYPE_2D;
  DstInfo.format = VK_FORMAT_R8G8B8A8_UINT;
  DstInfo.extent = {2, 2, 1};
  DstInfo.mipLevels = 1;
  DstInfo.arrayLayers = 1;
  DstInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  DstInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  VkImage DstImg = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateImage(Device, &DstInfo, nullptr, &DstImg), VK_SUCCESS);
  VkMemoryRequirements DstReqs{};
  vkGetImageMemoryRequirements(Device, DstImg, &DstReqs);
  VkMemoryAllocateInfo DstAllocInfo{};
  DstAllocInfo.allocationSize = DstReqs.size;
  DstAllocInfo.memoryTypeIndex = 0;
  VkDeviceMemory DstMemory = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateMemory(Device, &DstAllocInfo, nullptr, &DstMemory),
            VK_SUCCESS);
  ASSERT_EQ(vkBindImageMemory(Device, DstImg, DstMemory, 0), VK_SUCCESS);

  auto *SrcObj = fromHandle<Image>(SrcImg);
  for (uint32_t I = 0; I != SrcObj->sizeInBytes(); ++I)
    static_cast<uint8_t *>(SrcObj->data())[I] = static_cast<uint8_t>(I + 5);

  VkCommandPoolCreateInfo PoolInfo{};
  VkCommandPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateCommandPool(Device, &PoolInfo, nullptr, &Pool), VK_SUCCESS);
  VkCommandBufferAllocateInfo CmdAllocInfo{};
  CmdAllocInfo.commandPool = Pool;
  CmdAllocInfo.commandBufferCount = 1;
  VkCommandBuffer CmdBuf = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateCommandBuffers(Device, &CmdAllocInfo, &CmdBuf),
            VK_SUCCESS);
  VkCommandBufferBeginInfo BeginInfo{};
  ASSERT_EQ(vkBeginCommandBuffer(CmdBuf, &BeginInfo), VK_SUCCESS);
  VkImageCopy Region{};
  Region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  Region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  Region.extent = {2, 2, 1};
  vkCmdCopyImage(CmdBuf, SrcImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, DstImg,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Region);
  ASSERT_EQ(vkEndCommandBuffer(CmdBuf), VK_SUCCESS);

  ASSERT_THAT_ERROR(executeCommandBuffer(*fromHandle<CommandBuffer>(CmdBuf)),
                    llvm::Succeeded());

  auto *DstObj = fromHandle<Image>(DstImg);
  EXPECT_EQ(std::memcmp(SrcObj->data(), DstObj->data(), SrcObj->sizeInBytes()),
            0);

  vkDestroyCommandPool(Device, Pool, nullptr);
  vkDestroyImage(Device, SrcImg, nullptr);
  vkDestroyImage(Device, DstImg, nullptr);
  vkFreeMemory(Device, SrcMemory, nullptr);
  vkFreeMemory(Device, DstMemory, nullptr);
}

TEST_F(ImageTest, CopyImageRejectsIncompatibleTexelSize) {
  VkDeviceMemory SrcMemory = VK_NULL_HANDLE;
  VkImage SrcImg =
      createBoundImage2D(2, 2, VK_IMAGE_USAGE_TRANSFER_SRC_BIT, SrcMemory);

  VkImageCreateInfo DstInfo{};
  DstInfo.imageType = VK_IMAGE_TYPE_2D;
  DstInfo.format = VK_FORMAT_R32G32B32A32_UINT; // 16 bytes/texel.
  DstInfo.extent = {2, 2, 1};
  DstInfo.mipLevels = 1;
  DstInfo.arrayLayers = 1;
  DstInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  DstInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  VkImage DstImg = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateImage(Device, &DstInfo, nullptr, &DstImg), VK_SUCCESS);
  VkMemoryRequirements DstReqs{};
  vkGetImageMemoryRequirements(Device, DstImg, &DstReqs);
  VkMemoryAllocateInfo DstAllocInfo{};
  DstAllocInfo.allocationSize = DstReqs.size;
  DstAllocInfo.memoryTypeIndex = 0;
  VkDeviceMemory DstMemory = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateMemory(Device, &DstAllocInfo, nullptr, &DstMemory),
            VK_SUCCESS);
  ASSERT_EQ(vkBindImageMemory(Device, DstImg, DstMemory, 0), VK_SUCCESS);

  VkCommandPoolCreateInfo PoolInfo{};
  VkCommandPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateCommandPool(Device, &PoolInfo, nullptr, &Pool), VK_SUCCESS);
  VkCommandBufferAllocateInfo CmdAllocInfo{};
  CmdAllocInfo.commandPool = Pool;
  CmdAllocInfo.commandBufferCount = 1;
  VkCommandBuffer CmdBuf = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateCommandBuffers(Device, &CmdAllocInfo, &CmdBuf),
            VK_SUCCESS);
  VkCommandBufferBeginInfo BeginInfo{};
  ASSERT_EQ(vkBeginCommandBuffer(CmdBuf, &BeginInfo), VK_SUCCESS);
  VkImageCopy Region{};
  Region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  Region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  Region.extent = {2, 2, 1};
  vkCmdCopyImage(CmdBuf, SrcImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, DstImg,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Region);
  ASSERT_EQ(vkEndCommandBuffer(CmdBuf), VK_SUCCESS);

  EXPECT_THAT_ERROR(executeCommandBuffer(*fromHandle<CommandBuffer>(CmdBuf)),
                    llvm::Failed());

  vkDestroyCommandPool(Device, Pool, nullptr);
  vkDestroyImage(Device, SrcImg, nullptr);
  vkDestroyImage(Device, DstImg, nullptr);
  vkFreeMemory(Device, SrcMemory, nullptr);
  vkFreeMemory(Device, DstMemory, nullptr);
}

/// Roadmap F11a: `copyBufferImageRegion`'s buffer-side sizing always used
/// `Img.format()`'s own combined `bytesPerBlock`, but a copy region for a
/// combined depth/stencil format (`D24_UNORM_S8_UINT`/
/// `D32_FLOAT_S8X24_UINT`) always names exactly one aspect, whose own
/// buffer-side size differs from the combined texel's (e.g.
/// `D32_FLOAT_S8X24_UINT`'s depth aspect is 4 bytes, not 8). F11 rejected
/// this cleanly rather than mis-sizing it; this exercises the real,
/// per-texel read-modify-write support F11a adds instead: a depth-aspect
/// copy must write only the depth bits of each texel, leaving whatever
/// stencil value already occupies the rest of that texel's shared storage
/// untouched.
TEST_F(ImageTest, CopyBufferToImageDepthAspectPreservesStencil) {
  VkDeviceMemory ImageMemory = VK_NULL_HANDLE;
  VkImage Img = createBoundImage2DWithFormat(
      VK_FORMAT_D32_SFLOAT_S8_UINT, 2, 2,
      VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
      ImageMemory);

  // Seed every texel's stencil (the second 4-byte word's low byte) with a
  // distinct, recognizable value the depth-aspect copy below must not
  // disturb.
  auto *ImgObj = fromHandle<Image>(Img);
  for (uint32_t I = 0; I != 4; ++I) {
    auto *Texel =
        static_cast<uint8_t *>(ImgObj->texelPointer(0, 0, I % 2, I / 2, 0));
    uint32_t Word1 = 0xAAAAAA00u | (0x10u + I);
    std::memcpy(Texel + 4, &Word1, sizeof(Word1));
  }

  std::vector<float> DepthValues = {0.0f, 0.25f, 0.5f, 1.0f};
  std::vector<uint8_t> SrcPixels(DepthValues.size() * 4); // Depth-only.
  std::memcpy(SrcPixels.data(), DepthValues.data(), SrcPixels.size());

  VkBufferCreateInfo BufferInfo{};
  BufferInfo.size = SrcPixels.size();
  BufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
  VkBuffer SrcBuf = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBuffer(Device, &BufferInfo, nullptr, &SrcBuf), VK_SUCCESS);
  VkMemoryAllocateInfo AllocInfo{};
  AllocInfo.allocationSize = SrcPixels.size();
  AllocInfo.memoryTypeIndex = 0;
  VkDeviceMemory SrcMemory = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &SrcMemory),
            VK_SUCCESS);
  ASSERT_EQ(vkBindBufferMemory(Device, SrcBuf, SrcMemory, 0), VK_SUCCESS);
  std::memcpy(fromHandle<Buffer>(SrcBuf)->data(), SrcPixels.data(),
              SrcPixels.size());

  VkCommandPoolCreateInfo PoolInfo{};
  VkCommandPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateCommandPool(Device, &PoolInfo, nullptr, &Pool), VK_SUCCESS);
  VkCommandBufferAllocateInfo CmdAllocInfo{};
  CmdAllocInfo.commandPool = Pool;
  CmdAllocInfo.commandBufferCount = 1;
  VkCommandBuffer CmdBuf = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateCommandBuffers(Device, &CmdAllocInfo, &CmdBuf),
            VK_SUCCESS);
  VkCommandBufferBeginInfo BeginInfo{};
  ASSERT_EQ(vkBeginCommandBuffer(CmdBuf, &BeginInfo), VK_SUCCESS);
  VkBufferImageCopy Region{};
  Region.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
  Region.imageExtent = {2, 2, 1};
  vkCmdCopyBufferToImage(CmdBuf, SrcBuf, Img,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Region);
  ASSERT_EQ(vkEndCommandBuffer(CmdBuf), VK_SUCCESS);

  ASSERT_THAT_ERROR(executeCommandBuffer(*fromHandle<CommandBuffer>(CmdBuf)),
                    llvm::Succeeded());

  for (uint32_t I = 0; I != 4; ++I) {
    auto *Texel =
        static_cast<uint8_t *>(ImgObj->texelPointer(0, 0, I % 2, I / 2, 0));
    float Depth;
    std::memcpy(&Depth, Texel, sizeof(Depth));
    EXPECT_FLOAT_EQ(Depth, DepthValues[I]);
    uint32_t Word1;
    std::memcpy(&Word1, Texel + 4, sizeof(Word1));
    EXPECT_EQ(Word1, 0xAAAAAA00u | (0x10u + I)); // Stencil word untouched.
  }

  vkDestroyCommandPool(Device, Pool, nullptr);
  vkDestroyBuffer(Device, SrcBuf, nullptr);
  vkFreeMemory(Device, SrcMemory, nullptr);
  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, ImageMemory, nullptr);
}

/// The stencil-aspect peer of the depth test above, and for
/// `D24_UNORM_S8_UINT` rather than `D32_FLOAT_S8X24_UINT`: a stencil-aspect
/// copy must write only each texel's high byte, leaving its low 24 bits
/// (depth) untouched.
TEST_F(ImageTest, CopyBufferToImageStencilAspectPreservesDepthD24) {
  VkDeviceMemory ImageMemory = VK_NULL_HANDLE;
  VkImage Img = createBoundImage2DWithFormat(
      VK_FORMAT_D24_UNORM_S8_UINT, 2, 2,
      VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
      ImageMemory);

  auto *ImgObj = fromHandle<Image>(Img);
  for (uint32_t I = 0; I != 4; ++I) {
    auto *Texel =
        static_cast<uint8_t *>(ImgObj->texelPointer(0, 0, I % 2, I / 2, 0));
    uint32_t Word = 0x00010203u * (I + 1) & 0x00FFFFFFu;
    std::memcpy(Texel, &Word, sizeof(Word));
  }

  std::vector<uint8_t> SrcPixels = {0x11, 0x22, 0x33, 0x44}; // 1 byte/texel.
  VkBufferCreateInfo BufferInfo{};
  BufferInfo.size = SrcPixels.size();
  BufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
  VkBuffer SrcBuf = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBuffer(Device, &BufferInfo, nullptr, &SrcBuf), VK_SUCCESS);
  VkMemoryAllocateInfo AllocInfo{};
  AllocInfo.allocationSize = SrcPixels.size();
  AllocInfo.memoryTypeIndex = 0;
  VkDeviceMemory SrcMemory = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &SrcMemory),
            VK_SUCCESS);
  ASSERT_EQ(vkBindBufferMemory(Device, SrcBuf, SrcMemory, 0), VK_SUCCESS);
  std::memcpy(fromHandle<Buffer>(SrcBuf)->data(), SrcPixels.data(),
              SrcPixels.size());

  VkCommandPoolCreateInfo PoolInfo{};
  VkCommandPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateCommandPool(Device, &PoolInfo, nullptr, &Pool), VK_SUCCESS);
  VkCommandBufferAllocateInfo CmdAllocInfo{};
  CmdAllocInfo.commandPool = Pool;
  CmdAllocInfo.commandBufferCount = 1;
  VkCommandBuffer CmdBuf = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateCommandBuffers(Device, &CmdAllocInfo, &CmdBuf),
            VK_SUCCESS);
  VkCommandBufferBeginInfo BeginInfo{};
  ASSERT_EQ(vkBeginCommandBuffer(CmdBuf, &BeginInfo), VK_SUCCESS);
  VkBufferImageCopy Region{};
  Region.imageSubresource = {VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1};
  Region.imageExtent = {2, 2, 1};
  vkCmdCopyBufferToImage(CmdBuf, SrcBuf, Img,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Region);
  ASSERT_EQ(vkEndCommandBuffer(CmdBuf), VK_SUCCESS);

  ASSERT_THAT_ERROR(executeCommandBuffer(*fromHandle<CommandBuffer>(CmdBuf)),
                    llvm::Succeeded());

  for (uint32_t I = 0; I != 4; ++I) {
    auto *Texel =
        static_cast<uint8_t *>(ImgObj->texelPointer(0, 0, I % 2, I / 2, 0));
    uint32_t Word;
    std::memcpy(&Word, Texel, sizeof(Word));
    EXPECT_EQ(Word >> 24, SrcPixels[I]);
    EXPECT_EQ(Word & 0x00FFFFFFu, (0x00010203u * (I + 1)) & 0x00FFFFFFu);
  }

  vkDestroyCommandPool(Device, Pool, nullptr);
  vkDestroyBuffer(Device, SrcBuf, nullptr);
  vkFreeMemory(Device, SrcMemory, nullptr);
  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, ImageMemory, nullptr);
}

/// A combined depth/stencil format's copy region must name exactly one
/// aspect (real Vulkan forbids combining `DEPTH_BIT`/`STENCIL_BIT` in a
/// single region, and naming neither is meaningless): `copyBufferImageRegion`
/// rejects both "neither" and "both" up front rather than silently copying
/// a whole combined texel that would clobber the aspect not named.
TEST_F(ImageTest, CopyBufferToImageRejectsAmbiguousDepthStencilAspectMask) {
  VkDeviceMemory ImageMemory = VK_NULL_HANDLE;
  VkImage Img = createBoundImage2DWithFormat(VK_FORMAT_D32_SFLOAT_S8_UINT, 2, 2,
                                             VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                             ImageMemory);

  std::vector<uint8_t> SrcPixels(2 * 2 * 8);
  VkBufferCreateInfo BufferInfo{};
  BufferInfo.size = SrcPixels.size();
  BufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
  VkBuffer SrcBuf = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBuffer(Device, &BufferInfo, nullptr, &SrcBuf), VK_SUCCESS);
  VkMemoryAllocateInfo AllocInfo{};
  AllocInfo.allocationSize = SrcPixels.size();
  AllocInfo.memoryTypeIndex = 0;
  VkDeviceMemory SrcMemory = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &SrcMemory),
            VK_SUCCESS);
  ASSERT_EQ(vkBindBufferMemory(Device, SrcBuf, SrcMemory, 0), VK_SUCCESS);

  VkCommandPoolCreateInfo PoolInfo{};
  VkCommandPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateCommandPool(Device, &PoolInfo, nullptr, &Pool), VK_SUCCESS);
  VkCommandBufferAllocateInfo CmdAllocInfo{};
  CmdAllocInfo.commandPool = Pool;
  CmdAllocInfo.commandBufferCount = 1;
  VkCommandBuffer CmdBuf = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateCommandBuffers(Device, &CmdAllocInfo, &CmdBuf),
            VK_SUCCESS);
  VkCommandBufferBeginInfo BeginInfo{};
  ASSERT_EQ(vkBeginCommandBuffer(CmdBuf, &BeginInfo), VK_SUCCESS);
  VkBufferImageCopy Region{};
  Region.imageSubresource = {
      VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1};
  Region.imageExtent = {2, 2, 1};
  vkCmdCopyBufferToImage(CmdBuf, SrcBuf, Img,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Region);
  ASSERT_EQ(vkEndCommandBuffer(CmdBuf), VK_SUCCESS);

  EXPECT_THAT_ERROR(executeCommandBuffer(*fromHandle<CommandBuffer>(CmdBuf)),
                    llvm::Failed());

  vkDestroyCommandPool(Device, Pool, nullptr);
  vkDestroyBuffer(Device, SrcBuf, nullptr);
  vkFreeMemory(Device, SrcMemory, nullptr);
  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, ImageMemory, nullptr);
}

TEST_F(ImageTest, CopyMultisampleImagePreservesEverySample) {
  VkDeviceMemory SrcMemory = VK_NULL_HANDLE;
  VkImage SrcImg = createBoundImage2D(
      2, 2, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_STORAGE_BIT,
      SrcMemory, /*MipLevels=*/1, VK_SAMPLE_COUNT_4_BIT);
  VkDeviceMemory DstMemory = VK_NULL_HANDLE;
  VkImage DstImg = createBoundImage2D(
      2, 2, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_STORAGE_BIT,
      DstMemory, /*MipLevels=*/1, VK_SAMPLE_COUNT_4_BIT);

  auto *SrcObj = fromHandle<Image>(SrcImg);
  for (uint32_t I = 0; I != SrcObj->sizeInBytes(); ++I)
    static_cast<uint8_t *>(SrcObj->data())[I] = static_cast<uint8_t>(I + 9);

  VkCommandPoolCreateInfo PoolInfo{};
  VkCommandPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateCommandPool(Device, &PoolInfo, nullptr, &Pool), VK_SUCCESS);
  VkCommandBufferAllocateInfo CmdAllocInfo{};
  CmdAllocInfo.commandPool = Pool;
  CmdAllocInfo.commandBufferCount = 1;
  VkCommandBuffer CmdBuf = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateCommandBuffers(Device, &CmdAllocInfo, &CmdBuf),
            VK_SUCCESS);
  VkCommandBufferBeginInfo BeginInfo{};
  ASSERT_EQ(vkBeginCommandBuffer(CmdBuf, &BeginInfo), VK_SUCCESS);
  VkImageCopy Region{};
  Region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  Region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  Region.extent = {2, 2, 1};
  vkCmdCopyImage(CmdBuf, SrcImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, DstImg,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Region);
  ASSERT_EQ(vkEndCommandBuffer(CmdBuf), VK_SUCCESS);

  ASSERT_THAT_ERROR(executeCommandBuffer(*fromHandle<CommandBuffer>(CmdBuf)),
                    llvm::Succeeded());

  auto *DstObj = fromHandle<Image>(DstImg);
  EXPECT_EQ(SrcObj->sizeInBytes(), DstObj->sizeInBytes());
  EXPECT_EQ(std::memcmp(SrcObj->data(), DstObj->data(), SrcObj->sizeInBytes()),
            0);

  vkDestroyCommandPool(Device, Pool, nullptr);
  vkDestroyImage(Device, SrcImg, nullptr);
  vkDestroyImage(Device, DstImg, nullptr);
  vkFreeMemory(Device, SrcMemory, nullptr);
  vkFreeMemory(Device, DstMemory, nullptr);
}

/// Roadmap E22: `vkCmdCopyBufferToImage`/`vkCmdCopyImageToBuffer` now
/// address a block-compressed image a whole block at a time
/// (`CommandBuffer.cpp`'s `copyBufferImageRegion`) instead of asserting on
/// `texelPointer`. An 8x8 ASTC_4x4 image is a 2x2 block grid, 4 blocks
/// (64 bytes) total; the buffer's own bytes are never decoded, only moved
/// verbatim (real Vulkan's own "compressed copies reinterpret bits"
/// rule -- see `runCopyImage`'s comment for the same rule applied to an
/// image-to-image copy).
TEST_F(ImageTest, CopyBufferToASTCImageAndBack) {
  VkDeviceMemory ImageMemory = VK_NULL_HANDLE;
  VkImage Img = createBoundImage2DWithFormat(
      VK_FORMAT_ASTC_4x4_UNORM_BLOCK, 8, 8,
      VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
      ImageMemory);
  ASSERT_EQ(fromHandle<Image>(Img)->sizeInBytes(), 64u);

  std::vector<uint8_t> SrcBlocks(64);
  for (size_t I = 0; I != SrcBlocks.size(); ++I)
    SrcBlocks[I] = static_cast<uint8_t>(I + 1);

  VkBufferCreateInfo BufferInfo{};
  BufferInfo.size = SrcBlocks.size();
  BufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
  VkBuffer SrcBuf = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBuffer(Device, &BufferInfo, nullptr, &SrcBuf), VK_SUCCESS);
  VkMemoryAllocateInfo SrcAllocInfo{};
  SrcAllocInfo.allocationSize = SrcBlocks.size();
  SrcAllocInfo.memoryTypeIndex = 0;
  VkDeviceMemory SrcMemory = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateMemory(Device, &SrcAllocInfo, nullptr, &SrcMemory),
            VK_SUCCESS);
  ASSERT_EQ(vkBindBufferMemory(Device, SrcBuf, SrcMemory, 0), VK_SUCCESS);
  std::memcpy(fromHandle<Buffer>(SrcBuf)->data(), SrcBlocks.data(),
              SrcBlocks.size());

  VkBufferCreateInfo DstBufferInfo{};
  DstBufferInfo.size = SrcBlocks.size();
  DstBufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  VkBuffer DstBuf = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBuffer(Device, &DstBufferInfo, nullptr, &DstBuf),
            VK_SUCCESS);
  VkDeviceMemory DstMemory = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateMemory(Device, &SrcAllocInfo, nullptr, &DstMemory),
            VK_SUCCESS);
  ASSERT_EQ(vkBindBufferMemory(Device, DstBuf, DstMemory, 0), VK_SUCCESS);

  VkCommandPoolCreateInfo PoolInfo{};
  VkCommandPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateCommandPool(Device, &PoolInfo, nullptr, &Pool), VK_SUCCESS);
  VkCommandBufferAllocateInfo CmdAllocInfo{};
  CmdAllocInfo.commandPool = Pool;
  CmdAllocInfo.commandBufferCount = 1;
  VkCommandBuffer CmdBuf = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateCommandBuffers(Device, &CmdAllocInfo, &CmdBuf),
            VK_SUCCESS);

  VkCommandBufferBeginInfo BeginInfo{};
  ASSERT_EQ(vkBeginCommandBuffer(CmdBuf, &BeginInfo), VK_SUCCESS);
  VkBufferImageCopy Region{};
  Region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  Region.imageExtent = {8, 8, 1};
  vkCmdCopyBufferToImage(CmdBuf, SrcBuf, Img,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Region);
  vkCmdCopyImageToBuffer(CmdBuf, Img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         DstBuf, 1, &Region);
  ASSERT_EQ(vkEndCommandBuffer(CmdBuf), VK_SUCCESS);

  ASSERT_THAT_ERROR(executeCommandBuffer(*fromHandle<CommandBuffer>(CmdBuf)),
                    llvm::Succeeded());
  EXPECT_EQ(std::memcmp(fromHandle<Buffer>(DstBuf)->data(), SrcBlocks.data(),
                        SrcBlocks.size()),
            0);

  vkDestroyCommandPool(Device, Pool, nullptr);
  vkDestroyBuffer(Device, SrcBuf, nullptr);
  vkDestroyBuffer(Device, DstBuf, nullptr);
  vkFreeMemory(Device, SrcMemory, nullptr);
  vkFreeMemory(Device, DstMemory, nullptr);
  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, ImageMemory, nullptr);
}

/// Roadmap E22: `vkCmdCopyImage` between two block-compressed images now
/// uses `bytesPerBlock`/`blockPointer` instead of `formatElementSize`/
/// `texelPointer` (which are meaningless/asserting, respectively, for a
/// block-compressed `Format`).
TEST_F(ImageTest, CopyASTCImageToImage) {
  VkDeviceMemory SrcMemory = VK_NULL_HANDLE;
  VkImage SrcImg =
      createBoundImage2DWithFormat(VK_FORMAT_ASTC_4x4_UNORM_BLOCK, 4, 4,
                                   VK_IMAGE_USAGE_TRANSFER_SRC_BIT, SrcMemory);
  VkDeviceMemory DstMemory = VK_NULL_HANDLE;
  VkImage DstImg =
      createBoundImage2DWithFormat(VK_FORMAT_ASTC_4x4_UNORM_BLOCK, 4, 4,
                                   VK_IMAGE_USAGE_TRANSFER_DST_BIT, DstMemory);

  auto *SrcObj = fromHandle<Image>(SrcImg);
  ASSERT_EQ(SrcObj->sizeInBytes(), 16u);
  for (uint32_t I = 0; I != SrcObj->sizeInBytes(); ++I)
    static_cast<uint8_t *>(SrcObj->data())[I] = static_cast<uint8_t>(I + 5);

  VkCommandPoolCreateInfo PoolInfo{};
  VkCommandPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateCommandPool(Device, &PoolInfo, nullptr, &Pool), VK_SUCCESS);
  VkCommandBufferAllocateInfo CmdAllocInfo{};
  CmdAllocInfo.commandPool = Pool;
  CmdAllocInfo.commandBufferCount = 1;
  VkCommandBuffer CmdBuf = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateCommandBuffers(Device, &CmdAllocInfo, &CmdBuf),
            VK_SUCCESS);

  VkCommandBufferBeginInfo BeginInfo{};
  ASSERT_EQ(vkBeginCommandBuffer(CmdBuf, &BeginInfo), VK_SUCCESS);
  VkImageCopy Region{};
  Region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  Region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  Region.extent = {4, 4, 1};
  vkCmdCopyImage(CmdBuf, SrcImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, DstImg,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Region);
  ASSERT_EQ(vkEndCommandBuffer(CmdBuf), VK_SUCCESS);

  ASSERT_THAT_ERROR(executeCommandBuffer(*fromHandle<CommandBuffer>(CmdBuf)),
                    llvm::Succeeded());

  auto *DstObj = fromHandle<Image>(DstImg);
  EXPECT_EQ(std::memcmp(SrcObj->data(), DstObj->data(), SrcObj->sizeInBytes()),
            0);

  vkDestroyCommandPool(Device, Pool, nullptr);
  vkDestroyImage(Device, SrcImg, nullptr);
  vkDestroyImage(Device, DstImg, nullptr);
  vkFreeMemory(Device, SrcMemory, nullptr);
  vkFreeMemory(Device, DstMemory, nullptr);
}

TEST_F(ImageTest, CopyASTCImageToCompatibleUncompressedFormat) {
  // Roadmap E24 regression: a single ASTC block (16 bytes) and a single
  // `R32G32B32A32_UINT` texel (16 bytes) are the same size, so real Vulkan
  // permits copying between them (`vkCmdCopyImage`'s "compatible formats"
  // rule) even though only one side is block-compressed --
  // `dEQP-VK.api.copy_and_blit.copy_commands2.image_to_image.all_formats.
  // color.2d_to_1d.astc_10x10_srgb_block.r32g32b32a32_uint.*` hit exactly
  // this shape once E24 let CTS create the images at all. `runCopyImage`
  // (CommandBuffer.cpp) used to derive a single `Compressed` flag from the
  // source alone and apply it to both sides, asserting inside
  // `Dst->blockPointer` the moment the destination was not actually
  // block-compressed.
  VkDeviceMemory SrcMemory = VK_NULL_HANDLE;
  VkImage SrcImg =
      createBoundImage2DWithFormat(VK_FORMAT_ASTC_4x4_UNORM_BLOCK, 4, 4,
                                   VK_IMAGE_USAGE_TRANSFER_SRC_BIT, SrcMemory);
  VkDeviceMemory DstMemory = VK_NULL_HANDLE;
  VkImage DstImg =
      createBoundImage2DWithFormat(VK_FORMAT_R32G32B32A32_UINT, 1, 1,
                                   VK_IMAGE_USAGE_TRANSFER_DST_BIT, DstMemory);

  auto *SrcObj = fromHandle<Image>(SrcImg);
  ASSERT_EQ(SrcObj->sizeInBytes(), 16u);
  for (uint32_t I = 0; I != SrcObj->sizeInBytes(); ++I)
    static_cast<uint8_t *>(SrcObj->data())[I] = static_cast<uint8_t>(I + 5);

  VkCommandPoolCreateInfo PoolInfo{};
  VkCommandPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateCommandPool(Device, &PoolInfo, nullptr, &Pool), VK_SUCCESS);
  VkCommandBufferAllocateInfo CmdAllocInfo{};
  CmdAllocInfo.commandPool = Pool;
  CmdAllocInfo.commandBufferCount = 1;
  VkCommandBuffer CmdBuf = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateCommandBuffers(Device, &CmdAllocInfo, &CmdBuf),
            VK_SUCCESS);

  VkCommandBufferBeginInfo BeginInfo{};
  ASSERT_EQ(vkBeginCommandBuffer(CmdBuf, &BeginInfo), VK_SUCCESS);
  VkImageCopy Region{};
  Region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  Region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  // One whole 4x4 ASTC block <-> one `R32G32B32A32_UINT` texel: the
  // region's extent is always expressed in the source image's own
  // texel/block units (real Vulkan's rule for a compressed/uncompressed
  // copy), so `{4, 4, 1}` here names exactly one source block.
  Region.extent = {4, 4, 1};
  vkCmdCopyImage(CmdBuf, SrcImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, DstImg,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Region);
  ASSERT_EQ(vkEndCommandBuffer(CmdBuf), VK_SUCCESS);

  ASSERT_THAT_ERROR(executeCommandBuffer(*fromHandle<CommandBuffer>(CmdBuf)),
                    llvm::Succeeded());

  auto *DstObj = fromHandle<Image>(DstImg);
  ASSERT_EQ(DstObj->sizeInBytes(), 16u);
  EXPECT_EQ(std::memcmp(SrcObj->data(), DstObj->data(), 16u), 0);

  vkDestroyCommandPool(Device, Pool, nullptr);
  vkDestroyImage(Device, SrcImg, nullptr);
  vkDestroyImage(Device, DstImg, nullptr);
  vkFreeMemory(Device, SrcMemory, nullptr);
  vkFreeMemory(Device, DstMemory, nullptr);
}

TEST_F(ImageTest, RejectsCustomBorderColorSwizzlePNext) {
  // Neither `VK_EXT_custom_border_color` nor `VK_EXT_border_color_swizzle`
  // is advertised (see `vkCreateSampler`'s own comment); chaining either
  // extension's create-info struct is rejected explicitly rather than
  // silently ignored.
  VkSamplerBorderColorComponentMappingCreateInfoEXT Swizzle{};
  Swizzle.sType =
      VK_STRUCTURE_TYPE_SAMPLER_BORDER_COLOR_COMPONENT_MAPPING_CREATE_INFO_EXT;
  VkSamplerCreateInfo SamplerInfo{};
  SamplerInfo.pNext = &Swizzle;
  VkSampler Samp = VK_NULL_HANDLE;
  EXPECT_EQ(vkCreateSampler(Device, &SamplerInfo, nullptr, &Samp),
            VK_ERROR_FEATURE_NOT_PRESENT);

  VkSamplerCustomBorderColorCreateInfoEXT CustomColor{};
  CustomColor.sType =
      VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT;
  SamplerInfo.pNext = &CustomColor;
  EXPECT_EQ(vkCreateSampler(Device, &SamplerInfo, nullptr, &Samp),
            VK_ERROR_FEATURE_NOT_PRESENT);
}

// Roadmap E29: vkGetImageSubresourceLayout was never implemented at all
// (a null function pointer, unrelated to any loader/KHR-suffix quirk since
// it is core Vulkan 1.0), SIGSEGV'ing any caller
// (dEQP-VK.image.subresource_layout.*). One row/column/mip of a multi-level
// 2D image: level 1 starts right after level 0's whole byte range.
TEST_F(ImageTest, GetImageSubresourceLayoutMatchesMipChain) {
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  VkImage Img = createBoundImage2D(4, 4, VK_IMAGE_USAGE_SAMPLED_BIT, Memory,
                                   /*MipLevels=*/2);

  VkImageSubresource Level0{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
  VkSubresourceLayout Layout0{};
  vkGetImageSubresourceLayout(Device, Img, &Level0, &Layout0);
  EXPECT_EQ(Layout0.offset, 0u);
  EXPECT_EQ(Layout0.rowPitch, 16u); // 4 texels * 4 bytes (RGBA8).
  EXPECT_EQ(Layout0.size, 64u);     // 4x4 texels * 4 bytes.

  VkImageSubresource Level1{VK_IMAGE_ASPECT_COLOR_BIT, 1, 0};
  VkSubresourceLayout Layout1{};
  vkGetImageSubresourceLayout(Device, Img, &Level1, &Layout1);
  EXPECT_EQ(Layout1.offset, 64u); // Right after level 0's whole range.
  EXPECT_EQ(Layout1.rowPitch, 8u);
  EXPECT_EQ(Layout1.size, 16u); // 2x2 texels * 4 bytes.

  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, Memory, nullptr);
}

// Roadmap E29: VK_KHR_maintenance5's pNext-extensible counterpart, for the
// same live image, must agree with the plain query above.
TEST_F(ImageTest,
       GetImageSubresourceLayout2KHRMatchesGetImageSubresourceLayout) {
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  VkImage Img = createBoundImage2D(4, 4, VK_IMAGE_USAGE_SAMPLED_BIT, Memory);

  VkImageSubresource Plain{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
  VkSubresourceLayout PlainLayout{};
  vkGetImageSubresourceLayout(Device, Img, &Plain, &PlainLayout);

  VkImageSubresource2 Sub2{};
  Sub2.imageSubresource = Plain;
  VkSubresourceLayout2 Layout2{};
  vkGetImageSubresourceLayout2KHR(Device, Img, &Sub2, &Layout2);
  EXPECT_EQ(Layout2.subresourceLayout.offset, PlainLayout.offset);
  EXPECT_EQ(Layout2.subresourceLayout.size, PlainLayout.size);
  EXPECT_EQ(Layout2.subresourceLayout.rowPitch, PlainLayout.rowPitch);

  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, Memory, nullptr);
}

// Roadmap E29: VK_KHR_maintenance5's info-only counterpart -- computed from
// a VkImageCreateInfo alone -- must agree with a live image's own query,
// mirroring GetDeviceImageMemoryRequirementsMatchesLiveImage above.
TEST_F(ImageTest, GetDeviceImageSubresourceLayoutKHRMatchesLiveImage) {
  VkImageCreateInfo ImageInfo{};
  ImageInfo.imageType = VK_IMAGE_TYPE_2D;
  ImageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
  ImageInfo.extent = {4, 4, 1};
  ImageInfo.mipLevels = 2;
  ImageInfo.arrayLayers = 1;
  ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  ImageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;

  VkImage Img = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateImage(Device, &ImageInfo, nullptr, &Img), VK_SUCCESS);
  VkImageSubresource Level1{VK_IMAGE_ASPECT_COLOR_BIT, 1, 0};
  VkSubresourceLayout LiveLayout{};
  vkGetImageSubresourceLayout(Device, Img, &Level1, &LiveLayout);
  vkDestroyImage(Device, Img, nullptr);

  VkImageSubresource2 Sub2{};
  Sub2.imageSubresource = Level1;
  VkDeviceImageSubresourceInfo Info{};
  Info.pCreateInfo = &ImageInfo;
  Info.pSubresource = &Sub2;
  VkSubresourceLayout2 Layout2{};
  vkGetDeviceImageSubresourceLayoutKHR(Device, &Info, &Layout2);
  EXPECT_EQ(Layout2.subresourceLayout.offset, LiveLayout.offset);
  EXPECT_EQ(Layout2.subresourceLayout.size, LiveLayout.size);
  EXPECT_EQ(Layout2.subresourceLayout.rowPitch, LiveLayout.rowPitch);
}

// Roadmap L412: `vkGetImageSubresourceLayout2`/`vkGetDeviceImage
// SubresourceLayout` (promoted to core in 1.4, this driver's advertised
// `apiVersion`) are thin aliases of their `KHR`-suffixed counterparts
// above; `dEQP-VK.api.version_check.entry_points` resolves the plain name
// through `vkGetDeviceProcAddr`, so both names must behave identically.
TEST_F(ImageTest, GetImageSubresourceLayout2MatchesKHRAlias) {
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  VkImage Img = createBoundImage2D(4, 4, VK_IMAGE_USAGE_SAMPLED_BIT, Memory);

  VkImageSubresource2 Sub2{};
  Sub2.imageSubresource = VkImageSubresource{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
  VkSubresourceLayout2 KHRLayout{};
  vkGetImageSubresourceLayout2KHR(Device, Img, &Sub2, &KHRLayout);
  VkSubresourceLayout2 CoreLayout{};
  vkGetImageSubresourceLayout2(Device, Img, &Sub2, &CoreLayout);
  EXPECT_EQ(CoreLayout.subresourceLayout.offset, KHRLayout.subresourceLayout.offset);
  EXPECT_EQ(CoreLayout.subresourceLayout.size, KHRLayout.subresourceLayout.size);
  EXPECT_EQ(CoreLayout.subresourceLayout.rowPitch,
            KHRLayout.subresourceLayout.rowPitch);

  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, Memory, nullptr);
}

TEST_F(ImageTest, GetDeviceImageSubresourceLayoutMatchesKHRAlias) {
  VkImageCreateInfo ImageInfo{};
  ImageInfo.imageType = VK_IMAGE_TYPE_2D;
  ImageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
  ImageInfo.extent = {4, 4, 1};
  ImageInfo.mipLevels = 2;
  ImageInfo.arrayLayers = 1;
  ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  ImageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;

  VkImageSubresource2 Sub2{};
  Sub2.imageSubresource = VkImageSubresource{VK_IMAGE_ASPECT_COLOR_BIT, 1, 0};
  VkDeviceImageSubresourceInfo Info{};
  Info.pCreateInfo = &ImageInfo;
  Info.pSubresource = &Sub2;

  VkSubresourceLayout2 KHRLayout{};
  vkGetDeviceImageSubresourceLayoutKHR(Device, &Info, &KHRLayout);
  VkSubresourceLayout2 CoreLayout{};
  vkGetDeviceImageSubresourceLayout(Device, &Info, &CoreLayout);
  EXPECT_EQ(CoreLayout.subresourceLayout.offset, KHRLayout.subresourceLayout.offset);
  EXPECT_EQ(CoreLayout.subresourceLayout.size, KHRLayout.subresourceLayout.size);
  EXPECT_EQ(CoreLayout.subresourceLayout.rowPitch,
            KHRLayout.subresourceLayout.rowPitch);
}

// A 3D image's subresource size spans every depth slice at that mip level
// (Image.h's ImageSubresourceLayout comment), unlike a 2D array image's own
// one-layer-at-a-time size (GetImageSubresourceLayoutMatchesMipChain above).
TEST_F(ImageTest, GetImageSubresourceLayoutCoversWholeDepthRangeFor3DImage) {
  VkImageCreateInfo ImageInfo{};
  ImageInfo.imageType = VK_IMAGE_TYPE_3D;
  ImageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
  ImageInfo.extent = {4, 4, 2};
  ImageInfo.mipLevels = 1;
  ImageInfo.arrayLayers = 1;
  ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  ImageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
  VkImage Img = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateImage(Device, &ImageInfo, nullptr, &Img), VK_SUCCESS);

  VkImageSubresource Sub{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
  VkSubresourceLayout Layout{};
  vkGetImageSubresourceLayout(Device, Img, &Sub, &Layout);
  EXPECT_EQ(Layout.rowPitch, 16u);
  EXPECT_EQ(Layout.depthPitch, 64u); // One 4x4 slice, 64 bytes.
  EXPECT_EQ(Layout.arrayPitch, 0u);  // Not an array image.
  EXPECT_EQ(Layout.size, 128u);      // Both depth slices.

  vkDestroyImage(Device, Img, nullptr);
}

// Roadmap H98: VK_EXT_host_image_copy's VkSubresourceHostMemcpySize, chained
// onto vkGetImageSubresourceLayout2KHR's own pNext, was never filled in --
// silently leaving `.size` at its caller-side zero-initialized value. The
// real-world fallout (dEQP-VK.image.host_image_copy.*'s own "memcpy" action)
// sizes its host buffer directly from this field, so a silently-zero `size`
// allocates a zero-byte buffer whose `.data()` may be null, crashing the
// subsequent host-copy call with a bare SIGSEGV. `.size` must agree with the
// same subresource's own VkSubresourceLayout::size.
TEST_F(ImageTest, GetImageSubresourceLayout2KHRFillsHostMemcpySize) {
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  VkImage Img = createBoundImage2D(4, 4, VK_IMAGE_USAGE_SAMPLED_BIT, Memory);

  VkImageSubresource2 Sub2{};
  Sub2.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
  VkSubresourceHostMemcpySize HostMemcpySize{};
  HostMemcpySize.sType = VK_STRUCTURE_TYPE_SUBRESOURCE_HOST_MEMCPY_SIZE;
  VkSubresourceLayout2 Layout2{};
  Layout2.pNext = &HostMemcpySize;
  vkGetImageSubresourceLayout2KHR(Device, Img, &Sub2, &Layout2);
  EXPECT_EQ(HostMemcpySize.size, Layout2.subresourceLayout.size);
  EXPECT_EQ(HostMemcpySize.size, 64u); // 4x4 texels * 4 bytes (RGBA8).

  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, Memory, nullptr);
}

// Roadmap L239: `VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT` (per spec) only
// applies to a `VK_IMAGE_TYPE_3D` image -- rejected on a 2D image.
TEST_F(ImageTest, Rejects2DArrayCompatibleFlagOnNon3DImage) {
  VkImageCreateInfo ImageInfo{};
  ImageInfo.imageType = VK_IMAGE_TYPE_2D;
  ImageInfo.flags = VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
  ImageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
  ImageInfo.extent = {4, 4, 1};
  ImageInfo.mipLevels = 1;
  ImageInfo.arrayLayers = 1;
  ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  ImageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
  VkImage Img = VK_NULL_HANDLE;
  EXPECT_EQ(vkCreateImage(Device, &ImageInfo, nullptr, &Img),
            VK_ERROR_INITIALIZATION_FAILED);
}

// Roadmap L235/L244: `VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT` and
// `VK_IMAGE_CREATE_EXTENDED_USAGE_BIT` used to be rejected outright by
// `isValidImageShape`'s flags gate (only `VK_IMAGE_CREATE_CUBE_COMPATIBLE_
// BIT`/`_2D_ARRAY_COMPATIBLE_BIT` were accepted) -- both are now accepted,
// together or separately, on an otherwise-ordinary 2D image. Neither flag
// needs any further behavioral change elsewhere (`vkCreateImageView`
// already never validates a view's format/usage against the image's own
// declared format/usage at all -- see `isValidImageShape`'s own comment).
TEST_F(ImageTest, AcceptsMutableFormatAndExtendedUsageFlags) {
  VkImageCreateInfo ImageInfo{};
  ImageInfo.imageType = VK_IMAGE_TYPE_2D;
  ImageInfo.flags =
      VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
  ImageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
  ImageInfo.extent = {4, 4, 1};
  ImageInfo.mipLevels = 1;
  ImageInfo.arrayLayers = 1;
  ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  ImageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
  VkImage Img = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateImage(Device, &ImageInfo, nullptr, &Img), VK_SUCCESS);
  vkDestroyImage(Device, Img, nullptr);
}

// Roadmap L355: `VK_IMAGE_CREATE_ALIAS_BIT` used to be rejected outright by
// `isValidImageShape`'s flags gate, the same way `MUTABLE_FORMAT_BIT`/
// `EXTENDED_USAGE_BIT` were before L235/L244 -- it is now accepted, since
// `Image::data()` is pure pointer arithmetic into its bound `DeviceMemory`
// with no exclusive-ownership bookkeeping aliasing could violate.
TEST_F(ImageTest, AcceptsAliasBit) {
  VkImageCreateInfo ImageInfo{};
  ImageInfo.imageType = VK_IMAGE_TYPE_2D;
  ImageInfo.flags = VK_IMAGE_CREATE_ALIAS_BIT;
  ImageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
  ImageInfo.extent = {4, 4, 1};
  ImageInfo.mipLevels = 1;
  ImageInfo.arrayLayers = 1;
  ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  ImageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
  VkImage Img = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateImage(Device, &ImageInfo, nullptr, &Img), VK_SUCCESS);
  vkDestroyImage(Device, Img, nullptr);
}

// Roadmap L355: `VK_KHR_maintenance6`'s `VkBindMemoryStatusKHR`, chained
// onto a `VkBindImageMemoryInfo`, must have its `pResult` written with the
// real per-binding result -- CTS pre-seeds it with `VK_ERROR_UNKNOWN` to
// detect a driver that never touches it at all (see
// `vktMemoryBindingTests.cpp`'s own `makeBinding<VkImage>`).
TEST_F(ImageTest, BindImageMemory2WritesBindMemoryStatusResult) {
  VkImageCreateInfo ImageInfo{};
  ImageInfo.imageType = VK_IMAGE_TYPE_2D;
  ImageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
  ImageInfo.extent = {4, 4, 1};
  ImageInfo.mipLevels = 1;
  ImageInfo.arrayLayers = 1;
  ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  ImageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
  VkImage Img = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateImage(Device, &ImageInfo, nullptr, &Img), VK_SUCCESS);

  VkMemoryRequirements Reqs{};
  vkGetImageMemoryRequirements(Device, Img, &Reqs);
  VkMemoryAllocateInfo AllocInfo{};
  AllocInfo.allocationSize = Reqs.size;
  AllocInfo.memoryTypeIndex = 0;
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &Memory),
            VK_SUCCESS);

  VkResult BindResult = VK_ERROR_UNKNOWN;
  VkBindMemoryStatusKHR Status{};
  Status.sType = VK_STRUCTURE_TYPE_BIND_MEMORY_STATUS_KHR;
  Status.pResult = &BindResult;
  VkBindImageMemoryInfo BindInfo{};
  BindInfo.sType = VK_STRUCTURE_TYPE_BIND_IMAGE_MEMORY_INFO;
  BindInfo.pNext = &Status;
  BindInfo.image = Img;
  BindInfo.memory = Memory;
  ASSERT_EQ(vkBindImageMemory2(Device, 1, &BindInfo), VK_SUCCESS);
  EXPECT_EQ(BindResult, VK_SUCCESS);

  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, Memory, nullptr);
}

// Roadmap L239: a `VK_IMAGE_TYPE_3D` image created with
// `VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT` is accepted (the CTS's
// `render_to_image.core.3d.*` render-target images all set this flag so a
// `VK_IMAGE_VIEW_TYPE_2D` view can address one depth slice as a render
// target -- see `effectiveViewLayerCount`'s own comment).
TEST_F(ImageTest, Accepts2DArrayCompatibleFlagOn3DImage) {
  VkImageCreateInfo ImageInfo{};
  ImageInfo.imageType = VK_IMAGE_TYPE_3D;
  ImageInfo.flags = VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
  ImageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
  ImageInfo.extent = {4, 4, 4};
  ImageInfo.mipLevels = 1;
  ImageInfo.arrayLayers = 1;
  ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  ImageInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
  VkImage Img = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateImage(Device, &ImageInfo, nullptr, &Img), VK_SUCCESS);
  vkDestroyImage(Device, Img, nullptr);
}

// Roadmap L239: a `VK_IMAGE_VIEW_TYPE_2D` view of a
// `VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT` 3D image addresses depth slices
// through `baseArrayLayer`/`layerCount`, not real array layers -- a view of
// the second-to-last slice (`baseArrayLayer = Depth - 2`, `layerCount = 1`)
// must be accepted even though the image's own `arrayLayers()` is always 1
// for a 3D image (this was rejected by `vkCreateImageView`'s bounds check
// before this fix, since it resolved/bounded against `Img->arrayLayers()`
// instead of the view's own effective depth-slice count).
TEST_F(ImageTest, CreateImageView2DSliceOf3DImageAddressesDepthSlices) {
  // `extent.depth` (4) intentionally differs from `arrayLayers` (always 1
  // for a 3D image): the depth slices, not the array layers, are what a
  // `VK_IMAGE_VIEW_TYPE_2D` view's `baseArrayLayer`/`layerCount` address.
  VkImageCreateInfo ImageInfo{};
  ImageInfo.imageType = VK_IMAGE_TYPE_3D;
  ImageInfo.flags = VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
  ImageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
  ImageInfo.extent = {4, 4, 4};
  ImageInfo.mipLevels = 1;
  ImageInfo.arrayLayers = 1;
  ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  ImageInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
  VkImage Img = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateImage(Device, &ImageInfo, nullptr, &Img), VK_SUCCESS);
  VkMemoryRequirements Reqs{};
  vkGetImageMemoryRequirements(Device, Img, &Reqs);
  VkMemoryAllocateInfo AllocInfo{};
  AllocInfo.allocationSize = Reqs.size;
  AllocInfo.memoryTypeIndex = 0;
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &Memory), VK_SUCCESS);
  ASSERT_EQ(vkBindImageMemory(Device, Img, Memory, 0), VK_SUCCESS);

  VkImageViewCreateInfo ViewInfo{};
  ViewInfo.image = Img;
  ViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
  ViewInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
  ViewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1,
                               /*baseArrayLayer=*/2, /*layerCount=*/1};
  VkImageView View = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateImageView(Device, &ViewInfo, nullptr, &View), VK_SUCCESS);
  EXPECT_EQ(fromHandle<ImageView>(View)->resolvedLayerCount(), 1u);

  // `VK_REMAINING_ARRAY_LAYERS` resolves against the depth-slice count (4),
  // not `Img->arrayLayers()` (1).
  VkImageViewCreateInfo RemainingViewInfo = ViewInfo;
  RemainingViewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0,
                                        VK_REMAINING_ARRAY_LAYERS};
  VkImageView RemainingView = VK_NULL_HANDLE;
  ASSERT_EQ(
      vkCreateImageView(Device, &RemainingViewInfo, nullptr, &RemainingView),
      VK_SUCCESS);
  EXPECT_EQ(fromHandle<ImageView>(RemainingView)->resolvedLayerCount(), 4u);

  // A `baseArrayLayer` past the last depth slice must still be rejected.
  VkImageViewCreateInfo OutOfRangeViewInfo = ViewInfo;
  OutOfRangeViewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1,
                                         /*baseArrayLayer=*/4,
                                         /*layerCount=*/1};
  VkImageView OutOfRangeView = VK_NULL_HANDLE;
  EXPECT_NE(
      vkCreateImageView(Device, &OutOfRangeViewInfo, nullptr, &OutOfRangeView),
      VK_SUCCESS);

  vkDestroyImageView(Device, RemainingView, nullptr);
  vkDestroyImageView(Device, View, nullptr);
  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, Memory, nullptr);
}

// Roadmap H98: the info-only counterpart above must fill the same pNext
// struct identically, mirroring
// GetDeviceImageSubresourceLayoutKHRMatchesLiveImage's own live/info-only
// agreement check.
TEST_F(ImageTest, GetDeviceImageSubresourceLayoutKHRFillsHostMemcpySize) {
  VkImageCreateInfo ImageInfo{};
  ImageInfo.imageType = VK_IMAGE_TYPE_2D;
  ImageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
  ImageInfo.extent = {4, 4, 1};
  ImageInfo.mipLevels = 1;
  ImageInfo.arrayLayers = 1;
  ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  ImageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;

  VkImageSubresource2 Sub2{};
  Sub2.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
  VkDeviceImageSubresourceInfo Info{};
  Info.pCreateInfo = &ImageInfo;
  Info.pSubresource = &Sub2;
  VkSubresourceHostMemcpySize HostMemcpySize{};
  HostMemcpySize.sType = VK_STRUCTURE_TYPE_SUBRESOURCE_HOST_MEMCPY_SIZE;
  VkSubresourceLayout2 Layout2{};
  Layout2.pNext = &HostMemcpySize;
  vkGetDeviceImageSubresourceLayoutKHR(Device, &Info, &Layout2);
  EXPECT_EQ(HostMemcpySize.size, Layout2.subresourceLayout.size);
  EXPECT_EQ(HostMemcpySize.size, 64u); // 4x4 texels * 4 bytes (RGBA8).
}

// Roadmap L236(a): neither sparse-memory-requirements query ever reports a
// nonzero count for an ordinary image, since no image this ICD creates can
// ever carry a sparse-residency creation flag (isValidImageShape,
// Image.cpp).
TEST_F(ImageTest, GetImageSparseMemoryRequirementsIsAlwaysZero) {
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  VkImage Img = createBoundImage2D(4, 4, VK_IMAGE_USAGE_SAMPLED_BIT, Memory);

  uint32_t Count = 1234;
  vkGetImageSparseMemoryRequirements(Device, Img, &Count, nullptr);
  EXPECT_EQ(Count, 0u);

  VkImageSparseMemoryRequirementsInfo2 Info2{};
  Info2.sType = VK_STRUCTURE_TYPE_IMAGE_SPARSE_MEMORY_REQUIREMENTS_INFO_2;
  Info2.image = Img;
  Count = 5678;
  vkGetImageSparseMemoryRequirements2(Device, &Info2, &Count, nullptr);
  EXPECT_EQ(Count, 0u);

  vkDestroyImage(Device, Img, nullptr);
  vkFreeMemory(Device, Memory, nullptr);
}

} // namespace
