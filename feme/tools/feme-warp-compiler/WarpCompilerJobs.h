//===- WarpCompilerJobs.h - Compiler job retirement ----------------*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TOOLS_WARPCOMPILERJOBS_H
#define FEME_TOOLS_WARPCOMPILERJOBS_H

#include "WarpCompilerNative.h"

namespace feme::warp {
inline constexpr DWORD CompilerWorkerLimitFlags =
    JOB_OBJECT_LIMIT_PROCESS_MEMORY | JOB_OBJECT_LIMIT_JOB_MEMORY |
    JOB_OBJECT_LIMIT_ACTIVE_PROCESS | JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;

inline HRESULT setCompilerJobLimits(HANDLE Job, SIZE_T Bytes) {
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION Limits{};
  Limits.BasicLimitInformation.LimitFlags = CompilerWorkerLimitFlags;
  Limits.BasicLimitInformation.ActiveProcessLimit = 1;
  Limits.ProcessMemoryLimit = Limits.JobMemoryLimit = Bytes;
  if (!SetInformationJobObject(Job, JobObjectExtendedLimitInformation, &Limits,
                               sizeof(Limits)))
    return detail::nativeFailure("SetInformationJobObject limits");
  return S_OK;
}

inline HRESULT waitForCompilerJobRetirement(
    HANDLE Job, JOBOBJECT_BASIC_ACCOUNTING_INFORMATION &Accounting) {
  auto Start = GetTickCount64();
  for (;;) {
    if (!QueryInformationJobObject(Job, JobObjectBasicAccountingInformation,
                                   &Accounting, sizeof(Accounting), nullptr))
      return detail::nativeFailure("Read worker job retirement");
    if (!Accounting.ActiveProcesses)
      return S_OK;
    if (GetTickCount64() - Start >= 2000) {
      std::fputs("Worker job still has active processes\n", stderr);
      return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    }
    Sleep(10);
  }
}
} // namespace feme::warp

#endif
