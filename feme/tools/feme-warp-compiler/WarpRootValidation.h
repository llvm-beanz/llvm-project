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

bool isValidNormalizedRootInput(const FeMeWarpRootSignatureView *Root);

/// Borrows unchanged normalized root records and original shader requirements.
/// Readers and validation must not allocate or retain any input storage.
std::int32_t validateNormalizedComputeRoot(
    const FeMeWarpRootSignatureView *Root, size_t RequirementCount,
    llvm::function_ref<dxil::ShaderRootBinding(size_t)> GetRequirement);

} // namespace feme::warp

#endif
