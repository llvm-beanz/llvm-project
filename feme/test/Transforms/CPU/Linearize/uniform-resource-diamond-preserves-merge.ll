; RUN: split-file %s %t
; RUN: feme-opt --llvm -passes=verify,feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=4 -S %t/shader.ll -o %t/w4.ll
; RUN: clang -O0 -std=c++17 -I %S/../../../../include %t/w4.ll %t/main.cpp -o %t/w4
; RUN: %t/w4 | FileCheck %s
; RUN: feme-opt --llvm -passes=verify,feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=8 -S %t/shader.ll -o %t/w8.ll
; RUN: clang -O0 -std=c++17 -I %S/../../../../include %t/w8.ll %t/main.cpp -o %t/w8
; RUN: %t/w8 | FileCheck %s
; RUN: sed -e 's/icmp ne i32 %flag, 0/icmp eq i32 %flag, 0/' -e 's/label %child.entry, label %bypass/label %bypass, label %child.entry/' %t/shader.ll > %t/inverted.ll
; RUN: feme-opt --llvm -passes=verify,feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=4 -S %t/inverted.ll -o %t/i4.ll
; RUN: clang -O0 -std=c++17 -I %S/../../../../include %t/i4.ll %t/main.cpp -o %t/i4
; RUN: %t/i4 | FileCheck %s
; RUN: feme-opt --llvm -passes=verify,feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=8 -S %t/inverted.ll -o %t/i8.ll
; RUN: clang -O0 -std=c++17 -I %S/../../../../include %t/i8.ll %t/main.cpp -o %t/i8
; RUN: %t/i8 | FileCheck %s

; Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
; See https://llvm.org/LICENSE.txt for license information.
; SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

; A resource-controlled diamond is uniform before its enclosing loop is masked.
; Do not peel its merge away before the whole-body flattener can narrow the
; nested child's entry masks. Check bypasses, per-lane child exits, live-outs,
; and partial waves.
; CHECK: uniform-resource-merge-pass

;--- shader.ll
define void @main(ptr %resource_heap, i32 %resource_heap_count,
    ptr %sampler_heap, i32 %sampler_heap_count,
    ptr %root_constants, i32 %root_constant_size,
    ptr %image_heap, i32 %image_heap_count) #0 {
entry:
  %id = call i32 @llvm.dx.thread.id(i32 0)
  %lane.base = mul i32 %id, 4
  %output.offset = zext i32 %lane.base to i64
  %initial = add i32 %id, 11
  br label %header
header:
  %i = phi i32 [0, %entry], [%iterations, %back]
  %carry = phi i32 [%initial, %entry], [%result, %back]
  %more = icmp ne i32 %root_constant_size, 0
  br i1 %more, label %body, label %header.exit
header.exit:
  br label %Flow3
body:
  %next.i = add i32 %i, 1
  %read.offset32 = mul i32 %i, 4
  %read.offset = zext i32 %read.offset32 to i64
  %flag = call i32 @feme.cpu.resource.load.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count, i32 0,
      i64 %read.offset, i1 true)
  %run = icmp ne i32 %flag, 0
  br i1 %run, label %child.entry, label %bypass
bypass:
  br label %Flow4
child.entry:
  %child.index = add i32 %lane.base, %i
  %child.offset32 = mul i32 %child.index, 4
  %child.offset = zext i32 %child.offset32 to i64
  br label %child.header
child.header:
  %j = phi i32 [0, %child.entry], [%j.next, %child.back]
  %acc = phi i32 [%carry, %child.entry], [%acc.next, %child.back]
  %limit = call i32 @feme.cpu.resource.load.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count, i32 1,
      i64 %child.offset, i1 true)
  %child.more = icmp ult i32 %j, %limit
  br i1 %child.more, label %child.body, label %child.exit
child.exit:
  br label %Flow2
child.body:
  %next.j = add i32 %j, 1
  %next.acc = add i32 %acc, %next.i
  br label %Flow2
Flow2:
  %j.next = phi i32 [%j, %child.exit], [%next.j, %child.body]
  %acc.next = phi i32 [%acc, %child.exit], [%next.acc, %child.body]
  %child.done = phi i1 [true, %child.exit], [false, %child.body]
  br i1 %child.done, label %check, label %child.back
child.back:
  br label %child.header
check:
  %keep = icmp ult i32 %j, 2
  br i1 %keep, label %updated, label %break.relay
updated:
  br label %Flow5
break.relay:
  br label %Flow5
Flow5:
  %keep.tag = phi i1 [true, %updated], [false, %break.relay]
  br label %Flow4
Flow4:
  %merged.carry = phi i32 [%acc, %Flow5], [%carry, %bypass]
  %continue.tag = phi i1 [%keep.tag, %Flow5], [true, %bypass]
  br i1 %continue.tag, label %continued, label %body.exit
continued:
  br label %Flow6
body.exit:
  br label %Flow6
Flow6:
  %body.done = phi i1 [false, %continued], [true, %body.exit]
  br label %Flow3
