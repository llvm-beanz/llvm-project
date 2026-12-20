//===- WarpRayResolver.h - Bridge address resolver -------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Adapts the UMD's borrowed FeMeWarpRTResolver callbacks to the shared ray
// tracing engine's AddressResolver.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TOOLS_FEME_WARP_COMPILER_WARPRAYRESOLVER_H
#define FEME_TOOLS_FEME_WARP_COMPILER_WARPRAYRESOLVER_H

#include "../../utils/windows-adapter-bootstrap/WarpRayTracingABI.h"
#include "feme/RayTracing/Traversal.h"

#include <array>
#include <atomic>
#include <cstdint>

namespace feme::warp {

class BridgeResolver final : public feme::raytracing::AddressResolver {
  const FeMeWarpRTResolver *Resolver;
  // Distinguishes resolvers that reuse an address, so a thread's cached
  // resolutions never outlive the dispatch that made them.
  std::uint64_t Id = NextId.fetch_add(1, std::memory_order_relaxed) + 1;
  static inline std::atomic<std::uint64_t> NextId{0};

public:
  explicit BridgeResolver(const FeMeWarpRTResolver *Resolver)
      : Resolver(Resolver) {}
  /// Every ray re-resolves the instances it enters. The UMD's resource list
  /// can't change during a dispatch, so each worker caches recent hits.
  llvm::ArrayRef<uint8_t>
  resolveAccelerationStructure(uint64_t Address) const override {
    struct Entry {
      std::uint64_t Resolver = 0, Address = 0;
      llvm::ArrayRef<uint8_t> Bytes;
    };
    thread_local std::array<Entry, 8> Cache;
    thread_local unsigned Next = 0;
    if (!Address)
      return {};
    for (const Entry &E : Cache)
      if (E.Resolver == Id && E.Address == Address)
        return E.Bytes;
    const std::uint8_t *Data = nullptr;
    std::uint64_t Size = 0;
    if (!Resolver || !Resolver->ResolveAccelerationStructure ||
        !Resolver->ResolveAccelerationStructure(Resolver->Context, Address,
                                                &Data, &Size) ||
        !Data)
      return {};
    llvm::ArrayRef<uint8_t> Bytes(Data, static_cast<size_t>(Size));
    Cache[Next++ % Cache.size()] = {Id, Address, Bytes};
    return Bytes;
  }
  bool readMemory(uint64_t Address,
                  llvm::MutableArrayRef<uint8_t> Out) const override {
    return Resolver && Resolver->ReadMemory &&
           Resolver->ReadMemory(Resolver->Context, Address, Out.data(),
                                Out.size());
  }
};

} // namespace feme::warp

#endif // FEME_TOOLS_FEME_WARP_COMPILER_WARPRAYRESOLVER_H
