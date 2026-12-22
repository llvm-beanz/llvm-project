// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Covers OpRaising's inline ray query raising (raiseRayCall): every SM 6.5
// RayQuery dxil op becomes its canonical feme.ray.query.* call (see "Ray
// tracing" in feme/docs/FeMeCPUDesign.md), the acceleration structure handle
// becomes an 8-byte raw buffer element holding the GPU address, and the
// binding plan reports it as a kind 3 buffer.

// clang-format off
// REQUIRES: system-dxc-dxil
// RUN: %dxil_dxc -T cs_6_5 -E main -Fo %t.dxil %s
// RUN: feme-translate --import-dxil %t.dxil | feme-opt --llvm -passes=feme-dxil-raise-ops,verify -S | FileCheck %s
// RUN: feme-translate --import-dxil %t.dxil | feme-opt --llvm -passes=feme-dxil-raise-ops,verify -S | FileCheck %s --check-prefix=NOCAST

// The handle bridges die with the ray operations that consumed them.
// NOCAST-NOT: casthandle
// CHECK-NOT: @dx.op.
// CHECK: %[[AS:.*]] = call target("dx.RawBuffer", %feme.dx.RTAccelerationStructure, 0, 0) @llvm.dx.resource.handlefrombinding
// The query's constant flags are RAY_FLAG_CULL_NON_OPAQUE (0x80), with the
// FemeRayQueryFlagPreSM69 bit (0x4000) a shader below SM 6.9 sets.
// CHECK: %[[Q:.*]] = call i32 @feme.ray.query.allocate(i32 16512)
// CHECK: %[[LOAD:.*]] = call { i64, i1 } @llvm.dx.resource.load.rawbuffer.i64.{{.*}}(target("dx.RawBuffer", %feme.dx.RTAccelerationStructure, 0, 0) %[[AS]], i32 0, i32 0)
// CHECK: %[[ADDR:.*]] = extractvalue { i64, i1 } %[[LOAD]], 0
// CHECK: call void @feme.ray.query.trace_inline(i32 %[[Q]], i64 %[[ADDR]], i32 0, i32 255, float %{{.*}}, float 0.000000e+00, float -1.000000e+00, float 0.000000e+00, float 0.000000e+00, float 0.000000e+00, float 1.000000e+00, float 1.000000e+02)
// CHECK: call i1 @feme.ray.query.proceed(i32 %[[Q]])
// Candidate getters carry RayQueryField::Candidate (0x100); matrices index
// row * 4 + column of the 3x4 form.
// CHECK: call float @feme.ray.query.get.f32(i32 %[[Q]], i32 272, i32 0)
// CHECK: call float @feme.ray.query.get.f32(i32 %[[Q]], i32 282, i32 6)
// CHECK: call float @feme.ray.query.get.f32(i32 %[[Q]], i32 283, i32 6)
// CHECK: call float @feme.ray.query.get.f32(i32 %[[Q]], i32 273, i32 1)
// CHECK: call i32 @feme.ray.query.get.i32(i32 %[[Q]], i32 275, i32 0)
// CHECK: call i32 @feme.ray.query.get.i32(i32 %[[Q]], i32 276, i32 0)
// CHECK: call i32 @feme.ray.query.get.i32(i32 %[[Q]], i32 278, i32 0)
// CHECK: call i32 @feme.ray.query.get.i32(i32 %[[Q]], i32 279, i32 0)
// CHECK: call i32 @feme.ray.query.get.i32(i32 %[[Q]], i32 277, i32 0)
// CHECK: call float @feme.ray.query.get.f32(i32 %[[Q]], i32 280, i32 2)
// CHECK: call float @feme.ray.query.get.f32(i32 %[[Q]], i32 281, i32 0)
// CHECK: %[[FF:.*]] = call i32 @feme.ray.query.get.i32(i32 %[[Q]], i32 274, i32 0)
// CHECK: icmp ne i32 %[[FF]], 0
// CHECK: call i32 @feme.ray.query.get.i32(i32 %[[Q]], i32 1, i32 0)
// CHECK: call void @feme.ray.query.commit_triangle(i32 %[[Q]])
// CHECK: %[[NO:.*]] = call i32 @feme.ray.query.get.i32(i32 %[[Q]], i32 285, i32 0)
// CHECK: icmp ne i32 %[[NO]], 0
// CHECK: call void @feme.ray.query.commit_procedural(i32 %[[Q]], float
// CHECK: call i32 @feme.ray.query.get.i32(i32 %[[Q]], i32 0, i32 0)
// CHECK: call float @feme.ray.query.get.f32(i32 %[[Q]], i32 16, i32 0)
// CHECK: call float @feme.ray.query.get.f32(i32 %[[Q]], i32 17, i32 0)
// CHECK: call float @feme.ray.query.get.f32(i32 %[[Q]], i32 17, i32 1)
// CHECK: call i32 @feme.ray.query.get.i32(i32 %[[Q]], i32 20, i32 0)
// CHECK: call float @feme.ray.query.get.f32(i32 %[[Q]], i32 26, i32 6)
// CHECK: call float @feme.ray.query.get.f32(i32 %[[Q]], i32 27, i32 6)
// CHECK: call float @feme.ray.query.get.f32(i32 %[[Q]], i32 24, i32 1)
// CHECK: call float @feme.ray.query.get.f32(i32 %[[Q]], i32 25, i32 2)
// CHECK: call i32 @feme.ray.query.get.i32(i32 %[[Q]], i32 23, i32 0)
// CHECK: call i32 @feme.ray.query.get.i32(i32 %[[Q]], i32 22, i32 0)
// CHECK: call i32 @feme.ray.query.get.i32(i32 %[[Q]], i32 19, i32 0)
// CHECK: call i32 @feme.ray.query.get.i32(i32 %[[Q]], i32 21, i32 0)
// CHECK: call i32 @feme.ray.query.get.i32(i32 %[[Q]], i32 18, i32 0)
// CHECK: call i32 @feme.ray.query.get.i32(i32 %[[Q]], i32 2, i32 0)
// CHECK: call float @feme.ray.query.get.f32(i32 %[[Q]], i32 6, i32 0)
// CHECK: call float @feme.ray.query.get.f32(i32 %[[Q]], i32 4, i32 0)
// CHECK: call float @feme.ray.query.get.f32(i32 %[[Q]], i32 5, i32 2)
// CHECK: call void @feme.ray.query.abort(i32 %[[Q]])
// clang-format on

