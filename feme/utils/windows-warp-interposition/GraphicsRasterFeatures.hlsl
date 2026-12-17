// Raster-feature fixtures for the --graphics-pipeline depth-bounds, rov,
// stencil-ref, view-instancing, vrs and conservative modes, and the W4 A8 to
// A13 and G7 modes (stencil-faces, triangle-fan, dynamic-state,
// narrow-lines, sampler-flags, guarantees and castable-formats). Positions are
// target pixel coordinates of a 32x32 viewport plus a clip-space z; colors
// pass through.

struct VSIn {
  float3 Pos : POSITION;
  float4 C : COLOR;
};

struct VSOut {
  float4 Pos : SV_Position;
  float4 C : COLOR;
};

VSOut DepthVS(VSIn In) {
  VSOut Out;
  Out.Pos = float4(In.Pos.x / 16.0 - 1.0, 1.0 - In.Pos.y / 16.0, In.Pos.z, 1.0);
  Out.C = In.C;
  return Out;
}

float4 ColorPS(VSOut In) : SV_Target { return In.C; }

// rov: each primitive tags its pixels with an id in C.x and folds it into
// three rasterizer ordered views with a non-commutative update, so every
// pixel's final values encode the order its primitives were shaded in.
RasterizerOrderedByteAddressBuffer RawROV : register(u0);
RasterizerOrderedTexture2D<uint> TexROV : register(u1);
RasterizerOrderedBuffer<uint> TypedROV : register(u2);

float4 RovPS(VSOut In) : SV_Target {
  uint2 P = uint2(In.Pos.xy);
  uint Id = uint(In.C.x + 0.5);
  uint I = P.y * 32 + P.x;
  TexROV[P] = TexROV[P] * 3 + Id;
  RawROV.Store(I * 4, RawROV.Load(I * 4) * 5 + Id);
  TypedROV[I] = TypedROV[I] * 7 + Id;
  return float4(0, 1, 0, 1);
}
// stencil-ref: the stencil reference comes from C.x.
float4 StencilRefPS(VSOut In, out uint Ref : SV_StencilRef) : SV_Target {
  Ref = uint(In.C.x + 0.5);
  return float4(0, 1, 0, 1);
}

// view-instancing: every stage folds its SV_ViewID into VSView as
// VSView * 16 + id, and the pixel shader returns (VSView, its own id, the
// draw tag in C.x, 1). ViewIndexVS also writes the render-target and
// viewport array indices from C.y and C.z, which ViewIndexPS reads back.
struct ViewOut {
  float4 Pos : SV_Position;
  float4 C : COLOR;
  nointerpolation uint VSView : VSVIEW;
};

ViewOut ViewVS(VSIn In, uint View : SV_ViewID) {
  ViewOut Out;
  Out.Pos = float4(In.Pos.x / 16.0 - 1.0, 1.0 - In.Pos.y / 16.0, In.Pos.z, 1.0);
  Out.C = In.C;
  Out.VSView = View;
  return Out;
}

float4 ViewPS(ViewOut In, uint View : SV_ViewID) : SV_Target {
  return float4(In.VSView, View, In.C.x, 1);
}

struct ViewIndexOut {
  float4 Pos : SV_Position;
  float4 C : COLOR;
  nointerpolation uint VSView : VSVIEW;
  uint RT : SV_RenderTargetArrayIndex;
  uint VP : SV_ViewportArrayIndex;
};

ViewIndexOut ViewIndexVS(VSIn In, uint View : SV_ViewID) {
  ViewIndexOut Out;
  Out.Pos = float4(In.Pos.x / 16.0 - 1.0, 1.0 - In.Pos.y / 16.0, In.Pos.z, 1.0);
  Out.C = In.C;
  Out.VSView = View;
  Out.RT = uint(In.C.y + 0.5);
  Out.VP = uint(In.C.z + 0.5);
  return Out;
}

float4 ViewIndexPS(ViewIndexOut In, uint View : SV_ViewID) : SV_Target {
  return float4(In.VSView * 16 + View, In.RT, In.VP, In.C.x);
}

[maxvertexcount(3)] void ViewGS(triangle ViewOut In[3], uint View : SV_ViewID,
                                inout TriangleStream<ViewOut> Out) {
  for (uint I = 0; I < 3; ++I) {
    ViewOut V = In[I];
    V.VSView = V.VSView * 16 + View;
    Out.Append(V);
  }
}

struct ViewPatch {
  float Edge[3] : SV_TessFactor;
  float Inside : SV_InsideTessFactor;
  nointerpolation uint PatchView : PATCHVIEW;
};

