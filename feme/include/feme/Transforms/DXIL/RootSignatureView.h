//===- RootSignatureView.h - Borrowed serialized root layouts ----*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TRANSFORMS_DXIL_ROOTSIGNATUREVIEW_H
#define FEME_TRANSFORMS_DXIL_ROOTSIGNATUREVIEW_H

#include "feme/Transforms/DXIL/RootBindingView.h"
#include "llvm/ADT/ArrayRef.h"

namespace feme::dxil {

/// Failure messages have static storage; decoding allocates no diagnostics.
struct [[nodiscard]] RootSignatureViewFailure {
  const char *Message = nullptr;
  explicit operator bool() const { return Message != nullptr; }
};

struct RootParameterView {
  llvm::dxbc::RootParameterType Kind;
  llvm::dxbc::ShaderVisibility Visibility;
  uint32_t ConstantCount;
  uint32_t BindingCount;
};

/// Borrows a validated raw RTS0 payload, not a DXBC container. Bytes must stay
/// alive and unchanged through every query and derived binding-plan view.
/// Decoding, structural validation and queries allocate no storage.
class RootSignatureView {
  llvm::ArrayRef<uint8_t> Bytes;
  uint32_t DWORDCost = 0;

  uint32_t word(size_t Offset) const;
  uint32_t parameterOffset(size_t Index) const;
  bool inBounds(uint32_t Offset, uint64_t Size) const;
  RootBinding readBinding(size_t Parameter, size_t Binding,
                          uint64_t &NextOffset) const;

public:
  /// Failure clears Output. Uses the same 1.0/1.1 rules as RootBindingPlan.
  static RootSignatureViewFailure parse(llvm::ArrayRef<uint8_t> Bytes,
                                        RootSignatureView &Output);

  uint32_t getVersion() const { return word(0); }
  uint32_t getParameterCount() const { return word(4); }
  uint32_t getStaticSamplerCount() const { return word(12); }
  uint32_t getFlags() const { return word(20); }
  uint32_t getDWORDCost() const { return DWORDCost; }
  bool empty() const { return Bytes.empty(); }

  /// Query indices must be in range on a successfully decoded view.
  RootParameterView getParameter(size_t Index) const;
  RootBinding getBinding(size_t Parameter, size_t Binding) const;
  llvm::dxbc::RTS0::v1::StaticSampler getStaticSampler(size_t Index) const;
  RootBindingPlanView getView() const;
};

} // namespace feme::dxil

#endif
