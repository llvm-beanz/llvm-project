// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Work-graph limit and invalid-input fixtures for the W6 E6 wg-limits mode and
// the invalid-input modes (WarpWorkGraphProbe.cpp, rows G1 to G6). The probe
// links each group of nodes into its own graph:
//
//   "Limits"  Big, Coal256, GridMax and Deep: G6's API limits at their
//             spec values (Out 0-15)
//   "Overrun" Big, OverAlloc, OverIndex, Sink and Slot0/Slot1: invalid
//             backing memory and input (Out 0-1), allocations past
//             MaxRecords and an output index past the array (Out 16-31)
//   "TooDeep" Deeper: recursion one level past the 32-level depth limit

RWStructuredBuffer<uint> Out : register(u0);

// A 32 KiB record, the largest input record, and 32 KiB of groupshared
// memory, the most a node may use.
struct BigRecord {
  uint grid : SV_DispatchGrid;
  uint words[8191];
};
groupshared uint BigShared[8192];

[Shader("node")]
[NodeLaunch("broadcasting")]
[NodeMaxDispatchGrid(2, 1, 1)]
[NumThreads(64, 1, 1)]
void Big(DispatchNodeInputRecord<BigRecord> input, uint gi : SV_GroupIndex,
         uint3 gid : SV_GroupID) {
  for (uint I = gi; I < 8192; I += 64)
    BigShared[I] = I;
  GroupMemoryBarrierWithGroupSync();
  if (gi == 0) {
    InterlockedAdd(Out[0], 1);
    InterlockedAdd(Out[1], input.Get().words[8190] + BigShared[8191]);
  }
}

// The largest coalescing batch, 256 records.
struct CountRecord {
  uint value;
};

[Shader("node")]
[NodeLaunch("coalescing")]
[NumThreads(256, 1, 1)]
void Coal256([MaxRecords(256)] GroupNodeInputRecords<CountRecord> input,
             uint gi : SV_GroupIndex) {
  if (gi < input.Count())
    InterlockedAdd(Out[2], input[gi].value);
  if (gi == 0) {
    InterlockedAdd(Out[3], input.Count());
    InterlockedMax(Out[4], input.Count());
  }
}

// The largest dispatch grid dimension, 65535 groups.
struct GridRecord {
  uint grid : SV_DispatchGrid;
};

[Shader("node")]
[NodeLaunch("broadcasting")]
[NodeMaxDispatchGrid(65535, 1, 1)]
[NumThreads(1, 1, 1)]
void GridMax(DispatchNodeInputRecord<GridRecord> input,
             uint3 gid : SV_GroupID) {
  InterlockedAdd(Out[5], 1);
  InterlockedMax(Out[6], gid.x);
}

// A node recursing through every one of the 32 levels.
struct LevelRecord {
  uint level;
};

[Shader("node")]
[NodeLaunch("thread")]
[NodeMaxRecursionDepth(31)]
void Deep(ThreadNodeInputRecord<LevelRecord> input,
          [MaxRecords(1)] [NodeID("Deep")] NodeOutput<LevelRecord> Next) {
  uint level = input.Get().level;
  InterlockedAdd(Out[7], 1);
  InterlockedMax(Out[8], level);
  bool more = GetRemainingRecursionLevels() > 0;
  ThreadNodeOutputRecords<LevelRecord> next =
      Next.GetThreadNodeOutputRecords(more ? 1 : 0);
  if (more)
    next.Get().level = level + 1;
  next.OutputComplete();
}

[Shader("node")]
[NodeLaunch("thread")]
[NodeMaxRecursionDepth(32)]
void Deeper(ThreadNodeInputRecord<LevelRecord> input,
            [MaxRecords(1)] [NodeID("Deeper")] NodeOutput<LevelRecord> Next) {
  InterlockedAdd(Out[9], 1);
  bool more = GetRemainingRecursionLevels() > 0;
  ThreadNodeOutputRecords<LevelRecord> next =
      Next.GetThreadNodeOutputRecords(more ? 1 : 0);
  if (more)
    next.Get().level = input.Get().level + 1;
  next.OutputComplete();
}

// G2: each of four threads allocates one record against MaxRecords(2).
[Shader("node")]
[NodeLaunch("broadcasting")]
[NodeDispatchGrid(1, 1, 1)]
[NumThreads(4, 1, 1)]
void OverAlloc(uint gi : SV_GroupIndex,
               [MaxRecords(2)] NodeOutput<CountRecord> Sink) {
  ThreadNodeOutputRecords<CountRecord> sink =
      Sink.GetThreadNodeOutputRecords(1);
  sink.Get().value = 1u << gi;
  sink.OutputComplete();
  InterlockedAdd(Out[16], 1);
}

[Shader("node")]
[NodeLaunch("coalescing")]
[NumThreads(4, 1, 1)]
void Sink([MaxRecords(4)] GroupNodeInputRecords<CountRecord> input,
          uint gi : SV_GroupIndex) {
  if (gi < input.Count()) {
    InterlockedAdd(Out[17], 1);
    InterlockedOr(Out[18], input[gi].value);
  }
}

// G2: an output index from the record, past the two-node array when the
// record says so.
struct SlotRecord {
  uint slot;
};

[Shader("node")]
[NodeLaunch("broadcasting")]
[NodeDispatchGrid(1, 1, 1)]
[NumThreads(1, 1, 1)]
void OverIndex(DispatchNodeInputRecord<SlotRecord> input,
               [MaxRecords(1)] [NodeArraySize(2)] [NodeID("Slot")]
               NodeOutputArray<CountRecord> Slots) {
  uint slot = input.Get().slot;
  Out[20 + min(slot, 3)] = Slots[slot].IsValid() ? 1 : 2;
  GroupNodeOutputRecords<CountRecord> rec =
      Slots[slot].GetGroupNodeOutputRecords(1);
  rec.Get().value = slot;
  rec.OutputComplete();
  InterlockedAdd(Out[19], 1);
}

[Shader("node")]
[NodeLaunch("thread")]
[NodeID("Slot", 0)]
void Slot0(ThreadNodeInputRecord<CountRecord> input) {
  InterlockedAdd(Out[24], 1);
}

[Shader("node")]
[NodeLaunch("thread")]
[NodeID("Slot", 1)]
void Slot1(ThreadNodeInputRecord<CountRecord> input) {
  InterlockedAdd(Out[25], 1);
}
