// Shader model 6.8 fixtures for WarpGraphicsSM68Probe.cpp, compiled at 6.8.
// Every shader writes its results to the root UAV Out; the probe computes the
// expected values analytically.

Texture2D<float> Depth : register(t0);   // Table slot 0, 8x8, 4 mips.
ByteAddressBuffer Refs : register(t1);   // Root SRV: comparison references.
RWByteAddressBuffer Out : register(u0);  // Root UAV.
SamplerComparisonState Cmp : register(s0); // Point, LESS_EQUAL, clamp.
cbuffer DrawInfo : register(b0) { uint DrawIndex; }; // Root constant.

//===----------------------------------------------------------------------===//
// sm68-sample-cmp: SampleCmpBias in a pixel shader (whose implicit LOD is 1)
// and SampleCmpGrad in a compute shader, each with an offset and a MinLOD
// clamp case. Every case compares against the probe's reference R (the
// expected texel) and R + 0.5, which pass and fail exactly when the right
// texel of the right mip is read.
//===----------------------------------------------------------------------===//

static const uint Cases = 5;

void storeCmp(uint Base, uint Index, uint Case, float A, float B) {
  uint Slot = Base + 8 * (Cases * Index + Case);
  Out.Store2(Slot, asuint(float2(A, B)));
}

float ref(uint Base, uint Index, uint Case) {
  return asfloat(Refs.Load(Base + 4 * (Cases * Index + Case)));
}

// A triangle covering the whole 4x4 viewport.
float4 CmpVS(uint V : SV_VertexID) : SV_Position {
  float2 P = float2((V << 1) & 2, V & 2);
  return float4(P * float2(2, -2) + float2(-1, 1), 0, 1);
}

void CmpBiasPS(float4 P : SV_Position) {
  uint I = uint(P.x) + 4 * uint(P.y);
  float2 UV = P.xy / 4;
  const float Bias[3] = {-1.0, 0.0, 1.0};
  for (uint K = 0; K < 3; ++K) {
    float R = ref(0, I, K);
    storeCmp(0, I, K, Depth.SampleCmpBias(Cmp, UV, R, Bias[K]),
             Depth.SampleCmpBias(Cmp, UV, R + 0.5, Bias[K]));
  }
  float R3 = ref(0, I, 3), R4 = ref(0, I, 4);
  storeCmp(0, I, 3, Depth.SampleCmpBias(Cmp, UV, R3, -1.0, int2(1, -1)),
           Depth.SampleCmpBias(Cmp, UV, R3 + 0.5, -1.0, int2(1, -1)));
  storeCmp(0, I, 4, Depth.SampleCmpBias(Cmp, UV, R4, -1.0, int2(0, 0), 2.0),
           Depth.SampleCmpBias(Cmp, UV, R4 + 0.5, -1.0, int2(0, 0), 2.0));
}

[numthreads(16, 1, 1)] void CmpGradCS(uint I : SV_GroupIndex) {
  float2 UV = (float2(I % 4, I / 4) + 0.5) / 4;
  const float Step[3] = {1.0 / 8, 2.0 / 8, 4.0 / 8};
  for (uint K = 0; K < 3; ++K) {
    float R = ref(512, I, K);
    float2 DX = float2(Step[K], 0), DY = float2(0, Step[K]);
    storeCmp(1024, I, K, Depth.SampleCmpGrad(Cmp, UV, R, DX, DY),
             Depth.SampleCmpGrad(Cmp, UV, R + 0.5, DX, DY));
  }
  float2 DX = float2(1.0 / 8, 0), DY = float2(0, 1.0 / 8);
  float R3 = ref(512, I, 3), R4 = ref(512, I, 4);
  storeCmp(1024, I, 3, Depth.SampleCmpGrad(Cmp, UV, R3, DX, DY, int2(-1, 1)),
           Depth.SampleCmpGrad(Cmp, UV, R3 + 0.5, DX, DY, int2(-1, 1)));
  storeCmp(1024, I, 4,
           Depth.SampleCmpGrad(Cmp, UV, R4, DX, DY, int2(0, 0), 1.0),
           Depth.SampleCmpGrad(Cmp, UV, R4 + 0.5, DX, DY, int2(0, 0), 1.0));
}

//===----------------------------------------------------------------------===//
// sm68-start-location: SV_StartVertexLocation and SV_StartInstanceLocation
// for direct, indexed and indirect draws. Each vertex records the draw's
// values in a slot picked by the draw index, instance and vertex IDs.
//===----------------------------------------------------------------------===//

float4 StartVS(uint V : SV_VertexID, uint Inst : SV_InstanceID,
               int StartVertex : SV_StartVertexLocation,
               uint StartInstance : SV_StartInstanceLocation)
    : SV_Position {
  uint Slot = 256 * DrawIndex + 64 * Inst + 16 * (V & 3);
  Out.Store4(Slot, uint4(asuint(StartVertex), StartInstance, V, Inst + 1));
  return float4(2, 2, 2, 1);
}

//===----------------------------------------------------------------------===//
// sm68-wave-size-range: the ranged WaveSize attribute. WARP runs four-lane
// waves, so only ranges containing 4 are accepted.
//===----------------------------------------------------------------------===//

void writeWave() {
  uint I = WaveGetLaneIndex();
  Out.Store(4 * I, WaveGetLaneCount());
  Out.Store(64 + 4 * I, WaveActiveCountBits(true));
}

[WaveSize(4, 16, 8)][numthreads(8, 1, 1)] void Range4To16CS() { writeWave(); }
[WaveSize(4, 64)][numthreads(8, 1, 1)] void Range4To64CS() { writeWave(); }
[WaveSize(8, 16)][numthreads(8, 1, 1)] void Range8To16CS() { writeWave(); }
[WaveSize(16, 128, 32)][numthreads(8, 1, 1)] void Range16To128CS() {
  writeWave();
}

//===----------------------------------------------------------------------===//
// sm68-barriers: BarrierByMemoryType and BarrierByMemoryHandle. Threads
// exchange values through groupshared memory and through the UAV across
// waves, which only the group-synchronizing barriers order; the remaining
// forms carry no synchronization and only have to compile and run.
//===----------------------------------------------------------------------===//

groupshared uint Shared[64];

[numthreads(64, 1, 1)] void BarrierCS(uint I : SV_GroupIndex) {
  Shared[I] = 0x1000 + I;
  Barrier(GROUP_SHARED_MEMORY, GROUP_SYNC | GROUP_SCOPE);
  uint A = Shared[63 - I];
  Barrier(GROUP_SHARED_MEMORY, GROUP_SYNC);
  Shared[I] = 0x2000 + A;
  Out.Store(4 * I, 0x3000 + I);
  Barrier(UAV_MEMORY, GROUP_SYNC | GROUP_SCOPE);
  uint B = Out.Load(4 * ((I + 17) % 64));
  Barrier(ALL_MEMORY, GROUP_SYNC);
  uint C = Shared[(I + 5) % 64];
  Out.Store(256 + 4 * I, 0x4000 + I);
  Barrier(Out, GROUP_SYNC | DEVICE_SCOPE);
  uint D = Out.Load(256 + 4 * ((I + 31) % 64));
  Barrier(UAV_MEMORY, DEVICE_SCOPE);
  Barrier(Out, DEVICE_SCOPE);
  Out.Store4(512 + 16 * I, uint4(A, B, C, D));
}
