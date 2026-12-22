; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize -feme-cpu-wave-size=4 -S %s | FileCheck %s

; A cooperative matrix is a wave-uniform <R*C x T> vector holding the whole
; matrix; lane l owns flat elements l, l+W, l+2W, ... SIMDize therefore leaves
; element-wise arithmetic on it unwidened and only resolves the
; `feme.coopmat.*` calls SPIR-V -> LLVM produced:
;  * `splat` of a per-lane (divergent) scalar shuffles the widened scalar so
;    element k takes lane k % W's value; a uniform scalar is a plain splat.
;  * `load`/`store` become one <R*C> gather/scatter whose byte offsets encode
;    the layout: row-major (r, c) is at r*stride + c*size, column-major at
;    c*stride + r*size.
;  * A base or stride the analysis thinks is divergent (here: masked-loaded
;    under a divergent branch) is read from the first active lane, and the
;    whole access is enabled iff any lane is active.

; CHECK-LABEL: define void @uniform(
; CHECK: %s.wide = sitofp <4 x i32> %{{.*}} to <4 x float>
; CHECK: %m = shufflevector <4 x float> %s.wide, <4 x float> poison, <256 x i32> <i32 0, i32 1, i32 2, i32 3, i32 0, i32 1, i32 2, i32 3,
; CHECK: %[[CM:.*]] = getelementptr i8, ptr %shared.flat, <256 x i64> <i64 0, i64 64, i64 128, i64 192,
; CHECK-SAME: i64 960, i64 4, i64 68,
; CHECK: %v{{[0-9]*}} = call <256 x float> @llvm.masked.gather.v256f32.v256p0(<256 x ptr> align 4 %[[CM]], <256 x i1> splat (i1 true), <256 x float> poison)
; CHECK: %a = fadd <256 x float> %v{{[0-9]*}}, %m
; CHECK: %b = fmul <256 x float> %a, splat (float 2.000000e+00)
; CHECK: %[[RM:.*]] = getelementptr i8, ptr %shared.flat{{[0-9]*}}, <256 x i64> <i64 0, i64 4, i64 8, i64 12,
; CHECK: call void @llvm.masked.scatter.v256f32.v256p0(<256 x float> %b, <256 x ptr> align 4 %[[RM]], <256 x i1> splat (i1 true))
define void @uniform() #0 {
entry:
  %tid = call i32 @llvm.dx.thread.id.in.group(i32 0)
  %s = sitofp i32 %tid to float
  %m = call <256 x float> @feme.coopmat.splat.v256f32(float %s)
  %u = call <256 x float> @feme.coopmat.splat.v256f32(float 2.0)
  %v = call <256 x float> @feme.coopmat.load.v256f32.p3(ptr addrspace(3) @shared, i64 64, i32 16, i32 16, i32 1, i1 true)
  %a = fadd <256 x float> %v, %m
  %b = fmul <256 x float> %a, %u
  call void @feme.coopmat.store.v256f32.p3(<256 x float> %b, ptr addrspace(3) @shared, i64 64, i32 16, i32 16, i32 0, i1 true)
  ret void
}

; CHECK-LABEL: define void @divergent_stride(
; CHECK: %sd.wide = add <4 x i64>
; CHECK: %[[ACT:.*]] = and <4 x i1> %wave_entry_mask, %live.t.wide
; CHECK: %[[BITS:.*]] = bitcast <4 x i1> %[[ACT]] to i4
; CHECK: %[[FIRST:.*]] = call i4 @llvm.cttz.i4(i4 %[[BITS]], i1 false)
; CHECK: %[[LANE:.*]] = and i4 %[[FIRST]], 3
; CHECK: %[[STRIDE:.*]] = extractelement <4 x i64> %sd.wide, i4 %[[LANE]]
; CHECK: insertelement <256 x i64> poison, i64 %[[STRIDE]], i64 0
; CHECK: %[[ANY:.*]] = call i1 @llvm.vector.reduce.or.v4i1(
; CHECK: %[[ANYS:.*]] = insertelement <256 x i1> poison, i1 %[[ANY]], i64 0
; CHECK: call <256 x float> @llvm.masked.gather.v256f32.v256p0(
; CHECK: call void @llvm.masked.scatter.v256f32.v256p0(
define void @divergent_stride() #0 {
entry:
  %tid = call i32 @llvm.dx.thread.id.in.group(i32 0)
  %c = icmp ult i32 %tid, 2
  br i1 %c, label %t, label %end
t:
  %stride = load i64, ptr addrspace(3) @strides
  %sd = add i64 %stride, 0
  %v = call <256 x float> @feme.coopmat.load.v256f32.p3(ptr addrspace(3) @shared, i64 %sd, i32 16, i32 16, i32 0, i1 true)
  call void @feme.coopmat.store.v256f32.p3(<256 x float> %v, ptr addrspace(3) @shared2, i64 64, i32 16, i32 16, i32 0, i1 true)
  br label %end
end:
  ret void
}

@shared = internal addrspace(3) global [256 x float] undef
@shared2 = internal addrspace(3) global [256 x float] undef
@strides = internal addrspace(3) global i64 undef
declare i32 @llvm.dx.thread.id.in.group(i32)
declare <256 x float> @feme.coopmat.splat.v256f32(float) #1
declare <256 x float> @feme.coopmat.load.v256f32.p3(ptr addrspace(3), i64, i32, i32, i32, i1)
declare void @feme.coopmat.store.v256f32.p3(<256 x float>, ptr addrspace(3), i64, i32, i32, i32, i1)
attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
attributes #1 = { nounwind willreturn memory(none) }