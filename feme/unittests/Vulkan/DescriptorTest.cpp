//===- DescriptorTest.cpp - Descriptor set layout/pool/set tests ---------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#define VK_NO_PROTOTYPES
#include "Descriptor.h"
#include "Buffer.h"
#include "EntryPoints.h"
#include "Icd.h"
#include "Image.h"
#include "Objects.h"

#include "llvm/ADT/STLExtras.h"

#include "gtest/gtest.h"

#include <atomic>
#include <cstring>
#include <thread>
#include <utility>
#include <vector>

using namespace feme::vulkan;

namespace {

class DescriptorTest : public ::testing::Test {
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
    for (auto [Img, View] : OwnedViews) {
      vkDestroyImageView(Device, View, nullptr);
      vkDestroyImage(Device, Img, nullptr);
    }
    vkDestroyDevice(Device, nullptr);
    vkDestroyInstance(Instance, nullptr);
  }

  VkBuffer createStorageBuffer(VkDeviceSize Size) {
    VkBufferCreateInfo BufferInfo{};
    BufferInfo.size = Size;
    BufferInfo.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    VkBuffer Buf = VK_NULL_HANDLE;
    EXPECT_EQ(vkCreateBuffer(Device, &BufferInfo, nullptr, &Buf), VK_SUCCESS);
    return Buf;
  }

  /// A real 2D view of a real (unbound) image: a descriptor's snapshot
  /// (`bindingArray`/`imageBindingArray`) reports only still-live
  /// referents, so a fabricated handle would read back as null.
  VkImageView createImageView(VkImage *ImageOut = nullptr) {
    VkImageCreateInfo ImageInfo{};
    ImageInfo.imageType = VK_IMAGE_TYPE_2D;
    ImageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    ImageInfo.extent = {4, 4, 1};
    ImageInfo.mipLevels = 1;
    ImageInfo.arrayLayers = 1;
    ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    ImageInfo.usage =
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
    VkImage Img = VK_NULL_HANDLE;
    EXPECT_EQ(vkCreateImage(Device, &ImageInfo, nullptr, &Img), VK_SUCCESS);
    VkImageViewCreateInfo ViewInfo{};
    ViewInfo.image = Img;
    ViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ViewInfo.format = ImageInfo.format;
    ViewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ViewInfo.subresourceRange.levelCount = 1;
    ViewInfo.subresourceRange.layerCount = 1;
    VkImageView View = VK_NULL_HANDLE;
    EXPECT_EQ(vkCreateImageView(Device, &ViewInfo, nullptr, &View), VK_SUCCESS);
    if (ImageOut)
      *ImageOut = Img;
    else
      OwnedViews.push_back({Img, View});
    return View;
  }

  VkInstance Instance = VK_NULL_HANDLE;
  VkPhysicalDevice Physical = VK_NULL_HANDLE;
  VkDevice Device = VK_NULL_HANDLE;
  /// Views (and their images) `createImageView` made on the test's behalf,
  /// destroyed by `TearDown`.
  std::vector<std::pair<VkImage, VkImageView>> OwnedViews;
};

TEST_F(DescriptorTest, CreateSetLayoutWithStorageBuffers) {
  VkDescriptorSetLayoutBinding Bindings[2]{};
  Bindings[0].binding = 0;
  Bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Bindings[0].descriptorCount = 1;
  Bindings[1].binding = 1;
  Bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
  Bindings[1].descriptorCount = 2;

  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.bindingCount = 2;
  LayoutInfo.pBindings = Bindings;
  VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);
  ASSERT_NE(Layout, VK_NULL_HANDLE);

  auto *L = fromHandle<DescriptorSetLayout>(Layout);
  EXPECT_EQ(L->find(0)->Count, 1u);
  EXPECT_EQ(L->find(1)->Count, 2u);
  EXPECT_EQ(L->dynamicOffsetCount(), 2u); // Only binding 1 is dynamic.

  vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
}

TEST_F(DescriptorTest, InputAttachmentDescriptorTypeIsAccepted) {
  VkDescriptorSetLayoutBinding Binding{};
  Binding.binding = 0;
  Binding.descriptorType = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
  Binding.descriptorCount = 1;

  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.bindingCount = 1;
  LayoutInfo.pBindings = &Binding;
  VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
  EXPECT_EQ(vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);
  vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
}

/// Roadmap E4 (`VK_KHR_maintenance4`'s zero-size-descriptor-array rule):
/// a `VkDescriptorSetLayoutBinding` with `descriptorCount == 0` is a valid,
/// "reserved" binding no shader may access -- creating the layout,
/// allocating a set from it, and reading back its (empty) binding array
/// must all succeed rather than reject the zero count.
TEST_F(DescriptorTest, AcceptsZeroSizeReservedBinding) {
  VkDescriptorSetLayoutBinding Bindings[2]{};
  Bindings[0].binding = 0;
  Bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Bindings[0].descriptorCount = 1;
  Bindings[1].binding = 1;
  Bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Bindings[1].descriptorCount = 0; // Reserved: no shader may access this.

  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.bindingCount = 2;
  LayoutInfo.pBindings = Bindings;
  VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);

  auto *L = fromHandle<DescriptorSetLayout>(Layout);
  ASSERT_NE(L->find(1), nullptr);
  EXPECT_EQ(L->find(1)->Count, 0u);

  VkDescriptorPoolSize PoolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 1;
  PoolInfo.poolSizeCount = 1;
  PoolInfo.pPoolSizes = &PoolSize;
  VkDescriptorPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &Pool),
            VK_SUCCESS);

  VkDescriptorSetAllocateInfo AllocInfo{};
  AllocInfo.descriptorPool = Pool;
  AllocInfo.descriptorSetCount = 1;
  AllocInfo.pSetLayouts = &Layout;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  EXPECT_EQ(vkAllocateDescriptorSets(Device, &AllocInfo, &Set), VK_SUCCESS);
  ASSERT_NE(Set, VK_NULL_HANDLE);
  EXPECT_TRUE(fromHandle<DescriptorSet>(Set)->bindingArray(1).empty());

  vkDestroyDescriptorPool(Device, Pool, nullptr);
  vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
}

TEST_F(DescriptorTest, GetLayoutSupportReportsSupportedBindings) {
  VkDescriptorSetLayoutBinding Binding{};
  Binding.binding = 0;
  Binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Binding.descriptorCount = 1;

  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.bindingCount = 1;
  LayoutInfo.pBindings = &Binding;

  VkDescriptorSetLayoutSupport Support{};
  vkGetDescriptorSetLayoutSupport(Device, &LayoutInfo, &Support);
  EXPECT_EQ(Support.supported, VK_TRUE);
}

TEST_F(DescriptorTest, GetLayoutSupportReportsInputAttachmentBindings) {
  VkDescriptorSetLayoutBinding Binding{};
  Binding.binding = 0;
  Binding.descriptorType = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
  Binding.descriptorCount = 1;

  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.bindingCount = 1;
  LayoutInfo.pBindings = &Binding;

  VkDescriptorSetLayoutSupport Support{};
  vkGetDescriptorSetLayoutSupport(Device, &LayoutInfo, &Support);
  EXPECT_EQ(Support.supported, VK_TRUE);
}

TEST_F(DescriptorTest, InputAttachmentPoolSizeTypeIsAccepted) {
  VkDescriptorPoolSize PoolSize{VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1};
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 1;
  PoolInfo.poolSizeCount = 1;
  PoolInfo.pPoolSizes = &PoolSize;
  VkDescriptorPool Pool = VK_NULL_HANDLE;
  EXPECT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &Pool),
            VK_SUCCESS);
  vkDestroyDescriptorPool(Device, Pool, nullptr);
}

TEST_F(DescriptorTest, AllocateUpdateAndReadBackWrite) {
  VkDescriptorSetLayoutBinding Binding{};
  Binding.binding = 0;
  Binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Binding.descriptorCount = 1;
  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.bindingCount = 1;
  LayoutInfo.pBindings = &Binding;
  VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);

  VkDescriptorPoolSize PoolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 1;
  PoolInfo.poolSizeCount = 1;
  PoolInfo.pPoolSizes = &PoolSize;
  VkDescriptorPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &Pool),
            VK_SUCCESS);

  VkDescriptorSetAllocateInfo AllocInfo{};
  AllocInfo.descriptorPool = Pool;
  AllocInfo.descriptorSetCount = 1;
  AllocInfo.pSetLayouts = &Layout;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateDescriptorSets(Device, &AllocInfo, &Set), VK_SUCCESS);
  ASSERT_NE(Set, VK_NULL_HANDLE);

  VkBuffer Buf = createStorageBuffer(256);
  VkDescriptorBufferInfo BufInfo{Buf, 16, 64};
  VkWriteDescriptorSet Write{};
  Write.dstSet = Set;
  Write.dstBinding = 0;
  Write.descriptorCount = 1;
  Write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Write.pBufferInfo = &BufInfo;
  vkUpdateDescriptorSets(Device, 1, &Write, 0, nullptr);

  auto *S = fromHandle<DescriptorSet>(Set);
  std::vector<DescriptorBufferBinding> Array = S->bindingArray(0);
  ASSERT_EQ(Array.size(), 1u);
  EXPECT_EQ(Array[0].Buf, fromHandle<Buffer>(Buf));
  EXPECT_EQ(Array[0].Offset, 16u);
  EXPECT_EQ(Array[0].Range, 64u);

  ASSERT_EQ(vkFreeDescriptorSets(Device, Pool, 1, &Set), VK_SUCCESS);
  vkDestroyBuffer(Device, Buf, nullptr);
  vkDestroyDescriptorPool(Device, Pool, nullptr);
  vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
}