ViewPatch ViewPatchConstants(InputPatch<ViewOut, 3> P,
                             uint View : SV_ViewID) {
  ViewPatch Out;
  Out.Edge[0] = Out.Edge[1] = Out.Edge[2] = 1;
  Out.Inside = 1;
  Out.PatchView = P[0].VSView * 16 + View;
  return Out;
}

[domain("tri")] [partitioning("integer")] [outputtopology("triangle_cw")]
[outputcontrolpoints(3)] [patchconstantfunc("ViewPatchConstants")]
ViewOut ViewHS(InputPatch<ViewOut, 3> P, uint I : SV_OutputControlPointID,
               uint View : SV_ViewID) {
  ViewOut Out = P[I];
  Out.VSView = View;
  return Out;
}

[domain("tri")] ViewOut ViewDS(ViewPatch K, float3 B : SV_DomainLocation,
                               const OutputPatch<ViewOut, 3> P,
                               uint View : SV_ViewID) {
  ViewOut Out;
  Out.Pos = P[0].Pos * B.x + P[1].Pos * B.y + P[2].Pos * B.z;
  Out.C = P[0].C;
  Out.VSView = (K.PatchView * 16 + P[0].VSView) * 16 + View;
  return Out;
}

// vrs: each invocation counts itself in VrsCount and ORs its coverage into
// the texel at its position. It returns the position, whether COLOR (the
// interpolated vertex position) matches it, and ddx * 16 + ddy of the
// position, which is the coarse pixel size.
RWByteAddressBuffer VrsCount : register(u0);
RWTexture2D<uint> VrsCoverage : register(u1);

float4 vrsShade(VSOut In, uint Coverage) {
  uint Old;
  VrsCount.InterlockedAdd(0, 1, Old);
  InterlockedOr(VrsCoverage[uint2(In.Pos.xy)], Coverage, Old);
  float Match =
      abs(In.C.x - In.Pos.x) + abs(In.C.y - In.Pos.y) < 0.01 ? 1.0 : 0.0;
  return float4(In.Pos.xy, Match,
                ddx_fine(In.Pos.x) * 16 + ddy_fine(In.Pos.y));
}

float4 VrsPS(VSOut In, uint Coverage : SV_Coverage) : SV_Target {
  return vrsShade(In, Coverage);
}

float4 VrsDepthPS(VSOut In, uint Coverage : SV_Coverage,
                  out float Depth : SV_Depth) : SV_Target {
  Depth = In.Pos.z;
  return vrsShade(In, Coverage);
}

// conservative: each invocation counts itself in VrsCount and ORs its
// coverage, or 1 plus its inner coverage in bit 8, into the texel at its
// position. It returns COLOR.xy, the position's z and 1 when front-facing or
// 2 otherwise, plus 4 * COLOR.z.
float4 conservativeShade(VSOut In, bool Front, uint Coverage) {
  uint Old;
  VrsCount.InterlockedAdd(0, 1, Old);
  InterlockedOr(VrsCoverage[uint2(In.Pos.xy)], Coverage, Old);
  return float4(In.C.xy, In.Pos.z, (Front ? 1 : 2) + 4 * In.C.z);
}

float4 ConservativePS(VSOut In, bool Front : SV_IsFrontFace,
                      uint Coverage : SV_Coverage) : SV_Target {
  return conservativeShade(In, Front, Coverage);
}

float4 InnerCoveragePS(VSOut In, bool Front : SV_IsFrontFace,
                       uint Inner : SV_InnerCoverage) : SV_Target {
  return conservativeShade(In, Front, 1 | (Inner & 1) << 8);
}

// triangle-fan and dynamic-state: every pixel takes the provoking vertex's
// color.
struct FlatOut {
  float4 Pos : SV_Position;
  nointerpolation float4 C : COLOR;
};

FlatOut FlatVS(VSIn In) {
  FlatOut Out;
  Out.Pos = float4(In.Pos.x / 16.0 - 1.0, 1.0 - In.Pos.y / 16.0, In.Pos.z, 1.0);
  Out.C = In.C;
  return Out;
}

float4 FlatPS(FlatOut In) : SV_Target { return In.C; }

// guarantees: two render targets; the second takes twice the color.
struct TwoTargets {
  float4 A : SV_Target0;
  float4 B : SV_Target1;
};

TwoTargets TwoTargetPS(VSOut In) {
  TwoTargets Out;
  Out.A = In.C;
  Out.B = In.C * 2;
  return Out;
}

