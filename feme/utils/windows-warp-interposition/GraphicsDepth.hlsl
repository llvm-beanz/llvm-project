// Depth-stencil fixtures for --graphics-pipeline depth, stencil, depth-bias
// and depth-output. Positions are target pixel coordinates of a 32x32
// viewport plus a clip-space z; colors pass through.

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

// Shader depth comes from the color's alpha.
struct DepthOut {
  float4 C : SV_Target;
  float D : SV_Depth;
};

DepthOut DepthPS(VSOut In) {
  DepthOut Out;
  Out.C = float4(In.C.rgb, 1.0);
  Out.D = In.C.a;
  return Out;
}

// Conservative depth requires centroid position interpolation.
struct CentroidIn {
  noperspective centroid float4 Pos : SV_Position;
  float4 C : COLOR;
};

struct GreaterOut {
  float4 C : SV_Target;
  float D : SV_DepthGreaterEqual;
};

GreaterOut GreaterEqualPS(CentroidIn In) {
  GreaterOut Out;
  Out.C = float4(In.C.rgb, 1.0);
  Out.D = In.C.a;
  return Out;
}

struct LessOut {
  float4 C : SV_Target;
  float D : SV_DepthLessEqual;
};

LessOut LessEqualPS(CentroidIn In) {
  LessOut Out;
  Out.C = float4(In.C.rgb, 1.0);
  Out.D = In.C.a;
  return Out;
}

// A depth-only pixel shader for a pipeline with no render target.
float DepthOnlyPS(VSOut In) : SV_Depth { return In.C.a; }

Texture2D<float> DepthTex : register(t0);
Texture2D<uint2> StencilTex : register(t0);

float4 ReadDepthPS(VSOut In) : SV_Target {
  return float4(DepthTex.Load(int3(In.Pos.xy, 0)), 0.0, 0.0, 1.0);
}

float4 ReadStencilPS(VSOut In) : SV_Target {
  return float4(StencilTex.Load(int3(In.Pos.xy, 0)).y, 0.0, 0.0, 1.0);
}

// Reads the depth buffer bound through a read-only DSV.
float4 ReadOnlyPS(VSOut In) : SV_Target {
  return float4(DepthTex.Load(int3(In.Pos.xy, 0)), In.C.gba);
}

// Pixel-shader UAV writes with and without forced early depth testing.
RWStructuredBuffer<uint> Marks : register(u0);

float4 LateUAVPS(VSOut In) : SV_Target {
  uint2 P = uint2(In.Pos.xy);
  Marks[P.y * 32 + P.x] = 1;
  return In.C;
}

[earlydepthstencil] float4 EarlyUAVPS(VSOut In) : SV_Target {
  uint2 P = uint2(In.Pos.xy);
  Marks[P.y * 32 + P.x] = 1;
  return In.C;
}
