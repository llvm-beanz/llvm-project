//===- WarpBindingStorage.h - Owned native binding arrays ---------*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_UTILS_WINDOWS_ADAPTER_BOOTSTRAP_WARPBINDINGSTORAGE_H
#define FEME_UTILS_WINDOWS_ADAPTER_BOOTSTRAP_WARPBINDINGSTORAGE_H

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <limits>
#include <memory>
#include <new>
#include <utility>

/// CRT-local binding storage. Allocation failure leaves existing storage
/// intact.
template <typename T> class FeMeWarpBindingStorage {
  std::unique_ptr<T[]> Data;
  std::size_t Count = 0;

public:
  template <typename Admission>
  bool allocate(std::size_t NewCount, Admission &&BeforeAllocate) {
    if (NewCount > std::numeric_limits<std::size_t>::max() / sizeof(T))
      return false;
    if (!BeforeAllocate(NewCount * sizeof(T)))
      return false;
    std::unique_ptr<T[]> NewData;
    if (NewCount) {
      NewData.reset(new (std::nothrow) T[NewCount]());
      if (!NewData)
        return false;
    }
    Data = std::move(NewData);
    Count = NewCount;
    return true;
  }

  bool allocate(std::size_t NewCount) {
    return allocate(NewCount, [](std::size_t) { return true; });
  }

  /// Grow copyable recording rows while retaining their immutable identities.
  template <typename Admission>
  bool grow(std::size_t Used, Admission &&BeforeAllocate) {
    if (Used > Count || Count > std::numeric_limits<std::size_t>::max() / 2)
      return false;
    FeMeWarpBindingStorage New;
    if (!New.allocate(Count ? Count * 2 : 16,
                      std::forward<Admission>(BeforeAllocate)))
      return false;
    if (Used)
      std::copy_n(Data.get(), Used, New.data());
    *this = std::move(New);
    return true;
  }

  bool grow(std::size_t Used) {
    return grow(Used, [](std::size_t) { return true; });
  }

  T *data() { return Data.get(); }
  const T *data() const { return Data.get(); }
  std::size_t size() const { return Count; }
  T &operator[](std::size_t Index) {
    assert(Index < Count);
    return Data[Index];
  }
  const T &operator[](std::size_t Index) const {
    assert(Index < Count);
    return Data[Index];
  }
};

#endif
