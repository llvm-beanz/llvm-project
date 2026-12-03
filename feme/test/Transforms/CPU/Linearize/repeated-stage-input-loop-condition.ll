; RUN: split-file %s %t
; RUN: feme-opt --llvm -passes=verify,feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=4 -S %t/shader.ll -o %t/w4.ll
; RUN: sed 's/WIDTH/4/g' %t/shim.ll > %t/shim4.ll
; RUN: clang -O0 -DWIDTH=4 %t/w4.ll %t/shim4.ll %t/harness.c -o %t/run4
; RUN: %t/run4 | FileCheck %s
; RUN: feme-opt --llvm -passes=verify,feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=8 -S %t/shader.ll -o %t/w8.ll
; RUN: sed 's/WIDTH/8/g' %t/shim.ll > %t/shim8.ll
; RUN: clang -O0 -DWIDTH=8 %t/w8.ll %t/shim8.ll %t/harness.c -o %t/run8
; RUN: %t/run8 | FileCheck %s
; RUN: sed -e 's/fcmp uge/fcmp olt/' -e 's/label %child.entry, label %outer.discard/label %outer.discard, label %child.entry/' %t/shader.ll > %t/inverted.ll
; RUN: feme-opt --llvm -passes=verify,feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=4 -S %t/inverted.ll -o %t/i4.ll
; RUN: clang -O0 -DWIDTH=4 %t/i4.ll %t/shim4.ll %t/harness.c -o %t/irun4
; RUN: %t/irun4 | FileCheck %s
; RUN: feme-opt --llvm -passes=verify,feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=8 -S %t/inverted.ll -o %t/i8.ll
; RUN: clang -O0 -DWIDTH=8 %t/i8.ll %t/shim8.ll %t/harness.c -o %t/irun8
; RUN: %t/irun8 | FileCheck %s
; RUN: feme-opt --llvm -passes=verify,feme-cpu-linearize,verify -S %t/controls.ll | FileCheck %s --check-prefix=CONTROL
; RUN: feme-opt --llvm -passes=verify,feme-cpu-linearize,feme-cpu-simdize,verify -S %t/preserve-exit.ll -o /dev/null
; RUN: feme-opt --llvm -passes=verify,feme-cpu-linearize,verify -S %t/preserve-exit.ll | FileCheck %s --check-prefix=EXIT

; Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
; See https://llvm.org/LICENSE.txt for license information.
; SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

