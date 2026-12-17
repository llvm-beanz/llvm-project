// Sampler-feedback fixtures for the --graphics-pipeline feedback-* modes.
// Every entry shares one root signature: constants at b0, a table of SRVs
// t0-t1 and UAVs u0-u3, and a table holding sampler s0. Each write marks the
// MinMip map and the MipRegionUsed map paired with the same texture.

cbuffer Params : register(b0) {
  float2 UV;
  // The LOD, bias or clamp of the write.
  float Lod;
  uint Slice;
  float2 DX;
  float2 DY;
};

Texture2D<float4> Tex : register(t0);
Texture2DArray<float4> TexArray : register(t1);
FeedbackTexture2D<SAMPLER_FEEDBACK_MIN_MIP> MinMip : register(u0);
FeedbackTexture2D<SAMPLER_FEEDBACK_MIP_REGION_USED> Used : register(u1);
FeedbackTexture2DArray<SAMPLER_FEEDBACK_MIN_MIP> MinMipArray : register(u2);
FeedbackTexture2DArray<SAMPLER_FEEDBACK_MIP_REGION_USED> UsedArray
    : register(u3);
SamplerState Smp : register(s0);

[numthreads(1, 1, 1)] void LevelCS() {
  MinMip.WriteSamplerFeedbackLevel(Tex, Smp, UV, Lod);
  Used.WriteSamplerFeedbackLevel(Tex, Smp, UV, Lod);
}

[numthreads(1, 1, 1)] void GradCS() {
  MinMip.WriteSamplerFeedbackGrad(Tex, Smp, UV, DX, DY);
  Used.WriteSamplerFeedbackGrad(Tex, Smp, UV, DX, DY);
}

[numthreads(1, 1, 1)] void GradClampCS() {
  MinMip.WriteSamplerFeedbackGrad(Tex, Smp, UV, DX, DY, Lod);
  Used.WriteSamplerFeedbackGrad(Tex, Smp, UV, DX, DY, Lod);
}

[numthreads(1, 1, 1)] void ArrayLevelCS() {
  float3 Coord = float3(UV, Slice);
  MinMipArray.WriteSamplerFeedbackLevel(TexArray, Smp, Coord, Lod);
  UsedArray.WriteSamplerFeedbackLevel(TexArray, Smp, Coord, Lod);
}

[numthreads(1, 1, 1)] void ArrayGradCS() {
  float3 Coord = float3(UV, Slice);
  MinMipArray.WriteSamplerFeedbackGrad(TexArray, Smp, Coord, DX, DY);
  UsedArray.WriteSamplerFeedbackGrad(TexArray, Smp, Coord, DX, DY);
}

// One point whose vertex shader writes at LOD Lod.
float4 LevelVS() : SV_Position {
  MinMip.WriteSamplerFeedbackLevel(Tex, Smp, UV, Lod);
  Used.WriteSamplerFeedbackLevel(Tex, Smp, UV, Lod);
  return float4(0, 0, 0.5, 1);
}

// A triangle covering the viewport.
float4 QuadVS(uint Id : SV_VertexID) : SV_Position {
  float2 P = float2((Id << 1) & 2, Id & 2);
  return float4(P * float2(2, -2) + float2(-1, 1), 0.5, 1);
}

// Pixel (x, y) writes at UV + (x + 0.5) * DX + (y + 0.5) * DY, so the
// derivatives are DX and DY.
float2 pixelUV(float4 P) { return UV + P.x * DX + P.y * DY; }

void ImplicitPS(float4 P : SV_Position) {
  MinMip.WriteSamplerFeedback(Tex, Smp, pixelUV(P));
  Used.WriteSamplerFeedback(Tex, Smp, pixelUV(P));
}

void ClampPS(float4 P : SV_Position) {
  MinMip.WriteSamplerFeedback(Tex, Smp, pixelUV(P), Lod);
  Used.WriteSamplerFeedback(Tex, Smp, pixelUV(P), Lod);
}

void BiasPS(float4 P : SV_Position) {
  MinMip.WriteSamplerFeedbackBias(Tex, Smp, pixelUV(P), Lod);
  Used.WriteSamplerFeedbackBias(Tex, Smp, pixelUV(P), Lod);
}

void ArrayPS(float4 P : SV_Position) {
  float3 Coord = float3(pixelUV(P), Slice);
  MinMipArray.WriteSamplerFeedback(TexArray, Smp, Coord);
  UsedArray.WriteSamplerFeedback(TexArray, Smp, Coord);
}
