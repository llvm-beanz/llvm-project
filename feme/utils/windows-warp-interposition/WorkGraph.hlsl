// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Work-graph fixtures for the W6 E6 wg-* probe modes (WarpWorkGraphProbe.cpp).
// Every node adds what it saw into fixed words of Out, so the probe's
// analytic oracle is independent of launch order and batching:
//
//   0-31    Grid32, Grid16 and Grid1: broadcasting over SV_DispatchGrid
//   32-37   Fixed: broadcasting over a fixed 2x3 grid
//   64-119  Coal and its input sharer Mirror (coalescing)
//   120-122 Coal's batch checks: bad counts, total records and largest batch
//   127     the largest WaveGetLaneCount of a thread or coalescing launch
//   128-133 ThreadN (thread launch)
//   136     EmptySink: empty records
//   140-147 node array Arr: slots 0 and 2 bound, IsValid of slots 0 to 3
//   148     NoInput: launches without input records
//   150-153 CrossFeed and Cross: FinishedCrossGroupSharing, barriers
//   156-167 Rec: recursion levels and IsValid per depth
//   168     Local: local root argument plus global root constant
//   172-175 Fixed: each thread's grid identity sums
//   176-180 Grid1Mirror: Grid1's entry records, shared

RWStructuredBuffer<uint> Out : register(u0);
cbuffer Globals : register(b0) { uint GlobalValue; };
cbuffer Locals : register(b1) { uint LocalValue; };

struct Grid32Record {
  uint3 grid : SV_DispatchGrid;
  uint base;
};
struct Grid16Record {
  uint base;
  uint16_t2 grid : SV_DispatchGrid;
};
struct Grid1Record {
  uint base;
  uint pad;
  uint grid : SV_DispatchGrid;
};
struct FixedRecord {
  uint base;
  uint children;
};
struct CoalRecord {
  uint index;
};
struct ThreadRecord {
  uint index;
  uint value;
};
struct ArrRecord {
  uint value;
};
struct [NodeTrackRWInputSharing] CrossRecord {
  uint counter;
};
struct RecRecord {
  uint depth;
};

[Shader("node")]
[NodeLaunch("broadcasting")]
[NodeMaxDispatchGrid(8, 2, 2)]
[NumThreads(2, 1, 1)]
void Grid32(DispatchNodeInputRecord<Grid32Record> input,
            uint3 gid : SV_GroupID) {
  uint3 grid = input.Get().grid;
  InterlockedAdd(Out[input.Get().base + gid.x + grid.x * (gid.y + grid.y * gid.z)],
                 1);
}

[Shader("node")]
[NodeLaunch("broadcasting")]
[NodeMaxDispatchGrid(4, 4, 1)]
[NumThreads(1, 1, 1)]
void Grid16(DispatchNodeInputRecord<Grid16Record> input,
            uint3 gid : SV_GroupID) {
  InterlockedAdd(Out[input.Get().base + gid.x + input.Get().grid.x * gid.y], 1);
}

[Shader("node")]
[NodeLaunch("broadcasting")]
[NodeMaxDispatchGrid(5, 1, 1)]
[NumThreads(1, 1, 1)]
void Grid1(DispatchNodeInputRecord<Grid1Record> input, uint3 gid : SV_GroupID) {
  InterlockedAdd(Out[input.Get().base + gid.x], 1);
}

// Shares the Grid1 entry's input records.
[Shader("node")]
[NodeLaunch("broadcasting")]
[NodeShareInputOf("Grid1")]
[NodeMaxDispatchGrid(5, 1, 1)]
[NumThreads(1, 1, 1)]
void Grid1Mirror(DispatchNodeInputRecord<Grid1Record> input,
                 uint3 gid : SV_GroupID) {
  InterlockedAdd(Out[176 + gid.x], input.Get().base);
}

[Shader("node")]
[NodeLaunch("broadcasting")]
[NodeDispatchGrid(2, 3, 1)]
[NumThreads(4, 1, 1)]
void Fixed(DispatchNodeInputRecord<FixedRecord> input, uint3 gid : SV_GroupID,
           uint gi : SV_GroupIndex, uint3 dtid : SV_DispatchThreadID,
           [MaxRecords(4)] NodeOutput<CoalRecord> Coal,
           [MaxRecords(1)] NodeOutput<ThreadRecord> ThreadN,
           [MaxRecords(2)] EmptyNodeOutput EmptySink,
           [MaxRecords(1)] [NodeArraySize(4)] [AllowSparseNodes]
           [NodeID("Arr")] NodeOutputArray<ArrRecord> Arr) {
  uint flat = gid.x + 2 * gid.y;
  if (gi == 0)
    InterlockedAdd(Out[input.Get().base + flat], 1);
  InterlockedAdd(Out[172 + gi], dtid.x + 8 * dtid.y);

  bool child = gi < input.Get().children;
  ThreadNodeOutputRecords<CoalRecord> coal =
      Coal.GetThreadNodeOutputRecords(child ? 1 : 0);
  if (child)
    coal.Get().index = 64 + flat * 4 + gi;
  coal.OutputComplete();

  GroupNodeOutputRecords<ThreadRecord> thread =
      ThreadN.GetGroupNodeOutputRecords(1);
  if (gi == 0) {
    thread.Get().index = 128 + flat;
    thread.Get().value = flat * 10;
  }
  thread.OutputComplete();

  EmptySink.GroupIncrementOutputCount(2);

  uint slot = (flat % 2) * 2;
  ThreadNodeOutputRecords<ArrRecord> arr =
      Arr[slot].GetThreadNodeOutputRecords(gi == 1 ? 1 : 0);
  if (gi == 1)
    arr.Get().value = flat;
  arr.OutputComplete();
  if (flat == 0 && gi < 4)
    Out[144 + gi] = Arr[gi].IsValid() ? 1 : 0;
}