/// Found missing entirely -- a segfault through a null device-dispatch-
/// table entry, not merely a rejection -- by the first real Vulkan-CTS run
/// against this ICD (`dEQP-VK.binding_model.descriptorset_random.*`, which
/// exercises `vkCreateDescriptorUpdateTemplate` heavily). Writes the same
/// buffer binding `AllocateUpdateAndReadBackWrite` writes through
/// `vkUpdateDescriptorSets`, but through a template over a raw byte buffer
/// instead, and expects the identical `DescriptorBufferBinding` result.
TEST_F(DescriptorTest, UpdateWithTemplateMatchesDirectWrite) {
  VkDescriptorSetLayoutBinding Binding{};
  Binding.binding = 0;
  Binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Binding.descriptorCount = 1;
  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.bindingCount = 1;
  LayoutInfo.pBindings = &Binding;
  VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);

  VkDescriptorPoolSize PoolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 1;
  PoolInfo.poolSizeCount = 1;
  PoolInfo.pPoolSizes = &PoolSize;
  VkDescriptorPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &Pool),
            VK_SUCCESS);

  VkDescriptorSetAllocateInfo AllocInfo{};
  AllocInfo.descriptorPool = Pool;
  AllocInfo.descriptorSetCount = 1;
  AllocInfo.pSetLayouts = &Layout;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateDescriptorSets(Device, &AllocInfo, &Set), VK_SUCCESS);

  VkDescriptorUpdateTemplateEntry Entry{};
  Entry.dstBinding = 0;
  Entry.descriptorCount = 1;
  Entry.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Entry.offset = 0;
  Entry.stride = sizeof(VkDescriptorBufferInfo);
  VkDescriptorUpdateTemplateCreateInfo TemplateInfo{};
  TemplateInfo.descriptorUpdateEntryCount = 1;
  TemplateInfo.pDescriptorUpdateEntries = &Entry;
  TemplateInfo.templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET;
  VkDescriptorUpdateTemplate Template = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorUpdateTemplate(Device, &TemplateInfo, nullptr,
                                             &Template),
            VK_SUCCESS);

  VkBuffer Buf = createStorageBuffer(256);
  VkDescriptorBufferInfo BufInfo{Buf, 16, 64};
  vkUpdateDescriptorSetWithTemplate(Device, Set, Template, &BufInfo);

  auto *S = fromHandle<DescriptorSet>(Set);
  std::vector<DescriptorBufferBinding> Array = S->bindingArray(0);
  ASSERT_EQ(Array.size(), 1u);
  EXPECT_EQ(Array[0].Buf, fromHandle<Buffer>(Buf));
  EXPECT_EQ(Array[0].Offset, 16u);
  EXPECT_EQ(Array[0].Range, 64u);

  vkDestroyDescriptorUpdateTemplate(Device, Template, nullptr);
  ASSERT_EQ(vkFreeDescriptorSets(Device, Pool, 1, &Set), VK_SUCCESS);
  vkDestroyBuffer(Device, Buf, nullptr);
  vkDestroyDescriptorPool(Device, Pool, nullptr);
  vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
}

TEST_F(DescriptorTest, PushDescriptorTemplateTypeIsAccepted) {
  // (roadmap F12) `VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS` is
  // now accepted alongside the plain `_DESCRIPTOR_SET` type -- see
  // `CommandBuffer::pushDescriptorSetWithTemplate`'s own end-to-end
  // coverage in CommandBufferTest.cpp.
  VkDescriptorUpdateTemplateEntry Entry{};
  Entry.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Entry.descriptorCount = 1;
  VkDescriptorUpdateTemplateCreateInfo TemplateInfo{};
  TemplateInfo.descriptorUpdateEntryCount = 1;
  TemplateInfo.pDescriptorUpdateEntries = &Entry;
  TemplateInfo.templateType =
      VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS_KHR;
  VkDescriptorUpdateTemplate Template = VK_NULL_HANDLE;
  EXPECT_EQ(vkCreateDescriptorUpdateTemplate(Device, &TemplateInfo, nullptr,
                                             &Template),
            VK_SUCCESS);
  vkDestroyDescriptorUpdateTemplate(Device, Template, nullptr);
}

TEST_F(DescriptorTest, UnsupportedDescriptorTypeInTemplateEntryIsRejected) {
  VkDescriptorUpdateTemplateEntry Entry{};
  Entry.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
  Entry.descriptorCount = 1;
  VkDescriptorUpdateTemplateCreateInfo TemplateInfo{};
  TemplateInfo.descriptorUpdateEntryCount = 1;
  TemplateInfo.pDescriptorUpdateEntries = &Entry;
  TemplateInfo.templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET;
  VkDescriptorUpdateTemplate Template = VK_NULL_HANDLE;
  EXPECT_EQ(vkCreateDescriptorUpdateTemplate(Device, &TemplateInfo, nullptr,
                                             &Template),
            VK_ERROR_INITIALIZATION_FAILED);
}

TEST_F(DescriptorTest, PoolExhaustionFailsAllocation) {
  VkDescriptorSetLayoutBinding Binding{};
  Binding.binding = 0;
  Binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Binding.descriptorCount = 1;
  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.bindingCount = 1;
  LayoutInfo.pBindings = &Binding;
  VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);

  VkDescriptorPoolSize PoolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 1;
  PoolInfo.poolSizeCount = 1;
  PoolInfo.pPoolSizes = &PoolSize;
  VkDescriptorPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &Pool),
            VK_SUCCESS);

  VkDescriptorSetLayout Layouts[2] = {Layout, Layout};
  VkDescriptorSetAllocateInfo AllocInfo{};
  AllocInfo.descriptorPool = Pool;
  AllocInfo.descriptorSetCount = 2;
  AllocInfo.pSetLayouts = Layouts;
  VkDescriptorSet Sets[2] = {reinterpret_cast<VkDescriptorSet>(1),
                             reinterpret_cast<VkDescriptorSet>(1)};
  EXPECT_EQ(vkAllocateDescriptorSets(Device, &AllocInfo, Sets),
            VK_ERROR_OUT_OF_POOL_MEMORY);
  EXPECT_EQ(Sets[0], VK_NULL_HANDLE);
  EXPECT_EQ(Sets[1], VK_NULL_HANDLE);

  vkDestroyDescriptorPool(Device, Pool, nullptr);
  vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
}

TEST_F(DescriptorTest, ResetDescriptorPoolRestoresCapacity) {
  VkDescriptorSetLayoutBinding Binding{};
  Binding.binding = 0;
  Binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Binding.descriptorCount = 1;
  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.bindingCount = 1;
  LayoutInfo.pBindings = &Binding;
  VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);

  VkDescriptorPoolSize PoolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 1;
  PoolInfo.poolSizeCount = 1;
  PoolInfo.pPoolSizes = &PoolSize;
  VkDescriptorPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &Pool),
            VK_SUCCESS);

  VkDescriptorSetAllocateInfo AllocInfo{};
  AllocInfo.descriptorPool = Pool;
  AllocInfo.descriptorSetCount = 1;
  AllocInfo.pSetLayouts = &Layout;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateDescriptorSets(Device, &AllocInfo, &Set), VK_SUCCESS);

  ASSERT_EQ(vkResetDescriptorPool(Device, Pool, 0), VK_SUCCESS);
  ASSERT_EQ(vkAllocateDescriptorSets(Device, &AllocInfo, &Set), VK_SUCCESS);
  EXPECT_NE(Set, VK_NULL_HANDLE);

  vkDestroyDescriptorPool(Device, Pool, nullptr);
  vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
}

TEST_F(DescriptorTest, UniformBufferLayoutAcceptedAndDynamicOffsetCounted) {
  // V3: uniform buffers (see Descriptor.h's file comment for this
  // milestone's object-model-only scope).
  VkDescriptorSetLayoutBinding Binding{};
  Binding.binding = 0;
  Binding.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
  Binding.descriptorCount = 1;
  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.bindingCount = 1;
  LayoutInfo.pBindings = &Binding;
  VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);
  EXPECT_EQ(fromHandle<DescriptorSetLayout>(Layout)->dynamicOffsetCount(), 1u);

  VkDescriptorPoolSize PoolSize{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1};
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 1;
  PoolInfo.poolSizeCount = 1;
  PoolInfo.pPoolSizes = &PoolSize;
  VkDescriptorPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &Pool),
            VK_SUCCESS);

  VkDescriptorSetAllocateInfo AllocInfo{};
  AllocInfo.descriptorPool = Pool;
  AllocInfo.descriptorSetCount = 1;
  AllocInfo.pSetLayouts = &Layout;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateDescriptorSets(Device, &AllocInfo, &Set), VK_SUCCESS);

  VkBuffer Buf = createStorageBuffer(64);
  VkDescriptorBufferInfo BufInfo{Buf, 0, 32};
  VkWriteDescriptorSet Write{};
  Write.dstSet = Set;
  Write.dstBinding = 0;
  Write.descriptorCount = 1;
  Write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
  Write.pBufferInfo = &BufInfo;
  vkUpdateDescriptorSets(Device, 1, &Write, 0, nullptr);

  auto *S = fromHandle<DescriptorSet>(Set);
  std::vector<DescriptorBufferBinding> Array = S->bindingArray(0);
  ASSERT_EQ(Array.size(), 1u);
  EXPECT_EQ(Array[0].Buf, fromHandle<Buffer>(Buf));
  EXPECT_EQ(Array[0].Range, 32u);

  vkDestroyBuffer(Device, Buf, nullptr);
  vkDestroyDescriptorPool(Device, Pool, nullptr);
  vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
}

// Regression test for roadmap L384: per spec, an application may destroy
// a `VkDescriptorSetLayout` immediately after allocating descriptor sets
// from it -- the sets themselves remain valid and usable. `DescriptorSet`
// used to retain a raw `const DescriptorSetLayout *` pointing directly at
// the (now-destroyed) layout object, which dangled once the application
// destroyed the layout below, and crashed `getLayout().
// dynamicOffsetCount()` the first time a command buffer bound the
// (still-live) descriptor set -- `dEQP-VK.pipeline.*.multisample.misc.
// {basic,clear_attachments}.*.ds_resolve_sample_zero.*`'s own genuine
// `SIGSEGV` (a distinct, 46-case crash family this session discovered
// and fixed independently of -- and, per a direct case-name check, not
// overlapping with -- the separately-tracked "46 `pipeline` `SIGSEGV`"
// stability-triage bucket `L381`/`L382` also chipped away at the same
// session) exercises exactly this sequence via a command-buffer-execution
// path; this test exercises the same dangling-pointer bug directly via
// the object model, covering both `getLayout()` and `write()`'s own
// `Layout.find(Binding)` lookup (also previously a dereference of the
// dangling pointer).
TEST_F(DescriptorTest, UsableAfterDescriptorSetLayoutDestroyed) {
  VkDescriptorSetLayoutBinding Binding{};
  Binding.binding = 0;
  Binding.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
  Binding.descriptorCount = 1;
  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.bindingCount = 1;
  LayoutInfo.pBindings = &Binding;
  VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);

  VkDescriptorPoolSize PoolSize{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1};
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 1;
  PoolInfo.poolSizeCount = 1;
  PoolInfo.pPoolSizes = &PoolSize;
  VkDescriptorPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &Pool),
            VK_SUCCESS);

  VkDescriptorSetAllocateInfo AllocInfo{};
  AllocInfo.descriptorPool = Pool;
  AllocInfo.descriptorSetCount = 1;
  AllocInfo.pSetLayouts = &Layout;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateDescriptorSets(Device, &AllocInfo, &Set), VK_SUCCESS);

  // Destroy the descriptor set layout *before* using the descriptor set --
  // this must not leave `Set` holding a dangling pointer to it.
  vkDestroyDescriptorSetLayout(Device, Layout, nullptr);

  auto *S = fromHandle<DescriptorSet>(Set);
  EXPECT_EQ(S->getLayout().dynamicOffsetCount(), 1u);

  VkBuffer Buf = createStorageBuffer(64);
  VkDescriptorBufferInfo BufInfo{Buf, 0, 32};
  VkWriteDescriptorSet Write{};
  Write.dstSet = Set;
  Write.dstBinding = 0;
  Write.descriptorCount = 1;
  Write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
  Write.pBufferInfo = &BufInfo;
  vkUpdateDescriptorSets(Device, 1, &Write, 0, nullptr);

  std::vector<DescriptorBufferBinding> Array = S->bindingArray(0);
  ASSERT_EQ(Array.size(), 1u);
  EXPECT_EQ(Array[0].Buf, fromHandle<Buffer>(Buf));
  EXPECT_EQ(Array[0].Range, 32u);

  vkDestroyBuffer(Device, Buf, nullptr);
  vkDestroyDescriptorPool(Device, Pool, nullptr);
}

