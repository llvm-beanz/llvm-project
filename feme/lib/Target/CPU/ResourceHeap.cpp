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

template <typename BindingT>
const BindingT *findBinding(const BoundResourceRange &Range,
                            ArrayRef<BindingT> Bindings) {
  const BindingT *Matched = nullptr;
  for (const BindingT &Binding : Bindings)
    if (Binding.Space == Range.Space &&
        Binding.BaseRegister == Range.BaseRegister) {
      if (getNamespace(Binding) == Range.Namespace)
        return &Binding;
      if (!Matched &&
          getNamespace(Binding) == BoundResourceNamespace::Unspecified)
        Matched = &Binding;
    }
  return Matched;
}

template <typename BindingT>
Expected<uint32_t> getHeapSize(ArrayRef<BoundResourceRange> Ranges,
                               BoundResourceClass Class, uint32_t ReservedSize,
                               ArrayRef<BindingT> Bindings,
                               size_t DynamicSize) {
  if (DynamicSize > UINT32_MAX - ReservedSize)
    return createStringError(inconvertibleErrorCode(),
                             "physical descriptor heap exceeds uint32 extent");
  uint64_t Total = uint64_t(ReservedSize) + DynamicSize;
  for (const BoundResourceRange &Range : Ranges) {
    if (Range.Class != Class)
      continue;
    if (Range.RangeSize != UINT32_MAX) {
      if (uint64_t(Range.HeapBase) + Range.RangeSize > ReservedSize)
        return createStringError(
            inconvertibleErrorCode(),
            "finite descriptor range exceeds its reserved heap prefix");
      continue;
    }
    const BindingT *Matched = findBinding(Range, Bindings);
    if (Matched && llvm::count_if(Bindings, [&](const BindingT &Binding) {
                     return Binding.Space == Range.Space &&
                            Binding.BaseRegister == Range.BaseRegister &&
                            getNamespace(Binding) == getNamespace(*Matched);
                   }) != 1)
      return createStringError(
          inconvertibleErrorCode(),
          "ambiguous unbounded descriptor binding space=%u register=%u",
          Range.Space, Range.BaseRegister);
    uint64_t Count = Matched ? Matched->Descriptors.size() : 0;
    if (Count > (uint64_t(1) << 32) - Range.BaseRegister)
      return createStringError(
          inconvertibleErrorCode(),
          "unbounded descriptor binding exceeds its register namespace");
    if (Count > UINT32_MAX - Total)
      return createStringError(
          inconvertibleErrorCode(),
          "physical descriptor heap exceeds uint32 extent");
    Total += Count;
  }
  return static_cast<uint32_t>(Total);
}

/// Keeps finite and dynamic indices stable, then appends runtime-sized ranges.
/// The caller must have checked extents with getHeapSize and zeroed Heap.
template <typename DescriptorT, typename BindingT>
void materializeHeapInto(
    ArrayRef<BoundResourceRange> Ranges, BoundResourceClass Class,
    uint32_t ReservedSize, ArrayRef<BindingT> Bindings,
    ArrayRef<DescriptorT> DynamicHeap, MutableArrayRef<DescriptorT> Heap,
    MutableArrayRef<PreparedBoundResourceRange> PreparedRanges = {}) {
  uint32_t Next = ReservedSize + static_cast<uint32_t>(DynamicHeap.size());
  for (auto [Index, Range] : llvm::enumerate(Ranges)) {
    if (Range.Class != Class)
      continue;
    const BindingT *Matched = findBinding(Range, Bindings);
    size_t Supplied = Matched ? Matched->Descriptors.size() : 0;
    bool Unbounded = Range.RangeSize == UINT32_MAX;
    uint32_t Base = Unbounded ? Next : Range.HeapBase;
    uint32_t Count =
        Unbounded ? static_cast<uint32_t>(Supplied) : Range.RangeSize;
    if (!PreparedRanges.empty())
      PreparedRanges[Index] = {Base, Count};
    if (Matched)
      llvm::copy(
          Matched->Descriptors.take_front(std::min<size_t>(Count, Supplied)),
          Heap.begin() + Base);
    if (Unbounded)
      Next += Count;
  }

  llvm::copy(DynamicHeap, Heap.begin() + ReservedSize);
}

