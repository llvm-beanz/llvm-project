//===- Buffer.cpp - VkBuffer implementations ----------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Buffer.h"
#include "Icd.h"
#include "Objects.h"

using namespace feme::vulkan;

namespace {

/// Returns whether \p CreateInfo describes a `VkBuffer` this ICD can
/// create, per "Initial Non-Goals" (no sparse binding) -- shared by
/// `vkCreateBuffer` and, roadmap E4's `VK_KHR_maintenance4`
/// `vkGetDeviceBufferMemoryRequirements`, which must reject the same
/// unsupported shapes before computing anything from a `VkBufferCreateInfo`
/// alone, with no live `VkBuffer` to fall back on.
bool isValidBufferCreateInfo(const VkBufferCreateInfo &CreateInfo) {
  if (CreateInfo.flags != 0)
    return false;
  if (CreateInfo.size == 0)
    return false;
  return true;
}

/// Fills \p Reqs for a buffer of \p Size, per "Memory and Buffers":
/// alignment tracks the real range-check granularity this ICD enforces, and
/// every allocation is eligible (only memory type 0 exists). Shared by the
/// live `vkGetBufferMemoryRequirements(2)` entrypoints (an already-created
/// `VkBuffer`'s own size) and roadmap E4's info-only
/// `vkGetDeviceBufferMemoryRequirements` (a `VkBufferCreateInfo`'s `size`
/// field, with no `VkBuffer` ever created).
void computeBufferMemoryRequirements(VkDeviceSize Size,
                                     const PhysicalDeviceInfo &Info,
                                     VkMemoryRequirements &Reqs) {
  Reqs.size = Size;
  Reqs.alignment = Info.Properties.limits.minStorageBufferOffsetAlignment;
  Reqs.memoryTypeBits = 0x1;
}

} // namespace

