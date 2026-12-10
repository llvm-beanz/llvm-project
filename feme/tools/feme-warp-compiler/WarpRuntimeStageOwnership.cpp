//===- WarpRuntimeStageOwnership.cpp - Runtime stage ownership
//-------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "WarpSharedAllocation.h"
#include "WarpStageOwnership.h"

#include "feme/Target/CPU/ExecutableStage.h"

std::int32_t feme::warp::shareExecutableStage(
    std::unique_ptr<cpu::ExecutableStage> Stage,
    const FeMeWarpMemoryCallbacks *Memory,
    std::shared_ptr<cpu::ExecutableStage> &Output) noexcept {
  return shareObject(std::move(Stage), Memory, Output);
}
