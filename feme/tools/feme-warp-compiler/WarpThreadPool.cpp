//===- WarpThreadPool.cpp - Command execution worker pool -----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "WarpThreadPool.h"

#include "llvm/Support/Threading.h"

#include <cstdlib>

using namespace feme::warp;

unsigned feme::warp::commandWorkerCount() {
  static const unsigned Count = [] {
    char Buffer[16] = {};
    DWORD Length =
        GetEnvironmentVariableA("FEME_WARP_THREADS", Buffer, sizeof(Buffer));
    if (Length && Length < sizeof(Buffer)) {
      char *End = nullptr;
      unsigned long Value = std::strtoul(Buffer, &End, 10);
      if (End && !*End && Value >= 1 && Value <= 1024)
        return static_cast<unsigned>(Value);
    }
    return std::max(1u, llvm::hardware_concurrency().compute_thread_count());
  }();
  return Count;
}

WarpThreadPool::WarpThreadPool(unsigned Concurrency)
    : Concurrency(std::max(1u, Concurrency)) {
  if (this->Concurrency > 1)
    Work = CreateThreadpoolWork(run, this, nullptr);
  if (!Work)
    this->Concurrency = 1;
}

WarpThreadPool::~WarpThreadPool() {
  wait();
  if (Work) {
    // Every task has finished; wait for the callbacks themselves to return.
    WaitForThreadpoolWorkCallbacks(Work, FALSE);
    CloseThreadpoolWork(Work);
  }
}

void WarpThreadPool::asyncEnqueue(llvm::unique_function<void()> Task,
                                  llvm::ThreadPoolTaskGroup *Group) {
  if (!Work) {
    Task();
    return;
  }
  {
    std::lock_guard<std::mutex> Lock(Mutex);
    Tasks.emplace_back(std::move(Task), Group);
    ++Outstanding;
    ++GroupOutstanding[Group];
  }
  SubmitThreadpoolWork(Work);
}

void CALLBACK WarpThreadPool::run(PTP_CALLBACK_INSTANCE, void *Context,
                                  PTP_WORK) {
  auto &Pool = *static_cast<WarpThreadPool *>(Context);
  llvm::unique_function<void()> Task;
  llvm::ThreadPoolTaskGroup *Group;
  {
    std::lock_guard<std::mutex> Lock(Pool.Mutex);
    Task = std::move(Pool.Tasks.front().first);
    Group = Pool.Tasks.front().second;
    Pool.Tasks.pop_front();
  }
  Task();
  Task = nullptr;
  Pool.finish(Group);
}

void WarpThreadPool::finish(llvm::ThreadPoolTaskGroup *Group) {
  {
    std::lock_guard<std::mutex> Lock(Mutex);
    --Outstanding;
    --GroupOutstanding[Group];
  }
  Done.notify_all();
}

void WarpThreadPool::wait() {
  std::unique_lock<std::mutex> Lock(Mutex);
  Done.wait(Lock, [&] { return Outstanding == 0; });
}

void WarpThreadPool::wait(llvm::ThreadPoolTaskGroup &Group) {
  std::unique_lock<std::mutex> Lock(Mutex);
  Done.wait(Lock, [&] { return GroupOutstanding.lookup(&Group) == 0; });
}
