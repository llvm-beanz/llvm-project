; RUN: feme-opt --llvm -passes=verify,feme-cpu-linearize,verify -S %s -o /dev/null

; Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
; See https://llvm.org/LICENSE.txt for license information.
; SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

; Reduced from cov-function-loop-condition-constant-array-always-false.
; Flattening Flow4 taints the next iteration's header through its backedge.
; That natural exit belongs to loop lowering, not the body-diamond fixpoint.

define void @main(ptr %heap, i32 %heap.count) {
entry:
  br label %header
header:
  %count = phi i32 [0, %entry], [%next.count, %back]
  %more = icmp slt i32 %count, 2
  br i1 %more, label %body, label %header.exit
header.exit:
  br label %Flow5
body:
  %choice = call i32 @feme.cpu.resource.load.raw.i32(
      ptr %heap, i32 %heap.count, i32 0, i64 0, i1 true)
  br label %Flow4
Flow4:
  %take = icmp sge i32 0, %choice
  br i1 %take, label %work, label %check
work:
  br label %check
check:
  %next = phi i32 [0, %work], [1, %Flow4]
  %value = call i32 @feme.cpu.resource.load.raw.i32(
      ptr %heap, i32 %heap.count, i32 0, i64 4, i1 true)
  %stop = icmp sge i32 %value, 0
  br label %Flow5
Flow5:
  %next.count = phi i32 [%next, %check], [0, %header.exit]
  %leave = phi i1 [%stop, %check], [true, %header.exit]
  br i1 %leave, label %loop.exit.guard, label %back
back:
  br label %header
loop.exit.guard:
  ret void
}

declare i32 @feme.cpu.resource.load.raw.i32(ptr, i32, i32, i64, i1)