[Shader("node")]
[NodeLaunch("coalescing")]
[NumThreads(8, 1, 1)]
void Coal([MaxRecords(8)] GroupNodeInputRecords<CoalRecord> input,
          uint gi : SV_GroupIndex) {
  uint count = input.Count();
  if (gi < count)
    InterlockedAdd(Out[input[gi].index], 1);
  if (gi == 0) {
    InterlockedOr(Out[120], count < 1 || count > 8 ? 1 : 0);
    InterlockedAdd(Out[121], count);
    InterlockedMax(Out[122], count);
    InterlockedMax(Out[127], WaveGetLaneCount());
  }
}

[Shader("node")]
[NodeLaunch("coalescing")]
[NodeShareInputOf("Coal")]
[NumThreads(8, 1, 1)]
void Mirror([MaxRecords(8)] GroupNodeInputRecords<CoalRecord> input,
            uint gi : SV_GroupIndex) {
  if (gi < input.Count())
    InterlockedAdd(Out[input[gi].index + 32], 1);
}

[Shader("node")]
[NodeLaunch("thread")]
void ThreadN(ThreadNodeInputRecord<ThreadRecord> input,
             [MaxRecords(1)] EmptyNodeOutput EmptySink) {
  InterlockedAdd(Out[input.Get().index], input.Get().value + 1);
  InterlockedMax(Out[127], WaveGetLaneCount());
  EmptySink.ThreadIncrementOutputCount(1);
}

[Shader("node")]
[NodeLaunch("coalescing")]
[NumThreads(1, 1, 1)]
void EmptySink([MaxRecords(8)] EmptyNodeInput input) {
  InterlockedAdd(Out[136], input.Count());
}

[Shader("node")]
[NodeLaunch("thread")]
[NodeID("Arr", 0)]
void Arr0(ThreadNodeInputRecord<ArrRecord> input) {
  InterlockedAdd(Out[140], 1);
}

[Shader("node")]
[NodeLaunch("thread")]
[NodeID("Arr", 2)]
void Arr2(ThreadNodeInputRecord<ArrRecord> input) {
  InterlockedAdd(Out[142], input.Get().value);
}

[Shader("node")]
[NodeLaunch("broadcasting")]
[NodeDispatchGrid(3, 1, 1)]
[NumThreads(1, 1, 1)]
void NoInput() {
  InterlockedAdd(Out[148], 1);
}

// Graph entries cannot declare [NodeTrackRWInputSharing], so each CrossFeed
// thread forwards its record to Cross.
[Shader("node")]
[NodeLaunch("thread")]
void CrossFeed(ThreadNodeInputRecord<CoalRecord> input,
               [MaxRecords(1)] NodeOutput<CrossRecord> Cross) {
  ThreadNodeOutputRecords<CrossRecord> cross =
      Cross.GetThreadNodeOutputRecords(1);
  cross.Get().counter = input.Get().index;
  cross.OutputComplete();
}

groupshared uint Shared[2];

[Shader("node")]
[NodeLaunch("broadcasting")]
[NodeDispatchGrid(4, 1, 1)]
[NumThreads(2, 1, 1)]
void Cross(globallycoherent RWDispatchNodeInputRecord<CrossRecord> input,
           uint gi : SV_GroupIndex) {
  Shared[gi] = gi + 1;
  if (gi == 0)
    InterlockedAdd(input.Get().counter, 1);
  Barrier(GROUP_SHARED_MEMORY, GROUP_SCOPE | GROUP_SYNC);
  Barrier(input, DEVICE_SCOPE);
  Barrier(Out, DEVICE_SCOPE);
  if (gi == 0)
    InterlockedAdd(Out[152], Shared[0] + Shared[1]);
  if (input.FinishedCrossGroupSharing() && gi == 0) {
    InterlockedAdd(Out[150], input.Get().counter);
    InterlockedAdd(Out[151], 1);
  }
}

[Shader("node")]
[NodeLaunch("broadcasting")]
[NodeDispatchGrid(1, 1, 1)]
[NumThreads(1, 1, 1)]
[NodeMaxRecursionDepth(3)]
void Rec(DispatchNodeInputRecord<RecRecord> input,
         [MaxRecords(1)] [NodeID("Rec")] NodeOutput<RecRecord> Next) {
  uint remaining = GetRemainingRecursionLevels();
  uint depth = input.Get().depth;
  InterlockedAdd(Out[156 + remaining], 1);
  InterlockedAdd(Out[160 + depth], 1);
  Out[164 + depth] = Next.IsValid() ? 1 : 0;
  ThreadNodeOutputRecords<RecRecord> next =
      Next.GetThreadNodeOutputRecords(remaining > 0 ? 1 : 0);
  if (remaining > 0)
    next.Get().depth = depth + 1;
  next.OutputComplete();
}

[Shader("node")]
[NodeLaunch("broadcasting")]
[NodeDispatchGrid(1, 1, 1)]
[NumThreads(1, 1, 1)]
[NodeLocalRootArgumentsTableIndex(0)]
void Local() {
  InterlockedAdd(Out[168], LocalValue + GlobalValue);
}
