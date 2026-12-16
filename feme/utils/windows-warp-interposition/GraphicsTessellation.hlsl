// Tessellation fixtures for --graphics-pipeline tessellation-domains,
// tessellation-pipeline and patch-topologies. The hull shaders take their
// factors from hull-visible root constants, so one hull shader per
// domain, partitioning and output topology covers every factor the probe
// tries; the domain shaders write SV_DomainLocation and the IDs that reach
// them to stream output, which the probe compares with the reference
// tessellator bit for bit.

struct VSIn {
  float4 Pos : POSITION;
  float4 C : COLOR;
};

struct CP {
  float4 Pos : POS;
  float4 C : COLOR;
  uint Id : VID;
};

CP PassVS(VSIn In, uint Id : SV_VertexID) {
  CP Out;
  Out.Pos = In.Pos;
  Out.C = In.C;
  Out.Id = Id;
  return Out;
}

// Factors, plus one patch whose first edge factor is replaced.
cbuffer HullFactors : register(b0) {
  float4 Edges;
  float2 Insides;
  uint CullPrim;
  float CullValue;
};

// A tag the domain stage adds to its output. It shares b0 with HullFactors;
// the root signature's HULL and DOMAIN visibilities keep them apart.
cbuffer DomainParams : register(b0) {
  uint DomainTag;
};

float edge(uint I, uint Prim) {
  float E[4] = {Edges.x, Edges.y, Edges.z, Edges.w};
  return (I == 0 && Prim == CullPrim) ? CullValue : E[I];
}

struct TriConst {
  float E[3] : SV_TessFactor;
  float I : SV_InsideTessFactor;
  uint Tag : TAG;
};

struct QuadConst {
  float E[4] : SV_TessFactor;
  float I[2] : SV_InsideTessFactor;
  uint Tag : TAG;
};

struct IsoConst {
  float E[2] : SV_TessFactor;
  uint Tag : TAG;
};

// The tag names the patch and its last input control point.
TriConst TriConstants(InputPatch<CP, 3> P, uint Prim : SV_PrimitiveID) {
  TriConst C;
  [unroll] for (uint K = 0; K < 3; ++K)
    C.E[K] = edge(K, Prim);
  C.I = Insides.x;
  C.Tag = 1000 * Prim + P[2].Id;
  return C;
}

QuadConst QuadConstants(InputPatch<CP, 4> P, uint Prim : SV_PrimitiveID) {
  QuadConst C;
  [unroll] for (uint K = 0; K < 4; ++K)
    C.E[K] = edge(K, Prim);
  C.I[0] = Insides.x;
  C.I[1] = Insides.y;
  C.Tag = 1000 * Prim + P[3].Id;
  return C;
}

IsoConst IsoConstants(InputPatch<CP, 2> P, uint Prim : SV_PrimitiveID) {
  IsoConst C;
  C.E[0] = edge(0, Prim);
  C.E[1] = edge(1, Prim);
  C.Tag = 1000 * Prim + P[1].Id;
  return C;
}

// Each output control point names its input, its slot and the patch.
#define HULL(NAME, DOMAIN, PART, TOP, N, CONST)                                \
  [domain(DOMAIN)][partitioning(PART)][outputtopology(TOP)]                    \
  [outputcontrolpoints(N)][patchconstantfunc(CONST)] CP NAME(                  \
      InputPatch<CP, N> P, uint I : SV_OutputControlPointID,                   \
      uint Prim : SV_PrimitiveID) {                                            \
    CP Out = P[I];                                                             \
    Out.Id = P[I].Id + 100 * I + 10000 * Prim;                                 \
    return Out;                                                                \
  }

HULL(TriIntegerHS, "tri", "integer", "triangle_cw", 3, "TriConstants")
HULL(TriPow2HS, "tri", "pow2", "triangle_cw", 3, "TriConstants")
HULL(TriOddHS, "tri", "fractional_odd", "triangle_cw", 3, "TriConstants")
HULL(TriEvenHS, "tri", "fractional_even", "triangle_cw", 3, "TriConstants")
HULL(TriEvenCcwHS, "tri", "fractional_even", "triangle_ccw", 3,
     "TriConstants")
