// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Executes opacity micromap traversal (DXR 1.2, "W8 Shader Model 6.9/6.10"
// in feme/docs/WARPRoadmap.md) through the harness's ray tracing pipeline.
// The triangle (0,0,0) (1,0,0) (0,1,0) links a level 1 4-state OMM whose
// micro-triangles 0-3 are transparent, opaque, unknown-transparent and
// unknown-opaque. Ray I % 4 targets micro-triangle I % 4 at its centroid, so
// its barycentrics are (1/6,1/6), (1/3,1/3), (2/3,1/6) or (1/6,2/3). Ray I / 4
// selects the configuration: 0 instance mask 1 (no instance flags), 1 the
// same with RAY_FLAG_FORCE_OMM_2_STATE, 2 mask 2
// (FORCE_OMM_2_STATE) and 3 mask 4 (DISABLE_OMMS). The geometry is not
// opaque, so an unknown state invokes the any-hit shader, a 2-state OMM
// reduces unknown-transparent to transparent and unknown-opaque to opaque,
// and a disabled OMM leaves every ray an any-hit candidate.
//
// Each ray writes two uint4s:
//  - TraceRay: 1 for a closest hit or 0xdead for a miss, then the any-hit
//    count;
//  - an inline query with RAYQUERY_FLAG_ALLOW_OPACITY_MICROMAPS, then one
//    without it, as committed + 0x10 * candidates (every candidate is
//    committed); then HitObject::TraceRay's IsHit and any-hit count.
// The grid runs with the pipeline's ALLOW_OPACITY_MICROMAPS ("allow") and
// without it ("plain"), where TraceRay ignores the OMM and every ray is an
// any-hit candidate; inline queries depend only on their own flag.

// REQUIRES: feme-warp-compiler, dxc-sm610
// RUN: %dxc_sm610 -T lib_6_9 -Fo %t.lib.dxil %s
// RUN: feme-warp-compiler-test %t.lib.dxil --dxil-raytracing-omm | FileCheck %s

// CHECK:      allow row 0: dead,0,0,0 0,11,0,0 1,0,0,0 1,11,1,0 1,1,0,0 11,11,1,1 1,1,0,0 11,11,1,1
// CHECK-NEXT: allow row 1: dead,0,0,0 0,11,0,0 1,0,0,0 1,11,1,0 dead,0,0,0 0,11,0,0 1,0,0,0 1,11,1,0
// CHECK-NEXT: allow row 2: dead,0,0,0 0,11,0,0 1,0,0,0 1,11,1,0 dead,0,0,0 0,11,0,0 1,0,0,0 1,11,1,0
// CHECK-NEXT: allow row 3: 1,1,0,0 11,11,1,1 1,1,0,0 11,11,1,1 1,1,0,0 11,11,1,1 1,1,0,0 11,11,1,1
// CHECK-NEXT: plain row 0: 1,1,0,0 0,11,1,1 1,1,0,0 1,11,1,1 1,1,0,0 11,11,1,1 1,1,0,0 11,11,1,1
// CHECK-NEXT: plain row 1: 1,1,0,0 0,11,1,1 1,1,0,0 1,11,1,1 1,1,0,0 0,11,1,1 1,1,0,0 1,11,1,1
// CHECK-NEXT: plain row 2: 1,1,0,0 0,11,1,1 1,1,0,0 1,11,1,1 1,1,0,0 0,11,1,1 1,1,0,0 1,11,1,1
// CHECK-NEXT: plain row 3: 1,1,0,0 11,11,1,1 1,1,0,0 11,11,1,1 1,1,0,0 11,11,1,1 1,1,0,0 11,11,1,1
// CHECK-NEXT: ray dispatch passed

RaytracingAccelerationStructure Scene : register(t0);
RWStructuredBuffer<uint4> Output : register(u0);

struct [raypayload] Payload {
  uint Hit : read(caller) : write(caller, closesthit, miss);
  uint AnyHits : read(caller, anyhit) : write(caller, anyhit);
};

struct CallData {
  uint Value;
};

static const float2 Points[4] = {float2(1.0 / 6, 1.0 / 6),
                                 float2(1.0 / 3, 1.0 / 3),
                                 float2(2.0 / 3, 1.0 / 6),
                                 float2(1.0 / 6, 2.0 / 3)};

template <typename Q> uint Query(Q Query, uint Flags, uint Mask, RayDesc Ray) {
  Query.TraceRayInline(Scene, Flags, Mask, Ray);
  uint Candidates = 0;
  while (Query.Proceed()) {
    ++Candidates;
    Query.CommitNonOpaqueTriangleHit();
  }
  return (Query.CommittedStatus() == COMMITTED_TRIANGLE_HIT) +
         0x10 * Candidates;
}

[shader("raygeneration")] void RayGen() {
  uint2 Index = DispatchRaysIndex().xy;
  uint Case = Index.y * DispatchRaysDimensions().x + Index.x;
  uint Config = Case / 4;
  RayDesc Ray;
  Ray.Origin = float3(Points[Case % 4], -1);
  Ray.Direction = float3(0, 0, 1);
  Ray.TMin = 0;
  Ray.TMax = 100;
  uint Flags = Config == 1 ? RAY_FLAG_FORCE_OMM_2_STATE : 0;
  uint Mask = Config < 2 ? 1 : 1u << (Config - 1);
  Payload P;
  P.Hit = 0;
  P.AnyHits = 0;
  TraceRay(Scene, Flags, Mask, 0, 1, 0, Ray, P);
  Output[Case] = uint4(P.Hit, P.AnyHits, 0, 0);
  Payload H;
  H.Hit = 0;
  H.AnyHits = 0;
  dx::HitObject Hit =
      dx::HitObject::TraceRay(Scene, Flags, Mask, 0, 1, 0, Ray, H);
  RayQuery<RAY_FLAG_NONE, RAYQUERY_FLAG_ALLOW_OPACITY_MICROMAPS> Allowed;
  RayQuery<RAY_FLAG_NONE> Plain;
  Output[16 + Case] = uint4(Query(Allowed, Flags, Mask, Ray),
                            Query(Plain, Flags, Mask, Ray), Hit.IsHit(),
                            H.AnyHits);
}

[shader("miss")] void Miss(inout Payload P) { P.Hit = 0xdead; }

[shader("closesthit")] void
ClosestHit(inout Payload P, in BuiltInTriangleIntersectionAttributes A) {
  P.Hit = 1;
}

[shader("anyhit")] void
AnyHit(inout Payload P, in BuiltInTriangleIntersectionAttributes A) {
  ++P.AnyHits;
}

[shader("callable")] void Callable(inout CallData C) { C.Value += 0x60; }