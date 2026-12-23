//===- ResourceHeap.h - CPU target physical heap materialization -*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file declares host-side helpers that prepare the ABI argument blocks
// compiled CPU-target stages consume: the compute dispatch ABI
// (`PreparedDispatch`) and roadmap R28's vertex/fragment batch ABIs
// (`PreparedVertexBatch`/`PreparedFragmentBatch`). Every one materializes the
// physical resource heap once from `ResourceInfo` plus caller-owned resources,
// then builds cheap by-value `Feme*Args` structs that borrow that prepared
// state.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TARGET_CPU_RESOURCEHEAP_H
#define FEME_TARGET_CPU_RESOURCEHEAP_H

#include "feme/Target/CPU/ResourceInfo.h"
#include "feme/Target/CPU/RuntimeABI.h"

#include "llvm/ADT/ArrayRef.h"

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

namespace feme::cpu {

/// One traditionally-bound *buffer* range's host-side descriptors, matched
/// to a `BoundResourceRange` of class `Buffer` by namespace/space/register.
struct BoundResourceBinding {
  uint32_t Space = 0;
  uint32_t BaseRegister = 0;
  llvm::ArrayRef<FemeDescriptor> Descriptors;
  BoundResourceNamespace Namespace = BoundResourceNamespace::Unspecified;
};

/// Rejects ambiguous unqualified bindings and invalid or duplicate qualified
/// bindings. Unqualified bindings retain their legacy meaning when only one
/// register namespace is reflected at that identity.
llvm::Error
validateBoundResourceBindings(ResourceInfoView Info,
                              llvm::ArrayRef<BoundResourceBinding> Bindings);

/// The same, for a bound sampled/storage image range
/// (`BoundResourceClass::Image`), whose descriptors land in the image heap.
struct BoundImageBinding {
  uint32_t Space = 0;
  uint32_t BaseRegister = 0;
  llvm::ArrayRef<FemeImageDescriptor> Descriptors;
  BoundResourceNamespace Namespace = BoundResourceNamespace::Unspecified;
};

/// The image counterpart of validateBoundResourceBindings, admitting only
/// SRV/UAV qualification or an unambiguous legacy unqualified binding.
llvm::Error
validateBoundImageBindings(ResourceInfoView Info,
                           llvm::ArrayRef<BoundImageBinding> Bindings);

/// The same, for a bound sampler range (`BoundResourceClass::Sampler`).
struct BoundSamplerBinding {
  uint32_t Space = 0;
  uint32_t BaseRegister = 0;
  llvm::ArrayRef<FemeSamplerDescriptor> Descriptors;
};

/// A dispatch-owned range's actual extent in its class-specific physical heap.
/// Entries correspond to ResourceInfo::BoundRanges, not host binding order.
/// An unbounded declaration consumes only its supplied descriptors, after the
/// finite prefix and dynamic heap; an absent binding has an empty extent.
using PreparedBoundResourceRange = FemeBoundResourceRange;

/// Builds the physical resource heap a compiled stage indexes: \p Info's
/// reserved prefix, with each `BoundResourceClass::Buffer` range filled from
/// the matching \p Bindings entry, followed by \p DynamicHeap and the supplied
/// descriptors of any UINT32_MAX ranges. Such ranges have no reserved prefix.
/// Bindings must satisfy validateBoundResourceBindings; low-level preparation
/// treats binding/extent violations as contract errors. JIT dispatch returns
/// these errors. Host materialization does not enable shader admission.
std::vector<FemeDescriptor>
materializeResourceHeap(ResourceInfoView Info,
                        llvm::ArrayRef<BoundResourceBinding> Bindings,
                        llvm::ArrayRef<FemeDescriptor> DynamicHeap);

/// The image-heap counterpart of `materializeResourceHeap`: \p Info's
/// `ReservedImageHeapSize` prefix filled from the `BoundResourceClass::Image`
/// ranges, followed by \p DynamicHeap (a bindless heap the shader indexes
/// directly) and any runtime-sized ranges.
/// Bindings must satisfy validateBoundImageBindings; low-level preparation
/// treats violations as contract errors. JIT dispatch returns these errors.
std::vector<FemeImageDescriptor>
materializeImageHeap(ResourceInfoView Info,
                     llvm::ArrayRef<BoundImageBinding> Bindings,
                     llvm::ArrayRef<FemeImageDescriptor> DynamicHeap);

/// The sampler-heap counterpart of `materializeResourceHeap`.
std::vector<FemeSamplerDescriptor>
materializeSamplerHeap(ResourceInfoView Info,
                       llvm::ArrayRef<BoundSamplerBinding> Bindings,
                       llvm::ArrayRef<FemeSamplerDescriptor> DynamicHeap);

struct DispatchStorage;

struct DispatchResources {
  llvm::ArrayRef<FemeDescriptor> ResourceHeap;
  llvm::ArrayRef<BoundResourceBinding> BoundResources;
  llvm::ArrayRef<BoundImageBinding> BoundImages;
  llvm::ArrayRef<BoundSamplerBinding> BoundSamplers;
  llvm::ArrayRef<FemeImageDescriptor> ImageHeap;
  llvm::ArrayRef<FemeSamplerDescriptor> SamplerHeap;
  llvm::ArrayRef<uint8_t> RootConstants;
  /// Borrowed through invocation; only opt-in compute stages consume this.
  /// RecordFailure must persist the first failure for subsequent polls.
  const FemeExecutionGuard *ExecutionGuard = nullptr;
  /// Borrowed through invocation; the context inline ray queries call into
  /// (see FemeDispatchArgs::RayContext).
  const FemeRayContext *RayContext = nullptr;
  /// Borrowed through invocation; when set, the caller's materialized heaps
  /// and range table, used instead of the bindings and heaps above.
  const DispatchStorage *Materialized = nullptr;
};

/// Caller-owned physical heaps and optional runtime range table. Storage must
/// not overlap inputs or other output arrays and must outlive prepared views.
struct DispatchStorage {
  llvm::MutableArrayRef<FemeDescriptor> ResourceHeap;
  llvm::MutableArrayRef<FemeImageDescriptor> ImageHeap;
  llvm::MutableArrayRef<FemeSamplerDescriptor> SamplerHeap;
  llvm::MutableArrayRef<PreparedBoundResourceRange> BoundRanges;
};

using EntryPointFn = void (*)(const FemeDispatchArgs *);
using VertexEntryPointFn = void (*)(const FemeVertexArgs *);
using FragmentEntryPointFn = void (*)(const FemeFragmentArgs *);
using PatchEntryPointFn = void (*)(const FemePatchArgs *);
using PatchConstantEntryPointFn = void (*)(const FemePatchConstantArgs *);
using DomainEntryPointFn = void (*)(const FemeDomainArgs *);
using GeometryEntryPointFn = void (*)(const FemeGeometryArgs *);
using MeshEntryPointFn = void (*)(const FemeMeshArgs *);
using TaskEntryPointFn = void (*)(const FemeTaskArgs *);

class PreparedDispatch {
public:
  /// Validates bindings and physical extents before allocating or copying.
  /// UINT32_MAX range sizes use the matching binding's runtime descriptor
  /// count, never a guessed finite shader declaration.
  static llvm::Expected<PreparedDispatch>
  createChecked(ResourceInfoView Info, const DispatchResources &Resources,
                std::array<uint32_t, 3> GroupCount);

