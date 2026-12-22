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

// DDI versions past 0110 need the preview WDK's d3d12umddi.h
// (FEME_WARP_PREVIEW_DDI_INCLUDE_DIR); without it only 0110 is built.
#if defined(FEME_WARP_PREVIEW_DDI) && defined(FEME_BOOTSTRAP_WARP_COMPILER)
#define FEME_WARP_DDI_0122 1
#endif

namespace feme {
namespace probe {

/// Fill an exact table for the negotiated DDI version. At 0110 these are core
/// 0109, command list 0108 and extended features 0096; later versions adapt
/// the same entries to the revised core and command-list layouts. Buffer DDIs
/// are implemented; unavailable operations report errors instead of exposing
/// null callable entries.
HRESULT fillWarpPrototypeTable(D3D12DDI_TABLE_TYPE Type, void *Table,
                               SIZE_T Size, UINT TableIndex,
                               UINT64 Version = D3D12DDI_SUPPORTED_0110);

#ifdef FEME_BOOTSTRAP_WARP_COMPILER
/// Lease compiler-owned storage against the same process-wide UMD ledger.
const FeMeWarpMemoryCallbacks &getWarpCompilerMemoryCallbacks();
#endif

#ifdef FEME_WARP_DDI_0122
/// FEME_WARP_EXPERIMENTAL_SM610=1 opts in to DDI 0111-0122 and shader models
/// 6.9 and 6.10. The environment is read on every call.
bool warpExperimentalSM610();

/// Write the supported DDI versions in ascending order and return how many
/// there are; at most Capacity are written.
UINT32 warpSupportedDDIVersions(UINT64 *Versions, UINT32 Capacity);

/// Answer the capabilities introduced after DDI 0110 and the extended shader
/// model list. Returns false when the query is not one of them.
bool warpPreviewCaps(const D3D12DDIARG_GETCAPS &Args, HRESULT &Result);

/// The linear algebra extended feature version the runtime enabled, or 0.
/// It selects the layout of the matrix operation capability queries.
UINT32 warpLinearAlgebraVersion();
void setWarpLinearAlgebraVersion(UINT32 Version);

/// Run one ConvertLinearAlgebraMatrix between host buffers whose sizes bound
/// the accesses. Returns E_INVALIDARG, touching nothing, for an invalid data
/// type or layout or an access outside either buffer.
HRESULT convertWarpLinearAlgebraMatrix(
    const D3D12DDI_LINEAR_ALGEBRA_MATRIX_CONVERSION_INFO_0115 &Info,
    const void *Source, UINT64 SourceBytes, void *Destination,
    UINT64 DestinationBytes);
#endif

} // namespace probe
} // namespace feme

#endif
