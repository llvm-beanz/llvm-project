//===- WarpCompilerReflection.h - Owned shader reflection --------*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TOOLS_WARPCOMPILERREFLECTION_H
#define FEME_TOOLS_WARPCOMPILERREFLECTION_H

#include "feme/Core/ShaderStage.h"
#include "feme/Core/SignatureView.h"
#include "llvm/ADT/ArrayRef.h"

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace feme::warp::transport {

struct RemoteRange {
  std::uint32_t Space = 0, Register = 0, Count = 0, HeapBase = 0;
  std::uint32_t Class = 0, Namespace = 0;
};

struct MetadataSpan {
  std::uint64_t Offset = 0, Size = 0;
};

struct RemoteRequirement {
  MetadataSpan Function;
  std::uint32_t Class = 0, Space = 0, Register = 0, Count = 0;
  std::uint32_t RequiredRootFlags = 0, IsRawBuffer = 0;
  std::uint32_t RootBufferAlignment = 0, SamplerMode = UINT32_MAX;
  std::uint32_t HeapClass = 0, BufferKind = UINT32_MAX;
  std::uint32_t ImageKind = 0, ComponentType = 0;
};

struct RemoteReflection {
  std::uint32_t RangeCount = 0, RequirementCount = 0;
  std::uint32_t HeapSize[3]{}, RootConstantSize = 0;
  std::uint32_t RootConstantSpace = 0, RootConstantRegister = 0;
  std::uint32_t RootConstantMinOffset = 0, UsesSamplerHeap = 0;
  std::uint32_t UsesNativeImageOrSamplerHeap = 0;
  std::uint32_t SideEffectFlags = 0, StaticHeapIndexCount = 0;
  std::uint64_t MetadataSize = 0;
  MetadataSpan EntryName, Signature;
  std::uint64_t SharedSize = 0, SharedAlignment = 1;
  std::uint32_t Stage = unsigned(feme::ShaderStage::Compute);
  std::uint32_t GroupSize[3]{};
  std::uint32_t SignatureElementCount = 0, RequiresInvocationMutex = 0;
};

struct ReflectionLayout {
  std::size_t Ranges = 0, Requirements = 0, Indices = 0, Metadata = 0,
              Bytes = 0;
};

struct RetainedReflection : RemoteReflection {
  llvm::MutableArrayRef<RemoteRange> Ranges;
  llvm::MutableArrayRef<RemoteRequirement> Requirements;
  llvm::MutableArrayRef<std::uint32_t> StaticHeapIndices;
  llvm::ArrayRef<std::uint8_t> Metadata;
};

static_assert(std::is_trivially_copyable_v<RemoteRange> &&
              std::is_trivially_destructible_v<RemoteRange> &&
              std::is_trivially_copyable_v<RemoteRequirement> &&
              std::is_trivially_destructible_v<RemoteRequirement>);

/// Computes checked wire offsets without allocating or borrowing any storage.
std::int32_t reflectionLayout(const RemoteReflection &R,
                              ReflectionLayout &Layout);

/// Canonical declaration order; duplicate requirements retain their names.
bool requirementLess(const RemoteRequirement &A, const RemoteRequirement &B);

/// Strict compute validation, including finite and variable ranges.
/// Does not allocate or impose fixture identities.
bool validComputeReflection(const RetainedReflection &R);

/// Conventional-stage validation with caller-admitted signature scratch.
bool validStageReflection(
    const RetainedReflection &R,
    llvm::MutableArrayRef<feme::SignatureElementView> Elements,
    llvm::MutableArrayRef<std::uint32_t> ElementIDs);

} // namespace feme::warp::transport

#endif
