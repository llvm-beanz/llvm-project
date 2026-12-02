; RUN: split-file %s %t
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=4 -S %t/shader.ll -o %t/w4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/w4.ll | clang -O0 -x ir - -c -o %t/w4.o
; RUN: clang -O0 %t/w4.o %t/harness.c -o %t/run4
; RUN: %t/run4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=8 -S %t/shader.ll -o %t/w8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/w8.ll | clang -O0 -x ir - -c -o %t/w8.o
; RUN: clang -O0 %t/w8.o %t/harness.c -o %t/run8
; RUN: %t/run8 | FileCheck %s
; RUN: sed 's/br i1 %nonzero, label %child.entry, label %bypass/br i1 %zero, label %bypass, label %child.entry/' %t/shader.ll > %t/reverse.ll
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=4 -S %t/reverse.ll -o %t/r4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/r4.ll | clang -O0 -x ir - -c -o %t/r4.o
; RUN: clang -O0 %t/r4.o %t/harness.c -o %t/rrun4
; RUN: %t/rrun4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=8 -S %t/reverse.ll -o %t/r8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/r8.ll | clang -O0 -x ir - -c -o %t/r8.o
; RUN: clang -O0 %t/r8.o %t/harness.c -o %t/rrun8
; RUN: %t/rrun8 | FileCheck %s
; RUN: sed 's/add i32 %acc, %mixed/call i32 @opaque()/' %t/shader.ll > %t/opaque.ll
; RUN: not feme-opt --llvm -passes=feme-cpu-linearize -S %t/opaque.ll -o /dev/null 2>&1 | FileCheck %s --check-prefix=REJECT
; RUN: sed 's/load i32,/load volatile i32,/' %t/shader.ll > %t/volatile.ll
; RUN: not feme-opt --llvm -passes=feme-cpu-linearize -S %t/volatile.ll -o /dev/null 2>&1 | FileCheck %s --check-prefix=REJECT
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=4 -S %t/pure.ll -o %t/p4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/p4.ll | clang -O0 -x ir - -c -o %t/p4.o
; RUN: clang -O0 -DPURE_CHILD %t/p4.o %t/harness.c -o %t/prun4
; RUN: %t/prun4 | FileCheck %s --check-prefix=PURE
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=8 -S %t/pure.ll -o %t/p8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/p8.ll | clang -O0 -x ir - -c -o %t/p8.o
; RUN: clang -O0 -DPURE_CHILD %t/p8.o %t/harness.c -o %t/prun8
; RUN: %t/prun8 | FileCheck %s --check-prefix=PURE
; RUN: sed 's/br i1 %nonzero, label %child.entry, label %bypass/br i1 %zero, label %bypass, label %child.entry/' %t/pure.ll > %t/pure-reverse.ll
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=4 -S %t/pure-reverse.ll -o %t/pr4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/pr4.ll | clang -O0 -x ir - -c -o %t/pr4.o
; RUN: clang -O0 -DPURE_CHILD %t/pr4.o %t/harness.c -o %t/prrun4
; RUN: %t/prrun4 | FileCheck %s --check-prefix=PURE
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=8 -S %t/pure-reverse.ll -o %t/pr8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/pr8.ll | clang -O0 -x ir - -c -o %t/pr8.o
; RUN: clang -O0 -DPURE_CHILD %t/pr8.o %t/harness.c -o %t/prrun8
; RUN: %t/prrun8 | FileCheck %s --check-prefix=PURE

; Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
; See https://llvm.org/LICENSE.txt for license information.
; SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

; A parent's exit mask makes a uniform resource gate divergent. Skip the
; finalized child's interior, but narrow its retained entry masks. Check
; private memory, resource accesses, carried values and distinct bypasses.
; Bypass lanes would loop forever if admitted to the child; the cooperative
; guard bounds this failure independently of the test runner.
; CHECK: masked-child-gate-pass
; REJECT: loop has a divergent or mask-dependent branch in 'gate'
; A pure child's uniform exit has no resource dependency: retain its masks
; because its controlling parent gate does. A zero step is valid only when
; every gate bypasses the child, and detects missing entry-mask narrowing.
; PURE: pure-child-gate-pass

