//===- RootSignatureView.cpp - Borrowed serialized root layouts
//-------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Transforms/DXIL/RootSignatureView.h"
#include "llvm/ADT/bit.h"
#include "llvm/Support/Endian.h"

#include <cassert>
#include <cstring>

using namespace llvm;
using namespace feme::dxil;
using llvm::dxil::ResourceClass;

namespace {

constexpr uint32_t HeaderSize = 24;
constexpr uint32_t ParameterSize = 12;
constexpr uint32_t Unbounded = UINT32_MAX;

bool validDataFlags(uint32_t Flags) {
  auto Data = Flags & 0xe;
  return !Data || has_single_bit(Data);
}

bool visibilityOverlaps(dxbc::ShaderVisibility A, dxbc::ShaderVisibility B) {
  return A == dxbc::ShaderVisibility::All || B == dxbc::ShaderVisibility::All ||
         A == B;
}

uint64_t endRegister(const RootBinding &Binding) {
  return Binding.Count == Unbounded
             ? uint64_t(1) << 32
             : uint64_t(Binding.Register) + Binding.Count;
}

uint64_t endOffset(const RootBinding &Binding) {
  return Binding.Count == Unbounded
             ? Unbounded
             : uint64_t(Binding.TableOffset) + Binding.Count;
}

bool overlaps(uint64_t A, uint64_t AEnd, uint64_t B, uint64_t BEnd) {
  return A < BEnd && B < AEnd;
}

bool bindingOverlaps(const RootBinding &A, const RootBinding &B) {
  return A.Class == B.Class && A.Space == B.Space &&
         overlaps(A.Register, endRegister(A), B.Register, endRegister(B));
}

} // namespace

uint32_t RootSignatureView::word(size_t Offset) const {
  assert(Offset <= Bytes.size() && Bytes.size() - Offset >= 4);
  return support::endian::read32le(Bytes.data() + Offset);
}

bool RootSignatureView::inBounds(uint32_t Offset, uint64_t Size) const {
  return Offset >= HeaderSize && Offset <= Bytes.size() &&
         Size <= Bytes.size() - Offset;
}

uint32_t RootSignatureView::parameterOffset(size_t Index) const {
  assert(Index < getParameterCount());
  return word(word(8) + Index * ParameterSize + 8);
}

RootParameterView RootSignatureView::getParameter(size_t Index) const {
  assert(Index < getParameterCount());
  auto Header = word(8) + Index * ParameterSize;
  auto Kind = static_cast<dxbc::RootParameterType>(word(Header));
  auto Visibility = static_cast<dxbc::ShaderVisibility>(word(Header + 4));
  auto Offset = parameterOffset(Index);
  bool Constants = Kind == dxbc::RootParameterType::Constants32Bit;
  bool Table = Kind == dxbc::RootParameterType::DescriptorTable;
  return {Kind, Visibility, Constants ? word(Offset + 8) : 0,
          Table ? word(Offset) : 1};
}

RootBinding RootSignatureView::getBinding(size_t Parameter,
                                          size_t Binding) const {
  uint64_t NextOffset = 0;
  for (size_t I = 0;; ++I) {
    auto Result = readBinding(Parameter, I, NextOffset);
    if (I == Binding)
      return Result;
  }
}

RootBinding RootSignatureView::readBinding(size_t Parameter, size_t Binding,
                                           uint64_t &NextOffset) const {
  auto P = getParameter(Parameter);
  assert(Binding < P.BindingCount);
  auto Offset = parameterOffset(Parameter);
  if (P.Kind != dxbc::RootParameterType::DescriptorTable) {
    auto Class = P.Kind == dxbc::RootParameterType::Constants32Bit ||
                         P.Kind == dxbc::RootParameterType::CBV
                     ? ResourceClass::CBuffer
                 : P.Kind == dxbc::RootParameterType::SRV ? ResourceClass::SRV
                                                          : ResourceClass::UAV;
    auto Flags =
        P.Kind != dxbc::RootParameterType::Constants32Bit && getVersion() == 2
            ? word(Offset + 8)
            : 0;
    return {Class, word(Offset + 4), word(Offset), 1, 0, Flags};
  }
  auto RangeOffset = word(Offset + 4);
  auto Stride = getVersion() == 1 ? 20u : 24u;
  auto Row = RangeOffset + Binding * Stride;
  auto Count = word(Row + 4);
  uint64_t TableOffset = word(Row + Stride - 4);
  if (TableOffset == Unbounded)
    TableOffset = NextOffset;
  NextOffset = Count == Unbounded ? Unbounded : TableOffset + Count;
  return {static_cast<ResourceClass>(word(Row)),
          word(Row + 12),
          word(Row + 8),
          Count,
          static_cast<uint32_t>(TableOffset),
          getVersion() == 1 ? 0 : word(Row + 16)};
}

