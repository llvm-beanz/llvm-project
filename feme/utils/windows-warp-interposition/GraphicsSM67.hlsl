// Shader model 6.7 fixtures for WarpGraphicsSM67Probe.cpp, compiled at 6.7.
// Every shader writes its results to the root UAV Out; the probe computes the
// expected values analytically. The descriptor table and the heap slots match
// the probe's Context: slot N of the CBV/SRV/UAV heap is the table entry with
// the same index.

Texture2D<float> FloatTex : register(t0);          // Heap slot 0, 8x8, 4 mips.
Texture2D<uint> UintTex : register(t1);            // Heap slot 1, 8x8, 4 mips.
#ifdef __HLSL_ENABLE_16_BIT
Texture2D<uint16_t> Raw16 : register(t2);          // Heap slot 2, 4x4.
#endif
Texture2D<uint64_t> Raw64 : register(t3);          // Heap slot 3, 4x4.
Texture2DMS<uint> MSUintSrv : register(t4);        // Heap slot 4.
Texture2DMSArray<float> MSFloatSrv : register(t5); // Heap slot 5.
cbuffer Constants : register(b0) {                 // Heap slot 6.
  int4 OffX;
  int4 OffY;
};
RWByteAddressBuffer Out : register(u0);            // Root UAV.
RWTexture2DMS<uint, 4> MSUint : register(u1);      // Heap slot 7, 4x4.
RWTexture2DMSArray<float, 4> MSFloat : register(u2); // Heap slot 8, 4x4x2.
SamplerState PointSampler : register(s0);
SamplerState LinearSampler : register(s1);
SamplerComparisonState PointCmp : register(s2);    // LESS_EQUAL.
SamplerComparisonState LinearCmp : register(s3);   // LESS_EQUAL.

// The centre of texel (3, 3) and the corner it shares with texel (4, 4) of an
// 8x8 mip 0.
static const float2 Center33 = float2(3.5, 3.5) / 8;
static const float2 Corner44 = float2(4, 4) / 8;

//===----------------------------------------------------------------------===//
// sm67-texture-ops: GatherRaw, SampleCmpLevel, programmable (non-constant)
// texel offsets and integer-format sampling.
//===----------------------------------------------------------------------===//

[numthreads(4, 1, 1)] void TexOpsCS(uint I : SV_GroupIndex) {
  uint Base = 256 * I;
  int2 O = int2(OffX[I], OffY[I]);
  Out.Store(Base + 0, asuint(FloatTex.SampleLevel(PointSampler, Center33, 0, O)));
  Out.Store(Base + 4, asuint(FloatTex.Load(int3(3, 3, 0), O)));
  Out.Store(Base + 8, asuint(FloatTex.SampleGrad(PointSampler, Center33,
                                                 float2(0, 0), float2(0, 0), O)));
  Out.Store4(Base + 12, asuint(FloatTex.Gather(PointSampler, Corner44, O)));
  Out.Store(Base + 28, asuint(FloatTex.SampleCmpLevel(
                           PointCmp, Center33, 1013.0 + 2 * I, 1.0, O)));
  Out.Store(Base + 32, asuint(FloatTex.SampleCmpLevel(
                           LinearCmp, Corner44, 50.0 + 6 * I, 0.0)));
  Out.Store(Base + 36, asuint(FloatTex.SampleCmpLevel(
                           PointCmp, Center33, 2000.0 + I, 2.0)));
  Out.Store(Base + 40, UintTex.SampleLevel(PointSampler, Center33, 1));
  Out.Store(Base + 44, UintTex.SampleLevel(PointSampler, Center33, 0, O));
  Out.Store(Base + 48, UintTex.SampleGrad(PointSampler, Center33,
                                          float2(0.25, 0), float2(0, 0.25)));
  Out.Store(Base + 52, UintTex.Sample(PointSampler, Center33));
  Out.Store(Base + 56, UintTex.SampleBias(PointSampler, Center33, 1.5));
  Out.Store4(Base + 60, UintTex.GatherRaw(PointSampler, Corner44, O));
  Out.Store<uint64_t4>(Base + 80,
                       Raw64.GatherRaw(PointSampler, float2(0.5, 0.5)));
  Out.Store<uint64_t4>(Base + 112,
                       Raw64.GatherRaw(PointSampler, float2(0.5, 0.5), O));
}

#ifdef __HLSL_ENABLE_16_BIT
[numthreads(4, 1, 1)] void HalfRawCS(uint I : SV_GroupIndex) {
  int2 O = int2(OffX[I], OffY[I]);
  Out.Store<uint16_t4>(1024 + 8 * I,
                       Raw16.GatherRaw(PointSampler, float2(0.5, 0.5), O));
}
#endif

//===----------------------------------------------------------------------===//
// sm67-msaa-uav: writeable multisampled textures. MSAAWriteCS writes every
// sample through RWTexture2DMS and RWTexture2DMSArray, reads another thread's
// samples back through them, and MSAAReadCS reads them through SRVs.
//===----------------------------------------------------------------------===//

