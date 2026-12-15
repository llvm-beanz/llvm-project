// Resource-binding fixtures for --graphics-bindings. Each vertex shader draws
// a quad from SV_VertexID as a four-vertex triangle strip.

float4 quadPosition(uint Vertex) {
  return float4((Vertex & 1) ? 1.0 : -1.0, (Vertex & 2) ? -1.0 : 1.0, 0.0,
                1.0);
}

// b0 is a VERTEX-visible root CBV for the vertex shader and PIXEL-visible
// root constants for the pixel shader.
cbuffer Transform : register(b0) {
  float4 ScaleOffset;
};

float4 TransformVS(uint Vertex : SV_VertexID) : SV_Position {
  float4 Pos = quadPosition(Vertex);
  Pos.xy = Pos.xy * ScaleOffset.xy + ScaleOffset.zw;
  return Pos;
}

float4 ConstantPS(float4 Pos : SV_Position) : SV_Target {
  return ScaleOffset;
}

float4 QuadVS(uint Vertex : SV_VertexID) : SV_Position {
  return quadPosition(Vertex);
}

// A root SRV read by the vertex shader feeds an interpolated color.
ByteAddressBuffer Colors : register(t1);

struct ColorOut {
  float4 Pos : SV_Position;
  float4 C : COLOR0;
};

ColorOut BufferVS(uint Vertex : SV_VertexID) {
  ColorOut Out;
  Out.Pos = quadPosition(Vertex);
  Out.C = asfloat(Colors.Load4(16));
  return Out;
}

float4 ColorPS(ColorOut In) : SV_Target { return In.C; }

// An 8x8 two-level texture read through a descriptor table.
Texture2D<float4> Tex : register(t0);
SamplerState Static : register(s0);
SamplerState Heap : register(s1);

float4 LoadPS(float4 Pos : SV_Position) : SV_Target {
  return Tex.Load(int3(int2(Pos.xy) / 4, 0));
}

float4 StaticSamplePS(float4 Pos : SV_Position) : SV_Target {
  return Tex.SampleLevel(Static, Pos.xy / 16.0, 0);
}

float4 HeapSamplePS(float4 Pos : SV_Position) : SV_Target {
  return Tex.SampleLevel(Heap, Pos.xy / 16.0, 0);
}

float4 SamplePS(float4 Pos : SV_Position) : SV_Target {
  return Tex.Sample(Static, Pos.xy / 4.0);
}

// Pixel-shader UAV writes through a PIXEL-visible root UAV.
RWStructuredBuffer<uint> Written : register(u1);

float4 WritePS(float4 Pos : SV_Position) : SV_Target {
  uint2 P = uint2(Pos.xy);
  Written[P.y * 32 + P.x] = P.x + 100 * P.y;
  return float4(1.0, 0.5, 0.25, 1.0);
}