TEST_F(DescriptorTest, InputAttachmentWriteAndReadBack) {
  VkDescriptorSetLayoutBinding Binding{};
  Binding.binding = 0;
  Binding.descriptorType = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
  Binding.descriptorCount = 1;
  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.bindingCount = 1;
  LayoutInfo.pBindings = &Binding;
  VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);

  VkDescriptorPoolSize PoolSize{VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1};
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 1;
  PoolInfo.poolSizeCount = 1;
  PoolInfo.pPoolSizes = &PoolSize;
  VkDescriptorPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &Pool),
            VK_SUCCESS);

  VkDescriptorSetAllocateInfo AllocInfo{};
  AllocInfo.descriptorPool = Pool;
  AllocInfo.descriptorSetCount = 1;
  AllocInfo.pSetLayouts = &Layout;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateDescriptorSets(Device, &AllocInfo, &Set), VK_SUCCESS);

  VkDescriptorImageInfo ImageInfo{};
  ImageInfo.imageView = createImageView();
  ImageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
  VkWriteDescriptorSet Write{};
  Write.dstSet = Set;
  Write.dstBinding = 0;
  Write.descriptorCount = 1;
  Write.descriptorType = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
  Write.pImageInfo = &ImageInfo;
  vkUpdateDescriptorSets(Device, 1, &Write, 0, nullptr);

  auto *S = fromHandle<DescriptorSet>(Set);
  std::vector<DescriptorImageBinding> Array = S->imageBindingArray(0);
  ASSERT_EQ(Array.size(), 1u);
  EXPECT_EQ(Array[0].View, fromHandle<ImageView>(ImageInfo.imageView));
  EXPECT_EQ(Array[0].Samp, nullptr);
  EXPECT_EQ(Array[0].Layout, VK_IMAGE_LAYOUT_GENERAL);
  EXPECT_TRUE(S->bindingArray(0).empty());

  ASSERT_EQ(vkFreeDescriptorSets(Device, Pool, 1, &Set), VK_SUCCESS);
  vkDestroyDescriptorPool(Device, Pool, nullptr);
  vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
}

/// (V5) A `VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER` binding writes both
/// halves of `DescriptorImageBinding` from one `VkDescriptorImageInfo`, and
/// is materialized through `imageBindingArray` rather than `bindingArray`
/// (see `DescriptorSet`'s constructor).
TEST_F(DescriptorTest, CombinedImageSamplerWriteAndReadBack) {
  VkDescriptorSetLayoutBinding Binding{};
  Binding.binding = 0;
  Binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  Binding.descriptorCount = 1;
  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.bindingCount = 1;
  LayoutInfo.pBindings = &Binding;
  VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);

  VkDescriptorPoolSize PoolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 1;
  PoolInfo.poolSizeCount = 1;
  PoolInfo.pPoolSizes = &PoolSize;
  VkDescriptorPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &Pool),
            VK_SUCCESS);

  VkDescriptorSetAllocateInfo AllocInfo{};
  AllocInfo.descriptorPool = Pool;
  AllocInfo.descriptorSetCount = 1;
  AllocInfo.pSetLayouts = &Layout;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateDescriptorSets(Device, &AllocInfo, &Set), VK_SUCCESS);

  VkSamplerCreateInfo SamplerInfo{};
  VkSampler Samp = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateSampler(Device, &SamplerInfo, nullptr, &Samp), VK_SUCCESS);

  VkDescriptorImageInfo ImageInfo{};
  ImageInfo.sampler = Samp;
  ImageInfo.imageView = createImageView();
  ImageInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  VkWriteDescriptorSet Write{};
  Write.dstSet = Set;
  Write.dstBinding = 0;
  Write.descriptorCount = 1;
  Write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  Write.pImageInfo = &ImageInfo;
  vkUpdateDescriptorSets(Device, 1, &Write, 0, nullptr);

  auto *S = fromHandle<DescriptorSet>(Set);
  std::vector<DescriptorImageBinding> Array = S->imageBindingArray(0);
  ASSERT_EQ(Array.size(), 1u);
  EXPECT_EQ(Array[0].View, fromHandle<ImageView>(ImageInfo.imageView));
  EXPECT_EQ(Array[0].Samp, fromHandle<Sampler>(Samp));
  EXPECT_EQ(Array[0].Layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  // The plain (non-image) binding array is unaffected.
  EXPECT_TRUE(S->bindingArray(0).empty());

  vkDestroySampler(Device, Samp, nullptr);
  vkDestroyDescriptorPool(Device, Pool, nullptr);
  vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
}

/// (roadmap L153) A `VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER` binding
/// created with `pImmutableSamplers` set gets its sampler half seeded from
/// the layout at `vkAllocateDescriptorSets` time -- before any
/// `vkUpdateDescriptorSets` write ever touches this set, unlike the
/// mutable-sampler case (`CombinedImageSamplerWriteAndReadBack` above),
/// where the array starts out null until a write populates it.
TEST_F(DescriptorTest, ImmutableSamplerSeedsDescriptorAtAllocationTime) {
  VkSamplerCreateInfo SamplerInfo{};
  VkSampler ImmutableSamp = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateSampler(Device, &SamplerInfo, nullptr, &ImmutableSamp),
            VK_SUCCESS);

  VkDescriptorSetLayoutBinding Binding{};
  Binding.binding = 0;
  Binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  Binding.descriptorCount = 1;
  Binding.pImmutableSamplers = &ImmutableSamp;
  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.bindingCount = 1;
  LayoutInfo.pBindings = &Binding;
  VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);

  VkDescriptorPoolSize PoolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 1;
  PoolInfo.poolSizeCount = 1;
  PoolInfo.pPoolSizes = &PoolSize;
  VkDescriptorPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &Pool),
            VK_SUCCESS);

  VkDescriptorSetAllocateInfo AllocInfo{};
  AllocInfo.descriptorPool = Pool;
  AllocInfo.descriptorSetCount = 1;
  AllocInfo.pSetLayouts = &Layout;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateDescriptorSets(Device, &AllocInfo, &Set), VK_SUCCESS);

  // The sampler half is already populated, before any
  // `vkUpdateDescriptorSets` call at all.
  auto *S = fromHandle<DescriptorSet>(Set);
  std::vector<DescriptorImageBinding> Array = S->imageBindingArray(0);
  ASSERT_EQ(Array.size(), 1u);
  EXPECT_EQ(Array[0].Samp, fromHandle<Sampler>(ImmutableSamp));
  EXPECT_EQ(Array[0].View, nullptr);

  // Per spec, an application updating an immutable-sampler binding's
  // `COMBINED_IMAGE_SAMPLER` descriptor still applies the image half, but
  // the write's own (typically `VK_NULL_HANDLE`, mirroring real
  // applications and this exact shape in
  // `dEQP-VK.binding_model.shader_access.*.combined_image_sampler_
  // immutable.*`) sampler field must not clobber the immutable one.
  VkDescriptorImageInfo ImageInfo{};
  ImageInfo.sampler = VK_NULL_HANDLE;
  ImageInfo.imageView = createImageView();
  ImageInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  VkWriteDescriptorSet Write{};
  Write.dstSet = Set;
  Write.dstBinding = 0;
  Write.descriptorCount = 1;
  Write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  Write.pImageInfo = &ImageInfo;
  vkUpdateDescriptorSets(Device, 1, &Write, 0, nullptr);

  Array = S->imageBindingArray(0);
  ASSERT_EQ(Array.size(), 1u);
  EXPECT_EQ(Array[0].View, fromHandle<ImageView>(ImageInfo.imageView));
  EXPECT_EQ(Array[0].Samp, fromHandle<Sampler>(ImmutableSamp));
  EXPECT_EQ(Array[0].Layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

  ASSERT_EQ(vkFreeDescriptorSets(Device, Pool, 1, &Set), VK_SUCCESS);
  vkDestroyDescriptorPool(Device, Pool, nullptr);
  vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
  vkDestroySampler(Device, ImmutableSamp, nullptr);
}

/// (roadmap L153) `pImmutableSamplers` supplies one sampler handle per
/// array element -- a two-element `COMBINED_IMAGE_SAMPLER` array binding
/// gets each element seeded independently, not all from the same handle.
TEST_F(DescriptorTest, ImmutableSamplerArraySeedsEachElementIndependently) {
  VkSamplerCreateInfo SamplerInfo{};
  VkSampler ImmutableSamps[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
  ASSERT_EQ(vkCreateSampler(Device, &SamplerInfo, nullptr, &ImmutableSamps[0]),
            VK_SUCCESS);
  ASSERT_EQ(vkCreateSampler(Device, &SamplerInfo, nullptr, &ImmutableSamps[1]),
            VK_SUCCESS);
  ASSERT_NE(ImmutableSamps[0], ImmutableSamps[1]);

  VkDescriptorSetLayoutBinding Binding{};
  Binding.binding = 0;
  Binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  Binding.descriptorCount = 2;
  Binding.pImmutableSamplers = ImmutableSamps;
  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.bindingCount = 1;
  LayoutInfo.pBindings = &Binding;
  VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);

  VkDescriptorPoolSize PoolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2};
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 1;
  PoolInfo.poolSizeCount = 1;
  PoolInfo.pPoolSizes = &PoolSize;
  VkDescriptorPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &Pool),
            VK_SUCCESS);

  VkDescriptorSetAllocateInfo AllocInfo{};
  AllocInfo.descriptorPool = Pool;
  AllocInfo.descriptorSetCount = 1;
  AllocInfo.pSetLayouts = &Layout;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateDescriptorSets(Device, &AllocInfo, &Set), VK_SUCCESS);

  auto *S = fromHandle<DescriptorSet>(Set);
  std::vector<DescriptorImageBinding> Array = S->imageBindingArray(0);
  ASSERT_EQ(Array.size(), 2u);
  EXPECT_EQ(Array[0].Samp, fromHandle<Sampler>(ImmutableSamps[0]));
  EXPECT_EQ(Array[1].Samp, fromHandle<Sampler>(ImmutableSamps[1]));

  ASSERT_EQ(vkFreeDescriptorSets(Device, Pool, 1, &Set), VK_SUCCESS);
  vkDestroyDescriptorPool(Device, Pool, nullptr);
  vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
  vkDestroySampler(Device, ImmutableSamps[0], nullptr);
  vkDestroySampler(Device, ImmutableSamps[1], nullptr);
}

