; RUN: split-file %s %t
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,verify -S %t/shader.ll | FileCheck %s
; RUN: sed 's/i1 true)/i1 %kill)/' %t/shader.ll > %t/conditional.ll
; RUN: not feme-opt --llvm -passes=feme-cpu-linearize -S %t/conditional.ll -o /dev/null 2>&1 | FileCheck %s --check-prefix=REJECT
; RUN: sed 's/@feme.stage.discard/@feme.stage.demote/g' %t/shader.ll > %t/demote.ll
; RUN: not feme-opt --llvm -passes=feme-cpu-linearize -S %t/demote.ll -o /dev/null 2>&1 | FileCheck %s --check-prefix=REJECT
; RUN: sed 's/^discard:/discard: store i32 1, ptr @sink/' %t/shader.ll > %t/store.ll
; RUN: not feme-opt --llvm -passes=feme-cpu-linearize -S %t/store.ll -o /dev/null 2>&1 | FileCheck %s --check-prefix=REJECT
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=4 -S %t/shader.ll -o %t/w4.ll
; RUN: sed 's/WIDTH/4/g' %t/shim.ll > %t/shim4.ll
; RUN: clang -O0 -DWIDTH=4 %t/w4.ll %t/shim4.ll %t/harness.c -o %t/run4
; RUN: %t/run4 | FileCheck %s --check-prefix=NATIVE
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=8 -S %t/shader.ll -o %t/w8.ll
; RUN: sed 's/WIDTH/8/g' %t/shim.ll > %t/shim8.ll
; RUN: clang -O0 -DWIDTH=8 %t/w8.ll %t/shim8.ll %t/harness.c -o %t/run8
; RUN: %t/run8 | FileCheck %s --check-prefix=NATIVE
; RUN: sed 's/br i1 %kill, label %relay, label %normal/br i1 %kill, label %normal, label %relay/' %t/shader.ll > %t/inverted.ll
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=4 -S %t/inverted.ll -o %t/i4.ll
; RUN: clang -O0 -DWIDTH=4 -DINVERTED=1 %t/i4.ll %t/shim4.ll %t/harness.c -o %t/irun4
; RUN: %t/irun4 | FileCheck %s --check-prefix=NATIVE
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=8 -S %t/inverted.ll -o %t/i8.ll
; RUN: clang -O0 -DWIDTH=8 -DINVERTED=1 %t/i8.ll %t/shim8.ll %t/harness.c -o %t/irun8
; RUN: %t/irun8 | FileCheck %s --check-prefix=NATIVE

; Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
; See https://llvm.org/LICENSE.txt for license information.
; SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

; Reduced from graphicsfuzz.two-nested-infinite-loops-discard. The discarded
; lanes must not trap the wave in a self-loop or suppress the returning lanes.
; CHECK-LABEL: define void @shade(
; CHECK-NOT: br i1
; CHECK-NOT: call void @feme.stage.discard
; CHECK: call void @feme.cpu.masked.stage.output.store.v4f32(
; CHECK: call void @feme.cpu.stage.return.masks.v4i1(
; CHECK: ret void
; REJECT: divergent branch in 'entry' has no reconvergence point
; NATIVE: discard-self-loop-pass

;--- shader.ll
@sink = external global i32
define void @shade() #0 {
entry:
  %x = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
  %kill = fcmp olt float %x, 0.000000e+00
  br i1 %kill, label %relay, label %normal
relay:
  br label %discard
discard:
  call void @feme.stage.discard(i1 true)
  br label %discard
normal:
  call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %x, i32 0)
  ret void
}

declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
declare void @feme.stage.discard(i1)
attributes #0 = { "feme.shader.stage"="fragment" }

;--- shim.ll
@test_input = external global [WIDTH x float]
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
  %v = load <WIDTH x float>, ptr @test_input, align 4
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

#ifndef INVERTED
#define INVERTED 0
#endif

float test_input[WIDTH], test_output[WIDTH];
int test_live, test_side, sink;
void test_run(int, int);

int main(void) {
  const int all = (1 << WIDTH) - 1;
  for (int kill = 0; kill <= all; ++kill)
    for (int active = 0; active <= WIDTH; ++active)
      for (int helpers = 0; helpers < 2; ++helpers) {
        int live = (1 << active) - 1;
        int side = live & (helpers ? 0x55 : all);
        for (int lane = 0; lane < WIDTH; ++lane) {
          test_input[lane] = (kill & (1 << lane)) ? -lane - 1 : lane + 1;
          test_output[lane] = -999;
        }
        test_live = test_side = -1;
        test_run(live, side);
        int discarded = INVERTED ? all ^ kill : kill;
        if (test_live != (live & ~discarded) ||
            test_side != (side & ~discarded)) {
          fprintf(stderr, "masks kill=%d live=%d side=%d: %d,%d\n",
                  kill, live, side, test_live, test_side);
          return 1;
        }
        for (int lane = 0; lane < WIDTH; ++lane) {
          float expected =
              ((side & ~discarded) & (1 << lane)) ? test_input[lane] : -999;
          if (test_output[lane] != expected) {
            fprintf(stderr, "output kill=%d active=%d helpers=%d lane=%d\n",
                    kill, active, helpers, lane);
            return 2;
          }
        }
      }
  puts("discard-self-loop-pass");
  return 0;
}
