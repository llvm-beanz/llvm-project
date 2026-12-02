; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,verify -S %s -o /dev/null

; Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
; See https://llvm.org/LICENSE.txt for license information.
; SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

; Reduced from cov-fragcoord-integer-loop-reduce-to-range. Direct child-check
; tag restoration relies on the enclosing loop consuming its new divergence.
; A top-level exit dispatch before a separate divergent loop must retain its
; existing lowering until late function-level dispatch can handle that shape.

define void @main() #0 {
entry:
  %x = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
  %initial = fptosi float %x to i32
  br label %header
header:
  %i = phi i32 [1, %entry], [%pending.i, %back]
  %more = icmp slt i32 %i, 3
  br i1 %more, label %check, label %natural
check:
  %y = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
  %keep = fcmp uge float %y, 0.000000e+00
  br i1 %keep, label %increment, label %early
increment:
  %next.i = add i32 %i, 1
  br label %Flow13
early:
  br label %Flow13
natural:
  br label %Flow12
Flow13:
  %pending.check.i = phi i32 [%next.i, %increment], [poison, %early]
  %check.exit = phi i1 [false, %increment], [true, %early]
  br label %Flow12
Flow12:
  %pending.i = phi i32 [%pending.check.i, %Flow13], [poison, %natural]
  %normal = phi i1 [false, %Flow13], [true, %natural]
  %stop = phi i1 [%check.exit, %Flow13], [true, %natural]
  br i1 %stop, label %dispatch, label %back
back:
  br label %header
dispatch:
  br i1 %normal, label %second.start, label %end
second.start:
  br label %second.header
second.header:
  %value = phi i32 [%initial, %second.start], [%result, %second.back]
  %outside = icmp sgt i32 %value, 2
  br i1 %outside, label %second.body, label %second.natural
second.body:
  %reduced = sub nsw i32 %value, 2
  %y2 = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
  %second.early = fcmp olt float %y2, 0.000000e+00
  br label %Flow
second.natural:
  br label %Flow
Flow:
  %result = phi i32 [%reduced, %second.body], [%value, %second.natural]
  %second.stop = phi i1 [%second.early, %second.body], [true, %second.natural]
  br i1 %second.stop, label %output, label %second.back
second.back:
  br label %second.header
output:
  %color = sitofp i32 %result to float
  call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %color, i32 0)
  br label %end
end:
  ret void
}

declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
attributes #0 = { "hlsl.shader"="pixel" "feme.shader.stage"="fragment" "feme.cpu.wavesize"="4" }