/// Roadmap E14 (`VK_EXT_inline_uniform_block`): a layout binding's
/// `descriptorCount` for this type is a byte size, not an array element
/// count -- creating the layout, allocating a set from it, and reading
/// back an (initially zero-filled) byte blob of that exact size must all
/// succeed.
TEST_F(DescriptorTest, InlineUniformBlockDescriptorTypeIsAccepted) {
  VkDescriptorSetLayoutBinding Binding{};
  Binding.binding = 0;
  Binding.descriptorType = VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK;
  Binding.descriptorCount = 16; // 16 bytes, not 16 descriptors.

  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.bindingCount = 1;
  LayoutInfo.pBindings = &Binding;
  VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);
  EXPECT_EQ(fromHandle<DescriptorSetLayout>(Layout)->find(0)->Count, 16u);
  // Never consumes a dynamic offset: it is not a dynamic descriptor type.
  EXPECT_EQ(fromHandle<DescriptorSetLayout>(Layout)->dynamicOffsetCount(), 0u);

  VkDescriptorPoolSize PoolSize{VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, 16};
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 1;
  PoolInfo.poolSizeCount = 1;
  PoolInfo.pPoolSizes = &PoolSize;
  VkDescriptorPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &Pool),
            VK_SUCCESS);

  VkDescriptorSetAllocateInfo AllocInfo{};
  AllocInfo.descriptorPool = Pool;
  AllocInfo.descriptorSetCount = 1;
  AllocInfo.pSetLayouts = &Layout;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateDescriptorSets(Device, &AllocInfo, &Set), VK_SUCCESS);

  auto *S = fromHandle<DescriptorSet>(Set);
  std::vector<uint8_t> Data = S->inlineUniformBlockData(0);
  ASSERT_EQ(Data.size(), 16u);
  EXPECT_TRUE(llvm::all_of(Data, [](uint8_t B) { return B == 0; }));

  ASSERT_EQ(vkFreeDescriptorSets(Device, Pool, 1, &Set), VK_SUCCESS);
  vkDestroyDescriptorPool(Device, Pool, nullptr);
  vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
}

/// Roadmap E14: `vkUpdateDescriptorSets` writes an inline uniform block's
/// bytes from a chained `VkWriteDescriptorSetInlineUniformBlock`, with
/// `dstArrayElement` as a byte offset and `descriptorCount` matching that
/// struct's own `dataSize`, per spec.
TEST_F(DescriptorTest, InlineUniformBlockWriteAndReadBack) {
  VkDescriptorSetLayoutBinding Binding{};
  Binding.binding = 0;
  Binding.descriptorType = VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK;
  Binding.descriptorCount = 16;
  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.bindingCount = 1;
  LayoutInfo.pBindings = &Binding;
  VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);

  VkDescriptorPoolSize PoolSize{VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, 16};
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 1;
  PoolInfo.poolSizeCount = 1;
  PoolInfo.pPoolSizes = &PoolSize;
  VkDescriptorPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &Pool),
            VK_SUCCESS);

  VkDescriptorSetAllocateInfo AllocInfo{};
  AllocInfo.descriptorPool = Pool;
  AllocInfo.descriptorSetCount = 1;
  AllocInfo.pSetLayouts = &Layout;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateDescriptorSets(Device, &AllocInfo, &Set), VK_SUCCESS);

  // Write the last 4 bytes of the 16-byte block, leaving the first 12 zero.
  uint32_t Payload = 0xdeadbeefu;
  VkWriteDescriptorSetInlineUniformBlock InlineInfo{};
  InlineInfo.sType =
      VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_INLINE_UNIFORM_BLOCK;
  InlineInfo.dataSize = sizeof(Payload);
  InlineInfo.pData = &Payload;
  VkWriteDescriptorSet Write{};
  Write.pNext = &InlineInfo;
  Write.dstSet = Set;
  Write.dstBinding = 0;
  Write.dstArrayElement = 12; // Byte offset, not an array index.
  Write.descriptorCount = sizeof(Payload);
  Write.descriptorType = VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK;
  vkUpdateDescriptorSets(Device, 1, &Write, 0, nullptr);

  auto *S = fromHandle<DescriptorSet>(Set);
  std::vector<uint8_t> Data = S->inlineUniformBlockData(0);
  ASSERT_EQ(Data.size(), 16u);
  EXPECT_TRUE(llvm::all_of(llvm::ArrayRef<uint8_t>(Data).take_front(12),
                           [](uint8_t B) { return B == 0; }));
  uint32_t Readback;
  std::memcpy(&Readback, Data.data() + 12, sizeof(Readback));
  EXPECT_EQ(Readback, Payload);

  ASSERT_EQ(vkFreeDescriptorSets(Device, Pool, 1, &Set), VK_SUCCESS);
  vkDestroyDescriptorPool(Device, Pool, nullptr);
  vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
}

/// Roadmap E14: `vkUpdateDescriptorSetWithTemplate` mirrors
/// `vkUpdateDescriptorSets`'s inline-uniform-block handling -- a single
/// ranged byte write, with `stride` ignored, rather than a per-array-
/// element loop.
TEST_F(DescriptorTest, InlineUniformBlockUpdateWithTemplateMatchesDirectWrite) {
  VkDescriptorSetLayoutBinding Binding{};
  Binding.binding = 0;
  Binding.descriptorType = VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK;
  Binding.descriptorCount = 8;
  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.bindingCount = 1;
  LayoutInfo.pBindings = &Binding;
  VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);

  VkDescriptorPoolSize PoolSize{VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, 8};
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 1;
  PoolInfo.poolSizeCount = 1;
  PoolInfo.pPoolSizes = &PoolSize;
  VkDescriptorPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &Pool),
            VK_SUCCESS);

  VkDescriptorSetAllocateInfo AllocInfo{};
  AllocInfo.descriptorPool = Pool;
  AllocInfo.descriptorSetCount = 1;
  AllocInfo.pSetLayouts = &Layout;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateDescriptorSets(Device, &AllocInfo, &Set), VK_SUCCESS);

  VkDescriptorUpdateTemplateEntry Entry{};
  Entry.dstBinding = 0;
  Entry.dstArrayElement = 0;
  Entry.descriptorCount = 8; // Bytes, not array elements.
  Entry.descriptorType = VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK;
  Entry.offset = 4; // Skip 4 leading bytes of the source buffer.
  Entry.stride = 0; // Ignored for this descriptor type.
  VkDescriptorUpdateTemplateCreateInfo TemplateInfo{};
  TemplateInfo.descriptorUpdateEntryCount = 1;
  TemplateInfo.pDescriptorUpdateEntries = &Entry;
  TemplateInfo.templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET;
  VkDescriptorUpdateTemplate Template = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorUpdateTemplate(Device, &TemplateInfo, nullptr,
                                             &Template),
            VK_SUCCESS);

  uint8_t SrcBuffer[12] = {0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8};
  vkUpdateDescriptorSetWithTemplate(Device, Set, Template, SrcBuffer);

  auto *S = fromHandle<DescriptorSet>(Set);
  std::vector<uint8_t> Data = S->inlineUniformBlockData(0);
  ASSERT_EQ(Data.size(), 8u);
  EXPECT_EQ(std::memcmp(Data.data(), SrcBuffer + 4, 8), 0);

  vkDestroyDescriptorUpdateTemplate(Device, Template, nullptr);
  ASSERT_EQ(vkFreeDescriptorSets(Device, Pool, 1, &Set), VK_SUCCESS);
  vkDestroyDescriptorPool(Device, Pool, nullptr);
  vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
}

/// Roadmap E14: `vkCmdCopyDescriptorSet`-issued `VkCopyDescriptorSet`
/// entries for an inline uniform block copy a byte range, per
/// `srcArrayElement`/`dstArrayElement`/`descriptorCount` all being byte
/// counts/offsets for this descriptor type, exactly like the write path.
TEST_F(DescriptorTest, InlineUniformBlockCopyBetweenSets) {
  VkDescriptorSetLayoutBinding Binding{};
  Binding.binding = 0;
  Binding.descriptorType = VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK;
  Binding.descriptorCount = 8;
  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.bindingCount = 1;
  LayoutInfo.pBindings = &Binding;
  VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);

  VkDescriptorPoolSize PoolSize{VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, 16};
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 2;
  PoolInfo.poolSizeCount = 1;
  PoolInfo.pPoolSizes = &PoolSize;
  VkDescriptorPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &Pool),
            VK_SUCCESS);

  VkDescriptorSetLayout Layouts[2] = {Layout, Layout};
  VkDescriptorSetAllocateInfo AllocInfo{};
  AllocInfo.descriptorPool = Pool;
  AllocInfo.descriptorSetCount = 2;
  AllocInfo.pSetLayouts = Layouts;
  VkDescriptorSet Sets[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
  ASSERT_EQ(vkAllocateDescriptorSets(Device, &AllocInfo, Sets), VK_SUCCESS);

  uint64_t Payload = 0x0102030405060708ull;
  VkWriteDescriptorSetInlineUniformBlock InlineInfo{};
  InlineInfo.sType =
      VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_INLINE_UNIFORM_BLOCK;
  InlineInfo.dataSize = sizeof(Payload);
  InlineInfo.pData = &Payload;
  VkWriteDescriptorSet Write{};
  Write.pNext = &InlineInfo;
  Write.dstSet = Sets[0];
  Write.dstBinding = 0;
  Write.descriptorCount = sizeof(Payload);
  Write.descriptorType = VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK;
  vkUpdateDescriptorSets(Device, 1, &Write, 0, nullptr);

  VkCopyDescriptorSet Copy{};
  Copy.srcSet = Sets[0];
  Copy.srcBinding = 0;
  Copy.dstSet = Sets[1];
  Copy.dstBinding = 0;
  Copy.descriptorCount = 8;
  vkUpdateDescriptorSets(Device, 0, nullptr, 1, &Copy);

  auto *Dst = fromHandle<DescriptorSet>(Sets[1]);
  std::vector<uint8_t> Data = Dst->inlineUniformBlockData(0);
  ASSERT_EQ(Data.size(), 8u);
  uint64_t Readback;
  std::memcpy(&Readback, Data.data(), sizeof(Readback));
  EXPECT_EQ(Readback, Payload);

  ASSERT_EQ(vkFreeDescriptorSets(Device, Pool, 2, Sets), VK_SUCCESS);
  vkDestroyDescriptorPool(Device, Pool, nullptr);
  vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
}

