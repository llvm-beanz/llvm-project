//===- JITEngine.cpp - FeMe CPU target JIT dispatch engine ---------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Target/CPU/JITEngine.h"

#include "feme/Core/Module.h"

#include "llvm/Support/CheckedArithmetic.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/ThreadPool.h"
#include "llvm/Support/Threading.h"

#include <algorithm>
#include <mutex>
#include <vector>

using namespace llvm;
using namespace feme::cpu;

JITEngine::JITEngine(std::unique_ptr<CompiledStage> Stage,
                     std::unique_ptr<ThreadPoolInterface> Pool)
    : Stage(std::move(Stage)), Pool(std::move(Pool)) {}

JITEngine::~JITEngine() = default;
JITEngine::JITEngine(JITEngine &&) noexcept = default;
JITEngine &JITEngine::operator=(JITEngine &&) noexcept = default;

Expected<std::unique_ptr<JITEngine>>
JITEngine::create(Context &Ctx, feme::Module M, const JITOptions &Opts) {
  Expected<std::unique_ptr<CompiledStage>> Stage =
      CompiledStage::create(Ctx, std::move(M), Opts);
  if (!Stage)
    return Stage.takeError();

  // `NumThreads == 1` needs no pool at all: `dispatch` below runs every
  // group on the calling thread in that case. Otherwise the pool is owned
  // by the engine for its whole lifetime (see "Dispatch parallelism" in
  // feme/docs/FeMeCPUDesign.md's "JIT Flow" section), so repeated
  // `dispatch` calls reuse the same worker threads rather than spinning a
  // fresh pool up and down every time.
  std::unique_ptr<ThreadPoolInterface> Pool;
  if (Opts.NumThreads != 1)
    Pool = std::make_unique<DefaultThreadPool>(
        llvm::hardware_concurrency(Opts.NumThreads));

  return std::unique_ptr<JITEngine>(
      new JITEngine(std::move(*Stage), std::move(Pool)));
}

Error JITEngine::dispatch(const DispatchResources &Resources,
                          std::array<uint32_t, 3> GroupCount) const {
  auto PreparedOrErr = PreparedDispatch::createChecked(Stage->getResourceInfo(),
                                                       Resources, GroupCount);
  if (!PreparedOrErr)
    return PreparedOrErr.takeError();
  const PreparedDispatch &Prepared = *PreparedOrErr;

  return dispatchGroups(*Stage, Prepared, {0, 0, 0}, GroupCount, Pool.get());
}

Error feme::cpu::dispatchGroups(const CompiledStage &Stage,
                                const PreparedDispatch &Prepared,
                                std::array<uint32_t, 3> Base,
                                std::array<uint32_t, 3> GroupCount,
                                ThreadPoolInterface *Pool,
                                llvm::function_ref<void()> OnGroupComplete) {
  if (!GroupCount[0] || !GroupCount[1] || !GroupCount[2])
    return Error::success();
  auto Total = checkedMulUnsigned(uint64_t(GroupCount[0]) * GroupCount[1],
                                  uint64_t(GroupCount[2]));
  if (!Total)
    return createStringError(inconvertibleErrorCode(),
                             "dispatch group count product overflows");
  auto IsCanceled = [&] {
    const FemeExecutionGuard *Guard = Prepared.getExecutionGuard();
    if (!Stage.SupportsExecutionGuard || !Guard || !Guard->Validate ||
        !Guard->RecordFailure)
      return false;
    int32_t Result = Guard->Validate(Guard->Context);
    if (!Result)
      return false;
    Guard->RecordFailure(Guard->Context, Result);
    return true;
  };
  uint32_t SharedSize = Stage.getArtifactInfo().GroupSharedSize;
  if (!Pool || *Total == 1) {
    std::vector<uint8_t> Shared(SharedSize);
    for (uint32_t Z = 0; Z != GroupCount[2]; ++Z)
      for (uint32_t Y = 0; Y != GroupCount[1]; ++Y)
        for (uint32_t X = 0; X != GroupCount[0]; ++X) {
          if (IsCanceled())
            return Error::success();
          if (Error E = Stage.invokeGroup(
                  Prepared, {Base[0] + X, Base[1] + Y, Base[2] + Z}, Shared))
            return E;
          if (OnGroupComplete)
            OnGroupComplete();
        }
    return Error::success();
  }

  // Bound queued tasks and scratch allocations by worker count, not grid size.
  // Separate task groups keep concurrent dispatch joins independent.
  ThreadPoolTaskGroup Group(*Pool);

  std::mutex ErrorMutex;
  bool HadError = false;
  std::string FirstErrorMessage;

  unsigned Tasks = static_cast<unsigned>(
      std::min<uint64_t>(Pool->getMaxConcurrency(), *Total));
  for (unsigned Task = 0; Task != Tasks; ++Task)
    Group.async([&, Task] {
      std::vector<uint8_t> Shared(SharedSize);
      uint64_t Begin =
          (*Total / Tasks) * Task + std::min<uint64_t>(Task, *Total % Tasks);
      uint64_t End = Begin + *Total / Tasks + (Task < *Total % Tasks);
      for (uint64_t I = Begin; I != End; ++I) {
        if (IsCanceled())
          return;
        uint32_t X = I % GroupCount[0];
        uint32_t Y = I / GroupCount[0] % GroupCount[1];
        uint32_t Z = I / (uint64_t(GroupCount[0]) * GroupCount[1]);
        if (Error E = Stage.invokeGroup(
                Prepared, {Base[0] + X, Base[1] + Y, Base[2] + Z}, Shared)) {
          std::string Message = toString(std::move(E));
          std::lock_guard<std::mutex> Lock(ErrorMutex);
          if (!HadError) {
            HadError = true;
            FirstErrorMessage = std::move(Message);
          }
          return;
        }
        if (OnGroupComplete)
          OnGroupComplete();
      }
    });
  Group.wait();

  if (HadError)
    return createStringError(inconvertibleErrorCode(), "%s",
                             FirstErrorMessage.c_str());
  return Error::success();
}
