// Raster-feature fixtures for the --graphics-pipeline depth-bounds, rov,
// view-instancing, vrs and conservative-raster modes. Positions are target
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
