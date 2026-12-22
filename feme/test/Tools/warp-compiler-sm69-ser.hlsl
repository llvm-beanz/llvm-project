// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Executes the SM 6.9 shader execution reordering ops (HitObject, DXIL ops
// 262-289) and the SM 6.10 HitObject cluster ID and triangle position ops
// (317, 321) through the harness's ray tracing pipeline; see "W8 Shader Model
// 6.9/6.10" in feme/docs/WARPRoadmap.md. Each of the 16 rays runs one case,
// selected by its flattened dispatch index, and writes a uint4 with analytic
// values. The scene is the triangle (0,0,0) (1,0,0) (0,1,0) as instance 0
// (identity, InstanceID 6, mask 0xff) and as instance 1 (x scaled by 2 and
// moved 10 along x, InstanceID 9, mask 0x02, hit group contribution 1). The
// rays at object (0.25, 0.25, -1) along +z hit it at T = 1 with barycentrics
// (0.25, 0.25), on its back face (HitKind 0xff). Hit records 0 and 1 hold the
// local dwords 0x100 + I and 0x200 + I, miss records 0 and 1 0x300 + I and
// 0x400 + I.

// REQUIRES: feme-warp-compiler, dxc-sm610
// RUN: %dxc_sm610 -T lib_6_10 -Fo %t.lib.dxil %s
// RUN: feme-warp-compiler-test %t.lib.dxil --dxil-raytracing | FileCheck %s

// Case 0: a traced hit is a hit at T = 1. Case 1: its instance ID, instance,
// geometry and primitive indices. Case 2: HitKind, shader table index, the
// barycentric attributes. Case 3: the world origin and TMin.
// CHECK: row 0: 1,0,0,3f800000 6,0,0,0 ff,0,3e800000,3e800000 3e800000,3e800000,bf800000,0
// Case 4: object direction and the traced flags (FORCE_OPAQUE). Case 5:
// ObjectToWorld[0][0] and [0][3], WorldToObject[0][0] and [0][3] of
// instance 1. Case 6: its instance index, ID, shader table index (1) and
// local dword 1 of hit record 1. Case 7: its object origin and the
// WorldToObject4x3 [3][0] element.
// CHECK: row 1: 0,0,3f800000,1 40000000,41200000,3f000000,c0a00000 1,9,1,201 3e800000,3e800000,bf800000,c0a00000
// Case 8: MakeMiss with miss index 1 and TMax 7: a miss, shader table index
// 1, TCurrent 7, local dword 0 of miss record 1. Case 9: invoking it runs the
// miss shader with that TCurrent, the flags and origin. Case 10: a NOP that
// ignores SetShaderTableIndex, and whose Invoke leaves the payload. Case 11:
// invoking a traced hit runs the closest-hit shader.
// CHECK: row 2: 1,1,40e00000,400 dead,40e00000,10,40400000 1,0,0,77 ff,6,3f800000,3e800000
// Case 12: SetShaderTableIndex(1) on an instance 0 hit selects hit record 1,
// and Invoke still runs that record's hit group. Case 13: FromRayQuery of a
// committed instance 1 hit has no shader table index. Case 14: FromRayQuery
// without a committed hit is a NOP; with one and SetShaderTableIndex(1) it
// reads hit record 1. Case 15: TriangleObjectPosition, ClusterID,
// GetAttributes' second barycentric and a hit after the MaybeReorderThread
// forms.
// CHECK: row 3: 1,200,207,6 1,9,0,0 1,1,1,201 88,ffffffff,3e800000,1
// CHECK: ray dispatch passed

RaytracingAccelerationStructure Scene : register(t0);
RWStructuredBuffer<uint4> Output : register(u0);

