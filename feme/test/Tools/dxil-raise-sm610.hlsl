// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Covers raising the SM 6.9/6.10 DXIL ops FeMe implements (see "W8 Shader
// Model 6.9/6.10" in feme/docs/WARPRoadmap.md): long-vector raw-buffer
// loads/stores (303/304) split into CPU-helper-sized chunks, VectorReduceAnd/Or
// (309/310), GetGroupWaveIndex/Count (312/313), DebugBreak and
// IsDebuggingEnabled (343/344), AllocateRayQuery2 (258), the ClusterID family
// (314-316) and the TriangleObjectPosition family (318-320).

// clang-format off
// REQUIRES: dxc-sm610
// RUN: %dxc_sm610 -T lib_6_10 -Fo %t.dxil %s
// RUN: feme-translate --import-dxil %t.dxil | feme-opt --llvm -passes=feme-dxil-raise-ops,verify -S | FileCheck %s

// CHECK-NOT: @dx.op.
// CHECK-LABEL: define void @Vectors()
// A <7 x float> load is a four- and a three-component access, the second
// 16 bytes further on; a <5 x double> load is two two-component accesses and
// a scalar one.
// CHECK: call { <4 x float>, i1 } @llvm.dx.resource.load.rawbuffer.v4f32.tdx.RawBuffer_i8_1_0t({{.*}}, i32 0, i32 poison)
// CHECK: call { <3 x float>, i1 } @llvm.dx.resource.load.rawbuffer.v3f32.tdx.RawBuffer_i8_1_0t({{.*}}, i32 16, i32 poison)
// CHECK: call { <2 x double>, i1 } @llvm.dx.resource.load.rawbuffer.v2f64.tdx.RawBuffer_i8_1_0t({{.*}}, i32 32, i32 poison)
// CHECK: call { <2 x double>, i1 } @llvm.dx.resource.load.rawbuffer.v2f64.tdx.RawBuffer_i8_1_0t({{.*}}, i32 48, i32 poison)
// CHECK: call { double, i1 } @llvm.dx.resource.load.rawbuffer.f64.tdx.RawBuffer_i8_1_0t({{.*}}, i32 64, i32 poison)
// CHECK: call { <4 x i32>, i1 } @llvm.dx.resource.load.rawbuffer.v4i32.tdx.RawBuffer_i8_1_0t({{.*}}, i32 128, i32 poison)
// CHECK: call { <4 x i32>, i1 } @llvm.dx.resource.load.rawbuffer.v4i32.tdx.RawBuffer_i8_1_0t({{.*}}, i32 144, i32 poison)
// CHECK: call { i32, i1 } @llvm.dx.resource.load.rawbuffer.i32.tdx.RawBuffer_i8_1_0t({{.*}}, i32 160, i32 poison)
// all() and any() of a long vector are LLVM vector reductions.
// CHECK: call i1 @llvm.vector.reduce.and.v9i1(<9 x i1> %[[BOOLS:.*]])
// CHECK: call i1 @llvm.vector.reduce.or.v9i1(<9 x i1> %[[BOOLS]])
// A structured <7 x float> store offsets the in-element byte offset.
// CHECK: call void @llvm.dx.resource.store.rawbuffer.tdx.RawBuffer_a28i8_1_0t.v4f32({{.*}}, i32 %{{.*}}, i32 0, <4 x float>
// CHECK: call void @llvm.dx.resource.store.rawbuffer.tdx.RawBuffer_a28i8_1_0t.v3f32({{.*}}, i32 %{{.*}}, i32 16, <3 x float>
// The 1024-element maximum is 256 four-component accesses.
// CHECK-COUNT-256: call { <4 x i32>, i1 } @llvm.dx.resource.load.rawbuffer.v4i32
// CHECK-NOT: @llvm.dx.resource.load.rawbuffer
// CHECK: ret void

// CHECK-LABEL: define void @Waves()
// GetGroupWaveIndex is the flattened thread index over the lane count;
// GetGroupWaveCount rounds the 5 x 4 group's 20 threads up to whole waves.
// CHECK: %[[LANES:.*]] = call i32 @llvm.dx.wave.get.lane.count()
// CHECK: %[[FLAT:.*]] = call i32 @llvm.dx.flattened.thread.id.in.group()
// CHECK: udiv i32 %[[FLAT]], %[[LANES]]
// CHECK: %[[LANES2:.*]] = call i32 @llvm.dx.wave.get.lane.count()
// CHECK: %[[M1:.*]] = sub i32 %[[LANES2]], 1
// CHECK: %[[SUM:.*]] = add i32 20, %[[M1]]
// CHECK: udiv i32 %[[SUM]], %[[LANES2]]
// IsDebuggingEnabled is false and DebugBreak is gone.
// CHECK: br i1 false
// CHECK: ret void

