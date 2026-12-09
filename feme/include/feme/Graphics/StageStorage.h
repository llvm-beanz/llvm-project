//===- StageStorage.h - Host-owned structure-of-arrays stage storage -*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file declares `feme::graphics::StageStorage`, the host-owned
// structure-of-arrays block one compiled stage's `Inputs`/`Outputs` pointer
// addresses, plus the `feme::cpu::FemeStageLayout` describing it. It was
// `feme::graphics::executeDraws`'s own private helper first (roadmap R32);
// it is shared here because every stage chained behind the vertex stage
// (the hull control-point phase, the patch-constant phase, the domain
// stage) needs exactly the same "build one stage's storage from its own
// `EntrySignature`" step.
//
// Scope: 32-bit scalars only (or, for a `float`, a genuine `float32` value
// widened from a 16-bit `half` at the compiled wrapper's own load/store
// boundary -- roadmap L98(a)), matching the executor's own long-standing
// restriction -- `buildStageStorage` returns an `Error` for anything else
// rather than laying out storage the compiled wrapper would misread.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_GRAPHICS_STAGESTORAGE_H
#define FEME_GRAPHICS_STAGESTORAGE_H

#include "feme/Core/Signature.h"
#include "feme/Target/CPU/RuntimeABI.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/Error.h"

#include <cassert>
#include <cstdint>
#include <cstring>
#include <vector>

namespace feme::cpu {
class ExecutableStage;
} // namespace feme::cpu

namespace feme::graphics {

/// Host-owned structure-of-arrays storage for one stage's input or output
/// block (`FemeVertexArgs::Inputs`/`Outputs`, or any other stage's
/// equivalent), plus the dense `FemeStageLayout` describing it. A multi-row
/// (matrix) element's rows are addressed with \p Row, which defaults to 0
/// for every scalar/vector (`RowCount == 1`) caller.
struct StageStorage {
  /// Dense `ElementID` -> `FemeStageElement` table (see `FemeStageLayout`).
  std::vector<cpu::FemeStageElement> Elements;
  /// The raw bytes `Inputs`/`Outputs` points at.
  std::vector<uint8_t> Data;
  /// How many invocations `Data` was sized for, i.e. the valid range of
  /// every accessor's `Invocation` argument. One for a per-patch
  /// (`PatchInput`/`PatchOutput`) block.
  uint32_t InvocationCount = 0;

  /// The `FemeStageLayout` view of `Elements`. Only valid while this
  /// object is alive and `Elements` is not resized.
  cpu::FemeStageLayout layout() const {
    cpu::FemeStageLayout L{};
    L.Elements = Elements.data();
    L.ElementCount = static_cast<uint32_t>(Elements.size());
    return L;
  }

  uint32_t readRaw(uint32_t ElementID, uint32_t Component, uint32_t Invocation,
                   uint32_t Row = 0) const {
    const cpu::FemeStageElement &E = Elements[ElementID];
    uint64_t Off =
        E.DataOffset + (uint64_t)Row * E.RowStride +
        (uint64_t)(Component - E.FirstComponent) * E.ComponentStride +
        (uint64_t)Invocation * E.InvocationStride;
    assert(Off + sizeof(uint32_t) <= Data.size() &&
           "StageStorage::readRaw: computed offset is out of bounds -- a "
           "stale ElementID/Component/Invocation/Row, or a producer/"
           "consumer signature mismatch, would read past the storage "
           "buildStageStorage sized for this element");
    uint32_t V;
    std::memcpy(&V, Data.data() + Off, sizeof(uint32_t));
    return V;
  }

  void writeRaw(uint32_t ElementID, uint32_t Component, uint32_t Invocation,
                uint32_t Value, uint32_t Row = 0) {
    assert(ElementID < Elements.size() &&
           "StageStorage::writeRaw: ElementID out of range");
    const cpu::FemeStageElement &E = Elements[ElementID];
    uint64_t Off =
        E.DataOffset + (uint64_t)Row * E.RowStride +
        (uint64_t)(Component - E.FirstComponent) * E.ComponentStride +
        (uint64_t)Invocation * E.InvocationStride;
    assert(Off + sizeof(uint32_t) <= Data.size() &&
           "StageStorage::writeRaw: computed offset is out of bounds -- a "
           "stale ElementID/Component/Invocation/Row, or a producer/"
           "consumer signature mismatch, would write past the storage "
           "buildStageStorage sized for this element");
    std::memcpy(Data.data() + Off, &Value, sizeof(uint32_t));
  }

  float readFloat(uint32_t ElementID, uint32_t Component, uint32_t Invocation,
                  uint32_t Row = 0) const {
    uint32_t Bits = readRaw(ElementID, Component, Invocation, Row);
    float F;
    std::memcpy(&F, &Bits, sizeof(float));
    return F;
  }

