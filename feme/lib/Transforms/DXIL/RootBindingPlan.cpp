//===- RootBindingPlan.cpp - Checked DirectX root layouts ----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Transforms/DXIL/RootBindingPlan.h"
#include "feme/Core/ShaderStage.h"
#include "feme/Transforms/DXIL/RootSignatureView.h"
#include "feme/Transforms/DXIL/SignatureImport.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Analysis/DXILResource.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicsDirectX.h"
#include "llvm/IR/Module.h"
#include "llvm/Object/DXContainer.h"
#include "llvm/Support/MemoryBufferRef.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>

using namespace llvm;
using namespace feme::dxil;
using llvm::dxil::ResourceClass;

namespace {

constexpr uint32_t Unbounded = UINT32_MAX;

Error invalid(const Twine &Message) {
  return createStringError(inconvertibleErrorCode(),
                           "invalid root signature: " + Message);
}

Expected<std::optional<StringRef>> getContainerRootSignature(StringRef Input) {
  auto Container =
      object::DXContainer::create(MemoryBufferRef(Input, "root signature"));
  if (!Container)
    return Container.takeError();
  std::optional<StringRef> Root;
  if (Container->getHeader().PartCount)
    for (const auto &Part : *Container)
      if (toStringRef(ArrayRef<uint8_t>(Part.Part.Name)) == "RTS0") {
        if (Root)
          return invalid("duplicate RTS0 parts");
        Root = Part.Data;
      }
  return Root;
}

uint64_t endRegister(const RootBinding &Binding) {
  return Binding.Count == Unbounded
             ? uint64_t(1) << 32
             : uint64_t(Binding.Register) + Binding.Count;
}

StringRef className(ResourceClass Class) {
  switch (Class) {
  case ResourceClass::SRV:
    return "srv";
  case ResourceClass::UAV:
    return "uav";
  case ResourceClass::CBuffer:
    return "cbv";
  case ResourceClass::Sampler:
    return "sampler";
  }
  llvm_unreachable("invalid resource class");
}

Error coverageError(RootBindingFailure Failure, ResourceClass Class,
                    uint32_t Space, uint32_t Register, uint32_t Count,
                    dxbc::ShaderVisibility Stage) {
  switch (Failure.Kind) {
  case RootBindingFailureKind::None:
    return Error::success();
  case RootBindingFailureKind::InvalidBinding:
    return invalid("invalid shader binding class, visibility or empty range");
  case RootBindingFailureKind::RegisterOverflow:
    return invalid("shader binding register range overflows");
  case RootBindingFailureKind::Uncovered:
    return createStringError(
        inconvertibleErrorCode(),
        "root binding mismatch: %s space=%u register=%u count=%u is not "
        "covered "
        "at register=%llu for visibility=%u (one root range must cover the "
        "whole declaration)",
        className(Class).data(), Space, Register, Count,
        static_cast<unsigned long long>(Failure.Cursor), uint32_t(Stage));
  default:
    llvm_unreachable("not a coverage failure");
  }
}

} // namespace

Expected<RootBindingPlan> RootBindingPlan::parse(ArrayRef<uint8_t> Bytes) {
  RootSignatureView View;
  if (auto Failure = RootSignatureView::parse(Bytes, View))
    return invalid(Failure.Message);
  RootBindingPlan Plan;
  Plan.Version = View.getVersion();
  Plan.Flags = View.getFlags();
  Plan.DWORDCost = View.getDWORDCost();
  auto Bindings = View.getView();
  RootBindingPlanView::Cursor Position;
  VisibleRootBinding Binding;
  Plan.Parameters.reserve(View.getParameterCount());
  for (size_t I = 0; I < View.getParameterCount(); ++I) {
    auto P = View.getParameter(I);
    RootParameter Parameter{P.Kind, P.Visibility, P.ConstantCount, {}};
    Parameter.Bindings.reserve(P.BindingCount);
    for (size_t J = 0; J < P.BindingCount; ++J) {
      bool Found = Bindings.NextBinding(Bindings.Context, Position, Binding);
      assert(Found && "validated root binding must exist");
      (void)Found;
      Parameter.Bindings.push_back(Binding.Binding);
    }
    Plan.Parameters.push_back(std::move(Parameter));
  }
  Plan.StaticSamplers.reserve(View.getStaticSamplerCount());
  for (size_t I = 0; I < View.getStaticSamplerCount(); ++I)
    Plan.StaticSamplers.push_back(View.getStaticSampler(I));
  return Plan;
}

