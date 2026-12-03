; RUN: split-file %s %t
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,verify -S %t/shader.ll -o /dev/null
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=4 -S %t/shader.ll -o %t/w4.ll
; RUN: sed 's/WIDTH/4/g' %t/shim.ll > %t/shim4.ll
; RUN: clang -O0 -DWIDTH=4 %t/w4.ll %t/shim4.ll %t/harness.c -o %t/run4
; RUN: %t/run4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=8 -S %t/shader.ll -o %t/w8.ll
; RUN: sed 's/WIDTH/8/g' %t/shim.ll > %t/shim8.ll
; RUN: clang -O0 -DWIDTH=8 %t/w8.ll %t/shim8.ll %t/harness.c -o %t/run8
; RUN: %t/run8 | FileCheck %s
; RUN: sed -e 's/fcmp oge/fcmp olt/' -e 's/label %common, label %relay/label %relay, label %common/' %t/shader.ll > %t/inverted.ll
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=4 -S %t/inverted.ll -o %t/i4.ll
; RUN: clang -O0 -DWIDTH=4 %t/i4.ll %t/shim4.ll %t/harness.c -o %t/irun4
; RUN: %t/irun4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=8 -S %t/inverted.ll -o %t/i8.ll
; RUN: clang -O0 -DWIDTH=8 %t/i8.ll %t/shim8.ll %t/harness.c -o %t/irun8
; RUN: %t/irun8 | FileCheck %s
; RUN: sed -e 's/label %common, label %relay/label %%prefix, label %relay/' -e 's/\[%kill, %decide\]/[%kill, %%prefix]/' -e 's/, %relay\]/, %relay.extra]/g' -e '/^relay:/{n;s/%merge/%relay.extra/;}' -e '/br i1 %%take/r %t/prefix.inc' %t/shader.ll > %t/prefix.ll
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=4 -S %t/prefix.ll -o %t/p4.ll
; RUN: clang -O0 -DWIDTH=4 -DPREFIX=1 %t/p4.ll %t/shim4.ll %t/harness.c -o %t/prun4
; RUN: %t/prun4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=8 -S %t/prefix.ll -o %t/p8.ll
; RUN: clang -O0 -DWIDTH=8 -DPREFIX=1 %t/p8.ll %t/shim8.ll %t/harness.c -o %t/prun8
; RUN: %t/prun8 | FileCheck %s
; RUN: sed -e 's/fcmp oge/fcmp olt/' -e 's/label %%prefix, label %relay/label %relay, label %%prefix/' %t/prefix.ll > %t/prefix-inverted.ll
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=4 -S %t/prefix-inverted.ll -o %t/pi4.ll
; RUN: clang -O0 -DWIDTH=4 -DPREFIX=1 %t/pi4.ll %t/shim4.ll %t/harness.c -o %t/pirun4
; RUN: %t/pirun4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=8 -S %t/prefix-inverted.ll -o %t/pi8.ll
; RUN: clang -O0 -DWIDTH=8 -DPREFIX=1 %t/pi8.ll %t/shim8.ll %t/harness.c -o %t/pirun8
; RUN: %t/pirun8 | FileCheck %s
; RUN: sed 's/@llvm.fabs.f32/@effectful/g' %t/shader.ll > %t/effectful.ll
; RUN: not feme-opt --llvm -passes=feme-cpu-linearize -S %t/effectful.ll -o /dev/null 2>&1 | FileCheck %s --check-prefix=REJECT
; RUN: sed 's/call float @llvm.fabs.f32(float %addition)/load float, ptr @sink/' %t/shader.ll > %t/memory.ll
; RUN: not feme-opt --llvm -passes=feme-cpu-linearize -S %t/memory.ll -o /dev/null 2>&1 | FileCheck %s --check-prefix=REJECT
; RUN: sed 's/call float @llvm.fabs.f32(float %addition)/load float, ptr @sink/' %t/prefix.ll > %t/prefix-memory.ll
; RUN: not feme-opt --llvm -passes=feme-cpu-linearize -S %t/prefix-memory.ll -o /dev/null 2>&1 | FileCheck %s --check-prefix=REJECT

; Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
; See https://llvm.org/LICENSE.txt for license information.
; SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

; Reduced from graphicsfuzz.cov-wrap-op-kill-two-branches. The shared arm has
; an outside entry, so the inner branch does not dominate its reconvergence.
; Its pure calculation can run speculatively, but the branch condition and
; bypass values must first be carried through PHIs in the shared block.
; The prefix variant must leave its output store predicated while speculating
; the shared pure tail, including its PHI, across a two-relay bypass.
; CHECK: shared-pure-arm-pass
; REJECT: error: feme-cpu-linearize:
; REJECT-NOT: Instruction does not dominate

;--- shader.ll
@sink = external global float
define void @shade() #0 {
entry:
  %count = call i32 @feme.cpu.resource.load.raw.i32(ptr null, i32 0, i32 0, i64 0, i1 true)
  br label %header
header:
  %i = phi i32 [0, %entry], [%next, %latch]
  %old = phi float [0.0, %entry], [%result, %latch]
  %more = icmp ult i32 %i, %count
  br i1 %more, label %guard, label %end
guard:
  %work = icmp ugt i32 %i, 1
  br i1 %work, label %decide, label %common
decide:
  %x = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
  %y = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
  %take = fcmp oge float %x, 0.0
  %kill = fcmp olt float %y, 0.0
  br i1 %take, label %common, label %relay
relay:
  br label %merge
common:
  %deferred = phi i1 [false, %guard], [%kill, %decide]
  %index = uitofp i32 %i to float
  %addition = fadd float %index, 1.0
  %value = call float @llvm.fabs.f32(float %addition)
  br label %merge
merge:
  %result = phi float [%value, %common], [%old, %relay]
  %kill.one = phi i1 [false, %common], [true, %relay]
  %kill.two = phi i1 [%deferred, %common], [false, %relay]
  br i1 %kill.one, label %discard.one, label %keep.one
discard.one:
  call void @feme.stage.discard(i1 true)
  br label %second
keep.one:
  br label %second
second:
  br i1 %kill.two, label %discard.two, label %keep.two
discard.two:
  call void @feme.stage.discard(i1 true)
  br label %latch
keep.two:
  br label %latch
latch:
  %next = add i32 %i, 1
  br label %header
end:
  call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %old, i32 0)
  ret void
}
declare i32 @feme.cpu.resource.load.raw.i32(ptr, i32, i32, i64, i1)
declare float @llvm.fabs.f32(float)
declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
declare void @feme.stage.discard(i1)
attributes #0 = { "feme.shader.stage"="fragment" }

;--- prefix.inc
prefix:
  %prefix.value = uitofp i32 %i to float
  call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %prefix.value, i32 0)
  br label %common
relay.extra:
  br label %merge

;--- shim.ll
@test_x = external global [WIDTH x float]
@test_y = external global [WIDTH x float]
@test_output = external global [WIDTH x float]
@test_prefix = external global [WIDTH x float]
@test_count = external global i32
@test_live = external global i32
@test_side = external global i32
@sink = global float 0.0

define void @test_run(i32 %live, i32 %side) {
  %l = trunc i32 %live to iWIDTH
  %s = trunc i32 %side to iWIDTH
  %lm = bitcast iWIDTH %l to <WIDTH x i1>
  %sm = bitcast iWIDTH %s to <WIDTH x i1>
  call void @shade(i32 0, i32 0, i32 0, i32 1, i32 1, i32 1,
                  i32 0, <WIDTH x i1> %lm, <WIDTH x i1> %sm, ptr null)
  ret void
}
declare void @shade(i32, i32, i32, i32, i32, i32, i32, <WIDTH x i1>, <WIDTH x i1>, ptr)

