//===- WarpCompilerLaunchStorage.cpp - Admitted launch storage
//--------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "WarpCompilerLaunchStorage.h"

#include <cstdio>
#include <limits>
#include <utility>

using namespace feme::warp::transport;

namespace {
std::int32_t nativeError(const char *Operation, DWORD Error = GetLastError()) {
  std::fprintf(stderr, "%s failed: %lu\n", Operation, Error);
  return Error ? HRESULT_FROM_WIN32(Error) : E_UNEXPECTED;
}
} // namespace

std::int32_t CompilerProcessAttributes::size(SIZE_T &Bytes) {
  if (InitializeProcThreadAttributeList(nullptr, 2, 0, &Bytes))
    return nativeError("Size process attributes", ERROR_INVALID_DATA);
  auto Error = GetLastError();
  if (Error != ERROR_INSUFFICIENT_BUFFER)
    return nativeError("Size process attributes", Error);
  if (!Bytes)
    return nativeError("Size process attributes", ERROR_INVALID_DATA);
  return S_OK;
}

std::int32_t
CompilerProcessAttributes::initialize(const FeMeWarpMemoryCallbacks *Memory) {
  if (Data || Initialized) {
    std::fputs("Process attributes already initialized\n", stderr);
    return E_INVALIDARG;
  }
  SIZE_T Bytes = 0;
  auto Result = size(Bytes);
  if (Result)
    return Result;
  CompilerProcessAttributes Next(CleanupFailures);
  Result = Next.Backing.reserve(Memory, Bytes);
  if (Result)
    return Result;
  Next.Data = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(Next.Backing.Data);
  if (!InitializeProcThreadAttributeList(Next.Data, 2, 0, &Bytes))
    return nativeError("Initialize process attributes");
  Next.Initialized = true;
  Backing.swap(Next.Backing);
  std::swap(Data, Next.Data);
  std::swap(Initialized, Next.Initialized);
  return S_OK;
}

std::int32_t CompilerProcessAttributes::release() {
  if (Initialized)
    DeleteProcThreadAttributeList(Data);
  Data = nullptr;
  Initialized = false;
  return Backing.release();
}

std::int32_t
CompilerSharedTransport::initialize(SIZE_T Bytes, SECURITY_ATTRIBUTES &Security,
                                    const FeMeWarpMemoryCallbacks *Memory) {
  if (Mapping || Data || !Bytes) {
    std::fputs("Invalid shared transport initialization\n", stderr);
    return E_INVALIDARG;
  }
  SYSTEM_INFO System{};
  GetSystemInfo(&System);
  auto Alignment = SIZE_T(System.dwAllocationGranularity);
  if (Bytes > std::numeric_limits<SIZE_T>::max() - Alignment + 1)
    return E_OUTOFMEMORY;
  Bytes = (Bytes + Alignment - 1) & ~(Alignment - 1);
  CompilerSharedTransport Next(CleanupFailures);
  auto Result = Next.Charge.reserve(Memory, Bytes);
  if (Result)
    return Result;
  auto Extent = std::uint64_t(Bytes);
  Next.Mapping =
      CreateFileMappingW(INVALID_HANDLE_VALUE, &Security, PAGE_READWRITE,
                         DWORD(Extent >> 32), DWORD(Extent), nullptr);
  if (!Next.Mapping)
    return nativeError("Create admitted transport");
  Next.Data = MapViewOfFile(Next.Mapping, FILE_MAP_ALL_ACCESS, 0, 0, Bytes);
  if (!Next.Data)
    return nativeError("Map admitted transport");
  Charge.swap(Next.Charge);
  std::swap(Mapping, Next.Mapping);
  std::swap(Data, Next.Data);
  return S_OK;
}

std::int32_t CompilerSharedTransport::release() {
  std::int32_t Result = S_OK;
  if (Data && !UnmapViewOfFile(Data)) {
    Result = nativeError("Unmap admitted transport");
    if (CleanupFailures)
      ++*CleanupFailures;
  }
  if (Mapping && !CloseHandle(Mapping)) {
    auto Error = nativeError("Close admitted transport");
    if (!Result)
      Result = Error;
    if (CleanupFailures)
      ++*CleanupFailures;
  }
  Data = nullptr;
  Mapping = nullptr;
  if (Result)
    Charge.retainLeakedBacking();
  else {
    CompilerMemoryLease Released;
    Charge.swap(Released);
  }
  return Result;
}
