// Tiled-resource fixtures for the --graphics-pipeline tiled-* modes. Every
// entry shares one root signature: constants at b0, a table of SRVs t0-t3,
// a table of UAVs u0-u2 and a table holding sampler s0.

cbuffer Params : register(b0) {
  uint Base;
  uint Count;
  uint Width;
  uint Mip;
  float Lod;
  float Clamp;
  uint Height;
  uint Pad;
};

ByteAddressBuffer SrcBuf : register(t0);
Texture2D<uint> UintTex : register(t1);
Texture2D<float4> FloatTex : register(t2);
Texture3D<uint> UintVol : register(t3);
RWByteAddressBuffer DstBuf : register(u0);
RWByteAddressBuffer OutBuf : register(u1);
RWTexture2D<uint> RWTex : register(u2);
SamplerState Smp : register(s0);

// Writes Base + i to dword i of the u0 buffer.
[numthreads(64, 1, 1)] void FillCS(uint I : SV_DispatchThreadID) {
  if (I < Count)
    DstBuf.Store(I * 4, Base + I);
}

// Copies dword i of t0 and whether that load was fully mapped to u1.
[numthreads(64, 1, 1)] void ReadCS(uint I : SV_DispatchThreadID) {
  if (I < Count) {
    uint Status;
    uint V = SrcBuf.Load(I * 4, Status);
    OutBuf.Store2(I * 8, uint2(V, CheckAccessFullyMapped(Status) ? 1 : 0));
  }
}

// Loads texel (x, y) of mip Mip of t1 with its residency.
[numthreads(8, 8, 1)] void TexLoadCS(uint3 P : SV_DispatchThreadID) {
  if (P.x < Width && P.y < Height) {
    uint Status;
    uint V = UintTex.Load(int3(P.xy, Mip), int2(0, 0), Status);
    OutBuf.Store2((P.y * Width + P.x) * 8,
                  uint2(V, CheckAccessFullyMapped(Status) ? 1 : 0));
  }
}

// Loads texel (x, y, z) of mip Mip of the t3 volume with its residency.
[numthreads(4, 4, 4)] void VolLoadCS(uint3 P : SV_DispatchThreadID) {
  if (P.x < Width && P.y < Height && P.z < Count) {
    uint Status;
    uint V = UintVol.Load(int4(P, Mip), int3(0, 0, 0), Status);
    OutBuf.Store2(((P.z * Height + P.y) * Width + P.x) * 8,
                  uint2(V, CheckAccessFullyMapped(Status) ? 1 : 0));
  }
}

// Writes Base + y * Width + x to texel (x, y) of the u2 texture.
[numthreads(8, 8, 1)] void TexWriteCS(uint3 P : SV_DispatchThreadID) {
  if (P.x < Width && P.y < Height)
    RWTex[P.xy] = Base + P.y * Width + P.x;
}

// Samples t2 at the centre of cell (x, y) of a Width x Height grid at Lod,
// with the status of that sample.
[numthreads(8, 8, 1)] void SampleCS(uint3 P : SV_DispatchThreadID) {
  if (P.x < Width && P.y < Height) {
    uint Status;
    float2 UV = (float2(P.xy) + 0.5) / float2(Width, Height);
    float4 V = FloatTex.SampleLevel(Smp, UV, Lod, int2(0, 0), Status);
    uint I = (P.y * Width + P.x) * 20;
    OutBuf.Store4(I, asuint(V));
    OutBuf.Store(I + 16, CheckAccessFullyMapped(Status) ? 1 : 0);
  }
}

struct VSOut {
  float4 Pos : SV_Position;
  float2 UV : TEXCOORD;
};

VSOut QuadVS(uint Id : SV_VertexID) {
  VSOut Out;
  float2 T = float2((Id << 1) & 2, Id & 2);
  Out.Pos = float4(T * float2(2, -2) + float2(-1, 1), 0, 1);
  Out.UV = T;
  return Out;
}

// Samples t2 with the implicit LOD clamped to at least Clamp.
float4 ClampPS(VSOut In) : SV_Target {
  uint Status;
  float4 V = FloatTex.Sample(Smp, In.UV, int2(0, 0), Clamp, Status);
  return float4(V.x, V.y, CheckAccessFullyMapped(Status) ? 1 : 0, 1);
}

// Samples t2 with the implicit LOD and no clamp.
float4 PlainPS(VSOut In) : SV_Target {
  uint Status;
  float4 V = FloatTex.Sample(Smp, In.UV, int2(0, 0), 0.0f, Status);
  return float4(V.x, V.y, CheckAccessFullyMapped(Status) ? 1 : 0, 1);
}

// tiled-msaa reads every sample of a multisample texture through its own
// root signature in space 1: element (x, y, z, s) to word
// ((z * H + y) * W + x) * S + s.
cbuffer MsParams : register(b0, space1) {
  uint MsWidth;
  uint MsHeight;
  uint MsSamples;
};
Texture2DMSArray<uint> MsTex : register(t0, space1);
RWByteAddressBuffer MsOut : register(u0, space1);

[numthreads(8, 8, 1)] void MsLoadCS(uint3 P : SV_DispatchThreadID) {
  if (P.x < MsWidth && P.y < MsHeight)
    for (uint S = 0; S < MsSamples; ++S)
      MsOut.Store((((P.z * MsHeight + P.y) * MsWidth + P.x) * MsSamples + S) *
                      4,
                  MsTex.Load(P, S));
}