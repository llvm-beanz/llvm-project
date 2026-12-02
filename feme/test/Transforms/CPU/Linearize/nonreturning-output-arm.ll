; RUN: split-file %s %t
; RUN: sed 's/WIDTH/4/g' %t/output-shim.ll | clang -O0 -x ir - -c -o %t/shim4.o
; RUN: sed 's/WIDTH/8/g' %t/output-shim.ll | clang -O0 -x ir - -c -o %t/shim8.o
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=4 -S %t/shader.ll -o %t/w4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/w4.ll | clang -O0 -x ir - -c -o %t/w4.o
; RUN: clang -O0 -DWAVE_SIZE=4 %t/w4.o %t/shim4.o %t/harness.c -o %t/run4
; RUN: %t/run4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=8 -S %t/shader.ll -o %t/w8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/w8.ll | clang -O0 -x ir - -c -o %t/w8.o
; RUN: clang -O0 -DWAVE_SIZE=8 %t/w8.o %t/shim8.o %t/harness.c -o %t/run8
; RUN: %t/run8 | FileCheck %s
; RUN: sed 's/br i1 %enter.loop, label %infinite, label %normal/br i1 %enter.loop, label %normal, label %infinite/' %t/shader.ll > %t/inverted.ll
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=4 -S %t/inverted.ll -o %t/i4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/i4.ll | clang -O0 -x ir - -c -o %t/i4.o
; RUN: clang -O0 -DWAVE_SIZE=4 -DINVERTED=1 %t/i4.o %t/shim4.o %t/harness.c -o %t/irun4
; RUN: %t/irun4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=8 -S %t/inverted.ll -o %t/i8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/i8.ll | clang -O0 -x ir - -c -o %t/i8.o
; RUN: clang -O0 -DWAVE_SIZE=8 -DINVERTED=1 %t/i8.o %t/shim8.o %t/harness.c -o %t/irun8
; RUN: %t/irun8 | FileCheck %s
; RUN: sed '/^  call void @feme.stage.output.store.i32(/{N;d;}' %t/shader.ll > %t/pure.ll
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=4 -S %t/pure.ll -o %t/p4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/p4.ll | clang -O0 -x ir - -c -o %t/p4.o
; RUN: clang -O0 -DWAVE_SIZE=4 -DPURE=1 %t/p4.o %t/shim4.o %t/harness.c -o %t/prun4
; RUN: %t/prun4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=8 -S %t/pure.ll -o %t/p8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/p8.ll | clang -O0 -x ir - -c -o %t/p8.o
; RUN: clang -O0 -DWAVE_SIZE=8 -DPURE=1 %t/p8.o %t/shim8.o %t/harness.c -o %t/prun8
; RUN: %t/prun8 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=4 -S %t/nested.ll -o %t/n4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/n4.ll | clang -O0 -x ir - -c -o %t/n4.o
; RUN: clang -O0 -DWAVE_SIZE=4 -DNESTED=1 %t/n4.o %t/shim4.o %t/harness.c -o %t/nrun4
; RUN: %t/nrun4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=8 -S %t/nested.ll -o %t/n8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/n8.ll | clang -O0 -x ir - -c -o %t/n8.o
; RUN: clang -O0 -DWAVE_SIZE=8 -DNESTED=1 %t/n8.o %t/shim8.o %t/harness.c -o %t/nrun8
; RUN: %t/nrun8 | FileCheck %s
; RUN: sed 's/br i1 %enter.loop, label %infinite, label %finite.entry/br i1 %enter.loop, label %finite.entry, label %infinite/' %t/nested.ll > %t/nested-inverted.ll
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=4 -S %t/nested-inverted.ll -o %t/ni4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/ni4.ll | clang -O0 -x ir - -c -o %t/ni4.o
; RUN: clang -O0 -DWAVE_SIZE=4 -DNESTED=1 -DINVERTED=1 %t/ni4.o %t/shim4.o %t/harness.c -o %t/nirun4
; RUN: %t/nirun4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=8 -S %t/nested-inverted.ll -o %t/ni8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/ni8.ll | clang -O0 -x ir - -c -o %t/ni8.o
; RUN: clang -O0 -DWAVE_SIZE=8 -DNESTED=1 -DINVERTED=1 %t/ni8.o %t/shim8.o %t/harness.c -o %t/nirun8
; RUN: %t/nirun8 | FileCheck %s
; RUN: sed -e '/^declare i32 @llvm.dx.thread.id(i32)/p' -e 's/^declare i32 @llvm.dx.thread.id(i32)/declare void @feme.stage.discard(i1)/' -e 's/^left.loop:/left.loop: call void @feme.stage.discard(i1 true)/' %t/shader.ll > %t/discard.ll
; RUN: not feme-opt --llvm -passes=feme-cpu-linearize -S %t/discard.ll -o /dev/null 2>&1 | FileCheck %s --check-prefix=REJECT
; RUN: sed 's/br label %right.loop/br label %left.loop/' %t/shader.ll > %t/shared.ll
; RUN: not feme-opt --llvm -passes=feme-cpu-linearize -S %t/shared.ll -o /dev/null 2>&1 | FileCheck %s --check-prefix=REJECT

; Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
; See https://llvm.org/LICENSE.txt for license information.
; SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

; A non-returning output tree cannot be serialized before the returning arm
; unconditionally. Enter it only if a live lane takes it, preserve its loops
; and narrow its output predicates. Cancellation is the existing wrapper
; contract, not an exit added by linearization.
; Reduced from graphicsfuzz.function-with-uniform-return.
; CHECK: nonreturning-output-pass
; REJECT: divergent branch in 'entry' has no reconvergence point

;--- shader.ll
define void @main(ptr %resource_heap, i32 %resource_heap_count,
    ptr %sampler_heap, i32 %sampler_heap_count,
    ptr %root_constants, i32 %root_constant_size,
    ptr %image_heap, i32 %image_heap_count) #0 {
entry:
  %id = call i32 @llvm.dx.thread.id(i32 0)
  %offset32 = mul i32 %id, 4
  %offset = zext i32 %offset32 to i64
  %prefix = add i32 %id, 10
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count, i32 0,
      i64 %offset, i32 %prefix, i1 true)
  %enter.loop = icmp uge i32 %id, %root_constant_size
  br i1 %enter.loop, label %infinite, label %normal
infinite:
  %parity = and i32 %id, 1
  %left = icmp eq i32 %parity, %sampler_heap_count
  br i1 %left, label %left.entry, label %right.entry
left.entry:
  br label %left.loop
left.loop:
  %left.value = add i32 %id, 100
  call void @feme.stage.output.store.i32(
      i32 1, i32 0, i32 0, i32 %left.value, i32 0)
  br label %left.loop
right.entry:
  br label %right.loop
right.loop:
  %right.value = add i32 %id, 200
  call void @feme.stage.output.store.i32(
      i32 2, i32 0, i32 0, i32 %right.value, i32 0)
  br label %right.loop
normal:
  %result = add i32 %id, 20
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count, i32 0,
      i64 %offset, i32 %result, i1 true)
  ret void
}
declare i32 @llvm.dx.thread.id(i32)
declare void @feme.stage.output.store.i32(i32, i32, i32, i32, i32)
declare void @feme.cpu.resource.store.raw.i32(ptr, i32, i32, i64, i32, i1)
attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="7,1,1" }
!llvm.module.flags = !{!0}
!0 = !{i32 1, !"feme.cpu.cooperative_execution", i32 1}

;--- nested.ll
define void @main(ptr %resource_heap, i32 %resource_heap_count,
    ptr %sampler_heap, i32 %sampler_heap_count,
    ptr %root_constants, i32 %root_constant_size,
    ptr %image_heap, i32 %image_heap_count) #0 {
