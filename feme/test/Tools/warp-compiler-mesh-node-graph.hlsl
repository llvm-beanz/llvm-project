// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// A tier 1.1 work graph with mesh nodes, linked by hand and dispatched into a
// 16x16 R32_UINT render target (see "Work graphs" in
// feme/docs/FeMeCPUDesign.md). The broadcasting compute node Entry logs into
// u0 and sends four records to the mesh node Quads, whose SV_DispatchGrid
// sizes are 1, 2, 9 (clamped to the maximum 4) and 0 (dropped). The mesh node
// Tiles takes two entry records directly and launches its fixed grid of 2.
// Each mesh group draws one axis-aligned rectangle of two triangles whose
// corners lie on pixel edges, so coverage is exact; the shared pixel shader
// maps the record's color through the t0 palette. The harness checks every
// pixel against rectangles it computes from the records, and its refusals:
// mesh launches without their mesh pipeline or with another's, with outputs,
// a compute export as a mesh node, a record too short for its grid field and
// a malformed draw descriptor. Without the draw state the graph still runs
// Entry but no pixel changes.

// REQUIRES: feme-warp-compiler, dxc-mesh-nodes
// RUN: %dxc_mesh_nodes -T lib_6_8 -Vd -Fo %t.lib.dxil %s
// RUN: feme-warp-compiler-test %t.lib.dxil --dxil-mesh-node-graph | FileCheck %s

// CHECK: export 0 stage=5 name=Entry
// CHECK: export 1 stage=7 name=Quads
// CHECK: export 2 stage=7 name=Tiles
// CHECK: export 3 stage=4 name=PS
// CHECK: memory min={{[1-9][0-9]*}} granularity=8
// CHECK: refused 7
// CHECK: no draw state: log 4 pixels 0
// CHECK: log 4 0 10 20 30
// CHECK: statistics ms=44 prims=22
// CHECK: pixels 138 mismatches 0
// CHECK: mesh node graph passed

struct QuadRecord {
  uint Grid : SV_DispatchGrid;
  uint2 Origin;
  uint Color;
};
struct TileRecord {
  uint2 Origin;
  uint Size;
  uint Color;
};
struct VOut {
  float4 Pos : SV_Position;
  nointerpolation uint Color : COLOR0;
};

RWStructuredBuffer<uint> Log : register(u0);
StructuredBuffer<uint> Palette : register(t0);

[Shader("node")]
[NodeLaunch("broadcasting")]
[NodeIsProgramEntry]
[NodeDispatchGrid(1, 1, 1)]
[NumThreads(4, 1, 1)]
void Entry(DispatchNodeInputRecord<TileRecord> In, uint Tid : SV_GroupThreadID,
           [MaxRecords(4)] [NodeID("Quads")] NodeOutput<QuadRecord> Quads) {
  uint Slot;
  InterlockedAdd(Log[0], 1, Slot);
  Log[1 + Tid] = Tid * 10;
  ThreadNodeOutputRecords<QuadRecord> R = Quads.GetThreadNodeOutputRecords(1);
  const uint Grids[4] = {1, 2, 9, 0};
  R.Get().Grid = Grids[Tid];
  R.Get().Origin = uint2(Tid == 1 ? 8 : 0, In.Get().Origin.y + (Tid >= 2) * 4);
  R.Get().Color = 1 + Tid;
  R.OutputComplete();
}

void Rect(uint Tid, uint2 Corner, uint Size, uint Color,
          out vertices VOut Verts[4], out indices uint3 Tris[2]) {
  SetMeshOutputCounts(4, 2);
  float2 P = float2(Corner + uint2(Tid & 1, Tid >> 1) * Size);
  Verts[Tid].Pos = float4(P.x / 8 - 1, 1 - P.y / 8, 0, 1);
  Verts[Tid].Color = Color;
  if (Tid < 2)
    Tris[Tid] = Tid ? uint3(1, 3, 2) : uint3(0, 1, 2);
}

[Shader("node")]
[NodeLaunch("mesh")]
[NodeMaxDispatchGrid(4, 1, 1)]
[NumThreads(4, 1, 1)]
[OutputTopology("triangle")]
void Quads(DispatchNodeInputRecord<QuadRecord> In, uint Tid : SV_GroupThreadID,
           uint3 Gid : SV_GroupID, out vertices VOut Verts[4],
           out indices uint3 Tris[2]) {
  Rect(Tid, In.Get().Origin + uint2(Gid.x * 4, 0), 4, In.Get().Color, Verts,
       Tris);
}

[Shader("node")]
[NodeLaunch("mesh")]
[NodeIsProgramEntry]
[NodeDispatchGrid(2, 1, 1)]
[NumThreads(4, 1, 1)]
[OutputTopology("triangle")]
void Tiles(DispatchNodeInputRecord<TileRecord> In, uint Tid : SV_GroupThreadID,
           uint3 Gid : SV_GroupID, out vertices VOut Verts[4],
           out indices uint3 Tris[2]) {
  Rect(Tid, In.Get().Origin + uint2(Gid.x * 4, 0), In.Get().Size,
       In.Get().Color, Verts, Tris);
}

[Shader("pixel")]
uint PS(VOut V) : SV_Target { return Palette[V.Color]; }
