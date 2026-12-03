; RUN: split-file %s %t
; RUN: sed 's/br i1 %a.cont, label %check.b, label %a.exit/br i1 %a.stop, label %a.exit, label %check.b/' %t/shader.ll > %t/a.ll
; RUN: sed 's/br i1 %b.cont, label %next, label %b.exit/br i1 %b.stop, label %b.exit, label %next/' %t/shader.ll > %t/b.ll
; RUN: sed 's/br i1 %b.cont, label %next, label %b.exit/br i1 %b.stop, label %b.exit, label %next/' %t/a.ll > %t/ab.ll
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=4 %t/shader.ll -S -o %t/w4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/w4.ll | clang -O0 -x ir - -c -o %t/w4.o
; RUN: clang -O0 %t/w4.o %t/harness.c -o %t/run4
; RUN: %t/run4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=8 %t/shader.ll -S -o %t/w8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/w8.ll | clang -O0 -x ir - -c -o %t/w8.o
; RUN: clang -O0 %t/w8.o %t/harness.c -o %t/run8
; RUN: %t/run8 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=4 %t/a.ll -S -o %t/a4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/a4.ll | clang -O0 -x ir - -c -o %t/a4.o
; RUN: clang -O0 %t/a4.o %t/harness.c -o %t/arun4
; RUN: %t/arun4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=8 %t/a.ll -S -o %t/a8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/a8.ll | clang -O0 -x ir - -c -o %t/a8.o
; RUN: clang -O0 %t/a8.o %t/harness.c -o %t/arun8
; RUN: %t/arun8 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=4 %t/b.ll -S -o %t/b4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/b4.ll | clang -O0 -x ir - -c -o %t/b4.o
; RUN: clang -O0 %t/b4.o %t/harness.c -o %t/brun4
; RUN: %t/brun4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=8 %t/b.ll -S -o %t/b8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/b8.ll | clang -O0 -x ir - -c -o %t/b8.o
; RUN: clang -O0 %t/b8.o %t/harness.c -o %t/brun8
; RUN: %t/brun8 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=4 %t/ab.ll -S -o %t/ab4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/ab4.ll | clang -O0 -x ir - -c -o %t/ab4.o
; RUN: clang -O0 %t/ab4.o %t/harness.c -o %t/abrun4
; RUN: %t/abrun4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=8 %t/ab.ll -S -o %t/ab8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/ab8.ll | clang -O0 -x ir - -c -o %t/ab8.o
; RUN: clang -O0 %t/ab8.o %t/harness.c -o %t/abrun8
; RUN: %t/abrun8 | FileCheck %s
; RUN: sed -f %t/memory.sed %t/shader.ll > %t/memory.ll
; RUN: sed -f %t/memory.sed %t/ab.ll > %t/memory-ab.ll
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=4 %t/memory.ll -S -o %t/m4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/m4.ll | clang -O0 -x ir - -c -o %t/m4.o
; RUN: clang -O0 -DMEMORY_CHECK=1 %t/m4.o %t/harness.c -o %t/mrun4
; RUN: %t/mrun4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=8 %t/memory.ll -S -o %t/m8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/m8.ll | clang -O0 -x ir - -c -o %t/m8.o
; RUN: clang -O0 -DMEMORY_CHECK=1 %t/m8.o %t/harness.c -o %t/mrun8
; RUN: %t/mrun8 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=4 %t/memory-ab.ll -S -o %t/mab4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/mab4.ll | clang -O0 -x ir - -c -o %t/mab4.o
; RUN: clang -O0 -DMEMORY_CHECK=1 %t/mab4.o %t/harness.c -o %t/mabrun4
; RUN: %t/mabrun4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=8 %t/memory-ab.ll -S -o %t/mab8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/mab8.ll | clang -O0 -x ir - -c -o %t/mab8.o
; RUN: clang -O0 -DMEMORY_CHECK=1 %t/mab8.o %t/harness.c -o %t/mabrun8
; RUN: %t/mabrun8 | FileCheck %s
; RUN: sed 's/add i32 %b.choice, 0/call i32 @opaque()/' %t/shader.ll > %t/opaque.ll
; RUN: not feme-opt --llvm -passes=feme-cpu-linearize %t/opaque.ll -S -o /dev/null 2>&1 | FileCheck %s --check-prefix=REJECT
; RUN: sed 's/add i32 %b.choice, 0/load volatile i32, ptr %local, align 4/' %t/shader.ll > %t/volatile.ll
; RUN: not feme-opt --llvm -passes=feme-cpu-linearize %t/volatile.ll -S -o /dev/null 2>&1 | FileCheck %s --check-prefix=REJECT
; RUN: sed 's/%observed = load /%observed = load volatile /' %t/memory.ll > %t/memory-volatile.ll
; RUN: not feme-opt --llvm -passes=feme-cpu-linearize %t/memory-volatile.ll -S -o /dev/null 2>&1 | FileCheck %s --check-prefix=REJECT
; RUN: sed 's/%checked, ptr %check.local/%checked, ptr %resource_heap/' %t/memory.ll > %t/nonprivate.ll
; RUN: not feme-opt --llvm -passes=feme-cpu-linearize %t/nonprivate.ll -S -o /dev/null 2>&1 | FileCheck %s --check-prefix=REJECT

; Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
; See https://llvm.org/LICENSE.txt for license information.
; SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

; Two uniform body checks short-circuit to the same exit with different
; values and reasons. Preserve their order and the enclosing mask, including
; a finalized memory-bearing child before the checks. The second descriptor
; is invalid whenever the first check exits, so an unpredicated read fails.
; The memory variants also preserve skipped private stores and avoid null
; loads, without losing the distinct exit captures or partial-wave masks.
; CHECK: short-circuit-exits-pass
; REJECT: has an internal branch in a body shape this milestone does not yet lower

;--- shader.ll
define void @main(ptr %resource_heap, i32 %resource_heap_count,
    ptr %sampler_heap, i32 %sampler_heap_count,
    ptr %root_constants, i32 %root_constant_size,
    ptr %image_heap, i32 %image_heap_count) #0 {
entry:
  %local = alloca i32, align 4
  %check.local = alloca i32, align 4
  store i32 0, ptr %check.local, align 4
  %id = call i32 @llvm.dx.thread.id(i32 0)
  %initial = add i32 %id, 7
  store i32 %initial, ptr %local, align 4
  %offset32 = mul i32 %id, 4
  %offset = zext i32 %offset32 to i64
  %bound = and i32 %root_constant_size, 7
  %child.shift = lshr i32 %root_constant_size, 9
  %child.bound = and i32 %child.shift, 3
  %parity = and i32 %id, 1
  %eligible = icmp eq i32 %parity, 0
  br i1 %eligible, label %start, label %end
start:
  br label %header
header:
  %i = phi i32 [0, %start], [%pending.i, %back]
  %carry = phi i32 [7, %start], [%pending.carry, %back]
  %more = icmp ult i32 %i, %bound
  br i1 %more, label %child.entry, label %natural.exit
child.entry:
  br label %child.header
child.header:
  %j = phi i32 [0, %child.entry], [%next.j, %child.body]
  %child.acc = phi i32 [%carry, %child.entry], [%next.acc, %child.body]
  %child.more = icmp ult i32 %j, %child.bound
  br i1 %child.more, label %child.body, label %first
child.body:
  %old = load i32, ptr %local, align 4
  %sum = add i32 %i, %j
  %delta = add i32 %sum, 1
  %updated = add i32 %old, %delta
  store i32 %updated, ptr %local, align 4
  %next.acc = add i32 %child.acc, %updated
  %next.j = add i32 %j, 1
  br label %child.header