; Reduced from cov-function-nested-loops-break-early-never-discard. The
; fallback comparison feeds a flow PHI, not a branch directly. Its fresh
; signature-input read denotes the same immutable value as the outer gate.
; UGE and OLT are complements even for NaNs. Do not equate UGE with OGE.
; CHECK: repeated-stage-input-pass
;
; CONTROL-LABEL: define float @mutable_output(
; CONTROL: call float @feme.stage.output.load.f32(
; CONTROL: call void @feme.cpu.masked.stage.output.store.f32(
; CONTROL: call float @feme.stage.output.load.f32(
; CONTROL-LABEL: define float @dynamic_input(
; CONTROL-COUNT-2: call float @feme.stage.input.load.f32(i32 0, i32 %row,
; CONTROL-LABEL: define float @different_inputs(
; CONTROL: call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
; CONTROL: call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
; CONTROL: call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 1)
; CONTROL-LABEL: define float @non_dominating_reads(
; CONTROL-COUNT-2: call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
; CONTROL-LABEL: define i32 @input_metadata(
; CONTROL: %a = call i32 @feme.stage.input.load.i32(i32 0, i32 0, i32 0, i32 0){{$}}
; CONTROL-NEXT: %stable = freeze i32 %a
; CONTROL-NEXT: %result = add i32 %stable, %a
;
; Keep a direct exit expression from do-while-with-always-true-if for loop
; mask lowering. Proving %stop false too early can strand inactive lanes.
; EXIT: fcmp ogt float

;--- shader.ll
define void @shade() #0 {
entry:
  %initial = call i32 @feme.cpu.resource.load.raw.i32(
      ptr null, i32 1, i32 0, i64 0, i1 true)
  br label %outer.header
outer.header:
  %i = phi i32 [0, %entry], [%next.i, %outer.back]
  %state = phi i32 [%initial, %entry], [%outer.state, %outer.back]
  %limit = call i32 @feme.cpu.resource.load.raw.i32(
      ptr null, i32 1, i32 0, i64 4, i1 true)
  %more = icmp slt i32 %i, %limit
  br i1 %more, label %outer.body, label %outer.header.exit
outer.header.exit:
  br label %Flow7
outer.body:
  %x = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
  %y = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
  %eligible = fcmp uge float %y, 0.000000e+00
  br i1 %eligible, label %child.entry, label %outer.discard
outer.discard:
  br label %Flow8
child.entry:
  br label %child.header
child.header:
  %j = phi i32 [1, %child.entry], [%child.j, %child.back]
  %value = phi i32 [%state, %child.entry], [%child.value, %child.back]
  %child.more = icmp slt i32 %j, 4
  br i1 %child.more, label %child.body, label %child.header.exit
child.header.exit:
  br label %Flow3
child.body:
  %update = icmp sle i32 %value, 4
  br i1 %update, label %work, label %work.bypass
work.bypass:
  br label %Flow4
work:
  %next.value = add i32 %value, 1
  %x.again = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
  %write = fcmp olt float %x.again, 0.000000e+00
  br i1 %write, label %store, label %store.bypass
store:
  %stored = sitofp i32 %next.value to float
  call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %stored, i32 0)
  br label %Flow2
store.bypass:
  br label %Flow2
Flow2:
  br label %Flow4
Flow4:
  %updated.value = phi i32 [%next.value, %Flow2], [poison, %work.bypass]
  %updated = phi i1 [true, %Flow2], [false, %work.bypass]
  %fallback = phi i1 [false, %Flow2], [true, %work.bypass]
  br i1 %fallback, label %fallback.body, label %fallback.bypass
fallback.bypass:
  br label %Flow5
fallback.body:
  %y.again = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
  %impossible = fcmp olt float %y.again, 0.000000e+00
  br label %Flow5
Flow5:
  %merged.value = phi i32 [%value, %fallback.body], [%updated.value, %fallback.bypass]
  %keep = phi i1 [%impossible, %fallback.body], [%updated, %fallback.bypass]
  br i1 %keep, label %continued, label %child.body.exit
child.body.exit:
  br label %Flow6
continued:
  %next.j = add i32 %j, 1
  br label %Flow6
Flow6:
  %body.j = phi i32 [%next.j, %continued], [poison, %child.body.exit]
  %body.done = phi i1 [false, %continued], [true, %child.body.exit]
  br label %Flow3
Flow3:
  %child.value = phi i32 [%merged.value, %Flow6], [poison, %child.header.exit]
  %child.j = phi i32 [%body.j, %Flow6], [poison, %child.header.exit]
  %child.done = phi i1 [%body.done, %Flow6], [true, %child.header.exit]
  br i1 %child.done, label %child.exit, label %child.back
child.back:
  br label %child.header
child.exit:
  %incremented.i = add i32 %i, 1
  br label %Flow8
Flow8:
  %body.i = phi i32 [%incremented.i, %child.exit], [poison, %outer.discard]
  %body.state = phi i32 [%value, %child.exit], [%state, %outer.discard]
  %outer.done = phi i1 [false, %child.exit], [true, %outer.discard]
  br label %Flow7
Flow7:
  %next.i = phi i32 [%body.i, %Flow8], [poison, %outer.header.exit]
  %natural.exit = phi i1 [false, %Flow8], [true, %outer.header.exit]
  %outer.state = phi i32 [%body.state, %Flow8], [%state, %outer.header.exit]
  %done = phi i1 [%outer.done, %Flow8], [true, %outer.header.exit]
  br i1 %done, label %loop.exit.guard, label %outer.back
outer.back:
  br label %outer.header
loop.exit.guard:
  %discarded = xor i1 %natural.exit, true
  br i1 %discarded, label %discard, label %finished
discard:
  call void @feme.stage.discard(i1 true)
  br label %end
finished:
  %result = sitofp i32 %outer.state to float
  call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %result, i32 0)
  br label %end
end:
  ret void
}
declare i32 @feme.cpu.resource.load.raw.i32(ptr, i32, i32, i64, i1) #1
declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
declare void @feme.stage.discard(i1)
attributes #0 = { "feme.shader.stage"="fragment" }
attributes #1 = { nounwind willreturn memory(argmem: read) }

;--- controls.ll
define float @mutable_output() {
  %a = call float @feme.stage.output.load.f32(i32 1, i32 0, i32 0, i32 0)
  call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float 7.0, i32 0)
  %b = call float @feme.stage.output.load.f32(i32 1, i32 0, i32 0, i32 0)
  %result = fadd float %a, %b
  ret float %result
}
define float @dynamic_input(i32 %row) {
  %a = call float @feme.stage.input.load.f32(i32 0, i32 %row, i32 0, i32 0)
  %b = call float @feme.stage.input.load.f32(i32 0, i32 %row, i32 0, i32 0)
  %result = fadd float %a, %b
  ret float %result
}
define float @different_inputs() {
  %a = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
  %b = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
  %c = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 1)
  %sum = fadd float %a, %b
  %result = fadd float %sum, %c
  ret float %result
}
define float @non_dominating_reads(i1 %choose) {
entry:
  br i1 %choose, label %left, label %right
left:
  %a = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
  br label %end
right:
  %b = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
  br label %end
end:
  %result = phi float [%a, %left], [%b, %right]
  ret float %result
}
define i32 @input_metadata() {
  %a = call i32 @feme.stage.input.load.i32(i32 0, i32 0, i32 0, i32 0), !range !0
  %stable = freeze i32 %a
  %b = call i32 @feme.stage.input.load.i32(i32 0, i32 0, i32 0, i32 0)
  %result = add i32 %stable, %b
  ret i32 %result
}
declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
declare i32 @feme.stage.input.load.i32(i32, i32, i32, i32)
declare float @feme.stage.output.load.f32(i32, i32, i32, i32)
declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
!0 = !{i32 0, i32 4}

;--- preserve-exit.ll
define void @main() #0 {
entry:
  call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float 1.0, i32 0)
  %y = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
  %enter = fcmp ule float %y, -1.0
  br i1 %enter, label %loop.entry, label %end
loop.entry:
  br label %header
header:
  %y.again = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
  %stop = fcmp ogt float %y.again, -1.0
  %choice = select i1 undef, i1 true, i1 %stop
  br i1 %choice, label %end, label %back
back:
  br label %header
end:
  ret void
}
declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
attributes #0 = { "feme.shader.stage"="fragment" }

;--- shim.ll
@test_x = external global [WIDTH x float]
@test_y = external global [WIDTH x float]
@test_output = external global [2 x [WIDTH x float]]
@test_config = external global [2 x i32]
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

define i32 @feme.cpu.resource.load.raw.i32(
    ptr %heap, i32 %count, i32 %slot, i64 %offset, i1 %mask) {
  %index = lshr i64 %offset, 2
  %p = getelementptr [2 x i32], ptr @test_config, i32 0, i64 %index
  %v = load i32, ptr %p
  %result = select i1 %mask, i32 %v, i32 0
  ret i32 %result
}
define <WIDTH x float> @feme.stage.input.load.vWIDTHf32(
    i32 %element, <WIDTH x i32> %row, <WIDTH x i32> %component,
    <WIDTH x i32> %vertex) {
  %c = extractelement <WIDTH x i32> %component, i32 0
  %is.x = icmp eq i32 %c, 0
  %p = select i1 %is.x, ptr @test_x, ptr @test_y
  %v = load <WIDTH x float>, ptr %p, align 4
  ret <WIDTH x float> %v
}
define void @feme.cpu.masked.stage.output.store.vWIDTHf32(
    i32 %element, <WIDTH x i32> %row, <WIDTH x i32> %component,
    <WIDTH x float> %value, <WIDTH x i32> %vertex, <WIDTH x i1> %mask) {
  %c = extractelement <WIDTH x i32> %component, i32 0
  %p = getelementptr [2 x [WIDTH x float]], ptr @test_output, i32 0, i32 %c
  %old = load <WIDTH x float>, ptr %p, align 4
  %v = select <WIDTH x i1> %mask, <WIDTH x float> %value, <WIDTH x float> %old
  store <WIDTH x float> %v, ptr %p, align 4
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
#include <math.h>
#include <stdio.h>

float test_x[WIDTH], test_y[WIDTH], test_output[2][WIDTH];
int test_config[2], test_live, test_side;
void test_run(int, int);

int main(void) {
  const float inputs[] = {-INFINITY, -2.0f, -0.0f, 0.0f, 1.0f, INFINITY, NAN};
  const int all = (1 << WIDTH) - 1;
  for (int initial = -1; initial <= 6; ++initial)
    for (int limit = 0; limit <= 2; ++limit)
      for (int pattern = 0; pattern < 7; ++pattern)
        for (int active = 0; active <= WIDTH; ++active)
          for (int helpers = 0; helpers < 2; ++helpers) {
            int live = (1 << active) - 1;
            int side = live & (helpers ? 0x55 : all);
            test_config[0] = initial;
            test_config[1] = limit;
            for (int lane = 0; lane < WIDTH; ++lane) {
              test_x[lane] = inputs[(lane + pattern * 3) % 7];
              test_y[lane] = inputs[(lane + pattern) % 7];
              test_output[0][lane] = test_output[1][lane] = -999;
            }
            test_live = test_side = -1;
            test_run(live, side);
            int expected_live = live, expected_side = side;
            for (int lane = 0; lane < WIDTH; ++lane) {
              int bit = 1 << lane;
              int killed = limit && test_y[lane] < 0;
              if (killed) {
                expected_live &= ~bit;
                expected_side &= ~bit;
              }
              int value = initial;
              float expected[] = {-999, -999};
              if ((side & bit) && !killed) {
                for (int i = 0; i < limit; ++i)
                  for (int j = 1; j < 4 && value <= 4; ++j) {
                    ++value;
                    if (test_x[lane] < 0)
                      expected[1] = value;
                  }
                expected[0] = value;
              }
              for (int c = 0; c < 2; ++c)
                if (test_output[c][lane] != expected[c]) {
                  fprintf(stderr,
                          "output initial=%d limit=%d pattern=%d live=%d "
                          "side=%d lane=%d c=%d: %g != %g\n",
                          initial, limit, pattern, live, side, lane, c,
                          test_output[c][lane], expected[c]);
                  return 1;
                }
            }
            if (test_live != expected_live || test_side != expected_side) {
              fprintf(stderr, "masks: %d,%d != %d,%d\n", test_live, test_side,
                      expected_live, expected_side);
              return 2;
            }
          }
  puts("repeated-stage-input-pass");
  return 0;
}
