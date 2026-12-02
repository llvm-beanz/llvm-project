; RUN: split-file %s %t
; RUN: sed 's/br i1 %a.cont, label %check.b, label %a.exit/br i1 %a.stop, label %a.exit, label %check.b/' %t/shader.ll > %t/a.ll
; RUN: sed 's/br i1 %b.cont, label %child.entry, label %b.exit/br i1 %b.stop, label %b.exit, label %child.entry/' %t/shader.ll > %t/b.ll
; RUN: sed 's/br i1 %b.cont, label %child.entry, label %b.exit/br i1 %b.stop, label %b.exit, label %child.entry/' %t/a.ll > %t/ab.ll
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

; Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
; See https://llvm.org/LICENSE.txt for license information.
; SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

; Keep two short-circuit header checks ahead of a finalized child and its
; divergent parent exit. Observe both header reasons, child exit captures,
; checked memory, partial waves and enclosing masks. The second descriptor
; is invalid whenever the first check exits.
; CHECK: short-circuit-header-exits-pass

;--- shader.ll
define void @main(ptr %resource_heap, i32 %resource_heap_count,
    ptr %sampler_heap, i32 %sampler_heap_count,
    ptr %root_constants, i32 %root_constant_size,
    ptr %image_heap, i32 %image_heap_count) #0 {
entry:
  %local = alloca i32, align 4
  %id = call i32 @llvm.dx.thread.id(i32 0)
  %initial = add i32 %id, 7
  store i32 %initial, ptr %local, align 4
  %offset32 = mul i32 %id, 4
  %offset = zext i32 %offset32 to i64
  %bound = and i32 %root_constant_size, 7
  %child.shift = lshr i32 %root_constant_size, 9
  %child.bound = and i32 %child.shift, 3
  %pattern = lshr i32 %root_constant_size, 11
  %pair = lshr i32 %id, 1
  %seed = add i32 %pair, %pattern
  %parity = and i32 %id, 1
  %eligible = icmp eq i32 %parity, 0
  br i1 %eligible, label %start, label %end
start:
  br label %header
header:
  %i = phi i32 [0, %start], [%pending.i, %back]
  %carry = phi i32 [7, %start], [%pending.carry, %back]
  %more = icmp ult i32 %i, %bound
  %read.offset32 = mul i32 %i, 4
  %read.offset = zext i32 %read.offset32 to i64
  %a.choice = call i32 @feme.cpu.resource.load.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 4, i64 %read.offset, i1 true)
  %a.keep = icmp ne i32 %a.choice, 0
  %a.cont = and i1 %more, %a.keep
  %a.stop = xor i1 %a.cont, true
  br i1 %a.cont, label %check.b, label %a.exit
check.b:
  %descriptor = select i1 %a.cont, i32 5, i32 99
  %b.choice = call i32 @feme.cpu.resource.load.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 %descriptor, i64 %read.offset, i1 true)
  %b.cont = icmp ne i32 %b.choice, 0
  %b.stop = xor i1 %b.cont, true
  br i1 %b.cont, label %child.entry, label %b.exit
child.entry:
  %limit.seed = add i32 %seed, %i
  %limit = and i32 %limit.seed, 3
  br label %child.header
child.header:
  %j = phi i32 [0, %child.entry], [%pending.j, %child.back]
  %child.acc = phi i32 [%carry, %child.entry], [%pending.acc, %child.back]
  %child.more = icmp ult i32 %j, %child.bound
  br i1 %child.more, label %child.check, label %child.natural
child.check:
  %child.keep = icmp ult i32 %j, %limit
  br i1 %child.keep, label %child.body, label %child.break
child.body:
  %old = load i32, ptr %local, align 4
  %sum = add i32 %i, %j
  %delta = add i32 %sum, 1
  %updated = add i32 %old, %delta
  store i32 %updated, ptr %local, align 4
  %next.acc = add i32 %child.acc, %updated
  %next.j = add i32 %j, 1
  br label %Flow11
child.natural:
  br label %Flow10
child.break:
  br label %Flow11
Flow11:
  %pending.j.check = phi i32 [%next.j, %child.body], [poison, %child.break]
  %pending.acc.check = phi i32 [%next.acc, %child.body], [poison, %child.break]
  %check.cont = phi i1 [true, %child.body], [false, %child.break]
  br label %Flow10
Flow10:
  %pending.j = phi i32 [%pending.j.check, %Flow11], [poison, %child.natural]
  %pending.acc = phi i32 [%pending.acc.check, %Flow11], [poison, %child.natural]
  %child.cont = phi i1 [%check.cont, %Flow11], [false, %child.natural]
  %child.early = phi i1 [true, %Flow11], [false, %child.natural]
  br i1 %child.cont, label %child.back, label %child.done
