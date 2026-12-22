// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// D3D12's RAYQUERY_ALLOW_OPACITY_MICROMAPS_ON_PRE_SM69_SHADERS pipeline flag
// ("W8 Shader Model 6.9/6.10" in feme/docs/WARPRoadmap.md). Thread I queries
// the centroid of micro-triangle I of a level 1 4-state OMM (transparent,
// opaque, unknown-transparent, unknown-opaque) over a non-opaque triangle and
// writes committed + 0x10 * candidates, committing every candidate. Like
// stock WARP, only a query a shader below SM 6.9 allocated takes the opt-in
// from the pipeline: SM 6.9 must declare it with
// RAYQUERY_FLAG_ALLOW_OPACITY_MICROMAPS.

// REQUIRES: feme-warp-compiler, dxc-sm610
// RUN: %dxc_sm610 -T cs_6_5 -Fo %t.65.dxil %s
// RUN: %dxc_sm610 -T cs_6_9 -Fo %t.69.dxil %s
// RUN: feme-warp-compiler-test %t.65.dxil --dxil-ray-query-pre-sm69 %t.69.dxil | FileCheck %s

// CHECK:      sm6.5 plain: 11 11 11 11
// CHECK-NEXT: sm6.5 allow: 0 1 11 11
// CHECK-NEXT: sm6.9 plain: 11 11 11 11
// CHECK-NEXT: sm6.9 allow: 11 11 11 11
// CHECK-NEXT: pre-SM 6.9 ray query passed

RaytracingAccelerationStructure Scene : register(t0);
RWStructuredBuffer<uint> Output : register(u0);

static const float2 Points[4] = {float2(1.0 / 6, 1.0 / 6),
                                 float2(1.0 / 3, 1.0 / 3),
                                 float2(2.0 / 3, 1.0 / 6),
                                 float2(1.0 / 6, 2.0 / 3)};

[numthreads(4, 1, 1)] void main(uint I : SV_GroupIndex) {
  RayDesc Ray;
  Ray.Origin = float3(Points[I], -1);
  Ray.Direction = float3(0, 0, 1);
  Ray.TMin = 0;
  Ray.TMax = 100;
  RayQuery<RAY_FLAG_NONE> Query;
  Query.TraceRayInline(Scene, RAY_FLAG_NONE, 0xff, Ray);
  uint Candidates = 0;
  while (Query.Proceed()) {
    ++Candidates;
    Query.CommitNonOpaqueTriangleHit();
  }
  Output[I] = (Query.CommittedStatus() == COMMITTED_TRIANGLE_HIT) +
              0x10 * Candidates;
}
