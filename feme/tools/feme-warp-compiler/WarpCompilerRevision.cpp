//===- WarpCompilerRevision.cpp - WARP build provenance
//---------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "..\..\utils\windows-adapter-bootstrap\WarpShaderCompilerABI.h"
#include "llvm/Support/VCSRevision.h"

#include <cstdio>

const char *FeMeWarpCompilerRevision() {
#ifdef LLVM_REVISION
  return LLVM_REVISION;
#else
  std::fputs("FeMe WARP compiler: build revision unavailable\n", stderr);
  return nullptr;
#endif
}