entry:
  %id = call i32 @llvm.dx.thread.id(i32 0)
  %offset32 = mul i32 %id, 4
  %offset = zext i32 %offset32 to i64
  %prefix = add i32 %id, 10
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count, i32 0,
      i64 %offset, i32 %prefix, i1 true)
  %eligible = icmp ne i32 %id, %sampler_heap_count
  %condition = icmp uge i32 %id, %root_constant_size
  %enter.loop = select i1 %eligible, i1 %condition, i1 poison
  %bypass.result = add i32 %id, 20
  br i1 %eligible, label %nested, label %normal
nested:
  br i1 %enter.loop, label %infinite, label %finite.entry
infinite:
  %parity = and i32 %id, 1
  %left = icmp eq i32 %parity, %sampler_heap_count
  br i1 %left, label %left.loop, label %right.loop
left.loop:
  %left.value = add i32 %id, 100
  call void @feme.stage.output.store.i32(
      i32 1, i32 0, i32 0, i32 %left.value, i32 0)
  br label %left.loop
right.loop:
  %right.value = add i32 %id, 200
  call void @feme.stage.output.store.i32(
      i32 2, i32 0, i32 0, i32 %right.value, i32 0)
  br label %right.loop
finite.entry:
  br label %finite.loop
finite.loop:
  %iteration = phi i32 [0, %finite.entry], [%next, %finite.loop]
  %sum = phi i32 [%id, %finite.entry], [%next.sum, %finite.loop]
  %next = add i32 %iteration, 1
  %next.sum = add i32 %sum, 5
  %again = icmp ult i32 %next, 2
  br i1 %again, label %finite.loop, label %finite.exit
finite.exit:
  %nested.result = add i32 %next.sum, 20
  br label %normal
normal:
  %result = phi i32 [%bypass.result, %entry], [%nested.result, %finite.exit]
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count, i32 0,
      i64 %offset, i32 %result, i1 true)
  ret void
}
declare i32 @llvm.dx.thread.id(i32)
declare void @feme.stage.output.store.i32(i32, i32, i32, i32, i32)
declare void @feme.cpu.resource.store.raw.i32(ptr, i32, i32, i64, i32, i1)
attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="7,1,1" }
!llvm.module.flags = !{!0}
!0 = !{i32 1, !"feme.cpu.cooperative_execution", i32 1}

;--- output-shim.ll
; Keep LLVM's vector-i1 ABI out of the C callback's native ABI.
define void @feme.cpu.masked.stage.output.store.vWIDTHi32(
    i32 %element, <WIDTH x i32> %row, <WIDTH x i32> %component,
    <WIDTH x i32> %value, <WIDTH x i32> %vertex, <WIDTH x i1> %mask) {
entry:
  %bits = bitcast <WIDTH x i1> %mask to iWIDTH
  %wide.bits = zext iWIDTH %bits to i32
  call void @test_output_begin(i32 %element, i32 %wide.bits)
  br label %loop
loop:
  %lane = phi i32 [0, %entry], [%next, %increment]
  %active = extractelement <WIDTH x i1> %mask, i32 %lane
  br i1 %active, label %write, label %increment
write:
  %r = extractelement <WIDTH x i32> %row, i32 %lane
  %c = extractelement <WIDTH x i32> %component, i32 %lane
  %v = extractelement <WIDTH x i32> %value, i32 %lane
  %vert = extractelement <WIDTH x i32> %vertex, i32 %lane
  call void @test_output_scalar(i32 %element, i32 %r, i32 %c, i32 %v, i32 %vert)
  br label %increment
increment:
  %next = add i32 %lane, 1
  %more = icmp ult i32 %next, WIDTH
  br i1 %more, label %loop, label %done
done:
  ret void
}
declare void @test_output_begin(i32, i32)
declare void @test_output_scalar(i32, i32, i32, i32, i32)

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
typedef struct {
  i32 (*validate)(void *);
  void (*record)(void *, i32);
  void *context;
  i32 (*validate_descriptor)(void *, u32, u32);
} Guard;
extern void feme_cpu_entry_main(Args *);
static i32 Output[2][9];
static u32 InfiniteCalls, Polls, Recorded;
#ifdef PURE
#define OBSERVED_NONRETURN (Polls >= 20)
#else
#define OBSERVED_NONRETURN InfiniteCalls
#endif
#define STRINGIFY_IMPL(x) #x
#define STRINGIFY(x) STRINGIFY_IMPL(x)
void store(void *, u32, u32, u64, i32, _Bool) __asm__(
    STRINGIFY(__USER_LABEL_PREFIX__) "feme.cpu.resource.store.raw.i32");