;--- shader.ll
define void @main(ptr %resource_heap, i32 %resource_heap_count,
    ptr %sampler_heap, i32 %sampler_heap_count,
    ptr %root_constants, i32 %root_constant_size,
    ptr %image_heap, i32 %image_heap_count) #0 {
entry:
  %scratch = alloca i32, align 4
  store i32 -31, ptr %scratch, align 4
  %id = call i32 @llvm.dx.thread.id(i32 0)
  %offset32 = mul i32 %id, 4
  %offset = zext i32 %offset32 to i64
  %bound = and i32 %root_constant_size, 7
  %stop.shift = lshr i32 %root_constant_size, 3
  %stop = and i32 %stop.shift, 7
  %extra = lshr i32 %root_constant_size, 6
  %limit.sum = add i32 %id, %stop
  %limit = urem i32 %limit.sum, 5
  %child.sum = add i32 %id, %extra
  %child.limit = urem i32 %child.sum, 3
  %parity = and i32 %id, 1
  %eligible = icmp eq i32 %parity, 0
  br i1 %eligible, label %start, label %end
start:
  br label %header
header:
  %i = phi i32 [0, %start], [%next.i, %back]
  %carry = phi i32 [7, %start], [%next.carry, %back]
  %more = icmp ult i32 %i, %bound
  br i1 %more, label %check, label %exit
check:
  %keep = icmp ult i32 %i, %limit
  br i1 %keep, label %gate, label %exit
gate:
  %gate.offset32 = mul i32 %i, 4
  %gate.offset = zext i32 %gate.offset32 to i64
  %choice = call i32 @feme.cpu.resource.load.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 4, i64 %gate.offset, i1 true)
  %nonzero = icmp ne i32 %choice, 0
  %zero = xor i1 %nonzero, true
  br i1 %nonzero, label %child.entry, label %bypass
child.entry:
  %seed = add i32 %carry, %i
  store i32 %seed, ptr %scratch, align 4
  br label %child.header
child.header:
  %j = phi i32 [0, %child.entry], [%next.j, %child.back]
  %acc = phi i32 [%carry, %child.entry], [%next.acc, %child.back]
  %inrange = icmp ult i32 %j, %child.limit
  %would.continue = or i1 %zero, %inrange
  %child.more = select i1 %eligible, i1 %would.continue, i1 false
  br i1 %child.more, label %child.body, label %child.done
child.body:
  %old = load i32, ptr %scratch, align 4
  %delta = call i32 @feme.cpu.resource.load.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 5, i64 0, i1 true)
  %mixed = add i32 %old, %delta
  store i32 %mixed, ptr %scratch, align 4
  %next.acc = add i32 %acc, %mixed
  %round.stamp = mul i32 %i, 100
  %stamp = add i32 %round.stamp, %j
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 0, i64 %offset, i32 %stamp, i1 true)
  %next.j = add i32 %j, 1
  br label %child.back
child.back:
  br label %child.header
child.done:
  br label %merge
bypass:
  %neg.carry = sub i32 -100, %carry
  %bypass.result = sub i32 %neg.carry, %i
  br label %merge
merge:
  %result = phi i32 [%acc, %child.done], [%bypass.result, %bypass]
  %scaled = mul i32 %carry, 3
  %sum = add i32 %scaled, %result
  %next.carry = add i32 %sum, %i
  %next.i = add i32 %i, 1
  br label %back
back:
  br label %header
exit:
  %last = load i32, ptr %scratch, align 4
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 1, i64 %offset, i32 %carry, i1 true)
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 2, i64 %offset, i32 %last, i1 true)
  br label %end
end:
  ret void
}
declare i32 @llvm.dx.thread.id(i32)
declare i32 @opaque()
declare i32 @feme.cpu.resource.load.raw.i32(ptr, i32, i32, i64, i1)
declare void @feme.cpu.resource.store.raw.i32(ptr, i32, i32, i64, i32, i1)
attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="7,1,1" }
!llvm.module.flags = !{!0}
!0 = !{i32 1, !"feme.cpu.cooperative_execution", i32 1}

