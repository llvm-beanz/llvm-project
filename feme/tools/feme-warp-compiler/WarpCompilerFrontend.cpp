//===- WarpCompilerFrontend.cpp - Compiler-free service exports
//-------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "..\..\utils\windows-adapter-bootstrap\WarpCompilerServiceABI.h"
#include "WarpCompilerService.h"

#include <cstdio>

std::int32_t FeMeWarpGetCompilerWorkerPath(wchar_t *Path,
                                           std::uint32_t Capacity) {
  return feme::warp::compilerWorkerPath(
      reinterpret_cast<const void *>(&FeMeWarpCompileShaderWorker), Path,
      Capacity);
}

std::int32_t FeMeWarpCompileShaderWorker(const FeMeWarpCompilerRequest *Request,
                                         void **Compiled,
                                         FeMeWarpCompiledShaderInfo *Info) {
  if (Compiled)
    *Compiled = nullptr;
  if (!Request || Request->Size != sizeof(*Request) ||
      Request->Version != FeMeWarpCompilerServiceVersion ||
      (Request->Flags & ~FeMeWarpCompilerInputDXIL) ||
      Request->TimeoutMs == UINT32_MAX) {
    std::fputs("Invalid admitted compiler service request\n", stderr);
    return static_cast<std::int32_t>(0x80070057u);
  }
  const auto Input = *Request;
  feme::warp::CompilerStageRequest Stage;
  Stage.Words = Input.Words;
  Stage.Count = Input.Count;
  Stage.DXIL = Input.Flags & FeMeWarpCompilerInputDXIL;
  Stage.Phase = Info ? Info->Phase : 0;
  Stage.WorkerPath = Input.WorkerPath;
  Stage.Transfer = Input.Transfer;
  Stage.TimeoutMs = Input.TimeoutMs;
  return feme::warp::compileShaderWorker(Stage, Compiled, Info);
}
