//===- WarpStageOwnership.h - Compiler ownership boundary ---------*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TOOLS_WARP_COMPILER_WARPSTAGEOWNERSHIP_H
#define FEME_TOOLS_WARP_COMPILER_WARPSTAGEOWNERSHIP_H

#include <cstdint>
#include <memory>

struct FeMeWarpMemoryCallbacks;
namespace feme::cpu {
class CompiledStage;
class ExecutableStage;
} // namespace feme::cpu

namespace feme::warp {
std::int32_t
shareExecutableStage(std::unique_ptr<cpu::ExecutableStage> Stage,
                     const FeMeWarpMemoryCallbacks *Memory,
                     std::shared_ptr<cpu::ExecutableStage> &Output) noexcept;

std::int32_t shareStage(std::unique_ptr<cpu::CompiledStage> Stage,
                        const FeMeWarpMemoryCallbacks *Memory,
                        std::shared_ptr<cpu::CompiledStage> &Output) noexcept;
} // namespace feme::warp

#endif
