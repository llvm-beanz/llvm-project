; RUN: feme-opt --llvm -passes=feme-cpu-lower-resources,verify -S %s | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-lower-resources,feme-cpu-lower-resources,verify -S %s | FileCheck %s
; Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
; See https://llvm.org/LICENSE.txt for license information.
; SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
;
; Gathers lower in any stage. Programmable 2D offsets keep their low six bits,
; sign-extended; cube offsets are ignored.

; A comparison gather through a default sampler stays unlowered.
; CHECK-LABEL: define <4 x float> @gather_cmp_default_sampler(
; CHECK: call <4 x float> @llvm.dx.resource.gather.cmp
define <4 x float> @gather_cmp_default_sampler(<2 x float> %coord) {
  %t = call target("dx.Texture", float, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_2t(i32 0)
  %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
  %r = call <4 x float> @llvm.dx.resource.gather.cmp.v4f32.tdx.Texture_f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2i32(target("dx.Texture", float, 0, 0, 0, 2) %t, target("dx.Sampler", 0) %s, <2 x float> %coord, float 0.5, i32 0, <2 x i32> zeroinitializer)
  ret <4 x float> %r
}

; CHECK-LABEL: define <4 x float> @gather_2d(
; CHECK: [[U:%.*]] = extractelement <2 x float> %coord, i64 0
; CHECK: [[V:%.*]] = extractelement <2 x float> %coord, i64 1
; CHECK: [[OX:%.*]] = extractelement <2 x i32> %offset, i64 0
; CHECK: [[OXS:%.*]] = shl i32 [[OX]], 26
; CHECK: [[OXW:%.*]] = ashr i32 [[OXS]], 26
; CHECK: [[OY:%.*]] = extractelement <2 x i32> %offset, i64 1
; CHECK: [[OYS:%.*]] = shl i32 [[OY]], 26
; CHECK: [[OYW:%.*]] = ashr i32 [[OYS]], 26
; CHECK: call <4 x float> @feme.cpu.image.gather.2d.v4f32(
; CHECK-SAME: i32 %image, i32 %sampler, float [[U]], float [[V]], i32 2, i32 [[OXW]], i32 [[OYW]], i1 true)
define <4 x float> @gather_2d(i32 %image, i32 %sampler, <2 x float> %coord, <2 x i32> %offset) {
  %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_2t(i32 %image)
  %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 %sampler)
  %r = call <4 x float> @llvm.dx.resource.gather.v4f32.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2) %t, target("dx.Sampler", 0) %s, <2 x float> %coord, i32 2, <2 x i32> %offset)
  ret <4 x float> %r
}