template <typename DescriptorT, typename BindingT>
std::vector<DescriptorT> materializeHeap(
    ArrayRef<BoundResourceRange> Ranges, BoundResourceClass Class,
    uint32_t ReservedSize, ArrayRef<BindingT> Bindings,
    ArrayRef<DescriptorT> DynamicHeap, uint32_t Total,
    MutableArrayRef<PreparedBoundResourceRange> PreparedRanges = {}) {
  std::vector<DescriptorT> Heap(Total, DescriptorT{});
  materializeHeapInto<DescriptorT>(Ranges, Class, ReservedSize, Bindings,
                                   DynamicHeap, Heap, PreparedRanges);
  return Heap;
}

template <typename BindingT>
Error validateBindings(ResourceInfoView Info, ArrayRef<BindingT> Bindings,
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

/// Points \p Shader at the extents a graphics stage with runtime-sized ranges
/// resolves its indices through, laid out as materializeHeapInto lays out the
/// heaps; stages whose ranges are all finite get none.
template <typename ResourcesT>
void attachBoundRanges(ResourceInfoView Info, const ResourcesT &Resources,
                       std::vector<PreparedBoundResourceRange> &Ranges,
                       FemeShaderResources &Shader) {
  if (llvm::none_of(Info.BoundRanges, [](const auto &Range) {
        return Range.RangeSize == UINT32_MAX;
      }))
    return;
  Ranges.assign(Info.BoundRanges.size(), PreparedBoundResourceRange{});
  auto Fill = [&](BoundResourceClass Class, uint32_t ReservedSize,
                  auto Bindings, size_t DynamicSize) {
    uint32_t Next = ReservedSize + static_cast<uint32_t>(DynamicSize);
    for (auto [Index, Range] : llvm::enumerate(Info.BoundRanges)) {
      if (Range.Class != Class)
        continue;
      if (Range.RangeSize != UINT32_MAX) {
        Ranges[Index] = {Range.HeapBase, Range.RangeSize};
        continue;
      }
      const auto *Matched = findBinding(Range, Bindings);
      uint32_t Count =
          Matched ? static_cast<uint32_t>(Matched->Descriptors.size()) : 0;
      Ranges[Index] = {Next, Count};
      Next += Count;
    }
  };
  Fill(BoundResourceClass::Buffer, Info.ReservedResourceHeapSize,
       Resources.BoundResources, Resources.ResourceHeap.size());
  Fill(BoundResourceClass::Image, Info.ReservedImageHeapSize,
       Resources.BoundImages, Resources.ImageHeap.size());
  Fill(BoundResourceClass::Sampler, Info.ReservedSamplerHeapSize,
       Resources.BoundSamplers, Resources.SamplerHeap.size());
  Shader.BoundRanges = Ranges.data();
  Shader.BoundRangeCount = static_cast<uint32_t>(Ranges.size());
}

/// Points \p Shader at the caller's materialized heaps and range table when
/// supplied, and otherwise at the batch's own runtime range extents.
template <typename ResourcesT>
void attachBatchResources(ResourceInfoView Info, const ResourcesT &Resources,
                          std::vector<PreparedBoundResourceRange> *Ranges,
                          FemeShaderResources &Shader) {
  if (const auto *Storage = Resources.Materialized) {
    Shader.ResourceHeap = Storage->ResourceHeap.data();
    Shader.ResourceHeapCount =
        static_cast<uint32_t>(Storage->ResourceHeap.size());
    Shader.ImageHeap = Storage->ImageHeap.data();
    Shader.ImageHeapCount = static_cast<uint32_t>(Storage->ImageHeap.size());
    Shader.SamplerHeap = Storage->SamplerHeap.data();
    Shader.SamplerHeapCount =
        static_cast<uint32_t>(Storage->SamplerHeap.size());
    Shader.BoundRanges =
        Storage->BoundRanges.empty() ? nullptr : Storage->BoundRanges.data();
    Shader.BoundRangeCount = static_cast<uint32_t>(Storage->BoundRanges.size());
    return;
  }
  if (Ranges)
    attachBoundRanges(Info, Resources, *Ranges, Shader);
}

} // namespace

