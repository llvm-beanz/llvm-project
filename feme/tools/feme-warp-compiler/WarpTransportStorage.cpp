//===- WarpTransportStorage.cpp - Admitted transport backing
//---------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "WarpTransportStorage.h"

#include <cstdio>
#include <limits>
#include <memory>
#include <utility>

#include <Windows.h>

using namespace feme::warp::transport;

std::int32_t TransportStorage::reserve(const FeMeWarpMemoryCallbacks *Memory,
                                       std::size_t Size) {
  if (!Memory || Data || Bytes || !Size) {
    std::fputs("FeMe WARP transport: invalid storage reservation\n", stderr);
    return E_INVALIDARG;
  }
  SYSTEM_INFO System{};
  GetSystemInfo(&System);
  auto Alignment = std::size_t(System.dwAllocationGranularity);
  if (Size > std::numeric_limits<std::size_t>::max() - Alignment + 1)
    return E_OUTOFMEMORY;
  auto Rounded = (Size + Alignment - 1) & ~(Alignment - 1);
  CompilerMemoryLease Pending;
  auto Result = Pending.reserve(Memory, Rounded);
  if (Result)
    return Result;
  auto *Storage = static_cast<std::uint8_t *>(
      VirtualAlloc(nullptr, Rounded, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
  if (!Storage) {
    auto Error = GetLastError();
    std::fprintf(stderr, "Allocate executor native storage failed: %lu\n",
                 Error);
    return Error ? HRESULT_FROM_WIN32(Error) : E_UNEXPECTED;
  }
  std::uninitialized_value_construct_n(Storage, Rounded);
  Data = Storage;
  Bytes = Rounded;
  Charge.swap(Pending);
  return S_OK;
}

std::int32_t TransportStorage::release() {
  if (Data && !VirtualFree(Data, 0, MEM_RELEASE)) {
    auto Error = GetLastError();
    std::fprintf(stderr, "Free executor native storage failed: %lu\n", Error);
    if (CleanupFailures)
      ++*CleanupFailures;
    retain();
    return Error ? HRESULT_FROM_WIN32(Error) : E_UNEXPECTED;
  }
  Data = nullptr;
  Bytes = 0;
  CompilerMemoryLease Released;
  Charge.swap(Released);
  return S_OK;
}

void TransportStorage::retain() {
  Charge.retainLeakedBacking();
  Data = nullptr;
  Bytes = 0;
}

void TransportStorage::swap(TransportStorage &Other) {
  Charge.swap(Other.Charge);
  std::swap(CleanupFailures, Other.CleanupFailures);
  std::swap(Data, Other.Data);
  std::swap(Bytes, Other.Bytes);
}
