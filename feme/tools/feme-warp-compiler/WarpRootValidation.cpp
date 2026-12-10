//===- WarpRootValidation.cpp - Root validation ------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "WarpRootValidation.h"
#include "llvm/Support/raw_ostream.h"

bool feme::warp::isValidNormalizedRootInput(
    const FeMeWarpRootSignatureView *Root) {
  std::uint32_t KnownFlags = 0;
#define ROOT_SIGNATURE_FLAG(Value, Name) KnownFlags |= Value;
#include "llvm/BinaryFormat/DXContainerConstants.def"
  return Root && Root->Size == sizeof(*Root) && !(Root->Flags & ~KnownFlags) &&
         (!Root->BindingCount || Root->GetBinding) &&
         (!Root->StaticSamplerCount || Root->GetStaticSampler);
}

std::int32_t feme::warp::validateNormalizedComputeRoot(
    const FeMeWarpRootSignatureView *Root, size_t RequirementCount,
    llvm::function_ref<dxil::ShaderRootBinding(size_t)> GetRequirement) {
  constexpr std::int32_t InvalidArgument =
      static_cast<std::int32_t>(0x80070057u);
  if (!isValidNormalizedRootInput(Root)) {
    llvm::errs() << "FeMe WARP root signature: invalid normalized input\n";
    return InvalidArgument;
  }
  using namespace feme::dxil;
  struct Projection {
    const FeMeWarpRootSignatureView &Root;
    mutable std::int32_t Result = 0;

    bool binding(std::uint32_t Index, VisibleRootBinding &Output) const {
      if (Result)
        return false;
      FeMeWarpRootBinding Input;
      Result = Root.GetBinding(Root.Context, Index, &Input);
      if (Result > 0)
        Result = InvalidArgument;
      if (Result)
        return false;
      bool Table = Input.Kind == 0;
      std::uint32_t ExpectedNamespace = Input.Kind == 3   ? 1
                                        : Input.Kind == 4 ? 2
                                                          : 3;
      if (Input.Size != sizeof(Input) || Input.Namespace < 1 ||
          Input.Namespace > 4 || Input.Kind > 4 ||
          (!Table &&
           (Input.Count != 1 || Input.Namespace != ExpectedNamespace)) ||
          !Input.Count ||
          (Input.Count != UINT32_MAX &&
           std::uint64_t(Input.Register) + Input.Count >
               (std::uint64_t(1) << 32)) ||
          !llvm::dxbc::isValidShaderVisibility(Input.Visibility)) {
        Result = InvalidArgument;
        return false;
      }
      Output = {{static_cast<llvm::dxil::ResourceClass>(Input.Namespace - 1),
                 Input.Space, Input.Register, Input.Count},
                static_cast<llvm::dxbc::RootParameterType>(Input.Kind),
                static_cast<llvm::dxbc::ShaderVisibility>(Input.Visibility)};
      return true;
    }

    RootStaticSamplerView sampler(std::uint32_t Index) const {
      if (Result)
        return {};
      FeMeWarpRootStaticSampler Input;
      Result = Root.GetStaticSampler(Root.Context, Index, &Input);
      if (Result > 0)
        Result = InvalidArgument;
      if (Result)
        return {};
      if (Input.Size != sizeof(Input) ||
          !llvm::dxbc::isValidShaderVisibility(Input.Visibility) ||
          !llvm::dxbc::isValidSamplerFilter(Input.Filter)) {
        Result = InvalidArgument;
        return {};
      }
      return {Input.Space, Input.Register, Input.Filter,
              static_cast<llvm::dxbc::ShaderVisibility>(Input.Visibility)};
    }
  } State{*Root};
  VisibleRootBinding Checked{};
  for (std::uint32_t I = 0; I < Root->BindingCount; ++I)
    if (!State.binding(I, Checked))
      break;
  for (std::uint32_t I = 0; !State.Result && I < Root->StaticSamplerCount; ++I)
    State.sampler(I);
  RootBindingPlanView View{
      Root->Flags, &State,
      [](const void *Context, RootBindingPlanView::Cursor &Position,
         VisibleRootBinding &Output) {
        const auto &State = *static_cast<const Projection *>(Context);
        if (Position.Binding == State.Root.BindingCount)
          return false;
        return State.binding(static_cast<std::uint32_t>(Position.Binding++),
                             Output);
      },
      Root->StaticSamplerCount,
      [](const void *Context, size_t Index) {
        const auto &State = *static_cast<const Projection *>(Context);
        return State.sampler(static_cast<std::uint32_t>(Index));
      }};
  for (size_t Index = 0; Index < RequirementCount; ++Index) {
    if (State.Result)
      break;
    const auto Requirement = GetRequirement(Index);
    auto Failure =
        View.checkShaderBinding(Requirement, llvm::dxbc::ShaderVisibility::All);
    if (State.Result)
      break;
    if (Failure) {
      llvm::errs() << "FeMe WARP root signature: normalized binding failure="
                   << static_cast<unsigned>(Failure.Kind)
                   << " requirement=" << Index
                   << " class=" << static_cast<unsigned>(Requirement.Class)
                   << " space=" << Requirement.Space
                   << " register=" << Requirement.Register
                   << " count=" << Requirement.Count
                   << " uncovered=" << Failure.Cursor
                   << " filter=" << Failure.Filter
                   << " mode=" << Failure.SamplerMode
                   << " required-flags=" << Requirement.RequiredRootFlags
                   << " flags=" << Root->Flags << "\n";
      return InvalidArgument;
    }
  }
  if (State.Result)
    llvm::errs() << "FeMe WARP root signature: normalized reader failure="
                 << State.Result << "\n";
  return State.Result;
}