Expected<RootBindingPlan> RootBindingPlan::read(StringRef Input) {
  if (!Input.starts_with("DXBC"))
    return parse(arrayRefFromStringRef(Input));
  auto Root = getContainerRootSignature(Input);
  if (!Root)
    return Root.takeError();
  if (!*Root)
    return invalid("container has no RTS0 part");
  return parse(arrayRefFromStringRef(**Root));
}

const RootBinding *
RootBindingPlan::findBinding(ResourceClass Class, uint32_t Space,
                             uint32_t Register,
                             dxbc::ShaderVisibility Stage) const {
  for (const RootParameter &Parameter : Parameters)
    if (Parameter.Visibility == dxbc::ShaderVisibility::All ||
        Parameter.Visibility == Stage)
      for (const RootBinding &Binding : Parameter.Bindings)
        if (Binding.Class == Class && Binding.Space == Space &&
            Binding.Register <= Register && Register < endRegister(Binding))
          return &Binding;
  return nullptr;
}

RootBindingPlanView RootBindingPlan::getView() const {
  return {Flags, this,
          [](const void *Context, RootBindingPlanView::Cursor &Position,
             VisibleRootBinding &Result) {
            const auto &Plan = *static_cast<const RootBindingPlan *>(Context);
            while (Position.Parameter < Plan.Parameters.size()) {
              const auto &Parameter = Plan.Parameters[Position.Parameter];
              if (Position.Binding < Parameter.Bindings.size()) {
                Result = {Parameter.Bindings[Position.Binding++],
                          Parameter.Kind, Parameter.Visibility};
                return true;
              }
              ++Position.Parameter;
              Position.Binding = 0;
            }
            return false;
          },
          StaticSamplers.size(),
          [](const void *Context, size_t Index) {
            const auto &Sampler = static_cast<const RootBindingPlan *>(Context)
                                      ->StaticSamplers[Index];
            return RootStaticSamplerView{
                Sampler.RegisterSpace, Sampler.ShaderRegister, Sampler.Filter,
                static_cast<dxbc::ShaderVisibility>(Sampler.ShaderVisibility)};
          }};
}

Error RootBindingPlan::checkBindingCoverage(
    ResourceClass Class, uint32_t Space, uint32_t Register, uint32_t Count,
    dxbc::ShaderVisibility Stage) const {
  return coverageError(
      getView().checkBindingCoverage(Class, Space, Register, Count, Stage),
      Class, Space, Register, Count, Stage);
}

Error RootBindingPlan::checkShaderBindings(const Function &Entry,
                                           dxbc::ShaderVisibility Stage) const {
  if (!dxbc::isValidShaderVisibility(uint32_t(Stage)))
    return invalid("invalid shader binding visibility");
  auto Requirements = getShaderBindingRequirements(Entry);
  if (!Requirements)
    return Requirements.takeError();
  return checkShaderBindings(*Requirements, Stage);
}

