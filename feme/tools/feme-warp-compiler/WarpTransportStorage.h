//===- WarpTransportStorage.h - Admitted transport backing -------*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TOOLS_WARPTRANSPORTSTORAGE_H
#define FEME_TOOLS_WARPTRANSPORTSTORAGE_H

#include "WarpCompilerMemory.h"

#include <cstddef>
#include <cstdint>

namespace feme::warp::transport {

/// Unique mapped backing charged through retained caller callbacks.
/// A failed native release permanently retains its charge.
class TransportStorage {
  CompilerMemoryLease Charge;
  unsigned *CleanupFailures;

public:
  std::uint8_t *Data = nullptr;
  std::size_t Bytes = 0;

  explicit TransportStorage(unsigned *CleanupFailures = nullptr)
      : CleanupFailures(CleanupFailures) {}
  TransportStorage(const TransportStorage &) = delete;
  TransportStorage &operator=(const TransportStorage &) = delete;
  ~TransportStorage() { release(); }

  std::int32_t reserve(const FeMeWarpMemoryCallbacks *Memory, std::size_t Size);
  std::int32_t release();
  void retain();
  void swap(TransportStorage &Other);
};

} // namespace feme::warp::transport

#endif
