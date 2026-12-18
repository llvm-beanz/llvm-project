; RUN: split-file %s %t
; RUN: not feme-opt --llvm -passes=feme-cpu-spirv-ray-raising -S %t/nonconst-intersection.ll -o /dev/null 2>&1 | FileCheck %s --check-prefix=NONCONST
; RUN: not feme-opt --llvm -passes=feme-cpu-spirv-ray-raising -S %t/builtin-in-compute.ll -o /dev/null 2>&1 | FileCheck %s --check-prefix=BUILTIN
; RUN: not feme-opt --llvm -passes=feme-cpu-spirv-ray-raising -S %t/incoming-in-compute.ll -o /dev/null 2>&1 | FileCheck %s --check-prefix=INCOMING
; RUN: not feme-opt --llvm -passes=feme-cpu-spirv-ray-raising -S %t/unknown-opcode.ll -o /dev/null 2>&1 | FileCheck %s --check-prefix=OPCODE

; feme-cpu-spirv-ray-raising diagnoses SPIR-V ray-tracing constructs it cannot
; map onto the canonical feme.ray.* contract instead of miscompiling them.

; NONCONST: feme-cpu-spirv-ray-raising: ray-query opcode 6018 needs a constant intersection operand
; BUILTIN: feme-cpu-spirv-ray-raising: ray built-in 5326 used outside a ray-tracing stage
; INCOMING: feme-cpu-spirv-ray-raising: ray-tracing storage used outside a ray-tracing stage
; OPCODE: feme-cpu-spirv-ray-raising: unsupported ray-query opcode 4999

;--- nonconst-intersection.ll
@rq = private global i32 undef

declare float @feme.spv.ray.op.6018.0(ptr, i32)

define void @main(i32 %c) #0 {
  %t = call float @feme.spv.ray.op.6018.0(ptr @rq, i32 %c)
  ret void
}

attributes #0 = { "feme.entry.name"="main" "feme.shader.stage"="compute" "hlsl.numthreads"="1,1,1" "hlsl.shader"="compute" }

;--- builtin-in-compute.ll
@feme.spv.ray.builtin.5326 = private global float undef
@out = global float 0.0

define void @main() #0 {
  %t = load float, ptr @feme.spv.ray.builtin.5326
  store float %t, ptr @out
  ret void
}

attributes #0 = { "feme.entry.name"="main" "feme.shader.stage"="compute" "hlsl.numthreads"="1,1,1" "hlsl.shader"="compute" }

;--- incoming-in-compute.ll
@feme.spv.ray.var.incoming_payload = private global <4 x float> undef

define void @main() #0 {
  store <4 x float> zeroinitializer, ptr @feme.spv.ray.var.incoming_payload
  ret void
}

attributes #0 = { "feme.entry.name"="main" "feme.shader.stage"="compute" "hlsl.numthreads"="1,1,1" "hlsl.shader"="compute" }

;--- unknown-opcode.ll
@rq = private global i32 undef

declare i32 @feme.spv.ray.op.4999.0(ptr)

define void @main() #0 {
  %t = call i32 @feme.spv.ray.op.4999.0(ptr @rq)
  ret void
}

attributes #0 = { "feme.entry.name"="main" "feme.shader.stage"="compute" "hlsl.numthreads"="1,1,1" "hlsl.shader"="compute" }