// Shader model 6.6 fixtures for WarpGraphicsSM66Probe.cpp, compiled at 6.6.
// Every shader writes its results to the root UAV Out; the probe computes the
// expected values analytically. The descriptor table and the heap slots match
// the probe's Context: slot N of the CBV/SRV/UAV heap is the table entry with
// the same index.

ByteAddressBuffer InRaw : register(t0);             // Heap slot 0.
StructuredBuffer<uint2> InStruct : register(t1);    // Heap slot 1.
Buffer<uint> InTyped : register(t2);                // Heap slot 2.
Texture2D<float> MipTex : register(t3);             // Heap slot 3.
cbuffer Constants : register(b0) {                  // Heap slot 4.
  uint4 K0;
  float4 K1;
};
RWByteAddressBuffer Out : register(u0);             // Root UAV.
RWTexture2D<uint64_t> Tex64 : register(u1);         // Heap slot 5.
RWTexture2D<uint2> Tex64Bits : register(u2);        // Heap slot 6.
RWBuffer<uint64_t> Buf64 : register(u3);            // Heap slot 7.
RWBuffer<uint2> Buf64Bits : register(u4);           // Heap slot 8.
RWStructuredBuffer<uint64_t> Struct64 : register(u5); // Heap slot 9.
RWTexture2D<float> FloatTex : register(u6);         // Heap slot 10.
RWStructuredBuffer<float> FloatBuf : register(u7);  // Heap slot 11.
RWByteAddressBuffer Scratch : register(u8);        // Heap slot 12.
SamplerState PointSampler : register(s0);           // Sampler slot 0.
SamplerState LinearSampler : register(s1);          // Sampler slot 1.

struct ConstantData {
  uint4 K0;
  float4 K1;
};

//===----------------------------------------------------------------------===//
// sm66-handles: register-bound resources, which DXC creates with
// CreateHandleFromBinding and AnnotateHandle at 6.6.
//===----------------------------------------------------------------------===//

void writeBound(uint Base) {
  Out.Store(Base + 0, InRaw.Load(4));
  Out.Store2(Base + 4, InStruct[3]);
  Out.Store(Base + 12, InTyped[5]);
  Out.Store(Base + 16, asuint(MipTex.Load(int3(1, 2, 1))));
  Out.Store4(Base + 20, K0);
  Out.Store(Base + 36, asuint(K1.y));
  Out.Store(Base + 40,
            asuint(MipTex.SampleLevel(PointSampler, float2(0.6, 0.3), 1)));
  Out.Store(Base + 44,
            asuint(MipTex.SampleLevel(LinearSampler, float2(0.5, 0.5), 2)));
  uint Width, Height, Levels;
  MipTex.GetDimensions(0, Width, Height, Levels);
  Out.Store3(Base + 48, uint3(Width, Height, Levels));
}

[numthreads(1, 1, 1)] void HandlesCS() { writeBound(0); }

struct VSOut {
  float4 Position : SV_Position;
  nointerpolation uint Value : VALUE;
};

// A triangle covering the whole viewport.
VSOut HandlesVS(uint Id : SV_VertexID) {
  VSOut V;
  float2 P = float2((Id << 1) & 2, Id & 2);
  V.Position = float4(P * float2(2, -2) + float2(-1, 1), 0, 1);
  V.Value = K0.w + InRaw.Load(0);
  return V;
}

void HandlesPS(VSOut V) {
  writeBound(512);
  Out.Store(512 + 60, V.Value);
}

//===----------------------------------------------------------------------===//
// sm66-heap: the same reads through ResourceDescriptorHeap and
// SamplerDescriptorHeap (CreateHandleFromHeap).
//===----------------------------------------------------------------------===//

