//===- SignatureView.cpp - Borrowed signature decoding --------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Core/SignatureView.h"
#include "SignatureValidation.h"
#include "llvm/Support/Endian.h"

#include <algorithm>

using namespace feme;
using namespace llvm;

SignatureReader::SignatureReader(ArrayRef<uint8_t> Bytes) : Remaining(Bytes) {
  if (Remaining.size() < 2 * sizeof(uint32_t)) {
    Failure = {SignatureReadError::TooShort, 0, 0, nullptr, Bytes.size()};
    return;
  }
  auto Version = support::endian::read32le(Remaining.data());
  if (Version != SignatureAbiVersion) {
    Failure = {SignatureReadError::Version, 0, Version};
    return;
  }
  Count = support::endian::read32le(Remaining.data() + sizeof(uint32_t));
  Remaining = Remaining.drop_front(2 * sizeof(uint32_t));
  if (Count >
      Remaining.size() / (SignatureElementFixedFieldCount * sizeof(uint32_t)))
    Failure = {SignatureReadError::TruncatedField, 0, 0, "element ID"};
}

bool SignatureReader::field(const char *Name, uint32_t &Value) {
  if (Remaining.size() < sizeof(uint32_t)) {
    Failure = {SignatureReadError::TruncatedField, Index, 0, Name};
    return false;
  }
  Value = support::endian::read32le(Remaining.data());
  Remaining = Remaining.drop_front(sizeof(uint32_t));
  return true;
}

bool SignatureReader::boolean(const char *Name, bool &Value) {
  uint32_t Raw;
  if (!field(Name, Raw))
    return false;
  Value = Raw != 0;
  return true;
}

bool SignatureReader::optional(const char *Flag, const char *Name,
                               std::optional<uint32_t> &Value) {
  uint32_t Raw;
  bool Present;
  if (!boolean(Flag, Present) || !field(Name, Raw))
    return false;
  Value = Present ? std::optional<uint32_t>(Raw) : std::nullopt;
  return true;
}

template <typename Enum>
bool SignatureReader::enumeration(const char *Name, Enum &Value,
                                  uint32_t Limit) {
  uint32_t Raw;
  if (!field(Name, Raw))
    return false;
  if (Raw >= Limit) {
    Failure = {SignatureReadError::UnknownEnum, Index, Raw, Name};
    return false;
  }
  Value = static_cast<Enum>(Raw);
  return true;
}

bool SignatureReader::read(SignatureElementView &E) {
  if (!valid() || Index == Count)
    return false;
  E = {};
  uint32_t NameLength;
  if (!field("element ID", E.ElementID) ||
      !enumeration("direction", E.Direction, 4) ||
      !optional("location flag", "location", E.Location) ||
      !field("dual-source-blend index", E.Index) ||
      !field("semantic name length", NameLength))
    return false;
  if (NameLength > Remaining.size()) {
    Failure = {SignatureReadError::TruncatedName, Index};
    return false;
  }
  E.SemanticName =
      StringRef(reinterpret_cast<const char *>(Remaining.data()), NameLength);
  Remaining = Remaining.drop_front(NameLength);
  if (!field("semantic index", E.SemanticIndex) ||
      !enumeration("system value", E.SystemValue,
                   uint32_t(SignatureSystemValue::NumSystemValues)) ||
      !enumeration("component type", E.ComponentType, 4) ||
      !field("bit width", E.BitWidth) ||
      !field("first component", E.FirstComponent) ||
      !field("component count", E.ComponentCount) ||
      !field("row count", E.RowCount) ||
      !enumeration("interpolation mode", E.Interpolation, 7) ||
      !enumeration("frequency", E.Frequency, 4) || !field("stream", E.Stream) ||
      !boolean("from-input-patch flag", E.FromInputPatch) ||
      !boolean("row-count-is-vertex-array flag", E.RowCountIsVertexArray) ||
      !optional("has-transform-feedback-buffer flag",
                "transform-feedback buffer", E.XfbBuffer) ||
      !optional("has-transform-feedback-offset flag",
                "transform-feedback offset", E.XfbOffset) ||
      !field("transform-feedback stride", E.XfbStride) ||
      !boolean("captured-self-index flag", E.CapturedSelfIndex) ||
      !field("transform-feedback-buffer-array stride",
             E.XfbBufferArrayStride) ||
      !field("transform-feedback instance rows", E.XfbInstanceRows) ||
      !field("transform-feedback instance stride", E.XfbInstanceStride))
    return false;
  ++Index;
  return true;
}

bool SignatureReader::finish() {
  if (!valid())
    return false;
  if (Index != Count) {
    Failure = {SignatureReadError::TruncatedField, Index, 0, "element ID"};
    return false;
  }
  if (!Remaining.empty()) {
    Failure = {SignatureReadError::TrailingBytes, 0, 0, nullptr,
               Remaining.size()};
    return false;
  }
  return true;
}

bool feme::readSignatureView(ArrayRef<uint8_t> Bytes,
                             MutableArrayRef<SignatureElementView> Scratch,
                             ArrayRef<SignatureElementView> &Elements,
                             SignatureReadFailure *Failure) {
  Elements = {};
  SignatureReader Reader(Bytes);
  auto Fail = [&] {
    if (Failure)
      *Failure = Reader.failure();
    return false;
  };
  if (!Reader.valid())
    return Fail();
  if (Reader.size() > Scratch.size()) {
    if (Failure)
      *Failure = {SignatureReadError::InsufficientScratch};
    return false;
  }
  for (uint32_t I = 0; I < Reader.size(); ++I)
    if (!Reader.read(Scratch[I]))
      return Fail();
  if (!Reader.finish())
    return Fail();
  if (Failure)
    *Failure = {};
  Elements = Scratch.take_front(Reader.size());
  return true;
}

bool feme::verifySignatureView(ArrayRef<SignatureElementView> Elements,
                               MutableArrayRef<uint32_t> ElementIDs,
                               raw_ostream *ErrOS) {
  if (ElementIDs.size() < Elements.size()) {
    feme::detail::reportSignature(ErrOS, "element ID scratch is too small");
    return false;
  }
  ElementIDs = ElementIDs.take_front(Elements.size());
  for (size_t I = 0; I < Elements.size(); ++I)
    ElementIDs[I] = Elements[I].ElementID;
  bool Unique = true;
  if (ElementIDs.size() > 1) {
    std::sort(ElementIDs.begin(), ElementIDs.end());
    for (size_t I = 1; I < ElementIDs.size(); ++I)
      if (ElementIDs[I] == ElementIDs[I - 1]) {
        feme::detail::reportSignature(ErrOS, "duplicate element ID " +
                                                 Twine(ElementIDs[I]));
        Unique = false;
      }
  }
  return feme::detail::verifySignatureElementFields(Elements, ErrOS) && Unique;
}
