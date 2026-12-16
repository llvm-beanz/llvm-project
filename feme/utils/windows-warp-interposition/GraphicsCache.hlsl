// Cached-PSO and pipeline-library fixtures for --graphics-pipeline cached-pso
// and pipeline-library. Positions are target pixel coordinates of a 32x32
// viewport; colors are RGBA8 words, so a written pixel reads back as the same
// word, and FillCS writes word I as I * 7 + Color.

cbuffer Draw : register(b0) { uint Color; };
RWByteAddressBuffer Output : register(u0);

struct VSOut {
  float4 Pos : SV_Position;
};

VSOut QuadVS(float3 Pos : POSITION) {
  VSOut Out;
  Out.Pos = float4(Pos.x / 16.0 - 1.0, 1.0 - Pos.y / 16.0, Pos.z, 1.0);
  return Out;
}

float4 ColorPS(VSOut In) : SV_Target {
  return float4(Color & 255, (Color >> 8) & 255, (Color >> 16) & 255,
                Color >> 24) / 255.0;
}

[numthreads(64, 1, 1)]
void FillCS(uint3 Id : SV_DispatchThreadID) {
  Output.Store(Id.x * 4, Id.x * 7 + Color);
}