void writeHeap(uint Base) {
  ByteAddressBuffer Raw = ResourceDescriptorHeap[0];
  StructuredBuffer<uint2> Struct = ResourceDescriptorHeap[1];
  Buffer<uint> Typed = ResourceDescriptorHeap[2];
  // Word 48 of the input is zero, so this is a dynamic index of slot 3.
  Texture2D<float> Tex = ResourceDescriptorHeap[InRaw.Load(48 * 4) + 3];
  ConstantBuffer<ConstantData> C = ResourceDescriptorHeap[4];
  SamplerState Point = SamplerDescriptorHeap[0];
  SamplerState Linear = SamplerDescriptorHeap[InRaw.Load(49 * 4)];
  Out.Store(Base + 0, Raw.Load(4));
  Out.Store2(Base + 4, Struct[3]);
  Out.Store(Base + 12, Typed[5]);
  Out.Store(Base + 16, asuint(Tex.Load(int3(1, 2, 1))));
  Out.Store4(Base + 20, C.K0);
  Out.Store(Base + 36, asuint(C.K1.y));
  Out.Store(Base + 40, asuint(Tex.SampleLevel(Point, float2(0.6, 0.3), 1)));
  Out.Store(Base + 44, asuint(Tex.SampleLevel(Linear, float2(0.5, 0.5), 2)));
  uint Width, Height, Levels;
  Tex.GetDimensions(0, Width, Height, Levels);
  Out.Store3(Base + 48, uint3(Width, Height, Levels));
}

[numthreads(1, 1, 1)] void HeapCS() {
  writeHeap(0);
  // A heap-indexed UAV.
  RWByteAddressBuffer Bits = ResourceDescriptorHeap[12];
  Bits.Store(0, 0x600d);
  DeviceMemoryBarrier();
  Out.Store(60, Bits.Load(0));
}

VSOut HeapVS(uint Id : SV_VertexID) {
  VSOut V;
  float2 P = float2((Id << 1) & 2, Id & 2);
  V.Position = float4(P * float2(2, -2) + float2(-1, 1), 0, 1);
  ConstantBuffer<ConstantData> C = ResourceDescriptorHeap[4];
  ByteAddressBuffer Raw = ResourceDescriptorHeap[0];
  V.Value = C.K0.w + Raw.Load(0);
  return V;
}

// Each pixel of the 4x4 viewport picks a sampler with a non-uniform index.
void HeapPS(VSOut V) {
  writeHeap(512);
  Out.Store(512 + 60, V.Value);
  uint2 Pixel = uint2(V.Position.xy);
  uint Index = (Pixel.x + Pixel.y) & 1;
  SamplerState S = SamplerDescriptorHeap[NonUniformResourceIndex(Index)];
  Texture2D<float> Tex = ResourceDescriptorHeap[NonUniformResourceIndex(3)];
  Out.Store(1024 + 4 * (Pixel.x + 4 * Pixel.y),
            asuint(Tex.SampleLevel(S, float2(0.375, 0.375), 2)));
}

//===----------------------------------------------------------------------===//
// sm66-atomic64: 64-bit atomics on raw, structured, typed, group-shared and
// heap-indexed resources. Four threads.
//===----------------------------------------------------------------------===//

groupshared uint64_t Shared64[2];
groupshared int64_t SharedSigned;

static const uint64_t C64 = 0x100000001ull;

