; RUN: feme-opt --llvm -passes=feme-cpu-linearize,verify -S %s | FileCheck %s

; Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
; See https://llvm.org/LICENSE.txt for license information.
; SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

; Reduced from cov-global-loop-counter-for-loop-function-call-inside-never-called.
; Folding the child's exit dispatch while processing its parent bypassed and
; erased the child's cached exit. The body walker could no longer look through
; the child and rejected the otherwise supported nested loop.
; Keep the synthetic relay names used by the flow-peeling helpers.
; CHECK-LABEL: define void @main(
; CHECK: bb62:
; CHECK: bb81:
; CHECK: call i32 @feme.cpu.resource.load.raw.i32(
; CHECK: loop.exit.guard:
; CHECK-NEXT: %[[NORMAL:.*]] = phi i1 [ true, %.Flow18_crit_edge ], [ false, %Flow18 ]
; CHECK-NEXT: %early = xor i1 %[[NORMAL]], true
; CHECK-NEXT: br i1 %early, label %bb81, label %Flow17

define void @main(i1 %outer.more, i1 %child.stop) {
bb:
  br label %bb36
bb36:
  br i1 %outer.more, label %bb62, label %bb38.critedge
bb38.critedge:
  ret void
Flow20._crit_edge:
  br label %bb36
bb62:
  br i1 %child.stop, label %Flow18, label %.Flow18_crit_edge
.Flow18_crit_edge:
  br label %Flow18
Flow18:
  %normal = phi i1 [true, %.Flow18_crit_edge], [false, %bb62]
  %leave = phi i1 [true, %.Flow18_crit_edge], [%outer.more, %bb62]
  br i1 %leave, label %loop.exit.guard, label %Flow18._crit_edge
Flow18._crit_edge:
  br label %bb62
Flow17:
  br label %Flow20._crit_edge
bb81:
  %value = call i32 @feme.cpu.resource.load.raw.i32(
      ptr null, i32 0, i32 0, i64 0, i1 false)
  br label %Flow17
loop.exit.guard:
  %early = xor i1 %normal, true
  br i1 %early, label %bb81, label %Flow17
}

declare i32 @feme.cpu.resource.load.raw.i32(ptr, i32, i32, i64, i1)
