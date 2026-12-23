; RUN: feme-opt --llvm -passes=feme-cpu-linearize,verify -S %s | FileCheck %s

; Reduced from the HLK D3D12 DebugLayerScenarios SimpleSplitBarrier GPU-based
; validation shader. A divergent `if` before the loop makes the loop's
; region masks divergent, so masking the loop's resource-load exit check
; turns its exit relay (`%6`) divergent. The post-loop branch on that relay
; was uniform before masking and only becomes divergent afterwards; the late
; out-of-cycle cleanup must still flatten it even though its arm stores,
; narrowing the store's already-set mask rather than rejecting the diamond.

; CHECK-LABEL: define void @main(
; CHECK: EndLoop:
; CHECK-NEXT: icmp eq i32
; CHECK-NOT: br i1
; CHECK: br label %Else
; CHECK: Else:
; CHECK-NEXT: %[[MASK:[^ ]+]] = select i1 %sideeffect.{{[^,]+}}, i1 %sideeffect.{{[^,]+}}, i1 false
; CHECK-NEXT: call void @feme.cpu.resource.store.raw.i32(ptr %heap, i32 %count, i32 5, i64 0, i32 0, i1 %[[MASK]])

target datalayout = "e-m:w-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"
target triple = "dxil-unknown-shadermodel6.0-compute"

define void @main(ptr %heap, i32 %count, i1 %0) #0 {
entry:
  %1 = call i32 @feme.cpu.resource.atomic.compare_exchange.raw.i32(ptr %heap, i32 %count, i32 5, i64 0, i32 0, i32 1, i1 true)
  %2 = icmp eq i32 %1, 0
  br i1 %2, label %Then, label %Flow28

Then:                                             ; preds = %entry
  br i1 %0, label %Then.inner, label %Flow27

Then.inner:                                       ; preds = %Then
  br label %Flow27

Flow27:                                           ; preds = %Then.inner, %Then
  br label %Flow28

Flow28:                                           ; preds = %Flow27, %entry
  br label %Loop

Loop:                                             ; preds = %Flow22.Loop_crit_edge, %Flow28
  %3 = call <2 x i32> @feme.cpu.resource.load.raw.v2i32(ptr %heap, i32 %count, i32 5, i64 0, i1 true)
  %4 = extractelement <2 x i32> %3, i64 0
  %5 = icmp ult i32 0, %4
  br i1 %5, label %Flow22, label %Loop.Flow22_crit_edge

Loop.Flow22_crit_edge:                            ; preds = %Loop
  br label %Flow22

Flow22:                                           ; preds = %Loop.Flow22_crit_edge, %Loop
  %6 = phi i32 [ 1, %Loop.Flow22_crit_edge ], [ 0, %Loop ]
  %7 = phi i1 [ true, %Loop.Flow22_crit_edge ], [ false, %Loop ]
  br i1 %7, label %EndLoop, label %Flow22.Loop_crit_edge

Flow22.Loop_crit_edge:                            ; preds = %Flow22
  br label %Loop

EndLoop:                                          ; preds = %Flow22
  %8 = icmp eq i32 %6, 0
  br i1 %8, label %Else, label %Flow19

Flow19:                                           ; preds = %Else, %EndLoop
  ret void

Else:                                             ; preds = %EndLoop
  call void @feme.cpu.resource.store.raw.i32(ptr %heap, i32 %count, i32 5, i64 0, i32 0, i1 true)
  br label %Flow19
}

declare void @feme.cpu.resource.store.raw.i32(ptr, i32, i32, i64, i32, i1)

declare <2 x i32> @feme.cpu.resource.load.raw.v2i32(ptr, i32, i32, i64, i1)

declare i32 @feme.cpu.resource.atomic.compare_exchange.raw.i32(ptr, i32, i32, i64, i32, i32, i1)

attributes #0 = { "feme.shader.stage"="compute" }
