; RUN: feme-opt --llvm -passes=feme-dxil-raise-ops,verify -S %s | FileCheck %s

; Covers feme::dxil::OpRaisingPass's raising of the Shader Model 6.6
; `Pack4x8` (220), `Unpack4x8` (219) and `CalculateLOD` (81) operations
; (raisePack4x8Call, raiseUnpack4x8Call and raiseCalculateLOD in
; OpRaising.cpp). See "W6 SM 6.6" in feme/docs/WARPRoadmap.md.

%dx.types.Handle = type { ptr }
%dx.types.fouri32 = type { i32, i32, i32, i32 }
%dx.types.fouri16 = type { i16, i16, i16, i16 }

; Mode 0 truncates each element to its low byte; x lands in the low byte.
; CHECK-LABEL: define i32 @pack_u8(
; CHECK-NOT: @llvm.smax
; CHECK: [[X:%.*]] = trunc i32 %x to i8
; CHECK: zext i8 [[X]] to i32
; CHECK: [[W:%.*]] = trunc i32 %w to i8
; CHECK: [[WZ:%.*]] = zext i8 [[W]] to i32
; CHECK: [[WS:%.*]] = shl i32 [[WZ]], 24
; CHECK: [[R:%.*]] = or i32 {{.*}}, [[WS]]
; CHECK: ret i32 [[R]]
define i32 @pack_u8(i32 %x, i32 %y, i32 %z, i32 %w) {
  %r = call i32 @dx.op.pack4x8.i32(i32 220, i8 0, i32 %x, i32 %y, i32 %z, i32 %w)
  ret i32 %r
}

; Mode 1 clamps the signed element to [0, 255] first.
; CHECK-LABEL: define i32 @pack_clamp_u8(
; CHECK: [[LO:%.*]] = call i32 @llvm.smax.i32(i32 %x, i32 0)
; CHECK: call i32 @llvm.smin.i32(i32 [[LO]], i32 255)
; CHECK-NOT: @dx.op.pack4x8
define i32 @pack_clamp_u8(i32 %x, i32 %y, i32 %z, i32 %w) {
  %r = call i32 @dx.op.pack4x8.i32(i32 220, i8 1, i32 %x, i32 %y, i32 %z, i32 %w)
  ret i32 %r
}

; Mode 2 clamps to [-128, 127]; 16-bit elements pack the same way.
; CHECK-LABEL: define i32 @pack_clamp_s8_i16(
; CHECK: [[LO:%.*]] = call i16 @llvm.smax.i16(i16 %x, i16 -128)
; CHECK: [[HI:%.*]] = call i16 @llvm.smin.i16(i16 [[LO]], i16 127)
; CHECK: [[B:%.*]] = trunc i16 [[HI]] to i8
; CHECK: zext i8 [[B]] to i32
; CHECK-NOT: @dx.op.pack4x8
define i32 @pack_clamp_s8_i16(i16 %x, i16 %y, i16 %z, i16 %w) {
  %r = call i32 @dx.op.pack4x8.i16(i32 220, i8 2, i16 %x, i16 %y, i16 %z, i16 %w)
  ret i32 %r
}

; An unknown mode is left for the unsupported-operation diagnostic.
; CHECK-LABEL: define i32 @pack_bad_mode(
; CHECK: call i32 @dx.op.pack4x8.i32(i32 220, i8 3,
define i32 @pack_bad_mode(i32 %x, i32 %y, i32 %z, i32 %w) {
  %r = call i32 @dx.op.pack4x8.i32(i32 220, i8 3, i32 %x, i32 %y, i32 %z, i32 %w)
  ret i32 %r
}

; Mode 1 sign-extends byte k into element k.
; CHECK-LABEL: define i32 @unpack_s8(
; CHECK: [[S0:%.*]] = lshr i32 %p, 0
; CHECK: [[B0:%.*]] = trunc i32 [[S0]] to i8
; CHECK: [[X:%.*]] = sext i8 [[B0]] to i32
; CHECK: [[S3:%.*]] = lshr i32 %p, 24
; CHECK: [[B3:%.*]] = trunc i32 [[S3]] to i8
; CHECK: [[W:%.*]] = sext i8 [[B3]] to i32
; CHECK: add i32 [[X]], [[W]]
define i32 @unpack_s8(i32 %p) {
  %r = call %dx.types.fouri32 @dx.op.unpack4x8.i32(i32 219, i8 1, i32 %p)
  %x = extractvalue %dx.types.fouri32 %r, 0
  %w = extractvalue %dx.types.fouri32 %r, 3
  %s = add i32 %x, %w
  ret i32 %s
}

; Mode 0 zero-extends, here into 16-bit elements.
; CHECK-LABEL: define i16 @unpack_u8_i16(
; CHECK: [[S1:%.*]] = lshr i32 %p, 8
; CHECK: [[B1:%.*]] = trunc i32 [[S1]] to i8
; CHECK: [[Y:%.*]] = zext i8 [[B1]] to i16
; CHECK: ret i16 [[Y]]
define i16 @unpack_u8_i16(i32 %p) {
  %r = call %dx.types.fouri16 @dx.op.unpack4x8.i16(i32 219, i8 0, i32 %p)
  %y = extractvalue %dx.types.fouri16 %r, 1
  ret i16 %y
}

; A use of the whole struct is left unraised.
; CHECK-LABEL: define %dx.types.fouri32 @unpack_aggregate(
; CHECK: call %dx.types.fouri32 @dx.op.unpack4x8.i32(
define %dx.types.fouri32 @unpack_aggregate(i32 %p) {
  %r = call %dx.types.fouri32 @dx.op.unpack4x8.i32(i32 219, i8 0, i32 %p)
  ret %dx.types.fouri32 %r
}

; The LOD coordinate drops the array layer.
; CHECK-LABEL: define float @lod_2d_array(
; CHECK: [[C0:%.*]] = insertelement <2 x float> poison, float %u, i32 0
; CHECK: [[C1:%.*]] = insertelement <2 x float> [[C0]], float %v, i32 1
; CHECK: %lod = call float @llvm.dx.resource.calculate.lod.{{.*}}(target("dx.Texture", <4 x float>, 0, 0, 0, 7) %t, target("dx.Sampler", 0) %s, <2 x float> [[C1]])
define float @lod_2d_array(target("dx.Texture", <4 x float>, 0, 0, 0, 7) %t, target("dx.Sampler", 0) %s, float %u, float %v, float %layer) {
  %th = call %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.Texture_v4f32_0_0_0_7t(target("dx.Texture", <4 x float>, 0, 0, 0, 7) %t)
  %sh = call %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.Sampler_0t(target("dx.Sampler", 0) %s)
  %lod = call float @dx.op.calculateLOD.f32(i32 81, %dx.types.Handle %th, %dx.types.Handle %sh, float %u, float %v, float %layer, i1 true)
  ret float %lod
}

; Cubes take a three-component direction; a false `Clamped` operand selects
; the unclamped query.
; CHECK-LABEL: define float @lod_cube_unclamped(
; CHECK: %lod = call float @llvm.dx.resource.calculate.lod.unclamped.{{.*}}(target("dx.Texture", <4 x float>, 0, 0, 0, 5) %t, target("dx.Sampler", 0) %s, <3 x float> {{%.*}})
define float @lod_cube_unclamped(target("dx.Texture", <4 x float>, 0, 0, 0, 5) %t, target("dx.Sampler", 0) %s, float %x, float %y, float %z) {
  %th = call %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.Texture_v4f32_0_0_0_5t(target("dx.Texture", <4 x float>, 0, 0, 0, 5) %t)
  %sh = call %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.Sampler_0t(target("dx.Sampler", 0) %s)
  %lod = call float @dx.op.calculateLOD.f32(i32 81, %dx.types.Handle %th, %dx.types.Handle %sh, float %x, float %y, float %z, i1 false)
  ret float %lod
}

declare i32 @dx.op.pack4x8.i32(i32, i8, i32, i32, i32, i32)
declare i32 @dx.op.pack4x8.i16(i32, i8, i16, i16, i16, i16)
declare %dx.types.fouri32 @dx.op.unpack4x8.i32(i32, i8, i32)
declare %dx.types.fouri16 @dx.op.unpack4x8.i16(i32, i8, i32)
declare float @dx.op.calculateLOD.f32(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, i1)
declare %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.Texture_v4f32_0_0_0_7t(target("dx.Texture", <4 x float>, 0, 0, 0, 7))
declare %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.Texture_v4f32_0_0_0_5t(target("dx.Texture", <4 x float>, 0, 0, 0, 5))
declare %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.Sampler_0t(target("dx.Sampler", 0))