// Raster-feature fixtures for the --graphics-pipeline depth-bounds, rov,
// stencil-ref, view-instancing, vrs and conservative modes. Positions are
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