Error validateBoundResourceBindings(ResourceInfoView Info,
                                    ArrayRef<BoundResourceBinding> Bindings) {
  return validateBindings(Info, Bindings, BoundResourceClass::Buffer);
}

Error validateBoundImageBindings(ResourceInfoView Info,
                                 ArrayRef<BoundImageBinding> Bindings) {
  return validateBindings(Info, Bindings, BoundResourceClass::Image);
}

namespace {

struct DispatchHeapSizes {
  uint32_t Buffers, Images, Samplers, Ranges;
};

Expected<DispatchHeapSizes>
getDispatchHeapSizes(ResourceInfoView Info,
                     const DispatchResources &Resources) {
  if (Error E = validateBoundResourceBindings(Info, Resources.BoundResources))
    return E;
  if (Error E = validateBoundImageBindings(Info, Resources.BoundImages))
    return E;
  if (Resources.RootConstants.size() > UINT32_MAX)
    return createStringError(inconvertibleErrorCode(),
                             "root constant block exceeds uint32 extent");
  if (Info.BoundRanges.size() > UINT32_MAX)
    return createStringError(inconvertibleErrorCode(),
                             "bound range table exceeds uint32 extent");
  auto Buffers =
      getHeapSize(ArrayRef(Info.BoundRanges), BoundResourceClass::Buffer,
                  Info.ReservedResourceHeapSize, Resources.BoundResources,
                  Resources.ResourceHeap.size());
  if (!Buffers)
    return Buffers.takeError();
  auto Images =
      getHeapSize(ArrayRef(Info.BoundRanges), BoundResourceClass::Image,
                  Info.ReservedImageHeapSize, Resources.BoundImages,
                  Resources.ImageHeap.size());
  if (!Images)
    return Images.takeError();
  auto Samplers =
      getHeapSize(ArrayRef(Info.BoundRanges), BoundResourceClass::Sampler,
                  Info.ReservedSamplerHeapSize, Resources.BoundSamplers,
                  Resources.SamplerHeap.size());
  if (!Samplers)
    return Samplers.takeError();
  bool HasUnbounded = llvm::any_of(Info.BoundRanges, [](const auto &Range) {
    return Range.RangeSize == UINT32_MAX;
  });
  return DispatchHeapSizes{
      *Buffers, *Images, *Samplers,
      HasUnbounded ? static_cast<uint32_t>(Info.BoundRanges.size()) : 0};
}

} // namespace

std::vector<FemeDescriptor>
materializeResourceHeap(ResourceInfoView Info,
                        ArrayRef<BoundResourceBinding> Bindings,
                        ArrayRef<FemeDescriptor> DynamicHeap) {
  cantFail(validateBoundResourceBindings(Info, Bindings));
  uint32_t Total = cantFail(
      getHeapSize(ArrayRef(Info.BoundRanges), BoundResourceClass::Buffer,
                  Info.ReservedResourceHeapSize, Bindings, DynamicHeap.size()));
  return materializeHeap<FemeDescriptor>(
      Info.BoundRanges, BoundResourceClass::Buffer,
      Info.ReservedResourceHeapSize, Bindings, DynamicHeap, Total);
}

std::vector<FemeImageDescriptor>
materializeImageHeap(ResourceInfoView Info,
                     ArrayRef<BoundImageBinding> Bindings,
                     ArrayRef<FemeImageDescriptor> DynamicHeap) {
  cantFail(validateBoundImageBindings(Info, Bindings));
  uint32_t Total = cantFail(
      getHeapSize(ArrayRef(Info.BoundRanges), BoundResourceClass::Image,
                  Info.ReservedImageHeapSize, Bindings, DynamicHeap.size()));
  return materializeHeap<FemeImageDescriptor>(
      Info.BoundRanges, BoundResourceClass::Image, Info.ReservedImageHeapSize,
      Bindings, DynamicHeap, Total);
}

