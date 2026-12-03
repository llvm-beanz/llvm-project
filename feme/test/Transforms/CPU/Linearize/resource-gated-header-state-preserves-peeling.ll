; RUN: feme-opt --llvm -passes=verify,feme-cpu-linearize,feme-cpu-simdize,verify -S %s -o /dev/null

; Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
; See https://llvm.org/LICENSE.txt for license information.
; SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

; Reduced from graphicsfuzz.two-2-iteration-loops. This resource gate controls
; the parent's header state, not just an optional child-containing diamond.
; Preserve the peeling needed by the existing combined-exit recognizer.

define void @main(ptr %resource_heap, i32 %resource_heap_count,
                  i1 %run.child, i1 %child.done) #0 {
entry:
  %lane = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
  %eligible = fcmp olt float %lane, 0.000000e+00
  br i1 %eligible, label %start, label %end
start:
  br label %header
header:
  %state = phi i32 [1, %start], [%captured.state, %back]
  %more = icmp sgt i32 %state, -1
  br i1 %more, label %body, label %header.exit
header.exit:
  br label %Flow7
body:
  %value = call float @feme.cpu.resource.load.raw.f32(
      ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 0, i1 true)
  %run = fcmp ule float %value, 0.000000e+00
  br i1 %run, label %gate, label %bypass
bypass:
  br label %Flow8
gate:
  br i1 %run.child, label %child.header, label %Flow9
child.header:
  br label %child.latch
child.latch:
  br i1 %child.done, label %child.exit, label %child.back
child.back:
  br label %child.header
child.exit:
  br label %Flow9
Flow9:
  %checked = phi i1 [true, %child.exit], [false, %gate]
  br label %Flow8
Flow8:
  %next.state = phi i32 [-1, %Flow9], [%state, %bypass]
  %keep = phi i1 [%checked, %Flow9], [true, %bypass]
  br i1 %keep, label %continued, label %Flow10
continued:
  br label %Flow10
Flow10:
  %body.done = phi i1 [false, %continued], [true, %Flow8]
  br label %Flow7
Flow7:
  %captured.state = phi i32 [%next.state, %Flow10], [%state, %header.exit]
  %done = phi i1 [%body.done, %Flow10], [true, %header.exit]
  br i1 %done, label %loop.exit.guard, label %back
back:
  br label %header
loop.exit.guard:
  br label %end
end:
  ret void
}

declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
declare float @feme.cpu.resource.load.raw.f32(ptr, i32, i32, i64, i1)
attributes #0 = { "feme.shader.stage"="fragment" }
