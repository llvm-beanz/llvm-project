// Topology fixtures for --graphics-topologies. Positions are pixel coordinates
// in a 32x32 render target with a full-size viewport.

struct ColorIn {
  float2 Pos : POSITION;
  float4 Color : COLOR;
};

struct ColorOut {
  float4 Pos : SV_Position;
  nointerpolation float4 Color : COLOR;
};

float4 toClip(float2 P) {
  return float4(P.x / 16.0 - 1.0, 1.0 - P.y / 16.0, 0.0, 1.0);
}

ColorOut ColorVS(ColorIn In) {
  ColorOut Out;
  Out.Pos = toClip(In.Pos);
  Out.Color = In.Color;
  return Out;
}

float4 ColorPS(ColorOut In) : SV_Target { return In.Color; }

struct IdsIn {
  float2 Pos : POSITION;
  float2 Offset : OFFSET;
  uint Vertex : SV_VertexID;
  uint Instance : SV_InstanceID;
};

ColorOut IdsVS(IdsIn In) {
  ColorOut Out;
  Out.Pos = toClip(In.Pos + In.Offset);
  Out.Color = float4(In.Vertex / 255.0, In.Instance / 255.0, 0.0, 1.0);
  return Out;
}
