//===- GraphicsMesh.hlsl - Mesh and amplification shader fixtures ---------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Fixtures for WarpGraphicsMeshProbe.cpp. Every mesh shader draws
// axis-aligned rectangles whose edges fall on pixel boundaries of a 32x32
// viewport, so the expected image follows from the D3D fill rules exactly.
// Params.Value[0] selects a colour and Params.Value[1] offsets rows; u0
// counts invocations.
//
//===----------------------------------------------------------------------===//

RWByteAddressBuffer Counters : register(u0);
cbuffer Params : register(b0) { uint4 Value; };

struct Vertex {
  float4 Pos : SV_Position;
  nointerpolation float4 Color : COLOR;
};

float4 ndc(float X, float Y) { return float4(X / 16 - 1, 1 - Y / 16, 0.5, 1); }

float4 palette(uint I) {
  return float4((I & 1) ? 1.0 : 0.25, (I & 2) ? 1.0 : 0.5, (I & 4) ? 1.0 : 0.0,
                1.0);
}

// The four corners of a rectangle, thread T of the four writing corner T.
float4 corner(uint T, float X0, float Y0, float X1, float Y1) {
  return ndc((T & 1) ? X1 : X0, (T & 2) ? Y1 : Y0);
}

float4 ColorPS(Vertex In) : SV_Target { return In.Color; }

// One 6x6 rectangle per group in an 8x8 cell grid; group (x, y) lands in
// cell (x, y + Value.y) with colour Value.x + x + y.
[outputtopology("triangle")] [numthreads(4, 1, 1)] void RectMS(
    uint T : SV_GroupThreadID, uint3 G : SV_GroupID,
    out vertices Vertex Verts[4], out indices uint3 Tris[2]) {
  SetMeshOutputCounts(4, 2);
  float X = G.x * 8 + 1, Y = (G.y + Value.y) * 8 + 1;
  Verts[T].Pos = corner(T, X, Y, X + 6, Y + 6);
  Verts[T].Color = palette(Value.x + G.x + G.y);
  if (T < 2)
    Tris[T] = T ? uint3(1, 3, 2) : uint3(0, 1, 2);
  Counters.InterlockedAdd(0, 1);
}

// Primitive order: group G draws three overlapping 12x12 squares, each
// shifted by 4 pixels, and group 1 overlaps group 0. Later primitives and
// later groups win.
[outputtopology("triangle")] [numthreads(1, 1, 1)] void OrderMS(
    uint3 G : SV_GroupID, out vertices Vertex Verts[12],
    out indices uint3 Tris[6]) {
  SetMeshOutputCounts(12, 6);
  for (uint P = 0; P < 3; ++P) {
    float X = 2 + G.x * 6 + P * 4, Y = 2 + G.x * 2 + P * 4;
    for (uint C = 0; C < 4; ++C) {
      Verts[P * 4 + C].Pos = corner(C, X, Y, X + 12, Y + 12);
      Verts[P * 4 + C].Color = palette(G.x * 3 + P + 1);
    }
    Tris[P * 2] = P * 4 + uint3(0, 1, 2);
    Tris[P * 2 + 1] = P * 4 + uint3(1, 3, 2);
  }
}

// The maximum output: 256 vertices and 128 triangles, 64 2x2 squares on a
// 4-pixel grid, written by 128 threads through groupshared colours.
groupshared float4 GridColors[64];

[outputtopology("triangle")] [numthreads(128, 1, 1)] void GridMS(
    uint T : SV_GroupThreadID, out vertices Vertex Verts[256],
    out indices uint3 Tris[128]) {
  SetMeshOutputCounts(256, 128);
  if (T < 64)
    GridColors[T] = palette(T + Value.x);
  GroupMemoryBarrierWithGroupSync();
  for (uint K = 0; K < 2; ++K) {
    uint V = T * 2 + K, Square = V / 4;
    float X = (Square % 8) * 4 + 1, Y = (Square / 8) * 4 + 1;
    Verts[V].Pos = corner(V % 4, X, Y, X + 2, Y + 2);
    Verts[V].Color = GridColors[Square];
  }
  uint Square = T / 2;
  Tris[T] = Square * 4 + ((T & 1) ? uint3(1, 3, 2) : uint3(0, 1, 2));
}

