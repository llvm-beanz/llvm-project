// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Covers raising the SM 6.9 shader execution reordering ops (HitObject, DXIL
// ops 262-289) and the SM 6.10 HitObject ClusterID (317) and
// TriangleObjectPosition (321) ops; see "W8 Shader Model 6.9/6.10" in
// feme/docs/WARPRoadmap.md. A hit object becomes a [64 x i32]
// FemeHitObject record (RuntimeABI.h): the traversal, ray-query, invoke,
// local-root and reorder ops become feme.ray.hitobject.* calls, everything
// else inline record code. Execution: warp-compiler-sm69-ser.hlsl.

// clang-format off
// REQUIRES: dxc-sm610
// RUN: %dxc_sm610 -T lib_6_10 -Fo %t.dxil %s
// RUN: feme-translate --import-dxil %t.dxil | feme-opt --llvm -passes=feme-dxil-raise-ops,verify -S | FileCheck %s

// CHECK-NOT: @dx.op.
// CHECK-NOT: %dx.types.HitObject
// CHECK-LABEL: define void @"\01?RayGen
// TraceRay takes the ray and the payload and returns the record.
// CHECK: %[[H:.*]] = call [64 x i32] @feme.ray.hitobject.trace(i64 %{{.*}}, i32 0, i32 255, i32 0, i32 1, i32 0, float 0.000000e+00, float 0.000000e+00, float -1.000000e+00, float 0.000000e+00, float 0.000000e+00, float 0.000000e+00, float 1.000000e+00, float 1.000000e+02, ptr %{{.*}}, i32 16)
// MakeMiss is a constant record: kind 1, flags 0, TMin 0, TCurrent = TMax
// 100, and shader table index (word 45) 1.
// CHECK: phi [64 x i32] [ %[[H]], %{{.*}} ], [ [i32 1, i32 0, i32 0, i32 1120403456,
// CHECK-SAME: {{(i32 [-0-9]+, ){41} ?}}i32 1, i32 0,
// MakeNop is the zero record.
// CHECK: %[[SEL:.*]] = select i1 %{{.*}}, [64 x i32] %{{.*}}, [64 x i32] zeroinitializer
// The three MaybeReorderThread forms; the hint-less one passes 0 bits.
// CHECK: call void @feme.ray.hitobject.reorder([64 x i32] %[[SEL]], i32 %{{.*}}, i32 3)
// CHECK: call void @feme.ray.hitobject.reorder([64 x i32] zeroinitializer, i32 %{{.*}}, i32 2)
// CHECK: call void @feme.ray.hitobject.reorder([64 x i32] %[[SEL]], i32 0, i32 0)
// IsHit, IsMiss and IsNop compare the kind's low byte with 2, 1 and 0.
// CHECK: %[[W0:.*]] = extractvalue [64 x i32] %[[SEL]], 0
// CHECK: %[[K:.*]] = and i32 %[[W0]], 255
// CHECK: icmp eq i32 %[[K]], 2
// CHECK: icmp eq i32 %{{.*}}, 1
// CHECK: icmp eq i32 %{{.*}}, 0
// GetRayTCurrent (word 3), GetInstanceID (word 43) and GetHitKind (44).
// CHECK: extractvalue [64 x i32] %[[SEL]], 3
// CHECK: extractvalue [64 x i32] %[[SEL]], 43
// CHECK: extractvalue [64 x i32] %[[SEL]], 44
// SetShaderTableIndex clears the no-index flag (0x100) and writes word 45,
// except on a NOP.
// CHECK: %[[F:.*]] = and i32 %{{.*}}, -257
// CHECK: %[[S1:.*]] = insertvalue [64 x i32] %[[SEL]], i32 %[[F]], 0
// CHECK: %[[S2:.*]] = insertvalue [64 x i32] %[[S1]], i32 3, 45
// CHECK: %[[SET:.*]] = select i1 %{{.*}}, [64 x i32] %[[SEL]], [64 x i32] %[[S2]]
// CHECK: call i32 @feme.ray.hitobject.load_local_root([64 x i32] %[[SET]], i32 16)
// GetAttributes copies words 55-62 out through a local.
// CHECK: extractvalue [64 x i32] %[[SET]], 55
// CHECK: extractvalue [64 x i32] %[[SET]], 62
// CHECK: call void @llvm.memcpy
// ClusterID is CLUSTER_ID_INVALID; TriangleObjectPosition reads words 46-54.
// CHECK: uitofp i32 -1 to float
// CHECK: extractvalue [64 x i32] %[[SET]], 46
// CHECK: extractvalue [64 x i32] %[[SET]], 54
// FromRayQuery reads the query; the attribute form also passes the hit kind
// and the attributes.
// CHECK: %[[Q:.*]] = call i32 @feme.ray.query.allocate(i32 0)
// CHECK: call [64 x i32] @feme.ray.hitobject.from_query(i32 %[[Q]])
// CHECK: call [64 x i32] @feme.ray.hitobject.from_query_attrs(i32 %[[Q]], i32 5, ptr %{{.*}}, i32 8)
// CHECK: call void @feme.ray.hitobject.invoke([64 x i32] %{{.*}}, ptr %{{.*}}, i32 16)
// CHECK: ret void
// clang-format on

struct [raypayload] Payload {
  float4 C : write(caller, closesthit, miss) : read(caller, closesthit, miss);
};
struct Attr {
  float2 B;
};
RaytracingAccelerationStructure Scene : register(t0);
RWStructuredBuffer<float4> Out : register(u0);

[shader("raygeneration")] void RayGen() {
  RayDesc R;
  R.Origin = float3(0, 0, -1);
  R.Direction = float3(0, 0, 1);
  R.TMin = 0;
  R.TMax = 100;
  Payload P;
  P.C = 0;
  dx::HitObject H = dx::HitObject::TraceRay(Scene, 0, 0xFF, 0, 1, 0, R, P);
  uint I = DispatchRaysIndex().x;
  if (I & 1)
    H = dx::HitObject::MakeMiss(0, 1, R);
  if (I & 2)
    H = dx::HitObject::MakeNop();
  dx::MaybeReorderThread(H, I, 3);
  dx::MaybeReorderThread(I, 2);
  dx::MaybeReorderThread(H);
  float4 V = float4(H.IsHit(), H.IsMiss(), H.IsNop(), H.GetRayTCurrent());
  V.y += H.GetInstanceID() + H.GetHitKind();
  H.SetShaderTableIndex(3);
  V.z += H.LoadLocalRootTableConstant(16);
  Attr A;
  H.GetAttributes(A);
  V.w += A.B.x + H.GetClusterID() + H.TriangleObjectPositions().p0.x +
         H.TriangleObjectPositions().p2.z;
  RayQuery<0> Q;
  Q.TraceRayInline(Scene, 0, 0xff, R);
  Q.Proceed();
  dx::HitObject H2 = dx::HitObject::FromRayQuery(Q);
  dx::HitObject H3 = dx::HitObject::FromRayQuery(Q, 5, A);
  dx::HitObject::Invoke(H2, P);
  dx::HitObject::Invoke(H3, P);
  Out[I] = V + P.C;
}
