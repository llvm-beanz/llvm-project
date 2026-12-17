; RUN: feme-opt --llvm -passes=feme-dxil-raise-ops,verify -S %s | FileCheck %s
;
; Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
; See https://llvm.org/LICENSE.txt for license information.
; SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
;
; TextureGather (73) and TextureGatherCmp (74) raise to four-wide gathers
; whatever the texture width, keeping the channel and (programmable) offsets.
; Status reads fold to fully mapped (1) and the gather still raises; aggregate
; uses leave the operation unraised.

%dx.types.Handle = type { ptr }
%dx.types.ResourceProperties = type { i32, i32 }
%dx.types.ResRet.f32 = type { float, float, float, float, i32 }
%dx.types.ResRet.i32 = type { i32, i32, i32, i32, i32 }

; CHECK-LABEL: define float @gather_green(
define float @gather_green(float %u, float %v, i32 %ox, i32 %oy) {
  ; CHECK: [[R:%.*]] = call <4 x float> @llvm.dx.resource.gather.v4f32
  ; CHECK-SAME: <2 x float> {{%.*}}, i32 1, <2 x i32> {{%.*}})
  ; CHECK: extractelement <4 x float> [[R]], i64 3
  ; CHECK-NOT: @dx.op.textureGather
  %t0 = call %dx.types.Handle @dx.op.createHandleFromHeap(i32 218, i32 0, i1 false, i1 false)
  %t = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %t0, %dx.types.ResourceProperties {i32 2, i32 777})
  %s0 = call %dx.types.Handle @dx.op.createHandleFromHeap(i32 218, i32 0, i1 true, i1 false)
  %s = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %s0, %dx.types.ResourceProperties {i32 14, i32 0})
  %r = call %dx.types.ResRet.f32 @dx.op.textureGather.f32(i32 73, %dx.types.Handle %t, %dx.types.Handle %s, float %u, float %v, float undef, float undef, i32 %ox, i32 %oy, i32 1)
  %value = extractvalue %dx.types.ResRet.f32 %r, 3
  ret float %value
}

; CHECK-LABEL: define i32 @gather_int_array(
define i32 @gather_int_array(float %u, float %v, float %layer) {
  ; CHECK: call <4 x i32> @llvm.dx.resource.gather.v4i32
  ; CHECK-SAME: <3 x float> {{%.*}}, i32 3, <2 x i32> <i32 -3, i32 2>)
  %t0 = call %dx.types.Handle @dx.op.createHandleFromHeap(i32 218, i32 0, i1 false, i1 false)
  %t = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %t0, %dx.types.ResourceProperties {i32 7, i32 1029})
  %s0 = call %dx.types.Handle @dx.op.createHandleFromHeap(i32 218, i32 0, i1 true, i1 false)
  %s = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %s0, %dx.types.ResourceProperties {i32 14, i32 0})
  %r = call %dx.types.ResRet.i32 @dx.op.textureGather.i32(i32 73, %dx.types.Handle %t, %dx.types.Handle %s, float %u, float %v, float %layer, float undef, i32 -3, i32 2, i32 3)
  %value = extractvalue %dx.types.ResRet.i32 %r, 0
  ret i32 %value
}

; CHECK-LABEL: define float @gather_cmp_cube_array(
define float @gather_cmp_cube_array(<4 x float> %c, float %reference) {
  ; CHECK: call <4 x float> @llvm.dx.resource.gather.cmp.v4f32
  ; CHECK-SAME: <4 x float> {{%.*}}, float %reference, i32 0, i32 poison)
  %t0 = call %dx.types.Handle @dx.op.createHandleFromHeap(i32 218, i32 0, i1 false, i1 false)
  %t = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %t0, %dx.types.ResourceProperties {i32 9, i32 265})
  %s0 = call %dx.types.Handle @dx.op.createHandleFromHeap(i32 218, i32 0, i1 true, i1 false)
  %s = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %s0, %dx.types.ResourceProperties {i32 32782, i32 0})
  %x = extractelement <4 x float> %c, i32 0
  %y = extractelement <4 x float> %c, i32 1
  %z = extractelement <4 x float> %c, i32 2
  %w = extractelement <4 x float> %c, i32 3
  %r = call %dx.types.ResRet.f32 @dx.op.textureGatherCmp.f32(i32 74, %dx.types.Handle %t, %dx.types.Handle %s, float %x, float %y, float %z, float %w, i32 undef, i32 undef, i32 0, float %reference)
  %value = extractvalue %dx.types.ResRet.f32 %r, 1
  ret float %value
}

