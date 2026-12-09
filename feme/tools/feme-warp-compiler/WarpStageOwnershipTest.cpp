//===- WarpStageOwnershipTest.cpp - Shared allocation admission tests
//-------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "WarpSharedAllocation.h"

#include <cstdio>
#include <cstring>

#include <Windows.h>

namespace {
constexpr auto OutOfMemory = static_cast<std::int32_t>(0x8007000eu);
constexpr auto AccessDenied = static_cast<std::int32_t>(0x80070005u);
constexpr auto Unexpected = static_cast<std::int32_t>(0x8000ffffu);

using Malloc = void *(__cdecl *)(std::size_t);
Malloc OriginalMalloc = nullptr;
unsigned AllocationCalls = 0;
std::size_t AllocationBytes = 0;
bool ObserveAllocations = false, FailAllocation = false;

void *__cdecl observeMalloc(std::size_t Bytes) {
  if (ObserveAllocations) {
    ++AllocationCalls;
    AllocationBytes = Bytes;
    if (std::exchange(FailAllocation, false))
      return nullptr;
  }
  return OriginalMalloc(Bytes);
}

void **findMallocSlot() {
  auto *Base = reinterpret_cast<unsigned char *>(GetModuleHandleW(nullptr));
  auto *DOS = reinterpret_cast<IMAGE_DOS_HEADER *>(Base);
  auto *NT = reinterpret_cast<IMAGE_NT_HEADERS64 *>(Base + DOS->e_lfanew);
  auto RVA = NT->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT]
                 .VirtualAddress;
  void **Result = nullptr;
  unsigned Matches = 0;
  for (auto *DLL = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR *>(Base + RVA);
       DLL->Name; ++DLL) {
    if (!DLL->OriginalFirstThunk)
      return nullptr;
    auto *Name =
        reinterpret_cast<IMAGE_THUNK_DATA64 *>(Base + DLL->OriginalFirstThunk);
    auto *Slot = reinterpret_cast<IMAGE_THUNK_DATA64 *>(Base + DLL->FirstThunk);
    for (; Name->u1.AddressOfData; ++Name, ++Slot) {
      if (IMAGE_SNAP_BY_ORDINAL64(Name->u1.Ordinal))
        continue;
      auto *Entry = reinterpret_cast<IMAGE_IMPORT_BY_NAME *>(
          Base + Name->u1.AddressOfData);
      if (std::strcmp(reinterpret_cast<const char *>(Entry->Name), "malloc"))
        continue;
      ++Matches;
      Result = reinterpret_cast<void **>(&Slot->u1.Function);
    }
  }
  return Matches == 1 ? Result : nullptr;
}

bool setMallocSlot(void **Slot, void *Function) {
  DWORD Old = 0, Ignored = 0;
  if (!VirtualProtect(Slot, sizeof(*Slot), PAGE_READWRITE, &Old))
    return false;
  InterlockedExchangePointer(Slot, Function);
  return VirtualProtect(Slot, sizeof(*Slot), Old, &Ignored) != 0;
}

struct Object {
  unsigned &Destroyed;
  explicit Object(unsigned &Destroyed) : Destroyed(Destroyed) {}
  ~Object() { ++Destroyed; }
};

struct Policy {
  std::int32_t Result = 0;
  bool GiveToken = true;
  unsigned Reserves = 0, Releases = 0;
  std::uint64_t Bytes = 0;
  bool Good = true;
  unsigned AllocationsAtReserve = 0;

  FeMeWarpMemoryCallbacks callbacks() {
    FeMeWarpMemoryCallbacks Memory;
    Memory.Context = this;
    Memory.Reserve = [](void *Context, std::uint64_t Bytes, void **Token) {
      auto &Self = *static_cast<Policy *>(Context);
      Self.AllocationsAtReserve = AllocationCalls;
      ++Self.Reserves;
      Self.Bytes = Bytes;
      *Token = Self.GiveToken ? &Self : nullptr;
      return Self.Result;
    };
    Memory.Release = [](void *Context, void *Token) {
      auto &Self = *static_cast<Policy *>(Context);
      Self.Good &= Token == &Self;
      ++Self.Releases;
    };
    return Memory;
  }
};

bool testLifetime() {
  Policy State;
  auto Memory = State.callbacks();
  unsigned Destroyed = 0;
  std::shared_ptr<Object> Shared;
  auto Result = feme::warp::shareObject(std::make_unique<Object>(Destroyed),
                                        &Memory, Shared);
  if (Result || !Shared || State.Reserves != 1 || State.Releases ||
      State.Bytes <= sizeof(feme::warp::detail::SharedAllocationHeader) ||
      Destroyed)
    return false;
  auto Copy = Shared;
  std::weak_ptr<Object> Weak = Shared;
  Shared.reset();
  if (State.Releases || Destroyed)
    return false;
  Copy.reset();
  if (State.Releases || Destroyed != 1 || !Weak.expired())
    return false;
  Weak.reset();
  return State.Good && State.Releases == 1;
}

