//===- Sync.h - VkFence/VkSemaphore and queue submission -----------*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The `VkFence` and `VkSemaphore` (V3: binary and timeline) objects,
// `vkQueueSubmit`, and (roadmap L228(h)/(i)) the per-`VkQueue`
// `QueueExecutor` that runs it (see "Queues, Scheduling, and
// Synchronization" in feme/docs/FeMeVulkanDesign.md).
//
// (Roadmap L228(h)/(i)) `vkQueueSubmit`/`vkQueueSubmit2` enqueue each
// submission onto their `VkQueue`'s own dedicated `QueueExecutor` worker
// thread and return immediately, the "dedicated executor thread per
// queue" option "Queues, Scheduling, and Synchronization" has always
// preferred over the (now retired) alternative of executing every
// submission synchronously on the calling thread. That alternative could
// never support the ordinary, spec-legal Vulkan idiom of submitting a
// whole dependent chain of work up front and releasing it with one later
// host semaphore/fence signal
// (`dEQP-VK.synchronization*.timeline_semaphore.{one_to_n,
// wait_before_signal}`, roadmap L228(h)/(i)): a synchronous
// `vkQueueSubmit` that blocks the calling thread on an unmet wait before
// returning can never let that same thread reach the later call that
// would satisfy it.
//
// Because two different queues' own `QueueExecutor`s are now genuinely
// independent `std::thread`s, every synchronization primitive they touch
// needs real cross-thread protection, not just the timeline semaphore
// (roadmap L228(a)) that needed it first: `Fence`, and a *binary*
// `Semaphore`'s side of the class, each keep their state behind a mutex
// and condition variable and offer a genuinely blocking wait, exactly the
// design this file's own comment used to say only a timeline semaphore
// needed ("Queues, Scheduling, and Synchronization" has been corrected to
// match). A single-queue submission chain observes no behavioral change
// at all: one `QueueExecutor` thread draining its own FIFO task queue in
// order reproduces the old synchronous ordering exactly, just off the
// calling thread.
//
// Explicit finite Vulkan waits retain their caller deadlines. Unbounded
// host waits and internal queue waits use a no-forward-progress watchdog:
// completed commands/workgroups extend the relevant inactivity deadline,
// while polls and unrelated queues do not. An optional hard execution
// limit is independent of that progress. Cooperative compute guards can
// cancel stalled shaders before publishing device loss; a host timeout
// alone does not stop native execution.
//
// Device loss is latched once (`Device::isLost`/`markLost`, `Objects.h`):
// any `QueueExecutor` task that fails (an unmet wait past its own safety
// net, or a command-buffer execution failure) marks its device lost
// rather than trying to report the failure back through the
// already-returned `vkQueueSubmit` call that enqueued it; every
// synchronization entry point that can legally return
// `VK_ERROR_DEVICE_LOST` checks that flag first.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_LIB_VULKAN_SYNC_H
#define FEME_LIB_VULKAN_SYNC_H

#include "ExecutionLifetime.h"
#include "feme/Execution/TaskExecutor.h"

#include <vulkan/vulkan_core.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace feme::vulkan {

/// (Roadmap L228(h)/(i)) The default value of `getSafetyNetTimeoutNs()`
/// below -- see that function for why it is a default rather than a
/// hardcoded bound.
constexpr uint64_t DefaultSafetyNetTimeoutNs = 5'000'000'000ULL;

/// Inactivity budget, defaulting to five seconds. The positive millisecond
/// override `FEME_VULKAN_SAFETY_NET_TIMEOUT_MS` is cached on first use.
/// Workgroup/command completion may extend total runtime indefinitely;
/// a single long-running workgroup can still need a larger inactivity budget.
uint64_t getSafetyNetTimeoutNs();

/// Optional total execution limit; zero disables it. Unlike the stall budget,
/// workgroup completion never extends this limit.
uint64_t parseExecutionTimeoutMsEnv(const char *Env);
uint64_t getExecutionTimeoutNs();

