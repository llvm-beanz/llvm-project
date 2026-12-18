//===- WarpCompilerReflection.cpp - Owned shader reflection
//---------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "WarpCompilerReflection.h"
#include "feme/Core/SignatureView.h"

#include <algorithm>
#include <array>
#include <limits>
#include <tuple>

#include <Windows.h>

using namespace feme::warp::transport;

namespace {
auto bindingKey(const RemoteRange &R) {
  return std::tuple(R.Space, R.Register, R.Namespace);
}

auto bindingKey(const RemoteRequirement &R) {
  return std::tuple(R.Space, R.Register, R.Class == 3 ? 0 : R.Class + 1);
}
} // namespace

bool feme::warp::transport::requirementLess(const RemoteRequirement &A,
                                            const RemoteRequirement &B) {
  return bindingKey(A) < bindingKey(B);
}

std::int32_t feme::warp::transport::reflectionLayout(const RemoteReflection &R,
                                                     ReflectionLayout &Layout) {
  constexpr auto Maximum = std::numeric_limits<std::size_t>::max();
  Layout = {};
  auto Append = [&](std::uint64_t Count, std::size_t Size,
                    std::size_t Alignment, std::size_t &Offset) {
    if (Layout.Bytes > Maximum - (Alignment - 1))
      return false;
    Offset = (Layout.Bytes + Alignment - 1) & ~(Alignment - 1);
    if (Count > (Maximum - Offset) / Size)
      return false;
    Layout.Bytes = Offset + std::size_t(Count) * Size;
    return true;
  };
  if (!Append(R.RangeCount, sizeof(RemoteRange), alignof(RemoteRange),
              Layout.Ranges) ||
      !Append(R.RequirementCount, sizeof(RemoteRequirement),
              alignof(RemoteRequirement), Layout.Requirements) ||
      !Append(R.StaticHeapIndexCount, sizeof(std::uint32_t),
              alignof(std::uint32_t), Layout.Indices) ||
      !Append(R.MetadataSize, 1, 1, Layout.Metadata))
    return E_OUTOFMEMORY;
  return S_OK;
}

