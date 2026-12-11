//===- Signature.cpp - Source-independent signature reflection ----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Core/Signature.h"
#include "SignatureValidation.h"
#include "feme/Core/SignatureView.h"

#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/raw_ostream.h"

#include <cassert>
#include <cstring>

using namespace llvm;
using namespace feme;

namespace {

/// Every `ElementID` is unique within \p Sig.
bool checkUniqueElementIDs(const EntrySignature &Sig, raw_ostream *ErrOS) {
  bool Ok = true;
  DenseSet<uint32_t> Seen;
  for (const SignatureElement &Elt : Sig.Elements) {
    if (!Seen.insert(Elt.ElementID).second) {
      feme::detail::reportSignature(ErrOS, "duplicate element ID " +
                                               Twine(Elt.ElementID));
      Ok = false;
    }
  }
  return Ok;
}

} // namespace

bool feme::verifySignature(const EntrySignature &Sig, raw_ostream *ErrOS) {
  // Each check runs (and reports) independently rather than short-circuiting
  // on the first failure, so a single verification reports every rule a
  // signature violates, not just the first one found (matching
  // feme::cpu::verifyStructured's convention).
  bool Ok = checkUniqueElementIDs(Sig, ErrOS);
  Ok = feme::detail::verifySignatureElementFields(
           ArrayRef<SignatureElement>(Sig.Elements), ErrOS) &&
       Ok;
  return Ok;
}

std::vector<uint8_t> feme::serializeSignature(const EntrySignature &Sig) {
  size_t TotalSemanticBytes = 0;
  for (const SignatureElement &Elt : Sig.Elements)
    TotalSemanticBytes += Elt.SemanticName.size();

  std::vector<uint8_t> Bytes(
      /*version + element count*/ 2 * sizeof(uint32_t) +
      Sig.Elements.size() * SignatureElementFixedFieldCount * sizeof(uint32_t) +
      TotalSemanticBytes);
  uint8_t *P = Bytes.data();
  auto WriteNext = [&](uint32_t V) {
    support::endian::write32le(P, V);
    P += sizeof(uint32_t);
  };
  auto WriteBytes = [&](StringRef S) {
    std::memcpy(P, S.data(), S.size());
    P += S.size();
  };

  WriteNext(SignatureAbiVersion);
  WriteNext(static_cast<uint32_t>(Sig.Elements.size()));
  for (const SignatureElement &Elt : Sig.Elements) {
    WriteNext(Elt.ElementID);
    WriteNext(static_cast<uint32_t>(Elt.Direction));
    WriteNext(Elt.Location.has_value() ? 1u : 0u);
    WriteNext(Elt.Location.value_or(0u));
    WriteNext(Elt.Index);
    WriteNext(static_cast<uint32_t>(Elt.SemanticName.size()));
    WriteBytes(Elt.SemanticName);
    WriteNext(Elt.SemanticIndex);
    WriteNext(static_cast<uint32_t>(Elt.SystemValue));
    WriteNext(static_cast<uint32_t>(Elt.ComponentType));
    WriteNext(Elt.BitWidth);
    WriteNext(Elt.FirstComponent);
    WriteNext(Elt.ComponentCount);
    WriteNext(Elt.RowCount);
    WriteNext(static_cast<uint32_t>(Elt.Interpolation));
    WriteNext(static_cast<uint32_t>(Elt.Frequency));
    WriteNext(Elt.Stream);
    WriteNext(Elt.FromInputPatch ? 1u : 0u);
    WriteNext(Elt.RowCountIsVertexArray ? 1u : 0u);
    WriteNext(Elt.XfbBuffer.has_value() ? 1u : 0u);
    WriteNext(Elt.XfbBuffer.value_or(0u));
    WriteNext(Elt.XfbOffset.has_value() ? 1u : 0u);
    WriteNext(Elt.XfbOffset.value_or(0u));
    WriteNext(Elt.XfbStride);
    WriteNext(Elt.CapturedSelfIndex ? 1u : 0u);
    WriteNext(Elt.XfbBufferArrayStride);
    WriteNext(Elt.XfbInstanceRows);
    WriteNext(Elt.XfbInstanceStride);
  }
  assert(P == Bytes.data() + Bytes.size() &&
         "computed size did not match bytes actually written");
  return Bytes;
}
