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
/// Override FEME_WARP_SHADER_CACHE for owned fixtures.
void setWarpShaderCacheForTest(bool Enabled);
/// The number of shader compiles served from a device's shader cache.
UINT getWarpShaderCacheHitsForTest();
#endif

#ifdef FEME_WARP_DDI_0122
/// With the preview DDI headers the driver negotiates DDI 0110-0120 and 0122
/// and reports shader models 6.9 and 6.10 like the preview stock WARP; without
/// them it stays at DDI 0110 and shader model 6.8.

/// Write the supported DDI versions in ascending order and return how many
/// there are; at most Capacity are written.
UINT32 warpSupportedDDIVersions(UINT64 *Versions, UINT32 Capacity);

/// Answer the capabilities introduced after DDI 0110 and the extended shader
/// model list. Returns false when the query is not one of them.
bool warpPreviewCaps(const D3D12DDIARG_GETCAPS &Args, HRESULT &Result);

/// The OPTIONS1 work graphs tier: 1.1 (mesh nodes).
UINT warpWorkGraphsTier();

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

/// The state objects experiment extended feature (D3D12DDI_FEATURE 13) and
/// its version, which the preview headers omit. Stock's preview build lists
/// it before linear algebra and publishes its table
/// (D3D12DDI_TABLE_TYPE_0110_STATE_OBJECTS_EXPERIMENT) as two functions that
/// do nothing; FeMe does both from DDI 0110, as stock does.
constexpr UINT WarpFeatureStateObjectsExperiment = 13;
constexpr UINT32 WarpStateObjectsExperimentVersion = 1;
struct WarpStateObjectsExperimentFuncs {
  void(APIENTRY *pfnStateObjectFunction)(D3D12DDI_HSTATEOBJECT_0054, LPCWSTR,
                                         UINT, UINT);
  void(APIENTRY *pfnCommandListFunction)(D3D12DDI_HCOMMANDLIST, UINT, UINT);
};
#endif

/// The work graphs tier 1.1 DDI's PROGRAM node, which the preview headers
/// omit: D3D12DDI_NODE_TYPE_PROGRAM_0110 nodes hold a
/// D3D12DDI_PROGRAM_NODE_0110, which shares D3D12DDI_SHADER_NODE_0108's
/// layout (a name, a properties type and a properties pointer). Its name is
/// a generic program's and its only properties type,
/// D3D12DDI_PROGRAM_NODE_PROPERTIES_TYPE_MESH_LAUNCH_0110, points at a
/// D3D12DDI_MESH_LAUNCH_NODE_PROPERTIES_0110, laid out as below.
constexpr UINT WarpNodeTypeProgram = 1;
constexpr UINT WarpProgramNodeMeshLaunch = 3;
/// D3D12DDI_WORK_GRAPHS_TIER_1_1, which the headers omit too.
constexpr UINT WarpWorkGraphsTier1_1 = 11;

struct WarpMeshLaunchNodeProperties {
  D3D12DDI_NODE_ID_0108 FinalName;
  BOOL ProgramEntry;
  D3D12DDI_NODE_IO_KIND_0108 InputNodeIOKind;
  UINT InputNodeIOFlags;
  UINT InputRecordSizeInBytes;
  UINT GroupSharedUsageInBytes;
  const UINT *LocalRootArgumentsTableIndex;
  const D3D12DDI_NODE_0108 *ShareInputOfNode;
  const UINT *DispatchGrid;
  const UINT *MaxDispatchGrid;
  const D3D12DDI_RECORD_DISPATCH_GRID_0108 *RecordDispatchGrid;
  const D3D12DDI_NODE_LIST_ENTRY_0108 *InputNodes;
  const D3D12DDI_NODE_LIST_ENTRY_0108 *NodesSharingInputWithThisNode;
  const void *MaxInputRecordsPerGraphEntryRecord;
};

} // namespace probe
} // namespace feme

#endif