struct [raypayload] Payload {
  uint4 Value : read(caller) : write(caller, closesthit, miss);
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

RayDesc MakeRay(float X) {
  RayDesc Ray;
  Ray.Origin = float3(X, 0.25, -1);
  Ray.Direction = float3(0, 0, 1);
  Ray.TMin = 0;
  Ray.TMax = 100;
  return Ray;
}

dx::HitObject Trace(uint Flags, uint Mask, float X, inout Payload P) {
  return dx::HitObject::TraceRay(Scene, Flags, Mask, 0, 1, 0, MakeRay(X), P);
}

[shader("raygeneration")] void RayGen() {
  uint2 Index = DispatchRaysIndex().xy;
  uint Case = Index.y * DispatchRaysDimensions().x + Index.x;
  Payload P;
  P.Value = 0;
  uint4 R = 0;
  // Instance 0 at x = 0.25; instance 1 at world x = 10.5, object x = 0.25.
  dx::HitObject H0 = Trace(RAY_FLAG_FORCE_OPAQUE, 0xff, 0.25, P);
  dx::HitObject H1 = Trace(RAY_FLAG_NONE, 0x02, 10.5, P);
  BuiltInTriangleIntersectionAttributes A;
  switch (Case) {
  case 0:
    R = uint4(H0.IsHit(), H0.IsMiss(), H0.IsNop(), asuint(H0.GetRayTCurrent()));
    break;
  case 1:
    R = uint4(H0.GetInstanceID(), H0.GetInstanceIndex(), H0.GetGeometryIndex(),
              H0.GetPrimitiveIndex());
    break;
  case 2:
    H0.GetAttributes(A);
    R = uint4(H0.GetHitKind(), H0.GetShaderTableIndex(),
              asuint(A.barycentrics));
    break;
  case 3:
    R = uint4(asuint(H0.GetWorldRayOrigin()), asuint(H0.GetRayTMin()));
    break;
  case 4:
    R = uint4(asuint(H0.GetObjectRayDirection()), H0.GetRayFlags());
    break;
  case 5:
    R = uint4(asuint(H1.GetObjectToWorld3x4()[0][0]),
              asuint(H1.GetObjectToWorld3x4()[0][3]),
              asuint(H1.GetWorldToObject3x4()[0][0]),
              asuint(H1.GetWorldToObject3x4()[0][3]));
    break;
  case 6:
    R = uint4(H1.GetInstanceIndex(), H1.GetInstanceID(),
              H1.GetShaderTableIndex(), H1.LoadLocalRootTableConstant(4));
    break;
  case 7:
    R = uint4(asuint(H1.GetObjectRayOrigin()),
              asuint(H1.GetWorldToObject4x3()[3][0]));
    break;
  case 8: {
    RayDesc Ray = MakeRay(3);
    Ray.TMax = 7;
    dx::HitObject M = dx::HitObject::MakeMiss(RAY_FLAG_NONE, 1, Ray);
    R = uint4(M.IsMiss(), M.GetShaderTableIndex(), asuint(M.GetRayTCurrent()),
              M.LoadLocalRootTableConstant(0));
    break;
  }
  case 9: {
    RayDesc Ray = MakeRay(3);
    Ray.TMax = 7;
    dx::HitObject M = dx::HitObject::MakeMiss(
        RAY_FLAG_CULL_BACK_FACING_TRIANGLES, 1, Ray);
    dx::HitObject::Invoke(M, P);
    R = P.Value;
    break;
  }
  case 10: {
    dx::HitObject N = dx::HitObject::MakeNop();
    N.SetShaderTableIndex(5);
    P.Value = 0x77;
    dx::HitObject::Invoke(N, P);
    R = uint4(N.IsNop(), N.IsHit(), N.IsMiss(), P.Value.x + N.GetShaderTableIndex());
    break;
  }
  case 11:
    dx::HitObject::Invoke(H0, P);
    R = P.Value;
    break;
  case 12:
    H0.SetShaderTableIndex(1);
    dx::HitObject::Invoke(H0, P);
    R = uint4(H0.GetShaderTableIndex(), H0.LoadLocalRootTableConstant(0),
              H0.LoadLocalRootTableConstant(28), P.Value.y);
    break;
  case 13: {
    RayQuery<RAY_FLAG_FORCE_OPAQUE> Q;
    Q.TraceRayInline(Scene, RAY_FLAG_NONE, 0x02, MakeRay(10.5));
    Q.Proceed();
    dx::HitObject Q1 = dx::HitObject::FromRayQuery(Q);
    R = uint4(Q1.IsHit(), Q1.GetInstanceID(), Q1.GetShaderTableIndex(),
              Q1.LoadLocalRootTableConstant(0));
    break;
  }
  case 14: {
    RayQuery<RAY_FLAG_FORCE_OPAQUE> Q;
    Q.TraceRayInline(Scene, RAY_FLAG_NONE, 0xff, MakeRay(3));
    Q.Proceed();
    dx::HitObject Missed = dx::HitObject::FromRayQuery(Q);
    Q.TraceRayInline(Scene, RAY_FLAG_NONE, 0xff, MakeRay(0.25));
    Q.Proceed();
    dx::HitObject Hit = dx::HitObject::FromRayQuery(Q);
    Hit.SetShaderTableIndex(1);
    R = uint4(Missed.IsNop(), Hit.IsHit(), Hit.GetShaderTableIndex(),
              Hit.LoadLocalRootTableConstant(4));
    break;
  }
  case 15:
    dx::MaybeReorderThread(H1);
    dx::MaybeReorderThread(H1, Case, 4);
    dx::MaybeReorderThread(Case, 4);
    H1.GetAttributes(A);
    R = uint4(Fold(H1.TriangleObjectPositions()), H1.GetClusterID(),
              asuint(A.barycentrics.y), H1.IsHit());
    break;
  }
  Output[Case] = R;
}

[shader("miss")] void Miss(inout Payload P) {
  P.Value = uint4(0xdead, asuint(RayTCurrent()), RayFlags(),
                  asuint(WorldRayOrigin().x));
}

[shader("closesthit")] void
ClosestHit(inout Payload P, in BuiltInTriangleIntersectionAttributes A) {
  P.Value = uint4(HitKind(), InstanceID(), asuint(RayTCurrent()),
                  asuint(A.barycentrics.x));
}

[shader("anyhit")] void
AnyHit(inout Payload P, in BuiltInTriangleIntersectionAttributes A) {}

[shader("callable")] void Callable(inout CallData C) { C.Value += 0x60; }
