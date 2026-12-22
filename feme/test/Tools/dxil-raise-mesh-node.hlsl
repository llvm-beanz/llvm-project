// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Covers DXIL library raising for work-graph mesh nodes (tier 1.1): a
// NodeLaunch("mesh") export raises as a mesh stage tagged
// feme.node.launch="mesh" with its declared output shape and no payload, and
// its input record reads become loads from the synthetic input-record buffer
// (node register space -8, register 1; see "Work graphs" in
// feme/docs/FeMeCPUDesign.md). The mesh output ops stay for the mesh stage
// lowering. Without mesh-launch raising the export keeps the compute stage
// and loses its output shape, so the attribute checks below fail.

// clang-format off
// REQUIRES: dxc-mesh-nodes
// RUN: %dxc_mesh_nodes -T lib_6_8 -Vd -Fo %t.dxil %s
// RUN: feme-translate --import-dxil %t.dxil | feme-opt --llvm -passes=feme-dxil-raise-ops,feme-dxil-raise-metadata,verify -S | FileCheck %s

// CHECK-NOT: @dx.op.getNodeRecordPtr
// CHECK-NOT: @dx.op.createNodeInputRecordHandle
// CHECK-NOT: @dx.op.annotateNodeRecordHandle
// CHECK: define void @MeshNode() #[[MESH:[0-9]+]]
// CHECK: %[[IN:.*]] = call target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefrombinding.tdx.RawBuffer_i8_1_0t(i32 -8, i32 1, i32 1, i32 0, ptr null)
// CHECK: call void @dx.op.setMeshOutputCounts(i32 168, i32 3, i32 1)
// CHECK: call { i32, i1 } @llvm.dx.resource.load.rawbuffer.i32.tdx.RawBuffer_i8_1_0t(target("dx.RawBuffer", i8, 1, 0) %[[IN]], i32 0, i32 poison)
// CHECK: call { i32, i1 } @llvm.dx.resource.load.rawbuffer.i32.tdx.RawBuffer_i8_1_0t(target("dx.RawBuffer", i8, 1, 0) %[[IN]], i32 4, i32 poison)
// CHECK: call { float, i1 } @llvm.dx.resource.load.rawbuffer.f32.tdx.RawBuffer_i8_1_0t(target("dx.RawBuffer", i8, 1, 0) %[[IN]], i32 20, i32 poison)
// CHECK: call void @dx.op.emitIndices(i32 169, i32 0, i32 0, i32 1, i32 2)
// CHECK: call void @dx.op.storePrimitiveOutput.i32(
// CHECK: define void @PS() #[[PS:[0-9]+]]
// CHECK: attributes #[[MESH]] = { "feme.dxil.payload_bytes"="0" {{.*}}"feme.mesh.max_output_primitives"="1" "feme.mesh.max_output_vertices"="3" "feme.mesh.output_topology"="triangles" "feme.node.launch"="mesh" "feme.shader.stage"="mesh" "hlsl.numthreads"="3,1,1" "hlsl.shader"="mesh" }
// CHECK: attributes #[[PS]] = { {{.*}}"feme.shader.stage"="fragment"{{.*}}"hlsl.shader"="pixel" }
// clang-format on

struct Rec {
  uint2 Origin;
  float4 Color;
};
struct VOut {
  float4 Pos : SV_Position;
  float4 Color : COLOR0;
};
struct POut {
  uint Id : PRIMID_OUT;
};

[Shader("node")]
[NodeLaunch("mesh")]
[NodeIsProgramEntry]
[NodeDispatchGrid(2, 1, 1)]
[NumThreads(3, 1, 1)]
[OutputTopology("triangle")]
void MeshNode(DispatchNodeInputRecord<Rec> In, uint Tid : SV_GroupThreadID,
              uint3 Gid : SV_GroupID, out vertices VOut Verts[3],
              out indices uint3 Tris[1], out primitives POut Prims[1]) {
  SetMeshOutputCounts(3, 1);
  float2 P = float2(In.Get().Origin) + float2(Tid == 1, Tid == 2) * 4 +
             float2(Gid.x * 8, 0);
  Verts[Tid].Pos = float4(P / 16 - 1, 0, 1);
  Verts[Tid].Color = In.Get().Color;
  if (Tid == 0) {
    Tris[0] = uint3(0, 1, 2);
    Prims[0].Id = Gid.x;
  }
}

[Shader("pixel")]
float4 PS(VOut V, uint Id : PRIMID_OUT) : SV_Target { return V.Color + Id; }
