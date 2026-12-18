; RUN: feme-opt --llvm -passes=feme-dxil-raise-ops,verify -S %s | FileCheck %s

; Covers feme::dxil::OpRaisingPass's raising of the Shader Model 6.7
; `QuadVote` (222), `TextureGatherRaw` (223), `SampleCmpLevel` (224) and
; `TextureStoreSample` (225) operations and of integer-texture `SampleBias`
; (raiseQuadVoteCall, raiseTextureGather, raiseSampleCmp,
; raiseTextureStoreSample and raiseSampleBiasOrGrad in OpRaising.cpp). See
; "W6 SM 6.7" in feme/docs/WARPRoadmap.md.

%dx.types.Handle = type { ptr }
%dx.types.ResRet.f32 = type { float, float, float, float, i32 }
%dx.types.ResRet.i32 = type { i32, i32, i32, i32, i32 }
%dx.types.ResRet.i64 = type { i64, i64, i64, i64, i32 }

; QuadAny ORs the lane's condition with the three quad-read lanes.
; CHECK-LABEL: define i1 @quad_any(
; CHECK: [[L:%.*]] = zext i1 %c to i32
; CHECK: [[X:%.*]] = call i32 @llvm.dx.quad.read.across.x.i32(i32 [[L]])
; CHECK: [[O1:%.*]] = or i32 [[L]], [[X]]
; CHECK: [[Y:%.*]] = call i32 @llvm.dx.quad.read.across.y.i32(i32 [[L]])
; CHECK: [[O2:%.*]] = or i32 [[O1]], [[Y]]
; CHECK: [[D:%.*]] = call i32 @llvm.dx.quad.read.across.diagonal.i32(i32 [[L]])
; CHECK: [[O3:%.*]] = or i32 [[O2]], [[D]]
; CHECK: %r = icmp ne i32 [[O3]], 0
; CHECK-NOT: @dx.op.quadVote
define i1 @quad_any(i1 %c) {
  %r = call i1 @dx.op.quadVote.i1(i32 222, i1 %c, i8 0)
  ret i1 %r
}

; QuadAll ANDs them instead.
; CHECK-LABEL: define i1 @quad_all(
; CHECK-COUNT-3: and i32
; CHECK: %r = icmp ne i32
define i1 @quad_all(i1 %c) {
  %r = call i1 @dx.op.quadVote.i1(i32 222, i1 %c, i8 1)
  ret i1 %r
}

; An unknown vote kind is left for the unsupported-operation diagnostic.
; CHECK-LABEL: define i1 @quad_bad_kind(
; CHECK: call i1 @dx.op.quadVote.i1(i32 222, i1 %c, i8 2)
define i1 @quad_bad_kind(i1 %c) {
  %r = call i1 @dx.op.quadVote.i1(i32 222, i1 %c, i8 2)
  ret i1 %r
}

; A 32-bit raw gather reads channel zero, keeping programmable offsets.
; CHECK-LABEL: define i32 @gather_raw_32(
; CHECK: [[G:%.*]] = call <4 x i32> @llvm.dx.resource.gather.v4i32
; CHECK-SAME: <2 x float> {{%.*}}, i32 0, <2 x i32> {{%.*}})
; CHECK: extractelement <4 x i32> [[G]], i64 2
; CHECK-NOT: @dx.op.textureGatherRaw
define i32 @gather_raw_32(target("dx.Texture", i32, 0, 0, 0, 2) %t, target("dx.Sampler", 0) %s, float %u, float %v, i32 %ox, i32 %oy) {
  %th = call %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.Texture_i32_0_0_0_2t(target("dx.Texture", i32, 0, 0, 0, 2) %t)
  %sh = call %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.Sampler_0t(target("dx.Sampler", 0) %s)
  %r = call %dx.types.ResRet.i32 @dx.op.textureGatherRaw.i32(i32 223, %dx.types.Handle %th, %dx.types.Handle %sh, float %u, float %v, float undef, float undef, i32 %ox, i32 %oy)
  %value = extractvalue %dx.types.ResRet.i32 %r, 2
  ret i32 %value
}

; A 64-bit raw gather combines channels zero (low word) and one (high word).
; CHECK-LABEL: define i64 @gather_raw_64(
; CHECK: [[LO:%.*]] = call <4 x i32> @llvm.dx.resource.gather.v4i32{{.*}}, i32 0, <2 x i32>
; CHECK: [[HI:%.*]] = call <4 x i32> @llvm.dx.resource.gather.v4i32{{.*}}, i32 1, <2 x i32>
; CHECK: [[HIW:%.*]] = zext <4 x i32> [[HI]] to <4 x i64>
; CHECK: [[SH:%.*]] = shl <4 x i64> [[HIW]], splat (i64 32)
; CHECK: [[LOW:%.*]] = zext <4 x i32> [[LO]] to <4 x i64>
; CHECK: [[W:%.*]] = or <4 x i64> [[LOW]], [[SH]]
; CHECK: extractelement <4 x i64> [[W]], i64 0
define i64 @gather_raw_64(target("dx.Texture", <2 x i32>, 0, 0, 0, 2) %t, target("dx.Sampler", 0) %s, float %u, float %v) {
  %th = call %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.Texture_v2i32_0_0_0_2t(target("dx.Texture", <2 x i32>, 0, 0, 0, 2) %t)
  %sh = call %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.Sampler_0t(target("dx.Sampler", 0) %s)
  %r = call %dx.types.ResRet.i64 @dx.op.textureGatherRaw.i64(i32 223, %dx.types.Handle %th, %dx.types.Handle %sh, float %u, float %v, float undef, float undef, i32 0, i32 0)
  %value = extractvalue %dx.types.ResRet.i64 %r, 0
  ret i64 %value
}

; SampleCmpLevel keeps its reference, offset and explicit LOD.
; CHECK-LABEL: define float @sample_cmp_level(
; CHECK: %{{.*}} = call float @"feme.dx.resource.samplecmplevel.{{.*}}"(target("dx.Texture", <4 x float>, 0, 0, 0, 2) %t, target("dx.Sampler", 1) %s, <2 x float> {{%.*}}, float %ref, <2 x i32> {{%.*}}, float %lod)
; CHECK-NOT: @dx.op.sampleCmpLevel
define float @sample_cmp_level(target("dx.Texture", <4 x float>, 0, 0, 0, 2) %t, target("dx.Sampler", 1) %s, float %u, float %v, i32 %ox, float %ref, float %lod) {
  %th = call %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.Texture_v4f32_0_0_0_2t(target("dx.Texture", <4 x float>, 0, 0, 0, 2) %t)
  %sh = call %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.Sampler_1t(target("dx.Sampler", 1) %s)
  %r = call %dx.types.ResRet.f32 @dx.op.sampleCmpLevel.f32(i32 224, %dx.types.Handle %th, %dx.types.Handle %sh, float %u, float %v, float undef, float undef, i32 %ox, i32 1, i32 undef, float %ref, float %lod)
  %value = extractvalue %dx.types.ResRet.f32 %r, 0
  ret float %value
}

; TextureStoreSample stores a full texel to one sample.
; CHECK-LABEL: define void @store_sample(
; CHECK: [[C0:%.*]] = insertelement <2 x i32> poison, i32 %x, i32 0
; CHECK: [[C1:%.*]] = insertelement <2 x i32> [[C0]], i32 %y, i32 1
; CHECK: call void @"feme.dx.resource.storesample.{{.*}}"(target("dx.MSTexture", <4 x float>, 1, 0, 0, 3) %t, <2 x i32> [[C1]], <4 x float> {{%.*}}, i32 %sample)
; CHECK-NOT: @dx.op.textureStoreSample
define void @store_sample(target("dx.MSTexture", <4 x float>, 1, 0, 0, 3) %t, i32 %x, i32 %y, i32 %sample, float %a, float %b, float %c, float %d) {
  %th = call %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.MSTexture_v4f32_1_0_0_3t(target("dx.MSTexture", <4 x float>, 1, 0, 0, 3) %t)
  call void @dx.op.textureStoreSample.f32(i32 225, %dx.types.Handle %th, i32 %x, i32 %y, i32 undef, float %a, float %b, float %c, float %d, i8 15, i32 %sample)
  ret void
}

; A partial write mask cannot be expressed and is left unraised.
; CHECK-LABEL: define void @store_sample_partial(
; CHECK: call void @dx.op.textureStoreSample.f32(i32 225,
define void @store_sample_partial(target("dx.MSTexture", <4 x float>, 1, 0, 0, 3) %t, i32 %sample, float %a) {
  %th = call %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.MSTexture_v4f32_1_0_0_3t(target("dx.MSTexture", <4 x float>, 1, 0, 0, 3) %t)
  call void @dx.op.textureStoreSample.f32(i32 225, %dx.types.Handle %th, i32 0, i32 0, i32 undef, float %a, float %a, float undef, float undef, i8 3, i32 %sample)
  ret void
}

; Integer textures sample with a bias too.
; CHECK-LABEL: define i32 @sample_bias_uint(
; CHECK: [[S:%.*]] = call <4 x i32> @llvm.dx.resource.samplebias.v4i32.{{.*}}(target("dx.Texture", <4 x i32>, 0, 0, 0, 2) %t, target("dx.Sampler", 0) %s, <2 x float> {{%.*}}, float %bias, <2 x i32>
; CHECK: extractelement <4 x i32> [[S]], i64 1
define i32 @sample_bias_uint(target("dx.Texture", <4 x i32>, 0, 0, 0, 2) %t, target("dx.Sampler", 0) %s, float %u, float %v, float %bias) {
  %th = call %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.Texture_v4i32_0_0_0_2t(target("dx.Texture", <4 x i32>, 0, 0, 0, 2) %t)
  %sh = call %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.Sampler_0t(target("dx.Sampler", 0) %s)
  %r = call %dx.types.ResRet.i32 @dx.op.sampleBias.i32(i32 61, %dx.types.Handle %th, %dx.types.Handle %sh, float %u, float %v, float undef, float undef, i32 0, i32 0, i32 undef, float %bias, float undef)
  %value = extractvalue %dx.types.ResRet.i32 %r, 1
  ret i32 %value
}

declare i1 @dx.op.quadVote.i1(i32, i1, i8)
declare %dx.types.ResRet.i32 @dx.op.textureGatherRaw.i32(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, float, i32, i32)
declare %dx.types.ResRet.i64 @dx.op.textureGatherRaw.i64(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, float, i32, i32)
declare %dx.types.ResRet.f32 @dx.op.sampleCmpLevel.f32(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, float, i32, i32, i32, float, float)
declare void @dx.op.textureStoreSample.f32(i32, %dx.types.Handle, i32, i32, i32, float, float, float, float, i8, i32)
declare %dx.types.ResRet.i32 @dx.op.sampleBias.i32(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, float, i32, i32, i32, float, float)
declare %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.Texture_i32_0_0_0_2t(target("dx.Texture", i32, 0, 0, 0, 2))
declare %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.Texture_v2i32_0_0_0_2t(target("dx.Texture", <2 x i32>, 0, 0, 0, 2))
declare %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.Texture_v4f32_0_0_0_2t(target("dx.Texture", <4 x float>, 0, 0, 0, 2))
declare %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.Texture_v4i32_0_0_0_2t(target("dx.Texture", <4 x i32>, 0, 0, 0, 2))
declare %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.MSTexture_v4f32_1_0_0_3t(target("dx.MSTexture", <4 x float>, 1, 0, 0, 3))
declare %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.Sampler_0t(target("dx.Sampler", 0))
declare %dx.types.Handle @llvm.dx.resource.casthandle.s_dx.types.Handles.tdx.Sampler_1t(target("dx.Sampler", 1))