// Line output: group G draws a horizontal line through the centres of row
// 4 + 8G from x 2.5 to 20.5 and a vertical one through column 24 + 2G from
// y 2.5 + 16G to 14.5 + 16G. Each lights the pixels it leaves, so the end
// pixel stays dark.
[outputtopology("line")] [numthreads(2, 1, 1)] void LineMS(
    uint T : SV_GroupThreadID, uint3 G : SV_GroupID,
    out vertices Vertex Verts[4], out indices uint2 Lines[2]) {
  SetMeshOutputCounts(4, 2);
  float R = 4.5 + G.x * 8, C = 24.5 + G.x * 2, Y = 2.5 + G.x * 16;
  Verts[T * 2].Pos = T ? ndc(C, Y) : ndc(2.5, R);
  Verts[T * 2 + 1].Pos = T ? ndc(C, Y + 12) : ndc(20.5, R);
  Verts[T * 2].Color = palette(G.x * 2 + T + 1);
  Verts[T * 2 + 1].Color = palette(G.x * 2 + T + 1);
  Lines[T] = uint2(T * 2, T * 2 + 1);
}

//===----------------------------------------------------------------------===//
// Amplification and payloads.
//===----------------------------------------------------------------------===//

struct CellPayload {
  uint Cells[8];
};

groupshared CellPayload Cells;

// AS group R keeps the cells of row R whose bit is set in Value.x and
// launches one mesh group per kept cell; rows without cells launch nothing.
[numthreads(8, 1, 1)] void CellAS(uint T : SV_GroupThreadID,
                                  uint3 G : SV_GroupID) {
  Counters.InterlockedAdd(4, 1);
  // Each thread compacts its own cell; every thread computes the count.
  uint Mask = (Value.x >> (G.x * 8)) & 0xff;
  if ((Mask >> T) & 1)
    Cells.Cells[countbits(Mask & ((1u << T) - 1))] = G.x << 8 | T;
  GroupMemoryBarrierWithGroupSync();
  DispatchMesh(countbits(Mask), 1, 1, Cells);
}

[outputtopology("triangle")] [numthreads(4, 1, 1)] void CellMS(
    uint T : SV_GroupThreadID, uint3 G : SV_GroupID,
    in payload CellPayload In, out vertices Vertex Verts[4],
    out indices uint3 Tris[2]) {
  SetMeshOutputCounts(4, 2);
  uint Cell = In.Cells[G.x];
  float X = (Cell & 0xff) * 4 + 1, Y = (Cell >> 8) * 4 + 1;
  Verts[T].Pos = corner(T, X, Y, X + 3, Y + 3);
  Verts[T].Color = palette(Cell + (Cell >> 8));
  if (T < 2)
    Tris[T] = T ? uint3(1, 3, 2) : uint3(0, 1, 2);
  Counters.InterlockedAdd(8, 1);
}

// The 16 KiB payload limit: every word is written by the AS and checked by
// the 2x2 mesh groups, which draw green when all match and red otherwise.
struct BigPayload {
  uint Words[4096];
};

groupshared BigPayload Big;

[numthreads(128, 1, 1)] void BigAS(uint T : SV_GroupThreadID) {
  for (uint I = 0; I < 32; ++I)
    Big.Words[T * 32 + I] = (T * 32 + I) * 3 + Value.y;
  GroupMemoryBarrierWithGroupSync();
  DispatchMesh(2, 2, 1, Big);
}

groupshared uint BigBad;

[outputtopology("triangle")] [numthreads(64, 1, 1)] void BigMS(
    uint T : SV_GroupThreadID, uint3 G : SV_GroupID, in payload BigPayload In,
    out vertices Vertex Verts[4], out indices uint3 Tris[2]) {
  if (T == 0)
    BigBad = 0;
  GroupMemoryBarrierWithGroupSync();
  uint Bad = 0;
  for (uint I = 0; I < 64; ++I) {
    uint W = T * 64 + I;
    Bad |= In.Words[W] != W * 3 + Value.y;
  }
  InterlockedOr(BigBad, Bad);
  GroupMemoryBarrierWithGroupSync();
  SetMeshOutputCounts(4, 2);
  if (T < 4) {
    float X = G.x * 16 + 2, Y = G.y * 16 + 2;
    Verts[T].Pos = corner(T, X, Y, X + 12, Y + 12);
    Verts[T].Color = BigBad ? float4(1, 0, 0, 1) : float4(0, 1, 0, 1);
  }
  if (T < 2)
    Tris[T] = T ? uint3(1, 3, 2) : uint3(0, 1, 2);
}

//===----------------------------------------------------------------------===//
// Per-primitive attributes.
//===----------------------------------------------------------------------===//

struct PlainVertex {
  float4 Pos : SV_Position;
};

struct Primitive {
  uint Id : SV_PrimitiveID;
  uint Layer : SV_RenderTargetArrayIndex;
  uint Port : SV_ViewportArrayIndex;
  nointerpolation float4 Tint : TINT;
};