/// Worker count for each device's compute pool, which runs compute
/// workgroups, ray batches and draw tiles. `FEME_VULKAN_THREADS` (1..1024)
/// overrides it; unset or malformed values return zero, meaning every
/// hardware thread.
unsigned parseComputeThreadsEnv(const char *Env);
unsigned getComputeWorkerCount();

/// Submission progress includes its queue's FIFO prerequisites. Only completed
/// units of work record progress, never execution-guard polls.
class ExecutionProgress {
public:
  explicit ExecutionProgress(std::shared_ptr<ExecutionProgress> Parent = {})
      : Parent(std::move(Parent)) {}

  static uint64_t nowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
  }

  void record(uint64_t NowNs = nowNs()) {
    uint64_t Previous = LastProgressNs.load(std::memory_order_relaxed);
    while (Previous < NowNs &&
           !LastProgressNs.compare_exchange_weak(Previous, NowNs,
                                                 std::memory_order_relaxed)) {
    }
    if (Parent)
      Parent->record(NowNs);
  }

  uint64_t lastProgressNs() const {
    uint64_t Last = LastProgressNs.load(std::memory_order_relaxed);
    return Parent ? std::max(Last, Parent->lastProgressNs()) : Last;
  }

private:
  std::atomic<uint64_t> LastProgressNs{0};
  std::shared_ptr<ExecutionProgress> Parent;
};

/// Finite caller deadlines are never extended or shortened by the watchdog.
/// Unbounded/internal waits instead expire after inactivity or an optional
/// hard execution limit. Timestamps avoid overflowing absolute deadlines.
class ProgressWatchdog {
public:
  explicit ProgressWatchdog(
      uint64_t CallerTimeoutNs = UINT64_MAX,
      uint64_t StallTimeoutNs = getSafetyNetTimeoutNs(),
      uint64_t ExecutionTimeoutNs = getExecutionTimeoutNs(),
      uint64_t StartNs = ExecutionProgress::nowNs())
      : CallerTimeoutNs(CallerTimeoutNs), StallTimeoutNs(StallTimeoutNs),
        ExecutionTimeoutNs(ExecutionTimeoutNs), StartNs(StartNs) {}

  uint64_t remaining(uint64_t LastProgressNs,
                     uint64_t NowNs = ExecutionProgress::nowNs()) const {
    uint64_t Elapsed = NowNs > StartNs ? NowNs - StartNs : 0;
    if (CallerTimeoutNs != UINT64_MAX)
      return subtract(CallerTimeoutNs, Elapsed);
    uint64_t Last = std::max(StartNs, LastProgressNs);
    uint64_t Idle = NowNs > Last ? NowNs - Last : 0;
    uint64_t Remaining = subtract(StallTimeoutNs, Idle);
    if (ExecutionTimeoutNs)
      Remaining = std::min(Remaining, subtract(ExecutionTimeoutNs, Elapsed));
    return Remaining;
  }

private:
  static uint64_t subtract(uint64_t Budget, uint64_t Elapsed) {
    return Elapsed < Budget ? Budget - Elapsed : 0;
  }

  uint64_t CallerTimeoutNs;
  uint64_t StallTimeoutNs;
  uint64_t ExecutionTimeoutNs;
  uint64_t StartNs;
};

/// The pure parsing logic `getSafetyNetTimeoutNs()` applies to
/// `FEME_VULKAN_SAFETY_NET_TIMEOUT_MS`'s value, factored out so
/// `SyncTest.cpp` can exercise every input case directly (unset, empty,
/// non-numeric, zero/negative, and a valid override) without needing a
/// real environment variable or fighting `getSafetyNetTimeoutNs()`'s own
/// process-lifetime cache. \p Env is `nullptr` for "unset". Returns
/// `DefaultSafetyNetTimeoutNs` for any input that isn't a positive
/// integer.
uint64_t parseSafetyNetTimeoutMsEnv(const char *Env);