  /// Validates bindings, extents and every output capacity before writing.
  /// Only required prefixes are written and borrowed; preparing again
  /// invalidates earlier views. Copies alias the same borrowed storage.
  /// Successful preparation does not allocate.
  static llvm::Expected<PreparedDispatch> createBorrowedChecked(
      ResourceInfoView Info, const DispatchResources &Resources,
      std::array<uint32_t, 3> GroupCount, DispatchStorage Storage);

  /// Low-level counterpart: invalid inputs are contract errors.
  static PreparedDispatch create(ResourceInfoView Info,
                                 const DispatchResources &Resources,
                                 std::array<uint32_t, 3> GroupCount);

  FemeDispatchArgs argsFor(std::array<uint32_t, 3> GroupID,
                           llvm::MutableArrayRef<uint8_t> GroupShared) const;
  const FemeExecutionGuard *getExecutionGuard() const { return ExecutionGuard; }
  const FemeRayContext *getRayContext() const { return RayContext; }
  /// Empty for finite-only dispatches; otherwise includes every reflected
  /// range.
  llvm::ArrayRef<PreparedBoundResourceRange> getBoundResourceRanges() const {
    if (BorrowedStorage)
      return BorrowedStorage->BoundRanges;
    return BoundRanges;
  }

private:
  PreparedDispatch(DispatchStorage Storage,
                   llvm::ArrayRef<uint8_t> RootConstants,
                   std::array<uint32_t, 3> GroupCount,
                   const FemeExecutionGuard *ExecutionGuard);

  PreparedDispatch(std::vector<FemeDescriptor> ResourceHeap,
                   std::vector<FemeImageDescriptor> ImageHeap,
                   std::vector<FemeSamplerDescriptor> SamplerHeap,
                   std::vector<PreparedBoundResourceRange> BoundRanges,
                   llvm::ArrayRef<uint8_t> RootConstants,
                   std::array<uint32_t, 3> GroupCount,
                   const FemeExecutionGuard *ExecutionGuard);

  std::vector<FemeDescriptor> ResourceHeap;
  std::vector<FemeImageDescriptor> ImageHeap;
  std::vector<FemeSamplerDescriptor> SamplerHeap;
  std::vector<PreparedBoundResourceRange> BoundRanges;
  std::optional<DispatchStorage> BorrowedStorage;
  llvm::ArrayRef<uint8_t> RootConstants;
  std::array<uint32_t, 3> GroupCount;
  const FemeExecutionGuard *ExecutionGuard;
  const FemeRayContext *RayContext = nullptr;
};

void invokeGroup(EntryPointFn EntryFn, const PreparedDispatch &Prepared,
                 std::array<uint32_t, 3> GroupID,
                 llvm::MutableArrayRef<uint8_t> GroupShared);

void runDispatch(EntryPointFn EntryFn, ResourceInfoView Info,
                 const DispatchResources &Resources,
                 std::array<uint32_t, 3> GroupCount);

/// Caller-owned storage and invocation records for one vertex batch.
struct VertexResources {
  llvm::ArrayRef<FemeDescriptor> ResourceHeap;
  llvm::ArrayRef<BoundResourceBinding> BoundResources;
  llvm::ArrayRef<BoundImageBinding> BoundImages;
  llvm::ArrayRef<BoundSamplerBinding> BoundSamplers;
  llvm::ArrayRef<FemeImageDescriptor> ImageHeap;
  llvm::ArrayRef<FemeSamplerDescriptor> SamplerHeap;
  llvm::ArrayRef<uint8_t> RootConstants;
  const FemeStageLayout *InputLayout = nullptr;
  const void *Inputs = nullptr;
  const FemeStageLayout *OutputLayout = nullptr;
  void *Outputs = nullptr;
  llvm::ArrayRef<FemeVertexInvocation> Invocations;
  /// Borrowed through invocation; the context inline ray queries call into.
  const FemeRayContext *RayContext = nullptr;
  /// Borrowed through invocation; when set, the caller's materialized heaps
  /// and range table, used instead of the bindings and heaps above.
  const DispatchStorage *Materialized = nullptr;
};

/// One prepared vertex batch: materialized resources plus borrowed stage
/// storage and invocation records. The caller owns the stage-storage blocks and
/// invocation array and must keep them alive through the `invokeVertices`
/// call that consumes this object.
class PreparedVertexBatch {
public:
  static PreparedVertexBatch create(ResourceInfoView Info,
                                    const VertexResources &Resources);

