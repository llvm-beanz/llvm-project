//===- WarpCompilerLaunchStorage.h - Admitted launch storage ------*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TOOLS_WARPCOMPILERLAUNCHSTORAGE_H
#define FEME_TOOLS_WARPCOMPILERLAUNCHSTORAGE_H

#include "WarpTransportStorage.h"

#include <Windows.h>

namespace feme::warp::transport {

class CompilerProcessAttributes {
  unsigned *CleanupFailures;
  TransportStorage Backing;

public:
  LPPROC_THREAD_ATTRIBUTE_LIST Data = nullptr;
  bool Initialized = false;

  explicit CompilerProcessAttributes(unsigned *CleanupFailures = nullptr)
      : CleanupFailures(CleanupFailures), Backing(CleanupFailures) {}
  CompilerProcessAttributes(const CompilerProcessAttributes &) = delete;
  CompilerProcessAttributes &
  operator=(const CompilerProcessAttributes &) = delete;
  ~CompilerProcessAttributes() { release(); }

  static std::int32_t size(SIZE_T &Bytes);
  std::int32_t initialize(const FeMeWarpMemoryCallbacks *Memory);
  std::int32_t release();
};

/// Shared backing is admitted before mapping creation, through captured caller
/// callbacks. Failed cleanup or unverified worker retirement retains its
/// charge.
class CompilerSharedTransport {
  unsigned *CleanupFailures;
  CompilerMemoryLease Charge;

public:
  HANDLE Mapping = nullptr;
  void *Data = nullptr;

  explicit CompilerSharedTransport(unsigned *CleanupFailures = nullptr)
      : CleanupFailures(CleanupFailures) {}
  CompilerSharedTransport(const CompilerSharedTransport &) = delete;
  CompilerSharedTransport &operator=(const CompilerSharedTransport &) = delete;
  ~CompilerSharedTransport() { release(); }

  std::int32_t initialize(SIZE_T Bytes, SECURITY_ATTRIBUTES &Security,
                          const FeMeWarpMemoryCallbacks *Memory);
  std::int32_t release();
  void retainUnretired() { Charge.retainLeakedBacking(); }
};

} // namespace feme::warp::transport

#endif
