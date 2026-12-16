// Shader model 6.1 to 6.5 fixtures for the --graphics-pipeline sm6x-* modes,
// compiled at shader model 6.5. Every shader writes what it computed to the
// raw buffer at u0; the compute shaders also read their inputs from it. The
// probe compares the buffer with an analytic model, so the same oracle runs
// on both drivers. Entries starting with Half compile with
// -enable-16bit-types, and Ftz and Preserve select the -denorm mode.

RWByteAddressBuffer Out : register(u0);

#ifndef LIB
//===----------------------------------------------------------------------===//
// sm61-view-id: SV_ViewID with view instancing disabled reads zero.
//===----------------------------------------------------------------------===//

struct ViewVertex {
  float4 Pos : SV_Position;
  nointerpolation uint View : VIEW;
};

ViewVertex ViewVS(uint V : SV_VertexID, uint ViewID : SV_ViewID) {
  ViewVertex O;
  O.Pos = float4(V == 1 ? 3.0 : -1.0, V == 2 ? -3.0 : 1.0, 0.5, 1.0);
  O.View = ViewID;
  return O;
}

void ViewPS(ViewVertex In, uint ViewID : SV_ViewID) {
  uint I = uint(In.Pos.y) * 4 + uint(In.Pos.x);
  Out.Store3(I * 12, uint3(In.View + 1, ViewID + 1, 7));
}

//===----------------------------------------------------------------------===//
// sm61-barycentrics: SV_Barycentrics and GetAttributeAtVertex.
//===----------------------------------------------------------------------===//

// Four vertices with distinct w, so perspective correction is visible.
static const float2 BaryCorners[4] = {float2(-1.0, 1.0), float2(1.0, 1.0),
                                      float2(-1.0, -0.9), float2(1.0, -1.0)};

struct BaryVertex {
  float4 Pos : SV_Position;
  nointerpolation uint Id : ID;
};

BaryVertex BaryVS(uint V : SV_VertexID) {
  BaryVertex O;
  float W = 1.0 + 0.5 * V;
  O.Pos = float4(BaryCorners[V] * W, 0.5 * W, W);
  O.Id = 10 + V;
  return O;
}

void storeBary(BaryVertex In, float3 B) {
  uint I = uint(In.Pos.y) * 8 + uint(In.Pos.x);
  Out.Store4(I * 32, uint4(In.Id, GetAttributeAtVertex(In.Id, 0),
                           GetAttributeAtVertex(In.Id, 1),
                           GetAttributeAtVertex(In.Id, 2)));
  Out.Store4(I * 32 + 16, uint4(asuint(B), 7));
}

void BaryPS(BaryVertex In, float3 B : SV_Barycentrics) { storeBary(In, B); }

void BaryLinearPS(BaryVertex In, noperspective float3 B : SV_Barycentrics) {
  storeBary(In, B);
}

//===----------------------------------------------------------------------===//
// sm62-native16: half and 16-bit integer loads, stores and arithmetic.
//===----------------------------------------------------------------------===//

#if __HLSL_ENABLE_16_BIT
[numthreads(4, 1, 1)] void HalfCS(uint T : SV_DispatchThreadID) {
  half4 H = Out.Load<half4>(0);
  int16_t2 I = Out.Load<int16_t2>(8);
  uint16_t U = Out.Load<uint16_t>(12);
  // 1024 squared overflows half, which 32-bit arithmetic would not.
  precise half4 Square = H * H;
  precise half4 Back = Square / H;
  int16_t Sum = I.x + I.y;
  if (T == 0) {
    Out.Store<half4>(256, Back);
    Out.Store<half4>(264, H * half(0.5) + half(1.0));
    Out.Store<int16_t2>(272, int16_t2(Sum, I.x * int16_t(3)));
    Out.Store<uint16_t>(276, uint16_t(U << 4));
    Out.Store<uint16_t>(278, uint16_t(Sum < 0));
    Out.Store(280, f32tof16(asfloat(Out.Load(16))));
    Out.Store(284, asuint(f16tof32(Out.Load(20))));
  }
  // Neighbouring lanes store halves of the same dword.
  Out.Store<half>(288 + 2 * T, H[T] * half(T + 1));
}
#endif