[numthreads(4, 1, 1)] void Atomic64CS(uint I : SV_GroupIndex) {
  Tex64Bits[uint2(I, 0)] = uint2(0, 0);
  Tex64Bits[uint2(I, 1)] = uint2(0, 0);
  Buf64Bits[I] = I == 3 ? uint2(~0u, ~0u) : uint2(0, 0);
  Buf64Bits[I + 4] = uint2(0, 0);
  Struct64[I] = 0;
  if (I == 0) {
    Shared64[0] = 0;
    Shared64[1] = 0;
    SharedSigned = -100;
    Out.Store<uint64_t>(64, ~0ull);
  }
  AllMemoryBarrierWithGroupSync();

  uint Base = 256 + 64 * I;
  uint64_t Old;
  Out.InterlockedAdd64(0, C64, Old);
  Out.Store<uint64_t>(Base + 0, Old);
  Out.InterlockedMax64(8, int64_t(I) - 2);
  Out.InterlockedOr64(16, 1ull << (8 * I + 32));
  Out.InterlockedXor64(24, 0xffull << (16 * I));
  Out.InterlockedExchange64(32, (I + 1) * 0x1111111111ull, Old);
  Out.Store<uint64_t>(Base + 8, Old);
  Out.InterlockedCompareExchange64(40, 0, 0x123456789abcdef0ull + I, Old);
  Out.Store<uint64_t>(Base + 16, Old);
  Out.InterlockedMax64(48, 0x8000000000000000ull + I);
  Out.InterlockedMin64(56, int64_t(I) - 2);
  Out.InterlockedAnd64(64, ~(1ull << (I + 60)));

  InterlockedAdd(Shared64[0], C64);
  InterlockedMax(Shared64[1], 0x8000000000000000ull + I);
  InterlockedMax(SharedSigned, int64_t(I) - 2);

  RWStructuredBuffer<uint64_t> HeapStruct = ResourceDescriptorHeap[9];
  InterlockedAdd(HeapStruct[1], C64);
  InterlockedOr(Struct64[2], 1ull << (40 + I));

  InterlockedAdd(Tex64[uint2(1, 0)], C64);
  InterlockedMax(Tex64[uint2(2, 0)], 0x8000000000000000ull + I);
  InterlockedCompareExchange(Tex64[uint2(3, 0)], 0, 0xabcd00000000ull + I,
                             Old);
  Out.Store<uint64_t>(Base + 24, Old);
  InterlockedAdd(Buf64[2], C64);
  InterlockedAnd(Buf64[3], ~(1ull << (I + 60)));
  RWTexture2D<uint64_t> HeapTex = ResourceDescriptorHeap[5];
  InterlockedXor(HeapTex[uint2(0, 1)], 0xffull << (16 * I));
  RWBuffer<uint64_t> HeapBuf = ResourceDescriptorHeap[7];
  InterlockedExchange(HeapBuf[4], (I + 1) * 0x2222222222ull, Old);
  Out.Store<uint64_t>(Base + 32, Old);
  AllMemoryBarrierWithGroupSync();

  if (I == 0) {
    Out.Store<uint64_t>(72, Shared64[0]);
    Out.Store<uint64_t>(80, Shared64[1]);
    Out.Store<int64_t>(88, SharedSigned);
    Out.Store<uint64_t>(96, Struct64[1]);
    Out.Store<uint64_t>(104, Struct64[2]);
    Out.Store2(112, Tex64Bits[uint2(1, 0)]);
    Out.Store2(120, Tex64Bits[uint2(2, 0)]);
    Out.Store2(128, Tex64Bits[uint2(3, 0)]);
    Out.Store2(136, Buf64Bits[2]);
    Out.Store2(144, Buf64Bits[3]);
    Out.Store2(152, Tex64Bits[uint2(0, 1)]);
    Out.Store2(160, Buf64Bits[4]);
  }
}

//===----------------------------------------------------------------------===//
// sm66-pack: pack_u8/pack_s8, the clamping forms and unpack. Four threads.
//===----------------------------------------------------------------------===//

[numthreads(4, 1, 1)] void PackCS(uint I : SV_GroupIndex) {
  int4 V = int4(int(I) * 100 - 150, 300 - 200 * int(I), int(I * I) * 37 - 50,
                -int(I));
  uint Base = 16 * I;
  Out.Store(Base + 0, pack_u8(uint4(V)));
  Out.Store(Base + 4, pack_s8(V));
  Out.Store(Base + 8, pack_clamp_u8(V));
  Out.Store(Base + 12, pack_clamp_s8(V));
  uint P = 0x80ff7f01u ^ (I * 0x01020304u);
  Out.Store4(64 + 32 * I, unpack_u8u32(P));
  Out.Store4(64 + 32 * I + 16, uint4(unpack_s8s32(P)));
}

// The 16-bit forms, compiled with -enable-16bit-types.
#if __HLSL_ENABLE_16_BIT
[numthreads(4, 1, 1)] void HalfPackCS(uint I : SV_GroupIndex) {
  int16_t4 V = int16_t4(int(I) * 100 - 150, 300 - 200 * int(I),
                        int(I * I) * 37 - 50, -int(I));
  uint Base = 512 + 16 * I;
  Out.Store(Base + 0, pack_u8(uint16_t4(V)));
  Out.Store(Base + 4, pack_s8(V));
  Out.Store(Base + 8, pack_clamp_u8(V));
  Out.Store(Base + 12, pack_clamp_s8(V));
  uint P = 0x80ff7f01u ^ (I * 0x01020304u);
  Out.Store<uint16_t4>(576 + 16 * I, unpack_u8u16(P));
  Out.Store<int16_t4>(576 + 16 * I + 8, unpack_s8s16(P));
}
#endif

//===----------------------------------------------------------------------===//
// sm66-helper: IsHelperLane. The triangle covers only pixel (0, 0) of its
// quad, so the other three lanes of that quad are helpers.
//===----------------------------------------------------------------------===//

