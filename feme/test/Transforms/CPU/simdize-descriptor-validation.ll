; RUN: feme-opt --llvm -passes=feme-cpu-simdize,verify -feme-cpu-wave-size=4 -S %s | FileCheck %s --check-prefix=SIMD
; RUN: feme-opt --llvm -passes=feme-cpu-simdize,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=4 -S %s | FileCheck %s --check-prefix=WRAP

; A uniform, unmasked metadata query still validates each active lane.
; EntryWrapper must reuse the guard argument already consumed by SIMDize.

; SIMD-LABEL: define void @main(
; SIMD-SAME: ptr %wave_execution_guard)
; SIMD-COUNT-4: call i1 @feme.cpu.descriptor.validate(ptr %wave_execution_guard, i32 0, i32 %image_heap_count, i32 1, i1
; SIMD-LABEL: define internal i1 @feme.cpu.descriptor.validate(
; SIMD: icmp uge i32
; SIMD: br i1 {{.*}}, label %done, label %check
; SIMD: check:
; SIMD: getelementptr
; SIMD-NEXT: {{.*}}load ptr
; SIMD: invoke:
; SIMD: call i32
; SIMD: failure:
; SIMD: call void
; SIMD: ret i1 false

; WRAP-LABEL: define internal void @main(
; WRAP-SAME: ptr %wave_execution_guard)
; WRAP: call i1 @feme.cpu.descriptor.validate(ptr %wave_execution_guard,
; WRAP-LABEL: define void @feme_cpu_entry_main(
; WRAP: call void @main(

define void @main(ptr %resource_heap, i32 %resource_heap_count,
    ptr %sampler_heap, i32 %sampler_heap_count,
    ptr %root_constants, i32 %root_constant_size,
    ptr %image_heap, i32 %image_heap_count) #0 {
  %levels = call i32 @feme.cpu.image.querylevels.i32(
    ptr %image_heap, i32 %image_heap_count, i32 0)
  call void @feme.cpu.resource.store.raw.i32(
    ptr %resource_heap, i32 %resource_heap_count,
    i32 0, i64 0, i32 %levels, i1 true)
  ret void
}

declare i32 @feme.cpu.image.querylevels.i32(ptr, i32, i32)
declare void @feme.cpu.resource.store.raw.i32(ptr, i32, i32, i64, i32, i1)
attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="5,1,1" }
!llvm.module.flags = !{!0}
!0 = !{i32 2, !"feme.cpu.cooperative_execution", i32 1}
