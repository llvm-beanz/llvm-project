//===- SPIRVRayRaising.h - Raise SPIR-V ray ops to feme.ray.* --*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file declares feme::cpu::SPIRVRayRaisingPass. The SPIR-V importer's
// binary pre-pass (feme/lib/Import/SPIRV/SPIRVRayLowering.cpp) turns every
// SPIR-V ray-tracing and ray-query instruction into a call to an opaque
// `feme.spv.ray.op.<opcode>.<n>` declaration and every ray built-in or ray
// storage-class variable into a `Private` global with a reserved name. This
// pass raises that shape into the API-neutral `feme.ray.*` contract
// (RayCalls.h): ray-query handles, system values, incoming payload, hit
// attribute and shader-record storage, and pipeline calls. In a
// ray-tracing stage it also turns every remaining mutable module-scope
// global into entry-block storage, because a ray stage may be re-entered
// recursively and from several host threads at once.
//
// See "Ray tracing" in feme/docs/FeMeCPUDesign.md for the mapping table.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TRANSFORMS_CPU_SPIRVRAYRAISING_H
#define FEME_TRANSFORMS_CPU_SPIRVRAYRAISING_H

#include "llvm/IR/PassManager.h"

namespace feme::cpu {

/// Raises the SPIR-V importer's `feme.spv.ray.*` shape into canonical
/// `feme.ray.*` calls. A no-op for a module without that shape.
class SPIRVRayRaisingPass
    : public llvm::OptionalPassInfoMixin<SPIRVRayRaisingPass> {
public:
  llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &AM);

  static llvm::StringRef name() { return "feme-cpu-spirv-ray-raising"; }
};

} // namespace feme::cpu

#endif // FEME_TRANSFORMS_CPU_SPIRVRAYRAISING_H