uint uintSample(uint2 P, uint S) { return 0xa0000 + 0x1000 * S + P.x + 16 * P.y; }
float floatSample(uint2 P, uint L, uint S) {
  return float(100 * L + 10 * S + P.x + 4 * P.y) + 0.5;
}

[numthreads(4, 4, 1)] void MSAAWriteCS(uint3 T : SV_GroupThreadID) {
  uint2 P = T.xy;
  [unroll] for (uint S = 0; S < 4; ++S) {
    MSUint.sample[S][P] = uintSample(P, S);
    [unroll] for (uint L = 0; L < 2; ++L)
      MSFloat.sample[S][uint3(P, L)] = floatSample(P, L, S);
  }
  DeviceMemoryBarrierWithGroupSync();
  uint2 N = 3 - P;
  uint Base = 64 * (P.x + 4 * P.y);
  [unroll] for (uint S = 0; S < 4; ++S) {
    Out.Store(Base + 4 * S, MSUint.Load(N, S));
    [unroll] for (uint L = 0; L < 2; ++L)
      Out.Store(Base + 16 + 4 * (2 * S + L),
                asuint(MSFloat.sample[S][uint3(N, L)]));
  }
  if (P.x == 0 && P.y == 0) {
    uint W, H, Samples, Layers;
    MSUint.GetDimensions(W, H, Samples);
    Out.Store3(1024, uint3(W, H, Samples));
    MSFloat.GetDimensions(W, H, Layers, Samples);
    Out.Store4(1036, uint4(W, H, Layers, Samples));
  }
}

[numthreads(4, 4, 1)] void MSAAReadCS(uint3 T : SV_GroupThreadID) {
  uint2 P = T.xy;
  uint Base = 2048 + 64 * (P.x + 4 * P.y);
  [unroll] for (uint S = 0; S < 4; ++S) {
    Out.Store(Base + 4 * S, MSUintSrv.Load(P, S));
    [unroll] for (uint L = 0; L < 2; ++L)
      Out.Store(Base + 16 + 4 * (2 * S + L),
                asuint(MSFloatSrv.Load(uint3(P, L), S)));
  }
}

//===----------------------------------------------------------------------===//
// sm67-quad-vote: QuadAny and QuadAll in compute (quads of four consecutive
// threads), in a fully covered pixel quad grid and in a quad of helper lanes.
//===----------------------------------------------------------------------===//

uint vote(bool A, bool B) { return uint(QuadAny(A)) | uint(QuadAll(B)) << 1; }

[numthreads(16, 1, 1)] void QuadVoteCS(uint I : SV_GroupIndex) {
  Out.Store(4 * I, vote(I == 1 || I == 6 || I == 14, I != 9 && I != 13));
}

// A triangle covering the whole 4x4 viewport.
float4 FullVS(uint Id : SV_VertexID) : SV_Position {
  float2 P = float2((Id << 1) & 2, Id & 2);
  return float4(P * float2(2, -2) + float2(-1, 1), 0, 1);
}

void QuadVotePS(float4 Position : SV_Position) {
  uint2 P = uint2(Position.xy);
  bool A = (P.x == 1 && P.y == 2) || (P.x == 3 && P.y == 0);
  bool B = !(P.x == 0 && P.y == 3);
  Out.Store(256 + 4 * (P.x + 4 * P.y), vote(A, B));
}

// The triangle covers only pixel (0, 0) of its quad, so the other three lanes
// of that quad are helpers.
float4 HelperVS(uint Id : SV_VertexID) : SV_Position {
  float2 P = Id == 0 ? float2(0, 0) : Id == 1 ? float2(1.5, 0) : float2(0, 1.5);
  return float4(P.x / 2 - 1, 1 - P.y / 2, 0, 1);
}

void QuadHelperPS(float4 Position : SV_Position) {
  uint2 P = uint2(Position.xy);
  bool Helper = IsHelperLane();
  Out.Store(512 + 4 * (P.x + 4 * P.y),
            0x100 | vote(Helper, !Helper) | uint(QuadAll(Helper || !Helper)) << 2);
}

//===----------------------------------------------------------------------===//
// sm67-helper-lanes: wave operations skip helper lanes unless the pixel shader
// opts in with [WaveOpsIncludeHelperLanes].
//===----------------------------------------------------------------------===//

void writeWaveHelpers(uint Base) {
  bool Helper = IsHelperLane();
  uint4 Ballot = WaveActiveBallot(Helper);
  Out.Store4(Base, uint4(WaveActiveCountBits(true),
                         WaveActiveSum(uint(Helper)),
                         uint(WaveActiveAnyTrue(Helper)), Ballot.x));
  Out.Store(Base + 16, WavePrefixCountBits(true));
  Out.Store(Base + 20, uint(WaveIsFirstLane()));
}

void ExcludePS(float4 Position : SV_Position) { writeWaveHelpers(0); }

[WaveOpsIncludeHelperLanes] void IncludePS(float4 Position : SV_Position) {
  writeWaveHelpers(32);
}
