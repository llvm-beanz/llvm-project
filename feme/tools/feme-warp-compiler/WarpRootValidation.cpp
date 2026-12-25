//===- WarpRootValidation.cpp - Root validation ------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "WarpRootValidation.h"
#include "llvm/Support/raw_ostream.h"

namespace {
constexpr std::int32_t InvalidArgument = static_cast<std::int32_t>(0x80070057u);
}

std::int32_t feme::warp::ComputeBindingRequirementsView::getRequirement(
    std::uint32_t Index, FeMeWarpBindingRequirement *Requirement) const {
  if ((Count && !Get) || !Requirement ||
      Requirement->Size != sizeof(*Requirement)) {
    llvm::errs() << "FeMe WARP bindings: invalid input\n";
    return InvalidArgument;
  }
  if (Index >= Count)
    return 1;
  const auto Binding = Get(Context, Index);
  *Requirement = {
      sizeof(*Requirement), static_cast<std::uint32_t>(Binding.Root.Class) + 1,
      Binding.Root.Space, Binding.Root.Register,
      // Heap-direct-indexing requirements name no register range.
      Binding.Root.RequiredRootFlags ? 0 : Binding.Root.Count,
      Binding.HeapClass, Binding.BufferKind,
      Binding.BufferKind == 1 ? Binding.RootBufferAlignment : 0,
      Binding.ImageKind, Binding.Root.SamplerMode.value_or(UINT32_MAX),
      Binding.ComponentType};
  return 0;
}

std::int32_t
feme::warp::ComputeBindingRequirementsView::validateRootBufferAddress(
    std::uint32_t Namespace, std::uint32_t Space, std::uint32_t Register,
    std::uint64_t Address) const {
  if ((Count && !Get) || Namespace < 1 || Namespace > 3) {
    llvm::errs() << "FeMe WARP root buffer: invalid input\n";
    return InvalidArgument;
  }
  if (Address % (Namespace == 3 ? 256 : 4)) {
    llvm::errs() << "FeMe WARP root buffer: invalid base alignment\n";
    return InvalidArgument;
  }
  for (size_t Index = 0; Index < Count; ++Index) {
    const auto Binding = Get(Context, Index);
    if (static_cast<std::uint32_t>(Binding.Root.Class) + 1 != Namespace ||
        Binding.Root.Space != Space || Register < Binding.Root.Register ||
        std::uint64_t{Register} >=
            std::uint64_t{Binding.Root.Register} + Binding.Root.Count)
      continue;
    // Root descriptors are raw GPUVAs: like stock WARP, a structured root
    // view addresses element I at Address + I * Stride with no requirement
    // that Address itself be a multiple of the stride.
    std::uint32_t Alignment = Binding.RootBufferAlignment;
    if (!Alignment || (Namespace != 3 && (Alignment % 4 || Alignment > 2048))) {
      llvm::errs() << "FeMe WARP root buffer: incompatible element stride\n";
      return InvalidArgument;
    }
  }
  return 0;
}

std::int32_t feme::warp::ComputeBindingRequirementsView::validateRoot(
    const FeMeWarpRootSignatureView *Root,
    llvm::dxbc::ShaderVisibility Stage) const {
  if (Count && !Get) {
    llvm::errs() << "FeMe WARP root signature: invalid requirement reader\n";
    return InvalidArgument;
  }
  return validateNormalizedComputeRoot(
      Root, Count, [this](size_t Index) { return Get(Context, Index).Root; },
      Stage);
}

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
    llvm::function_ref<dxil::ShaderRootBinding(size_t)> GetRequirement,
    llvm::dxbc::ShaderVisibility Stage) {
  constexpr std::int32_t InvalidArgument =
      static_cast<std::int32_t>(0x80070057u);
  if (!isValidNormalizedRootInput(Root) ||
      (Stage != llvm::dxbc::ShaderVisibility::All &&
       Stage != llvm::dxbc::ShaderVisibility::Vertex &&
       Stage != llvm::dxbc::ShaderVisibility::Hull &&
       Stage != llvm::dxbc::ShaderVisibility::Domain &&
       Stage != llvm::dxbc::ShaderVisibility::Geometry &&
       Stage != llvm::dxbc::ShaderVisibility::Pixel &&
       Stage != llvm::dxbc::ShaderVisibility::Amplification &&
       Stage != llvm::dxbc::ShaderVisibility::Mesh)) {
    llvm::errs() << "FeMe WARP root signature: invalid normalized input\n";
    return InvalidArgument;
  }
  std::uint32_t Deny =
      Stage == llvm::dxbc::ShaderVisibility::Vertex
          ? uint32_t(llvm::dxbc::RootFlags::DenyVertexShaderRootAccess)
      : Stage == llvm::dxbc::ShaderVisibility::Pixel
          ? uint32_t(llvm::dxbc::RootFlags::DenyPixelShaderRootAccess)
      : Stage == llvm::dxbc::ShaderVisibility::Geometry
          ? uint32_t(llvm::dxbc::RootFlags::DenyGeometryShaderRootAccess)
      : Stage == llvm::dxbc::ShaderVisibility::Hull
          ? uint32_t(llvm::dxbc::RootFlags::DenyHullShaderRootAccess)
      : Stage == llvm::dxbc::ShaderVisibility::Domain
          ? uint32_t(llvm::dxbc::RootFlags::DenyDomainShaderRootAccess)
      : Stage == llvm::dxbc::ShaderVisibility::Amplification
          ? uint32_t(llvm::dxbc::RootFlags::DenyAmplificationShaderRootAccess)
      : Stage == llvm::dxbc::ShaderVisibility::Mesh
          ? uint32_t(llvm::dxbc::RootFlags::DenyMeshShaderRootAccess)
          : 0;
  if (RequirementCount && (Root->Flags & Deny)) {
    llvm::errs() << "FeMe WARP root signature: stage root access denied\n";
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
    auto Failure = View.checkShaderBinding(Requirement, Stage);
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
                   << " stage=" << static_cast<unsigned>(Stage)
                   << " flags=" << Root->Flags << "\n";
      return InvalidArgument;
    }
  }
  if (State.Result)
    llvm::errs() << "FeMe WARP root signature: normalized reader failure="
                 << State.Result << "\n";
  return State.Result;
}