Expected<ShaderBindingRequirements>
feme::dxil::getShaderBindingRequirements(const Function &Entry) {
  ShaderBindingRequirements Requirements;
  SmallVector<const Function *, 8> Worklist{&Entry};
  SmallPtrSet<const Function *, 8> Seen;
  while (!Worklist.empty()) {
    const Function *F = Worklist.pop_back_val();
    if (!Seen.insert(F).second)
      continue;
    for (const Instruction &I : instructions(F)) {
      const auto *Call = dyn_cast<CallBase>(&I);
      if (!Call)
        continue;
      const auto *Callee = dyn_cast<Function>(
          Call->getCalledOperand()->stripPointerCastsAndAliases());
      if (!Callee)
        return createStringError(
            inconvertibleErrorCode(),
            "cannot validate indirect call in root-signature binding mode "
            "in '%s'",
            F->getName().str().c_str());
      if (!Callee->isDeclaration())
        Worklist.push_back(Callee);
      auto ID = Callee->getIntrinsicID();
      if ((ID != Intrinsic::dx_resource_handlefrombinding &&
           ID != Intrinsic::dx_resource_handlefromheap) ||
          Call->use_empty())
        continue;
      auto *Ty = dyn_cast<TargetExtType>(Call->getType());
      if (!Ty || !isa<llvm::dxil::AnyResourceExtType>(Ty))
        return invalid("unsupported resource type in shader binding");
      uint32_t HeapClass =
          isa<llvm::dxil::SamplerExtType>(Ty) ? 2
          : isa<llvm::dxil::RawBufferExtType, llvm::dxil::TypedBufferExtType,
                llvm::dxil::CBufferExtType>(Ty)
              ? 0
              : 1;
      if (ID == Intrinsic::dx_resource_handlefromheap) {
        bool Sampler = isa<llvm::dxil::SamplerExtType>(Ty);
        auto Required = Sampler ? dxbc::RootFlags::SamplerHeapDirectlyIndexed
                                : dxbc::RootFlags::CBVSRVUAVHeapDirectlyIndexed;
        ShaderBindingRequirement Requirement;
        Requirement.Function = F->getName().str();
        Requirement.HeapClass = HeapClass;
        Requirement.RequiredRootFlags = uint32_t(Required);
        Requirements.push_back(std::move(Requirement));
        continue;
      }
      ResourceClass Class;
      if (isa<llvm::dxil::CBufferExtType>(Ty)) {
        if (Ty->getNumTypeParameters() != 1)
          return invalid("malformed cbuffer shader binding type");
        Class = ResourceClass::CBuffer;
      } else if (isa<llvm::dxil::SamplerExtType>(Ty)) {
        if (!Ty->getNumIntParameters())
          return invalid("malformed sampler shader binding type");
        Class = ResourceClass::Sampler;
      } else if (isa<llvm::dxil::FeedbackTextureExtType>(Ty)) {
        if (Ty->getNumIntParameters() < 2)
          return invalid("malformed feedback shader binding type");
        Class = ResourceClass::UAV;
      } else {
        unsigned RequiredInts = isa<llvm::dxil::RawBufferExtType>(Ty)     ? 2
                                : isa<llvm::dxil::TypedBufferExtType>(Ty) ? 3
                                                                          : 4;
        if (Ty->getNumTypeParameters() != 1 ||
            Ty->getNumIntParameters() < RequiredInts ||
            Ty->getIntParameter(0) > 1)
          return invalid("malformed writable shader binding type");
        Class =
            Ty->getIntParameter(0) ? ResourceClass::UAV : ResourceClass::SRV;
      }
      if (Call->arg_size() < 3)
        return invalid("malformed shader binding operands");
      uint32_t Values[3];
      for (unsigned N = 0; N != 3; ++N) {
        const auto *Value = dyn_cast<ConstantInt>(Call->getArgOperand(N));
        if (!Value || !Value->getType()->isIntegerTy(32))
          return invalid("shader binding space, register and count must be "
                         "constant i32 values");
        Values[N] = Value->getZExtValue();
      }
      ShaderBindingRequirement Requirement;
      Requirement.Function = F->getName().str();
      Requirement.Class = Class;
      Requirement.Space = Values[0];
      Requirement.Register = Values[1];
      Requirement.Count = Values[2];
      Requirement.HeapClass = HeapClass;
      if (isa<llvm::dxil::TypedBufferExtType, llvm::dxil::TextureExtType,
              llvm::dxil::MSTextureExtType>(Ty)) {
        Type *Scalar = Ty->getTypeParameter(0)->getScalarType();
        if (!Scalar->isFloatingPointTy() && !Scalar->isIntegerTy())
          return invalid("unsupported typed shader binding component");
        Requirement.ComponentType = Scalar->isFloatingPointTy() ? 1
                                    : Ty->getIntParameter(2)    ? 3
                                                                : 2;
      }
      if (auto *Texture = dyn_cast<llvm::dxil::TextureExtType>(Ty))
        Requirement.ImageKind = uint32_t(Texture->getDimension());
      else if (auto *Texture = dyn_cast<llvm::dxil::MSTextureExtType>(Ty))
        Requirement.ImageKind = uint32_t(Texture->getDimension());
      else if (auto *Texture = dyn_cast<llvm::dxil::FeedbackTextureExtType>(Ty))
        Requirement.ImageKind = uint32_t(Texture->getDimension());
      if (HeapClass == 0)
        Requirement.BufferKind =
            isa<llvm::dxil::TypedBufferExtType>(Ty) ? 2 : 0;
      Requirement.IsRawBuffer = isa<llvm::dxil::RawBufferExtType>(Ty);
      if (Class == ResourceClass::CBuffer)
        Requirement.RootBufferAlignment = 256;
      if (auto *Raw = dyn_cast<llvm::dxil::RawBufferExtType>(Ty)) {
        Requirement.RootBufferAlignment = 4;
        auto *Element = dyn_cast_if_present<StructType>(Raw->getResourceType());
        if (Element && Element->hasName() &&
            Element->getName() == "feme.dx.RTAccelerationStructure") {
          // A RaytracingAccelerationStructure SRV: one 8-byte GPU address.
          Requirement.BufferKind = 3;
        } else if (Raw->isStructured()) {
          Requirement.BufferKind = 1;
          Type *Element = Raw->getResourceType();
          if (!Element->isSized())
            return invalid("unsized structured root buffer element");
          TypeSize Size =
              F->getParent()->getDataLayout().getTypeStoreSize(Element);
          if (Size.isScalable() || !Size.getFixedValue() ||
              Size.getFixedValue() > UINT32_MAX)
            return invalid("unsupported structured root buffer stride");
          Requirement.RootBufferAlignment =
              static_cast<uint32_t>(Size.getFixedValue());
        }
      }
      if (Class == ResourceClass::Sampler)
        Requirement.SamplerMode = Ty->getIntParameter(0);
      Requirements.push_back(std::move(Requirement));
    }
  }
  return Requirements;
}

