// Geometry-shader and stream-output fixtures for --graphics-pipeline
// geometry-shader, gs-instancing, gs-layers, stream-output and
// so-statistics. Most geometry shaders draw one pixel-sized quad per cell of
// a grid indexed by values the probe can predict -- the input vertex slot,
// SV_PrimitiveID, SV_GSInstanceID -- coloured with the values that chose it,
// so every pixel has an exact expected colour. Positions are clip-space for
// a 32x32 viewport.

struct VSIn {
  float4 Pos : POSITION;
  float4 C : COLOR;
};

struct VSOut {
  float4 Pos : SV_Position;
  float4 C : COLOR;
  uint Id : VID;
};

VSOut PassVS(VSIn In, uint Id : SV_VertexID) {
  VSOut Out;
  Out.Pos = In.Pos;
  Out.C = In.C;
  Out.Id = Id;
  return Out;
}

VSOut InstVS(VSIn In, uint Id : SV_VertexID, uint Inst : SV_InstanceID) {
  VSOut Out;
  Out.Pos = In.Pos;
  Out.C = In.C;
  Out.Id = Id + 100 * Inst;
  return Out;
}

struct GSOut {
  float4 Pos : SV_Position;
  float4 C : COLOR;
};

float4 ColorPS(GSOut In) : SV_Target { return In.C; }

float4 pixelCorner(float X, float Y) {
  return float4(X / 16.0 - 1.0, 1.0 - Y / 16.0, 0.5, 1.0);
}

// A quad covering exactly pixel (X, Y).
void cell(inout TriangleStream<GSOut> S, uint X, uint Y, float4 C) {
  GSOut Out;
  Out.C = C;
  Out.Pos = pixelCorner(X, Y);
  S.Append(Out);
  Out.Pos = pixelCorner(X + 1, Y);
  S.Append(Out);
  Out.Pos = pixelCorner(X, Y + 1);
  S.Append(Out);
  Out.Pos = pixelCorner(X + 1, Y + 1);
  S.Append(Out);
  S.RestartStrip();
}

// One cell per input vertex: column K for input slot K, row SV_PrimitiveID,
// coloured (vertex ID, K, primitive ID, 1).
#define CELLS(N)                                                               \
  for (uint K = 0; K < N; ++K)                                                 \
    cell(S, K, Prim, float4(V[K].Id, K, Prim, 1));

[maxvertexcount(4)] void PointGS(point VSOut V[1],
                                 uint Prim : SV_PrimitiveID,
                                 inout TriangleStream<GSOut> S) {
  CELLS(1)
}

[maxvertexcount(8)] void LineGS(line VSOut V[2], uint Prim : SV_PrimitiveID,
                                inout TriangleStream<GSOut> S) {
  CELLS(2)
}

[maxvertexcount(16)] void LineAdjGS(lineadj VSOut V[4],
                                    uint Prim : SV_PrimitiveID,
                                    inout TriangleStream<GSOut> S) {
  CELLS(4)
}

[maxvertexcount(12)] void TriGS(triangle VSOut V[3],
                                uint Prim : SV_PrimitiveID,
                                inout TriangleStream<GSOut> S) {
  CELLS(3)
}

[maxvertexcount(24)] void TriAdjGS(triangleadj VSOut V[6],
                                   uint Prim : SV_PrimitiveID,
                                   inout TriangleStream<GSOut> S) {
  CELLS(6)
}

// GS instancing: column SV_GSInstanceID, row SV_PrimitiveID.
[instance(32)][maxvertexcount(4)] void Inst32GS(
    point VSOut V[1], uint Prim : SV_PrimitiveID,
    uint Inst : SV_GSInstanceID, inout TriangleStream<GSOut> S) {
  cell(S, Inst, Prim, float4(Inst, Prim, V[0].Id, 1));
}

[instance(3)][maxvertexcount(8)] void Inst3GS(point VSOut V[1],
                                             uint Prim : SV_PrimitiveID,
                                             uint Inst : SV_GSInstanceID,
                                             inout TriangleStream<GSOut> S) {
  cell(S, Inst, Prim, float4(Inst, Prim, V[0].Id, 1));
  cell(S, Inst + 8, Prim, float4(Inst, Prim, V[0].Id, 2));
}

// Points and line strips, with cuts.
[maxvertexcount(3)] void PointOutGS(point VSOut V[1],
                                    uint Prim : SV_PrimitiveID,
                                    inout PointStream<GSOut> S) {
  for (uint K = 0; K < 3; ++K) {
    GSOut Out;
    Out.Pos = pixelCorner(K * 2 + 0.5, Prim * 2 + 0.5);
    Out.C = float4(V[0].Id, K, Prim, 1);
    S.Append(Out);
  }
}

[maxvertexcount(5)] void LineOutGS(point VSOut V[1],
                                   uint Prim : SV_PrimitiveID,
                                   inout LineStream<GSOut> S) {
  float Y = Prim * 4 + 0.5;
  GSOut Out;
  Out.C = float4(V[0].Id, 0, Prim, 1);
  Out.Pos = pixelCorner(0.5, Y);
  S.Append(Out);
  Out.Pos = pixelCorner(4.5, Y);
  S.Append(Out);
  Out.Pos = pixelCorner(4.5, Y + 3);
  S.Append(Out);
  S.RestartStrip();
  Out.C = float4(V[0].Id, 1, Prim, 1);
  Out.Pos = pixelCorner(8.5, Y);
  S.Append(Out);
  Out.Pos = pixelCorner(12.5, Y);
  S.Append(Out);
}