;--- pure.ll
define void @main(ptr %resource_heap, i32 %resource_heap_count,
    ptr %sampler_heap, i32 %sampler_heap_count,
    ptr %root_constants, i32 %root_constant_size,
    ptr %image_heap, i32 %image_heap_count) #0 {
entry:
  %scratch = alloca i32, align 4
  store i32 -31, ptr %scratch, align 4
  %id = call i32 @llvm.dx.thread.id(i32 0)
  %offset32 = mul i32 %id, 4
  %offset = zext i32 %offset32 to i64
  %bound = and i32 %root_constant_size, 7
  %stop.shift = lshr i32 %root_constant_size, 3
  %stop = and i32 %stop.shift, 7
  %extra = lshr i32 %root_constant_size, 6
  %limit.sum = add i32 %id, %stop
  %limit = urem i32 %limit.sum, 5
  %parity = and i32 %id, 1
  %eligible = icmp eq i32 %parity, 0
  br i1 %eligible, label %start, label %end
start:
  br label %header
header:
  %i = phi i32 [0, %start], [%next.i, %back]
  %carry = phi i32 [7, %start], [%next.carry, %back]
  %more = icmp ult i32 %i, %bound
  br i1 %more, label %check, label %exit
check:
  %keep = icmp ult i32 %i, %limit
  br i1 %keep, label %gate, label %exit
gate:
  %gate.offset32 = mul i32 %i, 4
  %gate.offset = zext i32 %gate.offset32 to i64
  %choice = call i32 @feme.cpu.resource.load.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 4, i64 %gate.offset, i1 true)
  %nonzero = icmp ne i32 %choice, 0
  %zero = xor i1 %nonzero, true
  br i1 %nonzero, label %child.entry, label %bypass
child.entry:
  %seed = add i32 %carry, %i
  store i32 %seed, ptr %scratch, align 4
  br label %child.header
child.header:
  %j = phi i32 [0, %child.entry], [%next.j, %child.back]
  %acc = phi i32 [%carry, %child.entry], [%next.acc, %child.back]
  %child.more = icmp ult i32 %j, %stop
  br i1 %child.more, label %child.body, label %child.done
child.body:
  %twice = mul i32 %acc, 2
  %next.acc = add i32 %twice, 3
  %next.j = add i32 %j, %extra
  br label %child.back
child.back:
  br label %child.header
child.done:
  %round.stamp = mul i32 %i, 100
  %stamp = add i32 %round.stamp, %extra
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 0, i64 %offset, i32 %stamp, i1 true)
  br label %merge
bypass:
  %neg.carry = sub i32 -100, %carry
  %bypass.result = sub i32 %neg.carry, %i
  br label %merge
merge:
  %result = phi i32 [%acc, %child.done], [%bypass.result, %bypass]
  %scaled = mul i32 %carry, 3
  %sum = add i32 %scaled, %result
  %next.carry = add i32 %sum, %i
  %next.i = add i32 %i, 1
  br label %back
back:
  br label %header
exit:
  %last = load i32, ptr %scratch, align 4
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 1, i64 %offset, i32 %carry, i1 true)
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 2, i64 %offset, i32 %last, i1 true)
  br label %end
end:
  ret void
}
declare i32 @llvm.dx.thread.id(i32)
declare i32 @feme.cpu.resource.load.raw.i32(ptr, i32, i32, i64, i1)
declare void @feme.cpu.resource.store.raw.i32(ptr, i32, i32, i64, i32, i1)
attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="7,1,1" }
!llvm.module.flags = !{!0}
!0 = !{i32 1, !"feme.cpu.cooperative_execution", i32 1}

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
typedef struct {
  i32 (*validate)(void *);
  void (*record)(void *, i32);
  void *context;
  i32 (*validate_descriptor)(void *, u32, u32);
} Guard;
extern void feme_cpu_entry_main(Args *);
static i32 Output[4][9];
static u32 Polls, Gates;
static i32 validate(void *context) {
  if (context != Output)
    abort();
  if (++Polls > 500) {
    puts("child-entry-mask-missing");
    exit(73);
  }
  return 0;
}
static void record(void *context, i32 result) { abort(); }
#define STRINGIFY_IMPL(x) #x
#define STRINGIFY(x) STRINGIFY_IMPL(x)
i32 load(void *, u32, u32, u64, _Bool) __asm__(
    STRINGIFY(__USER_LABEL_PREFIX__) "feme.cpu.resource.load.raw.i32");
