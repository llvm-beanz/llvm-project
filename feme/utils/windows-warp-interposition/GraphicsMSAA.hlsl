// Multisample fixtures for --graphics-pipeline msaa-coverage, msaa-shading,
// msaa-resolve, msaa-depth, msaa-forced, sample-positions and
// msaa-format-support. Positions are clip-space; every other vertex value is
// an attribute the pixel shaders return so the probe can check each sample
// analytically. The compute shaders copy every sample of a multisample
// texture to a buffer.

struct VSIn {
  float4 Pos : POSITION;
  float4 C : COLOR;
  float4 A : ATTR;
};

struct VSOut {
  float4 Pos : SV_Position;
  float4 C : COLOR;
  float4 Linear : LINEAR;
  centroid float4 Centroid : CENTROID;
  sample float4 Sample : SAMPLE;
};

VSOut FullVS(VSIn In) {
  VSOut Out;
  Out.Pos = In.Pos;
  Out.C = In.C;
  Out.Linear = In.A;
  Out.Centroid = In.A;
  Out.Sample = In.A;
  return Out;
}

struct PlainOut {
  float4 Pos : SV_Position;
  float4 C : COLOR;
  float4 A : ATTR;
};

PlainOut PlainVS(VSIn In) {
  PlainOut Out;
  Out.Pos = In.Pos;
  Out.C = In.C;
  Out.A = In.A;
  return Out;
}

float4 ColorPS(PlainOut In) : SV_Target { return In.C; }

// The sample index makes the shader run once per sample.
float4 IndexPS(PlainOut In, uint Index : SV_SampleIndex) : SV_Target {
  return float4(float(Index), In.Pos.x, In.Pos.y, In.C.a);
}

float4 CoverageInPS(PlainOut In, uint Coverage : SV_Coverage) : SV_Target {
  return float4(float(Coverage), 0.0, 0.0, 1.0);
}

float4 CoverageOutPS(PlainOut In, out uint Coverage : SV_Coverage)
    : SV_Target {
  Coverage = uint(In.A.x);
  return In.C;
}

float4 LinearPS(VSOut In) : SV_Target { return In.Linear; }
float4 CentroidPS(VSOut In) : SV_Target { return In.Centroid; }
float4 SamplePS(VSOut In) : SV_Target { return In.Sample; }

float4 EvalSamplePS(PlainOut In) : SV_Target {
  return EvaluateAttributeAtSample(In.A, 1);
}

float4 EvalCentroidPS(PlainOut In) : SV_Target {
  return EvaluateAttributeCentroid(In.A);
}

float4 EvalSnappedPS(PlainOut In) : SV_Target {
  return EvaluateAttributeSnapped(In.A, int2(3, -5));
}

// Depth from the vertex position, color from the vertex.
float4 DepthPS(PlainOut In) : SV_Target { return In.C; }

// Target-independent rasterization: each invocation ORs its coverage into
// the pixel's first word and counts itself in the second.
RWByteAddressBuffer Marks : register(u0);

void CountPS(PlainOut In, uint Coverage : SV_Coverage) {
  uint Pixel = uint(In.Pos.y) * 32 + uint(In.Pos.x);
  Marks.InterlockedOr(Pixel * 8, Coverage);
  Marks.InterlockedAdd(Pixel * 8 + 4, 1);
}

// Copies every sample of t0 (32x32, Samples samples) to u0.
Texture2DMS<float4> Source : register(t0);
Texture2DMS<float> DepthSource : register(t0);
Texture2DMS<uint4> UintSource : register(t0);
RWStructuredBuffer<float4> Samples : register(u0);
RWStructuredBuffer<uint4> UintSamples : register(u0);
cbuffer Shape : register(b0) { uint SampleCount; };

[numthreads(8, 8, 1)] void DumpCS(uint3 Id : SV_DispatchThreadID) {
  for (uint S = 0; S < SampleCount; ++S)
    Samples[(Id.y * 32 + Id.x) * SampleCount + S] = Source.Load(Id.xy, S);
}

[numthreads(8, 8, 1)] void DumpDepthCS(uint3 Id : SV_DispatchThreadID) {
  for (uint S = 0; S < SampleCount; ++S)
    Samples[(Id.y * 32 + Id.x) * SampleCount + S] =
        float4(DepthSource.Load(Id.xy, S), 0.0, 0.0, 0.0);
}

[numthreads(8, 8, 1)] void DumpUintCS(uint3 Id : SV_DispatchThreadID) {
  for (uint S = 0; S < SampleCount; ++S)
    UintSamples[(Id.y * 32 + Id.x) * SampleCount + S] =
        UintSource.Load(Id.xy, S);
}
// SampleCount counts the samples of both slices of a two-slice array.
Texture2DMSArray<float4> ArraySource : register(t0);
[numthreads(8, 8, 1)] void DumpArrayCS(uint3 Id : SV_DispatchThreadID) {
  uint N = SampleCount / 2;
  for (uint E = 0; E < SampleCount; ++E)
    Samples[(Id.y * 32 + Id.x) * SampleCount + E] =
        ArraySource.Load(int3(Id.xy, E / N), E % N);
}

// Entry 0 is (width, height, samples); entry 1 + s is sample s's position.
[numthreads(8, 8, 1)] void PositionsCS(uint3 Id : SV_DispatchThreadID) {
  if (Id.x || Id.y)
    return;
  uint W, H, N;
  Source.GetDimensions(W, H, N);
  Samples[0] = float4(W, H, N, 0);
  for (uint S = 0; S < SampleCount; ++S)
    Samples[1 + S] = float4(Source.GetSamplePosition(S), 0, 0);
}

// The render target's sample count and the position of the shaded sample,
// and whether an index past the count reads (0, 0).
float4 TargetPositionPS(PlainOut In, uint Index : SV_SampleIndex) : SV_Target {
  uint N = GetRenderTargetSampleCount();
  float2 P = GetRenderTargetSamplePosition(Index);
  float2 Past = GetRenderTargetSamplePosition(Index + N);
  return float4(P, float(N), abs(Past.x) + abs(Past.y));
}

// Integer colors straight from the vertex color.
uint4 UintPS(PlainOut In) : SV_Target { return uint4(In.C); }
int4 SintPS(PlainOut In) : SV_Target { return int4(In.C); }
// Pixel-rate sample count and positions of the first and last samples.
float4 TargetCenterPS(PlainOut In) : SV_Target {
  uint N = GetRenderTargetSampleCount();
  return float4(GetRenderTargetSamplePosition(0),
                GetRenderTargetSamplePosition(N - 1).x, float(N));
}