; RUN: feme-opt --llvm -passes=feme-dxil-raise-ops,verify -S %s | FileCheck %s

; Covers feme::dxil::OpRaisingPass's raising of the Shader Model 6.8
; `BarrierByMemoryType` (244), `BarrierByMemoryHandle` (245), `SampleCmpGrad`
; (254) and `SampleCmpBias` (255) operations (raiseBarrierByMemoryCall and
; raiseSampleCmpBiasOrGrad in OpRaising.cpp). See "W6 SM 6.8" in
; feme/docs/WARPRoadmap.md.

%dx.types.Handle = type { ptr }
%dx.types.ResRet.f32 = type { float, float, float, float, i32 }

; Memory types (UAV 1, groupshared 2, node 4 and 8) pick the device, group or
; all-memory barrier; only the GroupSync semantic (bit 0) synchronizes. A
; barrier naming neither memory nor sync does nothing.
; CHECK-LABEL: define void @barriers(
; CHECK-NEXT: call void @llvm.dx.device.memory.barrier()
; CHECK-NEXT: call void @llvm.dx.group.memory.barrier.with.group.sync()
; CHECK-NEXT: call void @llvm.dx.all.memory.barrier.with.group.sync()
; CHECK-NEXT: call void @llvm.dx.device.memory.barrier.with.group.sync()
; CHECK-NEXT: call void @llvm.dx.group.memory.barrier()
; CHECK-NEXT: call void @llvm.dx.group.memory.barrier.with.group.sync()
; CHECK-NEXT: ret void
define void @barriers() {
  call void @dx.op.barrierByMemoryType(i32 244, i32 1, i32 4)
  call void @dx.op.barrierByMemoryType(i32 244, i32 2, i32 3)
  call void @dx.op.barrierByMemoryType(i32 244, i32 15, i32 1)
  call void @dx.op.barrierByMemoryType(i32 244, i32 12, i32 5)
  call void @dx.op.barrierByMemoryType(i32 244, i32 2, i32 2)
  call void @dx.op.barrierByMemoryType(i32 244, i32 0, i32 1)
  call void @dx.op.barrierByMemoryType(i32 244, i32 0, i32 4)
  ret void
}

; A handle barrier orders device memory and drops the now-unused handle.
; CHECK-LABEL: define void @handle_barrier(
; CHECK-NEXT: call void @llvm.dx.device.memory.barrier.with.group.sync()
; CHECK-NEXT: call void @llvm.dx.device.memory.barrier()
; CHECK-NEXT: ret void
define void @handle_barrier(target("dx.RawBuffer", i8, 1, 0) %b) {
  %h = call %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.RawBuffer_i8_1_0t(target("dx.RawBuffer", i8, 1, 0) %b)
  call void @dx.op.barrierByMemoryHandle(i32 245, %dx.types.Handle %h, i32 5)
  %h2 = call %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.RawBuffer_i8_1_0t(target("dx.RawBuffer", i8, 1, 0) %b)
  call void @dx.op.barrierByMemoryHandle(i32 245, %dx.types.Handle %h2, i32 4)
  ret void
}

; A non-constant semantic is left for the unsupported-operation diagnostic.
; CHECK-LABEL: define void @barrier_dynamic(
; CHECK: call void @dx.op.barrierByMemoryType(i32 244, i32 1, i32 %s)
define void @barrier_dynamic(i32 %s) {
  call void @dx.op.barrierByMemoryType(i32 244, i32 1, i32 %s)
  ret void
}

; SampleCmpBias keeps its reference, offset, bias and clamp.
; CHECK-LABEL: define float @sample_cmp_bias(
; CHECK: call float @"feme.dx.resource.samplecmpbias.{{.*}}"(target("dx.Texture", float, 0, 0, 0, 2) %t, target("dx.Sampler", 1) %s, <2 x float> {{%.*}}, float %ref, <2 x i32> <i32 1, i32 -1>, float %bias, float %clamp)
; CHECK-NOT: @dx.op.sampleCmpBias
define float @sample_cmp_bias(target("dx.Texture", float, 0, 0, 0, 2) %t, target("dx.Sampler", 1) %s, float %u, float %v, float %ref, float %bias, float %clamp) {
  %th = call %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.Texture_f32_0_0_0_2t(target("dx.Texture", float, 0, 0, 0, 2) %t)
  %sh = call %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.Sampler_1t(target("dx.Sampler", 1) %s)
  %r = call %dx.types.ResRet.f32 @dx.op.sampleCmpBias.f32(i32 255, %dx.types.Handle %th, %dx.types.Handle %sh, float %u, float %v, float undef, float undef, i32 1, i32 -1, i32 undef, float %ref, float %bias, float %clamp)
  %value = extractvalue %dx.types.ResRet.f32 %r, 0
  ret float %value
}

; SampleCmpGrad packs its gradients to the texture's two dimensions; an undef
; clamp stays undef ("no clamp").
; CHECK-LABEL: define float @sample_cmp_grad(
; CHECK: [[X0:%.*]] = insertelement <2 x float> poison, float %dx0, i32 0
; CHECK: [[X1:%.*]] = insertelement <2 x float> [[X0]], float %dx1, i32 1
; CHECK: [[Y0:%.*]] = insertelement <2 x float> poison, float %dy0, i32 0
; CHECK: [[Y1:%.*]] = insertelement <2 x float> [[Y0]], float %dy1, i32 1
; CHECK: call float @"feme.dx.resource.samplecmpgrad.{{.*}}"(target("dx.Texture", float, 0, 0, 0, 2) %t, target("dx.Sampler", 1) %s, <2 x float> {{%.*}}, float %ref, <2 x i32> zeroinitializer, <2 x float> [[X1]], <2 x float> [[Y1]], float undef)
; CHECK-NOT: @dx.op.sampleCmpGrad
define float @sample_cmp_grad(target("dx.Texture", float, 0, 0, 0, 2) %t, target("dx.Sampler", 1) %s, float %u, float %v, float %ref, float %dx0, float %dx1, float %dy0, float %dy1) {
  %th = call %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.Texture_f32_0_0_0_2t(target("dx.Texture", float, 0, 0, 0, 2) %t)
  %sh = call %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.Sampler_1t(target("dx.Sampler", 1) %s)
  %r = call %dx.types.ResRet.f32 @dx.op.sampleCmpGrad.f32(i32 254, %dx.types.Handle %th, %dx.types.Handle %sh, float %u, float %v, float undef, float undef, i32 0, i32 0, i32 undef, float %ref, float %dx0, float %dx1, float undef, float %dy0, float %dy1, float undef, float undef)
  %value = extractvalue %dx.types.ResRet.f32 %r, 0
  ret float %value
}

; A gradient component beyond the texture's dimensions must be undef or zero.
; CHECK-LABEL: define float @sample_cmp_grad_extra(
; CHECK: call %dx.types.ResRet.f32 @dx.op.sampleCmpGrad.f32(i32 254,
define float @sample_cmp_grad_extra(target("dx.Texture", float, 0, 0, 0, 2) %t, target("dx.Sampler", 1) %s, float %u, float %v, float %ref, float %g) {
  %th = call %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.Texture_f32_0_0_0_2t(target("dx.Texture", float, 0, 0, 0, 2) %t)
  %sh = call %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.Sampler_1t(target("dx.Sampler", 1) %s)
  %r = call %dx.types.ResRet.f32 @dx.op.sampleCmpGrad.f32(i32 254, %dx.types.Handle %th, %dx.types.Handle %sh, float %u, float %v, float undef, float undef, i32 0, i32 0, i32 undef, float %ref, float %g, float %g, float %g, float %g, float %g, float undef, float undef)
  %value = extractvalue %dx.types.ResRet.f32 %r, 0
  ret float %value
}

declare void @dx.op.barrierByMemoryType(i32, i32, i32)
declare void @dx.op.barrierByMemoryHandle(i32, %dx.types.Handle, i32)
declare %dx.types.ResRet.f32 @dx.op.sampleCmpBias.f32(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, float, i32, i32, i32, float, float, float)
declare %dx.types.ResRet.f32 @dx.op.sampleCmpGrad.f32(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, float, i32, i32, i32, float, float, float, float, float, float, float, float)
declare %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.RawBuffer_i8_1_0t(target("dx.RawBuffer", i8, 1, 0))
declare %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.Texture_f32_0_0_0_2t(target("dx.Texture", float, 0, 0, 0, 2))
declare %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.Sampler_1t(target("dx.Sampler", 1))