  FemeVertexArgs args() const;

private:
  PreparedVertexBatch(std::vector<FemeDescriptor> ResourceHeap,
                      std::vector<FemeImageDescriptor> ImageHeap,
                      std::vector<FemeSamplerDescriptor> SamplerHeap,
                      llvm::ArrayRef<uint8_t> RootConstants,
                      const FemeStageLayout *InputLayout, const void *Inputs,
                      const FemeStageLayout *OutputLayout, void *Outputs,
                      llvm::ArrayRef<FemeVertexInvocation> Invocations);

  std::vector<FemeDescriptor> ResourceHeap;
  std::vector<FemeImageDescriptor> ImageHeap;
  std::vector<FemeSamplerDescriptor> SamplerHeap;
  llvm::ArrayRef<uint8_t> RootConstants;
  FemeShaderResources ShaderResources{};
  /// Runtime-sized range extents; empty when every range is finite.
  std::vector<PreparedBoundResourceRange> BoundRanges;
  const FemeStageLayout *InputLayout = nullptr;
  const void *Inputs = nullptr;
  const FemeStageLayout *OutputLayout = nullptr;
  void *Outputs = nullptr;
  llvm::ArrayRef<FemeVertexInvocation> Invocations;
  const FemeRayContext *RayContext = nullptr;
};

/// Caller-owned storage and invocation/result records for one fragment batch.
struct FragmentResources {
  llvm::ArrayRef<FemeDescriptor> ResourceHeap;
  llvm::ArrayRef<BoundResourceBinding> BoundResources;
  llvm::ArrayRef<BoundImageBinding> BoundImages;
  llvm::ArrayRef<BoundSamplerBinding> BoundSamplers;
  llvm::ArrayRef<FemeImageDescriptor> ImageHeap;
  llvm::ArrayRef<FemeSamplerDescriptor> SamplerHeap;
  llvm::ArrayRef<uint8_t> RootConstants;
  const FemeStageLayout *InputLayout = nullptr;
  const void *Inputs = nullptr;
  const FemeStageLayout *OutputLayout = nullptr;
  void *Outputs = nullptr;
  llvm::ArrayRef<FemeFragmentInvocation> Invocations;
  llvm::MutableArrayRef<FemeFragmentResult> Results;
  /// (roadmap F8a) One `FemeImageDescriptor` per logical input-attachment
  /// index, built fresh for every draw from the currently-bound
  /// dynamic-rendering color/depth/stencil attachments (not from
  /// `VkDescriptorSet` state) -- see `FemeShaderResources::
  /// SubpassInputHeap`'s comment. Passed straight through, unlike
  /// `ImageHeap` above: there is no compile-time-declared bound range to
  /// materialize a reserved prefix for.
  llvm::ArrayRef<FemeImageDescriptor> SubpassInputHeap;
  /// (Roadmap L115(b)) Per-quad primitive geometry for pull-model
  /// interpolation (`InterpolateAt{Centroid,Sample,Offset}`); empty when
  /// the fragment stage never calls one of those -- see
  /// `FemeFragmentArgs::Primitives`'s own comment.
  llvm::ArrayRef<FemeFragmentPrimitive> Primitives;
  /// (Roadmap L115(b)) Raw (pre-interpolation) per-vertex input storage,
  /// `3 * Invocations.size()` slots -- addressed with `VertexInputLayout`
  /// below, *not* `InputLayout` above (they describe the same signature
  /// but different invocation counts, hence different byte strides) --
  /// see `FemeFragmentArgs::VertexInputs`'s own comment. Null under the
  /// same condition as `Primitives`.
  const void *VertexInputs = nullptr;
  /// (Roadmap L115(b) follow-up) Layout describing `VertexInputs` above.
  /// Null under the same condition as `Primitives`/`VertexInputs`.
  const FemeStageLayout *VertexInputLayout = nullptr;
  /// (Roadmap L115(b)) Fixed per-sample offsets `InterpolateAtSample`
  /// resolves its own sample-index operand against; empty under the same
  /// condition as `Primitives` -- see `FemeFragmentArgs::SamplePositions`'s
  /// own comment.
  llvm::ArrayRef<std::array<float, 2>> SamplePositions;
  /// Borrowed through invocation; the context inline ray queries call into.
  const FemeRayContext *RayContext = nullptr;
  /// Borrowed through invocation; when set, the caller's materialized heaps
  /// and range table, used instead of the bindings and heaps above.
  const DispatchStorage *Materialized = nullptr;
};

/// One prepared fragment batch: materialized resources plus borrowed stage
/// storage and quad records.
class PreparedFragmentBatch {
public:
  static PreparedFragmentBatch create(ResourceInfoView Info,
                                      const FragmentResources &Resources);

  FemeFragmentArgs args() const;

private:
  PreparedFragmentBatch(std::vector<FemeDescriptor> ResourceHeap,
                        std::vector<FemeImageDescriptor> ImageHeap,
                        std::vector<FemeSamplerDescriptor> SamplerHeap,
                        llvm::ArrayRef<uint8_t> RootConstants,
                        const FemeStageLayout *InputLayout, const void *Inputs,
                        const FemeStageLayout *OutputLayout, void *Outputs,
                        llvm::ArrayRef<FemeFragmentInvocation> Invocations,
                        llvm::MutableArrayRef<FemeFragmentResult> Results,
                        llvm::ArrayRef<FemeImageDescriptor> SubpassInputHeap,
                        llvm::ArrayRef<FemeFragmentPrimitive> Primitives,
                        const void *VertexInputs,
                        const FemeStageLayout *VertexInputLayout,
                        llvm::ArrayRef<std::array<float, 2>> SamplePositions);

