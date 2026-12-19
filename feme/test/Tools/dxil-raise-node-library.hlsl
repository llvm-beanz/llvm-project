// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Covers DXIL library raising for work-graph node shaders: node exports become
// compute-like functions tagged feme.node.launch, and every node dxil op reads
// or writes the synthetic raw buffers in the reserved node register space
// (see "Work graphs" in feme/docs/FeMeCPUDesign.md).

// clang-format off
// REQUIRES: system-dxc-dxil
// RUN: %dxil_dxc -T lib_6_8 -Fo %t.dxil %s
// RUN: feme-translate --import-dxil %t.dxil | feme-opt --llvm -passes=feme-dxil-raise-ops,feme-dxil-raise-metadata,verify -S | FileCheck %s

// CHECK-NOT: @dx.op.
// CHECK-NOT: addrspace(6)
// CHECK-LABEL: define void @Entry()
// Group-shared allocation: one claim per call sequence, the winner advances
// the output counter (64) and appends a log entry; everyone reads slot+4.
// CHECK-DAG: %[[STATE:.*]] = call target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefrombinding.tdx.RawBuffer_i8_1_0t(i32 -8, i32 0, i32 1, i32 0, ptr null)
// CHECK-DAG: %[[IN:.*]] = call target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefrombinding.tdx.RawBuffer_i8_1_0t(i32 -8, i32 1, i32 1, i32 0, ptr null)
// CHECK-DAG: %[[CHILD:.*]] = call target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefrombinding.tdx.RawBuffer_i8_1_0t(i32 -8, i32 2, i32 1, i32 0, ptr null)
// CHECK-DAG: %[[ARR:.*]] = call target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefrombinding.tdx.RawBuffer_i8_1_0t(i32 -8, i32 3, i32 1, i32 0, ptr null)
// CHECK: %[[CLAIM:.*]] = atomicrmw add ptr %{{.*}}, i32 1 monotonic
// CHECK: %[[WIN:.*]] = icmp eq i32 %[[CLAIM]], 0
// CHECK: %[[N:.*]] = select i1 %{{.*}}, i32 2, i32 0
// CHECK: call ptr @llvm.dx.resource.getpointer.p0.tdx.RawBuffer_i8_1_0t.i32(target("dx.RawBuffer", i8, 1, 0) %[[STATE]], i32 64)
// CHECK: call ptr @llvm.dx.resource.getpointer.p0.tdx.RawBuffer_i8_1_0t.i32(target("dx.RawBuffer", i8, 1, 0) %[[STATE]], i32 24)
// CHECK: call { i32, i1 } @llvm.dx.resource.load.rawbuffer.i32.tdx.RawBuffer_i8_1_0t(target("dx.RawBuffer", i8, 1, 0) %[[STATE]], i32 %{{.*}}, i32 poison)
// Output record stores are 8-byte strided into the output's record buffer.
// CHECK: mul i32 %{{.*}}, 8
// CHECK: call void @llvm.dx.resource.store.rawbuffer.tdx.RawBuffer_i8_1_0t.i32(target("dx.RawBuffer", i8, 1, 0) %[[CHILD]],
// Input record field at byte 12 (after SV_DispatchGrid).
// CHECK: call { i32, i1 } @llvm.dx.resource.load.rawbuffer.i32.tdx.RawBuffer_i8_1_0t(target("dx.RawBuffer", i8, 1, 0) %[[IN]], i32 12, i32 poison)
// Per-thread allocation on the node array shares output 1's counter (80).
// CHECK: call ptr @llvm.dx.resource.getpointer.p0.tdx.RawBuffer_i8_1_0t.i32(target("dx.RawBuffer", i8, 1, 0) %[[STATE]], i32 80)
// CHECK: call void @llvm.dx.resource.store.rawbuffer.tdx.RawBuffer_i8_1_0t.i32(target("dx.RawBuffer", i8, 1, 0) %[[ARR]], i32 %{{.*}}, i32 poison, i32 7)
// NodeOutputIsValid reads the array count (84) and the validity table.
// CHECK: call { i32, i1 } @llvm.dx.resource.load.rawbuffer.i32.tdx.RawBuffer_i8_1_0t(target("dx.RawBuffer", i8, 1, 0) %[[STATE]], i32 84, i32 poison)
// CHECK: icmp ult i32 5,
// CHECK-LABEL: define void @Child()
// GetInputRecordCount reads launch-state word 0.
// CHECK: call { i32, i1 } @llvm.dx.resource.load.rawbuffer.i32.tdx.RawBuffer_i8_1_0t(target("dx.RawBuffer", i8, 1, 0) %{{.*}}, i32 0, i32 poison)
// CHECK-LABEL: define void @Arr()
// Empty outputs only count records.
// CHECK: atomicrmw add ptr %{{.*}}, i32 1 monotonic
// CHECK-LABEL: define void @Empty()
// Read-write input records are atomically updated in place.
// CHECK: %[[P:.*]] = call ptr @llvm.dx.resource.getpointer.p0.tdx.RawBuffer_i8_1_0t.i32(target("dx.RawBuffer", i8, 1, 0) %{{.*}}, i32 4)
// CHECK: atomicrmw add ptr %[[P]], i32 1
// CHECK: call void @llvm.dx.device.memory.barrier()
// FinishedCrossGroupSharing (8) and GetRemainingRecursionLevels (4).
// CHECK: call { i32, i1 } @llvm.dx.resource.load.rawbuffer.i32.tdx.RawBuffer_i8_1_0t(target("dx.RawBuffer", i8, 1, 0) %{{.*}}, i32 8, i32 poison)
// CHECK: call { i32, i1 } @llvm.dx.resource.load.rawbuffer.i32.tdx.RawBuffer_i8_1_0t(target("dx.RawBuffer", i8, 1, 0) %{{.*}}, i32 4, i32 poison)
// CHECK: attributes #{{.*}} = { {{.*}}"feme.node.launch"="broadcasting"{{.*}}"hlsl.shader"="compute" }
// CHECK: attributes #{{.*}} = { {{.*}}"feme.node.launch"="coalescing"
// CHECK: attributes #{{.*}} = { {{.*}}"feme.node.launch"="thread"
// clang-format on
struct EntryRecord { uint3 grid : SV_DispatchGrid; uint value; };
struct ChildRecord { uint index; uint value; };
struct [NodeTrackRWInputSharing] SharedRecord { uint index; uint value; };
RWByteAddressBuffer Out : register(u0);