float4 HelperVS(uint Id : SV_VertexID) : SV_Position {
  Out.Store(4 * (128 + Id), 0x100 | uint(IsHelperLane()));
  // Pixel coordinates (0, 0), (1.5, 0) and (0, 1.5) in a 4x4 viewport.
  float2 P = Id == 0 ? float2(0, 0) : Id == 1 ? float2(1.5, 0) : float2(0, 1.5);
  return float4(P.x / 2 - 1, 1 - P.y / 2, 0, 1);
}

void HelperPS(float4 Position : SV_Position) {
  uint Helper = uint(IsHelperLane());
  uint2 Pixel = uint2(Position.xy);
  uint Base = 16 * (Pixel.x + 4 * Pixel.y);
  uint4 Quad = uint4(Helper, QuadReadAcrossX(Helper), QuadReadAcrossY(Helper),
                     QuadReadAcrossDiagonal(Helper));
  Out.Store4(Base, 0x100 | Quad);
  Out.InterlockedAdd(256, 1);
}

[numthreads(4, 1, 1)] void HelperCS(uint I : SV_GroupIndex) {
  Out.Store(4 * (136 + I), 0x100 | uint(IsHelperLane()));
}

//===----------------------------------------------------------------------===//
// sm66-wave-size: the WaveSize attribute.
//===----------------------------------------------------------------------===//

void writeWave() {
  Out.Store(0, WaveGetLaneCount());
  Out.InterlockedAdd(4, 1);
}

[WaveSize(4)][numthreads(8, 1, 1)] void Wave4CS() { writeWave(); }
[WaveSize(8)][numthreads(8, 1, 1)] void Wave8CS() { writeWave(); }
[WaveSize(16)][numthreads(8, 1, 1)] void Wave16CS() { writeWave(); }
[WaveSize(32)][numthreads(8, 1, 1)] void Wave32CS() { writeWave(); }
[WaveSize(64)][numthreads(8, 1, 1)] void Wave64CS() { writeWave(); }
[WaveSize(128)][numthreads(8, 1, 1)] void Wave128CS() { writeWave(); }

//===----------------------------------------------------------------------===//
// sm66-derivatives: derivatives and implicit-LOD sampling in compute, mesh and
// amplification shaders.
//===----------------------------------------------------------------------===//

// A 4x4 group forms 2x2 quads of threads.
[numthreads(4, 4, 1)] void DerivCS(uint3 T : SV_GroupThreadID) {
  float F = float(T.x * T.y + T.x * T.x);
  uint Base = 16 * (T.x + 4 * T.y);
  Out.Store4(Base, asuint(float4(ddx_fine(F), ddx_coarse(F), ddy_fine(F),
                                 ddy_coarse(F))));
  // Four texels of the 8x8 mip zero per thread select mip two. In a linear
  // group, ddy steps two threads, eight texels, and selects mip three.
  float2 UV = (float2(T.xy) + 0.25) * 0.5;
  Out.Store(256 + 4 * (T.x + 4 * T.y),
            asuint(MipTex.Sample(PointSampler, UV)));
  Out.Store(320 + 4 * (T.x + 4 * T.y),
            asuint(MipTex.CalculateLevelOfDetail(PointSampler, UV)));
  Out.Store(384 + 4 * (T.x + 4 * T.y),
            asuint(MipTex.SampleBias(PointSampler, UV, -1)));
}

// A one-dimensional group forms quads of four consecutive threads.
float2 linearDerivatives(uint I) {
  float F = float(I * I);
  return float2(ddx_fine(F), ddy_fine(F));
}

[numthreads(16, 1, 1)] void DerivLinearCS(uint I : SV_GroupIndex) {
  Out.Store2(512 + 8 * I, asuint(linearDerivatives(I)));
}

struct MeshVertex {
  float4 Position : SV_Position;
};

[outputtopology("triangle")][numthreads(4, 1, 1)] void
DerivMS(uint I : SV_GroupIndex, out vertices MeshVertex Verts[3],
        out indices uint3 Tris[1]) {
  SetMeshOutputCounts(0, 0);
  if (I < 3)
    Verts[I].Position = 0;
  Out.Store2(640 + 8 * I, asuint(linearDerivatives(I)));
  float2 UV = float2(float(I) + 0.25, 0.25) * 0.5;
  Out.Store(768 + 4 * I, asuint(MipTex.Sample(PointSampler, UV)));
}

