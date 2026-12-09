//===- ExecutableStage.cpp - CPU native stage runtime ---------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Target/CPU/ExecutableStage.h"

#include "llvm/ADT/STLExtras.h"

using namespace llvm;
using namespace feme;
using namespace feme::cpu;

ExecutableStage::ExecutableStage(
    StorageOwner Storage, void *EntryFn, ShaderStage Stage,
    ResourceInfoView Info, unsigned WaveSize, std::array<uint32_t, 3> GroupSize,
    GroupSharedRequirements GroupSharedReqs, uint32_t SideEffectFlags,
    ArrayRef<uint8_t> Signature, bool SupportsExecutionGuard,
    bool SupportsRuntimeBindings)
    : EntryFn(EntryFn), Stage(Stage), WaveSize(WaveSize), GroupSize(GroupSize),
      GroupSharedReqs(GroupSharedReqs), SideEffectFlags(SideEffectFlags),
      SupportsExecutionGuard(SupportsExecutionGuard),
      SupportsRuntimeBindings(SupportsRuntimeBindings),
      Storage(std::move(Storage)), Info(Info), Signature(Signature) {}

ExecutableStage::~ExecutableStage() = default;
ExecutableStage::ExecutableStage(ExecutableStage &&) noexcept = default;
ExecutableStage &
ExecutableStage::operator=(ExecutableStage &&) noexcept = default;

Error ExecutableStage::invokeGroup(const PreparedDispatch &Prepared,
                                   std::array<uint32_t, 3> GroupID,
                                   MutableArrayRef<uint8_t> GroupShared) const {
  if (Stage != ShaderStage::Compute)
    return createStringError(inconvertibleErrorCode(),
                             "invokeGroup is only legal for compute stages");
  auto Ranges = Prepared.getBoundResourceRanges();
  if (!Ranges.empty() && !SupportsRuntimeBindings)
    return createStringError(inconvertibleErrorCode(),
                             "compute stage has no runtime-binding support");
  if (llvm::any_of(
          Info.BoundRanges,
          [](const auto &Range) { return Range.RangeSize == UINT32_MAX; }) &&
      Ranges.size() != Info.BoundRanges.size())
    return createStringError(inconvertibleErrorCode(),
                             "runtime bound range table has the wrong extent");
  if (const auto *Guard = Prepared.getExecutionGuard()) {
    if (!SupportsExecutionGuard)
      return createStringError(inconvertibleErrorCode(),
                               "compute stage has no execution-guard support");
    if (!Guard->Validate || !Guard->RecordFailure)
      return createStringError(inconvertibleErrorCode(),
                               "execution guard requires both callbacks");
  }
  std::unique_lock<std::mutex> ReferenceLock;
  if (ReferenceInvocationMutex)
    ReferenceLock = std::unique_lock<std::mutex>(*ReferenceInvocationMutex);
  feme::cpu::invokeGroup(reinterpret_cast<EntryPointFn>(EntryFn), Prepared,
                         GroupID, GroupShared);
  return Error::success();
}

Error ExecutableStage::invokeVertices(
    const PreparedVertexBatch &Prepared) const {
  if (Stage != ShaderStage::Vertex)
    return createStringError(inconvertibleErrorCode(),
                             "invokeVertices is only legal for vertex stages");
  FemeVertexArgs Args = Prepared.args();
  reinterpret_cast<VertexEntryPointFn>(EntryFn)(&Args);
  return Error::success();
}

Error ExecutableStage::invokeFragments(
    const PreparedFragmentBatch &Prepared) const {
  if (Stage != ShaderStage::Fragment)
    return createStringError(
        inconvertibleErrorCode(),
        "invokeFragments is only legal for fragment stages");
  FemeFragmentArgs Args = Prepared.args();
  reinterpret_cast<FragmentEntryPointFn>(EntryFn)(&Args);
  return Error::success();
}

Error ExecutableStage::invokePatch(const PreparedPatchBatch &Prepared) const {
  if (Stage != ShaderStage::Hull)
    return createStringError(inconvertibleErrorCode(),
                             "invokePatch is only legal for hull stages");
  FemePatchArgs Args = Prepared.args();
  reinterpret_cast<PatchEntryPointFn>(EntryFn)(&Args);
  return Error::success();
}