/// (roadmap L154) A `VkCopyDescriptorSet` whose `descriptorCount` exceeds
/// one binding's own declared array size must, per spec, continue into the
/// next consecutively-numbered binding(s) -- exactly the shape
/// `dEQP-VK.binding_model.descriptor_copy.misc.copy_immutable_sampler_*`
/// exercises: several single-element (`descriptorCount == 1`) sampler
/// bindings copied by one `VkCopyDescriptorSet` whose own `descriptorCount`
/// spans all of them. Reproduces that shape directly with 3 single-element
/// `STORAGE_BUFFER` bindings (0, 1, 2) instead, confirming the underlying
/// bug (found while root-causing that CTS failure) is not specific to
/// samplers/images: the copy loop only ever consulted `Copy.srcBinding`'s
/// own array and silently dropped anything past its first element.
TEST_F(DescriptorTest, CopyDescriptorSetSpansConsecutiveBufferBindings) {
  VkDescriptorSetLayoutBinding Bindings[3]{};
  for (uint32_t I = 0; I != 3; ++I) {
    Bindings[I].binding = I;
    Bindings[I].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    Bindings[I].descriptorCount = 1;
  }
  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.bindingCount = 3;
  LayoutInfo.pBindings = Bindings;
  VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);

  VkDescriptorPoolSize PoolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 6};
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 2;
  PoolInfo.poolSizeCount = 1;
  PoolInfo.pPoolSizes = &PoolSize;
  VkDescriptorPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &Pool),
            VK_SUCCESS);

  VkDescriptorSetLayout Layouts[2] = {Layout, Layout};
  VkDescriptorSetAllocateInfo AllocInfo{};
  AllocInfo.descriptorPool = Pool;
  AllocInfo.descriptorSetCount = 2;
  AllocInfo.pSetLayouts = Layouts;
  VkDescriptorSet Sets[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
  ASSERT_EQ(vkAllocateDescriptorSets(Device, &AllocInfo, Sets), VK_SUCCESS);

  VkBuffer Bufs[3] = {createStorageBuffer(64), createStorageBuffer(64),
                      createStorageBuffer(64)};
  VkDescriptorBufferInfo BufInfos[3]{};
  VkWriteDescriptorSet Writes[3]{};
  for (uint32_t I = 0; I != 3; ++I) {
    BufInfos[I] = {Bufs[I], /*offset=*/I * 4u, /*range=*/16};
    Writes[I].dstSet = Sets[0];
    Writes[I].dstBinding = I;
    Writes[I].descriptorCount = 1;
    Writes[I].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    Writes[I].pBufferInfo = &BufInfos[I];
  }
  vkUpdateDescriptorSets(Device, 3, Writes, 0, nullptr);

  // One copy, spanning all 3 single-element source (and destination)
  // bindings -- the exact shape the CTS failure exercises.
  VkCopyDescriptorSet Copy{};
  Copy.srcSet = Sets[0];
  Copy.srcBinding = 0;
  Copy.dstSet = Sets[1];
  Copy.dstBinding = 0;
  Copy.descriptorCount = 3;
  vkUpdateDescriptorSets(Device, 0, nullptr, 1, &Copy);

  auto *Dst = fromHandle<DescriptorSet>(Sets[1]);
  for (uint32_t I = 0; I != 3; ++I) {
    std::vector<DescriptorBufferBinding> Array = Dst->bindingArray(I);
    ASSERT_EQ(Array.size(), 1u);
    EXPECT_EQ(Array[0].Buf, fromHandle<Buffer>(Bufs[I]));
    EXPECT_EQ(Array[0].Offset, I * 4u);
    EXPECT_EQ(Array[0].Range, 16u);
  }

  ASSERT_EQ(vkFreeDescriptorSets(Device, Pool, 2, Sets), VK_SUCCESS);
  for (VkBuffer Buf : Bufs)
    vkDestroyBuffer(Device, Buf, nullptr);
  vkDestroyDescriptorPool(Device, Pool, nullptr);
  vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
}

/// (roadmap L154) Same bug, same fix, exercised through the image-binding
/// copy loop instead of the buffer one -- the actual descriptor type
/// (`COMBINED_IMAGE_SAMPLER`) the originally-failing
/// `copy_immutable_sampler_*` CTS cases use.
TEST_F(DescriptorTest, CopyDescriptorSetSpansConsecutiveImageBindings) {
  VkDescriptorSetLayoutBinding Bindings[3]{};
  for (uint32_t I = 0; I != 3; ++I) {
    Bindings[I].binding = I;
    Bindings[I].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    Bindings[I].descriptorCount = 1;
  }
  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.bindingCount = 3;
  LayoutInfo.pBindings = Bindings;
  VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);

  VkDescriptorPoolSize PoolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 6};
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 2;
  PoolInfo.poolSizeCount = 1;
  PoolInfo.pPoolSizes = &PoolSize;
  VkDescriptorPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &Pool),
            VK_SUCCESS);

  VkDescriptorSetLayout Layouts[2] = {Layout, Layout};
  VkDescriptorSetAllocateInfo AllocInfo{};
  AllocInfo.descriptorPool = Pool;
  AllocInfo.descriptorSetCount = 2;
  AllocInfo.pSetLayouts = Layouts;
  VkDescriptorSet Sets[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
  ASSERT_EQ(vkAllocateDescriptorSets(Device, &AllocInfo, Sets), VK_SUCCESS);

  VkSamplerCreateInfo SamplerInfo{};
  VkSampler Samp = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateSampler(Device, &SamplerInfo, nullptr, &Samp), VK_SUCCESS);

  VkDescriptorImageInfo ImageInfos[3]{};
  VkWriteDescriptorSet Writes[3]{};
  for (uint32_t I = 0; I != 3; ++I) {
    ImageInfos[I].sampler = Samp;
    ImageInfos[I].imageView = createImageView();

    ImageInfos[I].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    Writes[I].dstSet = Sets[0];
    Writes[I].dstBinding = I;
    Writes[I].descriptorCount = 1;
    Writes[I].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    Writes[I].pImageInfo = &ImageInfos[I];
  }
  vkUpdateDescriptorSets(Device, 3, Writes, 0, nullptr);

  VkCopyDescriptorSet Copy{};
  Copy.srcSet = Sets[0];
  Copy.srcBinding = 0;
  Copy.dstSet = Sets[1];
  Copy.dstBinding = 0;
  Copy.descriptorCount = 3;
  vkUpdateDescriptorSets(Device, 0, nullptr, 1, &Copy);

  auto *Dst = fromHandle<DescriptorSet>(Sets[1]);
  for (uint32_t I = 0; I != 3; ++I) {
    std::vector<DescriptorImageBinding> Array = Dst->imageBindingArray(I);
    ASSERT_EQ(Array.size(), 1u);
    EXPECT_EQ(Array[0].View, fromHandle<ImageView>(ImageInfos[I].imageView));
    EXPECT_EQ(Array[0].Samp, fromHandle<Sampler>(Samp));
    EXPECT_EQ(Array[0].Layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  }

  ASSERT_EQ(vkFreeDescriptorSets(Device, Pool, 2, Sets), VK_SUCCESS);
  vkDestroySampler(Device, Samp, nullptr);
  vkDestroyDescriptorPool(Device, Pool, nullptr);
  vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
}