dxbc::RTS0::v1::StaticSampler
RootSignatureView::getStaticSampler(size_t Index) const {
  assert(Index < getStaticSamplerCount());
  dxbc::RTS0::v1::StaticSampler Result;
  std::memcpy(&Result, Bytes.data() + word(16) + Index * sizeof(Result),
              sizeof(Result));
  if (sys::IsBigEndianHost)
    Result.swapBytes();
  return Result;
}

RootSignatureViewFailure RootSignatureView::parse(ArrayRef<uint8_t> Bytes,
                                                  RootSignatureView &Output) {
  Output = {};
  RootSignatureView V;
  V.Bytes = Bytes;
  if (Bytes.size() < HeaderSize)
    return {"insufficient space for root signature header"};
  if (V.getVersion() != 1 && V.getVersion() != 2)
    return {"only versions 1.0 and 1.1 are supported"};
  auto ArrayInBounds = [&](uint32_t Offset, uint32_t Count, uint32_t Stride) {
    return !Count || V.inBounds(Offset, uint64_t(Count) * Stride);
  };
  if (!ArrayInBounds(V.word(8), V.getParameterCount(), ParameterSize) ||
      !ArrayInBounds(V.word(16), V.getStaticSamplerCount(),
                     sizeof(dxbc::RTS0::v1::StaticSampler)))
    return {"root signature array out of bounds"};
  for (size_t I = 0; I < V.getParameterCount(); ++I) {
    auto Kind = V.word(V.word(8) + I * ParameterSize);
    if (!dxbc::isValidParameterType(Kind))
      return {"invalid parameter type"};
    auto Offset = V.parameterOffset(I);
    uint32_t Size =
        Kind == uint32_t(dxbc::RootParameterType::Constants32Bit) ||
                (V.getVersion() == 2 &&
                 Kind != uint32_t(dxbc::RootParameterType::DescriptorTable))
            ? 12
            : 8;
    if (!V.inBounds(Offset, Size))
      return {"root parameter out of bounds"};
    if (Kind == uint32_t(dxbc::RootParameterType::DescriptorTable) &&
        !ArrayInBounds(V.word(Offset + 4), V.word(Offset),
                       V.getVersion() == 1 ? 20 : 24))
      return {"descriptor ranges out of bounds"};
  }

  uint32_t KnownFlags = 0;
#define ROOT_SIGNATURE_FLAG(Value, Name) KnownFlags |= Value;
#include "llvm/BinaryFormat/DXContainerConstants.def"
  if (V.getFlags() & ~KnownFlags)
    return {"unknown root flags"};
  uint64_t Cost = 0;
  for (size_t I = 0; I < V.getParameterCount(); ++I) {
    auto P = V.getParameter(I);
    if (!dxbc::isValidShaderVisibility(uint32_t(P.Visibility)))
      return {"unknown shader visibility"};
    if (P.Kind == dxbc::RootParameterType::Constants32Bit) {
      if (!P.ConstantCount)
        return {"root constants must be nonempty"};
      Cost += P.ConstantCount;
    } else if (P.Kind == dxbc::RootParameterType::DescriptorTable) {
      if (!P.BindingCount)
        return {"descriptor tables must be nonempty"};
      ++Cost;
    } else {
      auto B = V.getBinding(I, 0);
      if (!dxbc::isValidRootDesciptorFlags(B.Flags) || !validDataFlags(B.Flags))
        return {"invalid root descriptor flags"};
      Cost += 2;
    }
    uint64_t NextOffset = 0;
    for (size_t J = 0; J < P.BindingCount; ++J) {
      auto B = V.readBinding(I, J, NextOffset);
      if (P.Kind == dxbc::RootParameterType::DescriptorTable) {
        if (!dxbc::isValidRangeType(uint32_t(B.Class)) || !B.Count)
          return {"invalid descriptor range type or count"};
        if (!dxbc::isValidDescriptorRangeFlags(B.Flags) ||
            !validDataFlags(B.Flags) ||
            ((B.Flags & 1) && (B.Flags & 0x10000)) ||
            (B.Class == ResourceClass::Sampler && (B.Flags & ~1u)))
          return {"invalid descriptor range flags"};
        // getBinding resolves APPEND; UINT32_MAX itself is never an offset.
        if (B.TableOffset == Unbounded)
          return {"APPEND offset follows an unbounded or overflowing range"};
        if (endRegister(B) > (uint64_t(1) << 32))
          return {"descriptor register range overflows"};
        if (endOffset(B) > Unbounded)
          return {"descriptor table offset overflows"};
        uint64_t OtherOffset = 0;
        for (size_t K = 0; K < J; ++K) {
          auto Other = V.readBinding(I, K, OtherOffset);
          if ((Other.Class == ResourceClass::Sampler) !=
              (B.Class == ResourceClass::Sampler))
            return {"sampler and resource ranges share a table"};
          if (Other.Class != B.Class &&
              overlaps(B.TableOffset, endOffset(B), Other.TableOffset,
                       endOffset(Other)))
            return {"descriptor table offsets overlap"};
        }
      }
    }
    if (Cost > 64)
      return {"root arguments exceed 64 DWORDs"};
    NextOffset = 0;
    for (size_t J = 0; J < P.BindingCount; ++J) {
      auto B = V.readBinding(I, J, NextOffset);
      for (size_t K = 0; K <= I; ++K) {
        auto OtherP = V.getParameter(K);
        if (!visibilityOverlaps(P.Visibility, OtherP.Visibility))
          continue;
        auto Count = K == I ? J : OtherP.BindingCount;
        uint64_t OtherOffset = 0;
        for (size_t L = 0; L < Count; ++L)
          if (bindingOverlaps(B, V.readBinding(K, L, OtherOffset)))
            return {"shader register bindings overlap"};
      }
    }
  }
  for (size_t I = 0; I < V.getStaticSamplerCount(); ++I) {
    auto S = V.getStaticSampler(I);
    if (!dxbc::isValidShaderVisibility(S.ShaderVisibility) ||
        !dxbc::isValidSamplerFilter(S.Filter) ||
        !dxbc::isValidAddress(S.AddressU) ||
        !dxbc::isValidAddress(S.AddressV) ||
        !dxbc::isValidAddress(S.AddressW) ||
        !dxbc::isValidComparisonFunc(S.ComparisonFunc) ||
        !dxbc::isValidBorderColor(S.BorderColor))
      return {"invalid static sampler enum"};
    auto Visibility = static_cast<dxbc::ShaderVisibility>(S.ShaderVisibility);
    RootBinding B{ResourceClass::Sampler, S.RegisterSpace, S.ShaderRegister, 1};
    for (size_t J = 0; J < V.getParameterCount(); ++J) {
      auto P = V.getParameter(J);
      uint64_t NextOffset = 0;
      if (visibilityOverlaps(Visibility, P.Visibility))
        for (size_t K = 0; K < P.BindingCount; ++K)
          if (bindingOverlaps(B, V.readBinding(J, K, NextOffset)))
            return {"static sampler overlaps a descriptor range"};
    }
    for (size_t J = 0; J < I; ++J) {
      auto Other = V.getStaticSampler(J);
      if (Other.ShaderRegister == S.ShaderRegister &&
          Other.RegisterSpace == S.RegisterSpace &&
          visibilityOverlaps(Visibility, static_cast<dxbc::ShaderVisibility>(
                                             Other.ShaderVisibility)))
        return {"static sampler bindings overlap"};
    }
  }
  V.DWORDCost = static_cast<uint32_t>(Cost);
  Output = V;
  return {};
}

RootBindingPlanView RootSignatureView::getView() const {
  return {getFlags(), this,
          [](const void *Context, RootBindingPlanView::Cursor &Position,
             VisibleRootBinding &Result) {
            const auto &V = *static_cast<const RootSignatureView *>(Context);
            while (Position.Parameter < V.getParameterCount()) {
              auto P = V.getParameter(Position.Parameter);
              if (Position.Binding < P.BindingCount) {
                Result = {V.readBinding(Position.Parameter, Position.Binding++,
                                        Position.TableOffset),
                          P.Kind, P.Visibility};
                return true;
              }
              ++Position.Parameter;
              Position.Binding = 0;
              Position.TableOffset = 0;
            }
            return false;
          },
          getStaticSamplerCount(),
          [](const void *Context, size_t Index) {
            auto S = static_cast<const RootSignatureView *>(Context)
                         ->getStaticSampler(Index);
            return RootStaticSamplerView{
                S.RegisterSpace, S.ShaderRegister, S.Filter,
                static_cast<dxbc::ShaderVisibility>(S.ShaderVisibility)};
          }};
}
