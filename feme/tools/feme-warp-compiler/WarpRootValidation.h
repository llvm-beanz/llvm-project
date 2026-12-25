//===- WarpRootValidation.h - WARP root validation --------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TOOLS_WARPROOTVALIDATION_H
#define FEME_TOOLS_WARPROOTVALIDATION_H

#include "..\..\utils\windows-adapter-bootstrap\WarpShaderCompilerABI.h"
#include "feme/Transforms/DXIL/RootBindingView.h"
#include "llvm/ADT/STLFunctionalExtras.h"

namespace feme::warp {

/// Original declaration fields consumed by native compute binding callbacks.
struct ComputeBindingRequirement {
  dxil::ShaderRootBinding Root;
  std::uint32_t RootBufferAlignment = 0;
  std::uint32_t HeapClass = 0, BufferKind = UINT32_MAX;
  std::uint32_t ImageKind = 0, ComponentType = 0;
};

/// Borrows original declarations from compiler-owned or transported storage.
/// The owner and reader must remain alive and unchanged through each call.
struct ComputeBindingRequirementsView {
  size_t Count = 0;
  const void *Context = nullptr;
  ComputeBindingRequirement (*Get)(const void *, size_t) = nullptr;

  std::int32_t getRequirement(std::uint32_t Index,
                              FeMeWarpBindingRequirement *Requirement) const;
  std::int32_t validateRootBufferAddress(std::uint32_t Namespace,
                                         std::uint32_t Space,
                                         std::uint32_t Register,
                                         std::uint64_t Address) const;
  std::int32_t validateRoot(const FeMeWarpRootSignatureView *Root,
                            llvm::dxbc::ShaderVisibility Stage =
                                llvm::dxbc::ShaderVisibility::All) const;
};

bool isValidNormalizedRootInput(const FeMeWarpRootSignatureView *Root);

/// Borrows unchanged normalized root records and original shader requirements.
/// Readers and validation must not allocate or retain any input storage.
/// Stage All admits compute; the graphics stages honour per-parameter
/// visibility and the root flags denying that stage's root access.
std::int32_t validateNormalizedComputeRoot(
    const FeMeWarpRootSignatureView *Root, size_t RequirementCount,
    llvm::function_ref<dxil::ShaderRootBinding(size_t)> GetRequirement,
    llvm::dxbc::ShaderVisibility Stage = llvm::dxbc::ShaderVisibility::All);

} // namespace feme::warp

#endif
