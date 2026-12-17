; RUN: feme-opt --llvm -passes=feme-cpu-lower-resources,verify -S %s | FileCheck %s
; Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
; See https://llvm.org/LICENSE.txt for license information.
; SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
;
; Resource lowering resolves each `feme.residency.status` marker (left by
; `feme-dxil-raise-ops-residency`) on a lowered access's result to a call
; computing that access's tile-residency status with the same operands: an
; image access's `.status` variant, or a buffer load's
; `feme.cpu.resource.residency.*` call.

; A status that resolves to no tracked access reports fully mapped.
; CHECK-LABEL: define i32 @untracked_status(
; CHECK-NEXT: ret i32 -1
define i32 @untracked_status(<4 x float> %v) {
  %status = call i32 (...) @feme.residency.status(<4 x float> %v)
  ret i32 %status
}

; CHECK-LABEL: define i32 @gather_status(
; CHECK: [[G:%.*]] = call <4 x float> @feme.cpu.image.gather.2d.v4f32(ptr %{{.*}}, i32 %{{.*}}, ptr %{{.*}}, i32 %{{.*}}, i32 %image, i32 %sampler, float [[U:%.*]], float [[V:%.*]], i32 0, i32 0, i32 0, i1 true)
; CHECK-NEXT: [[S:%.*]] = call i32 @feme.cpu.image.gather.2d.v4f32.status(ptr %{{.*}}, i32 %{{.*}}, ptr %{{.*}}, i32 %{{.*}}, i32 %image, i32 %sampler, float [[U]], float [[V]], i32 0, i32 0, i32 0, i1 true)
; CHECK: ret i32 [[S]]
define i32 @gather_status(i32 %image, i32 %sampler, <2 x float> %coord, ptr %out) {
  %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_2t(i32 %image)
  %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 %sampler)
  %r = call <4 x float> @llvm.dx.resource.gather.v4f32.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2) %t, target("dx.Sampler", 0) %s, <2 x float> %coord, i32 0, <2 x i32> zeroinitializer)
  store <4 x float> %r, ptr %out
  %status = call i32 (...) @feme.residency.status(<4 x float> %r)
  ret i32 %status
}

; CHECK-LABEL: define i32 @typed_load_status(
; CHECK: [[L:%.*]] = call <4 x float> @feme.cpu.resource.load.typed.v4f32(ptr [[H:%.*]], i32 [[N:%.*]], i32 %idx, i64 [[E:%.*]], i1 true)
; CHECK-NEXT: [[S:%.*]] = call i32 @feme.cpu.resource.residency.typed.i32(ptr [[H]], i32 [[N]], i32 %idx, i64 [[E]], i1 true)
; CHECK: ret i32 [[S]]
define i32 @typed_load_status(i32 %idx, i32 %elem, ptr %out) {
  %h = call target("dx.TypedBuffer", <4 x float>, 0, 0, 0) @llvm.dx.resource.handlefromheap.tdx.TypedBuffer_v4f32_0_0_0t(i32 %idx)
  %l = call { <4 x float>, i1 } @llvm.dx.resource.load.typedbuffer.v4f32.tdx.TypedBuffer_v4f32_0_0_0t(target("dx.TypedBuffer", <4 x float>, 0, 0, 0) %h, i32 %elem)
  %v = extractvalue { <4 x float>, i1 } %l, 0
  store <4 x float> %v, ptr %out
  %status = call i32 (...) @feme.residency.status(<4 x float> %v)
  ret i32 %status
}

; Like stock WARP, a raw (or structured) buffer load is always fully mapped.
; CHECK-LABEL: define i32 @raw_load_status(
; CHECK: call i32 @feme.cpu.resource.load.raw.i32(
; CHECK-NOT: residency
; CHECK: ret i32 -1
define i32 @raw_load_status(i32 %idx, i32 %offset) {
  %h = call target("dx.RawBuffer", i8, 0, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_0_0t(i32 %idx)
  %l = call { i32, i1 } @llvm.dx.resource.load.rawbuffer.i32.tdx.RawBuffer_i8_0_0t(target("dx.RawBuffer", i8, 0, 0) %h, i32 %offset, i32 poison)
  %v = extractvalue { i32, i1 } %l, 0
  %status = call i32 (...) @feme.residency.status(i32 %v)
  ret i32 %status
}

; CHECK-NOT: @feme.residency.status

declare i32 @feme.residency.status(...) nounwind willreturn memory(none)
declare target("dx.Texture", <4 x float>, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_2t(i32)
declare target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32)
declare target("dx.TypedBuffer", <4 x float>, 0, 0, 0) @llvm.dx.resource.handlefromheap.tdx.TypedBuffer_v4f32_0_0_0t(i32)
declare target("dx.RawBuffer", i8, 0, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_0_0t(i32)
declare <4 x float> @llvm.dx.resource.gather.v4f32.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2), target("dx.Sampler", 0), <2 x float>, i32, <2 x i32>)
declare { <4 x float>, i1 } @llvm.dx.resource.load.typedbuffer.v4f32.tdx.TypedBuffer_v4f32_0_0_0t(target("dx.TypedBuffer", <4 x float>, 0, 0, 0), i32)
declare { i32, i1 } @llvm.dx.resource.load.rawbuffer.i32.tdx.RawBuffer_i8_0_0t(target("dx.RawBuffer", i8, 0, 0), i32, i32)
