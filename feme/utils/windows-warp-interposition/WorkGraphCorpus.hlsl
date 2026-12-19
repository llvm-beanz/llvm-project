// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Work-graph corpus fixture for the W6 E6 wg-corpus probe mode
// (WarpWorkGraphProbe.cpp, row H2). The "Corpus" graph renders a 64 x 48
// image into Img[0, 3072) and six totals into Img[3072, 3078):
//
//   Frame   broadcasting entry over a fixed 8 x 6 grid of 8 x 8 tiles:
//           writes the background gradient (red and green), sends each disc
//           pixel to Disc and each stripe pixel to Stripe, and each tile
//           that holds disc pixels to Tile
//   Disc    thread launch: the disc's shade (blue); its brightest pixels
//           also count into Core
//   Halo    thread launch sharing Disc's input: the shade total again
//   Stripe  coalescing node array: slot 0 sets bit 24 and slot 1 bit 31,
//           alternating by tile
//   Tile    broadcasting over SV_DispatchGrid: one marker bit (28 to 30)
//           per group along the tile's top edge
//   Core    coalescing empty records: the bright-pixel count
//   Spiral  recursive thread launch entry: walks a turning path and counts
//           each visit (bits 25 to 27)
//
// Every write is an integer add into a field that cannot carry or an OR, so
// the image is independent of launch order and batching and the probe can
// render it on the CPU.

RWStructuredBuffer<uint> Img : register(u0);

static const uint Width = 64;
static const uint Height = 48;
static const uint Stats = Width * Height;

struct FrameRecord {
  uint cx, cy, r2, period;
};
struct PixelRecord {
  uint index, value;
};
struct TileRecord {
  uint grid : SV_DispatchGrid;
  uint tx, ty;
};
struct SpiralRecord {
  int x, y, dx, dy;
  uint steps;
};

groupshared uint DiscCount;

[Shader("node")]
[NodeLaunch("broadcasting")]
[NodeDispatchGrid(8, 6, 1)]
[NumThreads(8, 8, 1)]
void Frame(DispatchNodeInputRecord<FrameRecord> input,
           uint3 dtid : SV_DispatchThreadID, uint3 gid : SV_GroupID,
           uint gi : SV_GroupIndex,
           [MaxRecords(64)] NodeOutput<PixelRecord> Disc,
           [MaxRecords(64)] [NodeArraySize(2)] [NodeID("Stripe")]
           NodeOutputArray<PixelRecord> Stripe,
           [MaxRecords(1)] NodeOutput<TileRecord> Tile) {
  FrameRecord f = input.Get();
  uint x = dtid.x, y = dtid.y, index = y * Width + x;
  InterlockedAdd(Img[index], x * 4 | (y * 5) << 8);
  int dx = int(x) - int(f.cx), dy = int(y) - int(f.cy);
  uint d2 = uint(dx * dx + dy * dy);
  bool disc = d2 < f.r2;
  bool stripe = !disc && (x + y) % f.period < 2;
  uint slot = (gid.x + gid.y) & 1;

  ThreadNodeOutputRecords<PixelRecord> d =
      Disc.GetThreadNodeOutputRecords(disc ? 1 : 0);
  if (disc) {
    d.Get().index = index;
    d.Get().value = 255 - d2 * 255 / f.r2;
  }
  d.OutputComplete();
  ThreadNodeOutputRecords<PixelRecord> s =
      Stripe[slot].GetThreadNodeOutputRecords(stripe ? 1 : 0);
  if (stripe) {
    s.Get().index = index;
    s.Get().value = slot + 1;
  }
  s.OutputComplete();

  if (gi == 0)
    DiscCount = 0;
  Barrier(GROUP_SHARED_MEMORY, GROUP_SCOPE | GROUP_SYNC);
  if (disc)
    InterlockedAdd(DiscCount, 1);
  Barrier(GROUP_SHARED_MEMORY, GROUP_SCOPE | GROUP_SYNC);
  uint count = DiscCount;
  GroupNodeOutputRecords<TileRecord> t =
      Tile.GetGroupNodeOutputRecords(count > 0 ? 1 : 0);
  if (count > 0 && gi == 0) {
    t.Get().grid = min(1 + count / 24, 3);
    t.Get().tx = gid.x;
    t.Get().ty = gid.y;
  }
  t.OutputComplete();
}

