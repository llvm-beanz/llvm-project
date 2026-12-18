//===- DeferredOperation.h - VK_KHR_deferred_host_operations ----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// `VkDeferredOperationKHR` (roadmap J3). A deferrable host command validates
// its arguments, captures its work as a closure, hands it to `defer`, and
// returns `VK_OPERATION_DEFERRED_KHR`. The work is not split: the first
// thread that joins runs the whole closure and gets `VK_SUCCESS` once it
// finishes; any thread joining while it runs gets `VK_THREAD_DONE_KHR`
// (nothing is left to hand out). `VK_THREAD_IDLE_KHR` is never returned,
// since a joined thread never has to wait for work that might still appear.
// `vkGetDeferredOperationMaxConcurrencyKHR` is therefore 1 until a thread
// has joined and 0 afterwards.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_LIB_VULKAN_DEFERREDOPERATION_H
#define FEME_LIB_VULKAN_DEFERREDOPERATION_H

#include <vulkan/vulkan_core.h>

#include <condition_variable>
#include <functional>
#include <mutex>

namespace feme::vulkan {

class DeferredOperation {
public:
  enum class State { Empty, Pending, Running, Complete };

  /// Assigns \p Work. Returns false if work is already assigned and not yet
  /// complete (an operation may only be reused once it has completed).
  bool defer(std::function<VkResult()> Work);
  /// `vkDeferredOperationJoinKHR`.
  VkResult join();
  /// `vkGetDeferredOperationResultKHR`.
  VkResult result() const;
  /// `vkGetDeferredOperationMaxConcurrencyKHR`.
  uint32_t maxConcurrency() const;
  /// Blocks until no thread is running the work (used before destruction).
  void waitIdle();
  State state() const;

private:
  mutable std::mutex Mutex;
  std::condition_variable CV;
  State Current = State::Empty;
  std::function<VkResult()> Work;
  VkResult Result = VK_SUCCESS;
};

} // namespace feme::vulkan

#endif // FEME_LIB_VULKAN_DEFERREDOPERATION_H
