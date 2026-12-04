; RUN: split-file %s %t
; RUN: feme-opt --llvm -passes=verify,feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=4 -S %t/shader.ll -o %t/w4.ll
; RUN: sed 's/WIDTH/4/g' %t/shim.ll > %t/shim4.ll
; RUN: clang -O0 -DWIDTH=4 %t/w4.ll %t/shim4.ll %t/harness.c -o %t/run4
; RUN: %t/run4 | FileCheck %s
; RUN: feme-opt --llvm -passes=verify,feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=8 -S %t/shader.ll -o %t/w8.ll
; RUN: sed 's/WIDTH/8/g' %t/shim.ll > %t/shim8.ll
; RUN: clang -O0 -DWIDTH=8 %t/w8.ll %t/shim8.ll %t/harness.c -o %t/run8
; RUN: %t/run8 | FileCheck %s
; RUN: sed -e 's/icmp ne i32 %flag, 0/icmp eq i32 %flag, 0/' -e 's/label %continued, label %body.exit/label %body.exit, label %continued/' %t/shader.ll > %t/inverted.ll
; RUN: feme-opt --llvm -passes=verify,feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=4 -S %t/inverted.ll -o %t/i4.ll
; RUN: clang -O0 -DWIDTH=4 %t/i4.ll %t/shim4.ll %t/harness.c -o %t/irun4
; RUN: %t/irun4 | FileCheck %s
; RUN: feme-opt --llvm -passes=verify,feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=8 -S %t/inverted.ll -o %t/i8.ll
; RUN: clang -O0 -DWIDTH=8 %t/i8.ll %t/shim8.ll %t/harness.c -o %t/irun8
; RUN: %t/irun8 | FileCheck %s
; RUN: sed 's/icmp ne i32 %flag, 0/icmp ne i32 1, 0/' %t/shader.ll > %t/header-only.ll
; RUN: feme-opt --llvm -passes=verify,feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=4 -S %t/header-only.ll -o %t/h4.ll
; RUN: clang -O0 -DWIDTH=4 -DONLY_HEADER_EXIT=1 %t/h4.ll %t/shim4.ll %t/harness.c -o %t/hrun4
; RUN: %t/hrun4 | FileCheck %s
; RUN: feme-opt --llvm -passes=verify,feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=8 -S %t/header-only.ll -o %t/h8.ll
; RUN: clang -O0 -DWIDTH=8 -DONLY_HEADER_EXIT=1 %t/h8.ll %t/shim8.ll %t/harness.c -o %t/hrun8
; RUN: %t/hrun8 | FileCheck %s
; RUN: feme-opt --llvm -passes=verify,feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=4 -S %t/fallback.ll -o %t/f4.ll
; RUN: clang -O0 -DWIDTH=4 %t/f4.ll %t/shim4.ll %t/fallback.c -o %t/frun4
; RUN: %t/frun4 | FileCheck %s --check-prefix=FALLBACK
; RUN: feme-opt --llvm -passes=verify,feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=8 -S %t/fallback.ll -o %t/f8.ll
; RUN: clang -O0 -DWIDTH=8 %t/f8.ll %t/shim8.ll %t/fallback.c -o %t/frun8
; RUN: %t/frun8 | FileCheck %s --check-prefix=FALLBACK
; RUN: sed -f %t/header.sed %t/shader.ll > %t/maskable-child.ll
; RUN: sed 's/; CHILD_EXIT_MASK_CHANGE/call void @feme.stage.discard(i1 %kill)/' %t/maskable-child.ll > %t/discard.ll
; RUN: feme-opt --llvm -passes=verify,feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=4 -S %t/discard.ll -o %t/d4.ll
; RUN: clang -O0 -DWIDTH=4 -DMASK_CHANGE=1 %t/d4.ll %t/shim4.ll %t/harness.c -o %t/drun4
; RUN: %t/drun4 | FileCheck %s
; RUN: feme-opt --llvm -passes=verify,feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=8 -S %t/discard.ll -o %t/d8.ll
; RUN: clang -O0 -DWIDTH=8 -DMASK_CHANGE=1 %t/d8.ll %t/shim8.ll %t/harness.c -o %t/drun8
; RUN: %t/drun8 | FileCheck %s
; RUN: sed 's/; CHILD_EXIT_MASK_CHANGE/call void @feme.stage.demote(i1 %kill)/' %t/maskable-child.ll > %t/demote.ll
; RUN: feme-opt --llvm -passes=verify,feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=4 -S %t/demote.ll -o %t/m4.ll
; RUN: clang -O0 -DWIDTH=4 -DMASK_CHANGE=2 %t/m4.ll %t/shim4.ll %t/harness.c -o %t/mrun4
; RUN: %t/mrun4 | FileCheck %s
; RUN: feme-opt --llvm -passes=verify,feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,verify -feme-cpu-wave-size=8 -S %t/demote.ll -o %t/m8.ll
; RUN: clang -O0 -DWIDTH=8 -DMASK_CHANGE=2 %t/m8.ll %t/shim8.ll %t/harness.c -o %t/mrun8
; RUN: %t/mrun8 | FileCheck %s
; RUN: sed 's/; CHILD_MASK_CHANGE/call void @feme.stage.discard(i1 %kill)/' %t/shader.ll > %t/unsupported-discard.ll
; RUN: not feme-opt --llvm -passes=verify,feme-cpu-linearize,verify -S %t/unsupported-discard.ll -o /dev/null 2>&1 | FileCheck %s --check-prefix=REJECT
; RUN: sed 's/; CHILD_MASK_CHANGE/call void @feme.stage.demote(i1 %kill)/' %t/shader.ll > %t/unsupported-demote.ll
; RUN: not feme-opt --llvm -passes=verify,feme-cpu-linearize,verify -S %t/unsupported-demote.ll -o /dev/null 2>&1 | FileCheck %s --check-prefix=REJECT

; Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
; See https://llvm.org/LICENSE.txt for license information.
; SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

; A divergent prefix contains a finalized, non-leaf child whose header starts
; with a uniform bounds diamond. Narrow the child's surviving entry masks,
; preserve its live-outs and cumulative masks without re-entering its interior.
; CHECK: closed-child-pass
; FALLBACK: child-entry-fallback-pass
; REJECT: only a uniform pass-through region to/from the exit check

;--- shader.ll
define void @shade(ptr %root_constants, i32 %root_constant_size) #0 {
entry:
  %x = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
  %kill = fcmp olt float %x, -1.000000e+00
  %bound = call i32 @feme.stage.input.load.i32(i32 0, i32 0, i32 2, i32 0)
  br label %header
header:
  %i = phi i32 [0, %entry], [%iterations, %back]
  %carry = phi i32 [10, %entry], [%result, %back]
  %more = icmp slt i32 %i, %bound
  br i1 %more, label %body, label %header.exit
header.exit:
  br label %Flow2
body:
  %negative = fcmp olt float %x, 0.000000e+00
  br i1 %negative, label %left, label %right
left:
  br label %child.header
child.header:
  %j = phi i32 [0, %left], [%next.j, %child.back]
  %acc = phi i32 [%carry, %left], [%sum, %child.back]
  %inbounds = icmp uge i32 %root_constant_size, 4
  br i1 %inbounds, label %child.load, label %child.zero
child.load:
  %loaded = load i32, ptr %root_constants, align 4
  br label %child.check
child.zero:
  br label %child.check
child.check:
  %limit = phi i32 [%loaded, %child.load], [0, %child.zero]
  %more.j = icmp slt i32 %j, %limit
  %more.bound = icmp slt i32 %j, %bound
  %child.more = and i1 %more.j, %more.bound
  br i1 %child.more, label %child.body, label %child.exit
child.body:
  br label %grand.header
grand.header:
  %k = phi i32 [0, %child.body], [%next.k, %grand.body]
  %partial = phi i32 [%acc, %child.body], [%next.partial, %grand.body]
  %more.k = icmp ult i32 %k, 2
  br i1 %more.k, label %grand.body, label %grand.exit
grand.body:
  %bias = call i32 @feme.cpu.resource.load.raw.i32(
      ptr null, i32 1, i32 0, i64 20, i1 true)
  %increment = add i32 %bias, 1
  %next.partial = add i32 %partial, %increment
  ; CHILD_MASK_CHANGE
  %partial.float = sitofp i32 %next.partial to float
  call void @feme.stage.output.store.f32(
      i32 1, i32 0, i32 0, float %partial.float, i32 0)
  %next.k = add i32 %k, 1
  br label %grand.header
grand.exit:
  %sum = phi i32 [%partial, %grand.header]
  ; CHILD_EXIT_MASK_CHANGE
  br label %child.back
child.back:
  %next.j = add i32 %j, 1
  br label %child.header
