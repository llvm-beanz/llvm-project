//===- DeferredOperation.cpp - VK_KHR_deferred_host_operations ------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "DeferredOperation.h"
#include "EntryPoints.h"
#include "Icd.h"

using namespace feme::vulkan;

bool DeferredOperation::defer(std::function<VkResult()> NewWork) {
  std::lock_guard<std::mutex> Lock(Mutex);
  if (Current == State::Pending || Current == State::Running)
    return false;
  Work = std::move(NewWork);
  Result = VK_NOT_READY;
  Current = State::Pending;
  return true;
}

VkResult DeferredOperation::join() {
  std::function<VkResult()> Taken;
  {
    std::lock_guard<std::mutex> Lock(Mutex);
    switch (Current) {
    case State::Empty:
    case State::Complete:
      return VK_SUCCESS;
    case State::Running:
      return VK_THREAD_DONE_KHR;
    case State::Pending:
      break;
    }
    Taken = std::move(Work);
    Work = nullptr;
    Current = State::Running;
  }
  VkResult R = Taken();
  {
    std::lock_guard<std::mutex> Lock(Mutex);
    Result = R;
    Current = State::Complete;
  }
  CV.notify_all();
  return VK_SUCCESS;
}

VkResult DeferredOperation::result() const {
  std::lock_guard<std::mutex> Lock(Mutex);
  switch (Current) {
  case State::Empty:
    return VK_SUCCESS;
  case State::Pending:
  case State::Running:
    return VK_NOT_READY;
  case State::Complete:
    return Result;
  }
  return VK_SUCCESS;
}

uint32_t DeferredOperation::maxConcurrency() const {
  std::lock_guard<std::mutex> Lock(Mutex);
  return Current == State::Pending ? 1 : 0;
}

void DeferredOperation::waitIdle() {
  std::unique_lock<std::mutex> Lock(Mutex);
  CV.wait(Lock, [&] { return Current != State::Running; });
}

DeferredOperation::State DeferredOperation::state() const {
  std::lock_guard<std::mutex> Lock(Mutex);
  return Current;
}

namespace feme::vulkan {

VKAPI_ATTR VkResult VKAPI_CALL
vkCreateDeferredOperationKHR(VkDevice, const VkAllocationCallbacks *pAllocator,
                             VkDeferredOperationKHR *pDeferredOperation) {
  Allocator Alloc(pAllocator);
  auto *Op = Alloc.create<DeferredOperation>(VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
  if (!Op)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  *pDeferredOperation = toHandle<VkDeferredOperationKHR>(Op);
  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
vkDestroyDeferredOperationKHR(VkDevice, VkDeferredOperationKHR operation,
                              const VkAllocationCallbacks *pAllocator) {
  if (!operation)
    return;
  auto *Op = fromHandle<DeferredOperation>(operation);
  // The application must only destroy a completed operation; never free
  // one a joined thread is still running, even if it does not.
  Op->waitIdle();
  Allocator(pAllocator).destroy(Op);
}

VKAPI_ATTR uint32_t VKAPI_CALL vkGetDeferredOperationMaxConcurrencyKHR(
    VkDevice, VkDeferredOperationKHR operation) {
  return fromHandle<DeferredOperation>(operation)->maxConcurrency();
}

VKAPI_ATTR VkResult VKAPI_CALL
vkGetDeferredOperationResultKHR(VkDevice, VkDeferredOperationKHR operation) {
  return fromHandle<DeferredOperation>(operation)->result();
}

VKAPI_ATTR VkResult VKAPI_CALL
vkDeferredOperationJoinKHR(VkDevice, VkDeferredOperationKHR operation) {
  return fromHandle<DeferredOperation>(operation)->join();
}

} // namespace feme::vulkan