bool testFailure(std::int32_t CallbackResult, bool GiveToken,
                 std::int32_t Expected) {
  Policy State;
  State.Result = CallbackResult;
  State.GiveToken = GiveToken;
  auto Memory = State.callbacks();
  unsigned Destroyed = 0, OriginalDestroyed = 0;
  auto Original = std::make_shared<Object>(OriginalDestroyed);
  auto Shared = Original;
  auto Result = feme::warp::shareObject(std::make_unique<Object>(Destroyed),
                                        &Memory, Shared);
  return Result == Expected && Shared == Original && !OriginalDestroyed &&
         Destroyed == 1 && State.Reserves == 1 && State.Good &&
         State.Releases == unsigned(GiveToken);
}

bool testInvalidCallbacks() {
  for (unsigned Kind = 0; Kind != 3; ++Kind) {
    Policy State;
    auto Memory = State.callbacks();
    if (Kind == 0)
      --Memory.Size;
    else if (Kind == 1)
      Memory.Reserve = nullptr;
    else
      Memory.Release = nullptr;
    unsigned Destroyed = 0;
    std::shared_ptr<Object> Shared;
    auto Result = feme::warp::shareObject(std::make_unique<Object>(Destroyed),
                                          &Memory, Shared);
    if (Result != static_cast<std::int32_t>(0x80070057u) || Shared ||
        Destroyed != 1 || State.Reserves || State.Releases)
      return false;
  }
  return true;
}

bool testOverflow() {
  Policy State;
  auto Memory = State.callbacks();
  feme::warp::detail::SharedAllocator<std::uint64_t> Allocator(&Memory);
  try {
    auto Count =
        std::numeric_limits<std::size_t>::max() / sizeof(std::uint64_t);
    auto *Data = Allocator.allocate(Count);
    Allocator.deallocate(Data, Count);
    return false;
  } catch (const std::bad_alloc &) {
    return !State.Reserves && !State.Releases;
  }
}

bool testWithoutPolicy() {
  unsigned Destroyed = 0;
  std::shared_ptr<Object> Shared;
  if (feme::warp::shareObject(std::make_unique<Object>(Destroyed), nullptr,
                              Shared) ||
      !Shared || Destroyed)
    return false;
  Shared.reset();
  return Destroyed == 1;
}

bool testActualAllocations() {
  auto **Slot = findMallocSlot();
  if (!Slot)
    return false;
  auto *Original = *Slot;
  OriginalMalloc = reinterpret_cast<Malloc>(Original);
  bool Good = setMallocSlot(Slot, reinterpret_cast<void *>(&observeMalloc));
  if (Good) {
    AllocationCalls = 0;
    ObserveAllocations = true;
    auto *Calibration = reinterpret_cast<Malloc>(*Slot)(37);
    ObserveAllocations = false;
    Good &= Calibration && AllocationCalls == 1;
    std::free(Calibration);
    for (unsigned Kind = 0; Kind != 3; ++Kind) {
      Policy State;
      if (Kind == 1) {
        State.Result = OutOfMemory;
        State.GiveToken = false;
      }
      auto Memory = State.callbacks();
      unsigned Destroyed = 0;
      auto Owned = std::make_unique<Object>(Destroyed);
      std::shared_ptr<Object> Shared;
      AllocationCalls = 0;
      AllocationBytes = 0;
      FailAllocation = Kind == 2;
      ObserveAllocations = true;
      auto Result = feme::warp::shareObject(std::move(Owned), &Memory, Shared);
      ObserveAllocations = false;
      std::printf("Shared allocation case=%u result=0x%08x calls=%u "
                  "at-reserve=%u releases=%u destroyed=%u pending-failure=%u\n",
                  Kind, unsigned(Result), AllocationCalls,
                  State.AllocationsAtReserve, State.Releases, Destroyed,
                  unsigned(FailAllocation));
      Good &= !FailAllocation && State.Good && State.Reserves == 1 &&
              State.AllocationsAtReserve == 0;
      if (Kind == 0) {
        Good &= Result == 0 && Shared && !Destroyed && AllocationCalls == 1 &&
                AllocationBytes == State.Bytes && State.Releases == 0;
        Shared.reset();
        Good &= Destroyed == 1 && State.Releases == 1;
      } else {
        Good &= Result == OutOfMemory && !Shared && Destroyed == 1 &&
                AllocationCalls == unsigned(Kind == 2) &&
                State.Releases == unsigned(Kind == 2) &&
                (Kind != 2 || AllocationBytes == State.Bytes);
      }
    }
  }
  bool Restored = setMallocSlot(Slot, Original) && *Slot == Original;
  std::printf(
      "Actual shared allocator calibration/order/failure: %s restored=%u\n",
      Good ? "PASS" : "FAIL", unsigned(Restored));
  return Good && Restored;
}
} // namespace

int main() {
  bool Good = testLifetime() && testInvalidCallbacks() && testOverflow() &&
              testWithoutPolicy() &&
              testFailure(OutOfMemory, false, OutOfMemory) &&
              testFailure(AccessDenied, true, AccessDenied) &&
              testFailure(1, true, Unexpected) &&
              testFailure(0, false, Unexpected) && testActualAllocations();
  std::puts(Good ? "Pre-admitted shared ownership PASS"
                 : "Pre-admitted shared ownership FAIL");
  return Good ? 0 : 1;
}