[Shader("node")]
[NodeLaunch("broadcasting")]
[NodeMaxDispatchGrid(16, 1, 1)]
[NumThreads(4, 1, 1)]
void Entry(DispatchNodeInputRecord<EntryRecord> input,
           uint3 gid : SV_GroupID, uint gi : SV_GroupIndex,
           [MaxRecords(4)] NodeOutput<ChildRecord> Child,
           [MaxRecords(2)] [NodeArraySize(3)] NodeOutputArray<ChildRecord> Arr) {
  GroupNodeOutputRecords<ChildRecord> recs = Child.GetGroupNodeOutputRecords(2);
  if (gi < 2) { recs[gi].index = gid.x * 2 + gi; recs[gi].value = input.Get().value; }
  recs.OutputComplete();
  ThreadNodeOutputRecords<ChildRecord> t = Arr[gi % 3].GetThreadNodeOutputRecords(gi == 0 ? 1 : 0);
  if (gi == 0) t.Get().index = 7;
  t.OutputComplete();
  bool v = Arr[5].IsValid();
  Out.Store(100, v);
}

[Shader("node")]
[NodeLaunch("coalescing")]
[NumThreads(8, 1, 1)]
void Child([MaxRecords(8)] GroupNodeInputRecords<ChildRecord> input, uint gi : SV_GroupIndex) {
  if (gi < input.Count()) Out.InterlockedAdd(input[gi].index * 4, input[gi].value);
}

[Shader("node")]
[NodeLaunch("thread")]
[NodeIsProgramEntry]
void Arr(ThreadNodeInputRecord<ChildRecord> input, [MaxRecords(1)] EmptyNodeOutput Empty) {
  Out.Store(input.Get().index * 4, 1);
  Empty.ThreadIncrementOutputCount(1);
}

[Shader("node")]
[NodeLaunch("broadcasting")]
[NodeDispatchGrid(2,1,1)]
[NumThreads(1,1,1)]
[NodeMaxRecursionDepth(3)]
void Empty(globallycoherent RWDispatchNodeInputRecord<SharedRecord> input) {
  InterlockedAdd(input.Get().value, 1);
  Barrier(NODE_INPUT_MEMORY, DEVICE_SCOPE);
  if (input.FinishedCrossGroupSharing()) Out.Store(200, GetRemainingRecursionLevels());
}