RaytracingAccelerationStructure Scene : register(t0);
RWStructuredBuffer<float4> Out : register(u0);

[numthreads(4, 1, 1)] void main(uint3 tid : SV_DispatchThreadID) {
  RayDesc r;
  r.Origin = float3(tid.x, 0, -1);
  r.Direction = float3(0, 0, 1);
  r.TMin = 0;
  r.TMax = 100;
  RayQuery<RAY_FLAG_CULL_NON_OPAQUE> q;
  q.TraceRayInline(Scene, RAY_FLAG_NONE, 0xFF, r);
  float4 c = 0;
  while (q.Proceed()) {
    c.x += q.CandidateTriangleRayT() + q.CandidateObjectToWorld3x4()[1][2] +
           q.CandidateWorldToObject4x3()[2][1];
    c.y += q.CandidateTriangleBarycentrics().y + q.CandidateInstanceIndex() +
           q.CandidateInstanceID() + q.CandidateGeometryIndex() +
           q.CandidatePrimitiveIndex() +
           q.CandidateInstanceContributionToHitGroupIndex();
    c.z += q.CandidateObjectRayOrigin().z + q.CandidateObjectRayDirection().x +
           q.CandidateTriangleFrontFace();
    if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
      q.CommitNonOpaqueTriangleHit();
    else
      q.CommitProceduralPrimitiveHit(
          q.CandidateProceduralPrimitiveNonOpaque() ? 1.0 : 2.0);
  }
  float4 v = c;
  if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
    v += float4(q.CommittedRayT(), q.CommittedTriangleBarycentrics(),
                q.CommittedInstanceID());
    v.x += q.CommittedObjectToWorld3x4()[1][2] +
           q.CommittedWorldToObject4x3()[2][1];
    v.y += q.CommittedObjectRayOrigin().y + q.CommittedObjectRayDirection().z +
           q.CommittedPrimitiveIndex() + q.CommittedGeometryIndex() +
           q.CommittedInstanceIndex() +
           q.CommittedInstanceContributionToHitGroupIndex();
    v.z += q.CommittedTriangleFrontFace() + q.RayFlags() + q.RayTMin() +
           q.WorldRayOrigin().x + q.WorldRayDirection().z;
  }
  q.Abort();
  Out[tid.x] = v;
}
