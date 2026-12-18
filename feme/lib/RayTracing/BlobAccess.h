//===- BlobAccess.h - Bounds-checked blob reads and writes ------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Internal helpers: every access to blob or input bytes copies through
// memcpy after a bounds check, so untrusted API memory never needs to be
// aligned and is never read or written out of range.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_LIB_RAYTRACING_BLOBACCESS_H
#define FEME_LIB_RAYTRACING_BLOBACCESS_H

#include "feme/RayTracing/AccelerationStructure.h"

#include "llvm/ADT/ArrayRef.h"

#include <cstring>
#include <type_traits>

namespace feme::raytracing::blob {

inline bool inRange(uint64_t Size, uint64_t Offset, uint64_t Length) {
  return Offset <= Size && Length <= Size - Offset;
}

template <typename T>
bool readAt(llvm::ArrayRef<uint8_t> Bytes, uint64_t Offset, T &Out) {
  static_assert(std::is_trivially_copyable_v<T>, "POD access only");
  if (!inRange(Bytes.size(), Offset, sizeof(T)))
    return false;
  std::memcpy(&Out, Bytes.data() + Offset, sizeof(T));
  return true;
}

template <typename T>
bool writeAt(llvm::MutableArrayRef<uint8_t> Bytes, uint64_t Offset,
             const T &Value) {
  static_assert(std::is_trivially_copyable_v<T>, "POD access only");
  if (!inRange(Bytes.size(), Offset, sizeof(T)))
    return false;
  std::memcpy(Bytes.data() + Offset, &Value, sizeof(T));
  return true;
}

uint64_t getRecordSize(const BlobHeader &Header);

} // namespace feme::raytracing::blob

#endif // FEME_LIB_RAYTRACING_BLOBACCESS_H
