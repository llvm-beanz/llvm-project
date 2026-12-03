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
; RUN: sed -e 's/icmp uge/icmp ult/' -e 's/label %body, label %back/label %back, label %body/' -e 's/label %end, label %back2/label %back2, label %end/' %t/shader.ll > %t/inverted.ll
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=4 -S %t/inverted.ll -o %t/i4.ll
; RUN: clang -O0 -DWIDTH=4 %t/i4.ll %t/shim4.ll %t/harness.c -o %t/irun4
; RUN: %t/irun4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=8 -S %t/inverted.ll -o %t/i8.ll
; RUN: clang -O0 -DWIDTH=8 %t/i8.ll %t/shim8.ll %t/harness.c -o %t/irun8
; RUN: %t/irun8 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize -S %t/unproven.ll | FileCheck %s --check-prefix=UNPROVEN

; Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
; See https://llvm.org/LICENSE.txt for license information.
; SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

; The body is reached only when %ready is true. Its repeated branch cannot
; re-enter the loop. Reduced from graphicsfuzz.disc-and-add-in-func-in-loop.
; CHECK: repeated-exit-condition-pass
; UNPROVEN-LABEL: define i32 @not_implied(
; UNPROVEN: br i1 %c, label %t, label %f
; UNPROVEN: merge:
; UNPROVEN-NEXT: br i1 %c, label %yes, label %no

;--- shader.ll
define void @shade() #0 {
entry:
  %limit.f = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
  %limit = fptoui float %limit.f to i32
  br label %header
header:
  %i = phi i32 [0, %entry], [%next, %back]
  %ready = icmp uge i32 %i, %limit
  br i1 %ready, label %body, label %back
back:
  %next = add i32 %i, 1
  br label %header
body:
  %x = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
  %kill = fcmp olt float %x, 0.000000e+00
  call void @feme.stage.discard(i1 %kill)
  %result = uitofp i32 %i to float
  call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %result, i32 0)
  br i1 %ready, label %end, label %back2
back2:
  br label %back
end:
  ret void
}
declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
declare void @feme.stage.discard(i1)
attributes #0 = { "feme.shader.stage"="fragment" }

;--- unproven.ll
; Block dominance alone is insufficient: neither edge dominates the repeat.
define i32 @not_implied(i1 %c, i32 %count) {
entry:
  br label %header
header:
  %i = phi i32 [0, %entry], [%next, %latch]
  br i1 %c, label %t, label %f
t:
  br label %merge
f:
  br label %merge
merge:
  br i1 %c, label %yes, label %no
yes:
  br label %latch
no:
  br label %latch
latch:
  %v = phi i32 [1, %yes], [2, %no]
  %next = add i32 %i, 1
  %again = icmp ult i32 %next, %count
  br i1 %again, label %header, label %end
end:
  ret i32 %v
}

;--- shim.ll
@test_limit = external global [WIDTH x float]
@test_kill = external global [WIDTH x float]
@test_output = external global [WIDTH x float]
@test_live = external global i32
@test_side = external global i32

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

define <WIDTH x float> @feme.stage.input.load.vWIDTHf32(
    i32 %element, <WIDTH x i32> %row, <WIDTH x i32> %component,
    <WIDTH x i32> %vertex) {
  %c = extractelement <WIDTH x i32> %component, i32 0
  %is.limit = icmp eq i32 %c, 0
  %ptr = select i1 %is.limit, ptr @test_limit, ptr @test_kill
  %v = load <WIDTH x float>, ptr %ptr, align 4
  ret <WIDTH x float> %v
}
define void @feme.cpu.masked.stage.output.store.vWIDTHf32(
    i32 %element, <WIDTH x i32> %row, <WIDTH x i32> %component,
    <WIDTH x float> %value, <WIDTH x i32> %vertex, <WIDTH x i1> %mask) {
  %old = load <WIDTH x float>, ptr @test_output, align 4
  %v = select <WIDTH x i1> %mask, <WIDTH x float> %value, <WIDTH x float> %old
  store <WIDTH x float> %v, ptr @test_output, align 4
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

float test_limit[WIDTH], test_kill[WIDTH], test_output[WIDTH];
int test_live, test_side;
void test_run(int, int);

int main(void) {
  const int all = (1 << WIDTH) - 1;
  for (int pattern = 0; pattern < 5; ++pattern)
    for (int kill = 0; kill <= all; ++kill)
      for (int active = 0; active <= WIDTH; ++active)
        for (int helpers = 0; helpers < 2; ++helpers) {
          int live = (1 << active) - 1;
          int side = live & (helpers ? 0x55 : all);
          for (int lane = 0; lane < WIDTH; ++lane) {
            test_limit[lane] = (lane + pattern) % 5;
            test_kill[lane] = (kill & (1 << lane)) ? -1 : 1;
            test_output[lane] = -999;
          }
          test_live = test_side = -1;
          test_run(live, side);
          if (test_live != (live & ~kill) || test_side != (side & ~kill)) {
            fprintf(stderr, "masks pattern=%d kill=%d live=%d side=%d: %d,%d\n",
                    pattern, kill, live, side, test_live, test_side);
            return 1;
          }
          for (int lane = 0; lane < WIDTH; ++lane) {
            float expected =
                ((side & ~kill) & (1 << lane)) ? test_limit[lane] : -999;
            if (test_output[lane] != expected) {
              fprintf(stderr, "output pattern=%d kill=%d active=%d lane=%d\n",
                      pattern, kill, active, lane);
              return 2;
            }
          }
        }
  puts("repeated-exit-condition-pass");
  return 0;
}