i32 load(void *heap, u32 count, u32 index, u64 offset, _Bool mask) {
  if (!mask)
    return 0;
  if (heap != Output || count != 6 || (index != 4 && index != 5) ||
      offset % 4 || offset >= 20 || (index == 5 && offset))
    abort();
  return index == 4 ? (Gates >> (offset / 4)) & 1 : 3;
}
void store(void *, u32, u32, u64, i32, _Bool) __asm__(
    STRINGIFY(__USER_LABEL_PREFIX__) "feme.cpu.resource.store.raw.i32");
void store(void *heap, u32 count, u32 index, u64 offset, i32 value,
           _Bool mask) {
  if (!mask)
    return;
  if (heap != Output || count != 6 || index >= 3 || offset % 4 || offset >= 28)
    abort();
  u32 slot = 1 + offset / 4;
  Output[index][slot] = value;
  if (!index)
    Output[3][slot] = Output[3][slot] == -99 ? 1 : Output[3][slot] + 1;
}
int main(void) {
  Guard guard = {validate, record, Output, 0};
  Args args = {0};
  args.resources.heap = Output;
  args.resources.heap_count = 6;
  args.guard = &guard;
  args.group_count[0] = args.group_count[1] = args.group_count[2] = 1;
  for (i32 bound = 0; bound != 5; ++bound)
    for (i32 stop = 0; stop != 4; ++stop)
      for (Gates = 0; Gates != 16; ++Gates)
        for (i32 extra = 0; extra != 3; ++extra) {
#ifdef PURE_CHILD
          if (!extra && Gates)
            continue;
#endif
          Polls = 0;
          args.resources.constant_size = bound | (stop << 3) | (extra << 6);
          for (u32 row = 0; row != 4; ++row)
            for (u32 lane = 0; lane != 9; ++lane)
              Output[row][lane] = -99;
          feme_cpu_entry_main(&args);
          for (u32 lane = 0; lane != 9; ++lane) {
            i32 stamp = -99, carry = -99, scratch = -99, calls = -99;
            if (lane && lane < 8 && (lane - 1) % 2 == 0) {
              i32 id = lane - 1, limit = (id + stop) % 5;
              carry = 7;
              scratch = -31;
              for (i32 i = 0; i < bound && i < limit; ++i) {
                i32 result = -100 - carry - i;
                if ((Gates >> i) & 1) {
                  result = carry;
                  scratch = carry + i;
#ifdef PURE_CHILD
                  for (i32 j = 0; j < stop; j += extra)
                    result = 2 * result + 3;
                  stamp = 100 * i + extra;
                  calls = calls == -99 ? 1 : calls + 1;
#else
                  for (i32 j = 0; j < (id + extra) % 3; ++j) {
                    scratch += 3;
                    result += scratch;
                    stamp = 100 * i + j;
                    calls = calls == -99 ? 1 : calls + 1;
                  }
#endif
                }
                carry = 3 * carry + result + i;
              }
            }
            if (Output[0][lane] != stamp || Output[1][lane] != carry ||
                Output[2][lane] != scratch || Output[3][lane] != calls) {
              printf("bound=%d stop=%d gates=%u extra=%d lane=%u: "
                     "%d,%d,%d,%d != %d,%d,%d,%d\n",
                     bound, stop, Gates, extra, lane, Output[0][lane],
                     Output[1][lane], Output[2][lane], Output[3][lane], stamp,
                     carry, scratch, calls);
              return 1;
            }
          }
        }
#ifdef PURE_CHILD
  puts("pure-child-gate-pass");
#else
  puts("masked-child-gate-pass");
#endif
  return 0;
}