  std::vector<FemeDescriptor> ResourceHeap;
  std::vector<FemeImageDescriptor> ImageHeap;
  std::vector<FemeSamplerDescriptor> SamplerHeap;
  llvm::ArrayRef<uint8_t> RootConstants;
  FemeShaderResources ShaderResources{};
  /// Runtime-sized range extents; empty when every range is finite.
  std::vector<PreparedBoundResourceRange> BoundRanges;
  const FemeStageLayout *InputLayout = nullptr;
  const void *Inputs = nullptr;
  const FemeStageLayout *OutputLayout = nullptr;
  void *Outputs = nullptr;
  llvm::ArrayRef<FemeFragmentInvocation> Invocations;
  llvm::MutableArrayRef<FemeFragmentResult> Results;
  llvm::ArrayRef<FemeImageDescriptor> SubpassInputHeap;
  /// (Roadmap L115(b)) Mirrors `FragmentResources`'s own fields of the
  /// same name -- see `FemeFragmentArgs::Primitives`/`VertexInputs`/
  /// `SamplePositions`'s own comments.
  llvm::ArrayRef<FemeFragmentPrimitive> Primitives;
  const void *VertexInputs = nullptr;
  const FemeStageLayout *VertexInputLayout = nullptr;
  llvm::ArrayRef<std::array<float, 2>> SamplePositions;
  const FemeRayContext *RayContext = nullptr;
};

/// Caller-owned storage for one control-point batch (roadmap R34's
/// continuation): the control-point phase's inputs/outputs, addressed the
/// same way `VertexResources` is, batched over `OutputControlPointCount`
/// control points rather than an explicit invocation array (see
/// `FemePatchArgs`'s own comment for why a control point needs none).
struct PatchResources {
  llvm::ArrayRef<FemeDescriptor> ResourceHeap;
  llvm::ArrayRef<BoundResourceBinding> BoundResources;
  llvm::ArrayRef<BoundImageBinding> BoundImages;
  llvm::ArrayRef<BoundSamplerBinding> BoundSamplers;
  llvm::ArrayRef<FemeImageDescriptor> ImageHeap;
  llvm::ArrayRef<FemeSamplerDescriptor> SamplerHeap;
  llvm::ArrayRef<uint8_t> RootConstants;
  const FemeStageLayout *InputLayout = nullptr;
  const void *Inputs = nullptr;
  const FemeStageLayout *OutputLayout = nullptr;
  void *Outputs = nullptr;
  uint32_t OutputControlPointCount = 0;
  uint32_t InputPatchControlPointCount = 0;
  /// (Roadmap L82) This patch's `SV_PrimitiveID`/`gl_PrimitiveID` -- see
  /// `FemePatchArgs::PrimitiveID`'s own comment for why this is a plain
  /// scalar rather than another `Inputs`-addressed element.
  uint32_t PrimitiveID = 0;
  /// (Roadmap H51/L109) `gl_ViewIndex` -- see `FemePatchArgs::ViewIndex`'s
  /// own comment; threaded through the same way as `PrimitiveID` above.
  uint32_t ViewIndex = 0;
  /// Borrowed through invocation; the context inline ray queries call into.
  const FemeRayContext *RayContext = nullptr;
  /// Borrowed through invocation; when set, the caller's materialized heaps
  /// and range table, used instead of the bindings and heaps above.
  const DispatchStorage *Materialized = nullptr;
};

/// One prepared control-point batch: materialized resources plus borrowed
/// stage storage. The caller owns the stage-storage blocks and must keep
/// them alive through the `invokePatch` call that consumes this object.
class PreparedPatchBatch {
public:
  static PreparedPatchBatch create(ResourceInfoView Info,
                                   const PatchResources &Resources);

  FemePatchArgs args() const;

private:
  PreparedPatchBatch(std::vector<FemeDescriptor> ResourceHeap,
                     std::vector<FemeImageDescriptor> ImageHeap,
                     std::vector<FemeSamplerDescriptor> SamplerHeap,
                     llvm::ArrayRef<uint8_t> RootConstants,
                     const FemeStageLayout *InputLayout, const void *Inputs,
                     const FemeStageLayout *OutputLayout, void *Outputs,
                     uint32_t OutputControlPointCount,
                     uint32_t InputPatchControlPointCount,
                     uint32_t PrimitiveID, uint32_t ViewIndex);

