; RUN: feme-opt --llvm -passes=feme-cpu-lower-resources,verify -S %s | FileCheck %s

; Shader Model 6.8 resource lowering by feme-cpu-lower-resources: SampleCmpBias
; samples with the implicit LOD plus its bias, SampleCmpGrad with its explicit
; derivatives, and both apply their MinLOD clamp (an undef clamp is none).
; See "W6 SM 6.8" in feme/docs/WARPRoadmap.md.

; CHECK-LABEL: define float @cmp_bias(
; CHECK: call float @feme.cpu.image.samplecmp.2d.f32(
; CHECK-SAME: float 0.000000e+00, i1 false, float %ref, float %bias, i32 0, i32 0, float %clamp, i1 true)
; CHECK-NOT: @"feme.dx.resource.samplecmpbias
; CHECK-LABEL: define float @cmp_grad(
; CHECK: [[DUDX:%.*]] = extractelement <2 x float> %ddx, i64 0
; CHECK: [[DUDY:%.*]] = extractelement <2 x float> %ddy, i64 0
; CHECK: [[DVDX:%.*]] = extractelement <2 x float> %ddx, i64 1
; CHECK: [[DVDY:%.*]] = extractelement <2 x float> %ddy, i64 1
; CHECK: call float @feme.cpu.image.samplecmp.2d.f32(
; CHECK-SAME: float [[DUDX]], float [[DUDY]], float [[DVDX]], float [[DVDY]], float 0.000000e+00, i1 false, float %ref, float 0.000000e+00, i32 0, i32 0, float -inf, i1 true)
; CHECK-NOT: @"feme.dx.resource.samplecmpgrad
define float @cmp_bias(<2 x float> %coord, float %ref, float %bias, float %clamp) #0 {
  %t = call target("dx.Texture", float, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_2t(i32 0)
  %s = call target("dx.Sampler", 1) @llvm.dx.resource.handlefromheap.tdx.Sampler_1t(i32 0)
  %r = call float @"feme.dx.resource.samplecmpbias.x"(target("dx.Texture", float, 0, 0, 0, 2) %t, target("dx.Sampler", 1) %s, <2 x float> %coord, float %ref, <2 x i32> zeroinitializer, float %bias, float %clamp)
  ret float %r
}
define float @cmp_grad(<2 x float> %coord, float %ref, <2 x float> %ddx, <2 x float> %ddy) #1 {
  %t = call target("dx.Texture", float, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_2t(i32 0)
  %s = call target("dx.Sampler", 1) @llvm.dx.resource.handlefromheap.tdx.Sampler_1t(i32 0)
  %r = call float @"feme.dx.resource.samplecmpgrad.x"(target("dx.Texture", float, 0, 0, 0, 2) %t, target("dx.Sampler", 1) %s, <2 x float> %coord, float %ref, <2 x i32> zeroinitializer, <2 x float> %ddx, <2 x float> %ddy, float undef)
  ret float %r
}
declare target("dx.Texture", float, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_2t(i32)
declare target("dx.Sampler", 1) @llvm.dx.resource.handlefromheap.tdx.Sampler_1t(i32)
declare float @"feme.dx.resource.samplecmpbias.x"(target("dx.Texture", float, 0, 0, 0, 2), target("dx.Sampler", 1), <2 x float>, float, <2 x i32>, float, float)
declare float @"feme.dx.resource.samplecmpgrad.x"(target("dx.Texture", float, 0, 0, 0, 2), target("dx.Sampler", 1), <2 x float>, float, <2 x i32>, <2 x float>, <2 x float>, float)
attributes #0 = { "feme.shader.stage"="fragment" }
attributes #1 = { "feme.shader.stage"="compute" }