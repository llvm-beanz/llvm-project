; RUN: feme-opt --llvm -passes=feme-cpu-spirv-ray-raising -S %s | FileCheck %s

; Incoming storage is owned by someone else: the shader record sits inside an
; application-built SBT (a scalar-layout block only guarantees scalar
; alignment), and the payload is the caller's own storage. So every access
; reached through feme.ray.incoming -- directly, through GEPs, phis and
; selects, and through memory intrinsics -- is relaxed to byte alignment.
; Local storage (the alloca) keeps its alignment.

; CHECK-LABEL: define void @main(
; CHECK: [[REC:%.*]] = call ptr @feme.ray.incoming(i32 2)
; CHECK: [[P:%.*]] = getelementptr inbounds i8, ptr [[REC]], i32 68
; CHECK: load <4 x float>, ptr [[P]], align 1
; CHECK: [[SEL:%.*]] = select i1 %c, ptr [[P]], ptr [[REC]]
; CHECK: load <3 x float>, ptr [[SEL]], align 1
; CHECK: call void @llvm.memcpy.p0.p0.i64(ptr align 16 %{{.*}}, ptr align 1 [[REC]], i64 32, i1 false)
; CHECK: store <4 x float> %{{.*}}, ptr %{{.*}}, align 1

@feme.spv.ray.var.shader_record = private global [64 x i8] undef
@feme.spv.ray.var.incoming_payload = private global <4 x float> undef

define void @main(i1 %c) #0 {
  %tmp = alloca [32 x i8], align 16
  %p = getelementptr inbounds i8, ptr @feme.spv.ray.var.shader_record, i32 68
  %v = load <4 x float>, ptr %p, align 16
  %s = select i1 %c, ptr %p, ptr @feme.spv.ray.var.shader_record
  %w = load <3 x float>, ptr %s, align 16
  call void @llvm.memcpy.p0.p0.i64(ptr align 16 %tmp, ptr align 16 @feme.spv.ray.var.shader_record, i64 32, i1 false)
  store <4 x float> %v, ptr @feme.spv.ray.var.incoming_payload, align 16
  ret void
}

declare void @llvm.memcpy.p0.p0.i64(ptr, ptr, i64, i1)

attributes #0 = { "feme.entry.name"="main" "feme.shader.stage"="closesthit" "hlsl.shader"="closesthit" }