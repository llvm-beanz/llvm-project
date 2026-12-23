//===- WarpCompilerService.h - Admitted shader compilation --------*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TOOLS_WARPCOMPILERSERVICE_H
#define FEME_TOOLS_WARPCOMPILERSERVICE_H

#include "WarpCompilerMemory.h"

namespace feme::warp {
/// Resolve the worker beside the module containing ModuleAddress, not the
/// process executable or current directory. The caller owns Path storage.
std::int32_t compilerWorkerPath(const void *ModuleAddress, wchar_t *Path,
                                std::uint32_t Capacity);

struct CompilerStageRequest {
  const std::uint32_t *Words = nullptr;
  std::uint32_t Count = 0;
  bool DXIL = false;
  /// Hull phase selector; see FeMeWarpCompiledShaderInfo::Phase.
  std::uint32_t Phase = 0;
  const wchar_t *WorkerPath = nullptr;
  CompilerMemoryTransferCallback Transfer = nullptr;
  std::uint32_t TimeoutMs = 600000;
};
using CompilerComputeRequest = CompilerStageRequest;

/// Experimental conventional-stage service, not the public frontend.
/// Requires Info->Memory and its matching private transfer adapter. Request
/// and callback values are captured before admission. Words/path stay unchanged
/// and context remains valid through return; callbacks retained by a successful
/// shader outlive that shader. Failure clears Compiled, preserves
/// Info and destroys any shader adopted before a later transaction failure.
std::int32_t compileShaderWorker(const CompilerStageRequest &Request,
                                 void **Compiled,
                                 FeMeWarpCompiledShaderInfo *Info);

/// Strict compute-only wrapper around compileShaderWorker.
std::int32_t compileComputeWorker(const CompilerComputeRequest &Request,
                                  void **Compiled,
                                  FeMeWarpCompiledShaderInfo *Info);
} // namespace feme::warp

#endif
