; RUN: split-file %s %t
; RUN: sed 's/br i1 %gate.on, label %read.check, label %bypass/br i1 %gate.off, label %bypass, label %read.check/' %t/shader.ll > %t/a.ll
; RUN: sed 's/br i1 %check.keep, label %body, label %check.exit/br i1 %check.stop, label %check.exit, label %body/' %t/shader.ll > %t/b.ll
; RUN: sed 's/br i1 %check.keep, label %body, label %check.exit/br i1 %check.stop, label %check.exit, label %body/' %t/a.ll > %t/ab.ll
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
; RUN: sed 's/xor i1 %gate.on, false/call i1 @opaque()/' %t/shader.ll > %t/opaque.ll
; RUN: not feme-opt --llvm -passes=feme-cpu-linearize %t/opaque.ll -S -o /dev/null 2>&1 | FileCheck %s --check-prefix=REJECT
; RUN: sed 's/xor i1 %gate.on, false/load volatile i1, ptr %local.flag, align 4/' %t/shader.ll > %t/volatile.ll
; RUN: not feme-opt --llvm -passes=feme-cpu-linearize %t/volatile.ll -S -o /dev/null 2>&1 | FileCheck %s --check-prefix=REJECT
; RUN: sed 's/store i32 %flip, ptr %local.flag, align 4/call void @side.effect()/' %t/shader.ll > %t/opaque-merge.ll
; RUN: not feme-opt --llvm -passes=feme-cpu-linearize %t/opaque-merge.ll -S -o /dev/null 2>&1 | FileCheck %s --check-prefix=REJECT

; Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
; See https://llvm.org/LICENSE.txt for license information.
; SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

; An initially uniform private-memory guard becomes lane-dependent after
; masking. Its bypass must skip both the resource exit check and the checked
; work. The descriptor is invalid on bypassed lanes; captures, checked stores,
; enclosing masks and zero-trip/partial waves are observable in native output.
; CHECK: memory-guarded-exit-pass
; REJECT: has an internal branch in a body shape this milestone does not yet lower

;--- shader.ll
define void @main(ptr %resource_heap, i32 %resource_heap_count,
    ptr %sampler_heap, i32 %sampler_heap_count,
    ptr %root_constants, i32 %root_constant_size,
    ptr %image_heap, i32 %image_heap_count) #0 {
entry:
  %local.flag = alloca i32, align 4
  %scratch = alloca i32, align 4
  %id = call i32 @llvm.dx.thread.id(i32 0)
  %pair = lshr i32 %id, 1
  %pattern = lshr i32 %root_constant_size, 9
  %seed = xor i32 %pair, %pattern
  %initial.flag = and i32 %seed, 1
  store i32 %initial.flag, ptr %local.flag, align 4
  %initial.scratch = add i32 %id, 7
  store i32 %initial.scratch, ptr %scratch, align 4
  %offset32 = mul i32 %id, 4
  %offset = zext i32 %offset32 to i64
  %bound = and i32 %root_constant_size, 7
  %parity = and i32 %id, 1
  %eligible = icmp eq i32 %parity, 0
  br i1 %eligible, label %start, label %end
start:
  br label %header
header:
  %i = phi i32 [0, %start], [%next.i, %back]
  %carry = phi i32 [10, %start], [%next.carry, %back]
  %more = icmp ult i32 %i, %bound
  br i1 %more, label %gate, label %natural.exit
gate:
  %flag = load i32, ptr %local.flag, align 4
  %gate.on = icmp ne i32 %flag, 0
  %gate.off = xor i1 %gate.on, true
  br i1 %gate.on, label %read.check, label %bypass
bypass:
  br label %increment
read.check:
  %mask.copy = xor i1 %gate.on, false
  %descriptor = select i1 %mask.copy, i32 4, i32 99
  %read.offset32 = mul i32 %i, 4
  %read.offset = zext i32 %read.offset32 to i64
  %r = call i32 @feme.cpu.resource.load.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 %descriptor, i64 %read.offset, i1 true)
  %check.keep = icmp ne i32 %r, 0
  %check.stop = xor i1 %check.keep, true
  br i1 %check.keep, label %body, label %check.exit
body:
  %old = load i32, ptr %scratch, align 4
  %delta = add i32 %i, 3
  %updated = add i32 %old, %delta
  store i32 %updated, ptr %scratch, align 4
  %body.carry = add i32 %carry, %updated
  br label %increment
