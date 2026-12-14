//===- WarpCompilerNative.h - Native compiler launch primitives ---*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TOOLS_WARPCOMPILERNATIVE_H
#define FEME_TOOLS_WARPCOMPILERNATIVE_H

#include <Windows.h>
#include <cstdio>
#include <limits>

namespace feme::warp::detail {
inline bool error(const char *Operation) {
  std::fprintf(stderr, "%s failed: %lu\n", Operation, GetLastError());
  return false;
}
inline HRESULT nativeFailure(const char *Operation) {
  auto Code = GetLastError();
  std::fprintf(stderr, "%s failed: %lu\n", Operation, Code);
  return Code ? HRESULT_FROM_WIN32(Code) : E_UNEXPECTED;
}
inline HRESULT imageFailure(const char *Reason) {
  std::fprintf(stderr, "%s\n", Reason);
  return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
}
inline SIZE_T allocationBytes(SIZE_T Bytes) {
  SYSTEM_INFO System{};
  GetSystemInfo(&System);
  auto A = SIZE_T(System.dwAllocationGranularity);
  return (Bytes + A - 1) / A * A;
}
struct CompilerHandle {
  unsigned *CleanupCounter;
  HANDLE Value = nullptr;
  explicit CompilerHandle(unsigned *CleanupCounter, HANDLE Value = nullptr)
      : CleanupCounter(CleanupCounter), Value(Value) {}
  CompilerHandle(const CompilerHandle &) = delete;
  ~CompilerHandle() {
    if (Value && Value != INVALID_HANDLE_VALUE && !CloseHandle(Value)) {
      error("CloseHandle");
      if (CleanupCounter)
        ++*CleanupCounter;
    }
  }
};
inline HRESULT reservationBytes(HANDLE Process, const void *Address,
                                SIZE_T &Bytes,
                                void **AllocationBase = nullptr) {
  Bytes = 0;
  if (AllocationBase)
    *AllocationBase = nullptr;
  MEMORY_BASIC_INFORMATION Memory{};
  if (VirtualQueryEx(Process, Address, &Memory, sizeof(Memory)) !=
      sizeof(Memory))
    return nativeFailure("Query worker reservation");
  auto Base = Memory.AllocationBase;
  if (!Base || (Memory.State != MEM_RESERVE && Memory.State != MEM_COMMIT))
    return imageFailure("Address has no worker reservation");
  auto Start = reinterpret_cast<ULONG_PTR>(Base);
  auto Next = Start;
  for (;;) {
    if (VirtualQueryEx(Process, reinterpret_cast<void *>(Next), &Memory,
                       sizeof(Memory)) != sizeof(Memory))
      return nativeFailure("Query worker reservation region");
    if (Memory.AllocationBase != Base) {
      if (Next == Start)
        return imageFailure("Empty worker reservation");
      Bytes = Next - Start;
      if (AllocationBase)
        *AllocationBase = Base;
      return S_OK;
    }
    if (Memory.BaseAddress != reinterpret_cast<void *>(Next) ||
        (Memory.State != MEM_RESERVE && Memory.State != MEM_COMMIT) ||
        !Memory.RegionSize ||
        Memory.RegionSize > std::numeric_limits<ULONG_PTR>::max() - Next) {
      return imageFailure("Invalid worker reservation region");
    }
    Next += Memory.RegionSize;
  }
}

} // namespace feme::warp::detail

#endif
