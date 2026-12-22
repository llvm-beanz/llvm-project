// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Row F7: inline ray queries raise the same way in graphics stages as in
// compute (dxil-raise-ray-query.hlsl covers every op there). Signature
// and mesh output ops are left to their own passes.

// clang-format off
// REQUIRES: system-dxc-dxil
// RUN: %dxil_dxc -T vs_6_5 -E VSMain -Fo %t.vs.dxil %s
// RUN: feme-translate --import-dxil %t.vs.dxil | feme-opt --llvm -passes=feme-dxil-raise-ops,verify -S | FileCheck %s
// RUN: %dxil_dxc -T ps_6_5 -E PSMain -Fo %t.ps.dxil %s
// RUN: feme-translate --import-dxil %t.ps.dxil | feme-opt --llvm -passes=feme-dxil-raise-ops,verify -S | FileCheck %s
// RUN: %dxil_dxc -T ms_6_5 -E MSMain -Fo %t.ms.dxil %s
// RUN: feme-translate --import-dxil %t.ms.dxil | feme-opt --llvm -passes=feme-dxil-raise-ops,verify -S | FileCheck %s
// RUN: %dxil_dxc -T as_6_5 -E ASMain -Fo %t.as.dxil %s
// RUN: feme-translate --import-dxil %t.as.dxil | feme-opt --llvm -passes=feme-dxil-raise-ops,verify -S | FileCheck %s

// CHECK-NOT: @dx.op.{{allocateRayQuery|rayQuery_}}
// CHECK: %[[AS:.*]] = call target("dx.RawBuffer", %feme.dx.RTAccelerationStructure, 0, 0) @llvm.dx.resource.handlefrombinding
// SM 6.5 queries carry FemeRayQueryFlagPreSM69 (0x4000).
// CHECK: %[[Q:.*]] = call i32 @feme.ray.query.allocate(i32 16384)
// CHECK: %[[LOAD:.*]] = call { i64, i1 } @llvm.dx.resource.load.rawbuffer.i64.{{.*}}(target("dx.RawBuffer", %feme.dx.RTAccelerationStructure, 0, 0) %[[AS]], i32 0, i32 0)
// CHECK: %[[ADDR:.*]] = extractvalue { i64, i1 } %[[LOAD]], 0
// CHECK: call void @feme.ray.query.trace_inline(i32 %[[Q]], i64 %[[ADDR]], i32 0, i32 255,
// CHECK: call i1 @feme.ray.query.proceed(i32 %[[Q]])
// CHECK: call i32 @feme.ray.query.get.i32(i32 %[[Q]],
// CHECK-NOT: @dx.op.{{allocateRayQuery|rayQuery_}}
// clang-format on

RaytracingAccelerationStructure Scene : register(t0);
RWStructuredBuffer<uint> Out : register(u0);

uint trace(float X) {
  RayQuery<RAY_FLAG_NONE> Q;
  RayDesc D;
  D.Origin = float3(X, 0, -1);
  D.Direction = float3(0, 0, 1);
  D.TMin = 0;
  D.TMax = 100;
  Q.TraceRayInline(Scene, 0, 0xFF, D);
  Q.Proceed();
  return Q.CommittedStatus();
}

float4 VSMain(float X : X) : SV_Position {
  Out[0] = trace(X);
  return float4(X, 0, 0, 1);
}

float4 PSMain(float4 Pos : SV_Position) : SV_Target {
  return float4(trace(Pos.x), 0, 0, 1);
}

struct MeshVertex {
  float4 Position : SV_Position;
};

[numthreads(1, 1, 1)] [outputtopology("triangle")] void
MSMain(uint I : SV_GroupIndex, out vertices MeshVertex Verts[3],
       out indices uint3 Tris[1]) {
  SetMeshOutputCounts(1, 0);
  Verts[0].Position = float4(trace(I), 0, 0, 1);
}

struct Payload {
  uint Status;
};

groupshared Payload Shared;

[numthreads(1, 1, 1)] void ASMain(uint I : SV_GroupIndex) {
  Shared.Status = trace(I);
  DispatchMesh(1, 1, 1, Shared);
}