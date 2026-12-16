//===- StageOps.h - Canonical `feme.stage.*` operation family --*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file declares the `feme.stage.*` canonical stage operation family
// described by the "Canonical stage operations" section of
// feme/docs/FeMeGraphicsDesign.md: a source-independent vocabulary for
// vertex/fragment-stage input/output access, discard/demote, helper-lane
// query, screen-space derivatives, quad reads, and pull-model interpolation.
//
// LLVM has no intrinsic for these yet, so -- as the design text notes --
// they are represented as ordinary named calls, the same shape DXIL's own
// `dx.op.*` calling convention uses, until an upstream intrinsic exists.
// Each operation is identified by a `feme.stage.*` callee name, optionally
// suffixed with a type-mangling string (`getOrInsertStageOp`) for the
// operations overloaded on a value type, exactly as `dx.op.*` calls are
// (e.g. `dx.op.loadInput.f32`).
//
// This started as roadmap R20, scoped to the vertex and fragment stages:
// "Only operations required by implemented stages are legal" (patch,
// stream-emission, mesh-output and ray operations were later milestones).
// Roadmap R34 adds the geometry stage's `StreamEmit`/`StreamCut`; patch
// input/output access reuses the existing `InputLoad`/`OutputStore` ops
// (a hull/domain stage's control-point/patch-constant elements are
// ordinary signature elements, distinguished by `SignatureDirection`/
// `SignatureFrequency`, not a separate op family). A mesh entry's own
// per-vertex/per-primitive output writes likewise reuse `OutputStore`
// (roadmap H6b, threading its dynamic vertex/primitive index through the
// existing `Vertex` operand); roadmap H6i adds `TaskPayloadStore` for a
// task entry's own bounded payload write, which has no signature element
// of its own to reuse `OutputStore` for. Ray operations remain a later
// milestone.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_CORE_STAGEOPS_H
#define FEME_CORE_STAGEOPS_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"

#include <cstdint>
#include <optional>

namespace llvm {
class CallInst;
class Function;
class IRBuilderBase;
class Module;
class Type;
class Value;
} // namespace llvm