std::vector<FemeSamplerDescriptor>
materializeSamplerHeap(ResourceInfoView Info,
                       ArrayRef<BoundSamplerBinding> Bindings,
                       ArrayRef<FemeSamplerDescriptor> DynamicHeap) {
  uint32_t Total = cantFail(
      getHeapSize(ArrayRef(Info.BoundRanges), BoundResourceClass::Sampler,
                  Info.ReservedSamplerHeapSize, Bindings, DynamicHeap.size()));
  return materializeHeap<FemeSamplerDescriptor>(
      Info.BoundRanges, BoundResourceClass::Sampler,
      Info.ReservedSamplerHeapSize, Bindings, DynamicHeap, Total);
}

namespace {

/// A batch's own materialized heaps; empty when the caller supplied them.
template <typename ResourcesT>
std::vector<FemeDescriptor> batchResourceHeap(ResourceInfoView Info,
                                              const ResourcesT &Resources) {
  if (Resources.Materialized)
    return {};
  return materializeResourceHeap(Info, Resources.BoundResources,
                                 Resources.ResourceHeap);
}

template <typename ResourcesT>
std::vector<FemeImageDescriptor> batchImageHeap(ResourceInfoView Info,
                                                const ResourcesT &Resources) {
  if (Resources.Materialized)
    return {};
  return materializeImageHeap(Info, Resources.BoundImages, Resources.ImageHeap);
}

template <typename ResourcesT>
std::vector<FemeSamplerDescriptor>
batchSamplerHeap(ResourceInfoView Info, const ResourcesT &Resources) {
  if (Resources.Materialized)
    return {};
  return materializeSamplerHeap(Info, Resources.BoundSamplers,
                                Resources.SamplerHeap);
}

} // namespace

PreparedDispatch::PreparedDispatch(
    std::vector<FemeDescriptor> ResourceHeap,
    std::vector<FemeImageDescriptor> ImageHeap,
    std::vector<FemeSamplerDescriptor> SamplerHeap,
    std::vector<PreparedBoundResourceRange> BoundRanges,
    ArrayRef<uint8_t> RootConstants, std::array<uint32_t, 3> GroupCount,
    const FemeExecutionGuard *ExecutionGuard)
    : ResourceHeap(std::move(ResourceHeap)), ImageHeap(std::move(ImageHeap)),
      SamplerHeap(std::move(SamplerHeap)), BoundRanges(std::move(BoundRanges)),
      RootConstants(RootConstants), GroupCount(GroupCount),
      ExecutionGuard(ExecutionGuard) {}

PreparedDispatch::PreparedDispatch(DispatchStorage Storage,
                                   ArrayRef<uint8_t> RootConstants,
                                   std::array<uint32_t, 3> GroupCount,
                                   const FemeExecutionGuard *ExecutionGuard)
    : BorrowedStorage(Storage), RootConstants(RootConstants),
      GroupCount(GroupCount), ExecutionGuard(ExecutionGuard) {}

PreparedDispatch PreparedDispatch::create(ResourceInfoView Info,
                                          const DispatchResources &Resources,
                                          std::array<uint32_t, 3> GroupCount) {
  return cantFail(createChecked(Info, Resources, GroupCount));
}

