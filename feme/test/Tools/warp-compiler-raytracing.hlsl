// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// A DXIL library linked into a ray tracing pipeline and dispatched over a
// 4x4 grid against one triangle covering the lower-left half of the unit
// square: hits run the closest-hit shader, which calls a callable shader;
// misses run the miss shader. The any-hit shader ignores primitive 1, which
// the fixture never builds, so every built hit is accepted. The triangle is
// counter-clockwise as seen from the rays, a back face (HitKind 0xff).

// REQUIRES: feme-warp-compiler, system-dxc-dxil
// RUN: %dxil_dxc -T lib_6_3 -Fo %t.lib.dxil %s
// RUN: env FEME_WARP_EXPERIMENTAL_RAYTRACING=1 feme-warp-compiler-test %t.lib.dxil --dxil-raytracing | FileCheck %s
// RUN: not feme-warp-compiler-test %t.lib.dxil --dxil-raytracing 2>&1 | FileCheck %s --check-prefix=GATED

// With EXTERNAL_BASE the closest-hit shader calls Base, which only the
// default library defines: the caller links with the library that follows
// it in the program buffer (DXR library linking).
// RUN: %dxil_dxc -T lib_6_3 -DEXTERNAL_BASE -Fo %t.caller.dxil %s
// RUN: env FEME_WARP_EXPERIMENTAL_RAYTRACING=1 feme-warp-compiler-test %t.caller.dxil --dxil-raytracing-linked %t.lib.dxil | FileCheck %s --check-prefixes=LINKED,CHECK

// LINKED: unlinked export 3 refused
// LINKED-NEXT: truncated library refused
// CHECK: export 0 stage=9 name=RayGen
// CHECK: export 1 stage=11 name=AnyHit
// CHECK: export 2 stage=14 name=Callable
// CHECK: export 3 stage=12 name=ClosestHit
// CHECK: export 4 stage=13 name=Miss
// CHECK: row 0: 1,3f800000,ff,1066 1,3f800000,ff,1066 1,3f800000,ff,1066 dead,0,0,0
// CHECK: row 1: 1,3f800000,ff,1066 1,3f800000,ff,1066 dead,0,0,0 dead,0,0,0
// CHECK: row 2: 1,3f800000,ff,1066 dead,0,0,0 dead,0,0,0 dead,0,0,0
// CHECK: row 3: dead,0,0,0 dead,0,0,0 dead,0,0,0 dead,0,0,0
// CHECK: ray dispatch passed
// GATED: library did not compile

RaytracingAccelerationStructure Scene : register(t0);
RWStructuredBuffer<uint4> Output : register(u0);

struct Payload {
  uint4 Value;
};

struct CallData {
  uint Value;
};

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
  Output[Index.y * Size.x + Index.x] = P.Value;
}

[shader("miss")] void Miss(inout Payload P) { P.Value = uint4(0xdead, 0, 0, 0); }

#ifdef EXTERNAL_BASE
uint Base(uint Primitive);
#else
export uint Base(uint Primitive) { return Primitive + 0x1000; }
#endif

[shader("closesthit")] void
ClosestHit(inout Payload P, in BuiltInTriangleIntersectionAttributes A) {
  CallData C;
  C.Value = Base(PrimitiveIndex()) + InstanceID();
  CallShader(0, C);
  P.Value = uint4(1, asuint(RayTCurrent()), HitKind(), C.Value);
}

[shader("anyhit")] void
AnyHit(inout Payload P, in BuiltInTriangleIntersectionAttributes A) {
  if (PrimitiveIndex() == 1)
    IgnoreHit();
}

[shader("callable")] void Callable(inout CallData C) { C.Value += 0x60; }
