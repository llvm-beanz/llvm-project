//===- WarpStageOwnership.cpp - Compiler ownership boundary
//----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "WarpStageOwnership.h"
#include "WarpSharedAllocation.h"

#include "feme/Target/CPU/CompiledStage.h"

std::int32_t
feme::warp::shareStage(std::unique_ptr<cpu::CompiledStage> Stage,
                       const FeMeWarpMemoryCallbacks *Memory,
                       std::shared_ptr<cpu::CompiledStage> &Output) noexcept {
  return shareObject(std::move(Stage), Memory, Output);
}
