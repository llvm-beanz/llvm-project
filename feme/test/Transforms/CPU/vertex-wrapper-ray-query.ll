; RUN: feme-opt --llvm -passes=feme-cpu-ray-lowering,feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-vertex -feme-cpu-wave-size=4 -S %s | FileCheck %s

; Inline ray queries in a graphics stage: `feme::cpu::RayLoweringPass` gives
; the vertex body a leading `ray_context` parameter, and the vertex wrapper
; fills it from `FemeShaderResources::RayContext` (field 12, byte offset 96),
; which the runtime points at the draw's `FemeRayContext`.

; CHECK-LABEL: define internal void @vs_main(ptr %ray_context,
; CHECK: call void %{{[^(]+}}(ptr %ray_context,
; CHECK-LABEL: define void @feme_cpu_entry_vs_main(ptr %args) {
; CHECK: %[[RESPTR:[0-9]+]] = getelementptr inbounds nuw i8, ptr %args, i64 16
; CHECK-NEXT: %[[RES:[0-9]+]] = load ptr, ptr %[[RESPTR]]
; CHECK: %[[CTXPTR:[0-9]+]] = getelementptr inbounds nuw i8, ptr %[[RES]], i64 96
; CHECK-NEXT: %[[CTX:[0-9]+]] = load ptr, ptr %[[CTXPTR]]
; CHECK: call void @vs_main(ptr %[[CTX]],
define void @vs_main() #0 !feme.signature !0 {
  %q = call i32 @feme.ray.query.allocate(i32 0)
  call void @feme.ray.query.trace_inline(i32 %q, i64 4096, i32 0, i32 255, float 0.0, float 0.0, float 0.0, float 0.0, float 0.0, float 0.0, float 1.0, float 100.0)
  %p = call i1 @feme.ray.query.proceed(i32 %q)
  %t = call i32 @feme.ray.query.get.i32(i32 %q, i32 0, i32 1)
  %f = uitofp i32 %t to float
  call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %f, i32 0)
  ret void
}
declare i32 @feme.ray.query.allocate(i32)
declare void @feme.ray.query.trace_inline(i32, i64, i32, i32, float, float, float, float, float, float, float, float)
declare i1 @feme.ray.query.proceed(i32)
declare i32 @feme.ray.query.get.i32(i32, i32, i32)
declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
attributes #0 = { "feme.shader.stage"="vertex" "feme.cpu.wavesize"="4" }
!0 = !{[224 x i8] c"\09\00\00\00\02\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\20\00\00\00\00\00\00\00\01\00\00\00\01\00\00\00\01\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\01\00\00\00\01\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\20\00\00\00\00\00\00\00\01\00\00\00\01\00\00\00\01\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00"}