/// (Roadmap L228(h)/(i)) The inactivity budget `QueueExecutor::waitIdle` (and
/// thus `vkQueueWaitIdle`/`vkDeviceWaitIdle`) uses instead of
/// `getSafetyNetTimeoutNs()` directly -- see that method's own comment
/// for why it must be a generous multiple of a single blocking wait's
/// own bound, not the same value.
inline uint64_t getQueueIdleSafetyNetTimeoutNs() {
  return 4 * std::min(getSafetyNetTimeoutNs(), UINT64_MAX / 4);
}

/// (Roadmap L234) The longest `vkWaitForFences`'s `waitAll == VK_TRUE`
/// path ever blocks on one fence's own `Fence::wait` before re-checking
/// `Device::isLost()` -- device loss can be latched by a *different*
/// queue's `QueueExecutor` worker thread at any point during that wait
/// (e.g. its own submission task's `consumeWaits` giving up after its own
/// `getSafetyNetTimeoutNs()`), and checking only once, before the wait starts,
/// let that race delay `VK_ERROR_DEVICE_LOST` behind a full, separate
/// `getSafetyNetTimeoutNs()`-long `VK_TIMEOUT` instead.
constexpr uint64_t DeviceLostPollSliceNs = 50'000'000ULL;

/// A `VkFence`: host synchronization state. Signaled by a `QueueExecutor`
/// task running on a `VkQueue`'s own worker thread, observed by
/// `vkGetFenceStatus`/`vkWaitForFences`/`vkQueueWaitIdle`/
/// `vkDeviceWaitIdle` on the calling host thread -- genuinely
/// cross-thread since roadmap L228(h)/(i), so kept behind a mutex and
/// condition variable like `Semaphore` below.
class Fence {
public:
  explicit Fence(bool Signaled) : Signaled(Signaled) {}

  bool isSignaled() const {
    std::lock_guard<std::mutex> Lock(Mutex);
    return Signaled;
  }
  void signal() {
    // `notify_all` is deliberately called *while still holding* `Mutex`,
    // not after releasing it (the usual "notify outside the lock"
    // performance idiom): a waiter blocked in `wait` below can observe
    // `Signaled` become true and return as soon as it can re-acquire
    // `Mutex`, and the host thread that owns it is then free to
    // immediately destroy this `Fence` (`vkDestroyFence`). If `notify_all`
    // ran after releasing the lock, that destruction -- which tears down
    // `CV` itself -- could race with this thread's own still-in-flight
    // `notify_all` call on the same `CV` (caught by ThreadSanitizer: a
    // `pthread_cond_destroy`/`pthread_cond_broadcast` data race). Calling
    // it inside the critical section instead means the waiter cannot
    // re-acquire `Mutex` and return until this call has already
    // completed, so no destruction can observe `CV` while this thread is
    // still using it.
    std::lock_guard<std::mutex> Lock(Mutex);
    Signaled = true;
    CV.notify_all();
  }
  void reset() {
    std::lock_guard<std::mutex> Lock(Mutex);
    Signaled = false;
    Progress.reset();
  }

  /// Blocks for a caller-selected poll slice, returning whether the fence
  /// signaled. The Vulkan wait entry point owns deadline/watchdog policy.
  bool wait(uint64_t TimeoutNs) const {
    std::unique_lock<std::mutex> Lock(Mutex);
    return CV.wait_for(Lock, std::chrono::nanoseconds(TimeoutNs),
                       [this] { return Signaled; });
  }

  /// (Roadmap L398) Called by `vkQueueSubmit`/`vkQueueSubmit2` on the
  /// calling host thread, before enqueuing this fence's own
  /// `makeFenceSignalTask` closure onto its `QueueExecutor` -- see
  /// `requestDestroy` below for why this object must know how many such
  /// tasks are still outstanding.
  void retainForPendingSignal(
      std::shared_ptr<ExecutionProgress> PendingProgress = {}) {
    std::lock_guard<std::mutex> Lock(Mutex);
    ++PendingSignalTasks;
    Progress = std::move(PendingProgress);
  }