child.exit:
  %left.value = add i32 %acc, 2
  br label %check
right:
  %right.value = add i32 %carry, 5
  %right.float = sitofp i32 %right.value to float
  call void @feme.stage.output.store.f32(
      i32 1, i32 0, i32 0, float %right.float, i32 0)
  br label %check
check:
  %updated = phi i32 [%left.value, %child.exit], [%right.value, %right]
  %offset32 = mul i32 %i, 4
  %offset = zext i32 %offset32 to i64
  %flag = call i32 @feme.cpu.resource.load.raw.i32(
      ptr null, i32 1, i32 0, i64 %offset, i1 true)
  %keep = icmp ne i32 %flag, 0
  br i1 %keep, label %continued, label %body.exit
continued:
  br label %Flow
body.exit:
  br label %Flow
Flow:
  %body.done = phi i1 [false, %continued], [true, %body.exit]
  %next.i = add i32 %i, 1
  br label %Flow2
Flow2:
  %result = phi i32 [%carry, %header.exit], [%updated, %Flow]
  %iterations = phi i32 [%i, %header.exit], [%next.i, %Flow]
  %done = phi i1 [true, %header.exit], [%body.done, %Flow]
  br i1 %done, label %loop.exit.guard, label %back
back:
  br label %header
loop.exit.guard:
  %value = sitofp i32 %result to float
  %count = sitofp i32 %iterations to float
  call void @feme.stage.output.store.f32(
      i32 1, i32 0, i32 1, float %value, i32 0)
  call void @feme.stage.output.store.f32(
      i32 1, i32 0, i32 2, float %count, i32 0)
  ret void
}
declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
declare i32 @feme.stage.input.load.i32(i32, i32, i32, i32)
declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
declare void @feme.stage.discard(i1)
declare void @feme.stage.demote(i1)
declare i32 @feme.cpu.resource.load.raw.i32(ptr, i32, i32, i64, i1)
attributes #0 = { "feme.shader.stage"="fragment" }

;--- header.sed
/^  %inbounds =/,/^child.check:/d
s/%limit = phi.*/%limit = add i32 0, 2/

;--- fallback.ll
; A promoted uniform child latch can leave no entry PHIs to narrow.
; Do not skip its conditional header and resurrect its nested output loop
; during the parent's structurally executed, inactive final iteration.
define void @shade(ptr %root_constants, i32 %root_constant_size) #0 {
entry:
  %bound = call i32 @feme.stage.input.load.i32(i32 0, i32 0, i32 2, i32 0)
  %again = icmp eq i32 %root_constant_size, 42
  br label %header
header:
  %i = phi i32 [0, %entry], [%next.i, %back]
  %more = icmp ult i32 %i, %bound
  br i1 %more, label %body, label %done
body:
  br label %child.header
child.header:
  br i1 %again, label %paint, label %grand.entry
paint:
  call void @feme.stage.output.store.f32(
      i32 1, i32 0, i32 0, float 9.900000e+01, i32 0)
  br label %grand.entry
grand.entry:
  br label %grand.header
grand.header:
  %k = phi i32 [0, %grand.entry], [%next.k, %grand.back]
  call void @feme.stage.output.store.f32(
      i32 1, i32 0, i32 0, float 2.000000e+01, i32 0)
  %more.k = icmp ult i32 %k, %bound
  br i1 %more.k, label %grand.back, label %child.check
grand.back:
  %next.k = add i32 %k, 1
  br label %grand.header
child.check:
  br i1 %again, label %child.back, label %child.exit
child.back:
  br label %child.header
child.exit:
  %next.i = add i32 %i, 1
  %value = uitofp i32 %next.i to float
  call void @feme.stage.output.store.f32(
      i32 1, i32 0, i32 0, float %value, i32 0)
  br label %back
back:
  br label %header
done:
  %count = uitofp i32 %i to float
  call void @feme.stage.output.store.f32(
      i32 1, i32 0, i32 1, float %count, i32 0)
  ret void
}
declare i32 @feme.stage.input.load.i32(i32, i32, i32, i32)
declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
attributes #0 = { "feme.shader.stage"="fragment" }

;--- shim.ll
@test_x = external global [WIDTH x float]
@test_bound = external global [WIDTH x i32]
@test_output = external global [3 x [WIDTH x float]]
@test_config = external global [6 x i32]
@test_reads = external global [2 x i32]
@test_live = external global i32
@test_side = external global i32
@test_root = external global i32