define i32 @feme.cpu.resource.load.raw.i32(ptr %heap, i32 %count, i32 %index,
                                         i64 %offset, i1 %mask) {
  %v = load i32, ptr @test_count
  ret i32 %v
}
define <WIDTH x float> @feme.stage.input.load.vWIDTHf32(
    i32 %element, <WIDTH x i32> %row, <WIDTH x i32> %component,
    <WIDTH x i32> %vertex) {
  %c = extractelement <WIDTH x i32> %component, i32 0
  %first = icmp eq i32 %c, 0
  %ptr = select i1 %first, ptr @test_x, ptr @test_y
  %v = load <WIDTH x float>, ptr %ptr, align 4
  ret <WIDTH x float> %v
}
define void @feme.cpu.masked.stage.output.store.vWIDTHf32(
    i32 %element, <WIDTH x i32> %row, <WIDTH x i32> %component,
    <WIDTH x float> %value, <WIDTH x i32> %vertex, <WIDTH x i1> %mask) {
  %prefix = icmp eq i32 %element, 2
  %target = select i1 %prefix, ptr @test_prefix, ptr @test_output
  %old = load <WIDTH x float>, ptr %target, align 4
  %v = select <WIDTH x i1> %mask, <WIDTH x float> %value, <WIDTH x float> %old
  store <WIDTH x float> %v, ptr %target, align 4
  ret void
}
define void @feme.cpu.stage.return.masks.vWIDTHi1(
    <WIDTH x i1> %live, <WIDTH x i1> %side) {
  %l = bitcast <WIDTH x i1> %live to iWIDTH
  %s = bitcast <WIDTH x i1> %side to iWIDTH
  %lw = zext iWIDTH %l to i32
  %sw = zext iWIDTH %s to i32
  store i32 %lw, ptr @test_live
  store i32 %sw, ptr @test_side
  ret void
}

;--- harness.c
#include <stdio.h>

#ifndef PREFIX
#define PREFIX 0
#endif

float test_x[WIDTH], test_y[WIDTH], test_output[WIDTH], test_prefix[WIDTH];
int test_count, test_live, test_side;
void test_run(int, int);

int main(void) {
  const int all = (1 << WIDTH) - 1;
  const int counts[] = {0, 1, 2, 3, 5};
  for (int c = 0; c < 5; ++c)
    for (int take = 0; take <= all; ++take)
      for (int pattern = 0; pattern < 5; ++pattern)
        for (int active = 0; active <= WIDTH; ++active)
          for (int helpers = 0; helpers < 2; ++helpers) {
            const int kills[] = {0, all, 0x55 & all, take, all ^ take};
            int kill = kills[pattern];
            int live = (1 << active) - 1;
            int side = live & (helpers ? 0x55 : all);
            int surviving = counts[c] <= 2 ? all : take & ~kill;
            test_count = counts[c];
            for (int lane = 0; lane < WIDTH; ++lane) {
              test_x[lane] = (take & (1 << lane)) ? 1 : -1;
              test_y[lane] = (kill & (1 << lane)) ? -1 : 1;
              test_output[lane] = -999;
              test_prefix[lane] = -999;
            }
            test_live = test_side = -1;
            test_run(live, side);
            if (test_live != (live & surviving) ||
                test_side != (side & surviving)) {
              fprintf(stderr, "masks count=%d take=%d kill=%d live=%d side=%d: %d,%d\n",
                      test_count, take, kill, live, side, test_live, test_side);
              return 1;
            }
            for (int lane = 0; lane < WIDTH; ++lane) {
              float expected = ((side & surviving) & (1 << lane))
                                   ? (float)test_count : -999;
              if (test_output[lane] != expected) {
                fprintf(stderr, "output count=%d take=%d kill=%d active=%d lane=%d: %g\n",
                        test_count, take, kill, active, lane, test_output[lane]);
                return 2;
              }
              float prefix_expected =
                  PREFIX && test_count > 2 && (side & take & (1 << lane))
                      ? ((kill & (1 << lane)) ? 2 : test_count - 1)
                      : -999;
              if (test_prefix[lane] != prefix_expected) {
                fprintf(
                    stderr,
                    "prefix count=%d take=%d kill=%d active=%d lane=%d: %g\n",
                    test_count, take, kill, active, lane, test_prefix[lane]);
                return 3;
              }
            }
          }
  puts("shared-pure-arm-pass");
  return 0;
}
