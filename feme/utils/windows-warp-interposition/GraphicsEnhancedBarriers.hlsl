// Enhanced-barrier fixtures for the --graphics-pipeline enhanced-barriers,
// enhanced-layouts and enhanced-queues modes (W6 rows B2, B3 and B5). FillCS
// writes Seed + y * Width + x to slice Slice of the u1 view, ReadCS copies
// slice Slice of the t0 view to Out from element Offset, and StepCS replaces
// each of the first Count elements v of Out with v * 3 + Seed + index.

cbuffer Params : register(b0) {
  uint Seed;
  uint Slice;
  uint Offset;
  uint Count;
};

RWByteAddressBuffer Out : register(u0);
Texture2DArray<uint> Src : register(t0);
RWTexture2DArray<uint> Dst : register(u1);

[numthreads(8, 8, 1)]
void FillCS(uint3 Id : SV_DispatchThreadID) {
  uint W, H, Layers;
  Dst.GetDimensions(W, H, Layers);
  if (Id.x < W && Id.y < H)
    Dst[uint3(Id.xy, Slice)] = Seed + Id.y * W + Id.x;
}

[numthreads(8, 8, 1)]
void ReadCS(uint3 Id : SV_DispatchThreadID) {
  uint W, H, Layers, Levels;
  Src.GetDimensions(0, W, H, Layers, Levels);
  if (Id.x < W && Id.y < H)
    Out.Store((Offset + Id.y * W + Id.x) * 4, Src.Load(int4(Id.xy, Slice, 0)));
}

[numthreads(64, 1, 1)]
void StepCS(uint3 Id : SV_DispatchThreadID) {
  if (Id.x < Count)
    Out.Store(Id.x * 4, Out.Load(Id.x * 4) * 3 + Seed + Id.x);
}