HULL(TriOddPointHS, "tri", "fractional_odd", "point", 3, "TriConstants")
HULL(QuadIntegerHS, "quad", "integer", "triangle_cw", 4, "QuadConstants")
HULL(QuadPow2HS, "quad", "pow2", "triangle_cw", 4, "QuadConstants")
HULL(QuadOddHS, "quad", "fractional_odd", "triangle_cw", 4, "QuadConstants")
HULL(QuadEvenHS, "quad", "fractional_even", "triangle_cw", 4, "QuadConstants")
HULL(QuadOddCcwHS, "quad", "fractional_odd", "triangle_ccw", 4,
     "QuadConstants")
HULL(QuadIntegerPointHS, "quad", "integer", "point", 4, "QuadConstants")
HULL(IsoIntegerHS, "isoline", "integer", "line", 2, "IsoConstants")
HULL(IsoPow2HS, "isoline", "pow2", "line", 2, "IsoConstants")
HULL(IsoOddHS, "isoline", "fractional_odd", "line", 2, "IsoConstants")
HULL(IsoEvenHS, "isoline", "fractional_even", "line", 2, "IsoConstants")
HULL(IsoEvenPointHS, "isoline", "fractional_even", "point", 2,
     "IsoConstants")

// A hull shader whose maximum factor is below the factors it writes.
[domain("quad")][partitioning("integer")][outputtopology("triangle_cw")]
[outputcontrolpoints(4)][patchconstantfunc("QuadConstants")]
[maxtessfactor(5.0)] CP QuadMaxHS(InputPatch<CP, 4> P,
                                  uint I : SV_OutputControlPointID,
                                  uint Prim : SV_PrimitiveID) {
  CP Out = P[I];
  Out.Id = P[I].Id + 100 * I + 10000 * Prim;
  return Out;
}

// Stream-output record: the domain location, then (SV_PrimitiveID, the
// patch tag, the last output control point's ID, the domain tag).
struct DSOut {
  float4 Pos : SV_Position;
  float4 Loc : LOC;
  uint4 Ids : IDS;
};

[domain("tri")] DSOut TriDS(TriConst C, float3 L : SV_DomainLocation,
                            const OutputPatch<CP, 3> P,
                            uint Prim : SV_PrimitiveID) {
  DSOut Out;
  Out.Pos = float4(L.xy, 0.5, 1);
  Out.Loc = float4(L, C.I);
  Out.Ids = uint4(Prim, C.Tag, P[2].Id, DomainTag);
  return Out;
}

[domain("quad")] DSOut QuadDS(QuadConst C, float2 L : SV_DomainLocation,
                              const OutputPatch<CP, 4> P,
                              uint Prim : SV_PrimitiveID) {
  DSOut Out;
  Out.Pos = float4(L, 0.5, 1);
  Out.Loc = float4(L, C.I[0], C.I[1]);
  Out.Ids = uint4(Prim, C.Tag, P[3].Id, DomainTag);
  return Out;
}

[domain("isoline")] DSOut IsoDS(IsoConst C, float2 L : SV_DomainLocation,
                                const OutputPatch<CP, 2> P,
                                uint Prim : SV_PrimitiveID) {
  DSOut Out;
  Out.Pos = float4(L, 0.5, 1);
  Out.Loc = float4(L, C.E[0], C.E[1]);
  Out.Ids = uint4(Prim, C.Tag, P[1].Id, DomainTag);
  return Out;
}

//===----------------------------------------------------------------------===//
// Rendering through hull, domain, geometry and pixel shaders.
//===----------------------------------------------------------------------===//

// Bilinear interpolation of the four control points' positions.
struct RenderOut {
  float4 Pos : SV_Position;
  nointerpolation uint4 Ids : IDS;
};

[domain("quad")] RenderOut RenderDS(QuadConst C,
                                    float2 L : SV_DomainLocation,
                                    const OutputPatch<CP, 4> P,
                                    uint Prim : SV_PrimitiveID) {
  RenderOut Out;
  float4 Top = lerp(P[0].Pos, P[1].Pos, L.x);
  float4 Bottom = lerp(P[2].Pos, P[3].Pos, L.x);
  Out.Pos = lerp(Top, Bottom, L.y);
  Out.Ids = uint4(Prim, C.Tag, P[3].Id, DomainTag);
  return Out;
}

// Without a geometry shader, SV_PrimitiveID in the pixel shader names the
// patch.
float4 RenderPS(RenderOut In, uint Prim : SV_PrimitiveID) : SV_Target {
  return float4(Prim, In.Ids.y, In.Ids.z, In.Ids.w);
}

