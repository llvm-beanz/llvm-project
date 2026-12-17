// Residency-status fixtures for the --graphics-pipeline tiled-residency
// modes, compiled as DXIL ahead of time and as DXBC at run time. They share
// the tiled-* root signature: constants at b0, SRVs t0-t3, UAVs u0-u2 and
// sampler s0. Thread i reads case i (four dwords) from u0 and writes the
// status of one access with it and whether that status is fully mapped to
// u1 as two dwords.

cbuffer Params : register(b0) {
  uint Op;
  uint Count;
  uint Pad0;
  uint Pad1;
  uint Pad2;
  uint Pad3;
  uint Pad4;
  uint Pad5;
};

ByteAddressBuffer RawBuf : register(t0);
Buffer<uint> TypedBuf : register(t1);
Texture2D<float> Tex : register(t2);
StructuredBuffer<uint2> StructBuf : register(t3);
RWByteAddressBuffer Cases : register(u0);
RWByteAddressBuffer Out : register(u1);
SamplerState Smp : register(s0);

uint access(uint4 C) {
  float2 UV = asfloat(C.xy);
  uint Status = 0;
  float F;
  float4 G;
  uint4 U;
  switch (Op) {
  case 0:
    F = Tex.SampleLevel(Smp, UV, asfloat(C.z), int2(0, 0), Status);
    break;
  case 1:
    F = Tex.SampleGrad(Smp, UV, float2(asfloat(C.z), 0),
                       float2(0, asfloat(C.w)), int2(0, 0), 0.0f, Status);
    break;
  case 2:
    G = Tex.Gather(Smp, UV, int2(0, 0), Status);
    break;
  case 3:
    F = Tex.Load(int3(C.xyz), int2(0, 0), Status);
    break;
  case 4:
    F = Tex.Load(int3(C.xyz), int2(1, 0), Status);
    break;
  case 5:
    F = Tex.SampleLevel(Smp, UV, asfloat(C.z), int2(-1, 2), Status);
    break;
  case 6:
    U.x = RawBuf.Load(C.x, Status);
    break;
  case 7:
    U = RawBuf.Load4(C.x, Status);
    break;
  case 8:
    U.x = TypedBuf.Load(C.x, Status);
    break;
  case 9:
    U.xy = StructBuf.Load(C.x, Status);
    break;
  }
  return Status;
}

[numthreads(64, 1, 1)] void ResidencyCS(uint I : SV_DispatchThreadID) {
  if (I < Count) {
    uint Status = access(Cases.Load4(I * 16));
    Out.Store2(I * 8, uint2(Status, CheckAccessFullyMapped(Status) ? 1 : 0));
  }
}

// The comparison sampler shares s0 with Smp, so it has its own entry.
SamplerComparisonState Cmp : register(s0);

[numthreads(64, 1, 1)] void ResidencyCmpCS(uint I : SV_DispatchThreadID) {
  if (I < Count) {
    uint4 C = Cases.Load4(I * 16);
    float2 UV = asfloat(C.xy);
    uint Status = 0;
    float F;
    float4 G;
    if (Op == 0)
      F = Tex.SampleCmpLevelZero(Cmp, UV, 0.5f, int2(0, 0), Status);
    else
      G = Tex.GatherCmp(Cmp, UV, 0.5f, int2(0, 0), Status);
    Out.Store2(I * 8, uint2(Status, CheckAccessFullyMapped(Status) ? 1 : 0));
  }
}
