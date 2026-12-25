; RUN: feme-opt --llvm -passes=feme-cpu-ray-lowering -S %s | FileCheck %s

; An any-hit shader whose every path ends in IgnoreHit is noreturn in DXIL.
; Lowering IgnoreHit to a status store and `ret void` must drop the
; attribute, or callers treat the return as unreachable.

; CHECK: define void @AnyHit(ptr %ray_args) #[[ATTR:[0-9]+]]
; CHECK: store i32 1, ptr
; CHECK-NEXT: ret void
; CHECK: attributes #[[ATTR]] = { nounwind "feme.shader.stage"="anyhit" }
define void @AnyHit() #0 {
  call void @feme.ray.ignore_hit()
  unreachable
}

declare void @feme.ray.ignore_hit() #1

attributes #0 = { noreturn nounwind "feme.shader.stage"="anyhit" }
attributes #1 = { noreturn nounwind }