Error ExecutableStage::invokePatchConstant(
    const PreparedPatchConstantBatch &Prepared) const {
  if (Stage != ShaderStage::Hull)
    return createStringError(
        inconvertibleErrorCode(),
        "invokePatchConstant is only legal for hull stages");
  FemePatchConstantArgs Args = Prepared.args();
  reinterpret_cast<PatchConstantEntryPointFn>(EntryFn)(&Args);
  return Error::success();
}

Error ExecutableStage::invokeDomain(const PreparedDomainBatch &Prepared) const {
  if (Stage != ShaderStage::Domain)
    return createStringError(inconvertibleErrorCode(),
                             "invokeDomain is only legal for domain stages");
  FemeDomainArgs Args = Prepared.args();
  reinterpret_cast<DomainEntryPointFn>(EntryFn)(&Args);
  return Error::success();
}

Error ExecutableStage::invokeGeometry(
    const PreparedGeometryBatch &Prepared) const {
  if (Stage != ShaderStage::Geometry)
    return createStringError(
        inconvertibleErrorCode(),
        "invokeGeometry is only legal for geometry stages");
  FemeGeometryArgs Args = Prepared.args();
  reinterpret_cast<GeometryEntryPointFn>(EntryFn)(&Args);
  return Error::success();
}

Error ExecutableStage::invokeMesh(const PreparedMeshBatch &Prepared) const {
  if (Stage != ShaderStage::Mesh)
    return createStringError(inconvertibleErrorCode(),
                             "invokeMesh is only legal for mesh stages");
  FemeMeshArgs Args = Prepared.args();
  reinterpret_cast<MeshEntryPointFn>(EntryFn)(&Args);
  return Error::success();
}

Error ExecutableStage::invokeTask(const PreparedTaskBatch &Prepared) const {
  if (Stage != ShaderStage::Amplification)
    return createStringError(inconvertibleErrorCode(),
                             "invokeTask is only legal for task stages");
  FemeTaskArgs Args = Prepared.args();
  reinterpret_cast<TaskEntryPointFn>(EntryFn)(&Args);
  return Error::success();
}

StageArtifactInfo StageArtifactInfo::fromResourceInfo(ResourceInfoView Info) {
  StageArtifactInfo Artifact;
  Artifact.RootConstantSize = Info.RootConstantSize;
  Artifact.RootConstantSpace = Info.RootConstantSpace;
  Artifact.RootConstantRegister = Info.RootConstantRegister;
  Artifact.RootConstantMinOffset = Info.RootConstantMinOffset;
  Artifact.Flags =
      Info.UsesSamplerHeap ? FEME_CPU_ARTIFACT_USES_SAMPLER_HEAP : 0u;
  Artifact.StaticHeapIndices.assign(Info.StaticHeapIndices.begin(),
                                    Info.StaticHeapIndices.end());
  Artifact.ReservedResourceHeapSize = Info.ReservedResourceHeapSize;
  Artifact.ReservedImageHeapSize = Info.ReservedImageHeapSize;
  Artifact.ReservedSamplerHeapSize = Info.ReservedSamplerHeapSize;
  Artifact.BoundRanges.assign(Info.BoundRanges.begin(), Info.BoundRanges.end());
  return Artifact;
}

StageArtifactInfo ExecutableStage::getArtifactInfo() const {
  StageArtifactInfo Artifact = StageArtifactInfo::fromResourceInfo(Info);
  Artifact.Stage = Stage;
  Artifact.WaveSize = WaveSize;
  Artifact.GroupSize[0] = GroupSize[0];
  Artifact.GroupSize[1] = GroupSize[1];
  Artifact.GroupSize[2] = GroupSize[2];
  Artifact.GroupSharedSize = static_cast<uint32_t>(GroupSharedReqs.Size);
  Artifact.GroupSharedAlign = static_cast<uint32_t>(GroupSharedReqs.Alignment);
  Artifact.Flags |= SideEffectFlags;
  Artifact.Signature.assign(Signature.begin(), Signature.end());
  return Artifact;
}
