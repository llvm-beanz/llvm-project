// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Ray tracing pipeline fixtures for the W5 rt-pipeline-* probe modes
// (WarpRaytracingASProbe.cpp). The ray generation shader traces one ray
// down +z from (X + Step * x, Y + Step * y, -1) per launch index; the hit,
// miss, any-hit, intersection and callable shaders record their system
// values into the launch index's 64-word record of Out, and the probe checks
// the records against the analytic scene. PAQ (with
// -enable-payload-qualifiers at lib_6_7) annotates the payload with access
// qualifiers, which stock and FeMe accept and ignore. Below lib_6_5 the
// GeometryIndex word holds ~0.

RaytracingAccelerationStructure Scene : register(t0);
RWStructuredBuffer<uint> Out : register(u0);

cbuffer Ray : register(b0) {
  float X;
  float Y;
  float Step;
  uint Mask;
  uint Flags;
  uint Contribution;
  uint Multiplier;
  uint MissIndex;
  float TMin;
  float TMax;
  uint Mode;
  uint Depth;
};

// Local root arguments of the Local* shaders: root constants b1 and a root
// SRV t1 that hold words the shaders copy into their records.
cbuffer LocalArgs : register(b1) { uint LocalValue; };
StructuredBuffer<uint> LocalWords : register(t1);

static const uint ModeIgnore = 1;
static const uint ModeAccept = 2;
static const uint ModeCallGen = 4;
static const uint ModeCallHit = 8;
static const uint ModeCallMiss = 16;
static const uint ModeCallCallable = 32;

// Record words.
static const uint RTag = 0;
static const uint RAnyHits = 1;
static const uint RDepth = 2;
static const uint RCallable = 3;
static const uint RT = 4;
static const uint RInstanceId = 5;
static const uint RInstanceIndex = 6;
static const uint RPrimitive = 7;
static const uint RGeometry = 8;
static const uint RHitKind = 9;
static const uint RAttr = 10;
static const uint RRayFlags = 12;
static const uint RWorldOrigin = 13;
static const uint RWorldDir = 16;
static const uint RObjOrigin = 19;
static const uint RObjDir = 22;
static const uint RTMin = 25;
static const uint RObjectToWorld = 26;
static const uint RWorldToObject = 38;
static const uint RIndex = 50;
static const uint RDims = 53;
static const uint RObjectToWorld43 = 56;
static const uint RWorldToObject43 = 57;
static const uint RMissT = 58;
static const uint RMissFlags = 59;
static const uint RIntersections = 60;
static const uint RAnyHitT = 61;
static const uint RLocal = 62;
static const uint RGen = 63;
static const uint RecordWords = 64;

#ifdef PAQ
struct [raypayload] Payload {
  uint Tag : read(caller) : write(caller, closesthit, miss);
  uint AnyHits : read(caller, anyhit) : write(caller, anyhit);
  uint Level : read(caller, closesthit) : write(caller, closesthit);
  uint Called : read(caller) : write(caller, closesthit, miss);
  float T : read(caller) : write(caller, closesthit, miss);
};
#else
struct Payload {
  uint Tag;
  uint AnyHits;
  uint Level;
  uint Called;
  float T;
};
#endif

struct BoxAttributes {
  float A;
  uint B;
};

struct CallParameter {
  uint Value;
};

uint recordBase() {
  uint3 I = DispatchRaysIndex();
  uint3 D = DispatchRaysDimensions();
  return ((I.z * D.y + I.y) * D.x + I.x) * RecordWords;
}

void put(uint I, uint V) { Out[recordBase() + I] = V; }
void putf(uint I, float V) { put(I, asuint(V)); }
void put3(uint I, float3 V) {
  putf(I, V.x);
  putf(I + 1, V.y);
  putf(I + 2, V.z);
}
void putu3(uint I, uint3 V) {
  put(I, V.x);
  put(I + 1, V.y);
  put(I + 2, V.z);
}
void put34(uint I, float3x4 M) {
  [unroll] for (uint R = 0; R < 3; ++R)[unroll] for (uint C = 0; C < 4; ++C)
      putf(I + R * 4 + C, M[R][C]);
}

RayDesc ray() {
  uint3 I = DispatchRaysIndex();
  RayDesc R;
  R.Origin = float3(X + Step * I.x, Y + Step * I.y, -1);
  R.Direction = float3(0, 0, 1);
  R.TMin = TMin;
  R.TMax = TMax;
  return R;
}

uint call(uint Index, uint Value) {
  CallParameter P;
  P.Value = Value;
  CallShader(Index, P);
  return P.Value;
}

