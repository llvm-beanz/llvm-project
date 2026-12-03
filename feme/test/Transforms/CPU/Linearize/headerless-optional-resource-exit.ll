; RUN: split-file %s %t
; RUN: sed 's/br i1 %gate, label %check, label %bypass/br i1 %gate.not, label %bypass, label %check/' %t/shader.ll > %t/g.ll
; RUN: sed 's/br i1 %more, label %body, label %exit/br i1 %more.not, label %exit, label %body/' %t/shader.ll > %t/c.ll
; RUN: sed 's/br i1 %more, label %body, label %exit/br i1 %more.not, label %exit, label %body/' %t/g.ll > %t/gc.ll
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=4 %t/shader.ll -S -o %t/w4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/w4.ll | clang -O0 -x ir - -c -o %t/w4.o
; RUN: clang -O0 %t/w4.o %t/harness.c -o %t/run4
; RUN: %t/run4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=8 %t/shader.ll -S -o %t/w8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/w8.ll | clang -O0 -x ir - -c -o %t/w8.o
; RUN: clang -O0 %t/w8.o %t/harness.c -o %t/run8
; RUN: %t/run8 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=4 %t/g.ll -S -o %t/g4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/g4.ll | clang -O0 -x ir - -c -o %t/g4.o
; RUN: clang -O0 %t/g4.o %t/harness.c -o %t/grun4
; RUN: %t/grun4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=8 %t/g.ll -S -o %t/g8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/g8.ll | clang -O0 -x ir - -c -o %t/g8.o
; RUN: clang -O0 %t/g8.o %t/harness.c -o %t/grun8
; RUN: %t/grun8 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=4 %t/c.ll -S -o %t/c4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/c4.ll | clang -O0 -x ir - -c -o %t/c4.o
; RUN: clang -O0 %t/c4.o %t/harness.c -o %t/crun4
; RUN: %t/crun4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=8 %t/c.ll -S -o %t/c8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/c8.ll | clang -O0 -x ir - -c -o %t/c8.o
; RUN: clang -O0 %t/c8.o %t/harness.c -o %t/crun8
; RUN: %t/crun8 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=4 %t/gc.ll -S -o %t/gc4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/gc4.ll | clang -O0 -x ir - -c -o %t/gc4.o
; RUN: clang -O0 %t/gc4.o %t/harness.c -o %t/gcrun4
; RUN: %t/gcrun4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=8 %t/gc.ll -S -o %t/gc8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/gc8.ll | clang -O0 -x ir - -c -o %t/gc8.o
; RUN: clang -O0 %t/gc8.o %t/harness.c -o %t/gcrun8
; RUN: %t/gcrun8 | FileCheck %s
; RUN: sed 's/%gate.offset = zext i32 0/%gate.offset = zext i32 %i/' %t/shader.ll > %t/carried.ll
; RUN: not feme-opt --llvm -passes=feme-cpu-linearize %t/carried.ll -S -o /dev/null 2>&1 | FileCheck %s --check-prefix=REJECT
; RUN: sed 's/%gate.ordinary = add i32 0, 0/%gate.ordinary = load i32, ptr %local, align 4/' %t/shader.ll > %t/memory-gate.ll
; RUN: not feme-opt --llvm -passes=feme-cpu-linearize %t/memory-gate.ll -S -o /dev/null 2>&1 | FileCheck %s --check-prefix=REJECT
; RUN: sed -f %t/masked-gate.sed %t/shader.ll > %t/masked-gate.ll
; RUN: not feme-opt --llvm -passes=feme-cpu-linearize %t/masked-gate.ll -S -o /dev/null 2>&1 | FileCheck %s --check-prefix=REJECT
; RUN: sed 's/%old = load /%old = load volatile /' %t/shader.ll > %t/volatile.ll
; RUN: not feme-opt --llvm -passes=feme-cpu-linearize %t/volatile.ll -S -o /dev/null 2>&1 | FileCheck %s --check-prefix=REJECT
; RUN: sed 's/; MASK_CHANGE/call void @feme.stage.discard(i1 true)/' %t/shader.ll > %t/discard.ll
; RUN: not feme-opt --llvm -passes=feme-cpu-linearize %t/discard.ll -S -o /dev/null 2>&1 | FileCheck %s --check-prefix=REJECT

; Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
; See https://llvm.org/LICENSE.txt for license information.
; SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

; The resource header gates a real internal exit check, not a header exit.
; Its bypass preserves carried state and rejoins the checked arm at the latch.
; A separate uniform latch bound makes skipped checks finite. Check both exit
; captures, memory diamonds, gate/check polarities, and mixed/empty/tail waves.
; CHECK: headerless-optional-exit-pass
; REJECT: has a mask-affecting operation in its body but no recognized uniform exit check