  std::vector<FemeDescriptor> ResourceHeap;
  std::vector<FemeImageDescriptor> ImageHeap;
  std::vector<FemeSamplerDescriptor> SamplerHeap;
  llvm::ArrayRef<uint8_t> RootConstants;
  FemeShaderResources ShaderResources{};
  /// Runtime-sized range extents; empty when every range is finite.
  std::vector<PreparedBoundResourceRange> BoundRanges;
  const FemeStageLayout *InputLayout = nullptr;
  const void *Inputs = nullptr;
  const FemeStageLayout *OutputLayout = nullptr;
  void *Outputs = nullptr;
  uint32_t OutputControlPointCount = 0;
  uint32_t InputPatchControlPointCount = 0;
  uint32_t PrimitiveID = 0;
  uint32_t ViewIndex = 0;
  const FemeRayContext *RayContext = nullptr;
};

/// Caller-owned storage for one patch-constant invocation (added after
/// roadmap R34's initial landing): the completed output control points this
/// phase reads, and the per-patch storage its tessellation-factor/patch-
/// constant writes go to. `InputPatch`/`InputPatchLayout`/
/// `InputPatchControlPointCount`, added in a further follow-up, are the
/// original, pre-control-stage input control points a patch-constant
/// function's own `InputPatch` parameter (if any) reads -- left null/zero
/// when the function declares none. See `FemePatchConstantArgs`'s own
/// comment.
struct PatchConstantResources {
  llvm::ArrayRef<FemeDescriptor> ResourceHeap;
  llvm::ArrayRef<BoundResourceBinding> BoundResources;
  llvm::ArrayRef<BoundImageBinding> BoundImages;
  llvm::ArrayRef<BoundSamplerBinding> BoundSamplers;
  llvm::ArrayRef<FemeImageDescriptor> ImageHeap;
  llvm::ArrayRef<FemeSamplerDescriptor> SamplerHeap;
  llvm::ArrayRef<uint8_t> RootConstants;
  const FemeStageLayout *InputLayout = nullptr;
  const void *Inputs = nullptr;
  const FemeStageLayout *InputPatchLayout = nullptr;
  const void *InputPatch = nullptr;
  const FemeStageLayout *OutputLayout = nullptr;
  void *Outputs = nullptr;
  /// (Roadmap L339) A genuine per-control-point output this phase's body
  /// writes -- see `FemePatchConstantArgs::PerVertexOutputLayout`'s own
  /// comment. Null/empty if the patch-constant function writes no such
  /// element.
  const FemeStageLayout *PerVertexOutputLayout = nullptr;
  void *PerVertexOutputs = nullptr;
  uint32_t OutputControlPointCount = 0;
  uint32_t InputPatchControlPointCount = 0;
  /// (Roadmap L82) This patch's `SV_PrimitiveID`/`gl_PrimitiveID` -- see
  /// `FemePatchConstantArgs::PrimitiveID`'s own comment.
  uint32_t PrimitiveID = 0;
  /// (Roadmap H51/L109) `gl_ViewIndex` -- see
  /// `FemePatchConstantArgs::ViewIndex`'s own comment.
  uint32_t ViewIndex = 0;
  /// Borrowed through invocation; the context inline ray queries call into.
  const FemeRayContext *RayContext = nullptr;
  /// Borrowed through invocation; when set, the caller's materialized heaps
  /// and range table, used instead of the bindings and heaps above.
  const DispatchStorage *Materialized = nullptr;
};

/// One prepared patch-constant invocation: materialized resources plus
/// borrowed stage storage. The caller owns the stage-storage blocks and must
/// keep them alive through the `invokePatchConstant` call that consumes this
/// object.
class PreparedPatchConstantBatch {
public:
  static PreparedPatchConstantBatch
  create(ResourceInfoView Info, const PatchConstantResources &Resources);

  FemePatchConstantArgs args() const;

private:
  PreparedPatchConstantBatch(std::vector<FemeDescriptor> ResourceHeap,
                             std::vector<FemeImageDescriptor> ImageHeap,
                             std::vector<FemeSamplerDescriptor> SamplerHeap,
                             llvm::ArrayRef<uint8_t> RootConstants,
                             const FemeStageLayout *InputLayout,
                             const void *Inputs,
                             const FemeStageLayout *InputPatchLayout,
                             const void *InputPatch,
                             const FemeStageLayout *OutputLayout, void *Outputs,
                             const FemeStageLayout *PerVertexOutputLayout,
                             void *PerVertexOutputs,
                             uint32_t OutputControlPointCount,
                             uint32_t InputPatchControlPointCount,
                             uint32_t PrimitiveID, uint32_t ViewIndex);

  std::vector<FemeDescriptor> ResourceHeap;
  std::vector<FemeImageDescriptor> ImageHeap;
  std::vector<FemeSamplerDescriptor> SamplerHeap;
  llvm::ArrayRef<uint8_t> RootConstants;
  FemeShaderResources ShaderResources{};
  /// Runtime-sized range extents; empty when every range is finite.
  std::vector<PreparedBoundResourceRange> BoundRanges;
  const FemeStageLayout *InputLayout = nullptr;
  const void *Inputs = nullptr;
  const FemeStageLayout *InputPatchLayout = nullptr;
  const void *InputPatch = nullptr;
  const FemeStageLayout *OutputLayout = nullptr;
  void *Outputs = nullptr;
  const FemeStageLayout *PerVertexOutputLayout = nullptr;
  void *PerVertexOutputs = nullptr;
  uint32_t OutputControlPointCount = 0;
  uint32_t InputPatchControlPointCount = 0;
  uint32_t PrimitiveID = 0;
  uint32_t ViewIndex = 0;
  const FemeRayContext *RayContext = nullptr;
};

/// Caller-owned storage for one domain/evaluation batch (roadmap R34's
/// continuation): the completed patch's control points and per-patch
/// tessellation factors/patch constants this batch evaluates against, the
/// tessellator-generated domain coordinates it evaluates at, and the
/// per-domain-point vertex outputs it produces. See `FemeDomainArgs`'s own
/// comment for why three input sources meet here.
struct DomainResources {
  llvm::ArrayRef<FemeDescriptor> ResourceHeap;
  llvm::ArrayRef<BoundResourceBinding> BoundResources;
  llvm::ArrayRef<BoundImageBinding> BoundImages;
  llvm::ArrayRef<BoundSamplerBinding> BoundSamplers;
  llvm::ArrayRef<FemeImageDescriptor> ImageHeap;
  llvm::ArrayRef<FemeSamplerDescriptor> SamplerHeap;
  llvm::ArrayRef<uint8_t> RootConstants;
  const FemeStageLayout *InputLayout = nullptr;
  const void *Inputs = nullptr;
  const FemeStageLayout *PatchConstantLayout = nullptr;
  const void *PatchConstants = nullptr;
  const FemeStageLayout *OutputLayout = nullptr;
  void *Outputs = nullptr;
  llvm::ArrayRef<FemeDomainInvocation> Invocations;
  uint32_t OutputControlPointCount = 0;
  /// Borrowed through invocation; the context inline ray queries call into.
  const FemeRayContext *RayContext = nullptr;
  /// Borrowed through invocation; when set, the caller's materialized heaps
  /// and range table, used instead of the bindings and heaps above.
  const DispatchStorage *Materialized = nullptr;
};

/// One prepared domain batch: materialized resources plus borrowed stage
/// storage and domain-coordinate records. The caller owns the stage-storage
/// blocks and invocation array and must keep them alive through the
/// `invokeDomain` call that consumes this object.
class PreparedDomainBatch {
public:
  static PreparedDomainBatch create(ResourceInfoView Info,
                                    const DomainResources &Resources);