  uint64_t lastProgressNs() const {
    std::lock_guard<std::mutex> Lock(Mutex);
    return Progress ? Progress->lastProgressNs() : 0;
  }

  /// Called by a `makeFenceSignalTask` closure once it finishes running
  /// (whether it actually called `signal()` or skipped it because the
  /// device was already lost). If a `vkDestroyFence` call already asked
  /// to destroy this object while this was the last outstanding task
  /// (`requestDestroy` below returned false), returns true and sets \p
  /// OutCallbacks to the `VkAllocationCallbacks*` that call was given --
  /// the caller must then free this object with an `Allocator` built from
  /// that pointer. Otherwise returns false and leaves \p OutCallbacks
  /// untouched.
  bool releasePendingSignalAndTakeDeferredDestroy(
      const VkAllocationCallbacks *&OutCallbacks) {
    std::lock_guard<std::mutex> Lock(Mutex);
    --PendingSignalTasks;
    if (PendingSignalTasks != 0 || !DestroyRequested)
      return false;
    OutCallbacks = PendingDestroyCallbacks;
    return true;
  }

  /// `vkDestroyFence`: returns true if the caller may free this object
  /// immediately (the ordinary case: every `QueueExecutor` fence-signal
  /// task `vkQueueSubmit`/`vkQueueSubmit2` ever enqueued for this fence
  /// has already run). Returns false if at least one such task has not
  /// run yet -- in that case this object defers its own destruction
  /// (remembering \p Callbacks) until that task finishes
  /// (`releasePendingSignalAndTakeDeferredDestroy` above), instead of
  /// letting the caller free memory a `QueueExecutor` worker thread might
  /// still dereference.
  ///
  /// The Vulkan spec lets an application destroy a fence as soon as
  /// `vkWaitForFences`/`vkGetFenceStatus` observes it signaled, and this
  /// class's own `wait`/`isSignaled` cannot return true before `signal()`
  /// has itself already fully run (see that method's own comment) -- so
  /// under ordinary spec-valid use this path is never actually taken.
  /// It exists for the same reason the whole file's safety-net timeouts
  /// do (see the file comment): a host machine heavily oversubscribed by
  /// many concurrent CTS workers can make `QueueExecutor::waitIdle`'s own
  /// generous bound (`vkQueueWaitIdle`/`vkDeviceWaitIdle`) lapse from pure
  /// scheduling contention, not a real hang, and an application that (not
  /// unreasonably) treats that as "safe to tear down now" must not be
  /// able to trigger a use-after-free merely for having done so (roadmap
  /// L398: this is exactly the backtrace a stuck CTS worker's `gdb`
  /// inspection found -- a `QueueExecutor` worker thread stuck forever in
  /// `pthread_mutex_lock` inside `Fence::signal()`, because the `Fence`
  /// it was signaling had already been freed out from under it).
  bool requestDestroy(const VkAllocationCallbacks *Callbacks) {
    std::lock_guard<std::mutex> Lock(Mutex);
    if (PendingSignalTasks == 0)
      return true;
    DestroyRequested = true;
    PendingDestroyCallbacks = Callbacks;
    return false;
  }

private:
  bool Signaled;
  std::shared_ptr<ExecutionProgress> Progress;
  int PendingSignalTasks = 0;
  bool DestroyRequested = false;
  const VkAllocationCallbacks *PendingDestroyCallbacks = nullptr;
  mutable std::mutex Mutex;
  mutable std::condition_variable CV;
};

