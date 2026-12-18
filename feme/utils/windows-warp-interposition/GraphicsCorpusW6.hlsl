// W6 scenes of the off-screen rendering corpus for --graphics-corpus, built
// at shader model 6.8 against the W6 root, which indexes the descriptor heaps
// directly. As in GraphicsCorpusW4.hlsl, positions are pixel coordinates of a
// 64x64 target and every value reaching an output is flat, integral or
// derived from SV_Position, so the hashes compare exactly with the ones
// captured from stock WARP.

cbuffer Params : register(b0) { uint4 Param; };
Texture2D<uint> Albedo : register(t0);  // R32_UINT view of an RGBA8 target.
Texture2D<uint> Ids : register(t1);
Texture2D<float> Shadow : register(t2);
Texture2D<float4> Mips : register(t3);
RWTexture2D<uint> Filtered : register(u0); // R32_UINT view of RGBA8.
RWTexture2D<uint64_t> Visibility : register(u1);
RWByteAddressBuffer Counts : register(u2);
RWTexture2DMS<float4, 4> Samples : register(u3);
SamplerState PointWrap : register(s0);
SamplerComparisonState ShadowCmp : register(s1); // Point, LESS_EQUAL.

float4 unpack(uint C) {
  return float4(C & 255, (C >> 8) & 255, (C >> 16) & 255, C >> 24) / 255.0;
}

uint byteOf(float V) { return uint(V * 255.0 + 0.5); }

float2 toClip(float2 P) { return float2(P.x / 32.0 - 1.0, 1.0 - P.y / 32.0); }

struct FlatOut {
  float4 Pos : SV_Position;
  nointerpolation float4 Color : COLOR;
};

// Vertices in pixels with a per-vertex depth and a flat color.
FlatOut FlatVS(float2 P : POSITION, float Z : DEPTH, float4 Color : COLOR) {
  FlatOut Out;
  Out.Pos = float4(toClip(P), Z, 1.0);
  Out.Color = Color;
  return Out;
}

float4 FlatPS(FlatOut In) : SV_Target { return In.Color; }

// A full-target quad from SV_VertexID, colored by the root constant.
FlatOut FullVS(uint Id : SV_VertexID) {
  FlatOut Out;
  float2 P = float2((Id & 1) ? 64.0 : 0.0, (Id & 2) ? 64.0 : 0.0);
  Out.Pos = float4(toClip(P), 0.5, 1.0);
  Out.Color = unpack(Param.x);
  return Out;
}

//===----------------------------------------------------------------------===//
// display-formats: the presentation formats as off-screen render targets. An
// SRGB view of an RGBA8 target, BGRA8, RGB10A2 and an RGBA16F target with
// values outside [0, 1].
//===----------------------------------------------------------------------===//

struct DisplayTargets {
  float4 Srgb : SV_Target0;
  float4 Bgra : SV_Target1;
  float4 Rgb10 : SV_Target2;
  float4 Half : SV_Target3;
};

DisplayTargets DisplayPS(FlatOut In) {
  DisplayTargets Out;
  // Pixel-center ramps (k / 63) so the encodings see many values.
  Out.Srgb = float4(In.Color.r, (In.Pos.x - 0.5) / 63.0, In.Color.ba);
  Out.Bgra = float4(In.Color.g, (In.Pos.y - 0.5) / 63.0, In.Color.ra);
  Out.Rgb10 = float4(In.Color.rgb, (In.Pos.x + In.Pos.y) / 129.0);
  Out.Half = float4(In.Color.rgb * 4.0 - 1.5, In.Pos.x - 32.0);
  return Out;
}

//===----------------------------------------------------------------------===//
// layout-deferred: a G-buffer pass into layout-created targets (an SRGB view
// of an RGBA8 albedo and an R32_UINT id target packed with pack_clamp_u8),
// then a compute filter that reads the albedo through a relaxed-cast R32_UINT
// view, shares a tile through groupshared memory and the UAV across
// group-synchronizing barriers, and writes an RGBA8 texture through an
// R32_UINT view.
//===----------------------------------------------------------------------===//

struct GBuffer {
  float4 Albedo : SV_Target0;
  uint Id : SV_Target1;
};

GBuffer GBufferPS(FlatOut In) {
  GBuffer Out;
  Out.Albedo = In.Color;
  int2 P = int2(In.Pos.xy);
  Out.Id = pack_clamp_u8(int4(P.x * 5 - 40, P.y - 8, byteOf(In.Color.b) * 2,
                              int(In.Pos.z * 100.0) - 60));
  return Out;
}

groupshared uint Tile[64];

