; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize -S %s -o /dev/null

; Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
; See https://llvm.org/LICENSE.txt for license information.
; SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

; Reduced from graphicsfuzz.two-2-iteration-loops. The inner header looks
; uniform before its parent is masked. Its resource-derived body exit and
; frozen carry make that classification stale after parent entry remasking.
; Keep the reduced relay/PHI structure: cleanup changes exit recognition.

target datalayout = "e-m:o-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-n32:64-S128-Fn32"

declare i1 @llvm.is.fpclass.f32(float, i32 immarg) #0
declare float @llvm.copysign.f32(float, float) #0
declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
declare float @feme.stage.input.load.f32()

define void @main(ptr %resource_heap, i32 %resource_heap_count, i1 %i35, i1 %i48, i1 %.not) #1 {
bb:
  %i11 = call float @feme.stage.input.load.f32()
  %i18 = select i1 false, i1 %i35, i1 false
  %.inv = xor i1 false, false
  %i17 = fcmp olt float %i11, 0.000000e+00
  br i1 %i17, label %bb19, label %Flow11
bb19:
  br label %bb34
Flow11:
  ret void
bb34:
  %.0 = phi i32 [ %i49, %Flow7._crit_edge ], [ 0, %bb19 ]
  %i351 = icmp sgt i32 0, 0
  br i1 %i35, label %bb38, label %.Flow7_crit_edge
.Flow7_crit_edge:
  br label %Flow7
bb37:
  br label %Flow10
bb38:
  %i482 = fcmp ule float 0.000000e+00, 0.000000e+00
  br i1 %i35, label %bb54, label %.Flow8_crit_edge
.Flow8_crit_edge:
  br label %Flow8
Flow7:
  %i49 = phi i32 [ %i57, %Flow10 ], [ 0, %.Flow7_crit_edge ]
  %i53 = phi i1 [ %i86, %Flow10 ], [ true, %.Flow7_crit_edge ]
  br i1 %i53, label %loop.exit.guard, label %Flow7._crit_edge
Flow7._crit_edge:
  br label %bb34
bb54:
  %.not3 = icmp eq i32 0, 0
  br i1 %i35, label %bb61, label %Flow9
Flow8:
  %i57 = phi i32 [ %i65, %Flow9 ], [ 0, %.Flow8_crit_edge ]
  %i60 = phi i1 [ %i67, %Flow9 ], [ true, %.Flow8_crit_edge ]
  br i1 %i60, label %bb37, label %Flow10
bb61:
  %.2 = phi i32 [ 0, %Flow4._crit_edge ], [ 0, %bb54 ]
  %i62 = icmp sle i32 %.0, 0
  br i1 %i62, label %bb75, label %.Flow4_crit_edge
.Flow4_crit_edge:
  br label %Flow4
Flow6:
  br label %Flow4
Flow9:
  %i65 = phi i32 [ %.2, %bb68 ], [ 0, %bb54 ]
  %i67 = phi i1 [ true, %bb68 ], [ false, %bb54 ]
  br label %Flow8
bb68:
  br label %Flow9
bb75:
  %i83 = call float @feme.cpu.resource.load.raw.f32(
      ptr null, i32 0, i32 0, i64 0, i1 true)
  %i84 = fcmp ule float 0.000000e+00, %i83
  %i64 = select i1 false, i1 false, i1 true
  br label %Flow6
Flow4:
  %i79 = phi i32 [ 0, %Flow6 ], [ 0, %.Flow4_crit_edge ]
  %i80 = phi i1 [ %i84, %Flow6 ], [ true, %.Flow4_crit_edge ]
  br i1 %i80, label %bb68, label %Flow4._crit_edge
Flow4._crit_edge:
  br label %bb61
Flow10:
  %i86 = phi i1 [ false, %bb37 ], [ true, %Flow8 ]
  br label %Flow7
loop.exit.guard:
  br label %Flow11
}

declare float @feme.cpu.resource.load.raw.f32(ptr, i32, i32, i64, i1)
attributes #0 = { nocallback nocreateundeforpoison nofree nosync nounwind speculatable willreturn memory(none) }
attributes #1 = { "feme.shader.stage"="fragment" }