  void writeFloat(uint32_t ElementID, uint32_t Component, uint32_t Invocation,
                  float Value, uint32_t Row = 0) {
    uint32_t Bits;
    std::memcpy(&Bits, &Value, sizeof(float));
    writeRaw(ElementID, Component, Invocation, Bits, Row);
  }
};

/// Reads \p Stage's serialized `feme::EntrySignature` metadata, or an
/// `Error` if it has none -- every stage the executor runs must have been
/// imported/authored with its signature attached (roadmap R17/R18).
llvm::Expected<EntrySignature>
getStageSignature(const cpu::ExecutableStage &Stage);

/// Builds a `StageStorage` for every \p Direction-matching element of
/// \p Sig, sized for \p InvocationCount invocations. A system-value
/// *input* element gets a dense `FemeStageElement` entry (so the layout
/// stays dense by `ElementID`) but no storage, since the compiled wrapper
/// sources it from its invocation record rather than from `DataOffset` --
/// *unless* \p AllInputSystemValuesAreStorageBacked (roadmap H5h), for a
/// geometry stage's own `gl_in[]`-shaped input signature: every one of its
/// system-value members (`gl_in[].gl_Position`/`gl_PointSize`/
/// `gl_ClipDistance`/`gl_CullDistance`, but not `PrimitiveID`/
/// `InvocationID`, which the wrapper still sources from
/// `FemeGeometryInvocation` regardless) is addressed with a genuinely
/// dynamic per-vertex-in-primitive index (`GeometryWrapper.cpp`'s
/// `lowerGeometryInputLoad`), unlike every other stage's own fixed-field
/// system values, so it always needs real storage.
///
/// A per-patch direction (`PatchInput`/`PatchOutput`) is exactly the
/// \p InvocationCount == 1 case: one patch's worth of storage, addressed by
/// row/component alone.
llvm::Expected<StageStorage>
buildStageStorage(const EntrySignature &Sig, SignatureDirection Direction,
                  uint32_t InvocationCount,
                  bool AllInputSystemValuesAreStorageBacked = false);

/// Copies every element of \p From's invocations `[0, From.InvocationCount)`
/// into \p To's invocations starting at \p DestBase. Both blocks must have
/// been built by `buildStageStorage` from the same signature and direction,
/// so their `Elements` tables agree on everything but their invocation
/// strides; this is a per-scalar copy rather than a `memcpy` precisely
/// because those strides differ (the layout is
/// row-major-then-component-major with the invocation index innermost).
///
/// This is what concatenating many patches' domain-stage outputs into one
/// flat rasterizable block needs (roadmap H4, `feme::graphics::
/// executeDraws`), where each patch's own point count is only known after
/// its tessellation factors have been computed.
void appendStageInvocations(const StageStorage &From, StageStorage &To,
                            uint32_t DestBase);

/// The first \p Direction element of \p Sig naming system value \p SysVal,
/// or null if it declares none.
const SignatureElement *findElement(const EntrySignature &Sig,
                                    SignatureDirection Direction,
                                    SignatureSystemValue SysVal);

/// The first non-system-value \p Direction element of \p Sig at
/// \p Location/\p Index whose own `FirstComponent` is \p Component, or
/// null if it declares none. (Roadmap L94(h)) SPIR-V's `Component`
/// decoration lets multiple otherwise-unrelated interface variables share
/// one `Location`, each occupying its own disjoint sub-range of that
/// location's four components (e.g. two `vec2`s, one at `Component=0`
/// and another at `Component=2`) -- matching by `Location`/`Index` alone,
/// as before this milestone, could therefore find the wrong one of
/// several same-`Location` elements, or silently link two elements that
/// merely share a `Location` but occupy different components.
const SignatureElement *findElementByLocation(const EntrySignature &Sig,
                                              SignatureDirection Direction,
                                              uint32_t Location,
                                              uint32_t Index = 0,
                                              uint32_t Component = 0);

/// (Roadmap L134(b)) The first non-system-value \p Direction element of
/// \p Sig whose own consecutive-location span
/// `[Elt.Location, Elt.Location + Elt.RowCount)` contains \p Location --
/// unlike `findElementByLocation`'s exact match (right for linking a
/// whole varying/matrix at its own single declared base `Location`),
/// per-color-attachment binding is inherently per-*location*: each bound
/// color attachment index corresponds to exactly one Vulkan `location`,
/// so a fragment-output *array* (`RowCount > 1`, e.g. GLSL's
/// `layout(location = 0) out vec4 frag_out[3];`) spanning several
/// consecutive locations must resolve each of those locations to the
/// correct `Row` within its own single `SignatureElement`, not just that
/// element's base `Location`. Without this, every color attachment past
/// an array output's base location was silently left unbound. On a
/// match, `*OutRow` is set to `Location - Elt.Location`; left unmodified
/// otherwise.
const SignatureElement *findElementCoveringLocation(
    const EntrySignature &Sig, SignatureDirection Direction, uint32_t Location,
    uint32_t &OutRow, uint32_t Index = 0, uint32_t Component = 0);

/// (Roadmap L277) Collects *every* non-system-value \p Direction element
/// of \p Sig at \p Index whose own consecutive-location span contains
/// \p Location, regardless of its own `FirstComponent` -- unlike
/// `findElementCoveringLocation`'s single fixed-`Component` match
/// (`Component = 0` by default), which only ever finds the one element
/// occupying that location's *first* component. SPIR-V's `Component`
/// decoration lets several otherwise-unrelated interface variables share
/// one `Location`, each occupying its own disjoint component sub-range
/// (e.g. `dEQP-VK.glsl.440.linkage.varying.component.frag_out.ivec2.
/// as_int_int`'s fragment stage declares two separate scalar `int`
/// outputs at the same location, one at `Component=0` and one at
/// `Component=1`, together forming one `ivec2` color-attachment write) --
/// looking up only the `Component=0` element, as every other color-
/// attachment binding path in this file does, silently drops every other
/// split element's own component(s) instead of merging them all into one
/// color value. `OutElements`/`OutRows` are appended to in matching
/// order (parallel arrays), not cleared first, so a caller building up a
/// combined per-attachment element list across several calls (or
/// starting from a non-empty vector) is safe.
void findElementsCoveringLocation(
    const EntrySignature &Sig, SignatureDirection Direction, uint32_t Location,
    llvm::SmallVectorImpl<const SignatureElement *> &OutElements,
    llvm::SmallVectorImpl<uint32_t> &OutRows, uint32_t Index = 0);

} // namespace feme::graphics

#endif // FEME_GRAPHICS_STAGESTORAGE_H
