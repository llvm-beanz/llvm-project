// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Ray tracing corpus fixtures for the W5 rt-corpus probe mode
// (WarpRaytracingASProbe.cpp). Every entry renders the same camera over the
// probe's scene into one word per pixel of Out:
//   - Corpus65LIB is a lib_6_5 pipeline: ray generation, a miss shader that
//     calls the sky callable, triangle hit groups with and without an
//     alpha-testing any-hit shader, a procedural sphere hit group, and a
//     mirror hit group that traces a reflection ray (recursion).
//   - QueryCS and QueryPS (with FullVS) trace the same camera with inline
//     RayQuery, run the alpha test and the sphere test on the candidates,
//     and follow the mirror with a second query. Both write the same image.
// A pixel's top byte is its kind (1 sky, 2 triangle, 3 alpha-tested
// triangle, 4 sphere, 5 mirror); the low bits quantize the hit's IDs,
// barycentrics and normals so that rounding differences between drivers do
// not reach the image. The fixtures are compiled with -Gis, so that no
// compiler may reassociate the math.

RaytracingAccelerationStructure Scene : register(t0);
RWStructuredBuffer<uint> Out : register(u0);

cbuffer Frame : register(b0) {
  uint Width;
  uint Height;
  uint MaxDepth;
  uint MirrorId;
};

static const uint KindSky = 1;
static const uint KindTriangle = 2;
static const uint KindAlpha = 3;
static const uint KindSphere = 4;
static const uint KindMirror = 5;

RayDesc cameraRay(uint2 Pixel) {
  float U = (Pixel.x + 0.5) / Width * 2 - 1;
  float V = 1 - (Pixel.y + 0.5) / Height * 2;
  RayDesc R;
  // Off center, so that no pixel's ray lands on an edge two triangles share:
  // which of them it hits is implementation-defined.
  R.Origin = float3(0.0137, 0.5, -4);
  R.Direction = normalize(float3(U * 1.2, V * 0.9, 1.5));
  R.TMin = 0;
  R.TMax = 100;
  return R;
}

uint sky(float3 Direction) {
  uint Up = uint(saturate(Direction.y + 0.5) * 6);
  uint Side = uint(saturate(Direction.x * 0.5 + 0.5) * 6);
  return (KindSky << 24) | (Up << 4) | Side;
}

// The alpha test of geometry 1: diagonal stripes in barycentric space.
bool alphaPass(float2 B) { return frac((B.x + 2 * B.y) * 2.5) < 0.6; }

// The sphere inscribed in AABB Primitive of the procedural BLAS (box I spans
// x in [2 + 2I, 3 + 2I], y and z in [0, 1]); returns whether the object ray
// enters it within (TMin, TMax), with T and the object normal.
bool sphere(float3 Origin, float3 Direction, uint Primitive, float TMin,
            float TMax, out float T, out float3 Normal) {
  float3 Center = float3(2.5 + 2 * Primitive, 0.5, 0.5);
  float3 L = Origin - Center;
  float A = dot(Direction, Direction);
  float B = dot(L, Direction);
  float C = dot(L, L) - 0.45 * 0.45;
  float D = B * B - A * C;
  T = 0;
  Normal = float3(0, 0, 0);
  if (D < 0)
    return false;
  T = (-B - sqrt(D)) / A;
  if (T <= TMin || T >= TMax)
    return false;
  Normal = normalize(L + T * Direction);
  return true;
}

uint quantizeNormal(float3 N) {
  uint3 Q = uint3(saturate(N * 0.5 + 0.5) * 3.99);
  return (Q.x << 4) | (Q.y << 2) | Q.z;
}

uint triangleColor(uint Kind, uint Id, uint Primitive, float2 B) {
  uint2 Q = uint2(saturate(B) * 3.99);
  return (Kind << 24) | ((Id & 0xF) << 20) | ((Primitive & 0xF) << 16) |
         (Q.x << 12) | (Q.y << 8);
}

uint sphereColor(uint Id, uint Primitive, float3 Normal) {
  return (KindSphere << 24) | ((Id & 0xF) << 20) | ((Primitive & 0xF) << 16) |
         (quantizeNormal(Normal) << 8);
}

uint mirrorColor(uint Reflected) {
  return (KindMirror << 24) | ((Reflected >> 24) << 20) |
         (Reflected & 0xFFFFF);
}

#if __SHADER_TARGET_STAGE == __SHADER_STAGE_LIBRARY

struct Payload {
  uint Color;
  uint Depth;
};

struct SphereAttributes {
  float3 Normal;
};

struct CallParameter {
  float3 Direction;
  uint Value;
};

uint pixelIndex() {
  uint2 I = DispatchRaysIndex().xy;
  return I.y * DispatchRaysDimensions().x + I.x;
}

[shader("raygeneration")] void RayGen() {
  Payload P;
  P.Color = 0;
  P.Depth = 0;
  TraceRay(Scene, RAY_FLAG_NONE, 0xFF, 0, 1, 0,
           cameraRay(DispatchRaysIndex().xy), P);
  Out[pixelIndex()] = P.Color;
}

[shader("miss")] void Miss(inout Payload P) {
  CallParameter C;
  C.Direction = WorldRayDirection();
  C.Value = 0;
  CallShader(0, C);
  P.Color = C.Value;
}

// Callable 0: the sky color in direction C.Direction.
[shader("callable")] void Sky(inout CallParameter C) {
  C.Value = sky(C.Direction);
}

// Callable 1: a tint from the instance index.
[shader("callable")] void Tint(inout CallParameter C) {
  C.Value = (C.Value * 37 + 11) & 0xF;
}

