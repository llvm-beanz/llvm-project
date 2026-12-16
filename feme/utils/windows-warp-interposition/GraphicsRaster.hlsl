// Rasterizer fixtures for --graphics-pipeline raster-rules, cull-fill, lines,
// viewports, interpolation, derivatives and clip-distance. Positions are
// clip-space; every other vertex value is an attribute the pixel shaders
// return so the probe can check it analytically.

struct VSIn {
  float4 Pos : POSITION;
  float4 C : COLOR;
  float4 A : ATTR;
  float2 Index : INDEX;
};

struct VSOut {
  float4 Pos : SV_Position;
  float4 C : COLOR;
};

VSOut ClipVS(VSIn In) {
  VSOut Out;
  Out.Pos = In.Pos;
  Out.C = In.C;
  return Out;
}

float4 ColorPS(VSOut In) : SV_Target { return In.C; }

// Facing and primitive ID, with the color's alpha so additive blending
// counts coverage.
float4 FacePS(float4 Pos : SV_Position, float4 C : COLOR,
              bool Front : SV_IsFrontFace, uint Prim : SV_PrimitiveID)
    : SV_Target {
  return float4(Front ? 1.0 : 0.0, float(Prim), 0.0, C.a);
}

float4 PositionPS(float4 Pos : SV_Position) : SV_Target { return Pos; }

// Every interpolation mode of the same attribute.
struct InterpOut {
  float4 Pos : SV_Position;
  float4 Linear : LINEAR;
  centroid float4 Centroid : CENTROID;
  sample float4 Sample : SAMPLE;
  noperspective float4 NoPersp : NOPERSP;
  nointerpolation float4 Flat : FLAT;
};

InterpOut InterpVS(VSIn In) {
  InterpOut Out;
  Out.Pos = In.Pos;
  Out.Linear = In.A;
  Out.Centroid = In.A;
  Out.Sample = In.A;
  Out.NoPersp = In.A;
  Out.Flat = In.C;
  return Out;
}

float4 LinearPS(InterpOut In) : SV_Target { return In.Linear; }
float4 CentroidPS(InterpOut In) : SV_Target { return In.Centroid; }
float4 SamplePS(InterpOut In) : SV_Target { return In.Sample; }
float4 NoPerspPS(InterpOut In) : SV_Target { return In.NoPersp; }
float4 FlatPS(InterpOut In) : SV_Target { return In.Flat; }

// Viewport and render-target array selection from the vertex shader.
struct IndexOut {
  float4 Pos : SV_Position;
  float4 C : COLOR;
  uint Viewport : SV_ViewportArrayIndex;
  uint Layer : SV_RenderTargetArrayIndex;
};

IndexOut IndexVS(VSIn In) {
  IndexOut Out;
  Out.Pos = In.Pos;
  Out.C = In.C;
  Out.Viewport = uint(In.Index.x);
  Out.Layer = uint(In.Index.y);
  return Out;
}

float4 IndexPS(IndexOut In) : SV_Target {
  return float4(In.C.rg, float(In.Viewport), float(In.Layer));
}

// A polynomial of the pixel position with exact float differences.
float poly(float2 P) { return P.x * P.x + 2.0 * P.y * P.y + P.x * P.y; }

float4 CoarsePS(float4 Pos : SV_Position) : SV_Target {
  float F = poly(Pos.xy);
  return float4(ddx_coarse(F), ddy_coarse(F), F, 1.0);
}

float4 FinePS(float4 Pos : SV_Position) : SV_Target {
  float F = poly(Pos.xy);
  return float4(ddx_fine(F), ddy_fine(F), F, 1.0);
}

// Derivatives of an interpolated attribute, valid at partially covered
// quads through helper lanes.
float4 AttrDerivPS(InterpOut In) : SV_Target {
  return float4(ddx_fine(In.NoPersp.x), ddy_fine(In.NoPersp.x),
                ddx_coarse(In.NoPersp.y), ddy_coarse(In.NoPersp.y));
}

// Discards one pixel of every quad before taking derivatives; the other
// three pixels still see the discarded pixel's values.
float4 DiscardPS(float4 Pos : SV_Position) : SV_Target {
  uint2 P = uint2(Pos.xy);
  if ((P.x & 1) && (P.y & 1))
    discard;
  float F = poly(Pos.xy);
  return float4(ddx_fine(F), ddy_fine(F), F, 1.0);
}

// Counts pixel shader invocations that may write memory: helper lanes
// never write.
RWByteAddressBuffer Marks : register(u0);

float4 CountPS(float4 Pos : SV_Position) : SV_Target {
  uint2 P = uint2(Pos.xy);
  Marks.InterlockedAdd((P.y * 32 + P.x) * 4, 1);
  return float4(1, 1, 1, 1);
}

// Helper lanes report themselves; covered pixels see a helper neighbor
// through fine derivatives of the flag. Compiled for ps_6_6 only.
#if __SHADER_TARGET_MAJOR > 6 || __SHADER_TARGET_MINOR >= 6
float4 Helper66PS(float4 Pos : SV_Position) : SV_Target {
  float H = IsHelperLane() ? 1.0 : 0.0;
  return float4(ddx_fine(H), ddy_fine(H), H, 1.0);
}
#endif

// The same counter without any render target.
void CountOnlyPS(float4 Pos : SV_Position) {
  uint2 P = uint2(Pos.xy);
  Marks.InterlockedAdd((P.y * 32 + P.x) * 4, 1);
}

// Up to eight clip and cull distances, from ATTR and COLOR.
struct ClipOut {
  float4 Pos : SV_Position;
  float4 Clip0 : SV_ClipDistance0;
  float4 Clip1 : SV_ClipDistance1;
};

ClipOut Clip8VS(VSIn In) {
  ClipOut Out;
  Out.Pos = In.Pos;
  Out.Clip0 = In.A;
  Out.Clip1 = In.C;
  return Out;
}

float4 ClipReadPS(ClipOut In) : SV_Target { return In.Clip0; }

struct CullOut {
  float4 Pos : SV_Position;
  float4 Cull0 : SV_CullDistance0;
  float4 Cull1 : SV_CullDistance1;
};

CullOut Cull8VS(VSIn In) {
  CullOut Out;
  Out.Pos = In.Pos;
  Out.Cull0 = In.A;
  Out.Cull1 = In.C;
  return Out;
}

struct MixedOut {
  float4 Pos : SV_Position;
  float4 Clip : SV_ClipDistance0;
  float4 Cull : SV_CullDistance0;
};

MixedOut MixedVS(VSIn In) {
  MixedOut Out;
  Out.Pos = In.Pos;
  Out.Clip = In.A;
  Out.Cull = In.C;
  return Out;
}

float4 WhitePS(float4 Pos : SV_Position) : SV_Target { return float4(1, 1, 1, 1); }