bool feme::warp::transport::validStageReflection(
    const RetainedReflection &R,
    llvm::MutableArrayRef<feme::SignatureElementView> Scratch,
    llvm::MutableArrayRef<std::uint32_t> ElementIDs) {
  auto ValidSpan = [&](MetadataSpan Span) {
    return Span.Offset <= R.MetadataSize &&
           Span.Size <= R.MetadataSize - Span.Offset;
  };
  bool Compute = R.Stage == unsigned(feme::ShaderStage::Compute);
  bool Bindings = R.Stage == unsigned(feme::ShaderStage::Compute) ||
                  R.Stage == unsigned(feme::ShaderStage::Vertex) ||
                  R.Stage == unsigned(feme::ShaderStage::Hull) ||
                  R.Stage == unsigned(feme::ShaderStage::Domain) ||
                  R.Stage == unsigned(feme::ShaderStage::Geometry) ||
                  R.Stage == unsigned(feme::ShaderStage::Fragment) ||
                  R.Stage == unsigned(feme::ShaderStage::Mesh) ||
                  R.Stage == unsigned(feme::ShaderStage::Amplification) ||
                  (R.Stage < unsigned(feme::ShaderStage::NumStages) &&
                   R.Stage != unsigned(feme::ShaderStage::Library) &&
                   feme::isRayTracingStage(feme::ShaderStage(R.Stage)));
  if ((R.Stage > unsigned(feme::ShaderStage::Mesh) && !Bindings) ||
      R.RequiresInvocationMutex || (!Bindings && R.RequirementCount) ||
      R.RangeCount != R.Ranges.size() ||
      R.RequirementCount != R.Requirements.size() ||
      R.StaticHeapIndexCount != R.StaticHeapIndices.size() ||
      R.MetadataSize != R.Metadata.size() || !ValidSpan(R.EntryName) ||
      !R.EntryName.Size || !ValidSpan(R.Signature) || R.UsesSamplerHeap > 1 ||
      R.UsesNativeImageOrSamplerHeap > 1 || (R.SideEffectFlags & ~0x3fu) ||
      R.RootConstantMinOffset > R.RootConstantSize || !R.SharedAlignment ||
      (R.SharedAlignment & (R.SharedAlignment - 1)))
    return false;
  auto Signature = R.Metadata.slice(R.Signature.Offset, R.Signature.Size);
  feme::SignatureReader Header(Signature);
  llvm::ArrayRef<feme::SignatureElementView> Elements;
  // Compute system values live in the frame ABI, not user I/O elements.
  if ((Compute && R.Signature.Size != 2 * sizeof(std::uint32_t)) ||
      !Header.valid() || Header.size() != R.SignatureElementCount ||
      !feme::readSignatureView(Signature, Scratch, Elements) ||
      !feme::verifySignatureView(Elements, ElementIDs) ||
      !std::is_sorted(R.StaticHeapIndices.begin(), R.StaticHeapIndices.end()) ||
      std::adjacent_find(R.StaticHeapIndices.begin(),
                         R.StaticHeapIndices.end()) !=
          R.StaticHeapIndices.end())
    return false;
  constexpr std::uint64_t RegisterEnd = std::uint64_t(UINT32_MAX) + 1;
  auto End = [&](std::uint32_t Register, std::uint32_t Count) {
    return Count == UINT32_MAX ? RegisterEnd : std::uint64_t(Register) + Count;
  };
  for (const auto &Q : R.Requirements) {
    if (!ValidSpan(Q.Function) || !Q.Function.Size || Q.Class > 3 || !Q.Count ||
        Q.IsRawBuffer > 1 || (Q.RequiredRootFlags & ~0xfffu) ||
        (Q.SamplerMode != UINT32_MAX && Q.SamplerMode > 1) || Q.HeapClass > 2 ||
        (Q.BufferKind != UINT32_MAX && Q.BufferKind > 3) ||
        Q.ComponentType > 3 || End(Q.Register, Q.Count) > RegisterEnd)
      return false;
    if (Q.RequiredRootFlags)
      continue;
    if ((Q.HeapClass == 2) != (Q.Class == 3) ||
        (Q.HeapClass == 1 && (!Q.ImageKind || Q.Class > 1)) ||
        (Q.HeapClass != 1 && Q.ImageKind) ||
        (Q.HeapClass == 0 ? Q.BufferKind == UINT32_MAX
                          : Q.BufferKind != UINT32_MAX) ||
        (Q.Class == 3 ? Q.SamplerMode == UINT32_MAX
                      : Q.SamplerMode != UINT32_MAX))
      return false;
  }
  if (!std::is_sorted(R.Requirements.begin(), R.Requirements.end(),
                      requirementLess))
    return false;
  std::array<std::uint64_t, 4> RegisterEnds{};
  std::array<std::uint64_t, 3> HeapEnds{};
  std::size_t Requirement = 0;
  for (std::size_t I = 0; I < R.Ranges.size(); ++I) {
    const auto &Range = R.Ranges[I];
    bool Variable = Range.Count == UINT32_MAX;
    if (Range.Class > 2 || !Range.Count || Range.Namespace > 3 ||
        (Range.Class == 2 ? Range.Namespace != 0 : Range.Namespace == 0) ||
        (Range.Class == 1 && Range.Namespace == 3) ||
        End(Range.Register, Range.Count) > RegisterEnd ||
        (Variable ? Range.HeapBase != I
                  : (Range.HeapBase != HeapEnds[Range.Class] ||
                     Range.HeapBase > R.HeapSize[Range.Class] ||
                     Range.Count > R.HeapSize[Range.Class] - Range.HeapBase)))
      return false;
    if (I && !(bindingKey(R.Ranges[I - 1]) < bindingKey(Range)))
      return false;
    if (!I || R.Ranges[I - 1].Space != Range.Space)
      RegisterEnds.fill(0);
    if (Range.Register < RegisterEnds[Range.Namespace])
      return false;
    RegisterEnds[Range.Namespace] = End(Range.Register, Range.Count);
    if (!Variable)
      HeapEnds[Range.Class] += Range.Count;
    while (Requirement < R.Requirements.size() &&
           bindingKey(R.Requirements[Requirement]) < bindingKey(Range))
      ++Requirement;
    bool Matched = false;
    while (Requirement < R.Requirements.size() &&
           bindingKey(R.Requirements[Requirement]) == bindingKey(Range)) {
      const auto &Q = R.Requirements[Requirement++];
      Matched |= !Q.RequiredRootFlags && Q.HeapClass == Range.Class &&
                 Q.Count == Range.Count;
    }
    if (Bindings && !Matched)
      return false;
  }
  return std::equal(HeapEnds.begin(), HeapEnds.end(), R.HeapSize);
}

bool feme::warp::transport::validComputeReflection(
    const RetainedReflection &R) {
  return R.Stage == unsigned(feme::ShaderStage::Compute) &&
         validStageReflection(R, {}, {});
}
