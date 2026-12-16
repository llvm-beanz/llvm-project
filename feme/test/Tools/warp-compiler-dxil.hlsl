// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// REQUIRES: feme-warp-compiler, system-dxc-dxil
// RUN: %dxil_dxc -T cs_6_0 -E main -Fo %t.dxil %s
// RUN: env FEME_WARP_MEMORY_BUDGET_BYTES=1073741824 feme-warp-native-service-test %t.dxil --dxil | FileCheck %S/warp-compiler-isolation.dxasm --check-prefix=NATIVE
// RUN: env FEME_WARP_MEMORY_BUDGET_BYTES=1073741824 feme-warp-compiler-isolation-test %t.dxil --compile-service --dxil | FileCheck %S/warp-compiler-isolation.dxasm --check-prefix=SERVICE
// RUN: feme-warp-compiler-test %t.dxil --dxil | FileCheck %s
// RUN: %dxil_dxc -T cs_6_5 -E main -Fo %t.sm65.dxil %s
// RUN: feme-warp-compiler-test %t.sm65.dxil --dxil | FileCheck %s
// RUN: env FEME_WARP_MEMORY_BUDGET_BYTES=1073741824 feme-warp-compiler-isolation-test %t.dxil --dxil | FileCheck %S/warp-compiler-isolation.dxasm
// RUN: env FEME_WARP_MEMORY_BUDGET_BYTES=1073741824 feme-warp-compiler-isolation-test %t.dxil --dxil --owned | FileCheck %S/warp-compiler-isolation.dxasm --check-prefixes=OWNED,OWNED-ZERO
// RUN: feme-warp-compiler-test %t.dxil --dxil-ddi | FileCheck %s --check-prefix=DDI
// RUN: feme-warp-compiler-test %t.dxil --dxil-bad-length 2>&1 | FileCheck %s --check-prefix=BAD
// RUN: feme-warp-compiler-test %t.dxil --dxil-bad-offset 2>&1 | FileCheck %s --check-prefix=BAD
// RUN: feme-warp-compiler-test %t.dxil --dxil-bad-size 2>&1 | FileCheck %s --check-prefix=BAD
// RUN: feme-warp-compiler-test %t.dxil --dxil-bad-kind 2>&1 | FileCheck %s --check-prefix=BAD
// RUN: %dxil_dxc -T cs_6_0 -E main -DBUFFER=1 -Fo %t.buffer.dxil %s
// RUN: feme-warp-compiler-test %t.buffer.dxil --dxil-dispatch | FileCheck %s --check-prefix=GROUPED
// RUN: env FEME_WARP_MEMORY_BUDGET_BYTES=1073741824 feme-warp-compiler-isolation-test %t.buffer.dxil --dxil --bindings | FileCheck %S/warp-compiler-dispatch.dxasm --check-prefix=TRANSPORT
// RUN: env FEME_WARP_MEMORY_BUDGET_BYTES=1073741824 feme-warp-compiler-isolation-test %t.buffer.dxil --dxil --bindings --owned | FileCheck %S/warp-compiler-isolation.dxasm --check-prefixes=OWNED,OWNED-BOUND
// RUN: env FEME_WARP_MEMORY_BUDGET_BYTES=1073741824 feme-warp-native-service-test %t.buffer.dxil --dxil --groupshared 2>&1 | FileCheck %s --check-prefix=NATIVE-SHARED
// RUN: %dxil_dxc -T cs_6_0 -E main -DBUFFER=1 -DTRANSPORT_EXTERNALS=1 -Fo %t.external.dxil %s
// RUN: env FEME_WARP_MEMORY_BUDGET_BYTES=1073741824 feme-warp-compiler-isolation-test %t.external.dxil --dxil --bindings --externals | FileCheck %S/warp-compiler-external.dxasm --check-prefix=TRANSPORT
// RUN: env FEME_WARP_MEMORY_BUDGET_BYTES=1073741824 feme-warp-compiler-isolation-test %t.external.dxil --dxil --bindings --externals --owned | FileCheck %S/warp-compiler-isolation.dxasm --check-prefixes=OWNED,OWNED-BOUND
// RUN: feme-warp-compiler-test %t.buffer.dxil --dxil-groupshared-memory | FileCheck %s --check-prefix=SHARED
// RUN: %dxil_dxc -T cs_6_6 -E main -DBUFFER=1 -DWAVE_SIZE=4 -Fo %t.wave4.dxil %s
// RUN: feme-warp-compiler-test %t.wave4.dxil --dxil-dispatch | FileCheck %s --check-prefix=GROUPED
// RUN: %dxil_dxc -T cs_6_6 -E main -DBUFFER=1 -DWAVE_SIZE=8 -Fo %t.wave8.dxil %s
// RUN: feme-warp-compiler-test %t.wave8.dxil --dxil-wave-reject 2>&1 | FileCheck %s --check-prefix=BAD
// RUN: %dxil_dxc -T cs_6_0 -E main -DBUFFER=1 -DCBV=1 -DROOT_REGISTER=u3 -Fo %t.cbv.dxil %s
// RUN: feme-warp-compiler-test %t.cbv.dxil --dxil-cbv-dispatch | FileCheck %s --check-prefix=GROUPED
// RUN: %dxil_dxc -T cs_6_0 -E main -DBUFFER=1 -DCBV=1 -DSINGLE_CBV=1 -DROOT_REGISTER=u3 -Fo %t.single.cbv.dxil %s
// RUN: feme-warp-compiler-test %t.single.cbv.dxil --dxil-single-cbv-dispatch | FileCheck %s --check-prefix=GROUPED
// RUN: %dxil_dxc -T cs_6_0 -E counterOnly -DCOUNTER_ONLY=1 -Fo %t.counter.dxil %s
// RUN: feme-warp-compiler-test %t.counter.dxil --dxil-counter-guard | FileCheck %s --check-prefix=COUNTER
// RUN: %dxil_dxc -T cs_6_0 -E counterBranch -DCOUNTER_ONLY=1 -Fo %t.counter.branch.dxil %s
// RUN: feme-warp-compiler-test %t.counter.branch.dxil --dxil-counter-branch-guard | FileCheck %s --check-prefix=COUNTER
// RUN: %dxil_dxc -T cs_6_0 -E loopMain -DLOOP_CANCELLATION=1 -Fo %t.loop.dxil %s
// RUN: feme-warp-compiler-test %t.loop.dxil --dxil-loop-cancellation | FileCheck %s --check-prefix=LOOP
// RUN: %dxil_dxc -T cs_6_0 -E loopMain -DLOOP_CANCELLATION=1 -DLOOP_ACCESS_FIRST=1 -Fo %t.access.loop.dxil %s
// RUN: feme-warp-compiler-test %t.access.loop.dxil --dxil-access-loop-cancellation | FileCheck %s --check-prefix=LOOP
// RUN: %dxil_dxc -T cs_6_0 -E loopMain -DLOOP_CANCELLATION=1 -DLOOP_INFINITE=1 -Fo %t.infinite.loop.dxil %s
// RUN: feme-warp-compiler-test %t.infinite.loop.dxil --dxil-loop-cancellation | FileCheck %s --check-prefix=LOOP