[shader("closesthit")] void TriHit(inout Payload P,
                                   BuiltInTriangleIntersectionAttributes A) {
  CallParameter C;
  C.Direction = float3(0, 0, 0);
  C.Value = InstanceIndex();
  CallShader(1, C);
  uint Kind = GeometryIndex() == 1 ? KindAlpha : KindTriangle;
  P.Color =
      triangleColor(Kind, InstanceID(), PrimitiveIndex(), A.barycentrics) |
      C.Value;
}

[shader("anyhit")] void AlphaAny(inout Payload P,
                                 BuiltInTriangleIntersectionAttributes A) {
  if (!alphaPass(A.barycentrics))
    IgnoreHit();
}

[shader("intersection")] void Sphere() {
  float T;
  float3 Normal;
  if (sphere(ObjectRayOrigin(), ObjectRayDirection(), PrimitiveIndex(),
             RayTMin(), RayTCurrent(), T, Normal)) {
    SphereAttributes A;
    A.Normal = Normal;
    ReportHit(T, PrimitiveIndex() + 1, A);
  }
}

[shader("closesthit")] void SphereHit(inout Payload P, SphereAttributes A) {
  P.Color = sphereColor(InstanceID(), HitKind() - 1, A.Normal);
}

[shader("closesthit")] void MirrorHit(inout Payload P,
                                      BuiltInTriangleIntersectionAttributes A) {
  if (P.Depth + 1 >= MaxDepth) {
    P.Color = mirrorColor(0xFFFFFF);
    return;
  }
  float3 Normal = normalize(mul((float3x3)ObjectToWorld3x4(), float3(0, 0, 1)));
  RayDesc R;
  R.Origin = WorldRayOrigin() + WorldRayDirection() * RayTCurrent();
  R.Direction = reflect(WorldRayDirection(), Normal);
  R.TMin = 0.05;
  R.TMax = 100;
  Payload Reflected;
  Reflected.Color = 0;
  Reflected.Depth = P.Depth + 1;
  TraceRay(Scene, RAY_FLAG_NONE, 0xFF, 0, 1, 0, R, Reflected);
  P.Color = mirrorColor(Reflected.Color);
}

#else

// The first hit of R with the any-hit and intersection logic of the
// pipeline; sets Mirror, Origin and Direction when it hits the mirror.
uint traceQuery(RayDesc R, out bool Mirror, out RayDesc Next) {
  RayQuery<RAY_FLAG_NONE> Q;
  Q.TraceRayInline(Scene, RAY_FLAG_NONE, 0xFF, R);
  float3 SphereNormal = float3(0, 0, 0);
  while (Q.Proceed()) {
    if (Q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE) {
      if (alphaPass(Q.CandidateTriangleBarycentrics()))
        Q.CommitNonOpaqueTriangleHit();
    } else {
      float T;
      float3 Normal;
      if (sphere(Q.CandidateObjectRayOrigin(), Q.CandidateObjectRayDirection(),
                 Q.CandidatePrimitiveIndex(), Q.RayTMin(), Q.CommittedRayT(),
                 T, Normal)) {
        SphereNormal = Normal;
        Q.CommitProceduralPrimitiveHit(T);
      }
    }
  }
  Mirror = false;
  Next = R;
  if (Q.CommittedStatus() == COMMITTED_NOTHING)
    return sky(R.Direction);
  uint Id = Q.CommittedInstanceID();
  if (Q.CommittedStatus() == COMMITTED_PROCEDURAL_PRIMITIVE_HIT)
    return sphereColor(Id, Q.CommittedPrimitiveIndex(), SphereNormal);
  if (Id == MirrorId && Q.CommittedGeometryIndex() == 0) {
    Mirror = true;
    float3 Normal = normalize(
        mul((float3x3)Q.CommittedObjectToWorld3x4(), float3(0, 0, 1)));
    Next.Origin = R.Origin + R.Direction * Q.CommittedRayT();
    Next.Direction = reflect(R.Direction, Normal);
    Next.TMin = 0.05;
    Next.TMax = 100;
    return 0;
  }
  uint Kind = Q.CommittedGeometryIndex() == 1 ? KindAlpha : KindTriangle;
  uint Tint = (Q.CommittedInstanceIndex() * 37 + 11) & 0xF;
  return triangleColor(Kind, Id, Q.CommittedPrimitiveIndex(),
                       Q.CommittedTriangleBarycentrics()) |
         Tint;
}

uint shade(uint2 Pixel) {
  RayDesc R = cameraRay(Pixel);
  bool Mirror;
  RayDesc Next;
  uint Color = traceQuery(R, Mirror, Next);
  if (!Mirror)
    return Color;
  if (MaxDepth < 2)
    return mirrorColor(0xFFFFFF);
  Color = traceQuery(Next, Mirror, R);
  return mirrorColor(Mirror ? mirrorColor(0xFFFFFF) : Color);
}

[numthreads(8, 8, 1)] void QueryCS(uint3 Id : SV_DispatchThreadID) {
  if (Id.x < Width && Id.y < Height)
    Out[Id.y * Width + Id.x] = shade(Id.xy);
}

float4 FullVS(uint Id : SV_VertexID) : SV_Position {
  float2 UV = float2((Id << 1) & 2, Id & 2);
  return float4(UV * float2(2, -2) + float2(-1, 1), 0, 1);
}

void QueryPS(float4 Position : SV_Position) {
  uint2 Pixel = uint2(Position.xy);
  Out[Pixel.y * Width + Pixel.x] = shade(Pixel);
}

#endif