/// A `VkEvent`: device-set/reset state participating in command execution
/// (V3, per "Queues, Scheduling, and Synchronization": "An event stores
/// device-set/reset state and participates in command execution"),
/// settable from either the host (`vkSetEvent`/`vkResetEvent`) or a command
/// buffer (`vkCmdSetEvent`/`vkCmdResetEvent`). Unlike a fence or semaphore,
/// nothing consumes an event's state on a successful wait -- it stays
/// signaled until something explicitly resets it.
///
/// (Roadmap L358) `set`/`reset` can run on the host thread
/// (`vkSetEvent`/`vkResetEvent`, `Sync.cpp`) *or* on a `VkQueue`'s own
/// `QueueExecutor` worker thread (a recorded `vkCmdSetEvent`/
/// `vkCmdResetEvent`, `CommandBuffer.cpp`), while `isSignaled` can be read
/// from either side too (`vkGetEventStatus` on the host, `vkCmdWaitEvents`'s
/// `runWaitEvents` on the worker) -- the same cross-thread shape `Fence`/
/// `Semaphore`/`QueryPool` already guard against. A plain `bool` here was a
/// genuine data race (no `std::atomic`/mutex ever enforced visibility
/// between the two threads), a leftover assumption from this ICD's
/// since-retired fully-synchronous `vkQueueSubmit` (roadmap L228(h)/(i)),
/// where the host and "worker" were the same thread and no race was
/// possible.
///
/// (Roadmap L410) Inherits `PendingExecutionRefCounted`
/// (`ExecutionLifetime.h`): a recorded `vkCmdSetEvent`/`vkCmdResetEvent`/
/// `vkCmdWaitEvents` (and their `synchronization2` equivalents, which all
/// funnel into the same `CommandBuffer::setEvent`/`resetEvent`/
/// `waitEvents` calls) captures an `Event *` the same raw-pointer,
/// no-keep-alive way `Pipeline`/`Buffer`/`DescriptorSet`/etc. were before
/// `L409`/`L410` fixed them, and `vkDestroyEvent` can race a still-
/// executing submission's read of it exactly the same way.
class Event : public PendingExecutionRefCounted {
public:
  explicit Event(bool Signaled = false) : Signaled(Signaled) {}

  bool isSignaled() const { return Signaled.load(std::memory_order_acquire); }
  void set() { Signaled.store(true, std::memory_order_release); }
  void reset() { Signaled.store(false, std::memory_order_release); }

private:
  std::atomic<bool> Signaled;
};

/// A `VkSemaphore`: either binary (unsignaled/signaled, consumed by a
/// wait) or timeline (a monotonically increasing 64-bit counter), per
/// "Queues, Scheduling, and Synchronization". Which kind this is is fixed
/// at creation (`VkSemaphoreTypeCreateInfo::semaphoreType`) and never
/// changes.
class Semaphore {
public:
  Semaphore(bool Timeline, uint64_t InitialValue)
      : Timeline(Timeline), Value(InitialValue) {}

  bool isTimeline() const { return Timeline; }

  void retainSignalProgress(uint64_t Target,
                            std::shared_ptr<ExecutionProgress> Progress) {
    std::lock_guard<std::mutex> Lock(Mutex);
    PendingProgress.erase(std::remove_if(PendingProgress.begin(),
                                         PendingProgress.end(),
                                         [](const auto &Pending) {
                                           return Pending.second.expired();
                                         }),
                          PendingProgress.end());
    PendingProgress.emplace_back(Target, std::move(Progress));
  }

  uint64_t lastProgressNs(uint64_t Target) const {
    std::lock_guard<std::mutex> Lock(Mutex);
    uint64_t Last = ValueProgressNs;
    for (const auto &Pending : PendingProgress)
      if (!Timeline || Pending.first >= Target)
        if (auto Progress = Pending.second.lock())
          Last = std::max(Last, Progress->lastProgressNs());
    return Last;
  }

