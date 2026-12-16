// Off-screen rendering corpus for --graphics-corpus. Each scene combines
// several pipeline features; the probe hashes every output and compares the
// hashes with the ones captured from stock WARP. Vertex positions are pixel
// coordinates of a 64x64 target, so the conversion to clip space is exact.
// Colors that reach a target are flat (nointerpolation) and textures are
// sampled at coordinates derived from SV_Position, away from texel edges, so
// every output is exact: attribute interpolation rounds differently from
// stock by up to one unit, and -graphics-interpolation already checks it
// with a tolerance.

cbuffer Params : register(b0) { uint4 Param; };
cbuffer Scene : register(b1) { float4 Scale; };
Texture2D<float4> Tex0 : register(t0);
Texture2D<float4> Tex1 : register(t1);
Texture2D<float4> Tex2 : register(t2);
SamplerState PointWrap : register(s0);

float4 unpack(uint C) {
  return float4(C & 255, (C >> 8) & 255, (C >> 16) & 255, C >> 24) / 255.0;
}

float2 toClip(float2 P) { return float2(P.x / 32.0 - 1.0, 1.0 - P.y / 32.0); }

// textured-mesh: perspective-projected, depth-tested and blended texturing
// through a root CBV transform.
struct MeshOut {
  float4 Pos : SV_Position;
  float2 UV : TEXCOORD;
  nointerpolation float4 Color : COLOR;
};

MeshOut MeshVS(float2 P : POSITION, float Z : DEPTH, float W : WEIGHT,
               float2 UV : TEXCOORD, float4 Color : COLOR) {
  MeshOut Out;
  float2 C = P * Scale.xy + Scale.zw;
  Out.Pos = float4(C * W, Z * W, W);
  Out.UV = UV;
  Out.Color = Color;
  return Out;
}

float4 MeshPS(MeshOut In) : SV_Target {
  // An 8x8 texture repeated every 32 pixels: four pixels per texel, each
  // sampled at least an eighth of a texel from its edges.
  float2 UV = (floor(In.Pos.xy) + 0.5) / 32.0;
  return Tex0.Sample(PointWrap, UV) * In.Color;
}

// Shared by msaa-resolve, stencil-mask and indirect-draw.
struct ColorOut {
  float4 Pos : SV_Position;
  float4 Color : COLOR;
};

ColorOut ColorVS(float2 P : POSITION, float Z : DEPTH, float4 Color : COLOR) {
  ColorOut Out;
  Out.Pos = float4(toClip(P), Z, 1.0);
  Out.Color = Color;
  return Out;
}

float4 ColorPS(ColorOut In) : SV_Target { return In.Color; }

// Shared by tessellation and instancing.
struct FlatOut {
  float4 Pos : SV_Position;
  nointerpolation float4 Color : COLOR;
};

float4 FlatPS(FlatOut In) : SV_Target { return In.Color; }

// The vertex color modulated by the root constant color.
float4 TintPS(ColorOut In) : SV_Target { return In.Color * unpack(Param.x); }

// A full-target quad from SV_VertexID, colored by the root constant.
ColorOut FullVS(uint Id : SV_VertexID) {
  ColorOut Out;
  float2 P = float2((Id & 1) ? 64.0 : 0.0, (Id & 2) ? 64.0 : 0.0);
  Out.Pos = float4(toClip(P), 0.5, 1.0);
  Out.Color = unpack(Param.x);
  return Out;
}

// gs-stream-output: points expand to sprites that are both streamed out and
// rasterized.
struct PointIn {
  float2 Center : CENTER;
  float Size : SIZE;
  float4 Color : COLOR;
};

struct SpriteOut {
  float4 Pos : SV_Position;
  float4 Color : COLOR;
  float2 UV : TEXCOORD;
};

PointIn PointVS(PointIn In) { return In; }

[maxvertexcount(4)]
void SpriteGS(point PointIn In[1], inout TriangleStream<SpriteOut> Stream) {
  for (uint I = 0; I < 4; ++I) {
    float2 Corner = float2(I & 1, I >> 1);
    SpriteOut Out;
    float2 P = In[0].Center + (Corner * 2.0 - 1.0) * In[0].Size;
    Out.Pos = float4(toClip(P), 0.5, 1.0);
    Out.Color = In[0].Color;
    Out.UV = Corner;
    Stream.Append(Out);
  }
}