child.back:
  br label %child.header
child.done:
  br i1 %child.early, label %check.exit, label %next
next:
  %next.carry = add i32 %child.acc, 1
  %next.i = add i32 %i, 1
  br label %Flow14
check.exit:
  br label %Flow14
a.exit:
  br label %Flow12
b.exit:
  br label %Flow13
Flow14:
  %pending.i.c = phi i32 [%next.i, %next], [poison, %check.exit]
  %pending.carry.c = phi i32 [%next.carry, %next], [poison, %check.exit]
  %continue.c = phi i1 [true, %next], [false, %check.exit]
  br label %Flow13
Flow13:
  %pending.i.b = phi i32 [%pending.i.c, %Flow14], [poison, %b.exit]
  %pending.carry.b = phi i32 [%pending.carry.c, %Flow14], [poison, %b.exit]
  %continue.b = phi i1 [%continue.c, %Flow14], [false, %b.exit]
  %result.b = phi i32 [%child.acc, %Flow14], [%carry, %b.exit]
  %reason.b = phi i32 [33, %Flow14], [22, %b.exit]
  br label %Flow12
Flow12:
  %pending.i = phi i32 [%pending.i.b, %Flow13], [poison, %a.exit]
  %pending.carry = phi i32 [%pending.carry.b, %Flow13], [poison, %a.exit]
  %continue = phi i1 [%continue.b, %Flow13], [false, %a.exit]
  %result = phi i32 [%result.b, %Flow13], [%carry, %a.exit]
  %reason = phi i32 [%reason.b, %Flow13], [11, %a.exit]
  br i1 %continue, label %back, label %exit
back:
  br label %header
exit:
  %last = load i32, ptr %local, align 4
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 0, i64 %offset, i32 %result, i1 true)
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 1, i64 %offset, i32 %reason, i1 true)
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 2, i64 %offset, i32 %last, i1 true)
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 3, i64 %offset, i32 %i, i1 true)
  br label %end
end:
  ret void
}
declare i32 @llvm.dx.thread.id(i32)
declare i32 @feme.cpu.resource.load.raw.i32(ptr, i32, i32, i64, i1)
declare void @feme.cpu.resource.store.raw.i32(ptr, i32, i32, i64, i32, i1)
attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="7,1,1" }

;--- harness.c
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
    puts("header-read-not-predicated");
    exit(76);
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
  for (i32 bound = 0; bound != 5; ++bound)
    for (StopA = 0; StopA != 5; ++StopA)
      for (StopB = 0; StopB != 5; ++StopB)
        for (i32 child = 0; child != 4; ++child)
          for (i32 pattern = 0; pattern != 2; ++pattern) {
            args.resources.constant_size =
                bound | (child << 9) | (pattern << 11);
            for (u32 row = 0; row != 4; ++row)
              for (u32 lane = 0; lane != 9; ++lane)
                Output[row][lane] = -99;
            feme_cpu_entry_main(&args);
            for (u32 lane = 0; lane != 9; ++lane) {
              i32 result = -99, reason = -99, scratch = -99, i = -99;
              if (lane && lane < 8 && (lane - 1) % 2 == 0) {
                i32 id = lane - 1, carry = 7;
                scratch = id + 7;
                for (i = 0;; ++i) {
                  if (i >= bound || i >= StopA) {
                    result = carry;
                    reason = 11;
                    break;
                  }
                  if (i >= StopB) {
                    result = carry;
                    reason = 22;
                    break;
                  }
                  i32 acc = carry, limit = ((id / 2) + pattern + i) & 3;
                  i32 j;
                  for (j = 0; j < child && j < limit; ++j) {
                    scratch += i + j + 1;
                    acc += scratch;
                  }
                  if (j != child) {
                    result = acc;
                    reason = 33;
                    break;
                  }
                  carry = acc + 1;
                }
              }
              if (Output[0][lane] != result || Output[1][lane] != reason ||
                  Output[2][lane] != scratch || Output[3][lane] != i) {
                printf("bound=%d a=%u b=%u child=%d pattern=%d lane=%u: "
                       "%d,%d,%d,%d != %d,%d,%d,%d\n",
                       bound, StopA, StopB, child, pattern, lane,
                       Output[0][lane], Output[1][lane], Output[2][lane],
                       Output[3][lane], result, reason, scratch, i);
                return 1;
              }
            }
          }
  puts("short-circuit-header-exits-pass");
  return 0;
}