namespace feme {

/// One operation in the `feme.stage.*` family. Every enumerator has exactly
/// one `feme.stage.*` callee-name spelling (`getStageOpName`).
enum class StageOpKind : uint8_t {
  /// `feme.stage.input.load(element, row, component, vertex)`: reads one
  /// scalar component of a signature input element.
  InputLoad,
  /// `feme.stage.output.store(element, row, component, value, vertex)`:
  /// writes one scalar component of a signature output element.
  OutputStore,
  /// `feme.stage.output.load(element, row, component, vertex) -> value`
  /// (roadmap L347): reads back this invocation's own already-written
  /// value of a signature *output* element -- the load-side counterpart
  /// of `OutputStore` just above, needed only by
  /// `CanonicalizeStage.cpp`'s own `ShadowValueMap` seeding for a hull
  /// entry's patch-constant phase (see that file's own comment on why a
  /// genuine self-indexed `gl_out[gl_InvocationID]`-style read-after-
  /// barrier-write of a per-vertex output has no same-function dominating
  /// store to recover an SSA value from, unlike every other shape
  /// `ShadowValueMap` already handles). Unlike `InputLoad`, \c vertex is
  /// always a constant `0` at every call site this op is ever emitted
  /// from -- `PatchConstantWrapper.cpp`'s own `lowerPatchConstantOutputLoad`
  /// always addresses this lane's own flat invocation index instead,
  /// exactly like `lowerPatchConstantInputLoad`'s `CapturedSelfIndex`
  /// case.
  OutputLoad,
  /// `feme.stage.discard(condition)`: kills the invocation when
  /// \c condition is true, clearing both its live and side-effect masks.
  Discard,
  /// `feme.stage.demote(condition)`: demotes the invocation to a helper
  /// lane when \c condition is true, clearing only its side-effect mask
  /// (SPIR-V's `OpDemoteToHelperInvocation`; DXIL has no separate op, since
  /// its `discard` already only ever clears live state a hull/hardware
  /// rasterizer still needs for derivatives).
  Demote,
  /// `feme.stage.is_helper()`: whether the invocation is (already, or now)
  /// a helper lane.
  IsHelper,
  /// `feme.stage.derivative.x.fine(value)` / `.y.fine` / `.x.coarse` /
  /// `.y.coarse`: screen-space partial derivatives.
  DerivativeXFine,
  DerivativeYFine,
  DerivativeXCoarse,
  DerivativeYCoarse,
  /// `feme.stage.quad.read(value, direction)`: reads \c value from another
  /// invocation in the same 2x2 quad, per \c direction (0 = across X, 1 =
  /// across Y, 2 = across the diagonal -- matching DXIL's `QuadOp`
  /// direction encoding).
  QuadRead,
  /// `feme.stage.interpolate.at.centroid(element, component)`: the pull
  /// model's evaluate-at-centroid (HLSL `EvaluateAttributeCentroid`,
  /// SPIR-V `InterpolateAtCentroid`).
  InterpolateAtCentroid,
  /// `feme.stage.interpolate.at.sample(element, component, sample)`:
  /// evaluate-at-sample (`EvaluateAttributeAtSample`/`InterpolateAtSample`).
  InterpolateAtSample,
  /// `feme.stage.interpolate.at.offset(element, component, offsetX,
  /// offsetY)`: evaluate-at-offset (`EvaluateAttributeSnapped`/
  /// `InterpolateAtOffset`). The offset is two scalar operands rather than
  /// one vector, matching how the other operands here are already
  /// scalarized (mirroring DXIL's `EvalSnapped`, whose two offset operands
  /// are likewise separate `i32`s, not a packed vector).
  InterpolateAtOffset,
  /// `feme.stage.stream.emit(stream)`: the geometry stage's `emit`
  /// operation -- appends a snapshot of the current output signature values
  /// to output stream \c stream as one vertex record (see "Tessellation and
  /// geometry stage model" in feme/docs/FeMeGraphicsDesign.md and
  /// `feme::graphics::GeometryStreamBuilder`). Side-effecting even when no
  /// framebuffer write occurs.
  StreamEmit,
  /// `feme.stage.stream.cut(stream)`: the geometry stage's `cut` operation
  /// -- terminates the current primitive strip on output stream \c stream
  /// without emitting a vertex.
  StreamCut,
  /// `feme.stage.subpass.load(attachment_index, component, sample)`:
  /// roadmap F8a's dynamic-rendering-local-read consumption of a SPIR-V
  /// `subpassInput`/`subpassInputMS` (`OpTypeImage` with
  /// `Dim::SubpassData`, read through `OpImageRead`'s subpass-local form).
  /// Reads one scalar component of the currently-bound color/depth/stencil
  /// render-target attachment mapped to \c attachment_index at the
  /// invocation's own fragment location -- not a descriptor-set image.
  /// Like `InputLoad`, it is marked overloaded (StageOps.cpp's table) both
  /// so `feme::cpu::SIMDizePass`'s widened `<W x T>` form gets a distinct
  /// symbol from the scalar declaration `feme::spirv::SubpassLoadPattern`
  /// (SPIRVToLLVMPatterns.cpp) creates, and (roadmap L179) because a real
  /// shader's attachment format can genuinely vary the per-lane scalar
  /// type read back -- `f32` for a plain `subpassInput`, or a signed/
  /// unsigned `i32` for an `isubpassInput`/`usubpassInput` -- unlike this
  /// comment's own prior claim that it was always `f32`, which
  /// `descriptorset_random`'s own CTS coverage of integer-format input
  /// attachments disproved (see FragmentWrapper.cpp's
  /// `lowerFragmentSubpassLoad`, which now branches on the actual result
  /// type to pick `feme::cpu::createLoad2D` vs `createLoad2DI32`). \c sample
  /// (roadmap
  /// F8c) selects which sample of a multisampled attachment to read,
  /// always a constant `0` for a single-sample one -- GLSL's plain
  /// `subpassInput`'s implicit form has no sample of its own to name, so
  /// `SubpassLoadPattern` synthesizes that constant when a real
  /// `OpImageRead` carries no `Sample` image operand at all.
  SubpassLoad,
  /// `feme.stage.task.payload.store(offset, value)`: a task entry's bounded
  /// payload write (roadmap H6i). Unlike `OutputStore`, \c offset is a
  /// plain byte offset into the payload's raw storage -- not an
  /// `ElementID`/`Row`/`Component` triple -- since a task payload
  /// (`TaskPayloadWorkgroupEXT`, importable as an ordinary address-space-14
  /// global per roadmap H6h) is task-defined memory shared verbatim with
  /// the mesh workgroups it dispatches, not a `SignatureElement` of its
  /// own. \c value is the scalar/vector stored at that offset (mirroring
  /// how a stage-IO store already reaches this pass pre-decomposed to a
  /// scalar/vector leaf, see `storeStageIOValue`).
  TaskPayloadStore,
  /// `feme.stage.task.payload.load(offset) -> value`: a mesh entry's own
  /// bounded payload read (roadmap L30), the load-side counterpart of
  /// `TaskPayloadStore` above -- the same `TaskPayloadWorkgroupEXT`
  /// address-space-14 global, just read by the mesh workgroup this task
  /// workgroup's `EmitMeshTasksEXT` dispatched instead of written by the
  /// task workgroup itself. Like `TaskPayloadStore`, \c offset is a plain
  /// byte offset into the payload's raw storage, not an
  /// `ElementID`/`Row`/`Component` triple. Unlike `TaskPayloadStore`,
  /// whose varying "value" is a (void-returning) operand,
  /// `TaskPayloadLoad`'s varying value is its own result -- the ordinary,
  /// default case `getOrInsertStageOp`'s overload-suffix logic already
  /// handles, needing no special-casing there the way `OutputStore`/
  /// `TaskPayloadStore` need.
  TaskPayloadLoad,
  /// `feme.stage.task.payload.atomicrmw(offset, op, value) -> old_value`
  /// (roadmap L275): an `atomicAdd`/`atomicAnd`/`atomicOr`/`atomicXor`/
  /// `atomicMin`/`atomicMax`/`atomicExchange` against a task/mesh entry's
  /// own bounded payload storage -- the atomic-RMW counterpart of
  /// `TaskPayloadStore`/`TaskPayloadLoad` above, for the same
  /// `TaskPayloadWorkgroupEXT` address-space-14 global neither of those
  /// two ops alone could canonicalize away (an `AtomicRMWInst`/
  /// `AtomicCmpXchgInst` against it resolves no `StageIOAccess`, exactly
  /// like a plain load/store, but `CanonicalizeStage.cpp` had never
  /// checked for one at all before this, leaving it as a genuinely
  /// unconvertible raw `atomicrmw`/`cmpxchg` against a global with no real
  /// definition anywhere -- an unresolved external symbol at JIT-link
  /// time). Like `TaskPayloadStore`/`TaskPayloadLoad`, \c offset is a
  /// plain byte offset into the payload's raw storage, not an
  /// `ElementID`/`Row`/`Component` triple. \c op is a constant `i32`
  /// holding an `llvm::AtomicRMWInst::BinOp` value, since GLSL's small,
  /// fixed set of atomic built-ins maps to one of only a handful of
  /// `BinOp`s -- no need for a whole separate `StageOpKind` per operation
  /// the way DXIL's own `atomicBinOp`/`atomicCompareExchange` intrinsics
  /// already fold every operation into one op with an immediate operand.
  /// \c value is the scalar RMW operand, and the call's own result is the
  /// value already stored at \c offset immediately before this RMW
  /// applied (matching `AtomicRMWInst`'s own "result is the old value"
  /// convention) -- unlike `TaskPayloadStore`, which has no result at all.
  TaskPayloadAtomicRMW,
  /// `feme.stage.task.payload.cmpxchg(offset, compare, new_value) ->
  /// old_value` (roadmap L275): GLSL's `atomicCompSwap` against a task/
  /// mesh entry's own bounded payload storage -- the compare-and-swap
  /// counterpart of `TaskPayloadAtomicRMW` just above, for the identical
  /// reason (an `AtomicCmpXchgInst`, not `AtomicRMWInst`, against the
  /// payload global). \c offset/\c compare/\c new_value mirror
  /// `AtomicCmpXchgInst`'s own "compare, then conditionally swap in
  /// new_value" operands; the call's own result is the value already
  /// stored at \c offset immediately before this compare-and-swap applied,
  /// regardless of whether the swap actually took place (matching
  /// `AtomicCmpXchgInst`'s own "extract the first, `old value`, member of
  /// its `{ old, success }` result pair" convention -- this op has no
  /// second, boolean `success` result of its own, since GLSL's
  /// `atomicCompSwap` itself only ever exposes the old value, the caller
  /// comparing it against \c compare again itself to learn whether the
  /// swap took place, exactly like `AtomicCmpXchgInst`'s own callers who
  /// only need `extractvalue ..., 0` already do).
  TaskPayloadAtomicCmpXchg,
  /// `feme.stage.set_mesh_outputs(vertex_count, primitive_count)`: a mesh
  /// entry's `SetMeshOutputsEXT` call (roadmap H6c-a-a-i), declaring the
  /// workgroup's real (`<= OutputVertices`/`OutputPrimitivesEXT`) output
  /// counts. Per the SPIR-V/GLSL spec it must be called exactly once by
  /// every invocation of the workgroup with identical arguments before any
  /// other output-affecting instruction, so unlike `OutputStore` it has no
  /// per-invocation `Vertex`/`Row`/`Component` addressing of its own --
  /// both operands are workgroup-uniform, not per-lane data.
  SetMeshOutputs,
  /// `feme.stage.emit_mesh_tasks(group_count_x, group_count_y,
  /// group_count_z)`: a task entry's `EmitMeshTasksEXT` call (roadmap H6s),
  /// requesting the grid of mesh workgroups to dispatch once this task
  /// workgroup finishes. Per the SPIR-V/GLSL spec this must be called
  /// exactly once by every invocation of the workgroup with identical
  /// arguments, and ceases all further processing -- mirroring
  /// `SetMeshOutputs`'s own "workgroup-uniform, not per-lane addressing"
  /// shape exactly, just for the task stage instead of the mesh stage. The
  /// SPIR-V op's own optional payload operand (a pointer to the
  /// `TaskPayloadWorkgroupEXT`-storage-class variable this workgroup wrote)
  /// carries no data of its own here: the payload write already happened
  /// through a separate `TaskPayloadStore` call before this one runs, so
  /// there is nothing left for this op to thread through -- see
  /// `feme::spirv::EmitMeshTasksEXTConversionPattern`'s own comment
  /// (SPIRVToLLVMPatterns.cpp).
  EmitMeshTasks,
  /// `feme.stage.target.sample.position(sample, axis) -> float`: a pixel
  /// shader's `GetRenderTargetSamplePosition` (DXIL op 76), the bound
  /// targets' sample `sample`'s offset from the pixel center in pixels
  /// along `axis` (0 = x, 1 = y), or 0 for an index past the count.
  TargetSamplePosition,
  /// `feme.stage.target.sample.count() -> i32`: a pixel shader's
  /// `GetRenderTargetSampleCount` (DXIL op 77), the bound targets' sample
  /// count.
  TargetSampleCount,
  // Keep last: the number of stage op kinds, for range checks.
  NumStageOpKinds,
};

/// Reserved `SubpassLoad` `attachment_index` sentinel values (roadmap
/// L390): `feme::spirv::SubpassLoadPattern` (SPIRVToLLVMPatterns.cpp) bakes
/// one of these, instead of an ordinary decoration-derived index, for a
/// `subpassInput`/`usubpassInput` variable with no `InputAttachmentIndex`
/// decoration at all. Per `VkRenderingInputAttachmentIndexInfoKHR`'s own
/// man page, such a variable is only legal when
/// `pDepthInputAttachmentIndex`/`pStencilInputAttachmentIndex` is `NULL`,
/// and reads the current subpass's depth/stencil attachment *directly*,
/// bypassing the index-remapping array entirely -- there is no small
/// integer index to recover at SPIR-V-conversion time, since the choice of
/// which physical attachment this is is only known once the Vulkan API
/// resolves it per draw. `FragmentWrapper.cpp`'s `lowerFragmentSubpassLoad`
/// recognizes these two reserved values and resolves them against the two
/// extra descriptor slots `feme::vulkan::buildSubpassInputHeap`
/// (CommandBuffer.cpp) always appends at the tail of the regular,
/// index-addressed subpass-input heap, computing the real runtime slot as
/// `SubpassInputHeapCount - 2` (depth) / `- 1` (stencil) rather than using
/// either sentinel as a literal heap index. Chosen far outside any real
/// `InputAttachmentIndex` a shader could legally declare (SPIR-V places no
/// explicit numeric limit on the decoration, but every real Vulkan
/// implementation's own `maxPerStageDescriptorInputAttachments`-style
/// limits keep an ordinary index many orders of magnitude below either
/// value).
inline constexpr uint32_t kSubpassLoadDirectDepthAttachmentIndex = 0xFFFFFFFEu;
inline constexpr uint32_t kSubpassLoadDirectStencilAttachmentIndex =
    0xFFFFFFFDu;

/// Whether \p Kind's value operand/result participates in the type-mangling
/// suffix `getOrInsertStageOp` appends (true for every op with a generic
/// "value" operand or result; false for the fixed-signature ops --
/// `Discard`, `Demote`, `IsHelper` -- that never vary by type).
bool isStageOpKindOverloaded(StageOpKind Kind);

/// The `feme.stage.*` callee-name prefix for \p Kind, before any
/// `getOrInsertStageOp` type-mangling suffix.
llvm::StringRef getStageOpName(StageOpKind Kind);

/// The stage op \p F's name identifies, or `std::nullopt` if \p F's name is
/// not one of `getStageOpName`'s spellings (e.g. \p F is not a
/// `feme.stage.*` declaration at all).
std::optional<StageOpKind> getStageOpKind(const llvm::Function &F);

/// Whether \p CI calls a `feme.stage.*` function, and (if \p Kind is
/// non-null) which one.
bool isStageOpCall(const llvm::CallInst &CI, StageOpKind *Kind = nullptr);

/// Declares (or finds an existing declaration of) the `feme.stage.*`
/// function for \p Kind with the given result/argument types. Two calls
/// with a different value-operand/result type (e.g. an `i32` vs. a `float`
/// input load) get distinct declarations, mangled by
/// `isStageOpKindOverloaded`'s type -- the same reason `dx.op.*` calls are
/// themselves per-type overloaded (e.g. `dx.op.loadInput.f32`).
llvm::FunctionCallee getOrInsertStageOp(llvm::Module &M, StageOpKind Kind,
                                        llvm::Type *ResultTy,
                                        llvm::ArrayRef<llvm::Type *> ArgTys);

/// \name Builders
///
/// One builder per `StageOpKind`, each taking the operation's operands in
/// the order `StageOpKind`'s own comment documents. `ElementID`/`Row`/
/// `Component`/`Vertex`/`Sample` are ordinary `i32` values (typically, but
/// not necessarily, constants -- `feme::graphics::ValidateStagePass`
/// diagnoses a non-constant one rather than these builders rejecting it).
///@{
llvm::CallInst *createStageInputLoad(llvm::IRBuilderBase &B,
                                     llvm::Type *ResultTy, uint32_t ElementID,
                                     llvm::Value *Row, llvm::Value *Component,
                                     llvm::Value *Vertex,
                                     const llvm::Twine &Name = "");

llvm::CallInst *createStageOutputStore(llvm::IRBuilderBase &B,
                                       uint32_t ElementID, llvm::Value *Row,
                                       llvm::Value *Component, llvm::Value *Val,
                                       llvm::Value *Vertex);

/// `feme.stage.output.load(element, row, component, vertex) -> value`
/// (roadmap L347): see `StageOpKind::OutputLoad`'s own comment. \p Vertex
/// is conventionally a constant `0` at every call site -- see that
/// comment for why.
llvm::CallInst *createStageOutputLoad(llvm::IRBuilderBase &B,
                                      llvm::Type *ResultTy, uint32_t ElementID,
                                      llvm::Value *Row, llvm::Value *Component,
                                      llvm::Value *Vertex,
                                      const llvm::Twine &Name = "");

llvm::CallInst *createStageDiscard(llvm::IRBuilderBase &B,
                                   llvm::Value *Condition);

llvm::CallInst *createStageDemote(llvm::IRBuilderBase &B,
                                  llvm::Value *Condition);

llvm::CallInst *createStageIsHelper(llvm::IRBuilderBase &B);

/// \p Kind must be one of the four `Derivative*` kinds.
llvm::CallInst *createStageDerivative(llvm::IRBuilderBase &B, StageOpKind Kind,
                                      llvm::Value *Val);

llvm::CallInst *createStageQuadRead(llvm::IRBuilderBase &B, llvm::Value *Val,
                                    uint8_t Direction);

/// \p Row selects which array/matrix row of \p ElementID this pull-model
/// interpolation reads (roadmap L138) -- the same `Row` operand
/// `createStageInputLoad` above already threads through for ordinary
/// loads; a `centroid`/`sample`-qualified varying that is itself an array
/// (e.g. `in vec2 v[2];`) needs the exact same non-zero-Row addressing an
/// ordinary `v[1]` load gets, or it silently reads row 0 instead of
/// whichever row the source `InterpolateAt*` call actually indexed.
llvm::CallInst *createStageInterpolateAtCentroid(llvm::IRBuilderBase &B,
                                                 llvm::Type *ResultTy,
                                                 uint32_t ElementID,
                                                 llvm::Value *Row,
                                                 llvm::Value *Component);

llvm::CallInst *createStageInterpolateAtSample(llvm::IRBuilderBase &B,
                                               llvm::Type *ResultTy,
                                               uint32_t ElementID,
                                               llvm::Value *Row,
                                               llvm::Value *Component,
                                               llvm::Value *Sample);

llvm::CallInst *
createStageInterpolateAtOffset(llvm::IRBuilderBase &B, llvm::Type *ResultTy,
                               uint32_t ElementID, llvm::Value *Row,
                               llvm::Value *Component, llvm::Value *OffsetX,
                               llvm::Value *OffsetY);

/// `feme.stage.stream.emit(stream)`, where \p Stream is the output stream
/// index (an ordinary `i32` constant, typically 0 unless the geometry stage
/// declares multiple output streams).
llvm::CallInst *createStageStreamEmit(llvm::IRBuilderBase &B, uint32_t Stream);

/// `feme.stage.stream.cut(stream)`.
llvm::CallInst *createStageStreamCut(llvm::IRBuilderBase &B, uint32_t Stream);

/// `feme.stage.subpass.load(attachment_index, component, sample)`;
/// \p AttachmentIndex/\p Component are `i32` compile-time constants (see
/// `StageOpKind::SubpassLoad`'s comment). \p Sample defaults (when null)
/// to a constant `i32 0`, so single-sample callers are unaffected; pass a
/// real (constant or divergent) `i32` value to read another sample of a
/// multisampled attachment (roadmap F8c). \p ResultTy (roadmap L179)
/// selects the scalar type read back -- a `subpassInput`'s attachment can
/// be any of Vulkan's three numeric-format classes, not only floating
/// point (an `isubpassInput`/`usubpassInput` reads a signed/unsigned `i32`
/// instead) -- and defaults (when null) to `f32`, so existing callers that
/// only ever read a floating-point attachment are unaffected.
llvm::CallInst *createStageSubpassLoad(llvm::IRBuilderBase &B,
                                       uint32_t AttachmentIndex,
                                       uint32_t Component,
                                       llvm::Value *Sample = nullptr,
                                       llvm::Type *ResultTy = nullptr);

/// `feme.stage.task.payload.store(offset, value)`, where \p Offset is the
/// constant byte offset within the task payload this store writes (see
/// `StageOpKind::TaskPayloadStore`'s comment).
llvm::CallInst *createStageTaskPayloadStore(llvm::IRBuilderBase &B,
                                            uint64_t Offset, llvm::Value *Val);

/// (Roadmap L47) `feme.stage.task.payload.store(offset, value)`, where
/// \p Offset is a *dynamic* (not necessarily constant) `i32` byte offset
/// within the task payload -- e.g. a per-invocation index
/// (`gl_LocalInvocationIndex`) into one of the payload's own array
/// members, a shape the constant-only overload above cannot represent.
/// The constant overload above is implemented in terms of this one.
llvm::CallInst *createStageTaskPayloadStore(llvm::IRBuilderBase &B,
                                            llvm::Value *Offset,
                                            llvm::Value *Val);

/// `feme.stage.task.payload.load(offset) -> value`, where \p Offset is the
/// constant byte offset within the task payload this read loads from, and
/// \p ResultTy is the scalar/vector type read back (see
/// `StageOpKind::TaskPayloadLoad`'s comment).
llvm::CallInst *createStageTaskPayloadLoad(llvm::IRBuilderBase &B,
                                           llvm::Type *ResultTy,
                                           uint64_t Offset);

/// (Roadmap L47) `feme.stage.task.payload.load(offset) -> value`, where
/// \p Offset is a *dynamic* (not necessarily constant) `i32` byte offset
/// -- see the dynamic-offset `createStageTaskPayloadStore` overload above
/// for why this is needed. The constant overload above is implemented in
/// terms of this one.
llvm::CallInst *createStageTaskPayloadLoad(llvm::IRBuilderBase &B,
                                           llvm::Type *ResultTy,
                                           llvm::Value *Offset);

/// `feme.stage.task.payload.atomicrmw(offset, op, value) -> old_value`,
/// where \p Offset is the constant byte offset within the task payload
/// this atomic RMW applies to, \p Op is the `llvm::AtomicRMWInst::BinOp`
/// operation, and \p Val is the RMW operand (see
/// `StageOpKind::TaskPayloadAtomicRMW`'s comment).
llvm::CallInst *createStageTaskPayloadAtomicRMW(llvm::IRBuilderBase &B,
                                                uint64_t Offset,
                                                llvm::AtomicRMWInst::BinOp Op,
                                                llvm::Value *Val);

/// (Roadmap L275) `feme.stage.task.payload.atomicrmw(offset, op, value) ->
/// old_value`, where \p Offset is a *dynamic* (not necessarily constant)
/// `i32` byte offset -- see the dynamic-offset `createStageTaskPayloadStore`
/// overload's own comment for why this is needed. The constant overload
/// above is implemented in terms of this one.
llvm::CallInst *createStageTaskPayloadAtomicRMW(llvm::IRBuilderBase &B,
                                                llvm::Value *Offset,
                                                llvm::AtomicRMWInst::BinOp Op,
                                                llvm::Value *Val);

/// `feme.stage.task.payload.cmpxchg(offset, compare, new_value) ->
/// old_value`, where \p Offset is the constant byte offset within the task
/// payload this compare-and-swap applies to, \p Compare is the expected
/// prior value, and \p NewVal is the value to conditionally swap in (see
/// `StageOpKind::TaskPayloadAtomicCmpXchg`'s comment).
llvm::CallInst *createStageTaskPayloadAtomicCmpXchg(llvm::IRBuilderBase &B,
                                                    uint64_t Offset,
                                                    llvm::Value *Compare,
                                                    llvm::Value *NewVal);

/// (Roadmap L275) `feme.stage.task.payload.cmpxchg(offset, compare,
/// new_value) -> old_value`, where \p Offset is a *dynamic* (not
/// necessarily constant) `i32` byte offset -- see the dynamic-offset
/// `createStageTaskPayloadStore` overload's own comment for why this is
/// needed. The constant overload above is implemented in terms of this
/// one.
llvm::CallInst *createStageTaskPayloadAtomicCmpXchg(llvm::IRBuilderBase &B,
                                                    llvm::Value *Offset,
                                                    llvm::Value *Compare,
                                                    llvm::Value *NewVal);

/// `feme.stage.set_mesh_outputs(vertex_count, primitive_count)` (see
/// `StageOpKind::SetMeshOutputs`'s comment).
llvm::CallInst *createStageSetMeshOutputs(llvm::IRBuilderBase &B,
                                          llvm::Value *VertexCount,
                                          llvm::Value *PrimitiveCount);

/// `feme.stage.emit_mesh_tasks(group_count_x, group_count_y,
/// group_count_z)` (see `StageOpKind::EmitMeshTasks`'s comment).
llvm::CallInst *createStageEmitMeshTasks(llvm::IRBuilderBase &B,
                                         llvm::Value *GroupCountX,
                                         llvm::Value *GroupCountY,
                                         llvm::Value *GroupCountZ);

/// `feme.stage.target.sample.position(sample, axis)` (see
/// `StageOpKind::TargetSamplePosition`'s comment).
llvm::CallInst *createStageTargetSamplePosition(llvm::IRBuilderBase &B,
                                                llvm::Value *Sample,
                                                unsigned Axis);

/// `feme.stage.target.sample.count()` (see
/// `StageOpKind::TargetSampleCount`'s comment).
llvm::CallInst *createStageTargetSampleCount(llvm::IRBuilderBase &B);
///@}

/// Reads back \p CI's operand \p Idx as a constant `i32`/`i8`/`i1`, or
/// `std::nullopt` if it is not a constant integer (a non-constant element
/// ID, row, or component is a validation failure, not a crash -- see
/// `feme::graphics::ValidateStagePass`).
std::optional<uint64_t> getStageOpConstantOperand(const llvm::CallInst &CI,
                                                  unsigned Idx);

} // namespace feme

#endif // FEME_CORE_STAGEOPS_H
