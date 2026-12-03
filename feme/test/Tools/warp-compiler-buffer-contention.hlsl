// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// clang-format off
// REQUIRES: system-dxc-dxil
// RUN: %dxil_dxc -T cs_6_0 -E main -DTYPED=0 -Fo %t.raw.dxil %s
// RUN: feme-translate --import-dxil %t.raw.dxil | feme-opt --llvm -passes=feme-dxil-raise-ops,verify -S | FileCheck %s
// RUN: %dxil_dxc -T cs_6_0 -E main -DTYPED=1 -Fo %t.typed.dxil %s
// RUN: feme-translate --import-dxil %t.typed.dxil | feme-opt --llvm -passes=feme-dxil-raise-ops,verify -S | FileCheck %s
// RUN: %dxil_dxc -T cs_6_0 -E main -DTYPED=0 -DPUBLICATION=1 -Fo %t.raw-publication.dxil %s
// RUN: feme-translate --import-dxil %t.raw-publication.dxil | feme-opt --llvm -passes=feme-dxil-raise-ops,verify -S | FileCheck %s --check-prefix=PUBLICATION
// RUN: %dxil_dxc -T cs_6_0 -E main -DTYPED=1 -DPUBLICATION=1 -Fo %t.typed-publication.dxil %s
// RUN: feme-translate --import-dxil %t.typed-publication.dxil | feme-opt --llvm -passes=feme-dxil-raise-ops,verify -S | FileCheck %s --check-prefix=PUBLICATION
// PUBLICATION-COUNT-3: call void @llvm.dx.all.memory.barrier.with.group.sync()
// PUBLICATION-NOT: call {{.*}} @dx.op.barrier
// CHECK-DAG: atomicrmw add ptr
// CHECK-DAG: atomicrmw and ptr
// CHECK-DAG: atomicrmw or ptr
// CHECK-DAG: atomicrmw xor ptr
// CHECK-DAG: atomicrmw min ptr
// CHECK-DAG: atomicrmw max ptr
// CHECK-DAG: atomicrmw umin ptr
// CHECK-DAG: atomicrmw umax ptr
// CHECK-DAG: atomicrmw xchg ptr
// CHECK-DAG: cmpxchg ptr
// CHECK-NOT: call {{.*}} @dx.op.{{(atomicBinOp|atomicCompareExchange)}}
// clang-format on

#if TYPED
RWBuffer<int> a : register(u0);
RWBuffer<uint> b : register(u1);
#define A(name, op, value, old) name(a[1 + group * 16 + op], asint(value), old)
#define B(name, op, value, old) name(b[1 + group * 16 + op], value, old)
#define CAS_A(value, old)                                                      \
  InterlockedCompareExchange(a[8 + group * 16], 42, asint(value), old)
#else
RWByteAddressBuffer a : register(u0);
struct Record {
  uint Guard;
  int Signed;
  uint Unsigned;
};
RWStructuredBuffer<Record> b : register(u1);
#define A(name, op, value, old)                                                \
  a.name(4 * (1 + group * 16 + op), asint(value), old)
#define B(name, op, value, old) name(b[group * 8 + op].Unsigned, value, old)
#define CAS_A(value, old)                                                      \
  a.InterlockedCompareExchange(4 * (8 + group * 16), 42, asint(value), old)
#endif
RWByteAddressBuffer output : register(u2);

#if PUBLICATION
groupshared uint Shared[5];
#endif

