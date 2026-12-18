//===- DeviceAddress.h - Buffer/AS device-address registry ------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Per-device registry resolving a `VkDeviceAddress` back to the bytes of a
// live buffer (roadmap J1(b)); see "Device addresses" in
// feme/docs/FeMeVulkanDesign.md.
//
// A device address in this ICD is the host pointer of the bound buffer's
// data (`vkGetBufferDeviceAddress`, Buffer.cpp), so an application-supplied
// address could be dereferenced directly. Commands that consume addresses
// on the API side (acceleration-structure build inputs, instance BLAS
// references, serialized data, later the shader binding table) instead
// resolve every address through this registry, which only answers for a
// range fully inside one bound, live buffer that was created with
// `SHADER_DEVICE_ADDRESS` or `ACCELERATION_STRUCTURE_STORAGE` usage. A stale,
// forged or out-of-bounds address therefore resolves to nothing rather than
// to arbitrary host memory.
//
// Buffers are registered when bound (`vkBindBufferMemory`) and unregistered
// when destroyed or when their memory is freed (`vkFreeMemory`), so an
// address whose memory has been released stops resolving immediately even
// though the `Buffer` object itself may outlive it. Aliasing buffers (several
// buffers bound to overlapping memory) are all registered; a lookup succeeds
// if any one of them covers the whole requested range.
//
// Acceleration structures are registered by their own address so an
// instance's `accelerationStructureReference` resolves to a validated blob
// view (`resolveAccelerationStructure`), and so host commands can check that
// a `VkAccelerationStructureKHR` handle names a live object.
//
// Locking: lookups that hand out spans take a `ReadScope`, which holds the
// registry's shared lock for as long as the caller uses the bytes. Every
// mutation (bind, destroy, free) takes the exclusive lock, so a buffer or its
// memory cannot be released while a build or copy is still reading it.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_LIB_VULKAN_DEVICEADDRESS_H
#define FEME_LIB_VULKAN_DEVICEADDRESS_H

#include "feme/RayTracing/AccelerationStructure.h"

#include "llvm/ADT/ArrayRef.h"

#include <vulkan/vulkan_core.h>

#include <cstdint>
#include <map>
#include <shared_mutex>
#include <unordered_map>

namespace feme::vulkan {

class AccelerationStructure;
class Buffer;
class DeviceMemory;

/// True if `FEME_VULKAN_EXPERIMENTAL_RAY_TRACING=1` (roadmap RT-D3): gates
/// every ray-tracing extension, entry point, descriptor type, query type and
/// format feature this ICD exposes. Read on every call (not cached) so tests
/// can toggle it.
bool isExperimentalRayTracingEnabled();

/// Buffer usage bits that make a buffer's range resolvable by address.
constexpr VkBufferUsageFlags AddressableBufferUsage =
    VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
    VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR;

class DeviceAddressRegistry {
public:
  /// Holds the registry's shared lock; spans returned by the `*Locked`
  /// lookups below stay valid while it is alive.
  class ReadScope {
  public:
    explicit ReadScope(const DeviceAddressRegistry &Registry)
        : Registry(Registry), Lock(Registry.Mutex) {}
    const DeviceAddressRegistry &registry() const { return Registry; }

  private:
    const DeviceAddressRegistry &Registry;
    std::shared_lock<std::shared_mutex> Lock;
  };

  /// Registers \p Buf's bound range if its usage is addressable. No-op for
  /// an unbound buffer or one without `AddressableBufferUsage`.
  void registerBuffer(Buffer *Buf);
  void unregisterBuffer(const Buffer *Buf);
  /// Drops every registered range backed by \p Memory.
  void unregisterMemory(const DeviceMemory *Memory);

  /// Makes \p AS resolvable by its address. A structure created on a
  /// buffer that is not bound yet (allowed by the spec) has no address until
  /// `registerBuffer` sees that buffer bound.
  void registerAccelerationStructure(const AccelerationStructure *AS);
  void unregisterAccelerationStructure(const AccelerationStructure *AS);
  bool isLiveAccelerationStructureLocked(const ReadScope &,
                                         const AccelerationStructure *AS) const;

  /// Exactly \p Size bytes at \p Address, or empty if no single registered
  /// range covers them (or \p Size is 0, or the range wraps).
  llvm::ArrayRef<uint8_t> resolveLocked(const ReadScope &, uint64_t Address,
                                        uint64_t Size) const;
  /// Up to \p MaxSize bytes at \p Address: the longest prefix any single
  /// registered range covers. Empty if \p Address itself is not covered.
  llvm::ArrayRef<uint8_t> resolveAvailableLocked(const ReadScope &,
                                                 uint64_t Address,
                                                 uint64_t MaxSize) const;
  /// The bytes of the live acceleration structure whose address is exactly
  /// \p Address (from there to the end of its range), if its backing range
  /// is still registered and its header validates; empty otherwise.
  llvm::ArrayRef<uint8_t>
  resolveAccelerationStructureLocked(const ReadScope &, uint64_t Address) const;

  /// Number of registered buffer ranges (tests).
  size_t rangeCount() const;

private:
  struct Range {
    uint64_t Size;
    const Buffer *Buf;
    const DeviceMemory *Memory;
  };

  mutable std::shared_mutex Mutex;
  std::multimap<uint64_t, Range> Ranges;
  /// Largest registered range size; bounds the backward scan in lookups.
  uint64_t MaxRangeSize = 0;
  std::multimap<uint64_t, const AccelerationStructure *> StructuresByAddress;
  /// Not a DenseSet: host commands look up application-supplied handle values,
  /// which may collide with DenseSet's reserved empty/tombstone keys.
  /// Each live structure's key in `StructuresByAddress`, or 0 while its
  /// buffer is unbound.
  std::unordered_map<const AccelerationStructure *, uint64_t> LiveStructures;
};

/// `feme::raytracing::AddressResolver` over a registry the caller holds a
/// `ReadScope` on for the resolver's whole lifetime.
class RegistryAddressResolver : public feme::raytracing::AddressResolver {
public:
  explicit RegistryAddressResolver(
      const DeviceAddressRegistry::ReadScope &Scope)
      : Scope(Scope) {}
  llvm::ArrayRef<uint8_t>
  resolveAccelerationStructure(uint64_t Address) const override;
  bool readMemory(uint64_t Address,
                  llvm::MutableArrayRef<uint8_t> Out) const override;

private:
  const DeviceAddressRegistry::ReadScope &Scope;
};

} // namespace feme::vulkan

#endif // FEME_LIB_VULKAN_DEVICEADDRESS_H
