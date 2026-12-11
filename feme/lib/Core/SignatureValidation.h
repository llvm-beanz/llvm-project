//===- SignatureValidation.h - Shared signature rules --------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_LIB_CORE_SIGNATUREVALIDATION_H
#define FEME_LIB_CORE_SIGNATUREVALIDATION_H

#include "feme/Core/Signature.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Support/raw_ostream.h"

namespace feme::detail {

/// Reports \p Message to \p ErrOS, if given.
inline void reportSignature(llvm::raw_ostream *ErrOS,
                            const llvm::Twine &Message) {
  if (ErrOS)
    *ErrOS << "feme-verify-signature: " << Message << "\n";
}

/// `FirstComponent`/`ComponentCount`/`RowCount` describe a range that fits
/// within one register: at most 4 components, a non-empty count, and at
/// least one row.
template <typename Element>
bool checkShape(llvm::ArrayRef<Element> Elements, llvm::raw_ostream *ErrOS) {
  bool Ok = true;
  for (const auto &Elt : Elements) {
    if (Elt.FirstComponent >= 4) {
      reportSignature(ErrOS, "element " + llvm::Twine(Elt.ElementID) +
                                 ": first component " +
                                 llvm::Twine(Elt.FirstComponent) +
                                 " is out of range");
      Ok = false;
    }
    if (Elt.ComponentCount < 1 || Elt.ComponentCount > 4) {
      reportSignature(ErrOS, "element " + llvm::Twine(Elt.ElementID) +
                                 ": component count " +
                                 llvm::Twine(Elt.ComponentCount) +
                                 " is out of range");
      Ok = false;
    }
    if (Elt.FirstComponent + Elt.ComponentCount > 4) {
      reportSignature(
          ErrOS, "element " + llvm::Twine(Elt.ElementID) +
                     ": first component " + llvm::Twine(Elt.FirstComponent) +
                     " plus component count " +
                     llvm::Twine(Elt.ComponentCount) + " exceeds one register");
      Ok = false;
    }
    if (Elt.RowCount < 1) {
      reportSignature(ErrOS, "element " + llvm::Twine(Elt.ElementID) +
                                 ": row count must be >= 1");
      Ok = false;
    }
  }
  return Ok;
}

/// `BitWidth` is one of the widths FeMe's component types support.
template <typename Element>
bool checkBitWidth(llvm::ArrayRef<Element> Elements, llvm::raw_ostream *ErrOS) {
  bool Ok = true;
  for (const auto &Elt : Elements) {
    if (Elt.BitWidth != 8 && Elt.BitWidth != 16 && Elt.BitWidth != 32 &&
        Elt.BitWidth != 64) {
      reportSignature(ErrOS, "element " + llvm::Twine(Elt.ElementID) +
                                 ": bit width " + llvm::Twine(Elt.BitWidth) +
                                 " is not one of 8/16/32/64");
      Ok = false;
    }
  }
  return Ok;
}

/// `SemanticIndex` is only meaningful alongside a non-empty `SemanticName`.
template <typename Element>
bool checkSemanticIndex(llvm::ArrayRef<Element> Elements,
                        llvm::raw_ostream *ErrOS) {
  bool Ok = true;
  for (const auto &Elt : Elements) {
    if (Elt.SemanticName.empty() && Elt.SemanticIndex != 0) {
      reportSignature(ErrOS,
                      "element " + llvm::Twine(Elt.ElementID) +
                          ": semantic index is set without a semantic name");
      Ok = false;
    }
  }
  return Ok;
}

/// `Direction` and `Frequency` agree: patch elements are per-patch, and
/// non-patch elements are not.
template <typename Element>
bool checkDirectionFrequency(llvm::ArrayRef<Element> Elements,
                             llvm::raw_ostream *ErrOS) {
  bool Ok = true;
  for (const auto &Elt : Elements) {
    bool IsPatch = Elt.Direction == SignatureDirection::PatchInput ||
                   Elt.Direction == SignatureDirection::PatchOutput;
    bool IsPerPatch = Elt.Frequency == SignatureFrequency::PerPatch;
    if (IsPatch != IsPerPatch) {
      reportSignature(ErrOS,
                      "element " + llvm::Twine(Elt.ElementID) +
                          ": patch direction and per-patch frequency must "
                          "agree");
      Ok = false;
    }
  }
  return Ok;
}

/// (Roadmap H21a) `XfbOffset`/`XfbStride` are only meaningful alongside a
/// present `XfbBuffer`, and `XfbBuffer` is only ever set on an `Output`
/// element -- the only direction `VK_EXT_transform_feedback` ever captures
/// from. (Roadmap L419(p)) `XfbOffset` may legitimately be `std::nullopt`
/// even when `XfbBuffer` has a value -- that combination is a deliberate
/// "hole" (see `SignatureElement::XfbOffset`'s own comment), not an error.
template <typename Element>
bool checkXfbCapture(llvm::ArrayRef<Element> Elements,
                     llvm::raw_ostream *ErrOS) {
  bool Ok = true;
  for (const auto &Elt : Elements) {
    if (!Elt.XfbBuffer) {
      if (Elt.XfbOffset || Elt.XfbStride != 0) {
        reportSignature(ErrOS, "element " + llvm::Twine(Elt.ElementID) +
                                   ": transform-feedback offset/stride are set "
                                   "without a transform-feedback buffer");
        Ok = false;
      }
      // (Roadmap H101g) `XfbBufferArrayStride` only means anything for a
      // captured element -- it tells `captureTransformFeedback` which
      // *buffer* each row belongs to, which is meaningless without one to
      // begin with.
      if (Elt.XfbBufferArrayStride != 0) {
        reportSignature(ErrOS,
                        "element " + llvm::Twine(Elt.ElementID) +
                            ": transform-feedback-buffer-array stride is set "
                            "without a transform-feedback buffer");
        Ok = false;
      }
      if (Elt.XfbInstanceRows != 0 || Elt.XfbInstanceStride != 0) {
        reportSignature(ErrOS,
                        "element " + llvm::Twine(Elt.ElementID) +
                            ": transform-feedback instance layout is set "
                            "without a transform-feedback buffer");
        Ok = false;
      }
      continue;
    }
    if (Elt.Direction != SignatureDirection::Output) {
      reportSignature(ErrOS,
                      "element " + llvm::Twine(Elt.ElementID) +
                          ": transform-feedback buffer is only meaningful on "
                          "an output element");
      Ok = false;
    }
    // A struct-array instance layout needs both halves, and its rows per
    // instance must evenly divide the element's own row count.
    if ((Elt.XfbInstanceRows != 0) != (Elt.XfbInstanceStride != 0) ||
        (Elt.XfbInstanceRows != 0 &&
         (Elt.XfbInstanceRows > Elt.RowCount ||
          Elt.RowCount % Elt.XfbInstanceRows != 0))) {
      reportSignature(ErrOS,
                      "element " + llvm::Twine(Elt.ElementID) +
                          ": transform-feedback instance layout is "
                          "inconsistent with the element's own row count");
      Ok = false;
    }
    // (Roadmap H101g) A non-zero `XfbBufferArrayStride` must evenly
    // divide `RowCount` (it is, by construction, the number of inner
    // rows one array instance's own member spans, so `RowCount` is
    // always an exact multiple of it -- see this field's own comment)
    // and cannot exceed it (there must be at least one whole instance).
    if (Elt.XfbBufferArrayStride != 0 &&
        (Elt.XfbBufferArrayStride > Elt.RowCount ||
         Elt.RowCount % Elt.XfbBufferArrayStride != 0)) {
      reportSignature(ErrOS,
                      "element " + llvm::Twine(Elt.ElementID) +
                          ": transform-feedback-buffer-array stride does not "
                          "evenly divide the element's own row count");
      Ok = false;
    }
  }
  return Ok;
}

template <typename Element>
bool verifySignatureElementFields(llvm::ArrayRef<Element> Elements,
                                  llvm::raw_ostream *ErrOS) {
  bool Ok = checkShape(Elements, ErrOS);
  Ok = checkBitWidth(Elements, ErrOS) && Ok;
  Ok = checkSemanticIndex(Elements, ErrOS) && Ok;
  Ok = checkDirectionFrequency(Elements, ErrOS) && Ok;
  Ok = checkXfbCapture(Elements, ErrOS) && Ok;
  return Ok;
}

} // namespace feme::detail

#endif
