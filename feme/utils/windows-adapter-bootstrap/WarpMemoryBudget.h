//===- WarpMemoryBudget.h - Process-wide WARP memory admission ----*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_UTILS_WINDOWS_ADAPTER_BOOTSTRAP_WARPMEMORYBUDGET_H
#define FEME_UTILS_WINDOWS_ADAPTER_BOOTSTRAP_WARPMEMORYBUDGET_H

#include <windows.h>

#include <cstdint>
#include <utility>

struct FeMeWarpMemoryCallbacks;

namespace feme {
namespace probe {

/// Parse an explicit byte cap or select the memory-based automatic allowance.
HRESULT selectWarpMemoryBudget(const wchar_t *Setting, UINT64 PhysicalBytes,
                               UINT64 &Limit);
/// Initialize the process-lifetime policy before device storage admission.
HRESULT initializeWarpMemoryBudget();
/// Snapshot the limit and all live or pending reservations.
HRESULT getWarpMemoryBudget(UINT64 &Limit, UINT64 &Charged);
/// Borrow the same ledger through the private retained-memory callback ABI.
const FeMeWarpMemoryCallbacks &getWarpMemoryCallbacks();
/// Private opaque-token transfer for the native callback adapter. Bytes
/// includes destination-token storage. Reduce enforced source capacity before
/// calling. Failure changes neither ownership nor the process-wide charge.
std::int32_t transferWarpMemory(void *Context, void **Source,
                                void **Destination, std::uint64_t Bytes);

/// Retain a charge until its storage is retired or creation rolls back.
class WarpMemoryReservation {
  UINT64 Bytes = 0;

public:
  WarpMemoryReservation() = default;
  WarpMemoryReservation(const WarpMemoryReservation &) = delete;
  WarpMemoryReservation &operator=(const WarpMemoryReservation &) = delete;
  WarpMemoryReservation(WarpMemoryReservation &&Other)
      : Bytes(std::exchange(Other.Bytes, 0)) {}
  ~WarpMemoryReservation();
  HRESULT reserve(UINT64 Size);
  /// Transfer existing allowance without temporarily releasing it to the
  /// ledger. Any enforced source capacity must be reduced before transferring
  /// allowance. Both reservations require exclusive ownership.
  HRESULT transferTo(WarpMemoryReservation &Other, UINT64 Size);
  void swap(WarpMemoryReservation &Other) { std::swap(Bytes, Other.Bytes); }
  UINT64 size() const { return Bytes; }
  /// Failed deallocation must not make unreleased backing available again.
  void retainLeakedBacking();
};

} // namespace probe
} // namespace feme

#endif