Error RootBindingPlan::checkShaderBindings(
    ArrayRef<ShaderBindingRequirement> Requirements,
    dxbc::ShaderVisibility Stage) const {
  if (!dxbc::isValidShaderVisibility(uint32_t(Stage)))
    return invalid("invalid shader binding visibility");
  auto View = getView();
  for (const auto &Requirement : Requirements) {
    auto Failure = View.checkShaderBinding(
        {Requirement.Class, Requirement.Space, Requirement.Register,
         Requirement.Count, Requirement.RequiredRootFlags,
         Requirement.IsRawBuffer, Requirement.SamplerMode},
        Stage);
    auto Class = Requirement.Class;
    switch (Failure.Kind) {
    case RootBindingFailureKind::None:
      break;
    case RootBindingFailureKind::InvalidVisibility:
      return invalid("invalid shader binding visibility");
    case RootBindingFailureKind::MissingRootFlags: {
      bool Sampler = Requirement.RequiredRootFlags ==
                     uint32_t(dxbc::RootFlags::SamplerHeapDirectlyIndexed);
      return createStringError(
          inconvertibleErrorCode(),
          "native %s heap access in '%s' requires root flag %s",
          Sampler ? "sampler" : "resource", Requirement.Function.c_str(),
          Sampler ? "SAMPLER_HEAP_DIRECTLY_INDEXED"
                  : "CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED");
    }
    case RootBindingFailureKind::MissingSamplerMode:
      return invalid("malformed sampler shader binding type");
    case RootBindingFailureKind::InvalidBinding:
    case RootBindingFailureKind::RegisterOverflow:
    case RootBindingFailureKind::Uncovered:
      return createStringError(
          inconvertibleErrorCode(), "in '%s': %s", Requirement.Function.c_str(),
          toString(coverageError(Failure, Class, Requirement.Space,
                                 Requirement.Register, Requirement.Count,
                                 Stage))
              .c_str());
    case RootBindingFailureKind::SamplerMismatch:
      return createStringError(
          inconvertibleErrorCode(),
          "static sampler mismatch: sampler space=%u register=%u in "
          "'%s' declares mode=%u but filter=%u requires mode=%u",
          Requirement.Space, Requirement.Register, Requirement.Function.c_str(),
          *Requirement.SamplerMode, Failure.Filter, Failure.SamplerMode);
    case RootBindingFailureKind::RootDescriptorMismatch:
      return createStringError(
          inconvertibleErrorCode(),
          "root descriptor mismatch: %s space=%u register=%u in '%s' "
          "requires a raw or structured buffer; use a descriptor table "
          "for typed buffers or textures",
          className(Class).data(), Requirement.Space, Requirement.Register,
          Requirement.Function.c_str());
    }
  }
  return Error::success();
}

