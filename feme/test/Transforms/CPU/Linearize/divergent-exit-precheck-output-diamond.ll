; RUN: split-file %s %t
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=4 -S %t/shader.ll -o %t/w4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/w4.ll | clang -O0 -x ir - -c -o %t/w4.o
; RUN: clang -O0 %t/w4.o %t/harness.c -o %t/run4
; RUN: %t/run4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=8 -S %t/shader.ll -o %t/w8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/w8.ll | clang -O0 -x ir - -c -o %t/w8.o
; RUN: clang -O0 %t/w8.o %t/harness.c -o %t/run8
; RUN: %t/run8 | FileCheck %s
; RUN: sed 's/icmp slt i32 %i, %bound/icmp slt i32 %i, %root_constant_size/' %t/shader.ll > %t/uniform-header.ll
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=4 -S %t/uniform-header.ll -o %t/u4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/u4.ll | clang -O0 -x ir - -c -o %t/u4.o
; RUN: clang -O0 %t/u4.o %t/harness.c -o %t/urun4
; RUN: %t/urun4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=8 -S %t/uniform-header.ll -o %t/u8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/u8.ll | clang -O0 -x ir - -c -o %t/u8.o
; RUN: clang -O0 %t/u8.o %t/harness.c -o %t/urun8
; RUN: %t/urun8 | FileCheck %s
; RUN: sed -e '/^declare i32 @llvm.dx.thread.id(i32)/p' -e 's/^declare i32 @llvm.dx.thread.id(i32)/declare void @feme.stage.discard(i1)/' -e 's/^output:/output: call void @feme.stage.discard(i1 true)/' %t/shader.ll > %t/discard.ll
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=4 -S %t/discard.ll -o %t/d4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/d4.ll | clang -O0 -x ir - -c -o %t/d4.o
; RUN: clang -O0 -DDISCARD=1 %t/d4.o %t/harness.c -o %t/drun4
; RUN: %t/drun4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=8 -S %t/discard.ll -o %t/d8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/d8.ll | clang -O0 -x ir - -c -o %t/d8.o
; RUN: clang -O0 -DDISCARD=1 %t/d8.o %t/harness.c -o %t/drun8
; RUN: %t/drun8 | FileCheck %s

; Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
; See https://llvm.org/LICENSE.txt for license information.
; SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

; A closed output diamond after a processed child must use the parent mask
; before, not after, its exit check. Its merge supplies the check condition.
; Keep child carries, early-exit reasons, existing store predicates and
; partial waves intact. Reduced from cov-loop-fragcoord-identical-condition.
; CHECK: precheck-output-pass

;--- shader.ll
define void @main(ptr %resource_heap, i32 %resource_heap_count,
    ptr %sampler_heap, i32 %sampler_heap_count,
    ptr %root_constants, i32 %root_constant_size,
    ptr %image_heap, i32 %image_heap_count) #0 {
entry:
  %id = call i32 @llvm.dx.thread.id(i32 0)
  %offset32 = mul i32 %id, 4
  %offset = zext i32 %offset32 to i64
  %parity = and i32 %id, 1
  %write = icmp eq i32 %parity, 0
  %child.count = urem i32 %id, 3
  br label %header
header:
  %i = phi i32 [0, %entry], [%next.i, %back]
  %bound = call i32 @feme.cpu.resource.load.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 0, i1 true)
  %more = icmp slt i32 %i, %bound
  br i1 %more, label %child.entry, label %header.exit
header.exit:
  br label %Flow
child.entry:
  br label %child.header
child.header:
  %j = phi i32 [0, %child.entry], [%next.j, %child.body]
  %sum = phi i32 [0, %child.entry], [%next.sum, %child.body]
  %child.more = icmp ult i32 %j, %child.count
  br i1 %child.more, label %child.body, label %precheck
child.body:
  %child.base = mul i32 %i, 100
  %child.stamp = add i32 %child.base, %j
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 4, i64 %offset, i32 %child.stamp, i1 true)
  %next.j = add i32 %j, 1
  %next.sum = add i32 %sum, 5
  br label %child.header
precheck:
  %limit = call i32 @feme.cpu.resource.load.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count, i32 1, i64 %offset, i1 true)
  %stay = icmp slt i32 %i, %limit
  %other.limit = add i32 %limit, 1
  %other.stay = icmp slt i32 %i, %other.limit
  br i1 %write, label %output, label %skip