struct GSOut {
  float4 Pos : SV_Position;
  nointerpolation uint4 Ids : IDS;
  uint Prim : SV_PrimitiveID;
};

// Passes each tessellated triangle through with the domain stage's patch ID
// as its SV_PrimitiveID. (The geometry stage's own SV_PrimitiveID counts
// tessellated primitives; RecordGS checks it.)
[maxvertexcount(3)] void RenderGS(triangle RenderOut V[3],
                                  inout TriangleStream<GSOut> S) {
  [unroll] for (uint K = 0; K < 3; ++K) {
    GSOut Out;
    Out.Pos = V[K].Pos;
    Out.Ids = V[K].Ids;
    Out.Prim = V[0].Ids.x * 2 + 1;
    S.Append(Out);
  }
}

float4 RenderGSPS(GSOut In) : SV_Target {
  return float4(In.Prim, In.Ids.y, In.Ids.z, In.Ids.w);
}

// A geometry shader after tessellation feeding stream output: one point
// per tessellated triangle, holding its three domain locations.
struct TriRecord {
  float4 Pos : SV_Position;
  float4 A : LOCA;
  float4 B : LOCB;
  uint4 Ids : IDS;
};

[maxvertexcount(1)] void RecordGS(triangle DSOut V[3],
                                  uint Prim : SV_PrimitiveID,
                                  inout PointStream<TriRecord> S) {
  TriRecord Out;
  Out.Pos = V[0].Pos;
  Out.A = float4(V[0].Loc.xy, V[1].Loc.xy);
  Out.B = float4(V[2].Loc.xy, 0, 0);
  Out.Ids = uint4(Prim, V[0].Ids.y, V[1].Ids.z, V[2].Ids.w);
  S.Append(Out);
}

//===----------------------------------------------------------------------===//
// Patch lists of 1 to 32 control points.
//===----------------------------------------------------------------------===//

struct PatchConst {
  float E[4] : SV_TessFactor;
  float I[2] : SV_InsideTessFactor;
  uint Tag : TAG;
};

// The tag sums every input control point's ID weighted by its slot, so a
// misassembled patch changes it.
#define PATCH(N)                                                               \
  PatchConst Patch##N##Constants(InputPatch<CP, N> P,                          \
                                 uint Prim : SV_PrimitiveID) {                 \
    PatchConst C;                                                              \
    [unroll] for (uint K = 0; K < 4; ++K)                                      \
      C.E[K] = 1;                                                              \
    C.I[0] = 1;                                                                \
    C.I[1] = 1;                                                                \
    uint Sum = 0;                                                              \
    [unroll] for (uint J = 0; J < N; ++J)                                      \
      Sum += P[J].Id * (J + 1);                                                \
    C.Tag = Sum;                                                               \
    return C;                                                                  \
  }                                                                            \
  [domain("quad")][partitioning("integer")][outputtopology("triangle_cw")]     \
  [outputcontrolpoints(1)][patchconstantfunc("Patch" #N "Constants")] CP       \
  Patch##N##HS(InputPatch<CP, N> P, uint Prim : SV_PrimitiveID) {              \
    CP Out = P[N - 1];                                                         \
    Out.Id = P[N - 1].Id + 10000 * Prim;                                       \
    return Out;                                                                \
  }

PATCH(1)
PATCH(2)
PATCH(3)
PATCH(4)
PATCH(5)
PATCH(6)
PATCH(7)
PATCH(8)
PATCH(9)
PATCH(10)
PATCH(11)
PATCH(12)
PATCH(13)
PATCH(14)
PATCH(15)
PATCH(16)
PATCH(17)
PATCH(18)
PATCH(19)
PATCH(20)
PATCH(21)
PATCH(22)
PATCH(23)
PATCH(24)
PATCH(25)
PATCH(26)
PATCH(27)
PATCH(28)
PATCH(29)
PATCH(30)
PATCH(31)
PATCH(32)

[domain("quad")] DSOut PatchDS(PatchConst C, float2 L : SV_DomainLocation,
                               const OutputPatch<CP, 1> P,
                               uint Prim : SV_PrimitiveID) {
  DSOut Out;
  Out.Pos = float4(L, 0.5, 1);
  Out.Loc = float4(L, 0, 0);
  Out.Ids = uint4(Prim, C.Tag, P[0].Id, DomainTag);
  return Out;
}
