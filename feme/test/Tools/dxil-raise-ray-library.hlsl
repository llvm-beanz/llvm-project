// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Covers DXIL library raising for ray tracing pipelines: createHandleForLib
// (annotated from SM 6.6) becomes a binding handle, every DXR dxil op becomes its canonical feme.ray.*
// call (see "Ray tracing" in feme/docs/FeMeCPUDesign.md), entry parameters
// become feme.ray.incoming (0 payload, 1 attributes) and each export names
// its stage and unmangled export name.

// clang-format off
// REQUIRES: system-dxc-dxil
// RUN: %dxil_dxc -T lib_6_5 -Fo %t.dxil %s
// RUN: feme-translate --import-dxil %t.dxil | feme-opt --llvm -passes=feme-dxil-raise-ops,feme-dxil-raise-metadata,verify -S | FileCheck %s
// SM 6.6+ libraries annotate each createHandleForLib handle.
// RUN: %dxil_dxc -T lib_6_7 -disable-payload-qualifiers -Fo %t.67.dxil %s
// RUN: feme-translate --import-dxil %t.67.dxil | feme-opt --llvm -passes=feme-dxil-raise-ops,feme-dxil-raise-metadata,verify -S | FileCheck %s

// CHECK-NOT: @dx.op.
// CHECK-LABEL: define void @RayGen()
// CHECK: call i32 @feme.ray.sysval.i32(i32 0, i32 0)
// CHECK: call i32 @feme.ray.sysval.i32(i32 1, i32 0)
// CHECK: %[[AS:.*]] = call target("dx.RawBuffer", %feme.dx.RTAccelerationStructure, 0, 0) @llvm.dx.resource.handlefrombinding
// CHECK: call void @feme.ray.trace(i64 %{{.*}}, i32 1, i32 240, i32 1, i32 2, i32 3, float %{{.*}}, float %{{.*}}, float %{{.*}}, float 0.000000e+00, float 0.000000e+00, float 0.000000e+00, float 1.000000e+00, float 1.000000e+02, ptr %{{.*}}, i32 16)
// CHECK-LABEL: define void @Intersect()
// CHECK: call float @feme.ray.sysval.f32(i32 6, i32 0)
// CHECK: call float @feme.ray.sysval.f32(i32 7, i32 1)
// CHECK: call float @feme.ray.sysval.f32(i32 4, i32 0)
// CHECK: call i1 @feme.ray.report_hit(float %{{.*}}, i32 7, ptr %{{.*}}, i32 8)
// CHECK-LABEL: define void @AnyHit()
// CHECK: call ptr @feme.ray.incoming(i32 0)
// CHECK: call ptr @feme.ray.incoming(i32 1)
// CHECK: call float @feme.ray.sysval.f32(i32 5, i32 0)
// CHECK: call void @feme.ray.ignore_hit()
// CHECK: call i32 @feme.ray.sysval.i32(i32 8, i32 0)
// CHECK: call void @feme.ray.accept_hit_and_end_search()
// CHECK-LABEL: define void @Callable()
// CHECK: call ptr @feme.ray.incoming(i32 0)
// Matrix system values index row * 4 + column of the 3x4 form, so the 4x3
// WorldToObject element [2][1] is index 6 as well.
// CHECK-LABEL: define void @ClosestHit()
// CHECK: call float @feme.ray.sysval.f32(i32 15, i32 6)
// CHECK: call float @feme.ray.sysval.f32(i32 16, i32 6)
// CHECK: call float @feme.ray.sysval.f32(i32 2, i32 0)
// CHECK: call float @feme.ray.sysval.f32(i32 3, i32 1)
// CHECK: call i32 @feme.ray.sysval.i32(i32 14, i32 0)
// CHECK: call i32 @feme.ray.sysval.i32(i32 10, i32 0)
// CHECK: call i32 @feme.ray.sysval.i32(i32 11, i32 0)
// CHECK: call i32 @feme.ray.sysval.i32(i32 13, i32 0)
// CHECK: call i32 @feme.ray.sysval.i32(i32 12, i32 0)
// CHECK: call void @feme.ray.call_shader(i32 5, ptr %{{.*}}, i32 16)
// CHECK-LABEL: define void @Miss()
// CHECK: call ptr @feme.ray.incoming(i32 0)
// CHECK-DAG: attributes #{{.*}} = { {{.*}}"feme.entry.name"="RayGen" "feme.shader.stage"="raygeneration"
// CHECK-DAG: attributes #{{.*}} = { {{.*}}"feme.entry.name"="Intersect" "feme.shader.stage"="intersection"
// CHECK-DAG: attributes #{{.*}} = { {{.*}}"feme.entry.name"="AnyHit" "feme.shader.stage"="anyhit"
// CHECK-DAG: attributes #{{.*}} = { {{.*}}"feme.entry.name"="Callable" "feme.shader.stage"="callable"
// CHECK-DAG: attributes #{{.*}} = { {{.*}}"feme.entry.name"="ClosestHit" "feme.shader.stage"="closesthit"
// CHECK-DAG: attributes #{{.*}} = { {{.*}}"feme.entry.name"="Miss" "feme.shader.stage"="miss"

RaytracingAccelerationStructure Scene : register(t0);
RWStructuredBuffer<float4> Output : register(u0);

struct Payload {
  float4 Value;
};

struct Attributes {
  float2 Value;
};

[shader("raygeneration")] void RayGen() {
  RayDesc Ray;
  Ray.Origin = float3(DispatchRaysIndex().xy, DispatchRaysDimensions().x);
  Ray.Direction = float3(0, 0, 1);
  Ray.TMin = 0;
  Ray.TMax = 100;
  Payload P;
  P.Value = 0;
  TraceRay(Scene, RAY_FLAG_FORCE_OPAQUE, 0xf0, 1, 2, 3, Ray, P);
  Output[DispatchRaysIndex().x] = P.Value;
}

[shader("intersection")] void Intersect() {
  Attributes A;
  A.Value = ObjectRayOrigin().xy + ObjectRayDirection().xy;
  if (ReportHit(RayTMin() + 1, 7, A))
    Output[0] = 1;
}

[shader("anyhit")] void AnyHit(inout Payload P, in Attributes A) {
  if (A.Value.x > RayTCurrent())
    IgnoreHit();
  if (RayFlags() == 4)
    AcceptHitAndEndSearch();
  P.Value.x += 1;
}

[shader("closesthit")] void ClosestHit(inout Payload P, in Attributes A) {
  float3x4 M = ObjectToWorld3x4();
  float4x3 N = WorldToObject4x3();
  P.Value = float4(A.Value, M[1][2] + N[2][1], WorldRayOrigin().x +
                   WorldRayDirection().y + HitKind() + InstanceIndex() +
                   InstanceID() + PrimitiveIndex() + GeometryIndex());
  CallShader(5, P);
}

[shader("miss")] void Miss(inout Payload P) { P.Value = 1; }

[shader("callable")] void Callable(inout Payload P) { P.Value *= 2; }
