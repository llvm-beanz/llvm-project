; RUN: feme-opt --llvm -passes=feme-cpu-linearize,verify -S %s | FileCheck %s

; A uniform loop nested in a loop whose body branches on a divergent guard
; (here a `RayQuery::Proceed` result) before entering it. Linearizing the
; inner loop first sees only its own uniform exit, so its header mask phi
; is `[entry mask], [self]`. That phi must survive until the outer loop's
; body flatten narrows it to the guard's true-arm mask; folding it to the
; outer entry mask early would run the inner body's side effects for lanes
; whose guard was false.
; CHECK-LABEL: define void @HS.patchconstant(
; CHECK: %p = call i1 @feme.cpu.ray.query.proceed(i1 true)
; CHECK: %live.t = and i1 true, %p
; CHECK: %sideeffect.t = and i1 true, %p
; CHECK: Inner:
; CHECK-NEXT: %active.live = phi i1 [ %live.t, %Outer.body ], [ %active.live, %Inner.latch ]
; CHECK-NEXT: %active.sideeffect = phi i1 [ %sideeffect.t, %Outer.body ], [ %active.sideeffect, %Inner.latch ]
; CHECK-NEXT: call void @feme.cpu.resource.store.raw.i32({{.*}}, i1 %active.sideeffect)
; CHECK: Inner.latch:
; CHECK-NEXT: call i1 @feme.cpu.mask.any(i1 %active.live)
target triple = "dxil-unknown-shadermodel6.5-hull"

define void @HS.patchconstant(ptr %resource_heap, i32 %resource_heap_count, i1 %done) {
entry:
  br label %Outer

Outer:
  %p = call i1 @feme.cpu.ray.query.proceed(i1 true)
  br i1 %p, label %Inner, label %Outer.latch

Inner:
  call void @feme.cpu.resource.store.raw.i32(ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 0, i32 1, i1 true)
  br label %Inner.latch

Inner.latch:
  br i1 %done, label %Outer.latch, label %Inner.backedge

Inner.backedge:
  br label %Inner

Outer.latch:
  br i1 %done, label %exit, label %Outer.backedge

Outer.backedge:
  br label %Outer

exit:
  ret void
}

declare i1 @feme.cpu.ray.query.proceed(i1)
declare void @feme.cpu.resource.store.raw.i32(ptr, i32, i32, i64, i32, i1)
