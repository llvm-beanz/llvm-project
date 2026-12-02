; RUN: split-file %s %t
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=4 -S %t/shader.ll -o %t/w4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/w4.ll | clang -O0 -x ir - -c -o %t/w4.o
; RUN: clang -O0 %t/w4.o %t/harness.c -o %t/run4
; RUN: %t/run4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=8 -S %t/shader.ll -o %t/w8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/w8.ll | clang -O0 -x ir - -c -o %t/w8.o
; RUN: clang -O0 %t/w8.o %t/harness.c -o %t/run8
; RUN: %t/run8 | FileCheck %s
; RUN: sed 's/br i1 %enabled, label %check, label %bypass/br i1 %disabled, label %bypass, label %check/' %t/shader.ll > %t/reverse.ll
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=4 -S %t/reverse.ll -o %t/r4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/r4.ll | clang -O0 -x ir - -c -o %t/r4.o
; RUN: clang -O0 %t/r4.o %t/harness.c -o %t/rrun4
; RUN: %t/rrun4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=8 -S %t/reverse.ll -o %t/r8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/r8.ll | clang -O0 -x ir - -c -o %t/r8.o
; RUN: clang -O0 %t/r8.o %t/harness.c -o %t/rrun8
; RUN: %t/rrun8 | FileCheck %s

; Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
; See https://llvm.org/LICENSE.txt for license information.
; SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

; A uniform optional exit precedes a child with its own resource-derived
; exit. Keep the optional gate uniform after masking its resource reads,
; including child carries, zero trips, enclosing masks and partial waves.
; Reduced from graphicsfuzz.two-2-iteration-loops.
; CHECK: uniform-nested-exit-pass

;--- shader.ll
define void @main(ptr %resource_heap, i32 %resource_heap_count,
    ptr %sampler_heap, i32 %sampler_heap_count,
    ptr %root_constants, i32 %root_constant_size,
    ptr %image_heap, i32 %image_heap_count) #0 {
entry:
  %id = call i32 @llvm.dx.thread.id(i32 0)
  %offset32 = mul i32 %id, 4
  %offset = zext i32 %offset32 to i64
  %child.bound = and i32 %id, 3
  %bound = and i32 %root_constant_size, 7
  %stop = lshr i32 %root_constant_size, 3
  %parity = and i32 %id, 1
  %eligible = icmp eq i32 %parity, 0
  br i1 %eligible, label %start, label %skip
skip:
  br label %end
start:
  br label %header
header:
  %i = phi i32 [0, %start], [%flow.i, %back]
  %carry = phi i32 [7, %start], [%final.carry, %back]
  %more = icmp ult i32 %i, %bound
  br i1 %more, label %gate, label %header.exit
header.exit:
  br label %Flow
gate:
  %gate.offset32 = mul i32 %i, 4
  %gate.offset = zext i32 %gate.offset32 to i64
  %gate.value = call i32 @feme.cpu.resource.load.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 0, i64 %gate.offset, i1 true)
  %enabled = icmp ne i32 %gate.value, 0
  %disabled = xor i1 %enabled, true
  %stamp = add i32 %i, 100
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 2, i64 %offset, i32 %stamp, i1 true)
  br i1 %enabled, label %check, label %bypass
bypass:
  br label %merge
check:
  %keep = icmp ne i32 %i, %stop
  br i1 %keep, label %child.entry, label %check.exit
check.exit:
  br label %Flow1
child.entry:
  br label %child.header
child.header:
  %j = phi i32 [0, %child.entry], [%child.result, %child.back]
  %extra = phi i32 [1, %child.entry], [%child.next.extra, %child.back]
  %child.more = icmp ult i32 %j, %child.bound
  br i1 %child.more, label %child.body, label %child.header.exit
child.header.exit:
  br label %ChildFlow
child.body:
  %next.j = add i32 %j, 1
  %child.base = mul i32 %i, 10
  %child.stamp = add i32 %child.base, %j
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 3, i64 %offset, i32 %child.stamp, i1 true)
  %first = icmp eq i32 %extra, 0
  br i1 %first, label %child.first, label %child.read
child.first:
  br label %child.check
child.read:
  %child.offset32 = mul i32 %j, 4
  %child.offset = zext i32 %child.offset32 to i64
  %limit = call i32 @feme.cpu.resource.load.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 1, i64 %child.offset, i1 true)
  %loaded.keep = icmp ult i32 %j, %limit
  br label %child.check
child.check:
  %child.keep = phi i1 [%first, %child.first], [%loaded.keep, %child.read]
  br i1 %child.keep, label %child.store, label %child.check.exit
child.check.exit:
  br label %ChildFlow1
child.store:
  %next.extra = add i32 %extra, 1
  br label %ChildFlow1
ChildFlow1:
  %body.extra = phi i32 [poison, %child.check.exit], [%next.extra, %child.store]
  %body.stop = phi i1 [true, %child.check.exit], [false, %child.store]
  br label %ChildFlow