Expected<PreparedDispatch>
PreparedDispatch::createChecked(ResourceInfoView Info,
                                const DispatchResources &Resources,
                                std::array<uint32_t, 3> GroupCount) {
  if (Resources.Materialized) {
    PreparedDispatch Prepared(*Resources.Materialized, Resources.RootConstants,
                              GroupCount, Resources.ExecutionGuard);
    Prepared.RayContext = Resources.RayContext;
    return Prepared;
  }
  auto Sizes = getDispatchHeapSizes(Info, Resources);
  if (!Sizes)
    return Sizes.takeError();
  std::vector<PreparedBoundResourceRange> BoundRanges(Sizes->Ranges);
  auto Buffers = materializeHeap<FemeDescriptor>(
      Info.BoundRanges, BoundResourceClass::Buffer,
      Info.ReservedResourceHeapSize, Resources.BoundResources,
      Resources.ResourceHeap, Sizes->Buffers, BoundRanges);
  auto Images = materializeHeap<FemeImageDescriptor>(
      Info.BoundRanges, BoundResourceClass::Image, Info.ReservedImageHeapSize,
      Resources.BoundImages, Resources.ImageHeap, Sizes->Images, BoundRanges);
  auto Samplers = materializeHeap<FemeSamplerDescriptor>(
      Info.BoundRanges, BoundResourceClass::Sampler,
      Info.ReservedSamplerHeapSize, Resources.BoundSamplers,
      Resources.SamplerHeap, Sizes->Samplers, BoundRanges);
  PreparedDispatch Prepared(std::move(Buffers), std::move(Images),
                            std::move(Samplers), std::move(BoundRanges),
                            Resources.RootConstants, GroupCount,
                            Resources.ExecutionGuard);
  Prepared.RayContext = Resources.RayContext;
  return Prepared;
}

Expected<PreparedDispatch> PreparedDispatch::createBorrowedChecked(
    ResourceInfoView Info, const DispatchResources &Resources,
    std::array<uint32_t, 3> GroupCount, DispatchStorage Storage) {
  if (Resources.Materialized)
    return createChecked(Info, Resources, GroupCount);
  auto Sizes = getDispatchHeapSizes(Info, Resources);
  if (!Sizes)
    return Sizes.takeError();
  if (Storage.ResourceHeap.size() < Sizes->Buffers ||
      Storage.ImageHeap.size() < Sizes->Images ||
      Storage.SamplerHeap.size() < Sizes->Samplers ||
      Storage.BoundRanges.size() < Sizes->Ranges)
    return createStringError(inconvertibleErrorCode(),
                             "borrowed dispatch storage too small");
  Storage.ResourceHeap = Storage.ResourceHeap.take_front(Sizes->Buffers);
  Storage.ImageHeap = Storage.ImageHeap.take_front(Sizes->Images);
  Storage.SamplerHeap = Storage.SamplerHeap.take_front(Sizes->Samplers);
  Storage.BoundRanges = Storage.BoundRanges.take_front(Sizes->Ranges);
  std::fill(Storage.ResourceHeap.begin(), Storage.ResourceHeap.end(),
            FemeDescriptor{});
  std::fill(Storage.ImageHeap.begin(), Storage.ImageHeap.end(),
            FemeImageDescriptor{});
  std::fill(Storage.SamplerHeap.begin(), Storage.SamplerHeap.end(),
            FemeSamplerDescriptor{});
  std::fill(Storage.BoundRanges.begin(), Storage.BoundRanges.end(),
            PreparedBoundResourceRange{});
  materializeHeapInto<FemeDescriptor>(
      Info.BoundRanges, BoundResourceClass::Buffer,
      Info.ReservedResourceHeapSize, Resources.BoundResources,
      Resources.ResourceHeap, Storage.ResourceHeap, Storage.BoundRanges);
  materializeHeapInto<FemeImageDescriptor>(
      Info.BoundRanges, BoundResourceClass::Image, Info.ReservedImageHeapSize,
      Resources.BoundImages, Resources.ImageHeap, Storage.ImageHeap,
      Storage.BoundRanges);
  materializeHeapInto<FemeSamplerDescriptor>(
      Info.BoundRanges, BoundResourceClass::Sampler,
      Info.ReservedSamplerHeapSize, Resources.BoundSamplers,
      Resources.SamplerHeap, Storage.SamplerHeap, Storage.BoundRanges);
  PreparedDispatch Prepared(Storage, Resources.RootConstants, GroupCount,
                            Resources.ExecutionGuard);
  Prepared.RayContext = Resources.RayContext;
  return Prepared;
}