output:
  %base = add i32 %i, 10
  %stamp = add i32 %base, %sum
  %iter.parity = and i32 %i, 1
  %enabled = icmp eq i32 %iter.parity, 0
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 2, i64 %offset, i32 %stamp, i1 %enabled)
  br label %check
skip:
  br label %check
check:
  %keep = phi i1 [%stay, %output], [%other.stay, %skip]
  br i1 %keep, label %increment, label %check.exit
check.exit:
  br label %Flow1
increment:
  %inc = add i32 %i, 1
  br label %Flow1
Flow1:
  %carry = phi i32 [%inc, %increment], [poison, %check.exit]
  %stop = phi i1 [false, %increment], [true, %check.exit]
  br label %Flow
Flow:
  %next.i = phi i32 [%carry, %Flow1], [poison, %header.exit]
  %normal = phi i1 [false, %Flow1], [true, %header.exit]
  %exit = phi i1 [%stop, %Flow1], [true, %header.exit]
  br i1 %exit, label %done, label %back
back:
  br label %header
done:
  %reason = select i1 %normal, i32 1, i32 2
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 3, i64 %offset, i32 %reason, i1 true)
  ret void
}
declare i32 @llvm.dx.thread.id(i32)
declare i32 @feme.cpu.resource.load.raw.i32(ptr, i32, i32, i64, i1)
declare void @feme.cpu.resource.store.raw.i32(ptr, i32, i32, i64, i32, i1)
attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="7,1,1" }

;--- harness.c
#ifndef DISCARD
#define DISCARD 0
#endif

typedef __UINT32_TYPE__ u32;
typedef __INT32_TYPE__ i32;
typedef __UINT64_TYPE__ u64;
extern int puts(const char *);
extern int printf(const char *, ...);
extern void abort(void);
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
static i32 Bound, Limit, Output[3][9];
#define STRINGIFY_IMPL(x) #x
#define STRINGIFY(x) STRINGIFY_IMPL(x)
i32 load(void *, u32, u32, u64, _Bool) __asm__(
    STRINGIFY(__USER_LABEL_PREFIX__) "feme.cpu.resource.load.raw.i32");
i32 load(void *heap, u32 count, u32 index, u64 offset, _Bool mask) {
  if (!mask)
    return 0;
  if (heap != Output || count != 5 || index > 1 || offset % 4 || offset >= 28 ||
      (index == 0 && offset))
    abort();
  return index ? Limit + (i32)(offset / 4 % 3) - 1 : Bound;
}
void store(void *, u32, u32, u64, i32, _Bool) __asm__(
    STRINGIFY(__USER_LABEL_PREFIX__) "feme.cpu.resource.store.raw.i32");
void store(void *heap, u32 count, u32 index, u64 offset, i32 value,
           _Bool mask) {
  if (!mask)
    return;
  if (heap != Output || count != 5 || index < 2 || index > 4 || offset % 4 ||
      offset >= 28)
    abort();
  Output[index - 2][1 + offset / 4] = value;
}
int main(void) {
  Args args = {0};
  args.resources.heap = Output;
  args.resources.heap_count = 5;
  args.group_count[0] = args.group_count[1] = args.group_count[2] = 1;
  for (Bound = 0; Bound != 7; ++Bound)
    for (Limit = 0; Limit != 7; ++Limit) {
      args.resources.constant_size = Bound;
      for (u32 row = 0; row != 3; ++row)
        for (u32 lane = 0; lane != 9; ++lane)
          Output[row][lane] = -99;
      feme_cpu_entry_main(&args);
      for (u32 lane = 0; lane != 9; ++lane) {
        i32 stamp = -99, reason = -99, child = -99;
        if (lane && lane < 8) {
          u32 id = lane - 1;
          reason = 1;
          for (i32 i = 0; i < Bound; ++i) {
            if (id % 3)
              child = 100 * i + id % 3 - 1;
            if (DISCARD && id % 2 == 0) {
              reason = -99;
              break;
            }
            if (id % 2 == 0 && i % 2 == 0)
              stamp = i + 10 + 5 * (id % 3);
            if (i >= Limit + (i32)(id % 3) - 1 + (id % 2 != 0)) {
              reason = 2;
              break;
            }
          }
        }
        if (Output[0][lane] != stamp || Output[1][lane] != reason ||
            Output[2][lane] != child) {
          printf("bound=%d limit=%d lane=%u: %d,%d,%d != %d,%d,%d\n", Bound,
                 Limit, lane, Output[0][lane], Output[1][lane], Output[2][lane],
                 stamp, reason, child);
          return 1;
        }
      }
    }
  puts("precheck-output-pass");
  return 0;
}
