; RUN: feme-opt --llvm -passes=feme-dxil-raise-ops-residency,verify -S %s | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-dxil-raise-ops -S %s | FileCheck %s --check-prefix=CONST

; With residency tracking, a `ResRet` status read becomes a
; `feme.residency.status` marker on the raised access's result, which CPU
; resource lowering resolves to the tile residency of the texels or bytes the
; access touches. Without it, the status is a constant fully-mapped value.

target datalayout = "e-m:e-p:32:32-i1:32-i8:8-i16:16-i32:32-i64:64-f16:16-f32:32-f64:64-n8:16:32:64"
target triple = "dxil-pc-shadermodel6.6-compute"

%dx.types.Handle = type { ptr }
%dx.types.ResourceProperties = type { i32, i32 }
%dx.types.ResRet.f32 = type { float, float, float, float, i32 }
%dx.types.ResRet.i32 = type { i32, i32, i32, i32, i32 }

; CHECK-LABEL: define i1 @sample_status(
; CHECK: [[RES:%.*]] = call <4 x float> @llvm.dx.resource.sample
; CHECK: [[S:%.*]] = call i32 (...) @feme.residency.status(<4 x float> [[RES]])
; CHECK: [[M:%.*]] = icmp ne i32 [[S]], 0
; CHECK: ret i1 [[M]]
; CONST-LABEL: define i1 @sample_status(
; CONST: ret i1 true
define i1 @sample_status(i32 %idx, i32 %sampidx, float %u, float %v, ptr %out) {
  %tex1 = call %dx.types.Handle @dx.op.createHandleFromHeap(i32 218, i32 %idx, i1 false, i1 false)
  %tex2 = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %tex1, %dx.types.ResourceProperties { i32 2, i32 1033 })
  %samp1 = call %dx.types.Handle @dx.op.createHandleFromHeap(i32 218, i32 %sampidx, i1 true, i1 false)
  %samp2 = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %samp1, %dx.types.ResourceProperties { i32 14, i32 0 })
  %r = call %dx.types.ResRet.f32 @dx.op.sample.f32(i32 60, %dx.types.Handle %tex2, %dx.types.Handle %samp2, float %u, float %v, float poison, float poison, i32 0, i32 0, i32 poison, float poison)
  %r0 = extractvalue %dx.types.ResRet.f32 %r, 0
  store float %r0, ptr %out
  %status = extractvalue %dx.types.ResRet.f32 %r, 4
  %mapped = call i1 @dx.op.checkAccessFullyMapped.i32(i32 71, i32 %status)
  ret i1 %mapped
}

; The raw status value itself is also available to the shader.
; CHECK-LABEL: define i32 @typed_buffer_status(
; CHECK: [[LOAD:%.*]] = call { float, i1 } @llvm.dx.resource.load.typedbuffer
; CHECK: [[V:%.*]] = extractvalue { float, i1 } [[LOAD]], 0
; CHECK: [[S:%.*]] = call i32 (...) @feme.residency.status(float [[V]])
; CHECK: ret i32 [[S]]
; CONST-LABEL: define i32 @typed_buffer_status(
; CONST: ret i32 1
define i32 @typed_buffer_status(i32 %idx, i32 %elem, ptr %out) {
  %h1 = call %dx.types.Handle @dx.op.createHandleFromHeap(i32 218, i32 %idx, i1 false, i1 false)
  %h2 = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %h1, %dx.types.ResourceProperties { i32 10, i32 265 })
  %v = call %dx.types.ResRet.f32 @dx.op.bufferLoad.f32(i32 68, %dx.types.Handle %h2, i32 %elem, i32 undef)
  %v0 = extractvalue %dx.types.ResRet.f32 %v, 0
  store float %v0, ptr %out
  %status = extractvalue %dx.types.ResRet.f32 %v, 4
  ret i32 %status
}

; A load whose only use is its status still raises, as a one-component load.
; CHECK-LABEL: define i1 @raw_status_only(
; CHECK: [[LOAD:%.*]] = call { i32, i1 } @llvm.dx.resource.load.rawbuffer
; CHECK: [[V:%.*]] = extractvalue { i32, i1 } [[LOAD]], 0
; CHECK: [[S:%.*]] = call i32 (...) @feme.residency.status(i32 [[V]])
; CHECK-NOT: @dx.op.
define i1 @raw_status_only(i32 %idx, i32 %offset) {
  %h1 = call %dx.types.Handle @dx.op.createHandleFromHeap(i32 218, i32 %idx, i1 false, i1 false)
  %h2 = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %h1, %dx.types.ResourceProperties { i32 11, i32 0 })
  %v = call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, %dx.types.Handle %h2, i32 %offset, i32 poison, i8 1, i32 4)
  %status = extractvalue %dx.types.ResRet.i32 %v, 4
  %mapped = call i1 @dx.op.checkAccessFullyMapped.i32(i32 71, i32 %status)
  ret i1 %mapped
}

; CHECK: declare i32 @feme.residency.status(...) #[[ATTRS:[0-9]+]]
; CHECK-NOT: feme.dx.resret.status
; CHECK: attributes #[[ATTRS]] = { nounwind willreturn memory(none) }

declare %dx.types.Handle @dx.op.createHandleFromHeap(i32, i32, i1, i1)
declare %dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties)
declare %dx.types.ResRet.f32 @dx.op.sample.f32(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, float, i32, i32, i32, float)
declare %dx.types.ResRet.f32 @dx.op.bufferLoad.f32(i32, %dx.types.Handle, i32, i32)
declare %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32, %dx.types.Handle, i32, i32, i8, i32)
declare i1 @dx.op.checkAccessFullyMapped.i32(i32, i32)