void store(void *heap, u32 count, u32 index, u64 offset, i32 value,
           _Bool mask) {
  if (!mask)
    return;
  if (heap != Output || count != 1 || index || offset % 4 || offset >= 28)
    abort();
  Output[0][1 + offset / 4] = value;
}
void test_output_begin(u32 element, u32 bits) {
  if ((element != 1 && element != 2) || !bits || InfiniteCalls++)
    abort();
}
void test_output_scalar(u32 element, u32 row, u32 component, i32 value,
                        u32 vertex) {
  i32 id = value - (element == 1 ? 100 : 200);
  if (row || component || vertex || id < 0 || id >= 7)
    abort();
  Output[1][1 + id] = value;
}
static i32 validate(void *context) {
  if (context != Output || ++Polls > 100)
    abort();
  return OBSERVED_NONRETURN ? 73 : 0;
}
static void record(void *context, i32 result) {
  if (context != Output || result != 73)
    abort();
  ++Recorded;
}
static _Bool takes_loop(u32 id, u32 cutoff, u32 parity) {
#ifdef NESTED
  if (id == parity)
    return 0;
#endif
#ifdef INVERTED
  return id < cutoff;
#else
  return id >= cutoff;
#endif
}
int main(void) {
  Guard guard = {validate, record, Output, 0};
  Args args = {0};
  args.resources.heap = Output;
  args.resources.heap_count = 1;
  args.guard = &guard;
  args.group_count[0] = args.group_count[1] = args.group_count[2] = 1;
  for (u32 cutoff = 0; cutoff != 9; ++cutoff)
    for (u32 parity = 0; parity != 3; ++parity) {
      args.resources.constant_size = cutoff;
      args.resources.sampler_count = parity;
      InfiniteCalls = Polls = Recorded = 0;
      for (u32 row = 0; row != 2; ++row)
        for (u32 lane = 0; lane != 9; ++lane)
          Output[row][lane] = -99;
      u32 stopped_wave = 8, element = 2;
      for (u32 id = 0; id != 7; ++id)
        if (takes_loop(id, cutoff, parity)) {
          stopped_wave = id / WAVE_SIZE;
          break;
        }
      if (stopped_wave != 8)
        for (u32 id = 0; id != 7; ++id)
          if (id / WAVE_SIZE == stopped_wave &&
              takes_loop(id, cutoff, parity) && id % 2 == parity)
            element = 1;
      feme_cpu_entry_main(&args);
      if (!!OBSERVED_NONRETURN != (stopped_wave != 8) ||
          (Recorded != 0) != (stopped_wave != 8))
        abort();
      for (u32 slot = 0; slot != 9; ++slot) {
        i32 normal = -99, infinite = -99;
        if (slot && slot < 8) {
          u32 id = slot - 1, wave = id / WAVE_SIZE;
          if (wave < stopped_wave) {
#ifdef NESTED
            normal = (id == parity ? 20 : 30) + id;
#else
            normal = 20 + id;
#endif
          } else if (wave == stopped_wave) {
            normal = 10 + id;
#ifndef PURE
            if (takes_loop(id, cutoff, parity) &&
                (element == 1 ? id % 2 == parity : id % 2 != parity))
              infinite = (element == 1 ? 100 : 200) + id;
#endif
          }
        }
        if (Output[0][slot] != normal || Output[1][slot] != infinite) {
          printf("cutoff=%u parity=%u slot=%u: %d,%d != %d,%d\n", cutoff,
                 parity, slot, Output[0][slot], Output[1][slot], normal,
                 infinite);
          return 1;
        }
      }
    }
  puts("nonreturning-output-pass");
  return 0;
}
