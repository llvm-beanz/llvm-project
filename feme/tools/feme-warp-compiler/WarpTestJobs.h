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

#include <Windows.h>
#include <cstdio>

namespace feme::warp::test {
inline bool
waitForJobRetirement(HANDLE Job,
                     JOBOBJECT_BASIC_ACCOUNTING_INFORMATION &Accounting) {
  auto Start = GetTickCount64();
  for (;;) {
    if (!QueryInformationJobObject(Job, JobObjectBasicAccountingInformation,
                                   &Accounting, sizeof(Accounting), nullptr)) {
      std::fprintf(stderr, "Read worker job retirement failed: %lu\n",
                   GetLastError());
      return false;
    }
    if (!Accounting.ActiveProcesses)
      return true;
    if (GetTickCount64() - Start >= 2000)
      break;
    Sleep(10);
  }
  std::fputs("Worker job still has active processes\n", stderr);
  return false;
}
} // namespace feme::warp::test

#endif
