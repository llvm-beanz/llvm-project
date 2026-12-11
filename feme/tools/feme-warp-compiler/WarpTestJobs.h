//===- WarpTestJobs.h - Worker job retirement checks --------------*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TOOLS_FEME_WARP_COMPILER_WARPTESTJOBS_H
#define FEME_TOOLS_FEME_WARP_COMPILER_WARPTESTJOBS_H

#include "WarpCompilerJobs.h"

namespace feme::warp::test {
inline bool
waitForJobRetirement(HANDLE Job,
                     JOBOBJECT_BASIC_ACCOUNTING_INFORMATION &Accounting) {
  return waitForCompilerJobRetirement(Job, Accounting) == S_OK;
}
} // namespace feme::warp::test

#endif
