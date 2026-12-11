//===- SignatureParse.cpp - Owned signature parsing -----------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Core/SignatureView.h"
#include "llvm/Support/ErrorHandling.h"

using namespace feme;
using namespace llvm;

namespace {
Error readFailure(const SignatureReadFailure &F) {
  switch (F.Error) {
  case SignatureReadError::TooShort:
    return createStringError(inconvertibleErrorCode(),
                             "FeMe signature too short: expected at least "
                             "%zu bytes, got %zu",
                             2 * sizeof(uint32_t), F.Bytes);
  case SignatureReadError::Version:
    return createStringError(inconvertibleErrorCode(),
                             "FeMe signature has ABI version %u, expected %u",
                             F.Value, SignatureAbiVersion);
  case SignatureReadError::TruncatedField:
    return createStringError(inconvertibleErrorCode(),
                             "FeMe signature truncated while reading "
                             "element %u's %s",
                             F.Element, F.Field);
  case SignatureReadError::TruncatedName:
    return createStringError(inconvertibleErrorCode(),
                             "FeMe signature truncated while reading "
                             "element %u's semantic name",
                             F.Element);
  case SignatureReadError::UnknownEnum:
    return createStringError(inconvertibleErrorCode(),
                             "FeMe signature element names an unknown %s (%u)",
                             F.Field, F.Value);
  case SignatureReadError::TrailingBytes:
    return createStringError(inconvertibleErrorCode(),
                             "FeMe signature has %zu trailing bytes", F.Bytes);
  case SignatureReadError::InsufficientScratch:
    return createStringError(inconvertibleErrorCode(),
                             "FeMe signature scratch is too small");
  case SignatureReadError::None:
    return createStringError(inconvertibleErrorCode(),
                             "FeMe signature decoder failed without an error");
  }
  llvm_unreachable("unknown signature read error");
}

SignatureElement ownElement(const SignatureElementView &V) {
  SignatureElement E;
  E.ElementID = V.ElementID;
  E.Direction = V.Direction;
  E.Location = V.Location;
  E.Index = V.Index;
  E.SemanticName.assign(V.SemanticName.data(), V.SemanticName.size());
  E.SemanticIndex = V.SemanticIndex;
  E.SystemValue = V.SystemValue;
  E.ComponentType = V.ComponentType;
  E.BitWidth = V.BitWidth;
  E.FirstComponent = V.FirstComponent;
  E.ComponentCount = V.ComponentCount;
  E.RowCount = V.RowCount;
  E.RowCountIsVertexArray = V.RowCountIsVertexArray;
  E.XfbBufferArrayStride = V.XfbBufferArrayStride;
  E.XfbInstanceRows = V.XfbInstanceRows;
  E.XfbInstanceStride = V.XfbInstanceStride;
  E.Interpolation = V.Interpolation;
  E.Frequency = V.Frequency;
  E.Stream = V.Stream;
  E.FromInputPatch = V.FromInputPatch;
  E.CapturedSelfIndex = V.CapturedSelfIndex;
  E.XfbBuffer = V.XfbBuffer;
  E.XfbOffset = V.XfbOffset;
  E.XfbStride = V.XfbStride;
  return E;
}
} // namespace

Expected<EntrySignature> feme::parseSignature(ArrayRef<uint8_t> Bytes) {
  SignatureReader Reader(Bytes);
  if (!Reader.valid())
    return readFailure(Reader.failure());
  EntrySignature Sig;
  Sig.Elements.reserve(Reader.size());
  for (uint32_t I = 0; I < Reader.size(); ++I) {
    SignatureElementView Element;
    if (!Reader.read(Element))
      return readFailure(Reader.failure());
    Sig.Elements.push_back(ownElement(Element));
  }
  if (!Reader.finish())
    return readFailure(Reader.failure());
  return Sig;
}
