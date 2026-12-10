//===- WarpCompilerMemory.cpp - Retained compiler admission
//----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "WarpCompilerMemory.h"

#include <cstdio>

#include <Windows.h>

std::int32_t
feme::warp::CompilerMemoryLease::reserve(const FeMeWarpMemoryCallbacks *Memory,
                                         std::uint64_t Bytes) {
  if (!Memory)
    return 0;
  if (Memory->Size != sizeof(*Memory) || !Memory->Reserve || !Memory->Release) {
    std::fputs("FeMe WARP compiler: invalid memory callbacks\n", stderr);
    return E_INVALIDARG;
  }
  Callbacks = *Memory;
  auto Result = Callbacks.Reserve(Callbacks.Context, Bytes, &Token);
  if (Result || !Token) {
    std::fputs("FeMe WARP compiler: memory admission failed\n", stderr);
    if (Token)
      Callbacks.Release(Callbacks.Context, std::exchange(Token, nullptr));
    return Result < 0 ? Result : E_UNEXPECTED;
  }
  return 0;
}

std::int32_t feme::warp::CompilerMemoryLease::transferTo(
    CompilerMemoryLease &Other, std::uint64_t Bytes,
    CompilerMemoryTransferCallback Transfer) {
  if (&Other == this || !Token || !Bytes || !Transfer ||
      (Other.Token && (Callbacks.Size != Other.Callbacks.Size ||
                       Callbacks.Context != Other.Callbacks.Context ||
                       Callbacks.Reserve != Other.Callbacks.Reserve ||
                       Callbacks.Release != Other.Callbacks.Release))) {
    std::fputs("FeMe WARP compiler: invalid memory transfer\n", stderr);
    return E_INVALIDARG;
  }
  auto *Source = Token;
  auto *Destination = Other.Token;
  auto Result = Transfer(Callbacks.Context, &Source, &Destination, Bytes);
  if (Result) {
    std::fputs("FeMe WARP compiler: memory transfer failed\n", stderr);
    return Result < 0 ? Result : E_UNEXPECTED;
  }
  if (!Destination || (Source && Source == Destination)) {
    std::fputs("FeMe WARP compiler: invalid memory transfer result\n", stderr);
    return E_UNEXPECTED;
  }
  Token = Source;
  Other.Callbacks = Callbacks;
  Other.Token = Destination;
  return 0;
}
