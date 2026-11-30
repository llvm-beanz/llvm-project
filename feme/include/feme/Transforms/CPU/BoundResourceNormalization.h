//===- BoundResourceNormalization.h - Bound-resource-to-heap emulation --===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file declares feme::cpu::BoundResourceNormalizationPass, which
// rewrites a raised shader's traditional, register-bound resource access
// into the same bindless descriptor-heap form the rest of the CPU target
// pipeline understands -- see "Bound-resource normalization" in the
// "Resource Model" section of feme/docs/FeMeCPUDesign.md. It runs
// immediately before feme::cpu::ResourceLoweringPass, which never gains a
// bound-resource case of its own: by the time it runs, every resource
// access goes through `llvm.dx.resource.handlefromheap`.
//
// Scope (roadmap milestone 11):
//
//  - Only `llvm.dx.resource.handlefrombinding` calls whose handle is one of
//    kinds `feme::cpu::ResourceLoweringPass` canonicalizes: `dx.TypedBuffer`,
//    `dx.RawBuffer`, descriptor-backed `dx.CBuffer`, `dx.Texture`,
//    `dx.MSTexture`, and `dx.Sampler`. Each physical heap has its own prefix.
//    The selected explicit or sole inferred inline-constant binding stays
//    for RootConstantLoweringPass. Other handle kinds are left untouched.
//  - `llvm.dx.resource.handlefromimplicitbinding` and SPIR-V's
//    `llvm.spv.resource.handlefrombinding`/`...handlefromimplicitbinding`
//    are not normalized: no in-tree raiser currently produces the DXIL
//    implicit-binding form, and SPIR-V has no raised bindless-heap
//    counterpart (`llvm.spv.resource.handlefromheap`) to rewrite into at
//    all yet (see "Resource Model"'s SPIR-V bullet). Both remain rejected
//    by `feme::cpu::checkSupportedRaisedOps`, unchanged from before this
//    pass existed.
//  - DXIL CBV, SRV and UAV register namespaces remain distinct, even when their
//    space/register numbers coincide. Unbounded ranges (0 or UINT32_MAX) use
//    runtime extent lookup only with feme.cpu.unbounded_bindings = 1; otherwise
//    they remain rejected. An overflowing register extent or finite prefix,
//    or two bindings that disagree
//    about a shared (namespace, space, register) identity's family or range
//    size are left as `handlefrombinding` calls rather than
//    normalized, so `feme::cpu::checkSupportedRaisedOps` still rejects them
//    -- see that function's diagnostic for the guidance given in each case.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TRANSFORMS_CPU_BOUNDRESOURCENORMALIZATION_H
#define FEME_TRANSFORMS_CPU_BOUNDRESOURCENORMALIZATION_H

#include "llvm/IR/PassManager.h"

namespace llvm {
class CallInst;
}

namespace feme::cpu {

/// Opt-in runtime-backed compute bindings; ordinary CPU/Vulkan stays unchanged.
bool hasRuntimeBoundResourceIndexing(const llvm::Module &M);
bool isRuntimeBoundResourceIndexCall(const llvm::CallInst &Call);

/// Normalizes traditional, register-bound resource access into the bindless
/// descriptor-heap form the rest of the CPU pipeline understands. See the
/// file comment above for current scope.
class BoundResourceNormalizationPass
    : public llvm::OptionalPassInfoMixin<BoundResourceNormalizationPass> {
  bool PromoteInferredRootConstants;

public:
  explicit BoundResourceNormalizationPass(
      bool PromoteInferredRootConstants = true)
      : PromoteInferredRootConstants(PromoteInferredRootConstants) {}

  llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &AM);

  static llvm::StringRef name() { return "feme-cpu-normalize-bound-resources"; }
};

} // namespace feme::cpu

#endif // FEME_TRANSFORMS_CPU_BOUNDRESOURCENORMALIZATION_H