// The values every hit stage sees.
void recordHit(uint Tag, inout Payload P, float2 Attr) {
  P.Tag = Tag;
  P.T = RayTCurrent();
  put(RInstanceId, InstanceID());
  put(RInstanceIndex, InstanceIndex());
  put(RPrimitive, PrimitiveIndex());
#if __SHADER_TARGET_MINOR >= 5
  put(RGeometry, GeometryIndex());
#else
  put(RGeometry, 0xFFFFFFFF);
#endif
  put(RHitKind, HitKind());
  putf(RAttr, Attr.x);
  putf(RAttr + 1, Attr.y);
  put(RRayFlags, RayFlags());
  put3(RWorldOrigin, WorldRayOrigin());
  put3(RWorldDir, WorldRayDirection());
  put3(RObjOrigin, ObjectRayOrigin());
  put3(RObjDir, ObjectRayDirection());
  putf(RTMin, RayTMin());
  put34(RObjectToWorld, ObjectToWorld3x4());
  put34(RWorldToObject, WorldToObject3x4());
  putf(RObjectToWorld43, ObjectToWorld4x3()[3][0]);
  putf(RWorldToObject43, WorldToObject4x3()[3][0]);
  if (Mode & ModeCallHit)
    P.Called = call(0, 20);
  if (P.Level < Depth) {
    ++P.Level;
    TraceRay(Scene, Flags, Mask, Contribution, Multiplier, MissIndex, ray(), P);
  }
}

[shader("raygeneration")] void RayGen() {
  Payload P;
  P.Tag = 0;
  P.AnyHits = 0;
  P.Level = 1;
  P.Called = 0;
  P.T = -1;
  if (Mode & ModeCallGen)
    P.Called = call(0, 10);
  TraceRay(Scene, Flags, Mask, Contribution, Multiplier, MissIndex, ray(), P);
  put(RTag, P.Tag);
  put(RAnyHits, P.AnyHits);
  put(RDepth, P.Level);
  put(RCallable, P.Called);
  putf(RT, P.T);
  putu3(RIndex, DispatchRaysIndex());
  putu3(RDims, DispatchRaysDimensions());
  put(RGen, 0xFEED);
}

[shader("closesthit")] void Hit(inout Payload P,
                                in BuiltInTriangleIntersectionAttributes A) {
  recordHit(1, P, A.barycentrics);
}

[shader("closesthit")] void Hit2(inout Payload P,
                                 in BuiltInTriangleIntersectionAttributes A) {
  recordHit(2, P, A.barycentrics);
}

[shader("closesthit")] void ProcHit(inout Payload P, in BoxAttributes A) {
  recordHit(3, P, float2(A.A, asfloat(A.B)));
}

[shader("anyhit")] void AnyCount(inout Payload P,
                                 in BuiltInTriangleIntersectionAttributes A) {
  ++P.AnyHits;
  putf(RAnyHitT, RayTCurrent());
  if ((Mode & ModeIgnore) && PrimitiveIndex() == 1 && RayTCurrent() < 2)
    IgnoreHit();
  if (Mode & ModeAccept)
    AcceptHitAndEndSearch();
}

[shader("anyhit")] void BoxAny(inout Payload P, in BoxAttributes A) {
  ++P.AnyHits;
  putf(RAnyHitT, RayTCurrent());
  if ((Mode & ModeIgnore) && A.B == 1)
    IgnoreHit();
  if (Mode & ModeAccept)
    AcceptHitAndEndSearch();
}

// Box I spans [2 + 2I, 3 + 2I] x [0, 1] x [0, 1]: report the exit at T = 2
// with kind 9 and then the entry at T = 1 with kind 7.
[shader("intersection")] void Box() {
  uint Count;
  InterlockedAdd(Out[recordBase() + RIntersections], 1, Count);
  BoxAttributes A;
  A.A = 0.5f + PrimitiveIndex();
  A.B = 2;
  ReportHit(2, 9, A);
  A.B = 1;
  ReportHit(1, 7, A);
}

[shader("miss")] void Miss(inout Payload P) {
  P.Tag = 100;
  P.T = RayTCurrent();
  putf(RMissT, RayTCurrent());
  put(RMissFlags, RayFlags());
  put3(RWorldOrigin, WorldRayOrigin());
  put3(RWorldDir, WorldRayDirection());
  putf(RTMin, RayTMin());
  if (Mode & ModeCallMiss)
    P.Called = call(1, 30);
}

[shader("miss")] void Miss2(inout Payload P) {
  P.Tag = 101;
  P.T = RayTCurrent();
}

[shader("callable")] void Callable(inout CallParameter P) {
  P.Value = P.Value * 2 + 1;
  if (Mode & ModeCallCallable)
    P.Value = call(1, P.Value);
}

[shader("callable")] void Callable2(inout CallParameter P) { P.Value += 100; }

// Local root arguments: LocalValue and LocalWords[1] from the shader record.
[shader("raygeneration")] void LocalGen() {
  RayGen();
  put(RLocal, LocalValue + LocalWords[1]);
}

[shader("closesthit")] void LocalHit(inout Payload P,
                                     in BuiltInTriangleIntersectionAttributes A) {
  P.Tag = 200 + LocalValue + LocalWords[1];
}

[shader("miss")] void LocalMiss(inout Payload P) {
  P.Tag = 300 + LocalValue + LocalWords[1];
}

#ifdef EXT_CALL
// Defined by the EXT_HELPER library; the pipeline links the two (C7).
uint ExtTag(uint Tag);

[shader("closesthit")] void ExtHit(inout Payload P,
                                  in BuiltInTriangleIntersectionAttributes A) {
  recordHit(ExtTag(1), P, A.barycentrics);
}
#endif

#ifdef EXT_HELPER
export uint ExtTag(uint Tag) { return Tag + 40; }
#endif
