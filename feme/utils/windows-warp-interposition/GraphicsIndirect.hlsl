// Indirect-draw and bundle fixtures for --graphics-pipeline execute-indirect
// and bundles. Positions are target pixel coordinates of a 32x32 viewport;
// each instance adds its OFFSET and every draw adds the root Move constants.
// Colors are RGBA8 words, so a written pixel reads back as the same word.

cbuffer Draw : register(b0) { uint Color; };
cbuffer View : register(b1) { uint ViewColor; };
cbuffer Move : register(b2) { int2 Shift; };
ByteAddressBuffer Source : register(t0);
ByteAddressBuffer Table : register(t1);
RWByteAddressBuffer Counter : register(u0);

struct VSOut {
  float4 Pos : SV_Position;
};

float4 unpack(uint C) {
  return float4(C & 255, (C >> 8) & 255, (C >> 16) & 255, C >> 24) / 255.0;
}

VSOut MoveVS(float3 Pos : POSITION, float2 Offset : OFFSET) {
  float2 P = Pos.xy + Offset + float2(Shift);
  VSOut Out;
  Out.Pos = float4(P.x / 16.0 - 1.0, 1.0 - P.y / 16.0, Pos.z, 1.0);
  return Out;
}

float4 ConstPS(VSOut In) : SV_Target { return unpack(Color); }

float4 CbvPS(VSOut In) : SV_Target { return unpack(ViewColor); }

// Counts the shaded pixels and writes the color the root SRV holds.
float4 BufferPS(VSOut In) : SV_Target {
  Counter.InterlockedAdd(0, 1);
  return unpack(Source.Load(0));
}

float4 TablePS(VSOut In) : SV_Target { return unpack(Table.Load(0)); }
