// Raster-feature fixtures for the --graphics-pipeline depth-bounds, rov,
// stencil-ref, view-instancing, vrs and conservative-raster modes. Positions are target
// pixel coordinates of a 32x32 viewport plus a clip-space z; colors pass
// through.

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