[Shader("node")]
[NodeLaunch("thread")]
void Disc(ThreadNodeInputRecord<PixelRecord> input,
          [MaxRecords(1)] EmptyNodeOutput Core) {
  uint value = input.Get().value;
  InterlockedAdd(Img[input.Get().index], value << 16);
  InterlockedAdd(Img[Stats], value);
  Core.ThreadIncrementOutputCount(value > 200 ? 1 : 0);
}

[Shader("node")]
[NodeLaunch("thread")]
[NodeShareInputOf("Disc")]
void Halo(ThreadNodeInputRecord<PixelRecord> input) {
  InterlockedAdd(Img[Stats + 5], input.Get().value);
}

[Shader("node")]
[NodeLaunch("coalescing")]
[NodeID("Stripe", 0)]
[NumThreads(16, 1, 1)]
void Stripe0([MaxRecords(16)] GroupNodeInputRecords<PixelRecord> input,
             uint gi : SV_GroupIndex) {
  if (gi < input.Count()) {
    InterlockedOr(Img[input[gi].index], 1u << 24);
    InterlockedAdd(Img[Stats + 1], input[gi].value);
  }
}

[Shader("node")]
[NodeLaunch("coalescing")]
[NodeID("Stripe", 1)]
[NumThreads(4, 1, 1)]
void Stripe1([MaxRecords(4)] GroupNodeInputRecords<PixelRecord> input,
             uint gi : SV_GroupIndex) {
  if (gi < input.Count()) {
    InterlockedOr(Img[input[gi].index], 1u << 31);
    InterlockedAdd(Img[Stats + 1], input[gi].value);
  }
}

[Shader("node")]
[NodeLaunch("broadcasting")]
[NodeMaxDispatchGrid(3, 1, 1)]
[NumThreads(8, 1, 1)]
void Tile(DispatchNodeInputRecord<TileRecord> input, uint3 gid : SV_GroupID,
          uint gi : SV_GroupIndex) {
  uint index = input.Get().ty * 8 * Width + input.Get().tx * 8 + gi;
  InterlockedOr(Img[index], 1u << (28 + gid.x));
  if (gi == 0)
    InterlockedAdd(Img[Stats + 2], 1);
}

[Shader("node")]
[NodeLaunch("coalescing")]
[NumThreads(1, 1, 1)]
void Core([MaxRecords(8)] EmptyNodeInput input) {
  InterlockedAdd(Img[Stats + 4], input.Count());
}

[Shader("node")]
[NodeLaunch("thread")]
[NodeMaxRecursionDepth(15)]
void Spiral(ThreadNodeInputRecord<SpiralRecord> input,
            [MaxRecords(1)] [NodeID("Spiral")] NodeOutput<SpiralRecord> Next) {
  SpiralRecord r = input.Get();
  if (uint(r.x) < Width && uint(r.y) < Height)
    InterlockedAdd(Img[r.y * Width + r.x], 1u << 25);
  InterlockedAdd(Img[Stats + 3], 1);
  bool more = r.steps > 0 && GetRemainingRecursionLevels() > 0;
  ThreadNodeOutputRecords<SpiralRecord> next =
      Next.GetThreadNodeOutputRecords(more ? 1 : 0);
  if (more) {
    if (r.steps % 4 == 0) {
      int turn = r.dx;
      r.dx = -r.dy;
      r.dy = turn;
    }
    r.x += r.dx;
    r.y += r.dy;
    r.steps -= 1;
    next.Get() = r;
  }
  next.OutputComplete();
}
