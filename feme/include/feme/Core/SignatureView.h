//===- SignatureView.h - Borrowed signature decoding ------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_CORE_SIGNATUREVIEW_H
#define FEME_CORE_SIGNATUREVIEW_H

#include "feme/Core/Signature.h"
#include "llvm/ADT/StringRef.h"

namespace feme {

using SignatureElementView = BasicSignatureElement<llvm::StringRef>;
/// Wire records contain these fixed DWORDs plus semantic-name bytes.
constexpr size_t SignatureElementFixedFieldCount = 27;

enum class SignatureReadError {
  None,
  TooShort,
  Version,
  TruncatedField,
  TruncatedName,
  UnknownEnum,
  InsufficientScratch,
  TrailingBytes
};

struct SignatureReadFailure {
  SignatureReadError Error = SignatureReadError::None;
  uint32_t Element = 0, Value = 0;
  const char *Field = nullptr;
  size_t Bytes = 0;
};

/// Allocation-free decoder. Semantic names borrow Bytes through consumption.
class SignatureReader {
public:
  explicit SignatureReader(llvm::ArrayRef<uint8_t> Bytes);
  uint32_t size() const { return Count; }
  bool valid() const { return Failure.Error == SignatureReadError::None; }
  bool read(SignatureElementView &Element);
  bool finish();
  const SignatureReadFailure &failure() const { return Failure; }

private:
  bool field(const char *Name, uint32_t &Value);
  bool boolean(const char *Name, bool &Value);
  bool optional(const char *Flag, const char *Name,
                std::optional<uint32_t> &Value);
  template <typename Enum>
  bool enumeration(const char *Name, Enum &Value, uint32_t Limit);
  llvm::ArrayRef<uint8_t> Remaining;
  uint32_t Count = 0, Index = 0;
  SignatureReadFailure Failure;
};

/// Scratch belongs to the caller. Failure clears Elements; semantic names
/// borrow Bytes. Decoding and validation with null ErrOS allocate nothing.
bool readSignatureView(llvm::ArrayRef<uint8_t> Bytes,
                       llvm::MutableArrayRef<SignatureElementView> Scratch,
                       llvm::ArrayRef<SignatureElementView> &Elements,
                       SignatureReadFailure *Failure = nullptr);
/// Structural checks for decoded Elements. ElementIDs is sorting scratch;
/// a supplied diagnostic stream remains the caller's responsibility.
bool verifySignatureView(llvm::ArrayRef<SignatureElementView> Elements,
                         llvm::MutableArrayRef<uint32_t> ElementIDs,
                         llvm::raw_ostream *ErrOS = nullptr);

} // namespace feme

#endif
