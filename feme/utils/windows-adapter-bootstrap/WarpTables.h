//===- WarpTables.h - W0 diagnostic device tables -----------------*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_UTILS_WINDOWS_ADAPTER_BOOTSTRAP_WARPTABLES_H
#define FEME_UTILS_WINDOWS_ADAPTER_BOOTSTRAP_WARPTABLES_H

#include "WarpDeviceState.h"

struct FeMeWarpMemoryCallbacks;

namespace feme {
namespace probe {

/// Fill an exact DDI 0110 diagnostic table (core 0109, command list 0108,
/// extended features 0096). Buffer DDIs are implemented;
/// unavailable operations report errors instead of exposing null callable
/// entries. This prototype is not a graphics-capable adapter or an execution
/// implementation.
HRESULT fillWarpPrototypeTable(D3D12DDI_TABLE_TYPE Type, void *Table,
                               SIZE_T Size, UINT TableIndex);

/// The dev gate exposing D3D12 work graphs tier 1.0 (W6 E6, WG-D4):
/// FEME_WARP_EXPERIMENTAL_WORK_GRAPHS=1 in the process environment.
inline bool warpExperimentalWorkGraphs() {
  static const bool Enabled = [] {
    wchar_t Value[4] = {};
    DWORD Length = GetEnvironmentVariableW(
        L"FEME_WARP_EXPERIMENTAL_WORK_GRAPHS", Value, 4);
    return Length == 1 && Value[0] == L'1';
  }();
  return Enabled;
}

#ifdef FEME_BOOTSTRAP_WARP_COMPILER
/// Lease compiler-owned storage against the same process-wide UMD ledger.
const FeMeWarpMemoryCallbacks &getWarpCompilerMemoryCallbacks();
#endif

} // namespace probe
} // namespace feme

#endif
