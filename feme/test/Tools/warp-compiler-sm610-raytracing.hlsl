// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Executes the SM 6.10 triangle position fetch and cluster ID ops (see "W8
// Shader Model 6.9/6.10" in feme/docs/WARPRoadmap.md) through a ray tracing
// pipeline over the harness's 4x4 grid against its one triangle,
// (0,0,0) (1,0,0) (0,1,0), which covers the lower-left half of the unit
// square. Each hit's uint4 is:
//  - x: TriangleObjectPositions() (318) in the closest-hit shader, folded
//    into sum(element * 2^index) over the {p0.xyz, p1.xyz, p2.xyz} elements,
//    which is 2^3 + 2^7 = 0x88 for this triangle;
//  - y: ClusterID() (314) there, CLUSTER_ID_INVALID without clustered
//    geometry;
//  - z: the same fold of an inline query's candidate positions (319), from a
//    query allocated with AllocateRayQuery2 (258) and its opacity-micromap
//    flag, plus 0x100 when CandidateClusterID (315) is CLUSTER_ID_INVALID;
//  - w: the fold of the committed positions (320), plus 0x100 when
//    CommittedClusterID (316) is CLUSTER_ID_INVALID.
// Misses keep the miss shader's 0xdead.

// REQUIRES: feme-warp-compiler, dxc-sm610
// RUN: %dxc_sm610 -T lib_6_10 -Fo %t.lib.dxil %s
// RUN: feme-warp-compiler-test %t.lib.dxil --dxil-raytracing | FileCheck %s

// CHECK: row 0: 88,ffffffff,188,188 88,ffffffff,188,188 88,ffffffff,188,188 dead,0,0,0
// CHECK: row 1: 88,ffffffff,188,188 88,ffffffff,188,188 dead,0,0,0 dead,0,0,0
// CHECK: row 2: 88,ffffffff,188,188 dead,0,0,0 dead,0,0,0 dead,0,0,0
// CHECK: row 3: dead,0,0,0 dead,0,0,0 dead,0,0,0 dead,0,0,0
// CHECK: ray dispatch passed

RaytracingAccelerationStructure Scene : register(t0);
RWStructuredBuffer<uint4> Output : register(u0);

struct [raypayload] Payload {
  uint4 Value : read(caller) : write(closesthit, miss);
};

struct CallData {
  uint Value;
};

uint Fold(BuiltInTrianglePositions T) {
  float3 E[3] = {T.p0, T.p1, T.p2};
  float Sum = 0;
  for (uint V = 0; V != 3; ++V)
    for (uint C = 0; C != 3; ++C)
      Sum += E[V][C] * (float)(1u << (V * 3 + C));
  return (uint)Sum;
}

[shader("raygeneration")] void RayGen() {
  uint2 Index = DispatchRaysIndex().xy;
  uint2 Size = DispatchRaysDimensions().xy;
  RayDesc Ray;
  Ray.Origin = float3((Index.x + 0.5) / Size.x, (Index.y + 0.5) / Size.y, -1);
  Ray.Direction = float3(0, 0, 1);
  Ray.TMin = 0;
  Ray.TMax = 100;
  Payload P;
  P.Value = 0;
  TraceRay(Scene, RAY_FLAG_NONE, 0xff, 0, 1, 0, Ray, P);

  RayQuery<RAY_FLAG_NONE, RAYQUERY_FLAG_ALLOW_OPACITY_MICROMAPS> Q;
  Q.TraceRayInline(Scene, RAY_FLAG_NONE, 0xff, Ray);
  while (Q.Proceed()) {
    P.Value.z = Fold(Q.CandidateTriangleObjectPositions()) +
                (Q.CandidateClusterID() == ~0u ? 0x100 : 0);
    Q.CommitNonOpaqueTriangleHit();
  }
  if (Q.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
    P.Value.w = Fold(Q.CommittedTriangleObjectPositions()) +
                (Q.CommittedClusterID() == ~0u ? 0x100 : 0);
  Output[Index.y * Size.x + Index.x] = P.Value;
}

[shader("miss")] void Miss(inout Payload P) { P.Value = uint4(0xdead, 0, 0, 0); }

[shader("closesthit")] void
ClosestHit(inout Payload P, in BuiltInTriangleIntersectionAttributes A) {
  P.Value = uint4(Fold(TriangleObjectPositions()), ClusterID(), 0, 0);
}

[shader("anyhit")] void
AnyHit(inout Payload P, in BuiltInTriangleIntersectionAttributes A) {}

[shader("callable")] void Callable(inout CallData C) { C.Value += 0x60; }
