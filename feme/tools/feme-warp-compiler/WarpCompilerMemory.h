//===- WarpCompilerMemory.h - Retained compiler admission ---------*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TOOLS_WARPCOMPILERMEMORY_H
#define FEME_TOOLS_WARPCOMPILERMEMORY_H

#include "..\..\utils\windows-adapter-bootstrap\WarpShaderCompilerABI.h"

#include <utility>

namespace feme::warp {

/// Private supervisor operation, not an extension of the public callback ABI.
/// Failure leaves both tokens and their liabilities unchanged. Bytes includes
/// any transferred token storage. Enforced source capacity must be reduced
/// first.
using CompilerMemoryTransferCallback = std::int32_t (*)(void *Context,
                                                        void **Source,
                                                        void **Destination,
                                                        std::uint64_t Bytes);

/// Unique admission with captured allocation and release callback identity.
class CompilerMemoryLease {
  FeMeWarpMemoryCallbacks Callbacks;
  void *Token = nullptr;

public:
  CompilerMemoryLease() = default;
  CompilerMemoryLease(const CompilerMemoryLease &) = delete;
  CompilerMemoryLease &operator=(const CompilerMemoryLease &) = delete;
  CompilerMemoryLease(CompilerMemoryLease &&Other)
      : Callbacks(Other.Callbacks), Token(std::exchange(Other.Token, nullptr)) {
  }
  ~CompilerMemoryLease() {
    if (Token)
      Callbacks.Release(Callbacks.Context, Token);
  }
  const FeMeWarpMemoryCallbacks *callbacks() const {
    return Callbacks.Reserve ? &Callbacks : nullptr;
  }
  void swap(CompilerMemoryLease &Other) {
    std::swap(Callbacks, Other.Callbacks);
    std::swap(Token, Other.Token);
  }
  /// Failed native deallocation must not make live backing available again.
  void retainLeakedBacking() { Token = nullptr; }
  std::int32_t reserve(const FeMeWarpMemoryCallbacks *Memory,
                       std::uint64_t Bytes);
  /// Split, merge or move allowance without releasing it to the process ledger.
  std::int32_t transferTo(CompilerMemoryLease &Other, std::uint64_t Bytes,
                          CompilerMemoryTransferCallback Transfer);
};

} // namespace feme::warp

#endif