Flow3:
  %result = phi i32 [%carry, %header.exit], [%merged.carry, %Flow6]
  %iterations = phi i32 [%i, %header.exit], [%next.i, %Flow6]
  %done = phi i1 [true, %header.exit], [%body.done, %Flow6]
  br i1 %done, label %loop.exit.guard, label %back
back:
  br label %header
loop.exit.guard:
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count, i32 2,
      i64 %output.offset, i32 %result, i1 true)
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count, i32 3,
      i64 %output.offset, i32 %iterations, i1 true)
  ret void
}
declare i32 @llvm.dx.thread.id(i32)
declare i32 @feme.cpu.resource.load.raw.i32(ptr, i32, i32, i64, i1)
declare void @feme.cpu.resource.store.raw.i32(ptr, i32, i32, i64, i32, i1)
attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="9,1,1" }

;--- main.cpp
#include "feme/Target/CPU/RuntimeABI.h"
#include <cstdio>
#include <cstdlib>

static int Flags[4], Limits[9][4], Output[2][11];
static unsigned Reads[2];
static feme::cpu::FemeDescriptor Descriptors[4];
extern "C" void feme_cpu_entry_main(const feme::cpu::FemeDispatchArgs *);

#define STRINGIFY_IMPL(x) #x
#define STRINGIFY(x) STRINGIFY_IMPL(x)
extern "C" int
load(void *, unsigned, unsigned, unsigned long long, bool) __asm__(
    STRINGIFY(__USER_LABEL_PREFIX__) "feme.cpu.resource.load.raw.i32");
extern "C" int load(void *Heap, unsigned Count, unsigned Index,
                    unsigned long long Offset, bool Mask) {
  if (!Mask)
    return 0;
  if (Heap != Descriptors || Count != 4 || Index > 1 || Offset % 4 ||
      Offset / 4 >= (Index ? 36 : 4))
    std::abort();
  ++Reads[Index];
  unsigned Element = Offset / 4;
  return Index ? Limits[Element / 4][Element % 4] : Flags[Element];
}
extern "C" void
store(void *, unsigned, unsigned, unsigned long long, int, bool) __asm__(
    STRINGIFY(__USER_LABEL_PREFIX__) "feme.cpu.resource.store.raw.i32");
extern "C" void store(void *Heap, unsigned Count, unsigned Index,
                      unsigned long long Offset, int Value, bool Mask) {
  if (!Mask)
    return;
  if (Heap != Descriptors || Count != 4 || Index < 2 || Index > 3 ||
      Offset % 4 || Offset / 4 >= 9)
    std::abort();
  Output[Index - 2][1 + Offset / 4] = Value;
}

int main() {
  feme::cpu::FemeDispatchArgs Args = {};
  Args.Resources.ResourceHeap = Descriptors;
  Args.Resources.ResourceHeapCount = 4;
  Args.GroupCount[0] = Args.GroupCount[1] = Args.GroupCount[2] = 1;
  for (unsigned Bound = 0; Bound <= 4; ++Bound)
    for (unsigned Pattern = 0; Pattern != 16; ++Pattern)
      for (unsigned Mixed = 0; Mixed != 2; ++Mixed) {
        Args.Resources.RootConstantSize = Bound;
        // The header only gates entry; the last input forces a body exit.
        for (unsigned I = 0; I != 4; ++I) {
          Flags[I] = I + 1 == Bound ? 1 : (Pattern >> I) & 1;
          for (unsigned Lane = 0; Lane != 9; ++Lane)
            Limits[Lane][I] = I + 1 == Bound ? 2 + (Mixed ? Lane % 2 : 0)
                                             : (I + (Mixed ? Lane : 0)) % 4;
        }
        for (auto &Row : Output)
          for (int &Value : Row)
            Value = -99;
        Reads[0] = Reads[1] = 0;
        feme_cpu_entry_main(&Args);
        unsigned ExpectedReads[2] = {};
        for (unsigned Lane = 0; Lane != 9; ++Lane) {
          int Expected = Lane + 11;
          unsigned Iterations = 0;
          for (unsigned I = 0; I != Bound; ++I) {
            ++ExpectedReads[0];
            ++Iterations;
            if (!Flags[I])
              continue;
            unsigned Limit = Limits[Lane][I];
            ExpectedReads[1] += Limit + 1;
            Expected += Limit * (I + 1);
            if (Limit >= 2)
              break;
          }
          if (Output[0][Lane + 1] != Expected ||
              Output[1][Lane + 1] != static_cast<int>(Iterations)) {
            std::printf("bound=%u pattern=%u mixed=%u lane=%u: %d,%d "
                        "expected %d,%u\n",
                        Bound, Pattern, Mixed, Lane, Output[0][Lane + 1],
                        Output[1][Lane + 1], Expected, Iterations);
            return 1;
          }
        }
        for (const auto &Row : Output)
          if (Row[0] != -99 || Row[10] != -99)
            return 1;
        if (Reads[0] != ExpectedReads[0] || Reads[1] != ExpectedReads[1]) {
          std::printf("reads=%u,%u expected=%u,%u\n", Reads[0], Reads[1],
                      ExpectedReads[0], ExpectedReads[1]);
          return 1;
        }
      }
  std::puts("uniform-resource-merge-pass");
}
