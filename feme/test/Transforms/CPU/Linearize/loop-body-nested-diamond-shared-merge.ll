; RUN: feme-opt --llvm -passes=feme-cpu-linearize -S %s | FileCheck %s

; A divergent inner diamond (`loop2.breakc0`) that reconverges directly in
; the loop latch `Flow503`, which also merges the enclosing diamond's other
; arm (`loop2.Flow503_crit_edge`). This is the shape `StructurizeCFG` and
; `LowerSwitch` left in the HLK D3D12 DebugLayerScenarios GPU-based
; validation shader. `DiamondFlattener` only lowers properly nested regions,
; so the inner diamond's predecessors of the shared merge are first split
; into a dedicated `Flow503.merge` block.

; CHECK-LABEL: define void @main(
; CHECK: loop2.breakc0:
; CHECK: br label %LeafBlock93
; CHECK: Flow503.merge:
; CHECK-NEXT: %p2.relay.frozen = select i1 %active.header.live, i1 false, i1 true
; CHECK: Flow503:
; CHECK: %loop.continue = call i1 @feme.cpu.mask.any(i1 %active.latch.live)
; CHECK: LeafBlock93:
; CHECK-NEXT: br label %Flow503.merge

target datalayout = "e-m:w-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"
target triple = "dxil-unknown-shadermodel6.0-compute"

define void @main() {
entry:
  %tid = call i32 @llvm.dx.thread.id(i32 0)
  %0 = icmp eq i32 %tid, 0
  %Pivot96 = icmp ult i32 %tid, 7
  br label %loop2

Flow506:                                          ; preds = %Flow503
  ret void

loop2:                                            ; preds = %Flow503, %entry
  br i1 %0, label %loop2.breakc0, label %loop2.Flow503_crit_edge

loop2.Flow503_crit_edge:                          ; preds = %loop2
  br label %Flow503

loop2.breakc0:                                    ; preds = %loop2
  %v = call i32 @feme.cpu.resource.load.raw.i32(ptr null, i32 0, i32 0, i64 0, i1 false)
  br i1 %Pivot96, label %LeafBlock93, label %Flow503

Flow503:                                          ; preds = %LeafBlock93, %loop2.breakc0, %loop2.Flow503_crit_edge
  %p2 = phi i1 [ true, %loop2.Flow503_crit_edge ], [ false, %LeafBlock93 ], [ false, %loop2.breakc0 ]
  br i1 %p2, label %Flow506, label %loop2

LeafBlock93:                                      ; preds = %loop2.breakc0
  br label %Flow503
}

declare i32 @feme.cpu.resource.load.raw.i32(ptr, i32, i32, i64, i1)
declare i32 @llvm.dx.thread.id(i32)