  /// Binary semaphores only: whether this is currently signaled, without
  /// blocking or consuming the signal (diagnostics/tests only -- a real
  /// wait should call `waitAndConsumeBinary` below, which blocks).
  bool isBinarySignaled() const {
    std::lock_guard<std::mutex> Lock(Mutex);
    return Value != 0;
  }
  /// Binary semaphores only: signals it (`vkQueueSubmit`'s signal
  /// operation, or `vkAcquireNextImageKHR`'s, `Swapchain.cpp`) and wakes
  /// every thread currently blocked in `waitAndConsumeBinary` below.
  void signalBinary() {
    // See `Fence::signal`'s comment: `notify_all` must run inside the
    // critical section, not after releasing `Mutex`, so a waiter that
    // wakes and returns from `waitAndConsumeBinary` below can never let
    // the host thread destroy this `Semaphore` while this call is still
    // using `CV`.
    std::lock_guard<std::mutex> Lock(Mutex);
    Value = 1;
    CV.notify_all();
  }
  /// Binary semaphores only: blocks the calling thread until this
  /// semaphore is signaled or \p TimeoutNs nanoseconds elapse
  /// (`vkQueueSubmit`'s wait operation, or `vkQueuePresentKHR`'s,
  /// `Swapchain.cpp`), then atomically consumes the signal (returns it to
  /// unsignaled). Genuinely blocking since roadmap L228(h)/(i): the
  /// signal may now come from a *different* `VkQueue`'s own dedicated
  /// worker thread running concurrently with the caller, not just
  /// "already true by the time this now-retired synchronous,
  /// single-threaded driver reaches this check" the way it used to be.
  /// Returns whether the signal was actually observed (false only on a
  /// genuine timeout).
  bool waitAndConsumeBinary(uint64_t TimeoutNs = getSafetyNetTimeoutNs()) {
    std::unique_lock<std::mutex> Lock(Mutex);
    bool Reached = CV.wait_for(Lock, std::chrono::nanoseconds(TimeoutNs),
                               [this] { return Value != 0; });
    if (Reached)
      Value = 0;
    return Reached;
  }

  /// Timeline semaphores only: the current counter value
  /// (`vkGetSemaphoreCounterValue`). Locked (see the file comment: a real
  /// host thread can be concurrently updating `Value` via
  /// `signalTimeline`/`waitTimeline` below).
  uint64_t timelineValue() const {
    std::lock_guard<std::mutex> Lock(Mutex);
    return Value;
  }
  /// Timeline semaphores only: sets the counter to \p NewValue
  /// (`vkSignalSemaphore`/`vkQueueSubmit`'s signal operation) and wakes
  /// every thread currently blocked in `waitTimeline` below. The caller is
  /// responsible for the specification's monotonically-increasing
  /// requirement; this class enforces no ordering of its own.
  void signalTimeline(uint64_t NewValue) {
    // See `Fence::signal`'s comment: `notify_all` must run inside the
    // critical section, not after releasing `Mutex`, so a waiter that
    // wakes and returns from `waitTimeline` below can never let the host
    // thread destroy this `Semaphore` while this call is still using
    // `CV`.
    std::lock_guard<std::mutex> Lock(Mutex);
    if (NewValue > Value)
      ValueProgressNs = ExecutionProgress::nowNs();
    Value = NewValue;
    CV.notify_all();
  }
  /// Timeline semaphores only: blocks the calling thread until this
  /// semaphore's counter reaches or exceeds \p TargetValue (signaled by
  /// this same thread's own already-completed prior work, or by a genuine
  /// concurrent `signalTimeline` call from another real host thread -- see
  /// the file comment's `HostCopyThread` example) or until \p TimeoutNs
  /// nanoseconds elapse, whichever comes first. \p TimeoutNs of
  /// `UINT64_MAX` (matching `vkWaitSemaphores`'s own "wait forever"
  /// sentinel) waits with no time limit at all. Returns whether the
  /// target was actually reached (false only on a genuine timeout).
  bool waitTimeline(uint64_t TargetValue, uint64_t TimeoutNs) const {
    std::unique_lock<std::mutex> Lock(Mutex);
    auto Reached = [&] { return Value >= TargetValue; };
    if (TimeoutNs == UINT64_MAX) {
      CV.wait(Lock, Reached);
      return true;
    }
    return CV.wait_for(Lock, std::chrono::nanoseconds(TimeoutNs), Reached);
  }

private:
  bool Timeline;
  uint64_t Value;
  uint64_t ValueProgressNs = 0;
  std::vector<std::pair<uint64_t, std::weak_ptr<ExecutionProgress>>>
      PendingProgress;
  mutable std::mutex Mutex;
  mutable std::condition_variable CV;
};

