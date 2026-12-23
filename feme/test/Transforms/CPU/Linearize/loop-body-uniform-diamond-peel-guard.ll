; RUN: feme-opt --llvm -passes=feme-cpu-linearize -S %s | FileCheck %s

; A uniform loop body containing a resource access and a chain of
; `StructurizeCFG` Flow diamonds (reduced from the HLK D3D12
; DebugLayerScenarios GPU-based validation shader). Peeling `LeafBlock91`'s
; constant edge out of `Flow497` would route it straight into
; `switch4.default`, leaving `Flow497` (merged into `Flow496`) without a
; dominated merge and breaking the uniform `loop2.breakc0` diamond the
; loop-body region flattener needs. The sibling-diamond peel guard must keep
; `Flow497` intact.

; CHECK-LABEL: define void @main(
; CHECK: loop2.breakc0:
; CHECK: br i1 %Pivot96, label %LeafBlock93, label %LeafBlock91
; CHECK: LeafBlock91:
; CHECK-NEXT: br label %Flow497
; CHECK: Flow497:
; CHECK-NEXT: phi i1 [ true, %LeafBlock91 ], [ %0, %Flow496 ]

target datalayout = "e-m:w-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"
target triple = "dxil-unknown-shadermodel6.0-compute"

define void @main(i1 %0, i1 %Pivot96, i1 %SwitchLeaf94) {
entry:
  br label %loop2

Flow506:                                          ; preds = %loop2
  ret void

loop2:                                            ; preds = %Flow498, %entry
  br i1 %0, label %loop2.breakc0, label %Flow506

loop2.breakc0:                                    ; preds = %loop2
  %1 = call i32 @feme.cpu.resource.load.raw.i32(ptr null, i32 0, i32 0, i64 0, i1 false)
  br i1 %Pivot96, label %LeafBlock93, label %Flow495

LeafBlock93:                                      ; preds = %loop2.breakc0
  br i1 %SwitchLeaf94, label %switch4.casegroup1, label %Flow496

Flow496:                                          ; preds = %switch4.casegroup1, %LeafBlock93
  br label %Flow495

LeafBlock91:                                      ; preds = %Flow495
  br label %Flow497

Flow495:                                          ; preds = %Flow496, %loop2.breakc0
  %2 = phi i1 [ false, %Flow496 ], [ true, %loop2.breakc0 ]
  br i1 %2, label %LeafBlock91, label %Flow497

switch4.casegroup1:                               ; preds = %LeafBlock93
  br label %Flow496

Flow497:                                          ; preds = %Flow495, %LeafBlock91
  %3 = phi i1 [ true, %LeafBlock91 ], [ %0, %Flow495 ]
  br i1 %3, label %switch4.default, label %Flow498

switch4.default:                                  ; preds = %Flow497
  br label %Flow498

Flow498:                                          ; preds = %switch4.default, %Flow497
  br label %loop2
}

declare i32 @feme.cpu.resource.load.raw.i32(ptr, i32, i32, i64, i1)
