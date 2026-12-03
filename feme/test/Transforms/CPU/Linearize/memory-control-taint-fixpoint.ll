; RUN: feme-opt --llvm -passes=verify,feme-cpu-linearize,feme-cpu-simdize,verify -S %s -o /dev/null

; Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
; See https://llvm.org/LICENSE.txt for license information.
; SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

; Reduced from stable-binarysearch-tree-false-if-discard-loop.
; Flattening the load-controlled branch in bb150 converts Flow172's
; constants-only PHI to a tainted select. Revisit that branch after the first
; batch rather than leaving newly divergent control for SIMDize.

define i1 @main(i1 %take, ptr %values, ptr %observed, ptr %next) #0 {
entry:
  %input = call float @feme.stage.input.load.f32()
  %gate = fcmp olt float %input, 0.0
  br i1 %gate, label %bb84, label %Flow195
bb84:
  br i1 %take, label %bb89, label %Flow185
bb89:
  br label %Flow185
Flow185:
  br label %Flow195
Flow195:
  br label %bb145
bb145:
  %index = phi i32 [%next.index, %Flow171._crit_edge], [0, %Flow195]
  %more = icmp slt i32 %index, 4
  br i1 %more, label %bb150, label %.Flow171_crit_edge
.Flow171_crit_edge:
  br label %Flow171
bb150:
  %value = load i32, ptr %values
  %choose = icmp sle i32 %value, 0
  br i1 %choose, label %bb168, label %.Flow172_crit_edge
.Flow172_crit_edge:
  br label %Flow172
bb168:
  %loaded.next = load i32, ptr %next
  br label %Flow172
Flow172:
  %step = phi i32 [%loaded.next, %bb168], [4, %.Flow172_crit_edge]
  %read = phi i1 [false, %bb168], [true, %.Flow172_crit_edge]
  br i1 %read, label %bb157, label %Flow172.Flow174_crit_edge
bb157:
  %observed.value = load volatile float, ptr %observed
  br label %.critedge115
Flow172.Flow174_crit_edge:
  br label %.critedge115
.critedge115:
  br label %Flow171
Flow171:
  %next.index = phi i32 [%step, %.critedge115], [4, %.Flow171_crit_edge]
  %capture = phi i1 [false, %.critedge115], [false, %.Flow171_crit_edge]
  %leave = phi i1 [false, %.critedge115], [true, %.Flow171_crit_edge]
  br i1 %leave, label %loop.exit.guard7, label %Flow171._crit_edge
Flow171._crit_edge:
  br label %bb145
loop.exit.guard7:
  ret i1 %capture
}

declare float @feme.stage.input.load.f32()
attributes #0 = { "feme.shader.stage"="fragment" }