namespace feme::vulkan {

VKAPI_ATTR VkResult VKAPI_CALL
vkCreateBuffer(VkDevice device, const VkBufferCreateInfo *pCreateInfo,
               const VkAllocationCallbacks *pAllocator, VkBuffer *pBuffer) {
  (void)device;
  if (!isValidBufferCreateInfo(*pCreateInfo))
    return VK_ERROR_INITIALIZATION_FAILED;

  // `VK_KHR_maintenance5`: a chained `VkBufferUsageFlags2CreateInfoKHR`
  // replaces `usage`. Every bit this ICD acts on is in the low 32 bits.
  VkBufferUsageFlags Usage = pCreateInfo->usage;
  for (const auto *Base =
           static_cast<const VkBaseInStructure *>(pCreateInfo->pNext);
       Base; Base = Base->pNext)
    if (Base->sType == VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO_KHR)
      Usage = static_cast<VkBufferUsageFlags>(
          reinterpret_cast<const VkBufferUsageFlags2CreateInfoKHR *>(Base)
              ->usage);

  Allocator Alloc(pAllocator);
  Buffer *Obj = Alloc.create<Buffer>(VK_SYSTEM_ALLOCATION_SCOPE_OBJECT,
                                     pCreateInfo->size, Usage);
  if (!Obj)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  *pBuffer = toHandle<VkBuffer>(Obj);
  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vkDestroyBuffer(
    VkDevice device, VkBuffer buffer, const VkAllocationCallbacks *pAllocator) {
  if (!buffer)
    return;
  Buffer *Buf = fromHandle<Buffer>(buffer);
  // The buffer's addresses stop resolving now, even if its storage outlives
  // this call for pending executions.
  fromHandle<Device>(device)->getAddressRegistry().unregisterBuffer(Buf);
  // (Roadmap L410) See `vkDestroyPipeline`'s identical comment
  // (`Pipeline.cpp`, `L409`) -- defers freeing `Buf` until every
  // `QueueExecutor` task that ever referenced it (as an indirect-draw
  // buffer, a copy source/destination, a bound vertex buffer, ...) has
  // finished running.
  if (!Buf->requestDestroy(pAllocator))
    return;
  Allocator(pAllocator).destroy(Buf);
}

VKAPI_ATTR void VKAPI_CALL
vkGetBufferMemoryRequirements(VkDevice device, VkBuffer buffer,
                              VkMemoryRequirements *pMemoryRequirements) {
  const PhysicalDeviceInfo &Info =
      fromHandle<Device>(device)->getPhysicalDevice().getInfo();
  computeBufferMemoryRequirements(fromHandle<Buffer>(buffer)->size(), Info,
                                  *pMemoryRequirements);
}

VKAPI_ATTR void VKAPI_CALL vkGetBufferMemoryRequirements2(
    VkDevice device, const VkBufferMemoryRequirementsInfo2 *pInfo,
    VkMemoryRequirements2 *pMemoryRequirements) {
  const PhysicalDeviceInfo &Info =
      fromHandle<Device>(device)->getPhysicalDevice().getInfo();
  computeBufferMemoryRequirements(fromHandle<Buffer>(pInfo->buffer)->size(),
                                  Info,
                                  pMemoryRequirements->memoryRequirements);
  fillMemoryRequirements2PNextChain(pMemoryRequirements->pNext);
}

/// (roadmap E4) `VK_KHR_maintenance4`: computes a `VkBuffer`'s memory
/// requirements from its `VkBufferCreateInfo` alone, without ever creating
/// the buffer -- shares `computeBufferMemoryRequirements` with the live
/// `vkGetBufferMemoryRequirements(2)` entrypoints above, the same way
/// `vkCreateBuffer` shares `isValidBufferCreateInfo`'s validation with this
/// entrypoint. Per the Vulkan specification, \p pInfo->pCreateInfo need not
/// describe a buffer this ICD could actually create for the result to be
/// meaningful, but this ICD's own requirements depend only on `size`
/// (`minStorageBufferOffsetAlignment`/memory-type-bits are constant), so no
/// further validation is needed here.
VKAPI_ATTR void VKAPI_CALL vkGetDeviceBufferMemoryRequirements(
    VkDevice device, const VkDeviceBufferMemoryRequirements *pInfo,
    VkMemoryRequirements2 *pMemoryRequirements) {
  const PhysicalDeviceInfo &Info =
      fromHandle<Device>(device)->getPhysicalDevice().getInfo();
  computeBufferMemoryRequirements(pInfo->pCreateInfo->size, Info,
                                  pMemoryRequirements->memoryRequirements);
  fillMemoryRequirements2PNextChain(pMemoryRequirements->pNext);
}

VKAPI_ATTR VkResult VKAPI_CALL vkBindBufferMemory(VkDevice device,
                                                  VkBuffer buffer,
                                                  VkDeviceMemory memory,
                                                  VkDeviceSize memoryOffset) {
  Buffer *Buf = fromHandle<Buffer>(buffer);
  Buf->bind(fromHandle<DeviceMemory>(memory), memoryOffset);
  fromHandle<Device>(device)->getAddressRegistry().registerBuffer(Buf);
  return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
vkBindBufferMemory2(VkDevice device, uint32_t bindInfoCount,
                    const VkBindBufferMemoryInfo *pBindInfos) {
  for (uint32_t I = 0; I != bindInfoCount; ++I) {
    feme::vulkan::vkBindBufferMemory(device, pBindInfos[I].buffer,
                                     pBindInfos[I].memory,
                                     pBindInfos[I].memoryOffset);
    // (roadmap L355) `VK_KHR_maintenance6`'s `VkBindMemoryStatusKHR` --
    // see `vkBindImageMemory2`'s identical comment (`Image.cpp`) for the
    // full rationale; this ICD's `bindBufferMemory` has no failure path
    // either, so every chained status is unconditionally `VK_SUCCESS`.
    for (const auto *Base =
             static_cast<const VkBaseInStructure *>(pBindInfos[I].pNext);
         Base; Base = Base->pNext) {
      if (Base->sType == VK_STRUCTURE_TYPE_BIND_MEMORY_STATUS_KHR) {
        const auto *Status =
            reinterpret_cast<const VkBindMemoryStatusKHR *>(Base);
        if (Status->pResult)
          *Status->pResult = VK_SUCCESS;
      }
    }
  }
  return VK_SUCCESS;
}

// Roadmap L236(a): `vkGetBufferDeviceAddress`/`vkGetBufferOpaqueCaptureAddress`
// are core since Vulkan 1.2 and must resolve via `vkGetDeviceProcAddr`
// regardless of the `bufferDeviceAddress`/
// `bufferDeviceAddressCaptureReplay` feature bits -- per spec, a conformant
// application must not call either without the corresponding feature
// enabled. Unlike most of this ICD's other feature-gated stubs, this one is
// not an arbitrary placeholder: `Buffer::data()` (see its own comment,
// Buffer.h) is already this backend's one true device address for a bound
// buffer -- a host pointer a shader-side load/store can dereference
// directly, since the "device" here is just host RAM -- so both functions
// return it (identical values, since this ICD has no separate capture/replay
// opaque-ID space). The buffer must already be bound (`vkBindBufferMemory`)
// for either to be well-defined, matching every other `Buffer::data()`
// caller's own precondition.
//
// (Roadmap H46) Deliberately still `data()`, not `dataForRange()`: unlike
// this ICD's other buffer-range accesses (see `CommandBuffer.cpp`'s
// `runCopyBuffer`/`runFillBuffer`/`runUpdateBuffer`), a device address
// escapes to the *application*, which may dereference it at any later
// point after this call returns -- not something a per-access range
// resolution can make safe for a future genuinely sparse buffer. See
// "Memory and Buffers"'s own H46 note in FeMeVulkanDesign.md for why this
// needs a dedicated virtual-address-space design, not a mechanical
// call-site migration, and is explicitly deferred.
//
// (Roadmap L416, phase 3) Prefers `virtualAddressBase()` over `data()`
// whenever the buffer has a `VirtualAddressReservation` -- its base stays
// valid (and faults safely on an unbound sub-range) across any later
// `vkQueueBindSparse` rebind, which `data()`'s single flat pointer cannot
// represent. No live buffer has one today (`reserveVirtualAddressSpace`'s
// own comment, Buffer.h), so this is unreachable via the real API and
// `data()` remains the answer for every buffer that exists now -- see
// "Memory and Buffers" in `FeMeVulkanDesign.md` for the full phased plan.
VKAPI_ATTR VkDeviceAddress VKAPI_CALL
vkGetBufferDeviceAddress(VkDevice, const VkBufferDeviceAddressInfo *pInfo) {
  Buffer *Buf = fromHandle<Buffer>(pInfo->buffer);
  if (Buf->hasVirtualAddressReservation())
    return reinterpret_cast<VkDeviceAddress>(Buf->virtualAddressBase());
  return reinterpret_cast<VkDeviceAddress>(Buf->data());
}

VKAPI_ATTR uint64_t VKAPI_CALL
vkGetBufferOpaqueCaptureAddress(VkDevice device,
                                const VkBufferDeviceAddressInfo *pInfo) {
  return feme::vulkan::vkGetBufferDeviceAddress(device, pInfo);
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreateBufferView(
    VkDevice, const VkBufferViewCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkBufferView *pView) {
  std::optional<feme::cpu::ResourceFormat> Format =
      mapVkFormat(pCreateInfo->format);
  // A `VkBufferView` only ever backs a texel buffer (Vulkan has no other use
  // for one), so this is always the texel-buffer format check, not merely
  // "is this format known at all" -- see `isTexelBufferFormatSupported`'s
  // comment and Descriptor.h's file comment for why the two differ.
  if (!Format || !isTexelBufferFormatSupported(*Format))
    return VK_ERROR_FORMAT_NOT_SUPPORTED;

  auto *Buf = fromHandle<Buffer>(pCreateInfo->buffer);
  if (!Buf->isBound())
    return VK_ERROR_INITIALIZATION_FAILED;
  VkDeviceSize Range = pCreateInfo->range == VK_WHOLE_SIZE
                           ? Buf->size() - pCreateInfo->offset
                           : pCreateInfo->range;
  if (pCreateInfo->offset > Buf->size() ||
      Range > Buf->size() - pCreateInfo->offset)
    return VK_ERROR_INITIALIZATION_FAILED;

  Allocator Alloc(pAllocator);
  vulkan::BufferView *Obj =
      Alloc.create<vulkan::BufferView>(VK_SYSTEM_ALLOCATION_SCOPE_OBJECT, Buf,
                                       *Format, pCreateInfo->offset, Range);
  if (!Obj)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  *pView = toHandle<VkBufferView>(Obj);
  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
vkDestroyBufferView(VkDevice, VkBufferView bufferView,
                    const VkAllocationCallbacks *pAllocator) {
  if (!bufferView)
    return;
  // (roadmap L410) Defer the actual free if a `QueueExecutor` task still
  // holds this view retained (reached through a `DescriptorSet`'s own
  // retain sweep, `Sync.cpp`'s `collectDescriptorSetRefs`) -- mirrors
  // `vkDestroyBuffer`/`vkDestroyImageView`'s own now-fixed pattern.
  auto *View = fromHandle<vulkan::BufferView>(bufferView);
  if (!View->requestDestroy(pAllocator))
    return;
  Allocator Alloc(pAllocator);
  Alloc.destroy(View);
}

} // namespace feme::vulkan