#ifdef LOOP_CANCELLATION
RWByteAddressBuffer loopOutput : register(u0);
[numthreads(5, 1, 1)]
void loopMain(uint local : SV_GroupIndex, uint3 group : SV_GroupID) {
  uint value = local;
#ifdef LOOP_ACCESS_FIRST
  value = loopOutput.Load(local * 4);
#endif
#ifdef LOOP_INFINITE
  [loop]
  while (true) {
    value = (value * 1664525u) + 1013904223u;
    if (group.x != 0)
      break;
  }
#else
  [loop]
  for (uint i = 0; i < 0xfffffffeu; ++i) {
    value = (value ^ (i * 1664525u)) + 1013904223u;
  }
#endif
  loopOutput.Store(local * 4, value);
}
#endif

#ifdef COUNTER_ONLY
RWStructuredBuffer<uint> guardedCounter : register(u4);
[numthreads(5, 1, 1)]
void counterOnly() {
  guardedCounter.IncrementCounter();
}
[numthreads(5, 1, 1)]
void counterBranch(uint local : SV_GroupIndex) {
  if (guardedCounter[local & 3] == 0xffffffffu)
    guardedCounter.IncrementCounter();
}
#endif

#ifdef BUFFER
#ifndef ROOT_REGISTER
#define ROOT_REGISTER u0
#endif
#ifdef TYPED_VIEWS
#ifdef TYPED_UNORM
#define TYPED_INPUT(v) uint((v) * 255.0f + 0.5f)
#elif defined(TYPED_HALF)
#define TYPED_INPUT(v) uint((v) * 2.0f)
#else
#define TYPED_INPUT(v) uint(v)
#endif
#ifndef TYPED_OUTPUT_SCALAR
#define TYPED_OUTPUT_SCALAR TYPED_SCALAR
#endif
#ifdef DESCRIPTOR_ARRAYS
RWBuffer<TYPED_OUTPUT_SCALAR> output[2] : register(ROOT_REGISTER);
Buffer<TYPED_SCALAR> input[2] : register(t3);
#else
RWBuffer<TYPED_OUTPUT_SCALAR> output : register(ROOT_REGISTER);
Buffer<TYPED_SCALAR> input : register(t3);
#endif
#elif defined(STRUCTURED_VIEWS)
#ifdef DESCRIPTOR_ARRAYS
#if defined(FAR_COUNTER_INDEX) && !defined(CONSUME_VIEWS)
#define COUNTER_OUTPUT_COUNT
#else
#define COUNTER_OUTPUT_COUNT 2
#endif
#ifdef APPEND_VIEWS
AppendStructuredBuffer<uint> output[COUNTER_OUTPUT_COUNT] : register(ROOT_REGISTER);
#else
RWStructuredBuffer<uint> output[COUNTER_OUTPUT_COUNT] : register(ROOT_REGISTER);
#endif
#ifdef CONSUME_VIEWS
#ifdef FAR_COUNTER_INDEX
ConsumeStructuredBuffer<uint> counterInput[] : register(u7);
#else
ConsumeStructuredBuffer<uint> counterInput[2] : register(u7);
#endif
#endif
#else
RWStructuredBuffer<uint> output : register(ROOT_REGISTER);
#endif
#ifdef DESCRIPTOR_ARRAYS
StructuredBuffer<uint2> input[2] : register(t3);
#else
StructuredBuffer<uint2> input : register(t3);
#endif
#else
#ifdef DESCRIPTOR_ARRAYS
RWByteAddressBuffer output[2] : register(ROOT_REGISTER);
#else
RWByteAddressBuffer output : register(ROOT_REGISTER);
#endif
#ifdef BUFFER_VIEWS
#ifdef DESCRIPTOR_ARRAYS
ByteAddressBuffer input[2] : register(t3);
#else
ByteAddressBuffer input : register(t3);
#endif
#endif
#endif
#ifdef CBV
#ifdef DESCRIPTOR_ARRAYS
struct ConstantsType { uint values[2]; };
ConstantBuffer<ConstantsType> A[2] : register(b3);
ConstantBuffer<ConstantsType> B[2] : register(b3, space7);
#else
#ifdef INLINE_CONSTANTS
cbuffer A : register(b3) { uint4 firstA; uint lastA; };
cbuffer B : register(b3, space7) { uint4 firstB; uint lastB; };
#else
cbuffer A : register(b3) { uint valuesA[2]; };
#ifndef SINGLE_CBV
cbuffer B : register(b3, space7) { uint valuesB[2]; };
#endif
#endif
#endif
#endif
#ifdef DESCRIPTOR_ARRAYS
#ifdef FAR_COUNTER_INDEX
#define SECOND_COUNTER FAR_COUNTER_INDEX
#else
#define SECOND_COUNTER 1
#endif
#if defined(FAR_COUNTER_INDEX) && !defined(CONSUME_VIEWS)
#define OUTPUT output[NonUniformResourceIndex(index % 2 ? FAR_COUNTER_INDEX : 0)]
#else
#define OUTPUT output[NonUniformResourceIndex(index % 2)]
#endif
#else
#define OUTPUT output
#endif
groupshared uint sharedValues[30];
#ifdef WAVE_SIZE
[WaveSize(WAVE_SIZE)]
#endif
[numthreads(5, 3, 2)]
void main(uint3 id : SV_DispatchThreadID, uint3 local : SV_GroupThreadID) {
  uint index = id.x + 15 * (id.y + 6 * id.z);
  uint slot = local.x + 5 * (local.y + 3 * local.z);
  sharedValues[slot] = index;
  GroupMemoryBarrierWithGroupSync();
  uint peer = sharedValues[slot == 29 ? 0 : slot + 1];
  uint bias = 23;
#ifdef CBV
#ifdef DESCRIPTOR_ARRAYS
  bias = A[NonUniformResourceIndex(index % 2)].values[id.x % 2] +
         B[NonUniformResourceIndex(index % 2)].values[id.x % 2];
#else
#ifdef INLINE_CONSTANTS
  bias = id.x % 2 ? lastA + lastB : firstA.x + firstB.x;
#else
  bias = valuesA[id.x % 2];
#ifndef SINGLE_CBV
  bias += valuesB[id.x % 2];
#endif
#endif
#endif
#endif
#ifdef PACKED_VIEWS
  // Query both live views before the final null-view replay.
  if (A[NonUniformResourceIndex(index % 2)].values[0] < 17 + (index % 2) * 11) {
    uint viewElements;
    input[NonUniformResourceIndex(index % 2)].GetDimensions(viewElements);
    bias += viewElements;
  }
#endif
#ifdef COUNTER_VIEWS
#if defined(FAR_COUNTER_INDEX) && !defined(BRANCH_COUNTER_SELECTION)
  uint counterIndex = NonUniformResourceIndex(index % 2 ? FAR_COUNTER_INDEX : 0);
#ifdef APPEND_VIEWS
  output[counterIndex].Append(index);
#elif defined(CONSUME_VIEWS)
  OUTPUT[index] = counterInput[counterIndex].Consume();
#else
  output[counterIndex][index] = output[counterIndex].COUNTER_OPERATION();
#endif
#else
#ifdef APPEND_VIEWS
  if (index % 2)
    output[SECOND_COUNTER].Append(index);
  else
    output[0].Append(index);
#elif defined(CONSUME_VIEWS)
  if (index % 2)
    OUTPUT[index] = counterInput[SECOND_COUNTER].Consume();
  else
    OUTPUT[index] = counterInput[0].Consume();
#else
  if (index % 2)
    OUTPUT[index] = output[SECOND_COUNTER].COUNTER_OPERATION();
  else
    OUTPUT[index] = output[0].COUNTER_OPERATION();
#endif
#endif
#elif defined(TYPED_UAV_VIEWS)
  OUTPUT[index] = OUTPUT[index] +
      input[NonUniformResourceIndex(index % 2)][index] +
      output[NonUniformResourceIndex(1 - index % 2)][index];
#elif defined(TYPED_VIEWS)
#ifdef TYPED_VECTOR
  uint value = uint(OUTPUT[index]) + peer + bias +
               TYPED_INPUT(input[NonUniformResourceIndex(index % 2)][index].y);
  OUTPUT[index] = value;
#else
#ifdef DESCRIPTOR_ARRAYS
  OUTPUT[index] = uint(OUTPUT[index]) + peer + bias +
                  TYPED_INPUT(input[NonUniformResourceIndex(index % 2)][index]);
#else
  OUTPUT[index] = uint(OUTPUT[index]) + peer + bias + TYPED_INPUT(input[index]);
#endif
#endif
#elif defined(STRUCTURED_VIEWS)
#ifdef DESCRIPTOR_ARRAYS
  OUTPUT[index] = OUTPUT[index] + peer + bias +
                  input[NonUniformResourceIndex(index % 2)][index].y;
#else
  OUTPUT[index] = OUTPUT[index] + peer + bias + input[index].y;
#endif
#else
#ifdef BUFFER_VIEWS
#ifdef DESCRIPTOR_ARRAYS
  bias += input[NonUniformResourceIndex(index % 2)].Load(index * 4);
#else
  bias += input.Load(index * 4);
#endif
#endif
  uint old = OUTPUT.Load(index * 4);
#ifdef TRANSPORT_EXTERNALS
  float angle = float(old & 3) * 1.5707963267948966f;
  bias += uint(sin(angle) * 16.0f + 16.5f);
#endif
  OUTPUT.Store(index * 4, old + peer + bias);
#endif
}
#else
[numthreads(1, 1, 1)]
void main() {}
#endif

// CHECK: native stage=5 wave=4 artifact={{[1-9][0-9]*}} group=1,1,1
// CHECK-NEXT: native stage=5 wave=4 artifact={{[1-9][0-9]*}} group=1,1,1
// CHECK-NEXT: compiled and released twice
// DDI: compiled DDI ownership PASS
// GROUPED: native grouped dispatch and concurrent PSOs PASS
// SHARED: pipeline groupshared admission, replay and concurrent reuse PASS
// NATIVE-SHARED: FeMe WARP compiler: pipeline groupshared admission failed
// NATIVE-SHARED: Native service groupshared phase compile-peak={{[0-9]+}} held={{[0-9]+}} pipeline={{[0-9]+}} dominated=1: PASS
// NATIVE-SHARED: Native service groupshared pipeline rollback and exact quota recovery: PASS
// SHARED-NEXT: compiler dispatch workspace admission and retained replay PASS
// COUNTER: executed counter guard PASS
// LOOP: cooperative compute loop cancellation PASS
// BAD: rejected without object