[numthreads(5, 1, 1)] void main(uint local : SV_GroupIndex,
                                uint3 gid : SV_GroupID) {
#if PUBLICATION
  uint group = gid.x;
  uint global = group * 5 + local;
  uint index = 1 + group * 16 + local;
#if TYPED
  a[index] = int(100 + global);
  b[index] = 200 + global;
#else
  a.Store(4 * index, 100 + global);
  b[group * 8 + local].Unsigned = 200 + global;
#endif
  Shared[local] = 300 + global;
  AllMemoryBarrierWithGroupSync();
  uint next = (local + 1) % 5;
  uint nextIndex = 1 + group * 16 + next;
#if TYPED
  uint firstA = asuint(a[nextIndex]);
  uint firstB = b[nextIndex];
#else
  uint firstA = a.Load(4 * nextIndex);
  uint firstB = b[group * 8 + next].Unsigned;
#endif
  uint firstShared = Shared[next];
  AllMemoryBarrierWithGroupSync();
#if TYPED
  a[index] = int(firstA + firstB + firstShared);
  b[index] = 500 + global;
#else
  a.Store(4 * index, firstA + firstB + firstShared);
  b[group * 8 + local].Unsigned = 500 + global;
#endif
  Shared[local] = 400 + global;
  AllMemoryBarrierWithGroupSync();
  uint base = 4 * (1 + global * 19);
  output.Store(base, firstA);
  output.Store(base + 4, firstB);
  output.Store(base + 8, firstShared);
#if TYPED
  output.Store(base + 12, asuint(a[nextIndex]));
  output.Store(base + 16, b[nextIndex]);
#else
  output.Store(base + 12, a.Load(4 * nextIndex));
  output.Store(base + 16, b[group * 8 + next].Unsigned);
#endif
  output.Store(base + 20, Shared[next]);
#else
  uint group = 0;
  uint lane = gid.x * 5 + local;
  uint base = 4 * (1 + lane * 19);
  int s;
  uint u;
  A(InterlockedAdd, 0, 0x40000000u + lane, s);
  B(InterlockedAdd, 0, 0x40000000u + lane, u);
  output.Store(base, asuint(s));
  output.Store(base + 36, u);
  A(InterlockedAnd, 1, ~(1u << lane), s);
  B(InterlockedAnd, 1, ~(1u << lane), u);
  output.Store(base + 4, asuint(s));
  output.Store(base + 40, u);
  A(InterlockedOr, 2, 1u << lane, s);
  B(InterlockedOr, 2, 1u << lane, u);
  output.Store(base + 8, asuint(s));
  output.Store(base + 44, u);
  A(InterlockedXor, 3, 1u << lane, s);
  B(InterlockedXor, 3, 1u << lane, u);
  output.Store(base + 12, asuint(s));
  output.Store(base + 48, u);
  A(InterlockedMin, 4, asuint(-5 + int(lane)), s);
  B(InterlockedMin, 4, lane, u);
  output.Store(base + 16, asuint(s));
  output.Store(base + 52, u);
  A(InterlockedMax, 5, 100u + lane, s);
  B(InterlockedMax, 5, 0x80000000u + lane, u);
  output.Store(base + 20, asuint(s));
  output.Store(base + 56, u);
  A(InterlockedExchange, 6, 100u + lane, s);
  B(InterlockedExchange, 6, 100u + lane, u);
  output.Store(base + 24, asuint(s));
  output.Store(base + 60, u);
  CAS_A(100u + lane, s);
#if TYPED
  InterlockedCompareExchange(b[8 + group * 16], 42u, 100u + lane, u);
#else
  InterlockedCompareExchange(b[group * 8 + 7].Unsigned, 42u, 100u + lane, u);
#endif
  output.Store(base + 28, asuint(s));
  output.Store(base + 64, u);
#if TYPED
  InterlockedCompareStore(a[9], 42, asint(100u + lane));
  InterlockedCompareExchange(a[9], 42, asint(100u + lane), s);
  InterlockedCompareStore(b[9], 42u, 100u + lane);
  InterlockedCompareExchange(b[9], 42u, 100u + lane, u);
#else
  a.InterlockedCompareStore(36, 42, asint(100u + lane));
  a.InterlockedCompareExchange(36, 42, asint(100u + lane), s);
  InterlockedCompareStore(b[8].Unsigned, 42u, 100u + lane);
  InterlockedCompareExchange(b[8].Unsigned, 42u, 100u + lane, u);
#endif
  output.Store(base + 32, asuint(s));
  output.Store(base + 68, u);
#endif
}