; CHECK-LABEL: define i32 @status(
define i32 @status() {
  ; CHECK: call <4 x float> @llvm.dx.resource.gather
  ; CHECK-NOT: @dx.op.textureGather
  ; CHECK: ret i32 1
  %t0 = call %dx.types.Handle @dx.op.createHandleFromHeap(i32 218, i32 0, i1 false, i1 false)
  %t = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %t0, %dx.types.ResourceProperties {i32 2, i32 1033})
  %s0 = call %dx.types.Handle @dx.op.createHandleFromHeap(i32 218, i32 0, i1 true, i1 false)
  %s = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %s0, %dx.types.ResourceProperties {i32 14, i32 0})
  %r = call %dx.types.ResRet.f32 @dx.op.textureGather.f32(i32 73, %dx.types.Handle %t, %dx.types.Handle %s, float 0.0, float 0.0, float undef, float undef, i32 0, i32 0, i32 0)
  %value = extractvalue %dx.types.ResRet.f32 %r, 4
  ret i32 %value
}

; CHECK-LABEL: define float @cmp_default_sampler(
define float @cmp_default_sampler() {
  ; CHECK-NOT: @llvm.dx.resource.gather
  ; CHECK: call %dx.types.ResRet.f32 @dx.op.textureGatherCmp.f32
  ; CHECK: ret float
  %t0 = call %dx.types.Handle @dx.op.createHandleFromHeap(i32 218, i32 0, i1 false, i1 false)
  %t = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %t0, %dx.types.ResourceProperties {i32 2, i32 1033})
  %s0 = call %dx.types.Handle @dx.op.createHandleFromHeap(i32 218, i32 0, i1 true, i1 false)
  %s = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %s0, %dx.types.ResourceProperties {i32 14, i32 0})
  %r = call %dx.types.ResRet.f32 @dx.op.textureGatherCmp.f32(i32 74, %dx.types.Handle %t, %dx.types.Handle %s, float 0.0, float 0.0, float undef, float undef, i32 0, i32 0, i32 0, float 0.5)
  %value = extractvalue %dx.types.ResRet.f32 %r, 0
  ret float %value
}

; CHECK-LABEL: define float @texture_3d(
define float @texture_3d() {
  ; CHECK-NOT: @llvm.dx.resource.gather
  ; CHECK: call %dx.types.ResRet.f32 @dx.op.textureGather.f32
  ; CHECK: ret float
  %t0 = call %dx.types.Handle @dx.op.createHandleFromHeap(i32 218, i32 0, i1 false, i1 false)
  %t = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %t0, %dx.types.ResourceProperties {i32 4, i32 1033})
  %s0 = call %dx.types.Handle @dx.op.createHandleFromHeap(i32 218, i32 0, i1 true, i1 false)
  %s = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %s0, %dx.types.ResourceProperties {i32 14, i32 0})
  %r = call %dx.types.ResRet.f32 @dx.op.textureGather.f32(i32 73, %dx.types.Handle %t, %dx.types.Handle %s, float 0.0, float 0.0, float 0.0, float undef, i32 0, i32 0, i32 0)
  %value = extractvalue %dx.types.ResRet.f32 %r, 0
  ret float %value
}

declare %dx.types.Handle @dx.op.createHandleFromHeap(i32, i32, i1, i1)
declare %dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties)
declare %dx.types.ResRet.f32 @dx.op.textureGather.f32(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, float, i32, i32, i32)
declare %dx.types.ResRet.i32 @dx.op.textureGather.i32(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, float, i32, i32, i32)
declare %dx.types.ResRet.f32 @dx.op.textureGatherCmp.f32(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, float, i32, i32, i32, float)
