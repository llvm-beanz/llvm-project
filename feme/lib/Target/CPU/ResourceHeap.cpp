//===- ResourceHeap.cpp - CPU target physical heap materialization ------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Target/CPU/ResourceHeap.h"

#include "llvm/ADT/STLExtras.h"

#include <algorithm>

using namespace llvm;

namespace feme::cpu {

namespace {

template <typename BindingT>
BoundResourceNamespace getNamespace(const BindingT &) {
  return BoundResourceNamespace::Unspecified;
}

BoundResourceNamespace getNamespace(const BoundResourceBinding &Binding) {
  return Binding.Namespace;
}

BoundResourceNamespace getNamespace(const BoundImageBinding &Binding) {
  return Binding.Namespace;
}

/// Copies each of \p Info's bound ranges of class \p Class into \p Heap from
/// the \p Bindings entry that matches it by (Space, BaseRegister), then
/// appends \p DynamicHeap after the reserved prefix. Shared by the three
/// `materialize*Heap` entry points below, which differ only in descriptor
/// type and which reserved prefix size they start from.
template <typename DescriptorT, typename BindingT>
std::vector<DescriptorT>
materializeHeap(llvm::ArrayRef<BoundResourceRange> Ranges,
                BoundResourceClass Class, uint32_t ReservedSize,
                llvm::ArrayRef<BindingT> Bindings,
                llvm::ArrayRef<DescriptorT> DynamicHeap) {
  std::vector<DescriptorT> Heap(
      static_cast<size_t>(ReservedSize) + DynamicHeap.size(), DescriptorT{});

  for (const BoundResourceRange &Range : Ranges) {
    if (Range.Class != Class)
      continue;
    const BindingT *Matched = nullptr;
    for (const BindingT &Binding : Bindings)
      if (Binding.Space == Range.Space &&
          Binding.BaseRegister == Range.BaseRegister) {
        if (getNamespace(Binding) == Range.Namespace) {
          Matched = &Binding;
          break;
        }
        if (!Matched &&
            getNamespace(Binding) == BoundResourceNamespace::Unspecified)
          Matched = &Binding;
      }
    if (!Matched)
      continue;

    size_t NumToCopy =
        std::min<size_t>(Range.RangeSize, Matched->Descriptors.size());
    for (size_t J = 0; J != NumToCopy; ++J)
      Heap[Range.HeapBase + J] = Matched->Descriptors[J];
  }

  llvm::copy(DynamicHeap, Heap.begin() + ReservedSize);
  return Heap;
}

template <typename BindingT>
Error validateBindings(const ResourceInfo &Info, ArrayRef<BindingT> Bindings,
                       BoundResourceClass Class) {
  const char *Name = Class == BoundResourceClass::Buffer ? "buffer" : "image";
  auto MaxNamespace = Class == BoundResourceClass::Buffer
                          ? BoundResourceNamespace::CBV
                          : BoundResourceNamespace::UAV;
  const char *NamespaceHint =
      Class == BoundResourceClass::Buffer ? "srv, uav or cbv" : "srv or uav";
  for (auto [Index, Binding] : llvm::enumerate(Bindings)) {
    if (uint32_t(Binding.Namespace) > uint32_t(MaxNamespace))
      return createStringError(inconvertibleErrorCode(),
                               "invalid %s binding register namespace", Name);
    std::optional<BoundResourceNamespace> Namespace;
    bool Matched = false;
    for (const BoundResourceRange &Range : Info.BoundRanges) {
      if (Range.Class != Class || Range.Space != Binding.Space ||
          Range.BaseRegister != Binding.BaseRegister)
        continue;
      if (Binding.Namespace != BoundResourceNamespace::Unspecified) {
        Matched |= Binding.Namespace == Range.Namespace;
        continue;
      }
      if (Namespace && *Namespace != Range.Namespace)
        return createStringError(
            inconvertibleErrorCode(),
            "ambiguous %s binding space=%u register=%u: specify %s", Name,
            Binding.Space, Binding.BaseRegister, NamespaceHint);
      Namespace = Range.Namespace;
    }
    if (Binding.Namespace == BoundResourceNamespace::Unspecified)
      continue;
    if (!Matched)
      return createStringError(
          inconvertibleErrorCode(),
          "qualified %s binding space=%u register=%u has no matching "
          "shader declaration",
          Name, Binding.Space, Binding.BaseRegister);
    for (const BindingT &Previous : Bindings.take_front(Index))
      if (Previous.Space == Binding.Space &&
          Previous.BaseRegister == Binding.BaseRegister &&
          Previous.Namespace == Binding.Namespace)
        return createStringError(
            inconvertibleErrorCode(),
            "duplicate qualified %s binding space=%u register=%u", Name,
            Binding.Space, Binding.BaseRegister);
  }
  return Error::success();
}

} // namespace

Error validateBoundResourceBindings(const ResourceInfo &Info,
                                    ArrayRef<BoundResourceBinding> Bindings) {
  return validateBindings(Info, Bindings, BoundResourceClass::Buffer);
}

Error validateBoundImageBindings(const ResourceInfo &Info,
                                 ArrayRef<BoundImageBinding> Bindings) {
  return validateBindings(Info, Bindings, BoundResourceClass::Image);
}

std::vector<FemeDescriptor>
materializeResourceHeap(const ResourceInfo &Info,
                        ArrayRef<BoundResourceBinding> Bindings,
                        ArrayRef<FemeDescriptor> DynamicHeap) {
  cantFail(validateBoundResourceBindings(Info, Bindings));
  return materializeHeap<FemeDescriptor>(
      Info.BoundRanges, BoundResourceClass::Buffer,
      Info.ReservedResourceHeapSize, Bindings, DynamicHeap);
}

std::vector<FemeImageDescriptor>
materializeImageHeap(const ResourceInfo &Info,
                     ArrayRef<BoundImageBinding> Bindings,
                     ArrayRef<FemeImageDescriptor> DynamicHeap) {
  cantFail(validateBoundImageBindings(Info, Bindings));
  return materializeHeap<FemeImageDescriptor>(
      Info.BoundRanges, BoundResourceClass::Image, Info.ReservedImageHeapSize,
      Bindings, DynamicHeap);
}

std::vector<FemeSamplerDescriptor>
materializeSamplerHeap(const ResourceInfo &Info,
                       ArrayRef<BoundSamplerBinding> Bindings,
                       ArrayRef<FemeSamplerDescriptor> DynamicHeap) {
  return materializeHeap<FemeSamplerDescriptor>(
      Info.BoundRanges, BoundResourceClass::Sampler,
      Info.ReservedSamplerHeapSize, Bindings, DynamicHeap);
}

PreparedDispatch::PreparedDispatch(
    std::vector<FemeDescriptor> ResourceHeap,
    std::vector<FemeImageDescriptor> ImageHeap,
    std::vector<FemeSamplerDescriptor> SamplerHeap,
    ArrayRef<uint8_t> RootConstants, std::array<uint32_t, 3> GroupCount,
    const FemeExecutionGuard *ExecutionGuard)
    : ResourceHeap(std::move(ResourceHeap)), ImageHeap(std::move(ImageHeap)),
      SamplerHeap(std::move(SamplerHeap)), RootConstants(RootConstants),
      GroupCount(GroupCount), ExecutionGuard(ExecutionGuard) {}

PreparedDispatch PreparedDispatch::create(const ResourceInfo &Info,
                                          const DispatchResources &Resources,
                                          std::array<uint32_t, 3> GroupCount) {
  return PreparedDispatch(
      materializeResourceHeap(Info, Resources.BoundResources,
                              Resources.ResourceHeap),
      materializeImageHeap(Info, Resources.BoundImages, Resources.ImageHeap),
      materializeSamplerHeap(Info, Resources.BoundSamplers,
                             Resources.SamplerHeap),
      Resources.RootConstants, GroupCount, Resources.ExecutionGuard);
}

FemeDispatchArgs
PreparedDispatch::argsFor(std::array<uint32_t, 3> GroupID,
                          MutableArrayRef<uint8_t> GroupShared) const {
  FemeDispatchArgs Args{};
  Args.Resources.ResourceHeap = ResourceHeap.data();
  Args.Resources.ResourceHeapCount = static_cast<uint32_t>(ResourceHeap.size());
  Args.Resources.ImageHeap = ImageHeap.data();
  Args.Resources.ImageHeapCount = static_cast<uint32_t>(ImageHeap.size());
  Args.Resources.SamplerHeap = SamplerHeap.data();
  Args.Resources.SamplerHeapCount = static_cast<uint32_t>(SamplerHeap.size());
  Args.Resources.RootConstants = RootConstants.data();
  Args.Resources.RootConstantSize = static_cast<uint32_t>(RootConstants.size());
  Args.GroupCount[0] = GroupCount[0];
  Args.GroupCount[1] = GroupCount[1];
  Args.GroupCount[2] = GroupCount[2];
  Args.GroupID[0] = GroupID[0];
  Args.GroupID[1] = GroupID[1];
  Args.GroupID[2] = GroupID[2];
  Args.GroupShared = GroupShared.data();
  Args.ExecutionGuard = ExecutionGuard;
  return Args;
}

void invokeGroup(EntryPointFn EntryFn, const PreparedDispatch &Prepared,
                 std::array<uint32_t, 3> GroupID,
                 MutableArrayRef<uint8_t> GroupShared) {
  FemeDispatchArgs Args = Prepared.argsFor(GroupID, GroupShared);
  EntryFn(&Args);
}

void runDispatch(EntryPointFn EntryFn, const ResourceInfo &Info,
                 const DispatchResources &Resources,
                 std::array<uint32_t, 3> GroupCount) {
  PreparedDispatch Prepared =
      PreparedDispatch::create(Info, Resources, GroupCount);

  for (uint32_t Z = 0; Z != GroupCount[2]; ++Z)
    for (uint32_t Y = 0; Y != GroupCount[1]; ++Y)
      for (uint32_t X = 0; X != GroupCount[0]; ++X)
        invokeGroup(EntryFn, Prepared, {X, Y, Z}, /*GroupShared=*/{});
}

PreparedVertexBatch::PreparedVertexBatch(
    std::vector<FemeDescriptor> ResourceHeap,
    std::vector<FemeImageDescriptor> ImageHeap,
    std::vector<FemeSamplerDescriptor> SamplerHeap,
    ArrayRef<uint8_t> RootConstants, const FemeStageLayout *InputLayout,
    const void *Inputs, const FemeStageLayout *OutputLayout, void *Outputs,
    ArrayRef<FemeVertexInvocation> Invocations)
    : ResourceHeap(std::move(ResourceHeap)), ImageHeap(std::move(ImageHeap)),
      SamplerHeap(std::move(SamplerHeap)), RootConstants(RootConstants),
      InputLayout(InputLayout), Inputs(Inputs), OutputLayout(OutputLayout),
      Outputs(Outputs), Invocations(Invocations) {
  ShaderResources.ResourceHeap = this->ResourceHeap.data();
  ShaderResources.ResourceHeapCount =
      static_cast<uint32_t>(this->ResourceHeap.size());
  ShaderResources.ImageHeap = this->ImageHeap.data();
  ShaderResources.ImageHeapCount =
      static_cast<uint32_t>(this->ImageHeap.size());
  ShaderResources.SamplerHeap = this->SamplerHeap.data();
  ShaderResources.SamplerHeapCount =
      static_cast<uint32_t>(this->SamplerHeap.size());
  ShaderResources.RootConstants = this->RootConstants.data();
  ShaderResources.RootConstantSize =
      static_cast<uint32_t>(this->RootConstants.size());
}

PreparedVertexBatch
PreparedVertexBatch::create(const ResourceInfo &Info,
                            const VertexResources &Resources) {
  return PreparedVertexBatch(
      materializeResourceHeap(Info, Resources.BoundResources,
                              Resources.ResourceHeap),
      materializeImageHeap(Info, Resources.BoundImages, Resources.ImageHeap),
      materializeSamplerHeap(Info, Resources.BoundSamplers,
                             Resources.SamplerHeap),
      Resources.RootConstants, Resources.InputLayout, Resources.Inputs,
      Resources.OutputLayout, Resources.Outputs, Resources.Invocations);
}

FemeVertexArgs PreparedVertexBatch::args() const {
  FemeVertexArgs Args{};
  Args.AbiVersion = StageArgsAbiVersion;
  Args.InvocationCount = static_cast<uint32_t>(Invocations.size());
  Args.Resources = &ShaderResources;
  Args.InputLayout = InputLayout;
  Args.Inputs = Inputs;
  Args.OutputLayout = OutputLayout;
  Args.Outputs = Outputs;
  Args.Invocations = Invocations.data();
  return Args;
}

PreparedFragmentBatch::PreparedFragmentBatch(
    std::vector<FemeDescriptor> ResourceHeap,
    std::vector<FemeImageDescriptor> ImageHeap,
    std::vector<FemeSamplerDescriptor> SamplerHeap,
    ArrayRef<uint8_t> RootConstants, const FemeStageLayout *InputLayout,
    const void *Inputs, const FemeStageLayout *OutputLayout, void *Outputs,
    ArrayRef<FemeFragmentInvocation> Invocations,
    MutableArrayRef<FemeFragmentResult> Results,
    ArrayRef<FemeImageDescriptor> SubpassInputHeap,
    ArrayRef<FemeFragmentPrimitive> Primitives, const void *VertexInputs,
    const FemeStageLayout *VertexInputLayout,
    ArrayRef<std::array<float, 2>> SamplePositions)
    : ResourceHeap(std::move(ResourceHeap)), ImageHeap(std::move(ImageHeap)),
      SamplerHeap(std::move(SamplerHeap)), RootConstants(RootConstants),
      InputLayout(InputLayout), Inputs(Inputs), OutputLayout(OutputLayout),
      Outputs(Outputs), Invocations(Invocations), Results(Results),
      SubpassInputHeap(SubpassInputHeap), Primitives(Primitives),
      VertexInputs(VertexInputs), VertexInputLayout(VertexInputLayout),
      SamplePositions(SamplePositions) {
  ShaderResources.ResourceHeap = this->ResourceHeap.data();
  ShaderResources.ResourceHeapCount =
      static_cast<uint32_t>(this->ResourceHeap.size());
  ShaderResources.ImageHeap = this->ImageHeap.data();
  ShaderResources.ImageHeapCount =
      static_cast<uint32_t>(this->ImageHeap.size());
  ShaderResources.SamplerHeap = this->SamplerHeap.data();
  ShaderResources.SamplerHeapCount =
      static_cast<uint32_t>(this->SamplerHeap.size());
  ShaderResources.RootConstants = this->RootConstants.data();
  ShaderResources.RootConstantSize =
      static_cast<uint32_t>(this->RootConstants.size());
  ShaderResources.SubpassInputHeap = this->SubpassInputHeap.data();
  ShaderResources.SubpassInputHeapCount =
      static_cast<uint32_t>(this->SubpassInputHeap.size());
}

PreparedFragmentBatch
PreparedFragmentBatch::create(const ResourceInfo &Info,
                              const FragmentResources &Resources) {
  return PreparedFragmentBatch(
      materializeResourceHeap(Info, Resources.BoundResources,
                              Resources.ResourceHeap),
      materializeImageHeap(Info, Resources.BoundImages, Resources.ImageHeap),
      materializeSamplerHeap(Info, Resources.BoundSamplers,
                             Resources.SamplerHeap),
      Resources.RootConstants, Resources.InputLayout, Resources.Inputs,
      Resources.OutputLayout, Resources.Outputs, Resources.Invocations,
      Resources.Results, Resources.SubpassInputHeap, Resources.Primitives,
      Resources.VertexInputs, Resources.VertexInputLayout,
      Resources.SamplePositions);
}

FemeFragmentArgs PreparedFragmentBatch::args() const {
  FemeFragmentArgs Args{};
  Args.AbiVersion = StageArgsAbiVersion;
  Args.QuadCount = static_cast<uint32_t>(Invocations.size());
  Args.Resources = &ShaderResources;
  Args.InputLayout = InputLayout;
  Args.Inputs = Inputs;
  Args.OutputLayout = OutputLayout;
  Args.Outputs = Outputs;
  Args.Invocations = Invocations.data();
  Args.Results = Results.data();
  Args.Primitives = Primitives.data();
  Args.VertexInputs = VertexInputs;
  Args.VertexInputLayout = VertexInputLayout;
  Args.SamplePositions =
      reinterpret_cast<const float *>(SamplePositions.data());
  return Args;
}

PreparedPatchBatch::PreparedPatchBatch(
    std::vector<FemeDescriptor> ResourceHeap,
    std::vector<FemeImageDescriptor> ImageHeap,
    std::vector<FemeSamplerDescriptor> SamplerHeap,
    ArrayRef<uint8_t> RootConstants, const FemeStageLayout *InputLayout,
    const void *Inputs, const FemeStageLayout *OutputLayout, void *Outputs,
    uint32_t OutputControlPointCount, uint32_t InputPatchControlPointCount,
    uint32_t PrimitiveID, uint32_t ViewIndex)
    : ResourceHeap(std::move(ResourceHeap)), ImageHeap(std::move(ImageHeap)),
      SamplerHeap(std::move(SamplerHeap)), RootConstants(RootConstants),
      InputLayout(InputLayout), Inputs(Inputs), OutputLayout(OutputLayout),
      Outputs(Outputs), OutputControlPointCount(OutputControlPointCount),
      InputPatchControlPointCount(InputPatchControlPointCount),
      PrimitiveID(PrimitiveID), ViewIndex(ViewIndex) {
  ShaderResources.ResourceHeap = this->ResourceHeap.data();
  ShaderResources.ResourceHeapCount =
      static_cast<uint32_t>(this->ResourceHeap.size());
  ShaderResources.ImageHeap = this->ImageHeap.data();
  ShaderResources.ImageHeapCount =
      static_cast<uint32_t>(this->ImageHeap.size());
  ShaderResources.SamplerHeap = this->SamplerHeap.data();
  ShaderResources.SamplerHeapCount =
      static_cast<uint32_t>(this->SamplerHeap.size());
  ShaderResources.RootConstants = this->RootConstants.data();
  ShaderResources.RootConstantSize =
      static_cast<uint32_t>(this->RootConstants.size());
}

PreparedPatchBatch PreparedPatchBatch::create(const ResourceInfo &Info,
                                              const PatchResources &Resources) {
  return PreparedPatchBatch(
      materializeResourceHeap(Info, Resources.BoundResources,
                              Resources.ResourceHeap),
      materializeImageHeap(Info, Resources.BoundImages, Resources.ImageHeap),
      materializeSamplerHeap(Info, Resources.BoundSamplers,
                             Resources.SamplerHeap),
      Resources.RootConstants, Resources.InputLayout, Resources.Inputs,
      Resources.OutputLayout, Resources.Outputs,
      Resources.OutputControlPointCount, Resources.InputPatchControlPointCount,
      Resources.PrimitiveID, Resources.ViewIndex);
}

FemePatchArgs PreparedPatchBatch::args() const {
  FemePatchArgs Args{};
  Args.AbiVersion = StageArgsAbiVersion;
  Args.OutputControlPointCount = OutputControlPointCount;
  Args.InputPatchControlPointCount = InputPatchControlPointCount;
  Args.PrimitiveID = PrimitiveID;
  Args.ViewIndex = ViewIndex;
  Args.Resources = &ShaderResources;
  Args.InputLayout = InputLayout;
  Args.Inputs = Inputs;
  Args.OutputLayout = OutputLayout;
  Args.Outputs = Outputs;
  return Args;
}

PreparedPatchConstantBatch::PreparedPatchConstantBatch(
    std::vector<FemeDescriptor> ResourceHeap,
    std::vector<FemeImageDescriptor> ImageHeap,
    std::vector<FemeSamplerDescriptor> SamplerHeap,
    ArrayRef<uint8_t> RootConstants, const FemeStageLayout *InputLayout,
    const void *Inputs, const FemeStageLayout *InputPatchLayout,
    const void *InputPatch, const FemeStageLayout *OutputLayout, void *Outputs,
    const FemeStageLayout *PerVertexOutputLayout, void *PerVertexOutputs,
    uint32_t OutputControlPointCount, uint32_t InputPatchControlPointCount,
    uint32_t PrimitiveID, uint32_t ViewIndex)
    : ResourceHeap(std::move(ResourceHeap)), ImageHeap(std::move(ImageHeap)),
      SamplerHeap(std::move(SamplerHeap)), RootConstants(RootConstants),
      InputLayout(InputLayout), Inputs(Inputs),
      InputPatchLayout(InputPatchLayout), InputPatch(InputPatch),
      OutputLayout(OutputLayout), Outputs(Outputs),
      PerVertexOutputLayout(PerVertexOutputLayout),
      PerVertexOutputs(PerVertexOutputs),
      OutputControlPointCount(OutputControlPointCount),
      InputPatchControlPointCount(InputPatchControlPointCount),
      PrimitiveID(PrimitiveID), ViewIndex(ViewIndex) {
  ShaderResources.ResourceHeap = this->ResourceHeap.data();
  ShaderResources.ResourceHeapCount =
      static_cast<uint32_t>(this->ResourceHeap.size());
  ShaderResources.ImageHeap = this->ImageHeap.data();
  ShaderResources.ImageHeapCount =
      static_cast<uint32_t>(this->ImageHeap.size());
  ShaderResources.SamplerHeap = this->SamplerHeap.data();
  ShaderResources.SamplerHeapCount =
      static_cast<uint32_t>(this->SamplerHeap.size());
  ShaderResources.RootConstants = this->RootConstants.data();
  ShaderResources.RootConstantSize =
      static_cast<uint32_t>(this->RootConstants.size());
}

PreparedPatchConstantBatch
PreparedPatchConstantBatch::create(const ResourceInfo &Info,
                                   const PatchConstantResources &Resources) {
  return PreparedPatchConstantBatch(
      materializeResourceHeap(Info, Resources.BoundResources,
                              Resources.ResourceHeap),
      materializeImageHeap(Info, Resources.BoundImages, Resources.ImageHeap),
      materializeSamplerHeap(Info, Resources.BoundSamplers,
                             Resources.SamplerHeap),
      Resources.RootConstants, Resources.InputLayout, Resources.Inputs,
      Resources.InputPatchLayout, Resources.InputPatch, Resources.OutputLayout,
      Resources.Outputs, Resources.PerVertexOutputLayout,
      Resources.PerVertexOutputs, Resources.OutputControlPointCount,
      Resources.InputPatchControlPointCount, Resources.PrimitiveID,
      Resources.ViewIndex);
}

FemePatchConstantArgs PreparedPatchConstantBatch::args() const {
  FemePatchConstantArgs Args{};
  Args.AbiVersion = StageArgsAbiVersion;
  Args.OutputControlPointCount = OutputControlPointCount;
  Args.InputPatchControlPointCount = InputPatchControlPointCount;
  Args.PrimitiveID = PrimitiveID;
  Args.ViewIndex = ViewIndex;
  Args.Resources = &ShaderResources;
  Args.InputLayout = InputLayout;
  Args.Inputs = Inputs;
  Args.InputPatchLayout = InputPatchLayout;
  Args.InputPatch = InputPatch;
  Args.OutputLayout = OutputLayout;
  Args.Outputs = Outputs;
  Args.PerVertexOutputLayout = PerVertexOutputLayout;
  Args.PerVertexOutputs = PerVertexOutputs;
  return Args;
}

PreparedDomainBatch::PreparedDomainBatch(
    std::vector<FemeDescriptor> ResourceHeap,
    std::vector<FemeImageDescriptor> ImageHeap,
    std::vector<FemeSamplerDescriptor> SamplerHeap,
    ArrayRef<uint8_t> RootConstants, const FemeStageLayout *InputLayout,
    const void *Inputs, const FemeStageLayout *PatchConstantLayout,
    const void *PatchConstants, const FemeStageLayout *OutputLayout,
    void *Outputs, ArrayRef<FemeDomainInvocation> Invocations,
    uint32_t OutputControlPointCount)
    : ResourceHeap(std::move(ResourceHeap)), ImageHeap(std::move(ImageHeap)),
      SamplerHeap(std::move(SamplerHeap)), RootConstants(RootConstants),
      InputLayout(InputLayout), Inputs(Inputs),
      PatchConstantLayout(PatchConstantLayout), PatchConstants(PatchConstants),
      OutputLayout(OutputLayout), Outputs(Outputs), Invocations(Invocations),
      OutputControlPointCount(OutputControlPointCount) {
  ShaderResources.ResourceHeap = this->ResourceHeap.data();
  ShaderResources.ResourceHeapCount =
      static_cast<uint32_t>(this->ResourceHeap.size());
  ShaderResources.ImageHeap = this->ImageHeap.data();
  ShaderResources.ImageHeapCount =
      static_cast<uint32_t>(this->ImageHeap.size());
  ShaderResources.SamplerHeap = this->SamplerHeap.data();
  ShaderResources.SamplerHeapCount =
      static_cast<uint32_t>(this->SamplerHeap.size());
  ShaderResources.RootConstants = this->RootConstants.data();
  ShaderResources.RootConstantSize =
      static_cast<uint32_t>(this->RootConstants.size());
}

PreparedDomainBatch
PreparedDomainBatch::create(const ResourceInfo &Info,
                            const DomainResources &Resources) {
  return PreparedDomainBatch(
      materializeResourceHeap(Info, Resources.BoundResources,
                              Resources.ResourceHeap),
      materializeImageHeap(Info, Resources.BoundImages, Resources.ImageHeap),
      materializeSamplerHeap(Info, Resources.BoundSamplers,
                             Resources.SamplerHeap),
      Resources.RootConstants, Resources.InputLayout, Resources.Inputs,
      Resources.PatchConstantLayout, Resources.PatchConstants,
      Resources.OutputLayout, Resources.Outputs, Resources.Invocations,
      Resources.OutputControlPointCount);
}

FemeDomainArgs PreparedDomainBatch::args() const {
  FemeDomainArgs Args{};
  Args.AbiVersion = StageArgsAbiVersion;
  Args.DomainPointCount = static_cast<uint32_t>(Invocations.size());
  Args.OutputControlPointCount = OutputControlPointCount;
  Args.Resources = &ShaderResources;
  Args.InputLayout = InputLayout;
  Args.Inputs = Inputs;
  Args.PatchConstantLayout = PatchConstantLayout;
  Args.PatchConstants = PatchConstants;
  Args.OutputLayout = OutputLayout;
  Args.Outputs = Outputs;
  Args.Invocations = Invocations.data();
  return Args;
}

PreparedGeometryBatch::PreparedGeometryBatch(
    std::vector<FemeDescriptor> ResourceHeap,
    std::vector<FemeImageDescriptor> ImageHeap,
    std::vector<FemeSamplerDescriptor> SamplerHeap,
    ArrayRef<uint8_t> RootConstants, const FemeStageLayout *InputLayout,
    const void *Inputs, const FemeStageLayout *OutputLayout, void *Outputs,
    ArrayRef<FemeGeometryInvocation> Invocations, uint32_t VerticesPerPrimitive,
    uint32_t MaxVerticesPerStream, uint32_t OutputScalarsPerVertex,
    uint32_t StreamCount, MutableArrayRef<float> EmittedVertices,
    MutableArrayRef<uint32_t> EmittedVertexCounts,
    MutableArrayRef<uint8_t> StripEndsAfter)
    : ResourceHeap(std::move(ResourceHeap)), ImageHeap(std::move(ImageHeap)),
      SamplerHeap(std::move(SamplerHeap)), RootConstants(RootConstants),
      InputLayout(InputLayout), Inputs(Inputs), OutputLayout(OutputLayout),
      Outputs(Outputs), Invocations(Invocations),
      VerticesPerPrimitive(VerticesPerPrimitive),
      MaxVerticesPerStream(MaxVerticesPerStream),
      OutputScalarsPerVertex(OutputScalarsPerVertex),
      StreamCount(StreamCount), EmittedVertices(EmittedVertices),
      EmittedVertexCounts(EmittedVertexCounts), StripEndsAfter(StripEndsAfter) {
  ShaderResources.ResourceHeap = this->ResourceHeap.data();
  ShaderResources.ResourceHeapCount =
      static_cast<uint32_t>(this->ResourceHeap.size());
  ShaderResources.ImageHeap = this->ImageHeap.data();
  ShaderResources.ImageHeapCount =
      static_cast<uint32_t>(this->ImageHeap.size());
  ShaderResources.SamplerHeap = this->SamplerHeap.data();
  ShaderResources.SamplerHeapCount =
      static_cast<uint32_t>(this->SamplerHeap.size());
  ShaderResources.RootConstants = this->RootConstants.data();
  ShaderResources.RootConstantSize =
      static_cast<uint32_t>(this->RootConstants.size());
}

PreparedGeometryBatch
PreparedGeometryBatch::create(const ResourceInfo &Info,
                              const GeometryResources &Resources) {
  return PreparedGeometryBatch(
      materializeResourceHeap(Info, Resources.BoundResources,
                              Resources.ResourceHeap),
      materializeImageHeap(Info, Resources.BoundImages, Resources.ImageHeap),
      materializeSamplerHeap(Info, Resources.BoundSamplers,
                             Resources.SamplerHeap),
      Resources.RootConstants, Resources.InputLayout, Resources.Inputs,
      Resources.OutputLayout, Resources.Outputs, Resources.Invocations,
      Resources.VerticesPerPrimitive, Resources.MaxVerticesPerStream,
      Resources.OutputScalarsPerVertex, Resources.StreamCount,
      Resources.EmittedVertices, Resources.EmittedVertexCounts,
      Resources.StripEndsAfter);
}

FemeGeometryArgs PreparedGeometryBatch::args() const {
  FemeGeometryArgs Args{};
  Args.AbiVersion = StageArgsAbiVersion;
  Args.PrimitiveCount = static_cast<uint32_t>(Invocations.size());
  Args.VerticesPerPrimitive = VerticesPerPrimitive;
  Args.MaxVerticesPerStream = MaxVerticesPerStream;
  Args.OutputScalarsPerVertex = OutputScalarsPerVertex;
  Args.StreamCount = StreamCount;
  Args.Resources = &ShaderResources;
  Args.InputLayout = InputLayout;
  Args.Inputs = Inputs;
  Args.OutputLayout = OutputLayout;
  Args.Outputs = Outputs;
  Args.Invocations = Invocations.data();
  Args.EmittedVertices = EmittedVertices.data();
  Args.EmittedVertexCounts = EmittedVertexCounts.data();
  Args.StripEndsAfter = StripEndsAfter.data();
  return Args;
}

PreparedMeshBatch::PreparedMeshBatch(
    std::vector<FemeDescriptor> ResourceHeap,
    std::vector<FemeImageDescriptor> ImageHeap,
    std::vector<FemeSamplerDescriptor> SamplerHeap,
    ArrayRef<uint8_t> RootConstants, std::array<uint32_t, 3> GroupID,
    std::array<uint32_t, 3> GroupCount, uint32_t DrawID,
    MutableArrayRef<uint8_t> GroupShared,
    uint32_t MaxOutputVertices, uint32_t MaxOutputPrimitives,
    uint32_t OutputTopology, const FemeStageLayout *VertexOutputLayout,
    MutableArrayRef<uint8_t> VertexOutputs,
    const FemeStageLayout *PrimitiveOutputLayout,
    MutableArrayRef<uint8_t> PrimitiveOutputs,
    MutableArrayRef<uint32_t> PrimitiveIndices, uint32_t *ActualVertexCount,
    uint32_t *ActualPrimitiveCount, const FemeStageLayout *PayloadLayout,
    ArrayRef<uint8_t> Payload)
    : ResourceHeap(std::move(ResourceHeap)), ImageHeap(std::move(ImageHeap)),
      SamplerHeap(std::move(SamplerHeap)), RootConstants(RootConstants),
      GroupID(GroupID), GroupCount(GroupCount), DrawID(DrawID),
      GroupShared(GroupShared),
      MaxOutputVertices(MaxOutputVertices),
      MaxOutputPrimitives(MaxOutputPrimitives), OutputTopology(OutputTopology),
      VertexOutputLayout(VertexOutputLayout), VertexOutputs(VertexOutputs),
      PrimitiveOutputLayout(PrimitiveOutputLayout),
      PrimitiveOutputs(PrimitiveOutputs), PrimitiveIndices(PrimitiveIndices),
      ActualVertexCount(ActualVertexCount),
      ActualPrimitiveCount(ActualPrimitiveCount), PayloadLayout(PayloadLayout),
      Payload(Payload) {
  ShaderResources.ResourceHeap = this->ResourceHeap.data();
  ShaderResources.ResourceHeapCount =
      static_cast<uint32_t>(this->ResourceHeap.size());
  ShaderResources.ImageHeap = this->ImageHeap.data();
  ShaderResources.ImageHeapCount =
      static_cast<uint32_t>(this->ImageHeap.size());
  ShaderResources.SamplerHeap = this->SamplerHeap.data();
  ShaderResources.SamplerHeapCount =
      static_cast<uint32_t>(this->SamplerHeap.size());
  ShaderResources.RootConstants = this->RootConstants.data();
  ShaderResources.RootConstantSize =
      static_cast<uint32_t>(this->RootConstants.size());
}

PreparedMeshBatch PreparedMeshBatch::create(const ResourceInfo &Info,
                                            const MeshResources &Resources) {
  return PreparedMeshBatch(
      materializeResourceHeap(Info, Resources.BoundResources,
                              Resources.ResourceHeap),
      materializeImageHeap(Info, Resources.BoundImages, Resources.ImageHeap),
      materializeSamplerHeap(Info, Resources.BoundSamplers,
                             Resources.SamplerHeap),
      Resources.RootConstants, Resources.GroupID, Resources.GroupCount,
      Resources.DrawID,
      Resources.GroupShared, Resources.MaxOutputVertices,
      Resources.MaxOutputPrimitives, Resources.OutputTopology,
      Resources.VertexOutputLayout, Resources.VertexOutputs,
      Resources.PrimitiveOutputLayout, Resources.PrimitiveOutputs,
      Resources.PrimitiveIndices, Resources.ActualVertexCount,
      Resources.ActualPrimitiveCount, Resources.PayloadLayout,
      Resources.Payload);
}

FemeMeshArgs PreparedMeshBatch::args() const {
  FemeMeshArgs Args{};
  Args.Resources = ShaderResources;
  Args.GroupID[0] = GroupID[0];
  Args.GroupID[1] = GroupID[1];
  Args.GroupID[2] = GroupID[2];
  Args.GroupCount[0] = GroupCount[0];
  Args.GroupCount[1] = GroupCount[1];
  Args.GroupCount[2] = GroupCount[2];
  Args.DrawID = DrawID;
  Args.GroupShared = GroupShared.data();
  Args.MaxOutputVertices = MaxOutputVertices;
  Args.MaxOutputPrimitives = MaxOutputPrimitives;
  Args.OutputTopology = OutputTopology;
  Args.VertexOutputLayout = VertexOutputLayout;
  Args.VertexOutputs = VertexOutputs.data();
  Args.PrimitiveOutputLayout = PrimitiveOutputLayout;
  Args.PrimitiveOutputs = PrimitiveOutputs.data();
  Args.PrimitiveIndices = PrimitiveIndices.data();
  Args.ActualVertexCount = ActualVertexCount;
  Args.ActualPrimitiveCount = ActualPrimitiveCount;
  Args.PayloadLayout = PayloadLayout;
  Args.Payload = Payload.data();
  return Args;
}

PreparedTaskBatch::PreparedTaskBatch(
    std::vector<FemeDescriptor> ResourceHeap,
    std::vector<FemeImageDescriptor> ImageHeap,
    std::vector<FemeSamplerDescriptor> SamplerHeap,
    ArrayRef<uint8_t> RootConstants, std::array<uint32_t, 3> GroupID,
    std::array<uint32_t, 3> GroupCount, uint32_t DrawID,
    MutableArrayRef<uint8_t> GroupShared, MutableArrayRef<uint8_t> Payload,
    uint32_t *MeshGroupCount)
    : ResourceHeap(std::move(ResourceHeap)), ImageHeap(std::move(ImageHeap)),
      SamplerHeap(std::move(SamplerHeap)), RootConstants(RootConstants),
      GroupID(GroupID), GroupCount(GroupCount), DrawID(DrawID),
      GroupShared(GroupShared), Payload(Payload),
      MeshGroupCount(MeshGroupCount) {
  ShaderResources.ResourceHeap = this->ResourceHeap.data();
  ShaderResources.ResourceHeapCount =
      static_cast<uint32_t>(this->ResourceHeap.size());
  ShaderResources.ImageHeap = this->ImageHeap.data();
  ShaderResources.ImageHeapCount =
      static_cast<uint32_t>(this->ImageHeap.size());
  ShaderResources.SamplerHeap = this->SamplerHeap.data();
  ShaderResources.SamplerHeapCount =
      static_cast<uint32_t>(this->SamplerHeap.size());
  ShaderResources.RootConstants = this->RootConstants.data();
  ShaderResources.RootConstantSize =
      static_cast<uint32_t>(this->RootConstants.size());
}

PreparedTaskBatch PreparedTaskBatch::create(const ResourceInfo &Info,
                                            const TaskResources &Resources) {
  return PreparedTaskBatch(
      materializeResourceHeap(Info, Resources.BoundResources,
                              Resources.ResourceHeap),
      materializeImageHeap(Info, Resources.BoundImages, Resources.ImageHeap),
      materializeSamplerHeap(Info, Resources.BoundSamplers,
                             Resources.SamplerHeap),
      Resources.RootConstants, Resources.GroupID, Resources.GroupCount,
      Resources.DrawID, Resources.GroupShared, Resources.Payload,
      Resources.MeshGroupCount);
}

FemeTaskArgs PreparedTaskBatch::args() const {
  FemeTaskArgs Args{};
  Args.Resources = ShaderResources;
  Args.GroupID[0] = GroupID[0];
  Args.GroupID[1] = GroupID[1];
  Args.GroupID[2] = GroupID[2];
  Args.GroupCount[0] = GroupCount[0];
  Args.GroupCount[1] = GroupCount[1];
  Args.GroupCount[2] = GroupCount[2];
  Args.DrawID = DrawID;
  Args.GroupShared = GroupShared.data();
  Args.MaxPayloadBytes = static_cast<uint32_t>(Payload.size());
  Args.Payload = Payload.data();
  Args.MeshGroupCount = MeshGroupCount;
  return Args;
}

} // namespace feme::cpu