void RootBindingPlan::print(raw_ostream &OS) const {
  OS << "root-signature: version=1." << Version - 1 << " flags=" << Flags
     << " dwords=" << DWORDCost << " parameters=" << Parameters.size()
     << " static-samplers=" << StaticSamplers.size() << '\n';
  for (auto [Index, Parameter] : enumerate(Parameters)) {
    OS << "parameter[" << Index << "]: kind=" << uint32_t(Parameter.Kind)
       << " visibility=" << uint32_t(Parameter.Visibility)
       << " constants=" << Parameter.ConstantCount << '\n';
    for (const RootBinding &Binding : Parameter.Bindings)
      OS << "  " << className(Binding.Class) << ": space=" << Binding.Space
         << " register=" << Binding.Register << " count=" << Binding.Count
         << " offset=" << Binding.TableOffset << " flags=" << Binding.Flags
         << '\n';
  }
  for (auto [Index, Sampler] : enumerate(StaticSamplers))
    OS << "static-sampler[" << Index << "]: space=" << Sampler.RegisterSpace
       << " register=" << Sampler.ShaderRegister
       << " visibility=" << Sampler.ShaderVisibility
       << " filter=" << Sampler.Filter << " address=" << Sampler.AddressU << ','
       << Sampler.AddressV << ',' << Sampler.AddressW
       << " mip-bias=" << Sampler.MipLODBias
       << " anisotropy=" << Sampler.MaxAnisotropy
       << " comparison=" << Sampler.ComparisonFunc
       << " border=" << Sampler.BorderColor << " lod=" << Sampler.MinLOD << ','
       << Sampler.MaxLOD << '\n';
}

Expected<std::optional<RootBindingPlan>>
feme::dxil::getRootBindingPlan(const Function &F) {
  if (!F.getMetadata(getRootSignatureMDKind()))
    return std::optional<RootBindingPlan>();
  auto Bytes = getRootSignature(F);
  if (!Bytes)
    return invalid("malformed canonical root signature metadata");
  auto Plan = RootBindingPlan::read(toStringRef(*Bytes));
  if (!Plan)
    return Plan.takeError();
  return std::optional<RootBindingPlan>(std::move(*Plan));
}

Error feme::dxil::importContainerRootSignature(Module &M, StringRef Input) {
  if (!Input.starts_with("DXBC"))
    return Error::success();
  auto Root = getContainerRootSignature(Input);
  if (!Root)
    return Root.takeError();
  if (*Root)
    for (Function &F : M)
      if (feme::isShaderEntryPoint(F) &&
          !F.getMetadata(getRootSignatureMDKind()))
        setRootSignature(F, arrayRefFromStringRef(**Root));
  return Error::success();
}