// SV_PrimitiveID written by the geometry shader and read by the pixel
// shader.
struct PrimOut {
  float4 Pos : SV_Position;
  float4 C : COLOR;
  uint Prim : SV_PrimitiveID;
};

[maxvertexcount(4)] void PrimOutGS(point VSOut V[1],
                                   uint Prim : SV_PrimitiveID,
                                   inout TriangleStream<PrimOut> S) {
  PrimOut Out;
  Out.C = float4(V[0].Id, 0, 0, 1);
  Out.Prim = Prim * 3 + 5;
  [unroll] for (uint K = 0; K < 4; ++K) {
    Out.Pos = pixelCorner(Prim + (K & 1), (K >> 1));
    S.Append(Out);
  }
}

float4 PrimPS(PrimOut In) : SV_Target {
  return float4(In.C.x, In.Prim, 0, 1);
}

// Render-target array and viewport indices chosen by the geometry shader:
// a full-viewport quad on slice SV_PrimitiveID, through viewport
// SV_PrimitiveID % 2.
struct LayerOut {
  float4 Pos : SV_Position;
  float4 C : COLOR;
  uint Layer : SV_RenderTargetArrayIndex;
  uint Viewport : SV_ViewportArrayIndex;
};

[maxvertexcount(4)] void LayerGS(point VSOut V[1],
                                 uint Prim : SV_PrimitiveID,
                                 inout TriangleStream<LayerOut> S) {
  LayerOut Out;
  Out.C = float4(Prim + 1, V[0].Id, 0, 1);
  Out.Layer = Prim;
  Out.Viewport = Prim % 2;
  [unroll] for (uint K = 0; K < 4; ++K) {
    Out.Pos = float4((K & 1) ? 1 : -1, (K & 2) ? -1 : 1, 0.5, 1);
    S.Append(Out);
  }
}

float4 LayerPS(LayerOut In) : SV_Target {
  return float4(In.C.xy, In.Layer, In.Viewport);
}

// Geometry-stage bindings: a root constant and a root SRV.
cbuffer GSParams : register(b0) {
  uint Base;
};
StructuredBuffer<float4> Colors : register(t0);

[maxvertexcount(4)] void BindGS(point VSOut V[1], uint Prim : SV_PrimitiveID,
                                inout TriangleStream<GSOut> S) {
  cell(S, Prim + Base, 0, Colors[Prim]);
}

// Stream output. StripGS writes a 5-vertex strip, a cut and a 3-vertex
// strip per input point; vertex data names (point, strip vertex).
struct SOOut {
  float4 Pos : SV_Position;
  float4 Data : DATA;
};

[maxvertexcount(8)] void StripGS(point VSOut V[1],
                                 uint Prim : SV_PrimitiveID,
                                 inout TriangleStream<SOOut> S) {
  SOOut Out;
  for (uint K = 0; K < 8; ++K) {
    Out.Pos = float4(K * 0.1, Prim * 0.1, 0.5, 1);
    Out.Data = float4(V[0].Id, K, Prim, 7);
    S.Append(Out);
    if (K == 4)
      S.RestartStrip();
  }
}

[maxvertexcount(5)] void LineStripGS(point VSOut V[1],
                                     uint Prim : SV_PrimitiveID,
                                     inout LineStream<SOOut> S) {
  SOOut Out;
  for (uint K = 0; K < 5; ++K) {
    Out.Pos = float4(K * 0.1, Prim * 0.1, 0.5, 1);
    Out.Data = float4(V[0].Id, K, Prim, 9);
    S.Append(Out);
    if (K == 2)
      S.RestartStrip();
  }
}

// Four streams of points: stream N gets N + 1 points per input point.
// Stream 1's points land on pixel (point, K) so it can be rasterized. The
// runtime links the pixel shader against stream 0, so streams 0 and 1 share a
// layout.
struct Stream0 {
  float4 Pos : SV_Position;
  float4 A : COLOR;
};
struct Stream1 {
  float4 Pos : SV_Position;
  float4 C : COLOR;
};
struct Stream2 {
  uint2 G : GAMMA;
};
struct Stream3 {
  float3 D : DELTA;
};

[maxvertexcount(10)] void StreamsGS(point VSOut V[1],
                                    uint Prim : SV_PrimitiveID,
                                    inout PointStream<Stream0> S0,
                                    inout PointStream<Stream1> S1,
                                    inout PointStream<Stream2> S2,
                                    inout PointStream<Stream3> S3) {
  Stream0 O0;
  O0.Pos = pixelCorner(Prim + 0.5, 8.5);
  O0.A = float4(0, Prim, V[0].Id, 0);
  S0.Append(O0);
  for (uint K = 0; K < 2; ++K) {
    Stream1 O1;
    O1.Pos = pixelCorner(Prim + 0.5, K + 0.5);
    O1.C = float4(1, Prim, K, 1);
    S1.Append(O1);
  }
  for (uint J = 0; J < 3; ++J) {
    Stream2 O2;
    O2.G = uint2(2, Prim * 16 + J);
    S2.Append(O2);
  }
  for (uint L = 0; L < 4; ++L) {
    Stream3 O3;
    O3.D = float3(3, Prim, L);
    S3.Append(O3);
  }
}

float4 Stream1PS(Stream1 In) : SV_Target { return In.C; }
float4 Stream0PS(Stream0 In) : SV_Target { return In.A + float4(5, 0, 0, 1); }
