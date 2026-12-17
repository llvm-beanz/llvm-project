// W4 scenes of the off-screen rendering corpus for --graphics-corpus, built
// at shader model 6.5. As in GraphicsCorpus.hlsl, positions are pixel
// coordinates of a 64x64 target and every color reaching an output is flat
// or derived from SV_Position, so the hashes compare exactly with the ones
// captured from stock WARP.

cbuffer Params : register(b0) { uint4 Param; };
Texture2D<float4> Tex0 : register(t0);
Texture2DMS<float> DepthMS : register(t1);
RasterizerOrderedTexture2D<uint> Order : register(u0);
SamplerState PointWrap : register(s0);

float4 unpack(uint C) {
  return float4(C & 255, (C >> 8) & 255, (C >> 16) & 255, C >> 24) / 255.0;
}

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

// The flat color with red and green replaced by the shading position, in
// half pixels, so the image records where each (coarse) pixel was shaded.
float4 PlacePS(FlatOut In) : SV_Target {
  uint2 Half = uint2(In.Pos.xy * 2.0);
  return float4((Half.x & 31) / 31.0, (Half.y & 31) / 31.0, In.Color.b, 1.0);
}

// conservative: the flat color, halved where a pixel is only partly
// covered.
float4 InnerPS(FlatOut In, uint Inner : SV_InnerCoverage) : SV_Target {
  return float4(In.Color.rgb * (Inner ? 1.0 : 0.5), 1.0);
}

// A full-target quad from SV_VertexID, colored by the root constant.
FlatOut FullVS(uint Id : SV_VertexID) {
  FlatOut Out;
  float2 P = float2((Id & 1) ? 64.0 : 0.0, (Id & 2) ? 64.0 : 0.0);
  Out.Pos = float4(toClip(P), 0.5, 1.0);
  Out.Color = unpack(Param.x);
  return Out;
}

// view-instancing: view V moves the geometry right by 6V pixels and swaps
// the color channels.
FlatOut ViewVS(float2 P : POSITION, float Z : DEPTH, float4 Color : COLOR,
               uint View : SV_ViewID) {
  FlatOut Out;
  Out.Pos = float4(toClip(P + float2(View * 6.0, 0)), Z, 1.0);
  Out.Color = View ? Color.brga : Color;
  return Out;
}

// rov: each pixel folds the draw-order id of every primitive covering it
// into a non-commutative hash, so the result depends on the order in which
// the overlapping primitives were shaded.
void RovPS(FlatOut In) {
  uint2 P = uint2(In.Pos.xy);
  uint Id = uint(In.Color.r * 255.0 + 0.5);
  Order[P] = Order[P] * 31 + Id;
}

// per-sample depth: the four samples of the conservative MSAA depth.
float4 SamplesPS(FlatOut In) : SV_Target {
  int2 P = int2(In.Pos.xy);
  return float4(DepthMS.Load(P, 0), DepthMS.Load(P, 1), DepthMS.Load(P, 2),
                DepthMS.Load(P, 3));
}

// tiled: a 256x128 reserved texture, its second 128x128 tile left unmapped,
// sampled at texel centers so each pixel reads texel (4x + 1, 2y).
float4 TiledPS(FlatOut In) : SV_Target {
  float2 Texel = floor(In.Pos.xy) * float2(4, 2) + float2(1.5, 0.5);
  return Tex0.Sample(PointWrap, Texel / float2(256, 128));
}

// mesh: two amplification groups each launch two mesh groups through a
// payload; mesh group G of AS group A draws a skewed quad in cell
// 2A + (G xor A), so the second group fills its cells in reverse, with
// per-primitive colors.
struct CellPayload {
  uint Cells[2];
};

groupshared CellPayload Cells;

[numthreads(2, 1, 1)] void CellAS(uint T : SV_GroupThreadID,
                                  uint3 G : SV_GroupID) {
  Cells.Cells[T] = G.x * 2 + (T ^ G.x);
  GroupMemoryBarrierWithGroupSync();
  DispatchMesh(2, 1, 1, Cells);
}

struct MeshVertex {
  float4 Pos : SV_Position;
};

struct MeshPrimitive {
  nointerpolation float4 Color : COLOR;
};

[outputtopology("triangle")] [numthreads(4, 1, 1)] void CellMS(
    uint T : SV_GroupThreadID, uint3 G : SV_GroupID,
    in payload CellPayload In, out vertices MeshVertex Verts[4],
    out indices uint3 Tris[2], out primitives MeshPrimitive Prims[2]) {
  SetMeshOutputCounts(4, 2);
  uint Cell = In.Cells[G.x];
  float2 Origin = float2((Cell & 1) * 32 + 3, (Cell >> 1) * 32 + 3);
  float2 Corner = float2(T & 1, T >> 1) * 24;
  if (T == 3)
    Corner += float2(Cell * 2 + 1, Cell + 2);
  Verts[T].Pos = float4(toClip(Origin + Corner), 0.5, 1.0);
  if (T < 2) {
    Tris[T] = T ? uint3(1, 3, 2) : uint3(0, 1, 2);
    Prims[T].Color =
        float4((Cell + 1) / 4.0, T ? 1.0 : 0.25, (G.x + 1) / 2.0, 1.0);
  }
}

float4 CellPS(float4 Pos : SV_Position, nointerpolation float4 Color : COLOR)
    : SV_Target {
  return float4(Color.rgb * (0.5 + 0.5 * (uint(Pos.x + Pos.y) & 1)), 1.0);
}
