//===- RayLowering.h - Lower canonical ray-tracing calls --------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// `RayLoweringPass` lowers the canonical `feme.ray.*` calls (RayCalls.h)
// an entry point uses. It runs after `ResourceLoweringPass`.
//
// * Inline ray queries. Each `feme.ray.query.allocate` becomes a constant
//   handle `(ConstRayFlags << 16) | Slot`, and the entry block gains one
//   stack array holding `Slots * WaveSize` `FemeRayQueryStateSize`-byte
//   query states. In a SIMD compute or graphics stage every other query
//   call becomes a lowered `feme.cpu.ray.query.*` call carrying the
//   context, the storage, and a trailing `i1` mask `LinearizePass` narrows
//   and `SIMDizePass` scalarizes per lane; the `ray_context` parameter it
//   reads is `FemeDispatchArgs::RayContext` for compute and
//   `FemeShaderResources::RayContext` for graphics (including task and
//   mesh) stages. Library stages, and compute, task, or mesh stages with
//   group barriers, are diagnosed.
//   At wave size 1 (a ray stage or `--reference`) the calls go straight to
//   the `FemeRayContext` table.
//
// * Ray-tracing stages (ray generation, miss, closest-hit, any-hit,
//   intersection, callable). The entry gains a `ray_args` parameter (the
//   `FemeRayStageArgs *`); system values and incoming pointers become loads
//   from it, `TraceRay`/`ReportHit`/`CallShader` become context calls, and
//   `IgnoreHit`/`AcceptHitAndEndSearch` store `FemeRayStageArgs::Status`
//   and return. `ReportHit` returns early when the host reports that an
//   any-hit ended the search.
//
// `RayStageWrapperPass` then builds a ray stage's exported
// `feme_cpu_entry_<name>(FemeRayStageArgs *)` wrapper, mapping the body's
// resource parameters out of `FemeRayStageArgs::Resources`.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TRANSFORMS_CPU_RAYLOWERING_H
#define FEME_TRANSFORMS_CPU_RAYLOWERING_H

#include "llvm/IR/PassManager.h"

namespace feme::cpu {

/// See the file comment above.
class RayLoweringPass : public llvm::OptionalPassInfoMixin<RayLoweringPass> {
public:
  explicit RayLoweringPass(unsigned WaveSize = 1) : WaveSize(WaveSize) {}

  llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &);

  static llvm::StringRef name() { return "feme-cpu-ray-lowering"; }

private:
  unsigned WaveSize;
};

/// See the file comment above.
class RayStageWrapperPass
    : public llvm::OptionalPassInfoMixin<RayStageWrapperPass> {
public:
  llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &);

  static llvm::StringRef name() { return "feme-cpu-wrap-ray-stage"; }
};

} // namespace feme::cpu

#endif // FEME_TRANSFORMS_CPU_RAYLOWERING_H
