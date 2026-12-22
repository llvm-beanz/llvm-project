//===- LinAlgLowering.h - SM 6.10 linear-algebra lowering -------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Lowers the raised SM 6.10 linear-algebra calls (`feme.linalg.*`, see
// feme/Transforms/DXIL/LinAlgOps.h) to calls into `FeMeRuntimeCPU.c`'s
// `feme.cpu.rt.linalg.*` entry points. See "Linear algebra" in
// feme/docs/FeMeCPUDesign.md.
//
// `LinAlgLoweringPass` gives every `%dx.types.LinAlgMatrix*` value its own
// entry-block `alloca` holding the whole wave's copy of the matrix (W lanes
// of S 32-bit slots), turns matrix `phi`s into copies at the end of each
// incoming edge and matrix `select`s into a select call, and rewrites each
// raised call into a `feme.cpu.linalg.<op>[.v<N>...](<operands>, i1 true)`
// call. The trailing `i1` is the call's mask, which `feme::cpu::
// LinearizePass` narrows like any other masked operation's. Each operand is
// a matrix's storage `ptr`, a wave-uniform `i64` or `ptr`, or a per-lane
// `i32` or `<K x i32>`; a per-lane result is an `i32` or `<K x i32>`.
// `feme::cpu::SIMDizePass` then calls `feme.cpu.rt.linalg.<op>` with each
// per-lane operand spilled to a W-element (component-major) `i32` array, a
// result array first when there is a result, the lane mask spilled the same
// way, and the wave width last (see `getLinAlgRuntimeCallee`).
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TRANSFORMS_CPU_LINALGLOWERING_H
#define FEME_TRANSFORMS_CPU_LINALGLOWERING_H

#include "llvm/IR/PassManager.h"

#include <optional>

namespace llvm {
class CallInst;
class FunctionCallee;
class Value;
} // namespace llvm

namespace feme::cpu {

/// Whether \p CI calls a raised `feme.linalg.*` operation.
bool isRaisedLinAlgCall(const llvm::CallInst &CI);

/// Replaces \p CI's (a raised `feme.linalg.*` call's) \p Handle operand with
/// the resource heap, its descriptor count and the descriptor index.
void lowerLinAlgHandleUses(llvm::CallInst &CI, llvm::Value *Handle,
                           llvm::Value *Heap, llvm::Value *HeapCount,
                           llvm::Value *Index);

/// The operation name (e.g. "mma") of a lowered `feme.cpu.linalg.*` call.
std::optional<llvm::StringRef> matchLoweredLinAlgCall(const llvm::CallInst &CI);

/// Whether lowered operation \p Op writes memory other than its own result
/// matrix's storage (a store or an accumulation), so it runs under the side
/// effect mask rather than the live mask.
bool isLinAlgSideEffectOp(llvm::StringRef Op);

/// Whether lowered operation \p Op writes no memory at all.
bool isLinAlgReadOnlyOp(llvm::StringRef Op);

/// The `feme.cpu.rt.linalg.*` runtime function for the lowered call \p CI.
llvm::FunctionCallee getLinAlgRuntimeCallee(const llvm::CallInst &CI);

class LinAlgLoweringPass
    : public llvm::OptionalPassInfoMixin<LinAlgLoweringPass> {
public:
  /// \p DirectCalls calls the runtime directly for a single invocation (the
  /// reference path and ray-tracing stages) rather than leaving lowered
  /// calls for `SIMDizePass`; it requires \p WaveSize 1.
  explicit LinAlgLoweringPass(unsigned WaveSize = 1, bool DirectCalls = false)
      : WaveSize(WaveSize), DirectCalls(DirectCalls) {}

  llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &);

  static llvm::StringRef name() { return "feme-cpu-linalg-lowering"; }

private:
  unsigned WaveSize;
  bool DirectCalls;
};

} // namespace feme::cpu

#endif // FEME_TRANSFORMS_CPU_LINALGLOWERING_H
