//===- WarpThreadPool.h - Command execution worker pool --------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Spreads one command's work (ray launches, compute thread groups, raster
// tiles) across the process's Windows thread pool. The runtime DLL owns no
// threads: idle workers wait in the OS, so unloading the DLL never joins a
// thread under the loader lock, and every task has returned before the pool
// object is destroyed.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TOOLS_FEME_WARP_COMPILER_WARPTHREADPOOL_H
#define FEME_TOOLS_FEME_WARP_COMPILER_WARPTHREADPOOL_H

#include "llvm/ADT/DenseMap.h"
#include "llvm/Support/ThreadPool.h"

#include <condition_variable>
#include <deque>
#include <mutex>
#include <windows.h>

namespace feme::warp {

/// The number of workers one command uses: FEME_WARP_THREADS when set to
/// 1..1024, otherwise every logical processor.
unsigned commandWorkerCount();

class WarpThreadPool final : public llvm::ThreadPoolInterface {
public:
  explicit WarpThreadPool(unsigned Concurrency = commandWorkerCount());
  ~WarpThreadPool() override;
  WarpThreadPool(const WarpThreadPool &) = delete;
  WarpThreadPool &operator=(const WarpThreadPool &) = delete;

  /// Whether the OS work object exists; without it tasks run inline.
  bool valid() const { return Work != nullptr; }
  void wait() override;
  void wait(llvm::ThreadPoolTaskGroup &Group) override;
  unsigned getMaxConcurrency() const override { return Concurrency; }

private:
  void asyncEnqueue(llvm::unique_function<void()> Task,
                    llvm::ThreadPoolTaskGroup *Group) override;
  static void CALLBACK run(PTP_CALLBACK_INSTANCE, void *Context, PTP_WORK);
  void finish(llvm::ThreadPoolTaskGroup *Group);

  unsigned Concurrency;
  PTP_WORK Work = nullptr;
  std::mutex Mutex;
  std::condition_variable Done;
  std::deque<
      std::pair<llvm::unique_function<void()>, llvm::ThreadPoolTaskGroup *>>
      Tasks;
  unsigned Outstanding = 0;
  llvm::DenseMap<llvm::ThreadPoolTaskGroup *, unsigned> GroupOutstanding;
};

} // namespace feme::warp

#endif // FEME_TOOLS_FEME_WARP_COMPILER_WARPTHREADPOOL_H
