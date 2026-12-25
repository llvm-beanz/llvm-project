; RUN: feme-opt --llvm -passes=feme-cpu-linearize -S %s | FileCheck %s --check-prefix=LIN
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,verify -feme-cpu-wave-size=4 -S %s | FileCheck %s --check-prefix=SIMD

; A mask-less image query inside a branch Linearize flattens must only have
; its descriptor validated for the lanes that reach it: D3D GPU-based
; validation guards a destroyed Texture2DMS's GetDimensions this way.

; LIN-LABEL: define void @main(
; LIN: call i32 @feme.cpu.image.querysamples.i32(ptr %image_heap, i32 %image_heap_count, i32 %tid) [ "feme.divergence.mask"(i1 %{{.*}}) ]

; SIMD-LABEL: define void @main(
; SIMD: %image.divergence.masked = and <4 x i1> %wave_entry_mask, %live.t.wide
; SIMD-COUNT-4: call i1 @feme.cpu.descriptor.validate(ptr %wave_execution_guard, i32 %lane.image.arg{{[0-9]*}}, i32 %image_heap_count, i32 1, i1 %lane.mask
; SIMD-NOT: "feme.divergence.mask"
; SIMD-LABEL: define internal i1 @feme.cpu.descriptor.validate(

define void @main(ptr %resource_heap, i32 %resource_heap_count,
    ptr %sampler_heap, i32 %sampler_heap_count,
    ptr %root_constants, i32 %root_constant_size,
    ptr %image_heap, i32 %image_heap_count) #0 {
entry:
  %tid = call i32 @llvm.dx.thread.id(i32 0)
  %guard = icmp ult i32 %tid, 2
  br i1 %guard, label %then, label %merge

then:
  %samples = call i32 @feme.cpu.image.querysamples.i32(
    ptr %image_heap, i32 %image_heap_count, i32 %tid)
  br label %merge

merge:
  %result = phi i32 [ %samples, %then ], [ 0, %entry ]
  %offset32 = mul i32 %tid, 4
  %offset = zext i32 %offset32 to i64
  call void @feme.cpu.resource.store.raw.i32(
    ptr %resource_heap, i32 %resource_heap_count,
    i32 0, i64 %offset, i32 %result, i1 true)
  ret void
}

declare i32 @llvm.dx.thread.id(i32)
declare i32 @feme.cpu.image.querysamples.i32(ptr, i32, i32)
declare void @feme.cpu.resource.store.raw.i32(ptr, i32, i32, i64, i32, i1)

attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }

!llvm.module.flags = !{!0}
!0 = !{i32 1, !"feme.cpu.cooperative_execution", i32 1}