first:
  %read.offset32 = mul i32 %i, 4
  %read.offset = zext i32 %read.offset32 to i64
  %a.choice = call i32 @feme.cpu.resource.load.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 4, i64 %read.offset, i1 true)
  %a.cont = icmp ne i32 %a.choice, 0
  %a.stop = xor i1 %a.cont, true
  br i1 %a.cont, label %check.b, label %a.exit
check.b:
  %descriptor = select i1 %a.cont, i32 5, i32 99
  %b.choice = call i32 @feme.cpu.resource.load.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 %descriptor, i64 %read.offset, i1 true)
  %second.result = add i32 %b.choice, 0
  %b.cont = icmp ne i32 %second.result, 0
  %b.stop = xor i1 %b.cont, true
  br i1 %b.cont, label %next, label %b.exit
next:
  %next.carry = add i32 %child.acc, 1
  %next.i = add i32 %i, 1
  br label %Flow14
natural.exit:
  br label %Flow12
a.exit:
  br label %Flow13
b.exit:
  br label %Flow14
Flow14:
  %pending.i.b = phi i32 [%next.i, %next], [poison, %b.exit]
  %pending.carry.b = phi i32 [%next.carry, %next], [poison, %b.exit]
  %continue.b = phi i1 [true, %next], [false, %b.exit]
  %result.b = phi i32 [poison, %next], [%i, %b.exit]
  br label %Flow13
Flow13:
  %pending.i.a = phi i32 [%pending.i.b, %Flow14], [poison, %a.exit]
  %pending.carry.a = phi i32 [%pending.carry.b, %Flow14], [poison, %a.exit]
  %continue.a = phi i1 [%continue.b, %Flow14], [false, %a.exit]
  %result.a = phi i32 [%result.b, %Flow14], [%carry, %a.exit]
  %reason.a = phi i32 [22, %Flow14], [11, %a.exit]
  br label %Flow12
Flow12:
  %pending.i = phi i32 [%pending.i.a, %Flow13], [poison, %natural.exit]
  %pending.carry = phi i32 [%pending.carry.a, %Flow13], [poison, %natural.exit]
  %continue = phi i1 [%continue.a, %Flow13], [false, %natural.exit]
  %result = phi i32 [%result.a, %Flow13], [%carry, %natural.exit]
  %reason = phi i32 [%reason.a, %Flow13], [3, %natural.exit]
  br i1 %continue, label %back, label %exit
back:
  br label %header
exit:
  %last = load i32, ptr %local, align 4
  %check.last = load i32, ptr %check.local, align 4
  %reported.last = add i32 %last, %check.last
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 0, i64 %offset, i32 %result, i1 true)
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 1, i64 %offset, i32 %reason, i1 true)
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 2, i64 %offset, i32 %reported.last, i1 true)
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 3, i64 %offset, i32 %i, i1 true)
  br label %end
end:
  ret void
}
declare i32 @llvm.dx.thread.id(i32)
declare i32 @opaque()
declare i32 @feme.cpu.resource.load.raw.i32(ptr, i32, i32, i64, i1)
declare void @feme.cpu.resource.store.raw.i32(ptr, i32, i32, i64, i32, i1)
attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="7,1,1" }

;--- memory.sed
s/%second.result = add i32 %b.choice, 0/%checked = add i32 %b.choice, 1\
  store i32 %checked, ptr %check.local, align 4\
  %check.pointer = select i1 %a.cont, ptr %check.local, ptr null\
  %observed = load i32, ptr %check.pointer, align 4\
  %second.result = sub i32 %observed, 1/

;--- harness.c
#ifndef MEMORY_CHECK
#define MEMORY_CHECK 0
#endif

