// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Inline ray query fixtures for the W5 rt-query-* probe modes
// (WarpRaytracingASProbe.cpp). One thread traces one ray down +z from
// (X, Y, -1) and records every RayQuery getter; the probe checks the record
// against the analytic scene.

RaytracingAccelerationStructure RootScene : register(t0);
RaytracingAccelerationStructure TableScene : register(t1);
RWStructuredBuffer<uint> Out : register(u0);

cbuffer Ray : register(b0) {
  float X;
  float Y;
  uint Mask;
  uint Flags;
  uint Mode;
  float TMin;
  float TMax;
  uint Base;
};

static const uint ModeTable = 1;
static const uint ModeAbort = 2;
static const uint ModeSkipCommit = 4;

void put(uint I, uint V) { Out[Base + I] = V; }
void putf(uint I, float V) { Out[Base + I] = asuint(V); }
void put3(uint I, float3 V) {
  putf(I, V.x);
  putf(I + 1, V.y);
  putf(I + 2, V.z);
}
void put34(uint I, float3x4 M) {
  [unroll] for (uint R = 0; R < 3; ++R)[unroll] for (uint C = 0; C < 4; ++C)
      putf(I + R * 4 + C, M[R][C]);
}
void put43(uint I, float4x3 M) {
  [unroll] for (uint R = 0; R < 3; ++R)[unroll] for (uint C = 0; C < 4; ++C)
      putf(I + R * 4 + C, M[C][R]);
}

// The record layout is the probe's QueryRecord.
#define TRACE_BODY(Q)                                                          \
  RayDesc D;                                                                   \
  D.Origin = float3(X, Y, -1);                                                 \
  D.Direction = float3(0, 0, 1);                                               \
  D.TMin = TMin;                                                               \
  D.TMax = TMax;                                                               \
  if (Mode & ModeTable)                                                        \
    Q.TraceRayInline(TableScene, Flags, Mask, D);                              \
  else                                                                         \
    Q.TraceRayInline(RootScene, Flags, Mask, D);                               \
  uint Candidates = 0;                                                         \
  while (Q.Proceed()) {                                                        \
    if (Candidates++ == 0) {                                                   \
      put(11, Q.CandidateType());                                              \
      put(13, Q.CandidateInstanceID());                                        \
      put(14, Q.CandidatePrimitiveIndex());                                    \
      put(15, Q.CandidateGeometryIndex());                                     \
      put(16, Q.CandidateInstanceIndex());                                     \
      put(19, Q.CandidateInstanceContributionToHitGroupIndex());               \
      put3(50, Q.CandidateObjectRayOrigin());                                  \
      put3(53, Q.CandidateObjectRayDirection());                               \
      put34(56, Q.CandidateObjectToWorld3x4());                                \
      put43(68, Q.CandidateWorldToObject4x3());                                \
      if (Q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE) {                \
        putf(12, Q.CandidateTriangleRayT());                                   \
        put(17, Q.CandidateTriangleFrontFace() ? 1 : 0);                       \
        putf(88, Q.CandidateTriangleBarycentrics().x);                         \
        putf(89, Q.CandidateTriangleBarycentrics().y);                         \
      } else {                                                                 \
        put(18, Q.CandidateProceduralPrimitiveNonOpaque() ? 1 : 0);            \
      }                                                                        \
    }                                                                          \
    if (Mode & ModeAbort) {                                                    \
      Q.Abort();                                                               \
      continue;                                                                \
    }                                                                          \
    if (Mode & ModeSkipCommit)                                                 \
      continue;                                                                \
    if (Q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)                    \
      Q.CommitNonOpaqueTriangleHit();                                          \
    else                                                                       \
      Q.CommitProceduralPrimitiveHit(-Q.CandidateObjectRayOrigin().z /         \
                                     Q.CandidateObjectRayDirection().z);       \
  }                                                                            \
  put(0, Q.CommittedStatus());                                                 \
  put(10, Candidates);                                                         \
  put(80, Q.RayFlags());                                                       \
  put3(81, Q.WorldRayOrigin());                                                \
  put3(84, Q.WorldRayDirection());                                             \
  putf(87, Q.RayTMin());                                                       \
  if (Q.CommittedStatus() != COMMITTED_NOTHING) {                              \
    putf(1, Q.CommittedRayT());                                                \
    put(2, Q.CommittedInstanceID());                                           \
    put(3, Q.CommittedInstanceIndex());                                        \
    put(4, Q.CommittedPrimitiveIndex());                                       \
    put(5, Q.CommittedGeometryIndex());                                        \
    put(9, Q.CommittedInstanceContributionToHitGroupIndex());                  \
    put3(20, Q.CommittedObjectRayOrigin());                                    \
    put3(23, Q.CommittedObjectRayDirection());                                 \
    put34(26, Q.CommittedObjectToWorld3x4());                                  \
    put43(38, Q.CommittedWorldToObject4x3());                                  \
  }                                                                            \
  if (Q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {                         \
    putf(6, Q.CommittedTriangleBarycentrics().x);                              \
    putf(7, Q.CommittedTriangleBarycentrics().y);                              \
    put(8, Q.CommittedTriangleFrontFace() ? 1 : 0);                            \
  }

[numthreads(1, 1, 1)] void TraceCS() {
  RayQuery<RAY_FLAG_NONE> Q;
  TRACE_BODY(Q)
}

// Template flags combine with the dynamic flags.
[numthreads(1, 1, 1)] void TraceCullCS() {
  RayQuery<RAY_FLAG_CULL_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> Q;
  TRACE_BODY(Q)
}

// Row F7: the same trace from graphics stages. The probe draws one point
// (TraceVS), rasterizes one pixel (FullVS + TracePS), or dispatches one mesh
// group (TraceMS, or TraceAS feeding EmptyMS).
float4 TraceVS() : SV_Position {
  RayQuery<RAY_FLAG_NONE> Q;
  TRACE_BODY(Q)
  return float4(0, 0, 0, 1);
}

float4 FullVS(uint Id : SV_VertexID) : SV_Position {
  float2 UV = float2((Id << 1) & 2, Id & 2);
  return float4(UV * float2(2, -2) + float2(-1, 1), 0, 1);
}

void TracePS() {
  RayQuery<RAY_FLAG_NONE> Q;
  TRACE_BODY(Q)
}

struct MeshVertex {
  float4 Position : SV_Position;
};

[numthreads(1, 1, 1)] [outputtopology("triangle")] void
TraceMS(out vertices MeshVertex Verts[3], out indices uint3 Tris[1]) {
  SetMeshOutputCounts(1, 0);
  Verts[0].Position = float4(0, 0, 0, 1);
  RayQuery<RAY_FLAG_NONE> Q;
  TRACE_BODY(Q)
}

struct MeshPayload {
  uint Unused;
};

groupshared MeshPayload Shared;

[numthreads(1, 1, 1)] void TraceAS() {
  RayQuery<RAY_FLAG_NONE> Q;
  TRACE_BODY(Q)
  Shared.Unused = 0;
  DispatchMesh(1, 1, 1, Shared);
}

[numthreads(1, 1, 1)] [outputtopology("triangle")] void
EmptyMS(in payload MeshPayload P, out vertices MeshVertex Verts[3],
        out indices uint3 Tris[1]) {
  SetMeshOutputCounts(1, 0);
  Verts[0].Position = float4(0, 0, 0, 1);
}