increment:
  %merged.carry = phi i32 [%carry, %bypass], [%body.carry, %body]
  %inc = add i32 %i, 1
  %flip = xor i32 %flag, 1
  store i32 %flip, ptr %local.flag, align 4
  br label %Flow3
check.exit:
  br label %Flow3
Flow3:
  %pending.i = phi i32 [%inc, %increment], [poison, %check.exit]
  %pending.carry = phi i32 [%merged.carry, %increment], [poison, %check.exit]
  %stop.loop = phi i1 [false, %increment], [true, %check.exit]
  br label %Flow2
natural.exit:
  br label %Flow2
Flow2:
  %next.i = phi i32 [%pending.i, %Flow3], [poison, %natural.exit]
  %next.carry = phi i32 [%pending.carry, %Flow3], [poison, %natural.exit]
  %reason = phi i32 [11, %Flow3], [3, %natural.exit]
  %exit.loop = phi i1 [%stop.loop, %Flow3], [true, %natural.exit]
  br i1 %exit.loop, label %exit, label %back
back:
  br label %header
exit:
  %last = load i32, ptr %scratch, align 4
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 0, i64 %offset, i32 %carry, i1 true)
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
declare i1 @opaque()
declare void @side.effect()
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
static u32 Stop;
#define STRINGIFY_IMPL(x) #x
#define STRINGIFY(x) STRINGIFY_IMPL(x)
i32 load(void *, u32, u32, u64, _Bool) __asm__(
    STRINGIFY(__USER_LABEL_PREFIX__) "feme.cpu.resource.load.raw.i32");
i32 load(void *heap, u32 count, u32 index, u64 offset, _Bool mask) {
  if (!mask)
    return 0;
  if (index == 99) {
    puts("optional-read-not-predicated");
    exit(75);
  }
  if (heap != Output || count != 5 || index != 4 ||
      offset % 4 || offset >= 20)
    abort();
  return offset / 4 < Stop;
}
void store(void *, u32, u32, u64, i32, _Bool) __asm__(
    STRINGIFY(__USER_LABEL_PREFIX__) "feme.cpu.resource.store.raw.i32");
void store(void *heap, u32 count, u32 index, u64 offset, i32 value,
           _Bool mask) {
  if (!mask)
    return;
  if (heap != Output || count != 5 || index >= 4 || offset % 4 || offset >= 28)
    abort();
  Output[index][1 + offset / 4] = value;
}
int main(void) {
  Args args = {0};
  args.resources.heap = Output;
  args.resources.heap_count = 5;
  args.group_count[0] = args.group_count[1] = args.group_count[2] = 1;
  for (i32 bound = 0; bound != 6; ++bound)
    for (Stop = 0; Stop != 6; ++Stop)
      for (u32 pattern = 0; pattern != 2; ++pattern) {
        args.resources.constant_size = bound | (pattern << 9);
        for (u32 row = 0; row != 4; ++row)
          for (u32 lane = 0; lane != 9; ++lane)
            Output[row][lane] = -99;
        feme_cpu_entry_main(&args);
        for (u32 lane = 0; lane != 9; ++lane) {
          i32 carry = -99, reason = -99, scratch = -99, i = -99;
          if (lane && lane < 8 && (lane - 1) % 2 == 0) {
            carry = 10;
            scratch = lane - 1 + 7;
            u32 flag = ((lane - 1) / 2 ^ pattern) & 1;
            for (i = 0; i < bound; ++i) {
              if (flag) {
                if (i >= Stop)
                  break;
                scratch += i + 3;
                carry += scratch;
              }
              flag ^= 1;
            }
            reason = i == bound ? 3 : 11;
          }
          if (Output[0][lane] != carry || Output[1][lane] != reason ||
              Output[2][lane] != scratch || Output[3][lane] != i) {
            printf("bound=%d stop=%u pattern=%u lane=%u: "
                   "%d,%d,%d,%d != %d,%d,%d,%d\n",
                   bound, Stop, pattern, lane, Output[0][lane],
                   Output[1][lane], Output[2][lane], Output[3][lane],
                   carry, reason, scratch, i);
            return 1;
          }
        }
      }
  puts("memory-guarded-exit-pass");
  return 0;
}