struct Payload {
  uint Value;
};

groupshared Payload ASPayload;

[numthreads(4, 1, 1)] void DerivAS(uint I : SV_GroupIndex) {
  Out.Store2(704 + 8 * I, asuint(linearDerivatives(I)));
  float2 UV = float2(float(I) + 0.25, 0.25) * 0.5;
  Out.Store(784 + 4 * I, asuint(MipTex.Sample(PointSampler, UV)));
  ASPayload.Value = 7;
  DispatchMesh(1, 1, 1, ASPayload);
}

[outputtopology("triangle")][numthreads(1, 1, 1)] void
PayloadMS(in payload Payload P, out vertices MeshVertex Verts[3],
          out indices uint3 Tris[1]) {
  SetMeshOutputCounts(0, 0);
  for (uint V = 0; V < 3; ++V)
    Verts[V].Position = 0;
  Out.Store(800, P.Value);
}

//===----------------------------------------------------------------------===//
// sm66-float-atomics: bitwise float compare-and-store, compare-exchange and
// exchange. Four threads.
//===----------------------------------------------------------------------===//

groupshared float SharedFloat[2];

[numthreads(4, 1, 1)] void FloatAtomicCS(uint I : SV_GroupIndex) {
  RWStructuredBuffer<float> HeapFloat = ResourceDescriptorHeap[11];
  if (I == 0) {
    Out.Store(8, 0x7fc00001u);
    SharedFloat[0] = -0.0f;
    SharedFloat[1] = asfloat(0x7fc00002u);
    FloatTex[uint2(0, 0)] = 0.0f;
    FloatTex[uint2(1, 0)] = -0.0f;
    FloatTex[uint2(2, 0)] = 0.0f;
    HeapFloat[0] = 0.0f;
    HeapFloat[1] = -0.0f;
    FloatBuf[2] = 0.0f;
  }
  AllMemoryBarrierWithGroupSync();

  uint Base = 256 + 32 * I;
  float Old;
  // Zero bits match +0.0 but not -0.0.
  Out.InterlockedCompareStoreFloatBitwise(0, 0.0f, 1.5f);
  Out.InterlockedCompareStoreFloatBitwise(4, -0.0f, 2.5f);
  // A NaN matches its own bit pattern.
  Out.InterlockedCompareExchangeFloatBitwise(8, asfloat(0x7fc00001u), 3.5f,
                                             Old);
  Out.Store(Base + 0, asuint(Old));
  Out.InterlockedExchangeFloat(12, float(I) + 0.5f, Old);
  Out.Store(Base + 4, asuint(Old));

  InterlockedCompareStoreFloatBitwise(SharedFloat[0], 0.0f, 9.0f);
  InterlockedCompareExchangeFloatBitwise(SharedFloat[1], asfloat(0x7fc00002u),
                                         float(I) + 10.0f, Old);
  Out.Store(Base + 8, asuint(Old));

  InterlockedCompareExchangeFloatBitwise(FloatTex[uint2(0, 0)], 0.0f, 4.5f,
                                         Old);
  Out.Store(Base + 12, asuint(Old));
  InterlockedCompareStoreFloatBitwise(FloatTex[uint2(1, 0)], 0.0f, 5.5f);
  InterlockedExchange(FloatTex[uint2(2, 0)], float(I) + 0.25f, Old);
  Out.Store(Base + 16, asuint(Old));

  InterlockedCompareStoreFloatBitwise(HeapFloat[0], 0.0f, 6.5f);
  InterlockedCompareStoreFloatBitwise(HeapFloat[1], -0.0f, 7.5f);
  InterlockedExchange(FloatBuf[2], float(I) + 0.75f, Old);
  Out.Store(Base + 20, asuint(Old));
  AllMemoryBarrierWithGroupSync();

  if (I == 0) {
    Out.Store2(16, asuint(float2(SharedFloat[0], SharedFloat[1])));
    Out.Store3(24, asuint(float3(FloatTex[uint2(0, 0)], FloatTex[uint2(1, 0)],
                                 FloatTex[uint2(2, 0)])));
    Out.Store3(36, asuint(float3(HeapFloat[0], HeapFloat[1], FloatBuf[2])));
  }
}
