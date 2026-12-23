; RUN: feme-opt --llvm -passes=feme-cpu-linearize,verify -S %s | FileCheck %s

; Reduced from the HLK D3D12 DebugLayerScenarios GPU-based validation
; shaders. `StructurizeCFG` leaves a loop body whose head (`Flow565`) either
; reaches the exit check or takes an empty relay straight to the backedge,
; skipping the check. Routing that relay through a join of the check with a
; constant "stay" condition gives the loop a single exit check.

; The bypass decision is divergent.
; CHECK-LABEL: define void @divergent_bypass(
; CHECK: %old = call i32 @feme.cpu.resource.atomic.add.raw.i32({{.*}}, i1 %sideeffect.
; CHECK: %go.linearized = select i1 %a, i1 %b, i1 true
; CHECK: Flow566.join:
; CHECK-NEXT: %exit.bypass.cond.linearized = select i1 %go.linearized, i1 %e, i1 false
; CHECK-NOT: !feme.exit.bypass

; The bypass decision is uniform but the check is a flattened divergent
; diamond. Peeling the join's constant incoming must not undo the fold.
; CHECK-LABEL: define void @uniform_bypass(
; CHECK: %old = call i32 @feme.cpu.resource.atomic.add.raw.i32({{.*}}, i1 %active.sideeffect)
; CHECK: Flow565:
; CHECK-NEXT: br i1 %b, label %Then, label %Flow565.Loop_crit_edge
; CHECK: Flow565.Loop_crit_edge:
; CHECK-NEXT: br label %Flow566.join
; CHECK: %e.linearized = select i1 %d, i1 %x, i1 true
; CHECK: Flow566.join:
; CHECK-NEXT: %exit.bypass.cond = phi i1 [ %e.linearized, %Flow566 ], [ false, %Flow565.Loop_crit_edge ]
; CHECK-NOT: !feme.exit.bypass

; The bypass head is a divergent diamond around a finalized child loop.
; CHECK-LABEL: define void @nested_child_bypass(
; CHECK: Flow469.join:
; CHECK-NEXT: %exit.bypass.cond.linearized = select i1 %.not, i1 false, i1 %c
; CHECK-NOT: !feme.exit.bypass

target datalayout = "e-m:w-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"
target triple = "dxil-unknown-shadermodel6.0-vertex"

define void @divergent_bypass(ptr %heap, i32 %count) {
entry:
  %in = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
  %iv = fptosi float %in to i32
  br label %Loop

Loop:
  %i = phi i32 [ 0, %entry ], [ %inc, %Loop.backedge ]
  %inc = add i32 %i, 1
  %a = icmp slt i32 %i, %iv
  br i1 %a, label %Body, label %Loop.Flow565

Loop.Flow565:
  br label %Flow565

Body:
  %old = call i32 @feme.cpu.resource.atomic.add.raw.i32(ptr %heap, i32 %count, i32 0, i64 0, i32 1, i1 true)
  %b = icmp eq i32 %old, 0
  br label %Flow565

Flow565:
  %go = phi i1 [ %b, %Body ], [ true, %Loop.Flow565 ]
  br i1 %go, label %Then, label %Flow565.Loop_crit_edge

Flow565.Loop_crit_edge:
  br label %Loop.backedge

Then:
  %e = icmp sgt i32 %inc, %iv
  br label %Flow566

Flow566:
  br i1 %e, label %EndLoop, label %Flow566.Loop_crit_edge

Flow566.Loop_crit_edge:
  br label %Loop.backedge

Loop.backedge:
  br label %Loop

EndLoop:
  ret void
}

define void @uniform_bypass(ptr %heap, i32 %count, ptr %root_constants) {
entry:
  %n = load i32, ptr %root_constants
  %in = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
  %d = fcmp ogt float %in, 0.0
  br label %Loop

Loop:
  %i = phi i32 [ 0, %entry ], [ %inc, %Loop.backedge ]
  %inc = add i32 %i, 1
  %a = icmp slt i32 %i, %n
  br i1 %a, label %Body, label %Loop.Flow565

Loop.Flow565:
  br label %Flow565

Body:
  %old = call i32 @feme.cpu.resource.atomic.add.raw.i32(ptr %heap, i32 %count, i32 0, i64 0, i32 1, i1 true)
  %b = icmp eq i32 %i, 3
  br label %Flow565

Flow565:
  %go = phi i1 [ %b, %Body ], [ true, %Loop.Flow565 ]
  br i1 %go, label %Then, label %Flow565.Loop_crit_edge

Flow565.Loop_crit_edge:
  br label %Loop.backedge

Then:
  br i1 %d, label %T1, label %E1

T1:
  %x = icmp sgt i32 %inc, %n
  br label %Flow566

E1:
  br label %Flow566

Flow566:
  %e = phi i1 [ %x, %T1 ], [ true, %E1 ]
  br i1 %e, label %EndLoop, label %Flow566.Loop_crit_edge

Flow566.Loop_crit_edge:
  br label %Loop.backedge

Loop.backedge:
  br label %Loop

EndLoop:
  ret void
}

define void @nested_child_bypass(ptr %heap, i32 %count, i1 %c) {
entry:
  br label %Loop.993

Loop.993:
  %0 = call i32 @feme.cpu.resource.atomic.compare_exchange.raw.i32(ptr %heap, i32 %count, i32 0, i64 0, i32 0, i32 0, i1 true)
  %.not = icmp eq i32 %0, 0
  br i1 %.not, label %Loop.993.Loop.1013_crit_edge, label %Loop.993.Flow468_crit_edge

Loop.993.Flow468_crit_edge:
  br label %Flow468

Loop.993.Loop.1013_crit_edge:
  br label %Loop.1013

Loop.1013:
  %1 = call i32 @feme.cpu.resource.atomic.compare_exchange.raw.i32(ptr %heap, i32 %count, i32 4, i64 0, i32 0, i32 0, i1 true)
  br i1 %c, label %Loop.1013.Flow468_crit_edge, label %Loop.1013.Loop.1013_crit_edge

Loop.1013.Loop.1013_crit_edge:
  br label %Loop.1013

Loop.1013.Flow468_crit_edge:
  br label %Flow468

Flow468:
  br i1 %.not, label %Flow468.Loop.993_crit_edge, label %Flow469

Flow468.Loop.993_crit_edge:
  br label %Loop.993

Flow469:
  br i1 %c, label %EndLoop.994, label %Flow469.Loop.993_crit_edge

Flow469.Loop.993_crit_edge:
  br label %Loop.993

EndLoop.994:
  ret void
}

declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
declare i32 @feme.cpu.resource.atomic.add.raw.i32(ptr, i32, i32, i64, i32, i1)
declare i32 @feme.cpu.resource.atomic.compare_exchange.raw.i32(ptr, i32, i32, i64, i32, i32, i1)