//===----------------------------------------------------------------------===//
// sm62-min-precision: min16 types, computed at 16 or 32 bits.
//===----------------------------------------------------------------------===//

[numthreads(1, 1, 1)] void MinCS() {
  min16float4 A = (min16float4)asfloat(Out.Load4(0));
  min16int2 B = (min16int2)asint(Out.Load2(16));
  min16uint C = (min16uint)Out.Load(24);
  min16float Big = (min16float)asfloat(Out.Load(28));
  Out.Store4(256, asuint((float4)(A * A + A)));
  Out.Store2(272, asuint((int2)(B * min16int(3))));
  Out.Store(280, (uint)(C >> 2));
  // Infinity at 16 bits, 1024 at 32 bits.
  precise min16float Square = Big * Big;
  Out.Store(284, asuint((float)(Square / Big)));
}

//===----------------------------------------------------------------------===//
// sm62-denorm: the -denorm modes for 32-bit floats.
//===----------------------------------------------------------------------===//

void denormBody() {
  float D = asfloat(Out.Load(0));
  float One = asfloat(Out.Load(4));
  Out.Store(256, asuint(D * One));
  Out.Store(260, asuint(D + D));
  Out.Store(264, asuint(D * 65536.0 * One));
}

[numthreads(1, 1, 1)] void PreserveCS() { denormBody(); }

[numthreads(1, 1, 1)] void FtzCS() { denormBody(); }

[numthreads(1, 1, 1)] void AnyCS() { denormBody(); }

//===----------------------------------------------------------------------===//
// sm60-int64-double: 64-bit integer and double-precision operations.
//===----------------------------------------------------------------------===//

[numthreads(1, 1, 1)] void WideCS() {
  uint64_t A = Out.Load<uint64_t>(0);
  uint64_t B = Out.Load<uint64_t>(8);
  int64_t S = Out.Load<int64_t>(16);
  double X = Out.Load<double>(24);
  double Y = Out.Load<double>(32);
  Out.Store<uint64_t>(256, A + B);
  Out.Store<uint64_t>(264, A * B);
  Out.Store<uint64_t>(272, A >> 7);
  Out.Store<int64_t>(280, S >> 3);
  Out.Store<uint64_t>(288, A / B);
  Out.Store<uint64_t>(296, A % B);
  Out.Store(304, countbits(A));
  Out.Store(308, firstbithigh(A));
  Out.Store(312, uint(A < B) | uint(S < 0) << 1);
  Out.Store(316, uint(int(X)));
  Out.Store<double>(320, X * Y + X);
  Out.Store<double>(328, X / Y);
  Out.Store<double>(336, fma(X, Y, X));
  Out.Store<double>(344, (double)S);
  Out.Store<double>(352, min(X, Y));
  Out.Store<double>(360, (double)A);
  uint Lo, Hi;
  asuint(Y, Lo, Hi);
  Out.Store2(368, uint2(Lo, Hi));
  Out.Store<int64_t>(376, (int64_t)Y - S);
  Out.Store<double>(384, asdouble(Lo, Hi ^ 0x80000000u));
}

//===----------------------------------------------------------------------===//
// sm64-dot: dot4add and dot2add, with values that differ per lane.
//===----------------------------------------------------------------------===//

#if __HLSL_ENABLE_16_BIT
[numthreads(4, 1, 1)] void HalfDotCS(uint T : SV_DispatchThreadID) {
  uint A = Out.Load(T * 4);
  uint B = Out.Load(16 + T * 4);
  int Acc = asint(Out.Load(32 + T * 4));
  half2 HA = Out.Load<half2>(48 + T * 4);
  half2 HB = Out.Load<half2>(64 + T * 4);
  Out.Store(256 + T * 4, asuint(dot4add_i8packed(A, B, Acc)));
  Out.Store(272 + T * 4, dot4add_u8packed(A, B, uint(Acc)));
  Out.Store(288 + T * 4, asuint(dot2add(HA, HB, float(Acc))));
}
#endif

