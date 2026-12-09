//===- WarpSharedAllocation.h - Fallible shared ownership ---------*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TOOLS_WARP_COMPILER_WARPSHAREDALLOCATION_H
#define FEME_TOOLS_WARP_COMPILER_WARPSHAREDALLOCATION_H

#include "..\..\utils\windows-adapter-bootstrap\WarpShaderCompilerABI.h"

#include "llvm/Support/raw_ostream.h"

#include <cstddef>
#include <cstdlib>
#include <limits>
#include <memory>
#include <new>
#include <utility>

namespace feme::warp {
namespace detail {
constexpr std::int32_t SharedOutOfMemory =
    static_cast<std::int32_t>(0x8007000eu);
constexpr std::int32_t SharedUnexpected =
    static_cast<std::int32_t>(0x8000ffffu);

struct AdmissionFailure {
  std::int32_t Result;
};

struct alignas(std::max_align_t) SharedAllocationHeader {
  FeMeWarpMemoryCallbacks Memory;
  void *Token;
};

template <typename T> class SharedAllocator {
  FeMeWarpMemoryCallbacks Memory{};

public:
  using value_type = T;

  explicit SharedAllocator(const FeMeWarpMemoryCallbacks *Callbacks) {
    if (Callbacks)
      Memory = *Callbacks;
  }
  template <typename U>
  SharedAllocator(const SharedAllocator<U> &Other)
      : Memory(Other.callbacks()) {}

  const FeMeWarpMemoryCallbacks &callbacks() const { return Memory; }

  T *allocate(std::size_t Count) {
    static_assert(alignof(T) <= alignof(SharedAllocationHeader));
    if (Count > (std::numeric_limits<std::size_t>::max() -
                 sizeof(SharedAllocationHeader)) /
                    sizeof(T))
      throw std::bad_alloc();
    auto Bytes = sizeof(SharedAllocationHeader) + Count * sizeof(T);
    void *Token = nullptr;
    if (Memory.Reserve) {
      auto Result = Memory.Reserve(Memory.Context, Bytes, &Token);
      if (Result || !Token) {
        if (Token)
          Memory.Release(Memory.Context, Token);
        throw AdmissionFailure{Result < 0 ? Result : SharedUnexpected};
      }
    }
    auto *Data = std::malloc(Bytes);
    if (!Data) {
      if (Token)
        Memory.Release(Memory.Context, Token);
      throw std::bad_alloc();
    }
    auto *Header = new (Data) SharedAllocationHeader{Memory, Token};
    return reinterpret_cast<T *>(Header + 1);
  }

  void deallocate(T *Data, std::size_t) noexcept {
    auto *Header = reinterpret_cast<SharedAllocationHeader *>(Data) - 1;
    auto Callbacks = Header->Memory;
    auto *Token = Header->Token;
    Header->~SharedAllocationHeader();
    std::free(Header);
    if (Token)
      Callbacks.Release(Callbacks.Context, Token);
  }

  template <typename U>
  bool operator==(const SharedAllocator<U> &Other) const noexcept {
    const auto &Callbacks = Other.callbacks();
    return Memory.Context == Callbacks.Context &&
           Memory.Reserve == Callbacks.Reserve &&
           Memory.Release == Callbacks.Release;
  }
  template <typename U>
  bool operator!=(const SharedAllocator<U> &Other) const noexcept {
    return !(*this == Other);
  }
};
} // namespace detail

// Instantiate only in the exception-enabled ownership boundary.
template <typename T>
std::int32_t shareObject(std::unique_ptr<T> Object,
                         const FeMeWarpMemoryCallbacks *Memory,
                         std::shared_ptr<T> &Output) noexcept {
  if (Memory && (Memory->Size != sizeof(*Memory) || !Memory->Reserve ||
                 !Memory->Release)) {
    llvm::errs() << "FeMe WARP compiler: invalid memory callbacks\n";
    return static_cast<std::int32_t>(0x80070057u);
  }
  try {
    std::shared_ptr<T> Shared(Object.release(), std::default_delete<T>{},
                              detail::SharedAllocator<T>(Memory));
    Output = std::move(Shared);
    return 0;
  } catch (const detail::AdmissionFailure &Failure) {
    llvm::errs() << "FeMe WARP compiler: control-block admission failed\n";
    return Failure.Result;
  } catch (const std::bad_alloc &) {
    llvm::errs() << "FeMe WARP compiler: control-block allocation failed\n";
    return detail::SharedOutOfMemory;
  }
}
} // namespace feme::warp

#endif