// Eight 8x8 squares in NDC rows of four; square S goes to array slice S & 1
// and viewport (S >> 1) & 1, with primitive IDs 100 + 2S and 101 + 2S.
[outputtopology("triangle")] [numthreads(8, 1, 1)] void AttrMS(
    uint T : SV_GroupThreadID, out vertices PlainVertex Verts[32],
    out indices uint3 Tris[16], out primitives Primitive Prims[16]) {
  SetMeshOutputCounts(32, 16);
  float X = (T % 4) * 8, Y = (T / 4) * 8 + 4;
  for (uint C = 0; C < 4; ++C)
    Verts[T * 4 + C].Pos = corner(C, X, Y, X + 6, Y + 6);
  for (uint K = 0; K < 2; ++K) {
    uint P = T * 2 + K;
    Tris[P] = T * 4 + (K ? uint3(1, 3, 2) : uint3(0, 1, 2));
    Prims[P].Id = 100 + P;
    Prims[P].Layer = T & 1;
    Prims[P].Port = (T >> 1) & 1;
    Prims[P].Tint = float4(T / 8.0, K, 0.25, 1);
  }
}

float4 AttrPS(PlainVertex In, uint Id : SV_PrimitiveID,
              nointerpolation float4 Tint : TINT) : SV_Target {
  return float4(Tint.xy, Id, 1);
}

// SV_ViewID in the mesh stage: view V moves the square right by 8V pixels
// and colours it from the view.
[outputtopology("triangle")] [numthreads(4, 1, 1)] void ViewMS(
    uint T : SV_GroupThreadID, uint View : SV_ViewID,
    out vertices Vertex Verts[4], out indices uint3 Tris[2]) {
  SetMeshOutputCounts(4, 2);
  float X = 4 + View * 8;
  Verts[T].Pos = corner(T, X, 4, X + 6, 20);
  Verts[T].Color = palette(View + 1);
  if (T < 2)
    Tris[T] = T ? uint3(1, 3, 2) : uint3(0, 1, 2);
}

//===----------------------------------------------------------------------===//
// Culling, empty output and out-of-range indices.
//===----------------------------------------------------------------------===//

struct CullPrimitive {
  bool Cull : SV_CullPrimitive;
};

// Four 6x6 squares in a row; the squares whose bit is set in Value.x are
// culled.
[outputtopology("triangle")] [numthreads(4, 1, 1)] void CullMS(
    uint T : SV_GroupThreadID, out vertices Vertex Verts[16],
    out indices uint3 Tris[8], out primitives CullPrimitive Prims[8]) {
  SetMeshOutputCounts(16, 8);
  float X = T * 8 + 1;
  for (uint C = 0; C < 4; ++C) {
    Verts[T * 4 + C].Pos = corner(C, X, 9, X + 6, 15);
    Verts[T * 4 + C].Color = palette(T + 1);
  }
  for (uint K = 0; K < 2; ++K) {
    Tris[T * 2 + K] = T * 4 + (K ? uint3(1, 3, 2) : uint3(0, 1, 2));
    Prims[T * 2 + K].Cull = (Value.x >> T) & 1;
  }
}

// Declares no output and draws nothing. Value.w is never 0xdead; the
// guarded writes only satisfy the validator.
[outputtopology("triangle")] [numthreads(4, 1, 1)] void EmptyMS(
    uint T : SV_GroupThreadID, out vertices Vertex Verts[4],
    out indices uint3 Tris[2]) {
  SetMeshOutputCounts(0, 0);
  Counters.InterlockedAdd(0, 1);
  if (Value.w == 0xdead) {
    Verts[T].Pos = 0;
    Verts[T].Color = 0;
  }
}

// Triangle 0 is valid; triangle 1 references vertex Value.x, beyond the
// four declared vertices. Square 1 shares no vertex with triangle 0.
[outputtopology("triangle")] [numthreads(1, 1, 1)] void RangeMS(
    out vertices Vertex Verts[8], out indices uint3 Tris[2]) {
  SetMeshOutputCounts(4, 2);
  for (uint C = 0; C < 4; ++C) {
    Verts[C].Pos = corner(C, 2, 2, 14, 14);
    Verts[C].Color = palette(3);
  }
  Tris[0] = uint3(0, 1, 2);
  Tris[1] = uint3(1, Value.x, 2);
}

// Counts its groups and threads and draws nothing.
[outputtopology("triangle")] [numthreads(1, 1, 1)] void CountMS(
    uint3 G : SV_GroupID, out vertices Vertex Verts[3],
    out indices uint3 Tris[1]) {
  SetMeshOutputCounts(0, 0);
  if (Value.w == 0xdead) {
    Verts[0].Pos = 0;
    Verts[0].Color = 0;
  }
  Counters.InterlockedAdd(0, 1);
  Counters.InterlockedMax(4, G.x);
  Counters.InterlockedMax(8, G.y);
  Counters.InterlockedMax(12, G.z);
}
