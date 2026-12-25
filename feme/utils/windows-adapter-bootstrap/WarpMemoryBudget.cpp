//===- WarpMemoryBudget.cpp - Process-wide WARP admission
//-------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "WarpMemoryBudget.h"
#include "WarpShaderCompilerABI.h"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cwchar>
#include <limits>
#include <new>

namespace feme {
namespace probe {
namespace {
struct MemoryBudgetState {
  INIT_ONCE Once = INIT_ONCE_STATIC_INIT;
  SRWLOCK Lock = SRWLOCK_INIT;
  HRESULT Result = E_UNEXPECTED;
  UINT64 Limit = 0;
  UINT64 Charged = 0;
};
MemoryBudgetState MemoryBudget;

HRESULT queryMemoryStatus(MEMORYSTATUSEX &Memory) {
  Memory.dwLength = sizeof(Memory);
  if (GlobalMemoryStatusEx(&Memory))
    return S_OK;
  DWORD Error = GetLastError();
  HRESULT Result = Error ? HRESULT_FROM_WIN32(Error) : E_UNEXPECTED;
  std::fprintf(stderr, "FeMe WARP memory status failed: 0x%08lx\n",
               static_cast<unsigned long>(Result));
  return Result;
}

BOOL CALLBACK initializeMemoryBudget(PINIT_ONCE, PVOID, PVOID *) {
  constexpr auto Name = L"FEME_WARP_MEMORY_BUDGET_BYTES";
  wchar_t Value[32]{};
  SetLastError(ERROR_SUCCESS);
  DWORD Length = GetEnvironmentVariableW(Name, Value, ARRAYSIZE(Value));
  DWORD Error = GetLastError();
  bool Automatic = (!Length && Error == ERROR_ENVVAR_NOT_FOUND) ||
                   (Length == 4 && std::wcscmp(Value, L"auto") == 0);
  HRESULT Result = S_OK;
  UINT64 Limit = 0;
  UINT64 Physical = 0;
  if (Automatic) {
    MEMORYSTATUSEX Memory{};
    Result = queryMemoryStatus(Memory);
    Physical = Memory.ullTotalPhys;
  } else if (!Length || Length >= ARRAYSIZE(Value)) {
    Result = !Length && Error && Error != ERROR_ENVVAR_NOT_FOUND
                 ? HRESULT_FROM_WIN32(Error)
                 : E_INVALIDARG;
  }
  if (SUCCEEDED(Result))
    Result =
        selectWarpMemoryBudget(Automatic ? nullptr : Value, Physical, Limit);
  MemoryBudget.Limit = SUCCEEDED(Result) ? Limit : 0;
  MemoryBudget.Result = Result;
  if (FAILED(Result))
    std::fprintf(stderr,
                 "FeMe WARP invalid memory budget configuration: 0x%08lx\n",
                 static_cast<unsigned long>(Result));
  else
    std::fprintf(stderr, "FeMe WARP memory budget: mode=%s cap=%llu bytes\n",
                 Automatic ? "auto" : "explicit", Limit);
  return TRUE;
}

std::int32_t reserveMemory(void *, std::uint64_t Bytes, void **Lease) {
  if (!Lease || !Bytes)
    return E_INVALIDARG;
  *Lease = nullptr;
  if (Bytes >
      std::numeric_limits<UINT64>::max() - sizeof(WarpMemoryReservation))
    return E_OUTOFMEMORY;
  WarpMemoryReservation Charge;
  HRESULT Result = Charge.reserve(Bytes + sizeof(WarpMemoryReservation));
  if (FAILED(Result))
    return Result;
  auto *Storage = new (std::nothrow) WarpMemoryReservation(std::move(Charge));
  if (!Storage)
    return E_OUTOFMEMORY;
  *Lease = Storage;
  return S_OK;
}

void releaseMemory(void *, void *Lease) {
  auto *Storage = static_cast<WarpMemoryReservation *>(Lease);
  WarpMemoryReservation Charge;
  if (Storage)
    Charge.swap(*Storage);
  delete Storage;
}

constexpr FeMeWarpMemoryCallbacks MemoryCallbacks{
    sizeof(FeMeWarpMemoryCallbacks), nullptr, reserveMemory, releaseMemory};
} // namespace

std::int32_t transferWarpMemory(void *, void **Source, void **Destination,
                                std::uint64_t Bytes) {
  if (!Source || !Destination || Source == Destination || !*Source ||
      *Source == *Destination || !Bytes) {
    std::fputs("FeMe WARP invalid callback reservation transfer.\n", stderr);
    return E_INVALIDARG;
  }
  auto *From = static_cast<WarpMemoryReservation *>(*Source);
  auto *To = static_cast<WarpMemoryReservation *>(*Destination);
  constexpr auto TokenBytes = sizeof(WarpMemoryReservation);
  if (Bytes > From->size() ||
      (Bytes != From->size() && From->size() - Bytes < TokenBytes) ||
      (!To && Bytes != From->size() && Bytes <= TokenBytes)) {
    std::fputs("FeMe WARP invalid callback transfer extent.\n", stderr);
    return E_INVALIDARG;
  }
  if (!To && Bytes == From->size()) {
    *Destination = std::exchange(*Source, nullptr);
    return S_OK;
  }
  bool Created = !To;
  if (Created) {
    // The reduced source capacity already leaves these token bytes unused.
    To = new (std::nothrow) WarpMemoryReservation;
    if (!To)
      return E_OUTOFMEMORY;
  }
  auto Result = From->transferTo(*To, Bytes);
  if (FAILED(Result)) {
    if (Created)
      delete To;
    return Result;
  }
  *Destination = To;
  if (!From->size()) {
    delete From;
    *Source = nullptr;
  }
  return S_OK;
}

HRESULT selectWarpMemoryBudget(const wchar_t *Setting, UINT64 PhysicalBytes,
                               UINT64 &Limit) {
  UINT64 Parsed = 0;
  if (!Setting || std::wcscmp(Setting, L"auto") == 0) {
    // The adapter's shared system segment is half of physical memory, as
    // stock WARP reports it; admit what the adapter advertises.
    Parsed = PhysicalBytes / 2;
    if (!Parsed)
      return E_OUTOFMEMORY;
  } else {
    for (const wchar_t *Digit = Setting; *Digit; ++Digit) {
      if (*Digit < L'0' || *Digit > L'9' ||
          Parsed > (std::numeric_limits<UINT64>::max() - (*Digit - L'0')) / 10)
        return E_INVALIDARG;
      Parsed = Parsed * 10 + (*Digit - L'0');
    }
    if (!Parsed)
      return E_INVALIDARG;
  }
  Limit = Parsed;
  return S_OK;
}

HRESULT initializeWarpMemoryBudget() {
  if (!InitOnceExecuteOnce(&MemoryBudget.Once, initializeMemoryBudget, nullptr,
                           nullptr)) {
    DWORD Error = GetLastError();
    HRESULT Result = Error ? HRESULT_FROM_WIN32(Error) : E_UNEXPECTED;
    std::fprintf(stderr,
                 "FeMe WARP memory budget initialization failed: "
                 "0x%08lx\n",
                 static_cast<unsigned long>(Result));
    return Result;
  }
  return MemoryBudget.Result;
}

HRESULT getWarpMemoryBudget(UINT64 &Limit, UINT64 &Charged) {
  HRESULT Result = initializeWarpMemoryBudget();
  if (FAILED(Result))
    return Result;
  AcquireSRWLockShared(&MemoryBudget.Lock);
  Limit = MemoryBudget.Limit;
  Charged = MemoryBudget.Charged;
  ReleaseSRWLockShared(&MemoryBudget.Lock);
  return S_OK;
}

const FeMeWarpMemoryCallbacks &getWarpMemoryCallbacks() {
  return MemoryCallbacks;
}

HRESULT WarpMemoryReservation::reserve(UINT64 Size) {
  if (Bytes || !Size) {
    std::fprintf(stderr, "FeMe WARP invalid memory reservation request.\n");
    return E_INVALIDARG;
  }
  HRESULT Result = initializeWarpMemoryBudget();
  if (FAILED(Result))
    return Result;
  MEMORYSTATUSEX Memory{};
  Result = queryMemoryStatus(Memory);
  if (FAILED(Result))
    return Result;
  AcquireSRWLockExclusive(&MemoryBudget.Lock);
  const char *Reason = nullptr;
  if (Size > MemoryBudget.Limit - MemoryBudget.Charged)
    Reason = "process budget";
  else if (Size > Memory.ullAvailPageFile || Size > Memory.ullAvailVirtual)
    Reason = "commit/address-space headroom";
  if (Reason) {
    std::fprintf(stderr,
                 "FeMe WARP memory admission denied: reason=%s request=%llu "
                 "cap=%llu charged/pending=%llu\n",
                 Reason, Size, MemoryBudget.Limit, MemoryBudget.Charged);
    Result = E_OUTOFMEMORY;
  } else {
    Bytes = Size;
    MemoryBudget.Charged += Size;
  }
  ReleaseSRWLockExclusive(&MemoryBudget.Lock);
  return Result;
}

HRESULT WarpMemoryReservation::transferTo(WarpMemoryReservation &Other,
                                          UINT64 Size) {
  if (&Other == this || !Size || Size > Bytes ||
      Size > std::numeric_limits<UINT64>::max() - Other.Bytes) {
    std::fprintf(stderr, "FeMe WARP invalid memory reservation transfer.\n");
    return E_INVALIDARG;
  }
  Bytes -= Size;
  Other.Bytes += Size;
  return S_OK;
}

WarpMemoryReservation::~WarpMemoryReservation() {
  if (!Bytes)
    return;
  AcquireSRWLockExclusive(&MemoryBudget.Lock);
  assert(Bytes <= MemoryBudget.Charged);
  MemoryBudget.Charged -= Bytes;
  ReleaseSRWLockExclusive(&MemoryBudget.Lock);
}

void WarpMemoryReservation::retainLeakedBacking() {
  std::fprintf(stderr,
               "FeMe WARP retaining %llu charged bytes after failed cleanup.\n",
               Bytes);
  Bytes = 0;
}
} // namespace probe
} // namespace feme