/// (roadmap L154) Same bug/fix as the two tests above, exercised through
/// the inline-uniform-block copy loop's own byte-range spanning instead of
/// an element-array one -- no current CTS case exercises this shape, but
/// the fix generalizes uniformly across all three copy loops, so this
/// confirms it actually does.
TEST_F(DescriptorTest,
       CopyDescriptorSetSpansConsecutiveInlineUniformBlockBindings) {
  VkDescriptorSetLayoutBinding Bindings[2]{};
  for (uint32_t I = 0; I != 2; ++I) {
    Bindings[I].binding = I;
    Bindings[I].descriptorType = VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK;
    Bindings[I].descriptorCount = 4;
  }
  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.bindingCount = 2;
  LayoutInfo.pBindings = Bindings;
  VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);

  VkDescriptorPoolSize PoolSize{VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, 16};
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 2;
  PoolInfo.poolSizeCount = 1;
  PoolInfo.pPoolSizes = &PoolSize;
  VkDescriptorPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &Pool),
            VK_SUCCESS);

  VkDescriptorSetLayout Layouts[2] = {Layout, Layout};
  VkDescriptorSetAllocateInfo AllocInfo{};
  AllocInfo.descriptorPool = Pool;
  AllocInfo.descriptorSetCount = 2;
  AllocInfo.pSetLayouts = Layouts;
  VkDescriptorSet Sets[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
  ASSERT_EQ(vkAllocateDescriptorSets(Device, &AllocInfo, Sets), VK_SUCCESS);

  // Binding 0 gets bytes 0-3, binding 1 gets bytes 4-7 -- one 8-byte
  // payload, split across the two 4-byte blocks.
  uint8_t Payload[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  for (uint32_t I = 0; I != 2; ++I) {
    VkWriteDescriptorSetInlineUniformBlock InlineInfo{};
    InlineInfo.sType =
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_INLINE_UNIFORM_BLOCK;
    InlineInfo.dataSize = 4;
    InlineInfo.pData = Payload + I * 4;
    VkWriteDescriptorSet Write{};
    Write.pNext = &InlineInfo;
    Write.dstSet = Sets[0];
    Write.dstBinding = I;
    Write.descriptorCount = 4;
    Write.descriptorType = VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK;
    vkUpdateDescriptorSets(Device, 1, &Write, 0, nullptr);
  }

  // One copy, 8 bytes starting at binding 0 byte 0 -- spans past binding
  // 0's own 4-byte block into binding 1's.
  VkCopyDescriptorSet Copy{};
  Copy.srcSet = Sets[0];
  Copy.srcBinding = 0;
  Copy.dstSet = Sets[1];
  Copy.dstBinding = 0;
  Copy.descriptorCount = 8;
  vkUpdateDescriptorSets(Device, 0, nullptr, 1, &Copy);

  auto *Dst = fromHandle<DescriptorSet>(Sets[1]);
  for (uint32_t I = 0; I != 2; ++I) {
    std::vector<uint8_t> Data = Dst->inlineUniformBlockData(I);
    ASSERT_EQ(Data.size(), 4u);
    EXPECT_EQ(std::memcmp(Data.data(), Payload + I * 4, 4), 0);
  }

  ASSERT_EQ(vkFreeDescriptorSets(Device, Pool, 2, Sets), VK_SUCCESS);
  vkDestroyDescriptorPool(Device, Pool, nullptr);
  vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
}

/// (roadmap L154) The `VkWriteDescriptorSet` counterpart to
/// `CopyDescriptorSetSpansConsecutiveBufferBindings` above: per spec, a
/// single write whose `descriptorCount` exceeds `dstBinding`'s own
/// declared array size must likewise continue writing into the next
/// consecutively-numbered binding(s), consuming `pBufferInfo` in order --
/// exactly the shape `dEQP-VK.glsl.shader_expect_assume.compute.assume.
/// storagebuffer` (and its `expect.storagebuffer_*` siblings) exercise:
/// one `VkWriteDescriptorSet` with `dstBinding = 0` and
/// `descriptorCount = 2` meant to populate both a single-element output
/// buffer binding 0 and a single-element input buffer binding 1.
/// `applyDescriptorWrite`'s per-element loop previously wrote every
/// element to the fixed `Write.dstBinding`, silently dropping anything
/// past that binding's own first element instead of spilling into
/// binding 1 -- leaving binding 1 permanently unpopulated
/// (`ResourceKind::None`) and the shader's second buffer load always
/// reading as if unbound.
TEST_F(DescriptorTest, WriteDescriptorSetSpansConsecutiveBufferBindings) {
  VkDescriptorSetLayoutBinding Bindings[3]{};
  for (uint32_t I = 0; I != 3; ++I) {
    Bindings[I].binding = I;
    Bindings[I].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    Bindings[I].descriptorCount = 1;
  }
  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.bindingCount = 3;
  LayoutInfo.pBindings = Bindings;
  VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);

  VkDescriptorPoolSize PoolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3};
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 1;
  PoolInfo.poolSizeCount = 1;
  PoolInfo.pPoolSizes = &PoolSize;
  VkDescriptorPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &Pool),
            VK_SUCCESS);

  VkDescriptorSetAllocateInfo AllocInfo{};
  AllocInfo.descriptorPool = Pool;
  AllocInfo.descriptorSetCount = 1;
  AllocInfo.pSetLayouts = &Layout;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateDescriptorSets(Device, &AllocInfo, &Set), VK_SUCCESS);

  VkBuffer Bufs[3] = {createStorageBuffer(64), createStorageBuffer(64),
                      createStorageBuffer(64)};
  VkDescriptorBufferInfo BufInfos[3]{};
  for (uint32_t I = 0; I != 3; ++I)
    BufInfos[I] = {Bufs[I], /*offset=*/I * 4u, /*range=*/16};

  // One write, dstBinding = 0, descriptorCount = 3 -- spans past binding
  // 0's own single element into bindings 1 and 2.
  VkWriteDescriptorSet Write{};
  Write.dstSet = Set;
  Write.dstBinding = 0;
  Write.descriptorCount = 3;
  Write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Write.pBufferInfo = BufInfos;
  vkUpdateDescriptorSets(Device, 1, &Write, 0, nullptr);

  auto *DstSet = fromHandle<DescriptorSet>(Set);
  for (uint32_t I = 0; I != 3; ++I) {
    std::vector<DescriptorBufferBinding> Array = DstSet->bindingArray(I);
    ASSERT_EQ(Array.size(), 1u);
    EXPECT_EQ(Array[0].Buf, fromHandle<Buffer>(Bufs[I]));
    EXPECT_EQ(Array[0].Offset, I * 4u);
    EXPECT_EQ(Array[0].Range, 16u);
  }

  ASSERT_EQ(vkFreeDescriptorSets(Device, Pool, 1, &Set), VK_SUCCESS);
  for (VkBuffer Buf : Bufs)
    vkDestroyBuffer(Device, Buf, nullptr);
  vkDestroyDescriptorPool(Device, Pool, nullptr);
  vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
}

/// (Roadmap L299 continued) The `VkDescriptorUpdateTemplateEntry`
/// counterpart to `WriteDescriptorSetSpansConsecutiveBufferBindings`
/// above: `applyDescriptorUpdateTemplate` never got the matching
/// cross-binding overflow fix `applyDescriptorWrite` has had since L154,
/// so a template entry whose `descriptorCount` exceeds `dstBinding`'s own
/// declared array size silently dropped every descriptor past that
/// binding's first element instead of spilling into the next binding --
/// exactly the shape CTS's own
/// `dEQP-VK.api.command_buffers.secondary_push_descriptor_set_with_
/// template` exercises (one template entry, `dstBinding = 0`,
/// `descriptorCount = 2`, meant to populate both a single-element output
/// buffer binding 0 and a single-element input buffer binding 1).
TEST_F(DescriptorTest, UpdateTemplateSpansConsecutiveBufferBindings) {
  VkDescriptorSetLayoutBinding Bindings[3]{};
  for (uint32_t I = 0; I != 3; ++I) {
    Bindings[I].binding = I;
    Bindings[I].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    Bindings[I].descriptorCount = 1;
  }
  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.bindingCount = 3;
  LayoutInfo.pBindings = Bindings;
  VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);

  VkDescriptorPoolSize PoolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3};
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 1;
  PoolInfo.poolSizeCount = 1;
  PoolInfo.pPoolSizes = &PoolSize;
  VkDescriptorPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &Pool),
            VK_SUCCESS);

  VkDescriptorSetAllocateInfo AllocInfo{};
  AllocInfo.descriptorPool = Pool;
  AllocInfo.descriptorSetCount = 1;
  AllocInfo.pSetLayouts = &Layout;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateDescriptorSets(Device, &AllocInfo, &Set), VK_SUCCESS);

  VkBuffer Bufs[3] = {createStorageBuffer(64), createStorageBuffer(64),
                      createStorageBuffer(64)};
  VkDescriptorBufferInfo BufInfos[3]{};
  for (uint32_t I = 0; I != 3; ++I)
    BufInfos[I] = {Bufs[I], /*offset=*/I * 4u, /*range=*/16};

  // One template entry, dstBinding = 0, descriptorCount = 3 -- spans past
  // binding 0's own single element into bindings 1 and 2.
  VkDescriptorUpdateTemplateEntry Entry{};
  Entry.dstBinding = 0;
  Entry.dstArrayElement = 0;
  Entry.descriptorCount = 3;
  Entry.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Entry.offset = 0;
  Entry.stride = sizeof(VkDescriptorBufferInfo);

  VkDescriptorUpdateTemplateCreateInfo TemplateInfo{};
  TemplateInfo.descriptorUpdateEntryCount = 1;
  TemplateInfo.pDescriptorUpdateEntries = &Entry;
  TemplateInfo.templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET;
  TemplateInfo.descriptorSetLayout = Layout;

  VkDescriptorUpdateTemplate Template = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorUpdateTemplate(Device, &TemplateInfo, nullptr,
                                             &Template),
            VK_SUCCESS);

  vkUpdateDescriptorSetWithTemplate(Device, Set, Template, BufInfos);

  auto *DstSet = fromHandle<DescriptorSet>(Set);
  for (uint32_t I = 0; I != 3; ++I) {
    std::vector<DescriptorBufferBinding> Array = DstSet->bindingArray(I);
    ASSERT_EQ(Array.size(), 1u);
    EXPECT_EQ(Array[0].Buf, fromHandle<Buffer>(Bufs[I]));
    EXPECT_EQ(Array[0].Offset, I * 4u);
    EXPECT_EQ(Array[0].Range, 16u);
  }

  vkDestroyDescriptorUpdateTemplate(Device, Template, nullptr);
  ASSERT_EQ(vkFreeDescriptorSets(Device, Pool, 1, &Set), VK_SUCCESS);
  for (VkBuffer Buf : Bufs)
    vkDestroyBuffer(Device, Buf, nullptr);
  vkDestroyDescriptorPool(Device, Pool, nullptr);
  vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
}

/// the layout's own highest-numbered binding, with no chained
/// `VkDescriptorSetVariableDescriptorCountAllocateInfo` at allocation time:
/// the allocated set's binding array is the full layout-declared `Count`,
/// matching the spec's stated default ("as if... set to descriptorCount of
/// the descriptor set layout").
TEST_F(DescriptorTest, VariableDescriptorCountDefaultsToLayoutMax) {
  VkDescriptorSetLayoutBinding Bindings[2]{};
  Bindings[0].binding = 0;
  Bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Bindings[0].descriptorCount = 1;
  Bindings[1].binding = 1;
  Bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Bindings[1].descriptorCount = 3;

  VkDescriptorBindingFlags Flags[2] = {
      0, VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT};
  VkDescriptorSetLayoutBindingFlagsCreateInfo FlagsInfo{};
  FlagsInfo.sType =
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
  FlagsInfo.bindingCount = 2;
  FlagsInfo.pBindingFlags = Flags;

  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.pNext = &FlagsInfo;
  LayoutInfo.bindingCount = 2;
  LayoutInfo.pBindings = Bindings;
  VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);
  EXPECT_TRUE(fromHandle<DescriptorSetLayout>(Layout)->find(1)->VariableCount);

  VkDescriptorPoolSize PoolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4};
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 1;
  PoolInfo.poolSizeCount = 1;
  PoolInfo.pPoolSizes = &PoolSize;
  VkDescriptorPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &Pool),
            VK_SUCCESS);

  VkDescriptorSetAllocateInfo AllocInfo{};
  AllocInfo.descriptorPool = Pool;
  AllocInfo.descriptorSetCount = 1;
  AllocInfo.pSetLayouts = &Layout;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateDescriptorSets(Device, &AllocInfo, &Set), VK_SUCCESS);
  EXPECT_EQ(fromHandle<DescriptorSet>(Set)->bindingArray(1).size(), 3u);

  vkDestroyDescriptorPool(Device, Pool, nullptr);
  vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
}

