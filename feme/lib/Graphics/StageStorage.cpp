//===- StageStorage.cpp - Host-owned structure-of-arrays stage storage --===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Graphics/StageStorage.h"

#include "feme/Target/CPU/ExecutableStage.h"

#include "llvm/Support/Error.h"

#include <algorithm>
#include <cassert>

using namespace llvm;

namespace feme::graphics {

namespace {

uint32_t scalarKindFor(SignatureComponentType Ty) {
  switch (Ty) {
  case SignatureComponentType::Float:
    return static_cast<uint32_t>(cpu::StageLayoutScalarKind::Float);
  case SignatureComponentType::SInt:
    return static_cast<uint32_t>(cpu::StageLayoutScalarKind::SInt);
  case SignatureComponentType::UInt:
    return static_cast<uint32_t>(cpu::StageLayoutScalarKind::UInt);
  case SignatureComponentType::Bool:
    return static_cast<uint32_t>(cpu::StageLayoutScalarKind::Bool);
  }
  llvm_unreachable("unhandled SignatureComponentType");
}

} // namespace

Expected<EntrySignature> getStageSignature(const cpu::ExecutableStage &Stage) {
  ArrayRef<uint8_t> Bytes = Stage.getSignature();
  if (Bytes.empty())
    return createStringError(inconvertibleErrorCode(),
                             "compiled stage has no attached signature "
                             "metadata; the executor cannot bind its "
                             "inputs/outputs");
  return parseSignature(Bytes);
}

Expected<StageStorage> buildStageStorage(const EntrySignature &Sig,
                                         SignatureDirection Direction,
                                         uint32_t InvocationCount,
                                         bool AllInputSystemValuesAreStorageBacked) {
  StageStorage Storage;
  Storage.InvocationCount = InvocationCount;
  uint32_t MaxID = 0;
  bool Any = false;
  for (const SignatureElement &Elt : Sig.Elements) {
    if (Elt.Direction != Direction)
      continue;
    Any = true;
    MaxID = std::max(MaxID, Elt.ElementID);
  }
  if (!Any)
    return Storage;

  Storage.Elements.assign(MaxID + 1, cpu::FemeStageElement{});
  uint64_t Offset = 0;
  for (const SignatureElement &Elt : Sig.Elements) {
    if (Elt.Direction != Direction)
      continue;

    cpu::FemeStageElement &E = Storage.Elements[Elt.ElementID];
    E.ElementID = Elt.ElementID;
    E.FirstComponent = Elt.FirstComponent;
    E.ComponentCount = Elt.ComponentCount;
    E.RowCount = Elt.RowCount;
    E.Interpolation = static_cast<uint32_t>(Elt.Interpolation);
    E.Frequency = static_cast<uint32_t>(Elt.Frequency);
    E.SystemValue = static_cast<uint32_t>(Elt.SystemValue);
    if (Elt.SystemValue != SignatureSystemValue::None)
      E.Flags |= cpu::FEME_STAGE_ELEMENT_SYSTEM_VALUE;
    // A system-value *input* is normally sourced from the invocation
    // record by the compiled wrapper, not from this layout's
    // `DataOffset` (see VertexWrapper.cpp/FragmentWrapper.cpp's
    // `lowerVertexInputLoad`/`lowerFragmentInputLoad`), so it needs no
    // storage. An output is always written through stage storage
    // regardless of `SystemValue` (e.g. `SV_Position` -- see
    // `lowerVertexOutputStore`), so only skip allocating storage for an
    // input.
    //
    // (roadmap H7x) `gl_ClipDistance`/`gl_CullDistance` fragment *inputs*,
    // and (roadmap H5h) any geometry-stage `gl_in[]` system-value input
    // when \p AllInputSystemValuesAreStorageBacked is set, are two
    // exceptions: both are read/written through this same `StageStorage`
    // rather than a per-invocation record field, so both still need real
    // storage allocated here.
    //
    // (roadmap H112) A hull/domain stage's own `Position`/`ClipDistance`/
    // `CullDistance`/`PointSize` *input* -- a per-control-point attribute
    // merely forwarded from the previous stage's matching output, per
    // `HullWrapper.cpp`'s `lowerHullInputLoad`/`DomainWrapper.cpp`'s
    // `lowerDomainInputLoad`'s own `default` case, which addresses it
    // exactly like an ordinary varying (through this same
    // `computeStageStorageAddress`-based storage, never an invocation
    // record) -- is a third such exception, alongside `ClipDistance`/
    // `CullDistance` above. `PatchPipeline.cpp`'s own
    // `isForwardedFromProducerStage` (this same milestone's earlier
    // producer/consumer *linking* fix) already lets `copyLinkedElements`
    // try to copy a value into exactly this element; without also listing
    // `Position`/`PointSize` here, `buildStageStorage` still silently left
    // their own `FemeStageElement` at its zero-initialized default (no
    // storage allocated at all, `BitWidth == 0`), and `copyLinkedElements`
    // wrote straight past the (empty) `Data` buffer -- the fragment-stage
    // `gl_FragCoord`/`gl_FragCoord`-alike case below is unaffected: per
    // `FragmentWrapper.cpp`'s `loadFragmentSystemValue`, a fragment
    // stage's own `Position` input is always read from its invocation
    // record, never this storage, so allocating (unused) storage for it
    // here is harmless.
    //
    // (roadmap H7x) `Executor.cpp` links `ClipDistance`/`CullDistance`
    // fragment inputs into the ordinary `Varyings` list by `SystemValue`
    // (they carry no `Location` of their own) the same way any other
    // varying is. (W4 slice 2) `SV_Barycentrics` is a synthetic varying in
    // that same list, so it is storage-backed too.
    //
    // (roadmap H5h) The one geometry-stage caller (`Executor.cpp`'s
    // `executeDraws`, building a geometry entry's own `gl_in[]`-shaped
    // input signature) sets \p AllInputSystemValuesAreStorageBacked for
    // every system value except `PrimitiveID`/`InvocationID` (still
    // sourced from `FemeGeometryInvocation`, never from this storage) --
    // since `GeometryWrapper.cpp`'s `lowerGeometryInputLoad` always
    // addresses *every* geometry input it handles through
    // `computeStageStorageAddress` with a genuinely dynamic
    // per-vertex-in-primitive index, unlike a vertex/fragment stage's own
    // fixed-field system values (e.g. fragment's own `gl_FragCoord`,
    // which shares the same `SystemValue::Position` enumerant but is
    // always read from its invocation record, never storage, so it never
    // needs an arbitrary runtime index). Without this,
    // `buildStageStorage` silently left `gl_in[].gl_Position`'s own
    // `FemeStageElement` at its zero-initialized default (no storage
    // allocated at all), and `StageLink.cpp`'s `copyLinkedElements` --
    // which does try to copy it, since `linkStageElements`'s own consumer
    // filter only excludes `PrimitiveID`/`InvocationID` -- wrote straight
    // past the (empty) `Data` buffer.
    //
    // A Direct3D hull/domain stage may also forward
    // `SV_RenderTargetArrayIndex`/`SV_ViewportArrayIndex` per control point
    // (VPAndRTArrayIndexFromAnyShaderFeedingRasterizer); the fragment
    // stage reads its own from the invocation record, so storage for it
    // there is unused.
    bool IsForwardedPerControlPointInput =
        Direction == SignatureDirection::Input &&
        (Elt.SystemValue == SignatureSystemValue::ClipDistance ||
         Elt.SystemValue == SignatureSystemValue::CullDistance ||
         Elt.SystemValue == SignatureSystemValue::Position ||
         Elt.SystemValue == SignatureSystemValue::PointSize ||
         Elt.SystemValue == SignatureSystemValue::Barycentrics ||
         Elt.SystemValue == SignatureSystemValue::RenderTargetArrayIndex ||
         Elt.SystemValue == SignatureSystemValue::ViewportArrayIndex);
    bool IsGeometryInputVertexArrayMember =
        AllInputSystemValuesAreStorageBacked &&
        Direction == SignatureDirection::Input &&
        Elt.SystemValue != SignatureSystemValue::PrimitiveID &&
        Elt.SystemValue != SignatureSystemValue::InvocationID;
    if (Elt.SystemValue != SignatureSystemValue::None &&
        Direction == SignatureDirection::Input &&
        !IsForwardedPerControlPointInput && !IsGeometryInputVertexArrayMember)
      continue;
    // (Roadmap L98(a)) A 16-bit `float16_t`/`f16vec*` element is the one
    // other width accepted here, alongside the ordinary 32-bit case: it is
    // stored as a genuine (widened) IEEE-754 `float32` value in an
    // ordinary 4-byte slot, not its own raw 16-bit bit pattern. This keeps
    // every consumer of this storage -- most importantly
    // `Executor.cpp`'s `lerpVertex`, which already interpolates any
    // `Float`-`ComponentType` varying as a real `float32` bit pattern,
    // with no notion of a narrower source width -- correct with no
    // further change: the compiled wrapper (`VertexWrapper.cpp`/
    // `HullWrapper.cpp`/`DomainWrapper.cpp`/`GeometryWrapper.cpp`/
    // `FragmentWrapper.cpp`) is responsible for widening (`fpext`) a
    // `half` value to `float` immediately before every store here, and
    // narrowing (`fptrunc`) back immediately after every load, so this
    // storage layer itself never observes a genuine 16-bit value. A
    // 16-bit *non*-float element (there is currently no such shape in
    // FeMe's own `SignatureComponentType` set, but the check below is
    // explicit about it in case one is ever added) is declined exactly
    // like any other still-unsupported width.
    bool IsWidenedHalf =
        Elt.BitWidth == 16 && Elt.ComponentType == SignatureComponentType::Float;
    if (Elt.BitWidth != 32 && !IsWidenedHalf)
      return createStringError(inconvertibleErrorCode(),
                               "stage element %u has a %u-bit scalar; only "
                               "32-bit (or, for a float, 16-bit widened) "
                               "elements are implemented yet",
                               Elt.ElementID, Elt.BitWidth);

    E.ScalarKind = scalarKindFor(Elt.ComponentType);
    E.BitWidth = 32;
    E.InvocationStride = 4;
    E.ComponentStride = InvocationCount * 4;
    E.RowStride = E.ComponentStride * Elt.ComponentCount;
    E.DataOffset = Offset;
    Offset += (uint64_t)Elt.RowCount * Elt.ComponentCount * InvocationCount * 4;
  }
  Storage.Data.assign(Offset, 0);
  return Storage;
}

void appendStageInvocations(const StageStorage &From, StageStorage &To,
                            uint32_t DestBase) {
  assert(From.Elements.size() == To.Elements.size() &&
         "appendStageInvocations needs two blocks of the same signature");
  for (const cpu::FemeStageElement &E : From.Elements) {
    if (E.BitWidth == 0)
      continue;
    for (uint32_t Row = 0; Row != E.RowCount; ++Row)
      for (uint32_t C = 0; C != E.ComponentCount; ++C)
        for (uint32_t I = 0; I != From.InvocationCount; ++I)
          To.writeRaw(E.ElementID, E.FirstComponent + C, DestBase + I,
                      From.readRaw(E.ElementID, E.FirstComponent + C, I, Row),
                      Row);
  }
}

const SignatureElement *findElement(const EntrySignature &Sig,
                                    SignatureDirection Direction,
                                    SignatureSystemValue SysVal) {
  for (const SignatureElement &Elt : Sig.Elements)
    if (Elt.Direction == Direction && Elt.SystemValue == SysVal)
      return &Elt;
  return nullptr;
}

const SignatureElement *findElementByLocation(const EntrySignature &Sig,
                                              SignatureDirection Direction,
                                              uint32_t Location,
                                              uint32_t Index,
                                              uint32_t Component) {
  for (const SignatureElement &Elt : Sig.Elements)
    if (Elt.Direction == Direction &&
        Elt.SystemValue == SignatureSystemValue::None &&
        Elt.Location == Location && Elt.Index == Index &&
        Elt.FirstComponent == Component)
      return &Elt;
  return nullptr;
}

const SignatureElement *findElementCoveringLocation(
    const EntrySignature &Sig, SignatureDirection Direction, uint32_t Location,
    uint32_t &OutRow, uint32_t Index, uint32_t Component) {
  for (const SignatureElement &Elt : Sig.Elements) {
    if (Elt.Direction != Direction ||
        Elt.SystemValue != SignatureSystemValue::None ||
        Elt.Index != Index || Elt.FirstComponent != Component || !Elt.Location)
      continue;
    uint32_t Base = *Elt.Location;
    if (Location >= Base && Location - Base < Elt.RowCount) {
      OutRow = Location - Base;
      return &Elt;
    }
  }
  return nullptr;
}

void findElementsCoveringLocation(
    const EntrySignature &Sig, SignatureDirection Direction, uint32_t Location,
    SmallVectorImpl<const SignatureElement *> &OutElements,
    SmallVectorImpl<uint32_t> &OutRows, uint32_t Index) {
  for (const SignatureElement &Elt : Sig.Elements) {
    if (Elt.Direction != Direction ||
        Elt.SystemValue != SignatureSystemValue::None ||
        Elt.Index != Index || !Elt.Location)
      continue;
    uint32_t Base = *Elt.Location;
    if (Location >= Base && Location - Base < Elt.RowCount) {
      OutElements.push_back(&Elt);
      OutRows.push_back(Location - Base);
    }
  }
}

} // namespace feme::graphics