  FemeDomainArgs args() const;

private:
  PreparedDomainBatch(std::vector<FemeDescriptor> ResourceHeap,
                      std::vector<FemeImageDescriptor> ImageHeap,
                      std::vector<FemeSamplerDescriptor> SamplerHeap,
                      llvm::ArrayRef<uint8_t> RootConstants,
                      const FemeStageLayout *InputLayout, const void *Inputs,
                      const FemeStageLayout *PatchConstantLayout,
                      const void *PatchConstants,
                      const FemeStageLayout *OutputLayout, void *Outputs,
                      llvm::ArrayRef<FemeDomainInvocation> Invocations,
                      uint32_t OutputControlPointCount);

  std::vector<FemeDescriptor> ResourceHeap;
  std::vector<FemeImageDescriptor> ImageHeap;
  std::vector<FemeSamplerDescriptor> SamplerHeap;
  llvm::ArrayRef<uint8_t> RootConstants;
  FemeShaderResources ShaderResources{};
  /// Runtime-sized range extents; empty when every range is finite.
  std::vector<PreparedBoundResourceRange> BoundRanges;
  const FemeStageLayout *InputLayout = nullptr;
  const void *Inputs = nullptr;
  const FemeStageLayout *PatchConstantLayout = nullptr;
  const void *PatchConstants = nullptr;
  const FemeStageLayout *OutputLayout = nullptr;
  void *Outputs = nullptr;
  llvm::ArrayRef<FemeDomainInvocation> Invocations;
  uint32_t OutputControlPointCount = 0;
  const FemeRayContext *RayContext = nullptr;
};

/// Caller-owned storage for one geometry batch (roadmap R34's continuation,
/// closing its "geometry wrapper" open item): the assembled input
/// primitives' vertex attributes this batch reads, per-invocation output
/// scratch storage, and the flat, bounded `emit`/`cut` record storage
/// `feme::cpu::GeometryWrapperPass` lowers `StageOpKind::StreamEmit`/
/// `StreamCut` to write. See `FemeGeometryArgs`'s own comment for why output
/// is recorded this way rather than through one fixed per-invocation result
/// slot, and `feme::graphics::collectGeometryStreams`
/// (feme/include/feme/Graphics/GeometryStreamCollection.h) for how a caller
/// turns a completed batch's flat records back into real
/// `feme::graphics::GeometryStreamBuilder`s.
struct GeometryResources {
  llvm::ArrayRef<FemeDescriptor> ResourceHeap;
  llvm::ArrayRef<BoundResourceBinding> BoundResources;
  llvm::ArrayRef<BoundImageBinding> BoundImages;
  llvm::ArrayRef<BoundSamplerBinding> BoundSamplers;
  llvm::ArrayRef<FemeImageDescriptor> ImageHeap;
  llvm::ArrayRef<FemeSamplerDescriptor> SamplerHeap;
  llvm::ArrayRef<uint8_t> RootConstants;
  const FemeStageLayout *InputLayout = nullptr;
  const void *Inputs = nullptr;
  const FemeStageLayout *OutputLayout = nullptr;
  void *Outputs = nullptr;
  llvm::ArrayRef<FemeGeometryInvocation> Invocations;
  uint32_t VerticesPerPrimitive = 0;
  uint32_t MaxVerticesPerStream = 0;
  uint32_t OutputScalarsPerVertex = 0;
  /// (Roadmap H21e) Number of independent output streams; defaults to 1
  /// (an ordinary single-stream geometry shader) so every caller predating
  /// this field keeps working unchanged. See `FemeGeometryArgs::
  /// StreamCount`'s own comment for the storage layout this implies.
  uint32_t StreamCount = 1;
  /// `PrimitiveCount * StreamCount * MaxVerticesPerStream *
  /// OutputScalarsPerVertex` elements, zero-initialized by the caller
  /// before `invokeGeometry`.
  llvm::MutableArrayRef<float> EmittedVertices;
  /// `PrimitiveCount * StreamCount` elements, zero-initialized by the
  /// caller.
  llvm::MutableArrayRef<uint32_t> EmittedVertexCounts;
  /// `PrimitiveCount * StreamCount * MaxVerticesPerStream` elements,
  /// zero-initialized by the caller.
  llvm::MutableArrayRef<uint8_t> StripEndsAfter;
  /// Borrowed through invocation; the context inline ray queries call into.
  const FemeRayContext *RayContext = nullptr;
  /// Borrowed through invocation; when set, the caller's materialized heaps
  /// and range table, used instead of the bindings and heaps above.
  const DispatchStorage *Materialized = nullptr;
};

/// One prepared geometry batch: materialized resources plus borrowed stage
/// and stream storage. The caller owns every referenced block and must keep
/// them alive through the `invokeGeometry` call that consumes this object.
class PreparedGeometryBatch {
public:
  static PreparedGeometryBatch create(ResourceInfoView Info,
                                      const GeometryResources &Resources);