define void @test_run(i32 %live, i32 %side, i32 %size) {
  %l = trunc i32 %live to iWIDTH
  %s = trunc i32 %side to iWIDTH
  %lm = bitcast iWIDTH %l to <WIDTH x i1>
  %sm = bitcast iWIDTH %s to <WIDTH x i1>
  %has.root = icmp uge i32 %size, 4
  %root = select i1 %has.root, ptr @test_root, ptr null
  call void @shade(ptr %root, i32 %size,
                  i32 0, i32 0, i32 0, i32 1, i32 1, i32 1,
                  i32 0, <WIDTH x i1> %lm, <WIDTH x i1> %sm, ptr null)
  ret void
}
declare void @shade(ptr, i32, i32, i32, i32, i32, i32, i32, i32, <WIDTH x i1>, <WIDTH x i1>, ptr)

define i32 @feme.cpu.resource.load.raw.i32(
    ptr %heap, i32 %count, i32 %slot, i64 %offset, i1 %mask) {
  br i1 %mask, label %read, label %inactive
inactive:
  ret i32 0
read:
  %index = lshr i64 %offset, 2
  %p = getelementptr [6 x i32], ptr @test_config, i32 0, i64 %index
  %v = load i32, ptr %p
  %is.bias = icmp eq i64 %offset, 20
  %r = zext i1 %is.bias to i32
  %rp = getelementptr [2 x i32], ptr @test_reads, i32 0, i32 %r
  %old = load i32, ptr %rp
  %next = add i32 %old, 1
  store i32 %next, ptr %rp
  ret i32 %v
}
define <WIDTH x float> @feme.stage.input.load.vWIDTHf32(
    i32 %element, <WIDTH x i32> %row, <WIDTH x i32> %component,
    <WIDTH x i32> %vertex) {
  %v = load <WIDTH x float>, ptr @test_x, align 4
  ret <WIDTH x float> %v
}
define <WIDTH x i32> @feme.stage.input.load.vWIDTHi32(
    i32 %element, <WIDTH x i32> %row, <WIDTH x i32> %component,
    <WIDTH x i32> %vertex) {
  %v = load <WIDTH x i32>, ptr @test_bound, align 4
  ret <WIDTH x i32> %v
}
define void @feme.cpu.masked.stage.output.store.vWIDTHf32(
    i32 %element, <WIDTH x i32> %row, <WIDTH x i32> %component,
    <WIDTH x float> %value, <WIDTH x i32> %vertex, <WIDTH x i1> %mask) {
  %c = extractelement <WIDTH x i32> %component, i32 0
  %p = getelementptr [3 x [WIDTH x float]], ptr @test_output, i32 0, i32 %c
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

#ifndef ONLY_HEADER_EXIT
#define ONLY_HEADER_EXIT 0
#endif
#ifndef MASK_CHANGE
#define MASK_CHANGE 0
#endif

float test_x[WIDTH], test_output[3][WIDTH];
int test_bound[WIDTH], test_config[6], test_reads[2], test_live, test_side;
int test_root;
void test_run(int, int, int);

int main(void) {
  const float inputs[] = {-INFINITY, -2.0f, -0.5f,    -0.0f,
                          0.0f,      1.0f,  INFINITY, NAN};
  const int all = (1 << WIDTH) - 1;
  for (int root = 0; root < 4; ++root)
    for (int bounds = 0; bounds < 3; ++bounds)
      for (int flags = 0; flags < 8; ++flags)
        for (int pattern = 0; pattern < 8; ++pattern)
          for (int bias = 0; bias < 3; ++bias)
            for (int active = 0; active <= WIDTH; ++active)
              for (int helpers = 0; helpers < 2; ++helpers) {
                int live = (1 << active) - 1;
                int side = live & (helpers ? 0x55 : all);
                int size = root ? 4 : 0;
                test_root = root == 1 ? 0 : (root == 3 ? 2 : 3);
                for (int i = 0; i < 5; ++i)
                  test_config[i] = (flags >> i) & 1;
                test_config[5] = bias;
                for (int lane = 0; lane < WIDTH; ++lane) {
                  test_bound[lane] =
                      bounds == 1 ? (lane + pattern) % 4 : (bounds ? 3 : 0);
                  test_x[lane] = inputs[(lane + pattern) % 8];
                  for (int c = 0; c < 3; ++c)
                    test_output[c][lane] = -999;
                }
                test_reads[0] = test_reads[1] = 0;
                test_live = test_side = -1;
                test_run(live, side, size);
                int reads[2] = {};
                int expected_live = live, expected_side = side;
                for (int lane = 0; lane < WIDTH; ++lane) {
                  int bit = 1 << lane;
                  int alive = !!(live & bit), effect = !!(side & bit);
                  int value = 10, iterations = 0;
                  float output[] = {-999, -999, -999};
                  for (int i = 0; alive && i < test_bound[lane]; ++i) {
                    if (test_x[lane] < 0) {
                      int limit = MASK_CHANGE ? 2 : (size ? test_root : 0);
                      for (int j = 0;
                           alive && j < limit && j < test_bound[lane]; ++j) {
                        for (int k = 0; alive && k < 2; ++k) {
                          ++reads[1];
                          value += bias + 1;
                          if (effect)
                            output[0] = value;
                        }
                        if (MASK_CHANGE && test_x[lane] < -1) {
                          effect = 0;
                          if (MASK_CHANGE == 1)
                            alive = 0;
                        }
                      }
                      if (!alive)
                        break;
                      value += 2;
                    } else {
                      value += 5;
                      if (effect)
                        output[0] = value;
                    }
                    ++reads[0];
                    iterations = i + 1;
                    if (!ONLY_HEADER_EXIT && !test_config[i])
                      break;
                  }
                  if (effect) {
                    output[1] = value;
                    output[2] = iterations;
                  }
                  if (!alive)
                    expected_live &= ~bit;
                  if (!effect)
                    expected_side &= ~bit;
                  for (int c = 0; c < 3; ++c)
                    if (test_output[c][lane] != output[c]) {
                      fprintf(stderr,
                              "root=%d bounds=%d flags=%d pattern=%d bias=%d "
                              "live=%d side=%d lane=%d c=%d: %g != %g\n",
                              root, bounds, flags, pattern, bias, live, side,
                              lane, c, test_output[c][lane], output[c]);
                      return 1;
                    }
                }
                if (test_live != expected_live || test_side != expected_side ||
                    test_reads[0] != reads[0] || test_reads[1] != reads[1]) {
                  fprintf(stderr,
                          "root=%d bounds=%d flags=%d pattern=%d bias=%d "
                          "masks=%d,%d expected=%d,%d reads=%d,%d "
                          "expected=%d,%d\n",
                          root, bounds, flags, pattern, bias, test_live,
                          test_side, expected_live, expected_side,
                          test_reads[0], test_reads[1], reads[0], reads[1]);
                  return 2;
                }
              }
  puts("closed-child-pass");
  return 0;
}
;--- fallback.c
#include <stdio.h>

float test_x[WIDTH], test_output[3][WIDTH];
int test_bound[WIDTH], test_config[6], test_reads[2], test_live, test_side;
int test_root;
void test_run(int, int, int);

int main(void) {
  const int all = (1 << WIDTH) - 1;
  for (int bounds = 0; bounds < 3; ++bounds)
    for (int pattern = 0; pattern < 4; ++pattern)
      for (int active = 0; active <= WIDTH; ++active)
        for (int helpers = 0; helpers < 2; ++helpers)
          for (int size = 0; size <= 4; size += 4) {
            int live = (1 << active) - 1;
            int side = live & (helpers ? 0x55 : all);
            for (int lane = 0; lane < WIDTH; ++lane) {
              test_bound[lane] =
                  bounds == 1 ? (lane + pattern) % 4 : (bounds ? 3 : 0);
              for (int c = 0; c < 3; ++c)
                test_output[c][lane] = -999;
            }
            test_live = test_side = -1;
            test_run(live, side, size);
            for (int lane = 0; lane < WIDTH; ++lane) {
              int effect = !!(side & (1 << lane));
              float value =
                  effect && test_bound[lane] ? test_bound[lane] : -999;
              float count = effect ? test_bound[lane] : -999;
              if (test_output[0][lane] != value ||
                  test_output[1][lane] != count ||
                  test_output[2][lane] != -999) {
                fprintf(stderr,
                        "bounds=%d pattern=%d live=%d side=%d size=%d "
                        "lane=%d: %g,%g != %g,%g\n",
                        bounds, pattern, live, side, size, lane,
                        test_output[0][lane], test_output[1][lane], value,
                        count);
                return 1;
              }
            }
            if (test_live != live || test_side != side)
              return 2;
          }
  puts("child-entry-fallback-pass");
  return 0;
}