; CHECK-LABEL: define <4 x i32> @gather_array_int(
; CHECK: call <4 x i32> @feme.cpu.image.gather.array2d.v4i32(
; CHECK-SAME: i32 3, i32 -3, i32 2, i1 true)
define <4 x i32> @gather_array_int(<3 x float> %coord) {
  %t = call target("dx.Texture", <4 x i32>, 0, 0, 0, 7) @llvm.dx.resource.handlefromheap.tdx.Texture_v4i32_0_0_0_7t(i32 0)
  %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
  %r = call <4 x i32> @llvm.dx.resource.gather.v4i32.tdx.Texture_v4i32_0_0_0_7t.tdx.Sampler_0t.v3f32.v2i32(target("dx.Texture", <4 x i32>, 0, 0, 0, 7) %t, target("dx.Sampler", 0) %s, <3 x float> %coord, i32 3, <2 x i32> <i32 -3, i32 2>)
  ret <4 x i32> %r
}

; CHECK-LABEL: define <4 x float> @gather_cmp_2d(
; CHECK: call <4 x float> @feme.cpu.image.gathercmp.2d.v4f32(
; CHECK-SAME: float %ref, i32 -32, i32 31, i1 true)
define <4 x float> @gather_cmp_2d(<2 x float> %coord, float %ref) {
  %t = call target("dx.Texture", float, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_2t(i32 0)
  %s = call target("dx.Sampler", 1) @llvm.dx.resource.handlefromheap.tdx.Sampler_1t(i32 0)
  %r = call <4 x float> @llvm.dx.resource.gather.cmp.v4f32.tdx.Texture_f32_0_0_0_2t.tdx.Sampler_1t.v2f32.v2i32(target("dx.Texture", float, 0, 0, 0, 2) %t, target("dx.Sampler", 1) %s, <2 x float> %coord, float %ref, i32 0, <2 x i32> <i32 32, i32 -33>)
  ret <4 x float> %r
}

; CHECK-LABEL: define <4 x float> @gather_cube_array(
; CHECK: [[W:%.*]] = extractelement <4 x float> %coord, i64 3
; CHECK: call <4 x float> @feme.cpu.image.gather.cubearray.v4f32(
; CHECK-SAME: float [[W]], i32 1, i1 true)
define <4 x float> @gather_cube_array(<4 x float> %coord) {
  %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 9) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_9t(i32 0)
  %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
  %r = call <4 x float> @llvm.dx.resource.gather.v4f32.tdx.Texture_v4f32_0_0_0_9t.tdx.Sampler_0t.v4f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 9) %t, target("dx.Sampler", 0) %s, <4 x float> %coord, i32 1, i32 poison)
  ret <4 x float> %r
}

; CHECK-LABEL: define <4 x float> @gather_cmp_cube_array(
; CHECK: call <4 x float> @feme.cpu.image.gathercmp.cubearray.v4f32(
; CHECK-SAME: float %ref, i1 true)
define <4 x float> @gather_cmp_cube_array(<4 x float> %coord, float %ref) {
  %t = call target("dx.Texture", float, 0, 0, 0, 9) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_9t(i32 0)
  %s = call target("dx.Sampler", 1) @llvm.dx.resource.handlefromheap.tdx.Sampler_1t(i32 0)
  %r = call <4 x float> @llvm.dx.resource.gather.cmp.v4f32.tdx.Texture_f32_0_0_0_9t.tdx.Sampler_1t.v4f32.i32(target("dx.Texture", float, 0, 0, 0, 9) %t, target("dx.Sampler", 1) %s, <4 x float> %coord, float %ref, i32 0, i32 poison)
  ret <4 x float> %r
}

declare target("dx.Texture", <4 x float>, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_2t(i32)
declare target("dx.Texture", <4 x i32>, 0, 0, 0, 7) @llvm.dx.resource.handlefromheap.tdx.Texture_v4i32_0_0_0_7t(i32)
declare target("dx.Texture", float, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_2t(i32)
declare target("dx.Texture", <4 x float>, 0, 0, 0, 9) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_9t(i32)
declare target("dx.Texture", float, 0, 0, 0, 9) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_9t(i32)
declare target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32)
declare target("dx.Sampler", 1) @llvm.dx.resource.handlefromheap.tdx.Sampler_1t(i32)
declare <4 x float> @llvm.dx.resource.gather.v4f32.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2), target("dx.Sampler", 0), <2 x float>, i32, <2 x i32>)
declare <4 x i32> @llvm.dx.resource.gather.v4i32.tdx.Texture_v4i32_0_0_0_7t.tdx.Sampler_0t.v3f32.v2i32(target("dx.Texture", <4 x i32>, 0, 0, 0, 7), target("dx.Sampler", 0), <3 x float>, i32, <2 x i32>)
declare <4 x float> @llvm.dx.resource.gather.cmp.v4f32.tdx.Texture_f32_0_0_0_2t.tdx.Sampler_1t.v2f32.v2i32(target("dx.Texture", float, 0, 0, 0, 2), target("dx.Sampler", 1), <2 x float>, float, i32, <2 x i32>)
declare <4 x float> @llvm.dx.resource.gather.cmp.v4f32.tdx.Texture_f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2i32(target("dx.Texture", float, 0, 0, 0, 2), target("dx.Sampler", 0), <2 x float>, float, i32, <2 x i32>)
declare <4 x float> @llvm.dx.resource.gather.v4f32.tdx.Texture_v4f32_0_0_0_9t.tdx.Sampler_0t.v4f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 9), target("dx.Sampler", 0), <4 x float>, i32, i32)
declare <4 x float> @llvm.dx.resource.gather.cmp.v4f32.tdx.Texture_f32_0_0_0_9t.tdx.Sampler_1t.v4f32.i32(target("dx.Texture", float, 0, 0, 0, 9), target("dx.Sampler", 1), <4 x float>, float, i32, i32)