  FemeGeometryArgs args() const;

private:
  PreparedGeometryBatch(std::vector<FemeDescriptor> ResourceHeap,
                        std::vector<FemeImageDescriptor> ImageHeap,
                        std::vector<FemeSamplerDescriptor> SamplerHeap,
                        llvm::ArrayRef<uint8_t> RootConstants,
                        const FemeStageLayout *InputLayout, const void *Inputs,
                        const FemeStageLayout *OutputLayout, void *Outputs,
                        llvm::ArrayRef<FemeGeometryInvocation> Invocations,
                        uint32_t VerticesPerPrimitive,
                        uint32_t MaxVerticesPerStream,
                        uint32_t OutputScalarsPerVertex,
                        uint32_t StreamCount,
                        llvm::MutableArrayRef<float> EmittedVertices,
                        llvm::MutableArrayRef<uint32_t> EmittedVertexCounts,
                        llvm::MutableArrayRef<uint8_t> StripEndsAfter);

  std::vector<FemeDescriptor> ResourceHeap;
  std::vector<FemeImageDescriptor> ImageHeap;
  std::vector<FemeSamplerDescriptor> SamplerHeap;
  llvm::ArrayRef<uint8_t> RootConstants;
  FemeShaderResources ShaderResources{};
  /// Runtime-sized range extents; empty when every range is finite.
  std::vector<PreparedBoundResourceRange> BoundRanges;
  const FemeStageLayout *InputLayout = nullptr;
  const void *Inputs = nullptr;
  const FemeStageLayout *OutputLayout = nullptr;
  void *Outputs = nullptr;
  llvm::ArrayRef<FemeGeometryInvocation> Invocations;
  uint32_t VerticesPerPrimitive = 0;
  uint32_t MaxVerticesPerStream = 0;
  uint32_t OutputScalarsPerVertex = 0;
  uint32_t StreamCount = 1;
  llvm::MutableArrayRef<float> EmittedVertices;
  llvm::MutableArrayRef<uint32_t> EmittedVertexCounts;
  llvm::MutableArrayRef<uint8_t> StripEndsAfter;
  const FemeRayContext *RayContext = nullptr;
};

/// Caller-owned storage for one mesh workgroup invocation (roadmap H6c):
/// unlike `GeometryResources`' per-primitive batch, a mesh entry point
/// dispatches one workgroup at a time exactly like `DispatchResources`, so
/// this bundles that workgroup's own `GroupID`/`GroupCount`/`GroupShared`
/// alongside its bounded per-vertex/per-primitive output storage
/// (`feme::graphics::MeshOutputBuilder`'s host-side mirror -- see
/// `FemeMeshArgs`'s own comment for what each field means and what remains
/// unwired pending H6h/H6i).
struct MeshResources {
  llvm::ArrayRef<FemeDescriptor> ResourceHeap;
  llvm::ArrayRef<BoundResourceBinding> BoundResources;
  llvm::ArrayRef<BoundImageBinding> BoundImages;
  llvm::ArrayRef<BoundSamplerBinding> BoundSamplers;
  llvm::ArrayRef<FemeImageDescriptor> ImageHeap;
  llvm::ArrayRef<FemeSamplerDescriptor> SamplerHeap;
  llvm::ArrayRef<uint8_t> RootConstants;
  std::array<uint32_t, 3> GroupID{};
  std::array<uint32_t, 3> GroupCount{};
  /// SPIR-V's `DrawIndex` builtin (roadmap H6p); see
  /// `feme::graphics::MeshDrawCommand::DrawID`'s own comment.
  uint32_t DrawID = 0;
  llvm::MutableArrayRef<uint8_t> GroupShared;
  uint32_t MaxOutputVertices = 0;
  uint32_t MaxOutputPrimitives = 0;
  /// `feme::graphics::MeshOutputTopology`'s enumerator value.
  uint32_t OutputTopology = 0;
  const FemeStageLayout *VertexOutputLayout = nullptr;
  llvm::MutableArrayRef<uint8_t> VertexOutputs;
  const FemeStageLayout *PrimitiveOutputLayout = nullptr;
  llvm::MutableArrayRef<uint8_t> PrimitiveOutputs;
  llvm::MutableArrayRef<uint32_t> PrimitiveIndices;
  uint32_t *ActualVertexCount = nullptr;
  uint32_t *ActualPrimitiveCount = nullptr;
  const FemeStageLayout *PayloadLayout = nullptr;
  llvm::ArrayRef<uint8_t> Payload;
  /// Borrowed through invocation; the context inline ray queries call into.
  const FemeRayContext *RayContext = nullptr;
  /// Borrowed through invocation; when set, the caller's materialized heaps
  /// and range table, used instead of the bindings and heaps above.
  const DispatchStorage *Materialized = nullptr;
};

/// One prepared mesh batch: materialized resources plus one workgroup's own
/// borrowed storage. The caller owns every referenced block and must keep
/// them alive through the `invokeMesh` call that consumes this object.
class PreparedMeshBatch {
public:
  static PreparedMeshBatch create(ResourceInfoView Info,
                                  const MeshResources &Resources);