FemeDispatchArgs
PreparedDispatch::argsFor(std::array<uint32_t, 3> GroupID,
                          MutableArrayRef<uint8_t> GroupShared) const {
  FemeDispatchArgs Args{};
  ArrayRef<FemeDescriptor> Buffers = ResourceHeap;
  ArrayRef<FemeImageDescriptor> Images = ImageHeap;
  ArrayRef<FemeSamplerDescriptor> Samplers = SamplerHeap;
  if (BorrowedStorage) {
    Buffers = BorrowedStorage->ResourceHeap;
    Images = BorrowedStorage->ImageHeap;
    Samplers = BorrowedStorage->SamplerHeap;
  }
  Args.Resources.ResourceHeap = Buffers.data();
  Args.Resources.ResourceHeapCount = static_cast<uint32_t>(Buffers.size());
  Args.Resources.ImageHeap = Images.data();
  Args.Resources.ImageHeapCount = static_cast<uint32_t>(Images.size());
  Args.Resources.SamplerHeap = Samplers.data();
  Args.Resources.SamplerHeapCount = static_cast<uint32_t>(Samplers.size());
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
  Args.RayContext = RayContext;
  auto Ranges = getBoundResourceRanges();
  Args.BoundRanges = Ranges.data();
  Args.BoundRangeCount = static_cast<uint32_t>(Ranges.size());
  return Args;
}

void invokeGroup(EntryPointFn EntryFn, const PreparedDispatch &Prepared,
                 std::array<uint32_t, 3> GroupID,
                 MutableArrayRef<uint8_t> GroupShared) {
  FemeDispatchArgs Args = Prepared.argsFor(GroupID, GroupShared);
  EntryFn(&Args);
}

