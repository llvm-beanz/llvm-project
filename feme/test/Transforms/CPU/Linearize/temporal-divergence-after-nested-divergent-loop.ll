; RUN: feme-opt --llvm -passes=feme-cpu-linearize -S %s | FileCheck %s

; A flag carried around a divergent loop (an inline ray query's
; `while (rayQueryProceedEXT(q)) found = true;`) is uniform at its definition
; but divergent at a use after the loop exits (temporal divergence). Nested
; in an enclosing loop, the branch on it was kept as a real branch, leaving
; SIMDize with a divergent branch to widen.

; CHECK-LABEL: define void @main(
; CHECK:       %found.frozen = select i1 %active.next.live, i1 true, i1 %found
; CHECK-NOT:   br i1 %found,
; CHECK:       %live.t = and i1 {{.*}}, %found
; CHECK:       %resource.active = select i1 true, i1 %live.t, i1 false
; CHECK:       call float @feme.cpu.ray.query.get.f32(ptr %ctx, ptr %st, i32 0, i32 17, i32 0, i1 %resource.active)

define void @main(i1 %done, ptr %ctx, ptr %st) #0 {
entry:
  br label %outer

outer:
  br label %inner

inner:
  %found = phi i1 [ false, %outer ], [ true, %inner ]
  %more = call i1 @feme.cpu.ray.query.proceed(ptr %ctx, ptr %st, i32 0, i1 true)
  br i1 %more, label %inner, label %after

after:
  br i1 %found, label %then, label %join

then:
  %v = call float @feme.cpu.ray.query.get.f32(ptr %ctx, ptr %st, i32 0, i32 17, i32 0, i1 true)
  br label %join

join:
  br i1 %done, label %exit, label %latch

latch:
  br label %outer

exit:
  ret void
}

declare i1 @feme.cpu.ray.query.proceed(ptr, ptr, i32, i1)
declare float @feme.cpu.ray.query.get.f32(ptr, ptr, i32, i32, i32, i1)

attributes #0 = { "feme.shader.stage"="domain" }