//===----------------------------------------------------------------------===//
// sm65-wave-match: WaveMatch and the WaveMultiPrefix operations.
//===----------------------------------------------------------------------===//

[numthreads(16, 1, 1)] void WaveCS(uint T : SV_GroupIndex) {
  uint Key = Out.Load(T * 4);
  uint V = Out.Load(64 + T * 4);
  uint Base = 256 + T * 64;
  uint4 M = WaveMatch(Key);
  Out.Store4(Base, M);
  Out.Store(Base + 16, WaveMultiPrefixSum(V, M));
  Out.Store(Base + 20, WaveMultiPrefixProduct(V, M));
  Out.Store(Base + 24, WaveMultiPrefixCountBits((V & 1) != 0, M));
  Out.Store(Base + 28, WaveMultiPrefixBitAnd(V, M));
  Out.Store(Base + 32, WaveMultiPrefixBitOr(V, M));
  Out.Store(Base + 36, WaveMultiPrefixBitXor(V, M));
  Out.Store(Base + 40, WaveGetLaneIndex() | WaveGetLaneCount() << 8);
  Out.Store(Base + 44, asuint(WaveMultiPrefixSum(float(V), M)));
  // Inactive lanes take no part in the match or the prefix.
  if (Key != 2) {
    uint4 Part = WaveMatch(V & 3);
    Out.Store(Base + 48, Part.x);
    Out.Store(Base + 52, WaveMultiPrefixSum(V, Part));
  }
}

//===----------------------------------------------------------------------===//
// sm65-refusals: mesh, amplification, DXR, inline ray tracing and sampler
// feedback, which stock WARP accepts and FeMe refuses until W4 slices 5 and
// 6 and W5.
//===----------------------------------------------------------------------===//

struct MeshVertex {
  float4 Pos : SV_Position;
};

[outputtopology("triangle")] [numthreads(1, 1, 1)] void MeshMS(
    out vertices MeshVertex Verts[3], out indices uint3 Tris[1]) {
  SetMeshOutputCounts(3, 1);
  Verts[0].Pos = float4(-1, 1, 0.5, 1);
  Verts[1].Pos = float4(1, 1, 0.5, 1);
  Verts[2].Pos = float4(-1, -1, 0.5, 1);
  Tris[0] = uint3(0, 1, 2);
}

struct AmpPayload {
  uint X;
};

groupshared AmpPayload Payload;

[numthreads(1, 1, 1)] void AmpAS() {
  Payload.X = 1;
  DispatchMesh(1, 1, 1, Payload);
}

// The mesh stage paired with AmpAS reads its payload.
[outputtopology("triangle")] [numthreads(1, 1, 1)] void PayloadMS(
    in payload AmpPayload In, out vertices MeshVertex Verts[3],
    out indices uint3 Tris[1]) {
  SetMeshOutputCounts(3, 1);
  float X = float(In.X);
  Verts[0].Pos = float4(-X, X, 0.5, 1);
  Verts[1].Pos = float4(X, X, 0.5, 1);
  Verts[2].Pos = float4(-X, -X, 0.5, 1);
  Tris[0] = uint3(0, 1, 2);
}

RaytracingAccelerationStructure Scene : register(t0);

[numthreads(1, 1, 1)] void RayQueryCS() {
  RayQuery<RAY_FLAG_NONE> Query;
  RayDesc Ray = {float3(0, 0, 0), 0.0, float3(0, 0, 1), 1.0};
  Query.TraceRayInline(Scene, RAY_FLAG_NONE, 0xff, Ray);
  Query.Proceed();
  Out.Store(0, Query.CommittedStatus());
}

FeedbackTexture2D<SAMPLER_FEEDBACK_MIN_MIP> Feedback : register(u1);
Texture2D<float4> FeedbackSource : register(t1);
SamplerState FeedbackSampler : register(s0);

void FeedbackPS(float4 P : SV_Position) {
  Feedback.WriteSamplerFeedback(FeedbackSource, FeedbackSampler,
                                float2(0.5, 0.5));
}

#else
// RayLIB compiles as lib_6_3 with LIB defined.
[shader("raygeneration")] void RayGen() { Out.Store(0, 1); }
#endif
