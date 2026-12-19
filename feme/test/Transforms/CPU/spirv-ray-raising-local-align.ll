; RUN: feme-opt --llvm -passes=feme-cpu-spirv-ray-raising -S %s | FileCheck %s

; A private variable becomes a local alloca. Its explicit-layout block type is
; a packed struct (preferred alignment 1), but the import keeps each member's
; natural vector alignment, so the alloca must be aligned for the strictest
; access reaching it (the vec4 at offset 16), or the zeroing store before
; executeCallable faults. Reduced from dEQP-VK.ray_query.multiple_ray_queries.
; call_shader.

; CHECK-LABEL: define void @main(
; CHECK: %callable = alloca <{ i32, [12 x i8], <4 x float> }>, align 16
; CHECK: store <4 x float> zeroinitializer, ptr %{{.*}}, align 16

@callable = internal global <{ i32, [12 x i8], <4 x float> }> undef, align 8

define void @main() #0 {
  store i32 0, ptr @callable, align 4
  %v = getelementptr inbounds i8, ptr @callable, i64 16
  store <4 x float> zeroinitializer, ptr %v, align 16
  call void @feme.spv.ray.op.4446.0(i32 0, ptr @callable)
  ret void
}

declare void @feme.spv.ray.op.4446.0(i32, ptr)

attributes #0 = { "feme.entry.name"="main" "feme.shader.stage"="raygeneration" "hlsl.shader"="raygeneration" }