/// A chained `VkDescriptorSetVariableDescriptorCountAllocateInfo` requesting
/// fewer than the layout's declared max sizes that one allocated instance's
/// array to the smaller, real count -- independent of the layout's own
/// (unchanged) max, which any other set allocated from the same layout may
/// still use in full.
TEST_F(DescriptorTest, VariableDescriptorCountAllocationSizesSmallerReal) {
  VkDescriptorSetLayoutBinding Binding{};
  Binding.binding = 0;
  Binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Binding.descriptorCount = 5;

  VkDescriptorBindingFlags Flag =
      VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT;
  VkDescriptorSetLayoutBindingFlagsCreateInfo FlagsInfo{};
  FlagsInfo.sType =
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
  FlagsInfo.bindingCount = 1;
  FlagsInfo.pBindingFlags = &Flag;

  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.pNext = &FlagsInfo;
  LayoutInfo.bindingCount = 1;
  LayoutInfo.pBindings = &Binding;
  VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);

  VkDescriptorPoolSize PoolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 5};
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 1;
  PoolInfo.poolSizeCount = 1;
  PoolInfo.pPoolSizes = &PoolSize;
  VkDescriptorPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &Pool),
            VK_SUCCESS);

  uint32_t RealCount = 2;
  VkDescriptorSetVariableDescriptorCountAllocateInfo CountInfo{};
  CountInfo.sType =
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO;
  CountInfo.descriptorSetCount = 1;
  CountInfo.pDescriptorCounts = &RealCount;

  VkDescriptorSetAllocateInfo AllocInfo{};
  AllocInfo.pNext = &CountInfo;
  AllocInfo.descriptorPool = Pool;
  AllocInfo.descriptorSetCount = 1;
  AllocInfo.pSetLayouts = &Layout;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateDescriptorSets(Device, &AllocInfo, &Set), VK_SUCCESS);
  EXPECT_EQ(fromHandle<DescriptorSet>(Set)->bindingArray(0).size(), 2u);

  vkDestroyDescriptorPool(Device, Pool, nullptr);
  vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
}

/// A requested real count exceeding the layout's own declared max is
/// rejected, per `VkDescriptorSetVariableDescriptorCountAllocateInfo`'s own
/// "must be less than or equal to the descriptorCount of that binding"
/// spec text.
TEST_F(DescriptorTest, VariableDescriptorCountAboveLayoutMaxIsRejected) {
  VkDescriptorSetLayoutBinding Binding{};
  Binding.binding = 0;
  Binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Binding.descriptorCount = 3;

  VkDescriptorBindingFlags Flag =
      VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT;
  VkDescriptorSetLayoutBindingFlagsCreateInfo FlagsInfo{};
  FlagsInfo.sType =
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
  FlagsInfo.bindingCount = 1;
  FlagsInfo.pBindingFlags = &Flag;

  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.pNext = &FlagsInfo;
  LayoutInfo.bindingCount = 1;
  LayoutInfo.pBindings = &Binding;
  VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);

  VkDescriptorPoolSize PoolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3};
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 1;
  PoolInfo.poolSizeCount = 1;
  PoolInfo.pPoolSizes = &PoolSize;
  VkDescriptorPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &Pool),
            VK_SUCCESS);

  uint32_t RealCount = 4; // Exceeds the layout's declared Count == 3.
  VkDescriptorSetVariableDescriptorCountAllocateInfo CountInfo{};
  CountInfo.sType =
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO;
  CountInfo.descriptorSetCount = 1;
  CountInfo.pDescriptorCounts = &RealCount;

  VkDescriptorSetAllocateInfo AllocInfo{};
  AllocInfo.pNext = &CountInfo;
  AllocInfo.descriptorPool = Pool;
  AllocInfo.descriptorSetCount = 1;
  AllocInfo.pSetLayouts = &Layout;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  EXPECT_EQ(vkAllocateDescriptorSets(Device, &AllocInfo, &Set),
            VK_ERROR_INITIALIZATION_FAILED);

  vkDestroyDescriptorPool(Device, Pool, nullptr);
  vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
}

/// Per spec, `VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT` may only
/// be used on a layout's own highest-numbered binding; setting it on any
/// other binding is rejected at layout creation rather than silently
/// accepted (matching this codebase's "malformed input fails cleanly"
/// convention).
TEST_F(DescriptorTest, VariableDescriptorCountOnNonLastBindingIsRejected) {
  VkDescriptorSetLayoutBinding Bindings[2]{};
  Bindings[0].binding = 0;
  Bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Bindings[0].descriptorCount = 1;
  Bindings[1].binding = 1;
  Bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Bindings[1].descriptorCount = 1;

  VkDescriptorBindingFlags Flags[2] = {
      VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT, 0};
  VkDescriptorSetLayoutBindingFlagsCreateInfo FlagsInfo{};
  FlagsInfo.sType =
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
  FlagsInfo.bindingCount = 2;
  FlagsInfo.pBindingFlags = Flags;

  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.pNext = &FlagsInfo;
  LayoutInfo.bindingCount = 2;
  LayoutInfo.pBindings = Bindings;
  VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
  EXPECT_EQ(vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_ERROR_INITIALIZATION_FAILED);
}

/// `vkGetDescriptorSetLayoutSupport`'s chained
/// `VkDescriptorSetVariableDescriptorCountLayoutSupport` reports the largest
/// count the flagged binding could be allocated with: independent of its own
/// declared `descriptorCount`, bounded by the per-set limit for its type less
/// what other bindings already consume, raised to the update-after-bind limit
/// for an update-after-bind layout, and a byte size bounded by
/// `maxInlineUniformBlockSize` for an inline uniform block
/// (`dEQP-VK.api.maintenance3_check.support_count_*`).
TEST_F(DescriptorTest, GetLayoutSupportReportsMaxVariableDescriptorCount) {
  VkPhysicalDeviceInlineUniformBlockProperties InlineProps{};
  InlineProps.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INLINE_UNIFORM_BLOCK_PROPERTIES;
  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &InlineProps;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);
  const VkPhysicalDeviceLimits &Limits = Props2.properties.limits;

  VkDescriptorSetLayoutBinding Bindings[2]{};
  Bindings[0].binding = 0;
  Bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Bindings[0].descriptorCount = 3;
  Bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  Bindings[1].binding = 1;
  Bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

  VkDescriptorBindingFlags Flags[2] = {
      0, VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT};
  VkDescriptorSetLayoutBindingFlagsCreateInfo FlagsInfo{};
  FlagsInfo.sType =
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
  FlagsInfo.bindingCount = 2;
  FlagsInfo.pBindingFlags = Flags;

  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.pNext = &FlagsInfo;
  LayoutInfo.bindingCount = 2;
  LayoutInfo.pBindings = Bindings;

  auto Query = [&](VkDescriptorType Type, uint32_t Count) {
    Bindings[1].descriptorType = Type;
    Bindings[1].descriptorCount = Count;
    VkDescriptorSetVariableDescriptorCountLayoutSupport CountSupport{};
    CountSupport.sType =
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_LAYOUT_SUPPORT;
    CountSupport.maxVariableDescriptorCount = ~0u;
    VkDescriptorSetLayoutSupport Support{};
    Support.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_SUPPORT;
    Support.pNext = &CountSupport;
    vkGetDescriptorSetLayoutSupport(Device, &LayoutInfo, &Support);
    EXPECT_EQ(Support.supported, VK_TRUE);
    return CountSupport.maxVariableDescriptorCount;
  };

  const uint32_t StorageMax = Limits.maxDescriptorSetStorageBuffers - 3;
  EXPECT_EQ(Query(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0), StorageMax);
  EXPECT_EQ(Query(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1), StorageMax);
  EXPECT_EQ(Query(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, StorageMax), StorageMax);
  // The storage buffers in binding 0 do not consume the sampled-image limit.
  EXPECT_EQ(Query(VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1),
            Limits.maxDescriptorSetSampledImages);

  LayoutInfo.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
  EXPECT_EQ(Query(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1),
            feme::vulkan::MaxUpdateAfterBindDescriptors - 3);
  LayoutInfo.flags = 0;

  const uint32_t InlineMax = Query(VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, 4);
  EXPECT_EQ(InlineMax, InlineProps.maxInlineUniformBlockSize);
  EXPECT_EQ(InlineMax % 4, 0u);
  EXPECT_EQ(Query(VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, 0), InlineMax);
}

