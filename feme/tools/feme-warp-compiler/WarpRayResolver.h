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

namespace feme::warp {

class BridgeResolver final : public feme::raytracing::AddressResolver {
  const FeMeWarpRTResolver *Resolver;

public:
  explicit BridgeResolver(const FeMeWarpRTResolver *Resolver)
      : Resolver(Resolver) {}
  llvm::ArrayRef<uint8_t>
  resolveAccelerationStructure(uint64_t Address) const override {
    const std::uint8_t *Data = nullptr;
    std::uint64_t Size = 0;
    if (!Address || !Resolver || !Resolver->ResolveAccelerationStructure ||
        !Resolver->ResolveAccelerationStructure(Resolver->Context, Address,
                                                &Data, &Size) ||
        !Data)
      return {};
    return {Data, static_cast<size_t>(Size)};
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