typedef __UINT32_TYPE__ u32;
typedef __INT32_TYPE__ i32;
typedef __UINT64_TYPE__ u64;
extern int puts(const char *);
extern int printf(const char *, ...);
extern void abort(void);
extern void exit(int);
typedef struct {
  void *heap;
  u32 heap_count;
  void *images;
  u32 image_count;
  void *samplers;
  u32 sampler_count;
  void *constants;
  u32 constant_size;
  void *subpass;
  u32 subpass_count;
  void *reserved[2];
} Resources;
typedef struct {
  Resources resources;
  u32 group_id[3], group_count[3];
  void *shared, *guard, *ranges;
  u32 range_count;
  void *reserved[1];
} Args;
extern void feme_cpu_entry_main(Args *);
static i32 Output[4][9];
static u32 StopA, StopB;
#define STRINGIFY_IMPL(x) #x
#define STRINGIFY(x) STRINGIFY_IMPL(x)
i32 load(void *, u32, u32, u64, _Bool) __asm__(
    STRINGIFY(__USER_LABEL_PREFIX__) "feme.cpu.resource.load.raw.i32");
i32 load(void *heap, u32 count, u32 index, u64 offset, _Bool mask) {
  if (!mask)
    return 0;
  if (index == 99) {
    puts("second-read-not-predicated");
    exit(74);
  }
  if (heap != Output || count != 6 || (index != 4 && index != 5) ||
      offset % 4 || offset >= 20)
    abort();
  return offset / 4 < (index == 4 ? StopA : StopB);
}
void store(void *, u32, u32, u64, i32, _Bool) __asm__(
    STRINGIFY(__USER_LABEL_PREFIX__) "feme.cpu.resource.store.raw.i32");
void store(void *heap, u32 count, u32 index, u64 offset, i32 value,
           _Bool mask) {
  if (!mask)
    return;
  if (heap != Output || count != 6 || index >= 4 || offset % 4 || offset >= 28)
    abort();
  Output[index][1 + offset / 4] = value;
}
int main(void) {
  Args args = {0};
  args.resources.heap = Output;
  args.resources.heap_count = 6;
  args.group_count[0] = args.group_count[1] = args.group_count[2] = 1;
  for (i32 bound = 0; bound != 6; ++bound)
    for (StopA = 0; StopA != 5; ++StopA)
      for (StopB = 0; StopB != 5; ++StopB)
        for (i32 child = 0; child != 3; ++child) {
          args.resources.constant_size =
              bound | (StopA << 3) | (StopB << 6) | (child << 9);
          for (u32 row = 0; row != 4; ++row)
            for (u32 lane = 0; lane != 9; ++lane)
              Output[row][lane] = -99;
          feme_cpu_entry_main(&args);
          for (u32 lane = 0; lane != 9; ++lane) {
            i32 result = -99, reason = -99, scratch = -99, i = -99;
            if (lane && lane < 8 && (lane - 1) % 2 == 0) {
              i32 carry = 7;
              i32 last_check = 0;
              scratch = lane - 1 + 7;
              for (i = 0; i < bound; ++i) {
                i32 acc = carry;
                for (i32 j = 0; j < child; ++j) {
                  scratch += i + j + 1;
                  acc += scratch;
                }
                if (i >= StopA) {
                  result = carry;
                  reason = 11;
                  break;
                }
                if (MEMORY_CHECK)
                  last_check = 1 + (i < StopB);
                if (i >= StopB) {
                  result = i;
                  reason = 22;
                  break;
                }
                carry = acc + 1;
              }
              if (i == bound) {
                result = carry;
                reason = 3;
              }
              scratch += last_check;
            }
            if (Output[0][lane] != result || Output[1][lane] != reason ||
                Output[2][lane] != scratch || Output[3][lane] != i) {
              printf("bound=%d a=%u b=%u child=%d lane=%u: "
                     "%d,%d,%d,%d != %d,%d,%d,%d\n",
                     bound, StopA, StopB, child, lane, Output[0][lane],
                     Output[1][lane], Output[2][lane], Output[3][lane], result,
                     reason, scratch, i);
              return 1;
            }
          }
        }
  puts("short-circuit-exits-pass");
  return 0;
}
