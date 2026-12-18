//===- DeviceAddress.cpp - Buffer/AS device-address registry --------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "DeviceAddress.h"
#include "AccelerationStructure.h"
#include "Buffer.h"

#include <cstdlib>
#include <cstring>
#include <mutex>

using namespace feme::vulkan;
using namespace llvm;

bool feme::vulkan::isExperimentalRayTracingEnabled() {
  const char *Value = std::getenv("FEME_VULKAN_EXPERIMENTAL_RAY_TRACING");
  return Value && std::strcmp(Value, "1") == 0;
}

void DeviceAddressRegistry::registerBuffer(Buffer *Buf) {
  if (!Buf || !Buf->isBound() || !Buf->data())
    return;
  {
    std::unique_lock<std::shared_mutex> Lock(Mutex);
    for (auto &[AS, Key] : LiveStructures)
      if (!Key && AS->buffer() == Buf) {
        Key = AS->address();
        StructuresByAddress.emplace(Key, AS);
      }
  }
  if (!(Buf->usage() & AddressableBufferUsage))
    return;
  ArrayRef<MemoryRangeBinding> Bound = Buf->ranges();
  if (Bound.size() != 1 || !Buf->data())
    return;
  uint64_t Base = reinterpret_cast<uintptr_t>(Buf->data());
  uint64_t Size = Buf->size();
  if (Size == 0 || Base + Size < Base)
    return;
  std::unique_lock<std::shared_mutex> Lock(Mutex);
  Ranges.emplace(Base, Range{Size, Buf, Bound[0].Memory});
  MaxRangeSize = std::max(MaxRangeSize, Size);
}

void DeviceAddressRegistry::unregisterBuffer(const Buffer *Buf) {
  std::unique_lock<std::shared_mutex> Lock(Mutex);
  for (auto It = Ranges.begin(); It != Ranges.end();)
    It = It->second.Buf == Buf ? Ranges.erase(It) : std::next(It);
}

void DeviceAddressRegistry::unregisterMemory(const DeviceMemory *Memory) {
  std::unique_lock<std::shared_mutex> Lock(Mutex);
  for (auto It = Ranges.begin(); It != Ranges.end();)
    It = It->second.Memory == Memory ? Ranges.erase(It) : std::next(It);
}

void DeviceAddressRegistry::registerAccelerationStructure(
    const AccelerationStructure *AS) {
  std::unique_lock<std::shared_mutex> Lock(Mutex);
  uint64_t Key = AS->address();
  LiveStructures[AS] = Key;
  if (Key)
    StructuresByAddress.emplace(Key, AS);
}

void DeviceAddressRegistry::unregisterAccelerationStructure(
    const AccelerationStructure *AS) {
  std::unique_lock<std::shared_mutex> Lock(Mutex);
  auto Live = LiveStructures.find(AS);
  if (Live == LiveStructures.end())
    return;
  auto [Begin, End] = StructuresByAddress.equal_range(Live->second);
  for (auto It = Begin; It != End; ++It)
    if (It->second == AS) {
      StructuresByAddress.erase(It);
      break;
    }
  LiveStructures.erase(Live);
}

bool DeviceAddressRegistry::isLiveAccelerationStructureLocked(
    const ReadScope &, const AccelerationStructure *AS) const {
  return LiveStructures.count(AS) != 0;
}

size_t DeviceAddressRegistry::rangeCount() const {
  std::shared_lock<std::shared_mutex> Lock(Mutex);
  return Ranges.size();
}

ArrayRef<uint8_t> DeviceAddressRegistry::resolveAvailableLocked(
    const ReadScope &, uint64_t Address, uint64_t MaxSize) const {
  if (MaxSize == 0)
    return {};
  // Walk every range whose base is in [Address - MaxRangeSize, Address]; any
  // range starting earlier is too small to reach Address.
  uint64_t Lowest = Address >= MaxRangeSize ? Address - MaxRangeSize : 0;
  uint64_t Best = 0;
  for (auto It = Ranges.upper_bound(Address); It != Ranges.begin();) {
    --It;
    if (It->first < Lowest)
      break;
    uint64_t Offset = Address - It->first;
    if (Offset >= It->second.Size)
      continue;
    Best = std::max(Best, std::min(MaxSize, It->second.Size - Offset));
    if (Best == MaxSize)
      break;
  }
  if (Best == 0)
    return {};
  return ArrayRef<uint8_t>(
      reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(Address)),
      static_cast<size_t>(Best));
}

ArrayRef<uint8_t> DeviceAddressRegistry::resolveLocked(const ReadScope &Scope,
                                                       uint64_t Address,
                                                       uint64_t Size) const {
  if (Size == 0 || Address + Size < Address)
    return {};
  ArrayRef<uint8_t> Bytes = resolveAvailableLocked(Scope, Address, Size);
  return Bytes.size() == Size ? Bytes : ArrayRef<uint8_t>();
}

ArrayRef<uint8_t> DeviceAddressRegistry::resolveAccelerationStructureLocked(
    const ReadScope &Scope, uint64_t Address) const {
  if (Address == 0)
    return {};
  auto [Begin, End] = StructuresByAddress.equal_range(Address);
  for (auto It = Begin; It != End; ++It) {
    ArrayRef<uint8_t> Bytes = resolveLocked(Scope, Address, It->second->size());
    if (Bytes.empty())
      continue;
    Expected<raytracing::BlobHeader> Header =
        raytracing::validateBlob(Bytes, raytracing::ValidationLevel::Header);
    if (!Header) {
      consumeError(Header.takeError());
      continue;
    }
    return Bytes;
  }
  return {};
}

ArrayRef<uint8_t>
RegistryAddressResolver::resolveAccelerationStructure(uint64_t Address) const {
  return Scope.registry().resolveAccelerationStructureLocked(Scope, Address);
}

bool RegistryAddressResolver::readMemory(uint64_t Address,
                                         MutableArrayRef<uint8_t> Out) const {
  if (Out.empty())
    return true;
  ArrayRef<uint8_t> Bytes =
      Scope.registry().resolveLocked(Scope, Address, Out.size());
  if (Bytes.empty())
    return false;
  std::memcpy(Out.data(), Bytes.data(), Out.size());
  return true;
}
