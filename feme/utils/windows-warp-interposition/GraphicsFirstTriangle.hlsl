// Conventional graphics fixtures for --graphics-first-triangle. Positions are
// pixel coordinates in a 64x32 render target with a full-size viewport.

struct VSIn {
  float2 Pos : POSITION;
  float4 Color : COLOR;
  float3 Offset : OFFSET;
  float4 Extra : EXTRA;
  uint Instance : SV_InstanceID;
};

struct VSOut {
  float4 Pos : SV_Position;
  float4 Color : COLOR;
};

VSOut VSMain(VSIn In) {
  VSOut Out;
  float2 P = In.Pos + In.Offset.xy;
  Out.Pos = float4(P.x / 32.0 - 1.0, 1.0 - P.y / 16.0, In.Offset.z, 1.0);
  Out.Color = In.Color + In.Extra;
  Out.Color.g += (float)In.Instance;
  return Out;
}

float4 PSMain(VSOut In) : SV_Target { return In.Color; }

struct IdsIn {
  float2 Pos : POSITION;
  uint Vertex : SV_VertexID;
  uint Instance : SV_InstanceID;
};

struct IdsOut {
  float4 Pos : SV_Position;
  nointerpolation float4 Ids : IDS;
};

IdsOut IdsVSMain(IdsIn In) {
  IdsOut Out;
  Out.Pos = float4(In.Pos.x / 32.0 - 1.0, 1.0 - In.Pos.y / 16.0, 0.0, 1.0);
  Out.Ids = float4(In.Vertex / 255.0, In.Instance / 255.0, 0.0, 1.0);
  return Out;
}

float4 IdsPSMain(IdsOut In) : SV_Target { return In.Ids; }
