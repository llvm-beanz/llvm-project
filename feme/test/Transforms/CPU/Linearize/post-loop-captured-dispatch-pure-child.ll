; RUN: split-file %s %t
; RUN: feme-opt --llvm -passes=verify -S %t/shader.ll -o /dev/null
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=4 -S %t/shader.ll -o %t/w4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/w4.ll | clang -O0 -x ir - -c -o %t/w4.o
; RUN: clang -O0 %t/w4.o %t/harness.c -o %t/run4
; RUN: %t/run4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=8 -S %t/shader.ll -o %t/w8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/w8.ll | clang -O0 -x ir - -c -o %t/w8.o
; RUN: clang -O0 %t/w8.o %t/harness.c -o %t/run8
; RUN: %t/run8 | FileCheck %s
; RUN: sed 's/br i1 %normal, label %child.entry, label %bypass/br i1 %early, label %bypass, label %child.entry/' %t/shader.ll > %t/reverse.ll
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=4 -S %t/reverse.ll -o %t/r4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/r4.ll | clang -O0 -x ir - -c -o %t/r4.o
; RUN: clang -O0 %t/r4.o %t/harness.c -o %t/rrun4
; RUN: %t/rrun4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=8 -S %t/reverse.ll -o %t/r8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/r8.ll | clang -O0 -x ir - -c -o %t/r8.o
; RUN: clang -O0 %t/r8.o %t/harness.c -o %t/rrun8
; RUN: %t/rrun8 | FileCheck %s
; RUN: sed '/%next.acc =/r %t/memory.inc' %t/shader.ll > %t/memory.ll
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=4 -S %t/memory.ll -o %t/m4.ll
; RUN: clang -O0 -DMEMORY=1 %t/m4.ll %t/harness.c -o %t/mrun4
; RUN: %t/mrun4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=8 -S %t/memory.ll -o %t/m8.ll
; RUN: clang -O0 -DMEMORY=1 %t/m8.ll %t/harness.c -o %t/mrun8
; RUN: %t/mrun8 | FileCheck %s
; RUN: sed 's/br i1 %normal, label %child.entry, label %bypass/br i1 %early, label %bypass, label %child.entry/' %t/memory.ll > %t/memory-reverse.ll
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=4 -S %t/memory-reverse.ll -o %t/mr4.ll
; RUN: clang -O0 -DMEMORY=1 %t/mr4.ll %t/harness.c -o %t/mrrun4
; RUN: %t/mrrun4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=8 -S %t/memory-reverse.ll -o %t/mr8.ll
; RUN: clang -O0 -DMEMORY=1 %t/mr8.ll %t/harness.c -o %t/mrrun8
; RUN: %t/mrrun8 | FileCheck %s
; RUN: sed -e 's/%child.inrange = icmp ult i32 %j, %child.limit/%child.inrange = icmp ult i32 %memory.j, %extra/' -e 's/%child.more = select .*/%child.more = xor i1 %would.continue, false/' %t/memory.ll | sed '/child.entry:/r %t/init.inc' | sed '/%acc = phi i32/r %t/header.inc' | sed '/%next.j =/r %t/step.inc' > %t/memory-header.ll
; RUN: feme-opt --llvm -passes=verify,feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=4 -S %t/memory-header.ll -o %t/mh4.ll
; RUN: clang -O0 -DMEMORY=1 -DMEMORY_HEADER=1 %t/mh4.ll %t/harness.c -o %t/mhrun4
; RUN: %t/mhrun4 | FileCheck %s
; RUN: feme-opt --llvm -passes=verify,feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=8 -S %t/memory-header.ll -o %t/mh8.ll
; RUN: clang -O0 -DMEMORY=1 -DMEMORY_HEADER=1 %t/mh8.ll %t/harness.c -o %t/mhrun8
; RUN: %t/mhrun8 | FileCheck %s
; RUN: sed 's/mul i32 %j, 2/call i32 @opaque()/' %t/shader.ll > %t/opaque.ll
; RUN: not feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize -S %t/opaque.ll -o /dev/null 2>&1 | FileCheck %s --check-prefix=REJECT
; RUN: sed 's/mul i32 %j, 2/call i32 @opaque()/' %t/memory.ll > %t/memory-opaque.ll
; RUN: not feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize -S %t/memory-opaque.ll -o /dev/null 2>&1 | FileCheck %s --check-prefix=REJECT
; RUN: sed '/%next.acc =/r %t/nonvote.inc' %t/shader.ll | sed 's/, %child.body]/, %uniform.merge]/g' > %t/nonvote.ll
; RUN: feme-opt --llvm -passes=verify -S %t/nonvote.ll -o /dev/null
; RUN: not feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize -S %t/nonvote.ll -o /dev/null 2>&1 | FileCheck %s --check-prefix=REJECT

; Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
; See https://llvm.org/LICENSE.txt for license information.
; SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

; Freezing a uniform header's exit reason makes its post-loop dispatch
; divergent. Its checked arm contains a finalized, pure child. Narrow the
; child's retained entry masks rather than rewalking its body. Preserve
; both the child's captured carry and the bypass's distinct result.
; A bypass lane would never finish the child if it were admitted as active.
; The execution guard bounds that regression without a runner timeout.
; The memory variant also checks private loads/stores and resource writes,
; which must remain inactive for bypass lanes after narrowing the child entry.
; Its memory-header variant advances the child index through private memory.
; CHECK: late-pure-child-pass
; REJECT: error: feme-cpu-simdize: function 'main' has a divergent branch

;--- shader.ll
define void @main(ptr %resource_heap, i32 %resource_heap_count,
    ptr %sampler_heap, i32 %sampler_heap_count,
    ptr %root_constants, i32 %root_constant_size,
    ptr %image_heap, i32 %image_heap_count) #0 {
entry:
  %scratch = alloca i32
  %id = call i32 @llvm.dx.thread.id(i32 0)
  %offset32 = mul i32 %id, 4
  %offset = zext i32 %offset32 to i64
  %bound = and i32 %root_constant_size, 7
  %stop.shift = lshr i32 %root_constant_size, 3
  %stop = and i32 %stop.shift, 7
  %extra = lshr i32 %root_constant_size, 6
  %limit.sum = add i32 %id, %stop
  %limit = urem i32 %limit.sum, 5
  %child.limit = add i32 %id, %extra
  %parity = and i32 %id, 1
  %eligible = icmp eq i32 %parity, 0
  br i1 %eligible, label %start, label %skip
skip:
  br label %end
start:
  br label %header
header:
  %i = phi i32 [0, %start], [%first.i, %back]
  %carry = phi i32 [11, %start], [%first.carry, %back]
  %more = icmp ult i32 %i, %bound
  %normal = xor i1 %more, true
  %early = xor i1 %normal, true
  br i1 %more, label %body, label %header.exit
header.exit:
  br label %Flow
body:
  %stamp = add i32 %i, 100
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 0, i64 %offset, i32 %stamp, i1 true)
  %scaled = mul i32 %i, 3
  %gain = add i32 %scaled, %id
  %sum = add i32 %carry, %gain
  %next.i = add i32 %i, 1
  %keep = icmp ult i32 %next.i, %limit
  br i1 %keep, label %body.end, label %check.exit
check.exit:
  br label %Flow1
body.end:
  br label %Flow1
Flow1:
  %stop.now = phi i1 [true, %check.exit], [false, %body.end]
  br label %Flow
Flow:
  %first.i = phi i32 [%i, %header.exit], [%next.i, %Flow1]
  %first.carry = phi i32 [%carry, %header.exit], [%sum, %Flow1]
  %exit = phi i1 [true, %header.exit], [%stop.now, %Flow1]
  br i1 %exit, label %dispatch, label %back
back:
  br label %header
dispatch:
  br i1 %normal, label %child.entry, label %bypass
bypass:
  %bypass.result = sub i32 -1000, %first.carry
  br label %merge
child.entry:
  br label %child.header
child.header:
  %j = phi i32 [%first.i, %child.entry], [%child.next.j, %child.back]
  %acc = phi i32 [%first.carry, %child.entry], [%child.result, %child.back]
  %child.inrange = icmp ult i32 %j, %child.limit
  %would.continue = or i1 %early, %child.inrange
  %child.more = select i1 %eligible, i1 %would.continue, i1 false
  br i1 %child.more, label %child.body, label %child.exit
child.body:
  %twice = mul i32 %j, 2
  %term = add i32 %twice, 1
  %next.acc = add i32 %acc, %term
  %next.j = add i32 %j, 1
  br label %ChildFlow
child.exit:
  br label %ChildFlow
ChildFlow:
  %child.next.j = phi i32 [%j, %child.exit], [%next.j, %child.body]
  %child.result = phi i32 [%acc, %child.exit], [%next.acc, %child.body]
  %child.stop = phi i1 [true, %child.exit], [false, %child.body]
  br i1 %child.stop, label %child.done, label %child.back
child.back:
  br label %child.header
child.done:
  br label %merge
merge:
  %result = phi i32 [%child.result, %child.done], [%bypass.result, %bypass]
  %reason = select i1 %normal, i32 1, i32 2
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 1, i64 %offset, i32 %first.carry, i1 true)
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 2, i64 %offset, i32 %result, i1 true)
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 3, i64 %offset, i32 %reason, i1 true)
  br label %end
