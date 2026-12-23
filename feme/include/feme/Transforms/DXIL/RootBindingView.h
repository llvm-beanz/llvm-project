//===- RootBindingView.h - Borrowed DirectX binding validation ---*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TRANSFORMS_DXIL_ROOTBINDINGVIEW_H
#define FEME_TRANSFORMS_DXIL_ROOTBINDINGVIEW_H

#include "llvm/BinaryFormat/DXContainer.h"
#include "llvm/Support/DXILABI.h"

#include <cstddef>
#include <cstdint>
#include <optional>

namespace feme::dxil {

struct RootBinding {
  llvm::dxil::ResourceClass Class;
  uint32_t Space;
  uint32_t Register;
  uint32_t Count;
  uint32_t TableOffset = 0;
  uint32_t Flags = 0;
};

struct VisibleRootBinding {
  RootBinding Binding;
  llvm::dxbc::RootParameterType Kind;
  llvm::dxbc::ShaderVisibility Visibility;
};

struct RootStaticSamplerView {
  uint32_t Space;
  uint32_t Register;
  uint32_t Filter;
  llvm::dxbc::ShaderVisibility Visibility;
};

/// Only the declaration fields relevant to root compatibility, not a
/// replacement for the complete original shader binding requirements.
struct ShaderRootBinding {
  llvm::dxil::ResourceClass Class;
  uint32_t Space;
  uint32_t Register;
  uint32_t Count;
  uint32_t RequiredRootFlags;
  bool IsRawBuffer;
  std::optional<uint32_t> SamplerMode;
};

enum class RootBindingFailureKind {
  None,
  InvalidVisibility,
  InvalidBinding,
  RegisterOverflow,
  Uncovered,
  MissingRootFlags,
  MissingSamplerMode,
  SamplerMismatch,
  RootDescriptorMismatch
};

/// Structured failure: validation itself does not allocate diagnostic storage.
struct [[nodiscard]] RootBindingFailure {
  RootBindingFailureKind Kind = RootBindingFailureKind::None;
  uint64_t Cursor = 0;
  uint32_t Filter = 0;
  uint32_t SamplerMode = 0;

  explicit operator bool() const {
    return Kind != RootBindingFailureKind::None;
  }
};

/// Borrows an already validated normalized root layout. Readers project values
/// from the owner's actual records; no duplicate binding containers are needed.
/// The owner and readers must remain alive and unchanged through validation.
struct RootBindingPlanView {
  struct Cursor {
    size_t Parameter = 0;
    size_t Binding = 0;
    uint64_t TableOffset = 0;
  };
  uint32_t Flags = 0;
  const void *Context = nullptr;
  bool (*NextBinding)(const void *, Cursor &, VisibleRootBinding &) = nullptr;
  size_t StaticSamplerCount = 0;
  RootStaticSamplerView (*GetStaticSampler)(const void *, size_t) = nullptr;

  /// Requires one visible range to cover the entire declaration. Like the
  /// runtime, a UINT32_MAX shader count needs only its base register bound,
  /// by any root parameter kind or static sampler; adjacent ranges never
  /// combine.
  RootBindingFailure
  checkBindingCoverage(llvm::dxil::ResourceClass Class, uint32_t Space,
                       uint32_t Register, uint32_t Count,
                       llvm::dxbc::ShaderVisibility Stage) const;
  RootBindingFailure
  checkShaderBinding(const ShaderRootBinding &Requirement,
                     llvm::dxbc::ShaderVisibility Stage) const;

private:
  std::optional<VisibleRootBinding>
  findBinding(llvm::dxil::ResourceClass Class, uint32_t Space,
              uint32_t Register, llvm::dxbc::ShaderVisibility Stage) const;
  std::optional<RootStaticSamplerView>
  findStaticSampler(uint32_t Space, uint32_t Register,
                    llvm::dxbc::ShaderVisibility Stage) const;
};

} // namespace feme::dxil

#endif