ChildFlow:
  %child.next.extra = phi i32 [poison, %child.header.exit],
      [%body.extra, %ChildFlow1]
  %child.result = phi i32 [%j, %child.header.exit],
      [%next.j, %ChildFlow1]
  %child.stop = phi i1 [true, %child.header.exit],
      [%body.stop, %ChildFlow1]
  br i1 %child.stop, label %child.done, label %child.back
child.back:
  br label %child.header
child.done:
  %gain = mul i32 %child.result, 5
  %child.sum = add i32 %carry, %gain
  br label %merge
merge:
  %result = phi i32 [%carry, %bypass], [%child.sum, %child.done]
  %inc = add i32 %i, 1
  br label %Flow1
Flow1:
  %next.carry = phi i32 [%result, %merge], [%carry, %check.exit]
  %next.i = phi i32 [%inc, %merge], [poison, %check.exit]
  %stop.now = phi i1 [false, %merge], [true, %check.exit]
  br label %Flow
Flow:
  %flow.i = phi i32 [%next.i, %Flow1], [poison, %header.exit]
  %final.carry = phi i32 [%next.carry, %Flow1], [%carry, %header.exit]
  %normal = phi i1 [false, %Flow1], [true, %header.exit]
  %exit = phi i1 [%stop.now, %Flow1], [true, %header.exit]
  br i1 %exit, label %done, label %back
back:
  br label %header
done:
  %reason = select i1 %normal, i32 1, i32 2
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 4, i64 %offset, i32 %final.carry, i1 true)
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 5, i64 %offset, i32 %reason, i1 true)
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
static i32 Mode, Limit, Output[4][9];
#define STRINGIFY_IMPL(x) #x
#define STRINGIFY(x) STRINGIFY_IMPL(x)
i32 load(void *, u32, u32, u64, _Bool) __asm__(
    STRINGIFY(__USER_LABEL_PREFIX__) "feme.cpu.resource.load.raw.i32");
i32 load(void *heap, u32 count, u32 index, u64 offset, _Bool mask) {
  if (!mask)
    return 0;
  if (heap != Output || count != 6 || index > 1 || offset % 4 ||
      offset >= (index ? 12 : 20))
    abort();
  return index ? Limit : Mode == 1 || (Mode == 2 && offset % 8 == 0);
}
void store(void *, u32, u32, u64, i32, _Bool) __asm__(
    STRINGIFY(__USER_LABEL_PREFIX__) "feme.cpu.resource.store.raw.i32");
void store(void *heap, u32 count, u32 index, u64 offset, i32 value,
           _Bool mask) {
  if (!mask)
    return;
  if (heap != Output || count != 6 || index < 2 || index > 5 || offset % 4 ||
      offset >= 28)
    abort();
  Output[index - 2][1 + offset / 4] = value;
}
int main(void) {
  Args args = {0};
  args.resources.heap = Output;
  args.resources.heap_count = 6;
  args.group_count[0] = args.group_count[1] = args.group_count[2] = 1;
  for (i32 bound = 0; bound != 5; ++bound)
    for (i32 stop = 0; stop != 5; ++stop)
      for (Mode = 0; Mode != 3; ++Mode)
        for (Limit = 0; Limit != 4; ++Limit) {
          args.resources.constant_size = bound | (stop << 3);
          for (u32 row = 0; row != 4; ++row)
            for (u32 lane = 0; lane != 9; ++lane)
              Output[row][lane] = -99;
          feme_cpu_entry_main(&args);
          for (u32 lane = 0; lane != 9; ++lane) {
            i32 stamp = -99, child = -99, carry = -99, reason = -99;
            if (lane && lane < 8 && (lane - 1) % 2 == 0) {
              carry = 7;
              reason = 1;
              for (i32 i = 0; i < bound; ++i) {
                stamp = 100 + i;
                if (Mode == 0 || (Mode == 2 && i % 2 != 0))
                  continue;
                if (i == stop) {
                  reason = 2;
                  break;
                }
                for (i32 j = 0; j < (i32)((lane - 1) % 4); ++j) {
                  carry += 5;
                  child = 10 * i + j;
                  if (j >= Limit)
                    break;
                }
              }
            }
            if (Output[0][lane] != stamp || Output[1][lane] != child ||
                Output[2][lane] != carry || Output[3][lane] != reason) {
              printf("bound=%d stop=%d mode=%d limit=%d lane=%u: "
                     "%d,%d,%d,%d != %d,%d,%d,%d\n",
                     bound, stop, Mode, Limit, lane, Output[0][lane],
                     Output[1][lane], Output[2][lane], Output[3][lane], stamp,
                     child, carry, reason);
              return 1;
            }
          }
        }
  puts("uniform-nested-exit-pass");
  return 0;
}
