; RUN: feme-opt --llvm -passes=feme-cpu-lower-resources,verify -S %s | FileCheck %s

; `CalculateLevelOfDetail` on `Texture1D`/`Texture1DArray`/`Texture3D` lowers
; to the runtime's dedicated `querylod.1d`/`querylod.3d` queries, like the
; SPIR-V path's `OpImageQueryLod`. Left unlowered, the call's divergent vector
; coordinate reaches `feme-cpu-simdize` as an unsupported use.

; CHECK-LABEL: define float @lod_3d(
; CHECK: [[U:%.*]] = extractelement <3 x float> %coord, i64 0
; CHECK: [[V:%.*]] = extractelement <3 x float> %coord, i64 1
; CHECK: [[W:%.*]] = extractelement <3 x float> %coord, i64 2
; CHECK: [[Q:%.*]] = call <2 x float> @feme.cpu.image.querylod.3d.v2f32(
; CHECK: %r = extractelement <2 x float> [[Q]], i64 0
; CHECK-NOT: @llvm.dx.resource.calculate.lod
define float @lod_3d(<3 x float> %coord) #0 {
  %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 4) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_4t(i32 0)
  %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
  %r = call float @llvm.dx.resource.calculate.lod.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32(target("dx.Texture", <4 x float>, 0, 0, 0, 4) %t, target("dx.Sampler", 0) %s, <3 x float> %coord)
  ret float %r
}

; CHECK-LABEL: define float @lod_unclamped_1d(
; CHECK: call float @feme.stage.derivative.x.coarse.f32(float %coord)
; CHECK: [[Q:%.*]] = call <2 x float> @feme.cpu.image.querylod.1d.v2f32(
; CHECK: %r = extractelement <2 x float> [[Q]], i64 1
; CHECK-NOT: @llvm.dx.resource.calculate.lod
define float @lod_unclamped_1d(float %coord) #0 {
  %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 1) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_1t(i32 0)
  %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
  %r = call float @llvm.dx.resource.calculate.lod.unclamped.tdx.Texture_v4f32_0_0_0_1t.tdx.Sampler_0t.f32(target("dx.Texture", <4 x float>, 0, 0, 0, 1) %t, target("dx.Sampler", 0) %s, float %coord)
  ret float %r
}

declare target("dx.Texture", <4 x float>, 0, 0, 0, 4) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_4t(i32)
declare target("dx.Texture", <4 x float>, 0, 0, 0, 1) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_1t(i32)
declare target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32)
declare float @llvm.dx.resource.calculate.lod.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32(target("dx.Texture", <4 x float>, 0, 0, 0, 4), target("dx.Sampler", 0), <3 x float>)
declare float @llvm.dx.resource.calculate.lod.unclamped.tdx.Texture_v4f32_0_0_0_1t.tdx.Sampler_0t.f32(target("dx.Texture", <4 x float>, 0, 0, 0, 1), target("dx.Sampler", 0), float)
attributes #0 = { "feme.shader.stage"="fragment" }