;--- shader.ll
define void @main(ptr %resource_heap, i32 %resource_heap_count,
    ptr %sampler_heap, i32 %sampler_heap_count,
    ptr %root_constants, i32 %root_constant_size,
    ptr %image_heap, i32 %image_heap_count) #0 {
entry:
  %local = alloca i32, align 4
  store i32 7, ptr %local, align 4
  %id = call i32 @llvm.dx.thread.id(i32 0)
  %offset32 = mul i32 %id, 4
  %offset = zext i32 %offset32 to i64
  %bound = and i32 %root_constant_size, 7
  %cap.shift = lshr i32 %root_constant_size, 3
  %cap = and i32 %cap.shift, 7
  %selection = lshr i32 %root_constant_size, 6
  %parity = and i32 %id, 1
  %selected.parity = icmp eq i32 %parity, %selection
  %all = icmp eq i32 %selection, 3
  %eligible = or i1 %selected.parity, %all
  br i1 %eligible, label %start, label %end
start:
  br label %header
header:
  %i = phi i32 [0, %start], [%next.i, %latch]
  %carry = phi i32 [7, %start], [%pending.carry, %latch]
  %gate.offset = zext i32 0 to i64
  %gate.value = call i32 @feme.cpu.resource.load.raw.i32(ptr %resource_heap, i32 %resource_heap_count, i32 4, i64 %gate.offset, i1 true)
  %gate.ordinary = add i32 0, 0
  %gate.source = add i32 %gate.value, %gate.ordinary
  %gate = icmp ne i32 %gate.source, 0
  %gate.not = xor i1 %gate, true
  br i1 %gate, label %check, label %bypass
check:
  %more = icmp ult i32 %i, %bound
  %more.not = xor i1 %more, true
  br i1 %more, label %body, label %exit
body:
  ; MASK_CHANGE
  %flag.offset32 = mul i32 %i, 4
  %flag.offset = zext i32 %flag.offset32 to i64
  %flag = call i32 @feme.cpu.resource.load.raw.i32(ptr %resource_heap, i32 %resource_heap_count, i32 5, i64 %flag.offset, i1 true)
  %choose = icmp ne i32 %flag, 0
  %load.ptr = select i1 %gate, ptr %local, ptr null
  %old = load i32, ptr %load.ptr, align 4
  br i1 %choose, label %left, label %right
left:
  %left.delta = add i32 %i, 2
  %left.next = add i32 %old, %left.delta
  br label %join
right:
  %right.delta = add i32 %i, 1
  %right.next = sub i32 %old, %right.delta
  br label %join
join:
  %updated = phi i32 [%left.next, %left], [%right.next, %right]
  store i32 %updated, ptr %local, align 4
  call void @feme.cpu.resource.store.raw.i32(ptr %resource_heap, i32 %resource_heap_count, i32 6, i64 %flag.offset, i32 %updated, i1 true)
  %next.carry = add i32 %carry, %updated
  br label %merge
bypass:
  br label %merge
merge:
  %pending.carry = phi i32 [%next.carry, %join], [%carry, %bypass]
  br label %latch
latch:
  %next.i = add i32 %i, 1
  %under.cap = icmp ult i32 %next.i, %cap
  br i1 %under.cap, label %header, label %exit
exit:
  %result = phi i32 [%carry, %check], [%pending.carry, %latch]
  %reason = phi i32 [11, %check], [22, %latch]
  %ticks = phi i32 [%i, %check], [%next.i, %latch]
  %last = load i32, ptr %local, align 4
  call void @feme.cpu.resource.store.raw.i32(ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 %offset, i32 %result, i1 true)
  call void @feme.cpu.resource.store.raw.i32(ptr %resource_heap, i32 %resource_heap_count, i32 1, i64 %offset, i32 %reason, i1 true)
  call void @feme.cpu.resource.store.raw.i32(ptr %resource_heap, i32 %resource_heap_count, i32 2, i64 %offset, i32 %ticks, i1 true)
  call void @feme.cpu.resource.store.raw.i32(ptr %resource_heap, i32 %resource_heap_count, i32 3, i64 %offset, i32 %last, i1 true)
  br label %end
end:
  ret void
}
declare i32 @llvm.dx.thread.id(i32)
declare i32 @feme.cpu.resource.load.raw.i32(ptr, i32, i32, i64, i1)
declare void @feme.cpu.resource.store.raw.i32(ptr, i32, i32, i64, i32, i1)
declare void @feme.stage.discard(i1)
declare <1 x i32> @llvm.masked.load.v1i32.p0(ptr, i32 immarg, <1 x i1>, <1 x i32>)
attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="7,1,1" }