[WaveSize(4, 16)][numthreads(8, 8, 1)] void FilterCS(
    uint3 Id : SV_DispatchThreadID, uint I : SV_GroupIndex) {
  Tile[I] = Albedo[Id.xy];
  Barrier(GROUP_SHARED_MEMORY, GROUP_SYNC | GROUP_SCOPE);
  uint4 Sum = unpack_u8u32(Tile[I]) * 4;
  Sum += unpack_u8u32(Tile[I ^ 1]);
  Sum += unpack_u8u32(Tile[I ^ 8]);
  Sum += unpack_u8u32(Tile[(I + 9) & 63]);
  Sum += unpack_u8u32(Tile[(I + 55) & 63]);
  uint4 IdBytes = unpack_u8u32(Ids[Id.xy]);
  Filtered[Id.xy] = pack_u8((Sum / 8) ^ (IdBytes & 15));
  Barrier(UAV_MEMORY, GROUP_SYNC | GROUP_SCOPE);
  uint2 Mirror = (Id.xy & ~7u) + (7 - (Id.xy & 7u));
  uint Other = Filtered[Mirror];
  Barrier(Filtered, GROUP_SYNC | DEVICE_SCOPE);
  uint4 Mixed = (unpack_u8u32(Filtered[Id.xy]) + unpack_u8u32(Other)) / 2;
  Barrier(UAV_MEMORY, GROUP_SYNC | GROUP_SCOPE);
  Filtered[Id.xy] = pack_u8(uint4(Mixed.rgb, WaveGetLaneCount() * 16));
}

//===----------------------------------------------------------------------===//
// heap-materials: every pixel picks its texture and sampler from the
// descriptor heaps by a non-uniform material index, gathers raw texels with
// a dynamic offset outside [-8, 7], and marks quads where the material's
// texture is only partly bright (QuadAny and QuadAll) or that hold helper
// lanes (IsHelperLane).
//===----------------------------------------------------------------------===//

float4 MaterialPS(FlatOut In) : SV_Target {
  uint Mat = byteOf(In.Color.a) & 3;
  Texture2D<float4> T = ResourceDescriptorHeap[NonUniformResourceIndex(12 + Mat)];
  SamplerState S = SamplerDescriptorHeap[NonUniformResourceIndex(Mat & 1)];
  float2 UV = In.Pos.xy / 16.0;
  float4 C = T.Sample(S, UV);
  Texture2D<uint> Raw = ResourceDescriptorHeap[16];
  int2 Offset = int2(Mat * 5 + 3, -int(Mat) * 7);
  uint4 G = Raw.GatherRaw(PointWrap, UV, Offset);
  bool Bright = C.g > 0.5;
  bool Edge = QuadAny(Bright) && !QuadAll(Bright);
  bool Helpers = QuadAny(IsHelperLane());
  return float4(C.r, ((G.x ^ G.w) & 255) / 255.0,
                Edge ? 1.0 : C.b * 0.5, Helpers ? 0.5 : 1.0);
}

//===----------------------------------------------------------------------===//
// visibility-atomics: overlapping flat-depth triangles build a visibility
// buffer with a 64-bit InterlockedMin of (depth, triangle) into a typed
// R32G32_UINT UAV, count their pixels with 64-bit raw adds and maxima, and
// record each triangle once with a float bitwise compare-store.
//===----------------------------------------------------------------------===//

float4 VisibilityPS(FlatOut In) : SV_Target {
  uint Tri = byteOf(In.Color.a);
  uint2 P = uint2(In.Pos.xy);
  uint64_t Key = (uint64_t(asuint(In.Pos.z)) << 32) | Tri;
  InterlockedMin(Visibility[P], Key);
  Counts.InterlockedAdd64(8 * Tri, (1ull << 32) | P.x);
  Counts.InterlockedMax64(128 + 8 * Tri, (uint64_t(P.y) << 40) | P.x);
  Counts.InterlockedCompareStoreFloatBitwise(256 + 4 * Tri, 0.0,
                                             float(Tri) + 0.5);
  return In.Color;
}

//===----------------------------------------------------------------------===//
// msaa-uav: a compute pass rewrites every sample of a 4x render target
// through RWTexture2DMS, rotating the channels by the sample index, before
// the target is resolved.
//===----------------------------------------------------------------------===//

[numthreads(8, 8, 1)] void SampleTintCS(uint3 Id : SV_DispatchThreadID) {
  for (uint S = 0; S < 4; ++S) {
    float4 C = Samples.sample[S][Id.xy];
    float4 R = S == 0 ? C : S == 1 ? C.gbra : S == 2 ? C.brga : 1.0 - C;
    Samples.sample[S][Id.xy] = float4(R.rgb, 1.0);
  }
}

//===----------------------------------------------------------------------===//
// shadow-start: receiver quads placed by SV_StartVertexLocation and
// SV_StartInstanceLocation compare their depth with a shadow map rendered in
// a layout-created depth target, through SampleCmpBias, SampleCmpGrad and
// SampleCmpLevel with a dynamic offset, and outline shadow edges per quad.
//===----------------------------------------------------------------------===//

