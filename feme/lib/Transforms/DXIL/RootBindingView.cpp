//===- RootBindingView.cpp - Borrowed DirectX binding validation
//------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Transforms/DXIL/RootBindingView.h"

#include <algorithm>
#include <cassert>

using namespace feme::dxil;
using llvm::dxbc::RootParameterType;
using llvm::dxbc::ShaderVisibility;
using llvm::dxil::ResourceClass;

namespace {

uint64_t endRegister(const RootBinding &Binding) {
  return Binding.Count == UINT32_MAX
             ? uint64_t(1) << 32
             : uint64_t(Binding.Register) + Binding.Count;
}

bool visible(ShaderVisibility Visibility, ShaderVisibility Stage) {
  return Visibility == ShaderVisibility::All || Visibility == Stage;
}

bool matches(const RootBinding &Binding, ResourceClass Class, uint32_t Space,
             uint32_t Register) {
  return Binding.Class == Class && Binding.Space == Space &&
         Binding.Register <= Register && Register < endRegister(Binding);
}

} // namespace

std::optional<VisibleRootBinding>
RootBindingPlanView::findBinding(ResourceClass Class, uint32_t Space,
                                 uint32_t Register,
                                 ShaderVisibility Stage) const {
  Cursor Position;
  VisibleRootBinding Current;
  while (NextBinding && NextBinding(Context, Position, Current))
    if (visible(Current.Visibility, Stage) &&
        matches(Current.Binding, Class, Space, Register))
      return Current;
  return std::nullopt;
}

std::optional<RootStaticSamplerView>
RootBindingPlanView::findStaticSampler(uint32_t Space, uint32_t Register,
                                       ShaderVisibility Stage) const {
  assert((!StaticSamplerCount || GetStaticSampler) && "missing sampler reader");
  for (size_t I = 0; I < StaticSamplerCount; ++I) {
    auto Sampler = GetStaticSampler(Context, I);
    if (Sampler.Space == Space && Sampler.Register == Register &&
        visible(Sampler.Visibility, Stage))
      return Sampler;
  }
  return std::nullopt;
}

RootBindingFailure
RootBindingPlanView::checkBindingCoverage(ResourceClass Class, uint32_t Space,
                                          uint32_t Register, uint32_t Count,
                                          ShaderVisibility Stage) const {
  using Kind = RootBindingFailureKind;
  if (uint32_t(Class) > uint32_t(ResourceClass::LastEntry) ||
      !llvm::dxbc::isValidShaderVisibility(uint32_t(Stage)) || !Count)
    return {Kind::InvalidBinding};
  uint64_t RequiredEnd =
      Count == UINT32_MAX ? uint64_t(1) << 32 : uint64_t(Register) + Count;
  if (RequiredEnd > (uint64_t(1) << 32))
    return {Kind::RegisterOverflow};
  uint64_t Uncovered = Register;
  Cursor Position;
  VisibleRootBinding Current;
  while (NextBinding && NextBinding(Context, Position, Current)) {
    if (!visible(Current.Visibility, Stage) ||
        !matches(Current.Binding, Class, Space, Register))
      continue;
    uint64_t End = endRegister(Current.Binding);
    // Like the runtime, an unbounded shader array needs only its base
    // register bound; any root parameter kind may supply it.
    if (End >= RequiredEnd || Count == UINT32_MAX)
      return {};
    Uncovered = std::max(Uncovered, End);
  }
  if (Class == ResourceClass::Sampler)
    if (auto Sampler = findStaticSampler(Space, Register, Stage)) {
      if (Count == 1 || Count == UINT32_MAX)
        return {};
      Uncovered = std::max(Uncovered, uint64_t(Sampler->Register) + 1);
    }
  return {Kind::Uncovered, Uncovered};
}

RootBindingFailure
RootBindingPlanView::checkShaderBinding(const ShaderRootBinding &Requirement,
                                        ShaderVisibility Stage) const {
  using Kind = RootBindingFailureKind;
  if (!llvm::dxbc::isValidShaderVisibility(uint32_t(Stage)))
    return {Kind::InvalidVisibility};
  if (Requirement.RequiredRootFlags)
    return Flags & Requirement.RequiredRootFlags
               ? RootBindingFailure{}
               : RootBindingFailure{Kind::MissingRootFlags};
  auto Class = Requirement.Class;
  if (Class == ResourceClass::Sampler && !Requirement.SamplerMode)
    return {Kind::MissingSamplerMode};
  if (auto Failure =
          checkBindingCoverage(Class, Requirement.Space, Requirement.Register,
                               Requirement.Count, Stage))
    return Failure;
  if (Class == ResourceClass::Sampler)
    if (auto Sampler =
            findStaticSampler(Requirement.Space, Requirement.Register, Stage)) {
      bool Comparison = (Sampler->Filter & 0x180) == 0x80;
      uint32_t Mode = uint32_t(Comparison ? llvm::dxil::SamplerType::Comparison
                                          : llvm::dxil::SamplerType::Default);
      if (Requirement.SamplerMode != Mode)
        return {Kind::SamplerMismatch, 0, Sampler->Filter, Mode};
    }
  if (!Requirement.IsRawBuffer)
    if (auto Matched =
            findBinding(Class, Requirement.Space, Requirement.Register, Stage))
      if (Matched->Kind == RootParameterType::SRV ||
          Matched->Kind == RootParameterType::UAV)
        return {Kind::RootDescriptorMismatch};
  return {};
}
