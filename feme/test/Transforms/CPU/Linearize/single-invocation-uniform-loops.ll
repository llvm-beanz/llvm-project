; RUN: feme-opt --llvm -passes=feme-cpu-linearize,verify -S %s | FileCheck %s

; A hull shader's patch-constant function runs once, with only lane 0
; active, so a branch on a control-point input is uniform in practice. It
; reads the condition through `WaveReadLaneFirst` and keeps the branch.
; CHECK-LABEL: define void @patch_constant(
; CHECK: %c.uniform = call i1 @llvm.dx.wave.readlane.first.i1(i1 %c)
; CHECK-NEXT: br i1 %c.uniform, label %then, label %merge
define void @patch_constant(ptr %resource_heap, i32 %resource_heap_count) #0 {
entry:
  %in = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 1)
  %c = fcmp ogt float %in, 0.0
  br i1 %c, label %then, label %merge

then:
  %old = call i32 @feme.cpu.resource.atomic.add.raw.i32(ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 0, i32 1, i1 true)
  br label %merge

merge:
  ret void
}

; A uniform loop nest whose exit check is neither its header nor its latch
; runs with the entry mask on every iteration, so its atomic keeps the
; entry mask and the loops are left alone.
; CHECK-LABEL: define void @uniform_mid_exit(
; CHECK: %old = call i32 @feme.cpu.resource.atomic.add.raw.i32({{.*}}, i1 true)
; CHECK: br i1 %exit.bypass.cond, label %Outer.latch, label %Flow566.Loop_crit_edge
; CHECK-NOT: active.
; CHECK: ret void
define void @uniform_mid_exit(ptr %resource_heap, i32 %resource_heap_count, ptr %root_constants) #1 {
entry:
  %in = load float, ptr %root_constants
  %iv = fptosi float %in to i32
  br label %Outer

Outer:
  %j = phi i32 [ 0, %entry ], [ %jinc, %Outer.latch ]
  br label %Loop

Loop:
  %i = phi i32 [ 0, %Outer ], [ %inc, %Loop.backedge ]
  %inc = add i32 %i, 1
  %a = icmp slt i32 %i, %iv
  br i1 %a, label %Body, label %Loop.Flow565

Loop.Flow565:
  br label %Flow565

Body:
  %old = call i32 @feme.cpu.resource.atomic.add.raw.i32(ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 0, i32 1, i1 true)
  %b = icmp eq i32 %i, 3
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
  br i1 %e, label %Outer.latch, label %Flow566.Loop_crit_edge

Flow566.Loop_crit_edge:
  br label %Loop.backedge

Loop.backedge:
  br label %Loop

Outer.latch:
  %jinc = add i32 %j, 1
  %oc = icmp slt i32 %jinc, %iv
  br i1 %oc, label %Outer, label %exit

exit:
  ret void
}

; A compare-exchange retry loop nested in a loop of a patch-constant
; function. The retry branch reads the atomic's result, so it is made uniform
; with `WaveReadLaneFirst`. Linearizing the inner loop re-creates that call
; with a mask bundle; the outer loop must still treat it as uniform rather
; than reject the nest for lacking a uniform exit check.
; CHECK-LABEL: define void @patch_constant_cas_nest(
; CHECK: %ok.uniform = call i1 @llvm.dx.wave.readlane.first.i1(i1 %ok)
; CHECK: ret void
define void @patch_constant_cas_nest(ptr %resource_heap, i32 %resource_heap_count, i1 %done) #0 {
entry:
  br label %Outer

Outer:
  br label %Inner

Inner:
  br label %Try

Try:
  %got = call i32 @feme.cpu.resource.atomic.compare_exchange.raw.i32(ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 0, i32 0, i32 64, i1 true)
  %ok = icmp eq i32 %got, 0
  br i1 %ok, label %Outer.latch, label %Inner.backedge

Inner.backedge:
  br label %Inner

Outer.latch:
  br i1 %done, label %exit, label %Outer

exit:
  ret void
}

declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
declare i32 @feme.cpu.resource.atomic.add.raw.i32(ptr, i32, i32, i64, i32, i1)
declare i32 @feme.cpu.resource.atomic.compare_exchange.raw.i32(ptr, i32, i32, i64, i32, i32, i1)

attributes #0 = { "hlsl.shader"="hull" "feme.tessellation.patch_program" }
attributes #1 = { "hlsl.shader"="vertex" }