// CHECK-LABEL: define void @Rays()
// AllocateRayQuery2 carries its opacity-micromap query flag as the FeMe-private
// ray flag bit 0x8000.
// CHECK: %[[Q:.*]] = call i32 @feme.ray.query.allocate(i32 32768)
// Candidate positions read the candidate-flagged (0x100) TrianglePositions
// field (0x1C), element vertex * 3 + component; committed ones the unflagged
// field.
// CHECK: call float @feme.ray.query.get.f32(i32 %[[Q]], i32 284, i32 0)
// CHECK: call float @feme.ray.query.get.f32(i32 %[[Q]], i32 284, i32 8)
// ClusterIDs are CLUSTER_ID_INVALID.
// CHECK: call void @llvm.dx.resource.store.rawbuffer.tdx.RawBuffer_i8_1_0t.i32({{.*}}, i32 12, i32 poison, i32 -1)
// CHECK: call float @feme.ray.query.get.f32(i32 %[[Q]], i32 28, i32 0)
// CHECK: call float @feme.ray.query.get.f32(i32 %[[Q]], i32 28, i32 8)
// CHECK: call void @llvm.dx.resource.store.rawbuffer.tdx.RawBuffer_i8_1_0t.i32({{.*}}, i32 28, i32 poison, i32 -1)
// CHECK: ret void

// CHECK-LABEL: define void @"\01?ClosestHit
// TriangleObjectPositions reads the TrianglePositions system value (17).
// CHECK: call float @feme.ray.sysval.f32(i32 17, i32 0)
// CHECK: call float @feme.ray.sysval.f32(i32 17, i32 8)
// CHECK: uitofp i32 -1 to float
// CHECK: ret void
// clang-format on

RWByteAddressBuffer Raw : register(u0);
RWStructuredBuffer<vector<float, 7> > Structured : register(u1);
RaytracingAccelerationStructure Scene : register(t0);

[shader("compute")]
[numthreads(1, 1, 1)]
void Vectors(uint3 TID : SV_DispatchThreadID) {
  vector<float, 7> F = Raw.Load<vector<float, 7> >(0);
  vector<double, 5> D = Raw.Load<vector<double, 5> >(32);
  vector<uint, 9> U = Raw.Load<vector<uint, 9> >(128);
  Raw.Store(256, (uint)all(U) | ((uint)any(U) << 1) | (uint)D[4]);
  Structured[TID.x] = F;
  vector<uint, 1024> Big = Raw.Load<vector<uint, 1024> >(0);
  Raw.Store(260, Big[TID.x]);
}

[shader("compute")]
[numthreads(5, 4, 1)]
void Waves(uint GI : SV_GroupIndex) {
  Raw.Store(GI * 4, GetGroupWaveIndex());
  Raw.Store(GI * 4 + 128, GetGroupWaveCount());
  if (dx::IsDebuggingEnabled())
    DebugBreak();
}

[shader("compute")]
[numthreads(1, 1, 1)]
void Rays() {
  RayQuery<RAY_FLAG_NONE, RAYQUERY_FLAG_ALLOW_OPACITY_MICROMAPS> Q;
  RayDesc Ray;
  Ray.Origin = 0;
  Ray.Direction = float3(0, 0, 1);
  Ray.TMin = 0;
  Ray.TMax = 10;
  Q.TraceRayInline(Scene, 0, 0xFF, Ray);
  while (Q.Proceed()) {
    BuiltInTrianglePositions C = Q.CandidateTriangleObjectPositions();
    Raw.Store3(0, asuint(C.p1));
    Raw.Store(12, Q.CandidateClusterID());
    Q.CommitNonOpaqueTriangleHit();
  }
  BuiltInTrianglePositions M = Q.CommittedTriangleObjectPositions();
  Raw.Store3(16, asuint(M.p2));
  Raw.Store(28, Q.CommittedClusterID());
}

struct [raypayload] Payload {
  float4 Value : write(closesthit) : read(caller);
};

[shader("closesthit")]
void ClosestHit(inout Payload P, in BuiltInTriangleIntersectionAttributes A) {
  BuiltInTrianglePositions Pos = TriangleObjectPositions();
  P.Value = float4(Pos.p0.x, Pos.p2.z, 0, (float)ClusterID());
}