// (roadmap L228(j)) Regression test for the descriptor update-after-bind
// data race the async `vkQueueSubmit` model (roadmap L228(h)/(i)) exposed:
// a real application may call `vkUpdateDescriptorSets` on a descriptor set
// from its own thread while a previously submitted command buffer that
// consumes the very same set is still running on its queue's own
// background `QueueExecutor` thread (`Sync.h`) -- exactly the case
// `VK_EXT_descriptor_indexing`'s update-after-bind feature bits (this ICD
// advertises them, see `FeMeVulkanDesign.md`'s Threading Rules gap note)
// legalize. `DescriptorSet::write`'s per-element struct assignment is not
// atomic, so a concurrent `bindingArray` snapshot could observe a *torn*
// element: some fields from one write, some from another. Exercises
// `DescriptorSet::write`/`bindingArray` directly (not the full
// device/queue machinery) to stay fast enough to run in every `check-feme`
// invocation; also passes cleanly under Helgrind/DRD (no ThreadSanitizer
// rebuild of this in-tree LLVM+clang toolchain required) -- see
// `agent_thoughts.md`'s L228(j) entry for how this was verified to
// actually fail without `DescriptorSet::Mutex`.
TEST_F(DescriptorTest, ConcurrentUpdateDescriptorSetsDoesNotRaceWithDispatchRead) {
  VkDescriptorSetLayoutBinding Binding{};
  Binding.binding = 0;
  Binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Binding.descriptorCount = 1;
  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.bindingCount = 1;
  LayoutInfo.pBindings = &Binding;
  VkDescriptorSetLayout LayoutHandle;
  ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr,
                                       &LayoutHandle),
           VK_SUCCESS);

  VkDescriptorPoolSize PoolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 1;
  PoolInfo.poolSizeCount = 1;
  PoolInfo.pPoolSizes = &PoolSize;
  VkDescriptorPool Pool;
  ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &Pool),
           VK_SUCCESS);

  VkDescriptorSetAllocateInfo AllocInfo{};
  AllocInfo.descriptorPool = Pool;
  AllocInfo.descriptorSetCount = 1;
  AllocInfo.pSetLayouts = &LayoutHandle;
  VkDescriptorSet Set;
  ASSERT_EQ(vkAllocateDescriptorSets(Device, &AllocInfo, &Set), VK_SUCCESS);

  // Two fully-defined "canonical" states -- if a read ever observes a
  // field from one mixed with a field from the other, that element was
  // torn, proving the two threads raced without the lock.
  VkBuffer BufA = createStorageBuffer(64);
  VkBuffer BufB = createStorageBuffer(128);
  auto *A = fromHandle<Buffer>(BufA);
  auto *B = fromHandle<Buffer>(BufB);

  VkDescriptorBufferInfo InfoA{BufA, /*offset=*/16, /*range=*/48};
  VkDescriptorBufferInfo InfoB{BufB, /*offset=*/32, /*range=*/96};
  VkWriteDescriptorSet WriteA{};
  WriteA.dstSet = Set;
  WriteA.dstBinding = 0;
  WriteA.descriptorCount = 1;
  WriteA.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  WriteA.pBufferInfo = &InfoA;
  VkWriteDescriptorSet WriteB = WriteA;
  WriteB.pBufferInfo = &InfoB;

  // Seed the set with one write on this (the test's own) thread before
  // starting the Reader below -- otherwise the Reader's very first
  // iteration could legitimately observe the constructor's initial
  // never-written state (`Buf == nullptr`), which matches neither
  // `MatchesA` nor `MatchesB` and would misreport a real race that has
  // not actually started yet as a torn read.
  vkUpdateDescriptorSets(Device, 1, &WriteA, 0, nullptr);

  constexpr int Iterations = 20000;
  std::atomic<bool> TornReadObserved{false};
  std::thread Writer([&] {
    for (int I = 0; I != Iterations; ++I)
      vkUpdateDescriptorSets(Device, 1, (I & 1) ? &WriteB : &WriteA, 0,
                             nullptr);
  });
  std::thread Reader([&] {
    auto *S = fromHandle<DescriptorSet>(Set);
    for (int I = 0; I != Iterations; ++I) {
      std::vector<DescriptorBufferBinding> Snapshot = S->bindingArray(0);
      ASSERT_EQ(Snapshot.size(), 1u);
      const DescriptorBufferBinding &Elt = Snapshot[0];
      bool MatchesA =
          Elt.Buf == A && Elt.Offset == 16 && Elt.Range == 48;
      bool MatchesB =
          Elt.Buf == B && Elt.Offset == 32 && Elt.Range == 96;
      if (!MatchesA && !MatchesB)
        TornReadObserved = true;
    }
  });
  Writer.join();
  Reader.join();

  EXPECT_FALSE(TornReadObserved)
      << "observed a torn DescriptorBufferBinding read: a concurrent "
        "vkUpdateDescriptorSets interleaved with bindingArray -- "
        "DescriptorSet::Mutex should make every read/write atomic";

  vkDestroyDescriptorPool(Device, Pool, nullptr);
  vkDestroyDescriptorSetLayout(Device, LayoutHandle, nullptr);
}

/// The `after_bind_and_loop.*_lifetime` variants of
/// `dEQP-VK.descriptor_indexing` destroy the resources behind descriptors a
/// shader will not dynamically use after recording but before submission
/// (legal under `descriptorBindingPartiallyBound`/update-after-bind). Every
/// descriptor snapshot must then report such an element as never written,
/// rather than hand back a dangling pointer the submission would retain and
/// dereference -- including a still-live view whose underlying buffer or
/// image was destroyed. Live neighbors in the same array are unaffected.
TEST_F(DescriptorTest, SnapshotReportsDestroyedReferentsAsUnwritten) {
  VkDescriptorSetLayoutBinding Bindings[4]{};
  Bindings[0] = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2, VK_SHADER_STAGE_ALL,
                 nullptr};
  Bindings[1] = {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2,
                 VK_SHADER_STAGE_ALL, nullptr};
  Bindings[2] = {2, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_ALL,
                 nullptr};
  Bindings[3] = {3, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 1,
                 VK_SHADER_STAGE_ALL, nullptr};
  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.bindingCount = 4;
  LayoutInfo.pBindings = Bindings;
  VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);

  VkDescriptorPoolSize PoolSizes[4] = {
      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2},
      {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2},
      {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1},
      {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 1}};
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 1;
  PoolInfo.poolSizeCount = 4;
  PoolInfo.pPoolSizes = PoolSizes;
  VkDescriptorPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &Pool),
            VK_SUCCESS);
  VkDescriptorSetAllocateInfo AllocInfo{};
  AllocInfo.descriptorPool = Pool;
  AllocInfo.descriptorSetCount = 1;
  AllocInfo.pSetLayouts = &Layout;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateDescriptorSets(Device, &AllocInfo, &Set), VK_SUCCESS);

  VkBuffer KeptBuf = createStorageBuffer(64);
  VkBuffer FreedBuf = createStorageBuffer(64);
  VkSamplerCreateInfo SamplerInfo{};
  VkSampler KeptSamp = VK_NULL_HANDLE, FreedSamp = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateSampler(Device, &SamplerInfo, nullptr, &KeptSamp),
            VK_SUCCESS);
  ASSERT_EQ(vkCreateSampler(Device, &SamplerInfo, nullptr, &FreedSamp),
            VK_SUCCESS);
  VkImageView KeptView = createImageView();
  VkImage FreedViewImage = VK_NULL_HANDLE;
  VkImageView FreedView = createImageView(&FreedViewImage);
  VkImage OrphanImage = VK_NULL_HANDLE;
  VkImageView OrphanView = createImageView(&OrphanImage);

  VkBufferCreateInfo TexelBufInfo{};
  TexelBufInfo.size = 64;
  TexelBufInfo.usage = VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT;
  VkBuffer TexelBuf = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBuffer(Device, &TexelBufInfo, nullptr, &TexelBuf),
            VK_SUCCESS);
  VkMemoryAllocateInfo MemInfo{};
  MemInfo.allocationSize = 64;
  VkDeviceMemory TexelMem = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateMemory(Device, &MemInfo, nullptr, &TexelMem), VK_SUCCESS);
  ASSERT_EQ(vkBindBufferMemory(Device, TexelBuf, TexelMem, 0), VK_SUCCESS);
  VkBufferViewCreateInfo TexelViewInfo{};
  TexelViewInfo.buffer = TexelBuf;
  TexelViewInfo.format = VK_FORMAT_R32_UINT;
  TexelViewInfo.range = VK_WHOLE_SIZE;
  VkBufferView OrphanTexelView = VK_NULL_HANDLE;
  ASSERT_EQ(
      vkCreateBufferView(Device, &TexelViewInfo, nullptr, &OrphanTexelView),
      VK_SUCCESS);

  VkDescriptorBufferInfo BufInfos[2] = {{KeptBuf, 0, VK_WHOLE_SIZE},
                                        {FreedBuf, 0, VK_WHOLE_SIZE}};
  VkDescriptorImageInfo CombinedInfos[2] = {
      {KeptSamp, KeptView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
      {FreedSamp, FreedView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
  VkDescriptorImageInfo SampledInfo = {
      VK_NULL_HANDLE, OrphanView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  VkWriteDescriptorSet Writes[4]{};
  for (uint32_t I = 0; I != 4; ++I) {
    Writes[I].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    Writes[I].dstSet = Set;
    Writes[I].dstBinding = I;
    Writes[I].descriptorCount = Bindings[I].descriptorCount;
    Writes[I].descriptorType = Bindings[I].descriptorType;
  }
  Writes[0].pBufferInfo = BufInfos;
  Writes[1].pImageInfo = CombinedInfos;
  Writes[2].pImageInfo = &SampledInfo;
  Writes[3].pTexelBufferView = &OrphanTexelView;
  vkUpdateDescriptorSets(Device, 4, Writes, 0, nullptr);

  auto *S = fromHandle<DescriptorSet>(Set);
  // Sanity: before any destruction, every element reads back as written.
  ASSERT_EQ(S->bindingArray(0)[1].Buf, fromHandle<Buffer>(FreedBuf));
  ASSERT_EQ(S->imageBindingArray(1)[1].View, fromHandle<ImageView>(FreedView));
  ASSERT_EQ(S->imageBindingArray(1)[1].Samp, fromHandle<Sampler>(FreedSamp));
  ASSERT_EQ(S->imageBindingArray(2)[0].View, fromHandle<ImageView>(OrphanView));
  ASSERT_EQ(S->bindingArray(3)[0].View,
            fromHandle<BufferView>(OrphanTexelView));

  vkDestroyBuffer(Device, FreedBuf, nullptr);
  vkDestroySampler(Device, FreedSamp, nullptr);
  vkDestroyImageView(Device, FreedView, nullptr);
  vkDestroyImage(Device, FreedViewImage, nullptr);
  // The views themselves stay alive; only what they view is gone.
  vkDestroyImage(Device, OrphanImage, nullptr);
  vkDestroyBuffer(Device, TexelBuf, nullptr);

  std::vector<DescriptorBufferBinding> Bufs = S->bindingArray(0);
  ASSERT_EQ(Bufs.size(), 2u);
  EXPECT_EQ(Bufs[0].Buf, fromHandle<Buffer>(KeptBuf));
  EXPECT_EQ(Bufs[1].Buf, nullptr);

  std::vector<DescriptorImageBinding> Combined = S->imageBindingArray(1);
  ASSERT_EQ(Combined.size(), 2u);
  EXPECT_EQ(Combined[0].View, fromHandle<ImageView>(KeptView));
  EXPECT_EQ(Combined[0].Samp, fromHandle<Sampler>(KeptSamp));
  EXPECT_EQ(Combined[1].View, nullptr);
  EXPECT_EQ(Combined[1].Samp, nullptr);

  std::vector<DescriptorImageBinding> Sampled = S->imageBindingArray(2);
  ASSERT_EQ(Sampled.size(), 1u);
  EXPECT_EQ(Sampled[0].View, nullptr);

  std::vector<DescriptorBufferBinding> Texel = S->bindingArray(3);
  ASSERT_EQ(Texel.size(), 1u);
  EXPECT_EQ(Texel[0].View, nullptr);

  vkDestroyBufferView(Device, OrphanTexelView, nullptr);
  vkFreeMemory(Device, TexelMem, nullptr);
  vkDestroyImageView(Device, OrphanView, nullptr);
  vkDestroySampler(Device, KeptSamp, nullptr);
  vkDestroyBuffer(Device, KeptBuf, nullptr);
  vkDestroyDescriptorPool(Device, Pool, nullptr);
  vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
}

} // namespace