;--- masked-gate.sed
s/%gate.ordinary = add i32 0, 0/%gate.masked = call <1 x i32> @llvm.masked.load.v1i32.p0(ptr %local, i32 4, <1 x i1> <i1 true>, <1 x i32> zeroinitializer)\
  %gate.ordinary = extractelement <1 x i32> %gate.masked, i32 0/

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
static i32 Output[4][9];
static u32 Gate, Pattern, GateReads, BodyReads, BodyWrites;
static i32 BodySum;
#define STRINGIFY_IMPL(x) #x
#define STRINGIFY(x) STRINGIFY_IMPL(x)
i32 load(void *, u32, u32, u64, _Bool) __asm__(
    STRINGIFY(__USER_LABEL_PREFIX__) "feme.cpu.resource.load.raw.i32");
i32 load(void *heap, u32 count, u32 index, u64 offset, _Bool mask) {
  if (!mask)
    return 0;
  if (heap != Output || count != 7 || (index != 4 && index != 5) ||
      offset % 4 || offset >= 16)
    abort();
  if (index == 4) {
    if (offset)
      abort();
    ++GateReads;
    return Gate;
  }
  ++BodyReads;
  return (Pattern >> ((offset / 4) % 2)) & 1;
}
void store(void *, u32, u32, u64, i32, _Bool) __asm__(
    STRINGIFY(__USER_LABEL_PREFIX__) "feme.cpu.resource.store.raw.i32");
void store(void *heap, u32 count, u32 index, u64 offset, i32 value,
           _Bool mask) {
  if (!mask)
    return;
  if (heap != Output || count != 7 || offset % 4)
    abort();
  if (index == 6) {
    if (offset >= 16)
      abort();
    ++BodyWrites;
    BodySum += value;
    return;
  }
  if (index >= 4 || offset >= 28)
    abort();
  Output[index][1 + offset / 4] = value;
}
int main(void) {
  Args args = {0};
  args.resources.heap = Output;
  args.resources.heap_count = 7;
  args.group_count[0] = args.group_count[1] = args.group_count[2] = 1;
  for (u32 bound = 0; bound != 5; ++bound)
    for (u32 cap = 1; cap != 5; ++cap)
      for (Gate = 0; Gate != 2; ++Gate)
        for (Pattern = 0; Pattern != 4; ++Pattern)
          for (u32 selection = 0; selection != 4; ++selection) {
            args.resources.constant_size =
                bound | (cap << 3) | (selection << 6);
            GateReads = BodyReads = BodyWrites = 0;
            BodySum = 0;
            u32 expected_gate = 0, expected_body = 0;
            i32 expected_sum = 0;
            for (u32 row = 0; row != 4; ++row)
              for (u32 lane = 0; lane != 9; ++lane)
                Output[row][lane] = -99;
            feme_cpu_entry_main(&args);
            for (u32 lane = 0; lane != 9; ++lane) {
              i32 carry = -99, reason = -99, ticks = -99, scratch = -99;
              if (lane && lane < 8 &&
                  (selection == 3 || (lane - 1) % 2 == selection)) {
                carry = scratch = 7;
                ticks = 0;
                for (;;) {
                  ++expected_gate;
                  if (Gate) {
                    if ((u32)ticks >= bound) {
                      reason = 11;
                      break;
                    }
                    ++expected_body;
                    scratch +=
                        (Pattern >> (ticks % 2)) & 1 ? ticks + 2 : -(ticks + 1);
                    expected_sum += scratch;
                    carry += scratch;
                  }
                  ++ticks;
                  if ((u32)ticks >= cap) {
                    reason = 22;
                    break;
                  }
                }
              }
              if (Output[0][lane] != carry || Output[1][lane] != reason ||
                  Output[2][lane] != ticks || Output[3][lane] != scratch) {
                printf("bound=%u cap=%u gate=%u pattern=%u selection=%u "
                       "lane=%u: %d,%d,%d,%d != %d,%d,%d,%d\n",
                       bound, cap, Gate, Pattern, selection, lane,
                       Output[0][lane], Output[1][lane], Output[2][lane],
                       Output[3][lane], carry, reason, ticks, scratch);
                return 1;
              }
            }
            if (GateReads != expected_gate || BodyReads != expected_body ||
                BodyWrites != expected_body || BodySum != expected_sum) {
              printf("reads=%u,%u writes=%u sum=%d != %u,%u,%u,%d\n", GateReads,
                     BodyReads, BodyWrites, BodySum, expected_gate,
                     expected_body, expected_body, expected_sum);
              return 1;
            }
          }
  puts("headerless-optional-exit-pass");
  return 0;
}