end:
  ret void
}
declare i32 @llvm.dx.thread.id(i32)
declare i32 @opaque()
declare void @feme.cpu.resource.store.raw.i32(ptr, i32, i32, i64, i32, i1)
attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="7,1,1" }
!llvm.module.flags = !{!0}
!0 = !{i32 1, !"feme.cpu.cooperative_execution", i32 1}

;--- memory.inc
  store i32 %next.acc, ptr %scratch
  %reloaded = load i32, ptr %scratch
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 4, i64 %offset, i32 %reloaded, i1 true)

;--- nonvote.inc
  %uniform.gate = icmp ne i32 %root_constant_size, 0
  br i1 %uniform.gate, label %uniform.store, label %uniform.merge
uniform.store:
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 4, i64 %offset, i32 %next.acc, i1 true)
  br label %uniform.merge
uniform.merge:

;--- init.inc
  store i32 %first.i, ptr %scratch

;--- header.inc
  %memory.j = load i32, ptr %scratch

;--- step.inc
  store i32 %next.j, ptr %scratch

;--- harness.c
#ifndef MEMORY
#define MEMORY 0
#endif
#ifndef MEMORY_HEADER
#define MEMORY_HEADER 0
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
typedef struct {
  i32 (*validate)(void *);
  void (*record)(void *, i32);
  void *context;
  i32 (*validate_descriptor)(void *, u32, u32);
} Guard;
extern void feme_cpu_entry_main(Args *);
static i32 Output[5][9];
static u32 Polls;
static i32 validate(void *context) {
  if (context != Output || ++Polls > 200)
    abort();
  return 0;
}
static void record(void *context, i32 result) { abort(); }
#define STRINGIFY_IMPL(x) #x
#define STRINGIFY(x) STRINGIFY_IMPL(x)
void store(void *, u32, u32, u64, i32, _Bool) __asm__(
    STRINGIFY(__USER_LABEL_PREFIX__) "feme.cpu.resource.store.raw.i32");
void store(void *heap, u32 count, u32 index, u64 offset, i32 value,
           _Bool mask) {
  if (!mask)
    return;
  if (heap != Output || count != 5 || index >= 5 || offset % 4 || offset >= 28)
    abort();
  Output[index][1 + offset / 4] = value;
}
int main(void) {
  Guard guard = {validate, record, Output, 0};
  Args args = {0};
  args.resources.heap = Output;
  args.resources.heap_count = 5;
  args.guard = &guard;
  args.group_count[0] = args.group_count[1] = args.group_count[2] = 1;
  for (i32 bound = 0; bound != 6; ++bound)
    for (i32 stop = 0; stop != 5; ++stop)
      for (i32 extra = 0; extra != 4; ++extra) {
        Polls = 0;
        args.resources.constant_size = bound | (stop << 3) | (extra << 6);
        for (u32 row = 0; row != 5; ++row)
          for (u32 lane = 0; lane != 9; ++lane)
            Output[row][lane] = -99;
        feme_cpu_entry_main(&args);
        for (u32 lane = 0; lane != 9; ++lane) {
          i32 stamp = -99, carry = -99, result = -99, reason = -99;
          i32 child_store = -99;
          if (lane && lane < 8 && (lane - 1) % 2 == 0) {
            i32 id = lane - 1;
            i32 limit = (id + stop) % 5, i = 0;
            carry = 11;
            reason = 1;
            while (i < bound) {
              stamp = 100 + i;
              carry += 3 * i + id;
              ++i;
              if (i >= limit) {
                reason = 2;
                break;
              }
            }
            result = -1000 - carry;
            if (reason == 1) {
              result = carry;
              i32 child_limit = MEMORY_HEADER ? extra : id + extra;
              for (i32 j = i; j < child_limit; ++j) {
                result += 2 * j + 1;
                if (MEMORY)
                  child_store = result;
              }
            }
          }
          if (Output[0][lane] != stamp || Output[1][lane] != carry ||
              Output[2][lane] != result || Output[3][lane] != reason ||
              Output[4][lane] != child_store) {
            printf("bound=%d stop=%d extra=%d lane=%u: "
                   "%d,%d,%d,%d,%d != %d,%d,%d,%d,%d\n",
                   bound, stop, extra, lane, Output[0][lane], Output[1][lane],
                   Output[2][lane], Output[3][lane], Output[4][lane], stamp,
                   carry, result, reason, child_store);
            return 1;
          }
        }
      }
  puts("late-pure-child-pass");
  return 0;
}