// sampler-flags, guarantees and castable-formats compute fixtures. Results
// go to VrsCount (u0); Coords holds the coordinates or gradients.
Texture2D<float> FloatTex : register(t0);
Texture2D<uint4> UintTex : register(t1);
Texture2D<float> MipTex : register(t2);
ByteAddressBuffer Coords : register(t3);
Texture2D<float> CastSRV : register(t4);
SamplerState S0 : register(s0);
SamplerState S1 : register(s1);
SamplerState S2 : register(s2);

// Eight coordinates through S0 and S1, then four out-of-range gathers and an
// in-range gather through S2.
[numthreads(1, 1, 1)] void SamplerCS() {
  for (uint I = 0; I < 8; ++I) {
    float2 C = asfloat(Coords.Load2(I * 8));
    VrsCount.Store(I * 4, asuint(FloatTex.SampleLevel(S0, C, 0)));
    VrsCount.Store(32 + I * 4, asuint(FloatTex.SampleLevel(S1, C, 0)));
  }
  VrsCount.Store4(64, UintTex.GatherRed(S2, float2(2.5, 2.5)));
  VrsCount.Store4(80, UintTex.GatherGreen(S2, float2(-1.5, 0.5)));
  VrsCount.Store4(96, UintTex.GatherBlue(S2, float2(0.5, 3.5)));
  VrsCount.Store4(112, UintTex.GatherAlpha(S2, float2(2.5, -2.5)));
  VrsCount.Store4(128, UintTex.GatherRed(S2, float2(0.5, 0.5)));
}

// One point sample through S0 per thread.
[numthreads(64, 1, 1)] void PointCS(uint I : SV_DispatchThreadID) {
  float2 C = asfloat(Coords.Load2(I * 8));
  VrsCount.Store(I * 4, asuint(FloatTex.SampleLevel(S0, C, 0)));
}

// Eight gradient samples of MipTex through S0.
[numthreads(1, 1, 1)] void AnisoCS() {
  for (uint I = 0; I < 8; ++I) {
    float4 G = asfloat(Coords.Load4(I * 16));
    VrsCount.Store(I * 4,
                   asuint(MipTex.SampleGrad(S0, float2(0.5, 0.5), G.xy, G.zw)));
  }
}

// castable-formats: writes through an R32_UINT cast of the texture and reads
// back through an R32_FLOAT cast.
[numthreads(4, 4, 1)] void CastWriteCS(uint2 P : SV_DispatchThreadID) {
  VrsCoverage[P] = 0x40000000u + (P.y * 4 + P.x) * 0x00012345u;
}

[numthreads(4, 4, 1)] void CastReadCS(uint2 P : SV_DispatchThreadID) {
  VrsCount.Store((P.y * 4 + P.x) * 4, asuint(CastSRV[P]));
}

// castable-formats: writes BC1 blocks through an R32G32_UINT cast of a
// block-compressed texture, one texel per block, then loads them through the
// BC1 view. Equal endpoints and zero indices decode every texel of a block to
// its first endpoint.
RWTexture2D<uint2> BlockUAV : register(u1);
Texture2D<float4> BlockSRV : register(t4);

[numthreads(2, 2, 1)] void BlockWriteCS(uint2 P : SV_DispatchThreadID) {
  static const uint Endpoints[4] = {0xf800u, 0x07e0u, 0x001fu, 0xffffu};
  uint E = Endpoints[P.y * 2 + P.x];
  BlockUAV[P] = uint2(E | E << 16, 0);
}

[numthreads(8, 8, 1)] void BlockReadCS(uint2 P : SV_DispatchThreadID) {
  uint4 C = uint4(round(saturate(BlockSRV[P]) * 255));
  VrsCount.Store((P.y * 8 + P.x) * 4, C.r | C.g << 8 | C.b << 16 | C.a << 24);
}
// null-buffer-views: zero-element null buffer views read zero, report zero
// elements, and drop writes.
Buffer<uint4> NullTypedSRV : register(t0);
StructuredBuffer<uint> NullStructSRV : register(t1);
RWBuffer<uint> NullTypedUAV : register(u1);

[numthreads(1, 1, 1)] void NullViewsCS() {
  uint Typed, Structs, Stride, Raw, UAV;
  NullTypedSRV.GetDimensions(Typed);
  NullStructSRV.GetDimensions(Structs, Stride);
  Coords.GetDimensions(Raw);
  NullTypedUAV.GetDimensions(UAV);
  NullTypedUAV[0] = 7;
  VrsCount.Store4(0, NullTypedSRV[0]);
  VrsCount.Store4(16, uint4(NullStructSRV[0], Coords.Load(0), NullTypedUAV[0],
                            0x600du));
  VrsCount.Store4(32, uint4(Typed, Structs, Raw, UAV));
}