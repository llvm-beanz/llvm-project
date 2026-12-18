; RUN: feme-opt --llvm -passes=feme-cpu-lower-resources,verify -S %s | FileCheck %s

; Shader Model 6.6 gives compute, mesh and amplification shaders implicit
; derivatives, so `SampleBias` and `CalculateLevelOfDetail` lower there as in
; pixel shaders once the entry's `feme.dxil.shader_model` (see
; MetadataRaising.cpp) is at least 6.6. Earlier models stay unlowered for the
; unsupported-operation diagnostic. See "W6 SM 6.6" in
; feme/docs/WARPRoadmap.md.

; Functions print in lowering order, the unlowered one first.
; CHECK-LABEL: define float @bias_cs65(
; CHECK: call float @llvm.dx.resource.samplebias.f32
; CHECK-NOT: @feme.cpu.image.sample

; CHECK-LABEL: define float @bias_cs66(
; CHECK: [[U:%.*]] = extractelement <2 x float> %coord, i64 0
; CHECK: call float @feme.stage.derivative.x.coarse.f32(float [[U]])
; CHECK: call <4 x float> @feme.cpu.image.sample.2d.v4f32(
; CHECK-SAME: i1 false, float -1.000000e+00,
; CHECK-NOT: @llvm.dx.resource.samplebias
define float @bias_cs66(<2 x float> %coord) #0 {
  %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_2t(i32 0)
  %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
  %r = call float @llvm.dx.resource.samplebias.f32.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2) %t, target("dx.Sampler", 0) %s, <2 x float> %coord, float -1.0, <2 x i32> zeroinitializer)
  ret float %r
}

; CHECK-LABEL: define float @bias_ms66(
; CHECK: call <4 x float> @feme.cpu.image.sample.2d.v4f32(
; CHECK-NOT: @llvm.dx.resource.samplebias
define float @bias_ms66(<2 x float> %coord) #1 {
  %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_2t(i32 0)
  %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
  %r = call float @llvm.dx.resource.samplebias.f32.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2) %t, target("dx.Sampler", 0) %s, <2 x float> %coord, float -1.0, <2 x i32> zeroinitializer)
  ret float %r
}

define float @bias_cs65(<2 x float> %coord) #2 {
  %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_2t(i32 0)
  %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
  %r = call float @llvm.dx.resource.samplebias.f32.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2) %t, target("dx.Sampler", 0) %s, <2 x float> %coord, float -1.0, <2 x i32> zeroinitializer)
  ret float %r
}

; CalculateLevelOfDetail is the first (clamped) lane of the LOD query.
; CHECK-LABEL: define float @lod_cs66(
; CHECK: [[DX:%.*]] = call float @feme.stage.derivative.x.coarse.f32(
; CHECK: [[Q:%.*]] = call <2 x float> @feme.cpu.image.querylod.2d.v2f32(
; CHECK-SAME: float [[DX]],
; CHECK: %r = extractelement <2 x float> [[Q]], i64 0
define float @lod_cs66(<2 x float> %coord) #0 {
  %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_2t(i32 0)
  %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
  %r = call float @llvm.dx.resource.calculate.lod.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32(target("dx.Texture", <4 x float>, 0, 0, 0, 2) %t, target("dx.Sampler", 0) %s, <2 x float> %coord)
  ret float %r
}

; CalculateLevelOfDetailUnclamped is the second.
; CHECK-LABEL: define float @lod_unclamped_ps(
; CHECK: [[Q:%.*]] = call <2 x float> @feme.cpu.image.querylod.2d.v2f32(
; CHECK: %r = extractelement <2 x float> [[Q]], i64 1
define float @lod_unclamped_ps(<2 x float> %coord) #3 {
  %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_2t(i32 0)
  %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
  %r = call float @llvm.dx.resource.calculate.lod.unclamped.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32(target("dx.Texture", <4 x float>, 0, 0, 0, 2) %t, target("dx.Sampler", 0) %s, <2 x float> %coord)
  ret float %r
}

declare target("dx.Texture", <4 x float>, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_2t(i32)
declare target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32)
declare float @llvm.dx.resource.samplebias.f32.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2), target("dx.Sampler", 0), <2 x float>, float, <2 x i32>)
declare float @llvm.dx.resource.calculate.lod.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32(target("dx.Texture", <4 x float>, 0, 0, 0, 2), target("dx.Sampler", 0), <2 x float>)
declare float @llvm.dx.resource.calculate.lod.unclamped.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32(target("dx.Texture", <4 x float>, 0, 0, 0, 2), target("dx.Sampler", 0), <2 x float>)
attributes #0 = { "feme.shader.stage"="compute" "feme.dxil.shader_model"="6.6" }
attributes #1 = { "feme.shader.stage"="mesh" "feme.dxil.shader_model"="6.6" }
attributes #2 = { "feme.shader.stage"="compute" "feme.dxil.shader_model"="6.5" }
attributes #3 = { "feme.shader.stage"="fragment" }