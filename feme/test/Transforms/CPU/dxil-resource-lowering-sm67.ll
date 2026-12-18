; RUN: feme-opt --llvm -passes=feme-cpu-lower-resources,verify -S %s | FileCheck %s

; Shader Model 6.7 resource lowering by feme-cpu-lower-resources: SampleCmpLevel
; with an explicit LOD, TextureStoreSample to a writeable multisampled texture,
; integer-texture sampling and programmable texel offsets, which wrap to their
; low four bits sign-extended as D3D defines (so 9 reads as -7 and -9 as 7).
; See "W6 SM 6.7" in feme/docs/WARPRoadmap.md.

; CHECK-LABEL: define float @cmp_level(
; CHECK: [[OX:%.*]] = extractelement <2 x i32> %off, i64 0
; CHECK: [[SX:%.*]] = shl i32 [[OX]], 28
; CHECK: [[WX:%.*]] = ashr i32 [[SX]], 28
; CHECK: [[OY:%.*]] = extractelement <2 x i32> %off, i64 1
; CHECK: [[SY:%.*]] = shl i32 [[OY]], 28
; CHECK: [[WY:%.*]] = ashr i32 [[SY]], 28
; CHECK: call float @feme.cpu.image.samplecmp.2d.f32(
; CHECK-SAME: float %lod, i1 true, float %ref, float 0.000000e+00, i32 [[WX]], i32 [[WY]], float -inf, i1 true)
; CHECK-LABEL: define void @store_sample(
; CHECK: call void @feme.cpu.image.store.2dms.v4f32(ptr %image_heap, i32 %image_heap_count, i32 0, i32 {{%.*}}, i32 {{%.*}}, i32 %sample, <4 x float> %v, i1 true)
; CHECK-NOT: @"feme.dx.resource.storesample
; CHECK-LABEL: define <4 x i32> @sample_uint(
; CHECK: call <4 x i32> @feme.cpu.image.sample.2d.v4i32(
; CHECK-LABEL: define float @implicit_offset(
; CHECK: call <4 x float> @feme.cpu.image.sample.2d.v4f32(
; CHECK-SAME: i1 false, float 0.000000e+00, i32 -7, i32 7, float -inf, i1 true)
define float @cmp_level(<2 x float> %coord, float %ref, float %lod, <2 x i32> %off) #0 {
  %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_2t(i32 0)
  %s = call target("dx.Sampler", 1) @llvm.dx.resource.handlefromheap.tdx.Sampler_1t(i32 0)
  %r = call float @"feme.dx.resource.samplecmplevel.x"(target("dx.Texture", <4 x float>, 0, 0, 0, 2) %t, target("dx.Sampler", 1) %s, <2 x float> %coord, float %ref, <2 x i32> %off, float %lod)
  ret float %r
}
define void @store_sample(<2 x i32> %c, <4 x float> %v, i32 %sample) #1 {
  %t = call target("dx.MSTexture", <4 x float>, 1, 0, 0, 3) @llvm.dx.resource.handlefromheap.tdx.MSTexture_v4f32_1_0_0_3t(i32 0)
  call void @"feme.dx.resource.storesample.x"(target("dx.MSTexture", <4 x float>, 1, 0, 0, 3) %t, <2 x i32> %c, <4 x float> %v, i32 %sample)
  ret void
}
define <4 x i32> @sample_uint(<2 x float> %coord, float %lod) #1 {
  %t = call target("dx.Texture", <4 x i32>, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_v4i32_0_0_0_2t(i32 0)
  %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
  %r = call <4 x i32> @llvm.dx.resource.samplelevel.v4i32.tdx.Texture_v4i32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2i32(target("dx.Texture", <4 x i32>, 0, 0, 0, 2) %t, target("dx.Sampler", 0) %s, <2 x float> %coord, float %lod, <2 x i32> zeroinitializer)
  ret <4 x i32> %r
}
define float @implicit_offset(<2 x float> %coord) #0 {
  %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_2t(i32 0)
  %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
  %r = call float @llvm.dx.resource.sample.f32.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2) %t, target("dx.Sampler", 0) %s, <2 x float> %coord, <2 x i32> <i32 9, i32 -9>)
  ret float %r
}
declare target("dx.Texture", <4 x float>, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_2t(i32)
declare target("dx.Texture", <4 x i32>, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_v4i32_0_0_0_2t(i32)
declare target("dx.MSTexture", <4 x float>, 1, 0, 0, 3) @llvm.dx.resource.handlefromheap.tdx.MSTexture_v4f32_1_0_0_3t(i32)
declare target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32)
declare target("dx.Sampler", 1) @llvm.dx.resource.handlefromheap.tdx.Sampler_1t(i32)
declare float @"feme.dx.resource.samplecmplevel.x"(target("dx.Texture", <4 x float>, 0, 0, 0, 2), target("dx.Sampler", 1), <2 x float>, float, <2 x i32>, float)
declare void @"feme.dx.resource.storesample.x"(target("dx.MSTexture", <4 x float>, 1, 0, 0, 3), <2 x i32>, <4 x float>, i32)
declare <4 x i32> @llvm.dx.resource.samplelevel.v4i32.tdx.Texture_v4i32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2i32(target("dx.Texture", <4 x i32>, 0, 0, 0, 2), target("dx.Sampler", 0), <2 x float>, float, <2 x i32>)
declare float @llvm.dx.resource.sample.f32.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2), target("dx.Sampler", 0), <2 x float>, <2 x i32>)
attributes #0 = { "feme.shader.stage"="fragment" }
attributes #1 = { "feme.shader.stage"="compute" }