  FemeMeshArgs args() const;

private:
  PreparedMeshBatch(std::vector<FemeDescriptor> ResourceHeap,
                    std::vector<FemeImageDescriptor> ImageHeap,
                    std::vector<FemeSamplerDescriptor> SamplerHeap,
                    llvm::ArrayRef<uint8_t> RootConstants,
                    std::array<uint32_t, 3> GroupID,
                    std::array<uint32_t, 3> GroupCount, uint32_t DrawID,
                    llvm::MutableArrayRef<uint8_t> GroupShared,
                    uint32_t MaxOutputVertices, uint32_t MaxOutputPrimitives,
                    uint32_t OutputTopology,
                    const FemeStageLayout *VertexOutputLayout,
                    llvm::MutableArrayRef<uint8_t> VertexOutputs,
                    const FemeStageLayout *PrimitiveOutputLayout,
                    llvm::MutableArrayRef<uint8_t> PrimitiveOutputs,
                    llvm::MutableArrayRef<uint32_t> PrimitiveIndices,
                    uint32_t *ActualVertexCount,
                    uint32_t *ActualPrimitiveCount,
                    const FemeStageLayout *PayloadLayout,
                    llvm::ArrayRef<uint8_t> Payload);

  std::vector<FemeDescriptor> ResourceHeap;
  std::vector<FemeImageDescriptor> ImageHeap;
  std::vector<FemeSamplerDescriptor> SamplerHeap;
  llvm::ArrayRef<uint8_t> RootConstants;
  FemeShaderResources ShaderResources{};
  std::array<uint32_t, 3> GroupID{};
  std::array<uint32_t, 3> GroupCount{};
  uint32_t DrawID = 0;
  llvm::MutableArrayRef<uint8_t> GroupShared;
  uint32_t MaxOutputVertices = 0;
  uint32_t MaxOutputPrimitives = 0;
  uint32_t OutputTopology = 0;
  const FemeStageLayout *VertexOutputLayout = nullptr;
  llvm::MutableArrayRef<uint8_t> VertexOutputs;
  const FemeStageLayout *PrimitiveOutputLayout = nullptr;
  llvm::MutableArrayRef<uint8_t> PrimitiveOutputs;
  llvm::MutableArrayRef<uint32_t> PrimitiveIndices;
  uint32_t *ActualVertexCount = nullptr;
  uint32_t *ActualPrimitiveCount = nullptr;
  const FemeStageLayout *PayloadLayout = nullptr;
  llvm::ArrayRef<uint8_t> Payload;
  const FemeRayContext *RayContext = nullptr;
};

/// Caller-owned storage for one task workgroup invocation (roadmap H6c):
/// mirrors `MeshResources`, but for the task (amplification) stage's own
/// bounded payload output rather than a mesh stage's per-vertex/per-
/// primitive one -- see `FemeTaskArgs`'s own comment for what remains
/// unwired pending H6h/H6i.
struct TaskResources {
  llvm::ArrayRef<FemeDescriptor> ResourceHeap;
  llvm::ArrayRef<BoundResourceBinding> BoundResources;
  llvm::ArrayRef<BoundImageBinding> BoundImages;
  llvm::ArrayRef<BoundSamplerBinding> BoundSamplers;
  llvm::ArrayRef<FemeImageDescriptor> ImageHeap;
  llvm::ArrayRef<FemeSamplerDescriptor> SamplerHeap;
  llvm::ArrayRef<uint8_t> RootConstants;
  std::array<uint32_t, 3> GroupID{};
  std::array<uint32_t, 3> GroupCount{};
  /// SPIR-V's `DrawIndex` builtin (roadmap H6t); see
  /// `feme::graphics::MeshDrawCommand::DrawID`'s own comment.
  uint32_t DrawID = 0;
  llvm::MutableArrayRef<uint8_t> GroupShared;
  llvm::MutableArrayRef<uint8_t> Payload;
  uint32_t *MeshGroupCount = nullptr;
  /// Borrowed through invocation; the context inline ray queries call into.
  const FemeRayContext *RayContext = nullptr;
  /// Borrowed through invocation; when set, the caller's materialized heaps
  /// and range table, used instead of the bindings and heaps above.
  const DispatchStorage *Materialized = nullptr;
};

/// One prepared task batch: materialized resources plus one workgroup's own
/// borrowed storage. The caller owns every referenced block and must keep
/// them alive through the `invokeTask` call that consumes this object.
class PreparedTaskBatch {
public:
  static PreparedTaskBatch create(ResourceInfoView Info,
                                  const TaskResources &Resources);

  FemeTaskArgs args() const;

private:
  PreparedTaskBatch(std::vector<FemeDescriptor> ResourceHeap,
                    std::vector<FemeImageDescriptor> ImageHeap,
                    std::vector<FemeSamplerDescriptor> SamplerHeap,
                    llvm::ArrayRef<uint8_t> RootConstants,
                    std::array<uint32_t, 3> GroupID,
                    std::array<uint32_t, 3> GroupCount,
                    uint32_t DrawID,
                    llvm::MutableArrayRef<uint8_t> GroupShared,
                    llvm::MutableArrayRef<uint8_t> Payload,
                    uint32_t *MeshGroupCount);

  std::vector<FemeDescriptor> ResourceHeap;
  std::vector<FemeImageDescriptor> ImageHeap;
  std::vector<FemeSamplerDescriptor> SamplerHeap;
  llvm::ArrayRef<uint8_t> RootConstants;
  FemeShaderResources ShaderResources{};
  std::array<uint32_t, 3> GroupID{};
  std::array<uint32_t, 3> GroupCount{};
  uint32_t DrawID = 0;
  llvm::MutableArrayRef<uint8_t> GroupShared;
  llvm::MutableArrayRef<uint8_t> Payload;
  uint32_t *MeshGroupCount = nullptr;
  const FemeRayContext *RayContext = nullptr;
};

} // namespace feme::cpu

#endif // FEME_TARGET_CPU_RESOURCEHEAP_H