float4 SpritePS(SpriteOut In) : SV_Target {
  return float4(In.Color.rgb * In.UV.x, In.UV.y);
}

// tessellation: fractional-odd quad patches, solid and wireframe.
struct ControlPoint {
  float2 P : POSITION;
};

struct QuadConstants {
  float Edges[4] : SV_TessFactor;
  float Inside[2] : SV_InsideTessFactor;
};

ControlPoint PatchVS(ControlPoint In) { return In; }

QuadConstants QuadConstantsHS(InputPatch<ControlPoint, 4> Patch,
                              uint Id : SV_PrimitiveID) {
  QuadConstants Out;
  Out.Edges[0] = 3.5 + Id;
  Out.Edges[1] = 2.25;
  Out.Edges[2] = 5.0;
  Out.Edges[3] = 4.0 - Id;
  Out.Inside[0] = 3.0;
  Out.Inside[1] = 4.5 + Id;
  return Out;
}

[domain("quad")]
[partitioning("fractional_odd")]
[outputtopology("triangle_cw")]
[outputcontrolpoints(4)]
[patchconstantfunc("QuadConstantsHS")]
ControlPoint QuadHS(InputPatch<ControlPoint, 4> Patch,
                    uint I : SV_OutputControlPointID) {
  return Patch[I];
}

[domain("quad")]
FlatOut QuadDS(QuadConstants Constants, float2 UV : SV_DomainLocation,
                const OutputPatch<ControlPoint, 4> Patch) {
  float2 Top = Patch[0].P + (Patch[1].P - Patch[0].P) * UV.x;
  float2 Bottom = Patch[2].P + (Patch[3].P - Patch[2].P) * UV.x;
  FlatOut Out;
  Out.Pos = float4(toClip(Top + (Bottom - Top) * UV.y), 0.5, 1.0);
  Out.Color = float4(UV, 1.0 - UV.x, 1.0);
  return Out;
}

float4 WirePS(FlatOut In) : SV_Target { return float4(1, 1, 1, 1); }

// instancing: per-vertex, per-instance and every-other-instance slots with
// mixed vertex formats.
FlatOut InstanceVS(float2 Local : POSITION, float4 Color : COLOR,
                    float2 Offset : OFFSET, float4 Tint : TINT,
                    uint Size : SIZE) {
  FlatOut Out;
  Out.Pos = float4(Offset + Local * float(Size) / 32.0, 0.5, 1.0);
  Out.Color = Color * Tint;
  return Out;
}

// deferred: a G-buffer pass into three targets, then a lighting pass that
// loads them.
struct GBufferIn {
  float4 Pos : SV_Position;
  nointerpolation float3 Normal : NORMAL;
  nointerpolation float4 Albedo : COLOR;
  nointerpolation float Z : DEPTH;
};

struct GBufferOut {
  float4 Albedo : SV_Target0;
  float4 Normal : SV_Target1;
  float Material : SV_Target2;
};

GBufferIn GBufferVS(float2 P : POSITION, float Z : DEPTH, float3 N : NORMAL,
                    float4 Albedo : COLOR) {
  GBufferIn Out;
  Out.Pos = float4(toClip(P), Z, 1.0);
  Out.Normal = N;
  Out.Albedo = Albedo;
  Out.Z = Z;
  return Out;
}

GBufferOut GBufferPS(GBufferIn In) {
  GBufferOut Out;
  Out.Albedo = In.Albedo;
  Out.Normal = float4(In.Normal, In.Z);
  Out.Material = float(Param.x);
  return Out;
}

float4 LightPS(ColorOut In) : SV_Target {
  int3 Texel = int3(In.Pos.xy, 0);
  float4 Albedo = Tex0.Load(Texel);
  float4 Normal = Tex1.Load(Texel);
  float Material = Tex2.Load(Texel).x;
  float Diffuse = saturate(Normal.x * 0.48 + Normal.y * 0.6 + Normal.z * 0.64);
  float3 Lit = Albedo.rgb * (0.25 + 0.75 * Diffuse);
  if (Material == 2.0)
    Lit *= float3(1.0, 0.5, 0.25);
  else if (Material == 0.0)
    Lit = float3(0.05, 0.1, 0.2);
  return float4(Lit, 1.0 - Normal.w);
}