void runDispatch(EntryPointFn EntryFn, ResourceInfoView Info,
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
PreparedVertexBatch::create(ResourceInfoView Info,
                            const VertexResources &Resources) {
  PreparedVertexBatch Batch(
      batchResourceHeap(Info, Resources), batchImageHeap(Info, Resources),
      batchSamplerHeap(Info, Resources), Resources.RootConstants,
      Resources.InputLayout, Resources.Inputs, Resources.OutputLayout,
      Resources.Outputs, Resources.Invocations);
  attachBatchResources(Info, Resources, &Batch.BoundRanges,
                       Batch.ShaderResources);
  Batch.RayContext = Resources.RayContext;
  return Batch;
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
  Args.RayContext = RayContext;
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
PreparedFragmentBatch::create(ResourceInfoView Info,
                              const FragmentResources &Resources) {
  PreparedFragmentBatch Batch(
      batchResourceHeap(Info, Resources), batchImageHeap(Info, Resources),
      batchSamplerHeap(Info, Resources), Resources.RootConstants,
      Resources.InputLayout, Resources.Inputs, Resources.OutputLayout,
      Resources.Outputs, Resources.Invocations, Resources.Results,
      Resources.SubpassInputHeap, Resources.Primitives, Resources.VertexInputs,
      Resources.VertexInputLayout, Resources.SamplePositions);
  attachBatchResources(Info, Resources, &Batch.BoundRanges,
                       Batch.ShaderResources);
  Batch.RayContext = Resources.RayContext;
  return Batch;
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
  Args.RayContext = RayContext;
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

PreparedPatchBatch PreparedPatchBatch::create(ResourceInfoView Info,
                                              const PatchResources &Resources) {
  PreparedPatchBatch Batch(
      batchResourceHeap(Info, Resources), batchImageHeap(Info, Resources),
      batchSamplerHeap(Info, Resources), Resources.RootConstants,
      Resources.InputLayout, Resources.Inputs, Resources.OutputLayout,
      Resources.Outputs, Resources.OutputControlPointCount,
      Resources.InputPatchControlPointCount, Resources.PrimitiveID,
      Resources.ViewIndex);
  Batch.RayContext = Resources.RayContext;
  attachBatchResources(Info, Resources, &Batch.BoundRanges,
                       Batch.ShaderResources);
  return Batch;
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
  Args.RayContext = RayContext;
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
PreparedPatchConstantBatch::create(ResourceInfoView Info,
                                   const PatchConstantResources &Resources) {
  PreparedPatchConstantBatch Batch(
      batchResourceHeap(Info, Resources), batchImageHeap(Info, Resources),
      batchSamplerHeap(Info, Resources), Resources.RootConstants,
      Resources.InputLayout, Resources.Inputs, Resources.InputPatchLayout,
      Resources.InputPatch, Resources.OutputLayout, Resources.Outputs,
      Resources.PerVertexOutputLayout, Resources.PerVertexOutputs,
      Resources.OutputControlPointCount, Resources.InputPatchControlPointCount,
      Resources.PrimitiveID, Resources.ViewIndex);
  Batch.RayContext = Resources.RayContext;
  attachBatchResources(Info, Resources, &Batch.BoundRanges,
                       Batch.ShaderResources);
  return Batch;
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
  Args.RayContext = RayContext;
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
PreparedDomainBatch::create(ResourceInfoView Info,
                            const DomainResources &Resources) {
  PreparedDomainBatch Batch(
      batchResourceHeap(Info, Resources), batchImageHeap(Info, Resources),
      batchSamplerHeap(Info, Resources), Resources.RootConstants,
      Resources.InputLayout, Resources.Inputs, Resources.PatchConstantLayout,
      Resources.PatchConstants, Resources.OutputLayout, Resources.Outputs,
      Resources.Invocations, Resources.OutputControlPointCount);
  Batch.RayContext = Resources.RayContext;
  attachBatchResources(Info, Resources, &Batch.BoundRanges,
                       Batch.ShaderResources);
  return Batch;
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
  Args.RayContext = RayContext;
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
PreparedGeometryBatch::create(ResourceInfoView Info,
                              const GeometryResources &Resources) {
  PreparedGeometryBatch Batch(
      batchResourceHeap(Info, Resources), batchImageHeap(Info, Resources),
      batchSamplerHeap(Info, Resources), Resources.RootConstants,
      Resources.InputLayout, Resources.Inputs, Resources.OutputLayout,
      Resources.Outputs, Resources.Invocations, Resources.VerticesPerPrimitive,
      Resources.MaxVerticesPerStream, Resources.OutputScalarsPerVertex,
      Resources.StreamCount, Resources.EmittedVertices,
      Resources.EmittedVertexCounts, Resources.StripEndsAfter);
  Batch.RayContext = Resources.RayContext;
  attachBatchResources(Info, Resources, &Batch.BoundRanges,
                       Batch.ShaderResources);
  return Batch;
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
  Args.RayContext = RayContext;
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

PreparedMeshBatch PreparedMeshBatch::create(ResourceInfoView Info,
                                            const MeshResources &Resources) {
  PreparedMeshBatch Batch(
      batchResourceHeap(Info, Resources), batchImageHeap(Info, Resources),
      batchSamplerHeap(Info, Resources), Resources.RootConstants,
      Resources.GroupID, Resources.GroupCount, Resources.DrawID,
      Resources.GroupShared, Resources.MaxOutputVertices,
      Resources.MaxOutputPrimitives, Resources.OutputTopology,
      Resources.VertexOutputLayout, Resources.VertexOutputs,
      Resources.PrimitiveOutputLayout, Resources.PrimitiveOutputs,
      Resources.PrimitiveIndices, Resources.ActualVertexCount,
      Resources.ActualPrimitiveCount, Resources.PayloadLayout,
      Resources.Payload);
  Batch.RayContext = Resources.RayContext;
  attachBatchResources(Info, Resources, nullptr, Batch.ShaderResources);
  return Batch;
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
  Args.RayContext = RayContext;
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

PreparedTaskBatch PreparedTaskBatch::create(ResourceInfoView Info,
                                            const TaskResources &Resources) {
  PreparedTaskBatch Batch(
      batchResourceHeap(Info, Resources), batchImageHeap(Info, Resources),
      batchSamplerHeap(Info, Resources), Resources.RootConstants,
      Resources.GroupID, Resources.GroupCount, Resources.DrawID,
      Resources.GroupShared, Resources.Payload, Resources.MeshGroupCount);
  Batch.RayContext = Resources.RayContext;
  attachBatchResources(Info, Resources, nullptr, Batch.ShaderResources);
  return Batch;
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
  Args.RayContext = RayContext;
  return Args;
}

} // namespace feme::cpu