struct ReceiverOut {
  float4 Pos : SV_Position;
  nointerpolation float4 Color : COLOR;
  nointerpolation float Ref : REF;
};

ReceiverOut ReceiverVS(float2 P : POSITION, float Z : DEPTH,
                       float4 Color : COLOR, uint Inst : SV_InstanceID,
                       int StartVertex : SV_StartVertexLocation,
                       uint StartInstance : SV_StartInstanceLocation) {
  ReceiverOut Out;
  float2 Cell = float2(16 * (Inst + StartInstance), 16 * (StartVertex / 4));
  Out.Pos = float4(toClip(P + Cell), 0.5, 1.0);
  Out.Color = float4(Color.rgb, (StartVertex * 16 + StartInstance) / 255.0);
  Out.Ref = Z;
  return Out;
}

float4 ReceiverPS(ReceiverOut In) : SV_Target {
  float2 UV = In.Pos.xy / 64.0;
  float A = Shadow.SampleCmpBias(ShadowCmp, UV, In.Ref, 0.5);
  float B = Shadow.SampleCmpLevel(ShadowCmp, UV, In.Ref, 0.0,
                                  int2(Param.x, Param.y));
  float C = Shadow.SampleCmpGrad(ShadowCmp, UV, In.Ref + 0.125,
                                 float2(1.0 / 64, 0), float2(0, 1.0 / 64));
  bool Lit = A > 0.5;
  bool Edge = QuadAny(Lit) && !QuadAll(Lit);
  return float4(In.Color.r * (0.5 + 0.5 * A), 0.25 + 0.75 * B,
                Edge ? 1.0 : C * 0.5, In.Color.a);
}

//===----------------------------------------------------------------------===//
// mesh-derivatives: an amplification group and a mesh group of 4x4 threads
// (2x2 quads) take derivatives and implicit-LOD samples of a mipped texture;
// each mesh thread draws a cell colored by them.
//===----------------------------------------------------------------------===//

struct DerivPayload {
  uint Levels[16];
};

groupshared DerivPayload Payload;

float2 derivUV(uint2 T) {
  // Each 2x2 quad steps 1, 2 or 4 texels of the 16x16 mip zero per thread.
  float Scale = float(1u << ((T.x >> 1) + (T.y >> 1)));
  return (float2(T) + 0.5) * Scale / 16.0;
}

[numthreads(4, 4, 1)] void DerivAS(uint2 T : SV_GroupThreadID,
                                   uint I : SV_GroupIndex) {
  float F = float(T.x * T.x + 3 * T.y * T.y);
  float4 C = Mips.Sample(PointWrap, derivUV(T).yx);
  Payload.Levels[I] = byteOf(C.r) | uint(ddx_fine(F) + 16) << 8 |
                      uint(ddy_coarse(F) + 16) << 16;
  GroupMemoryBarrierWithGroupSync();
  DispatchMesh(1, 1, 1, Payload);
}

struct CellVertex {
  float4 Pos : SV_Position;
};

struct CellPrimitive {
  nointerpolation float4 Color : COLOR;
};

[outputtopology("triangle")] [numthreads(4, 4, 1)] void DerivMS(
    uint2 T : SV_GroupThreadID, uint I : SV_GroupIndex,
    in payload DerivPayload In, out vertices CellVertex Verts[64],
    out indices uint3 Tris[32], out primitives CellPrimitive Prims[32]) {
  SetMeshOutputCounts(64, 32);
  float F = float(T.x * T.x * T.y + T.y);
  float4 C = Mips.Sample(PointWrap, derivUV(T));
  float LOD = Mips.CalculateLevelOfDetail(PointWrap, derivUV(T));
  float2 Origin = float2(T) * 16.0 + 1.0;
  for (uint V = 0; V < 4; ++V)
    Verts[4 * I + V].Pos =
        float4(toClip(Origin + float2(V & 1, V >> 1) * 14.0), 0.5, 1.0);
  Tris[2 * I] = uint3(4 * I, 4 * I + 1, 4 * I + 2);
  Tris[2 * I + 1] = uint3(4 * I + 1, 4 * I + 3, 4 * I + 2);
  uint Levels = In.Levels[I];
  float4 Color = float4(C.g, (ddx_coarse(F) + ddy_fine(F) + 16) / 64.0,
                        (Levels & 255) / 255.0,
                        (((Levels >> 8) & 255) + LOD * 16) / 255.0);
  Prims[2 * I].Color = Color;
  Prims[2 * I + 1].Color = float4(Color.rgb, ((Levels >> 16) & 255) / 255.0);
}