/// (Roadmap L228(h)/(i)) A `VkQueue`'s own dedicated executor: a single
/// background `std::thread` that runs every task `vkQueueSubmit`/
/// `vkQueueSubmit2` enqueue for this queue, strictly in the order they
/// were enqueued (a plain FIFO queue processed by exactly one thread
/// reproduces the old synchronous single-thread ordering exactly), while
/// letting the calling (host) thread that enqueued them return
/// immediately -- see the file comment for why that is required, not just
/// an optimization.
///
/// `enqueue`/`waitIdle` are safe to call concurrently from any number of
/// host threads (Vulkan itself requires "host access to `queue` must be
/// externally synchronized" for a single queue, but different queues'
/// `QueueExecutor`s must not interfere with each other, and
/// `waitIdle`/`Device::waitIdle` may legitimately run on a different
/// thread than the one doing the submitting).
///
/// (WARP roadmap WS2(a)) The actual FIFO worker-thread mechanics never
/// depended on any Vulkan type, so they now live in the portable
/// `feme::execution::TaskExecutor` (`feme/include/feme/Execution/
/// TaskExecutor.h`). `QueueExecutor` itself is just a thin wrapper that
/// supplies this queue's own Vulkan-specific idle-wait timeout policy
/// (`getQueueIdleSafetyNetTimeoutNs()`) to it -- a composed member
/// (rather than a type alias), so every existing caller's own
/// no-argument `waitIdle()` call keeps working unchanged. See
/// `TaskExecutor.h`'s own file comment, and the former `QueueExecutor`
/// use-after-free note this class's own comment used to carry: that
/// note now lives on `feme::vulkan::PendingExecutionRefCounted`
/// (`ExecutionLifetime.h`), the layer that actually addresses it.
class QueueExecutor {
public:
  /// Each enqueued task is itself responsible for latching device loss
  /// (`Device::markLost`, `Objects.h`) if it fails -- `QueueExecutor`
  /// itself is device-agnostic, just a FIFO task runner.
  QueueExecutor() = default;

  QueueExecutor(const QueueExecutor &) = delete;
  QueueExecutor &operator=(const QueueExecutor &) = delete;

  /// Enqueues \p Task to run on this queue's own worker thread after
  /// every task already enqueued for this queue, and returns immediately
  /// without waiting for it to run (`vkQueueSubmit`'s new, roadmap
  /// L228(h)/(i) behavior).
  void enqueue(std::function<void()> Task) {
    Impl.enqueue([Task = std::move(Task), Progress = Progress] {
      Task();
      Progress->record();
    });
  }

  const std::shared_ptr<ExecutionProgress> &getProgress() const {
    return Progress;
  }

  /// Waits for queued work to drain, bounded by queue inactivity and the
  /// optional hard limit. The larger stall budget permits device-loss
  /// propagation after an internal wait/guard expires. False does not itself
  /// cancel native execution.
  bool waitIdle() {
    ProgressWatchdog Watchdog(UINT64_MAX, getQueueIdleSafetyNetTimeoutNs());
    while (true) {
      uint64_t Remaining = Watchdog.remaining(Progress->lastProgressNs());
      if (Impl.waitIdle(std::chrono::nanoseconds(
              std::min(Remaining, DeviceLostPollSliceNs))))
        return true;
      if (!Remaining)
        return false;
    }
  }

private:
  std::shared_ptr<ExecutionProgress> Progress =
      std::make_shared<ExecutionProgress>();
  feme::execution::TaskExecutor Impl;
};

} // namespace feme::vulkan

#endif // FEME_LIB_VULKAN_SYNC_H
