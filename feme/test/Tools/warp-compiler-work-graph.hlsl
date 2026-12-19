// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// A lib_6_8 work graph linked by hand (the export order below is the node
// order) and dispatched with two entry inputs: Entry broadcasts over the
// record's SV_DispatchGrid (3, clamped from 9 for the second record to the
// maximum 4), feeding the coalescing Child, its input sharer Mirror and the
// node array {Leaf, unbound}; Leaf counts into the empty node Sink; Rec
// recurses through every level, sharing its read-write record across its two
// groups.

// REQUIRES: feme-warp-compiler, system-dxc-dxil
// RUN: %dxil_dxc -T lib_6_8 -Fo %t.lib.dxil %s
// RUN: feme-warp-compiler-test %t.lib.dxil --dxil-work-graph | FileCheck %s

// CHECK-COUNT-6: export {{[0-5]}} stage=5 name=
// CHECK: memory min={{[1-9][0-9]*}} granularity=8
// CHECK: small backing refused
// CHECK: invocations=100
// CHECK-NEXT: child 5 5 5 5 5 5 7 7 7 7 7 7 7 7 0 0
// CHECK-NEXT: mirror 5 5 5 5 5 5 7 7 7 7 7 7 7 7 0 0
// CHECK-NEXT: leaf 1 0 1 0 0 0 1 0 1 0 valid 0 1
// CHECK-NEXT: child records=14 launches=7
// CHECK-NEXT: sink 8
// CHECK-NEXT: rec 2 2 2 2
// CHECK: work graph passed

struct [NodeTrackRWInputSharing] RecRecord { uint counter; };
struct EntryRecord { uint3 grid : SV_DispatchGrid; uint value; };
struct ChildRecord { uint index; uint value; };
RWStructuredBuffer<uint> Out : register(u0);

[Shader("node")]
[NodeLaunch("broadcasting")]
[NodeMaxDispatchGrid(4, 1, 1)]
[NumThreads(4, 1, 1)]
void Entry(DispatchNodeInputRecord<EntryRecord> input,
           uint3 gid : SV_GroupID, uint gi : SV_GroupIndex,
           [MaxRecords(2)] NodeOutput<ChildRecord> Child,
           [MaxRecords(1)] [NodeArraySize(2)] [NodeID("Leaf")]
           NodeOutputArray<ChildRecord> Arr) {
  uint base = input.Get().grid.x == 3 ? 0 : 6;
  GroupNodeOutputRecords<ChildRecord> recs = Child.GetGroupNodeOutputRecords(2);
  if (gi < 2) {
    recs[gi].index = base + gid.x * 2 + gi;
    recs[gi].value = input.Get().value;
  }
  recs.OutputComplete();
  ThreadNodeOutputRecords<ChildRecord> t =
      Arr[gid.x % 2].GetThreadNodeOutputRecords(gi == 0 ? 1 : 0);
  if (gi == 0)
    t.Get().index = 32 + base + gid.x;
  t.OutputComplete();
  Out[46] = Arr[1].IsValid();
  Out[47] = Arr[0].IsValid();
}

[Shader("node")]
[NodeLaunch("coalescing")]
[NumThreads(4, 1, 1)]
void Child([MaxRecords(4)] GroupNodeInputRecords<ChildRecord> input,
           uint gi : SV_GroupIndex) {
  if (gi < input.Count())
    InterlockedAdd(Out[input[gi].index], input[gi].value);
  if (gi == 0) {
    InterlockedAdd(Out[48], input.Count());
    InterlockedAdd(Out[49], 1);
  }
}

[Shader("node")]
[NodeLaunch("coalescing")]
[NodeShareInputOf("Child")]
[NumThreads(4, 1, 1)]
void Mirror([MaxRecords(4)] GroupNodeInputRecords<ChildRecord> input,
            uint gi : SV_GroupIndex) {
  if (gi < input.Count())
    InterlockedAdd(Out[16 + input[gi].index], input[gi].value);
}

[Shader("node")]
[NodeLaunch("thread")]
void Leaf(ThreadNodeInputRecord<ChildRecord> input,
          [MaxRecords(2)] EmptyNodeOutput Sink) {
  Out[input.Get().index] = 1;
  Sink.ThreadIncrementOutputCount(2);
}

[Shader("node")]
[NodeLaunch("coalescing")]
[NumThreads(1, 1, 1)]
void Sink([MaxRecords(8)] EmptyNodeInput input) {
  InterlockedAdd(Out[50], input.Count());
}

[Shader("node")]
[NodeLaunch("broadcasting")]
[NodeDispatchGrid(2, 1, 1)]
[NumThreads(1, 1, 1)]
[NodeMaxRecursionDepth(3)]
void Rec(globallycoherent RWDispatchNodeInputRecord<RecRecord> input,
         [MaxRecords(1)] [NodeID("Rec")] NodeOutput<RecRecord> Next) {
  InterlockedAdd(input.Get().counter, 1);
  Barrier(NODE_INPUT_MEMORY, DEVICE_SCOPE);
  bool last = input.FinishedCrossGroupSharing();
  uint remaining = GetRemainingRecursionLevels();
  if (last)
    InterlockedAdd(Out[52 + remaining], input.Get().counter);
  ThreadNodeOutputRecords<RecRecord> r =
      Next.GetThreadNodeOutputRecords(last && remaining > 0 ? 1 : 0);
  if (last && remaining > 0)
    r.Get().counter = 0;
  r.OutputComplete();
}
