; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize -feme-cpu-wave-size=4 -S %s | FileCheck %s

; A cooperative matrix is a wave-uniform <R*C x T> vector holding the whole
; matrix; lane l owns flat elements l, l+W, l+2W, ... SIMDize therefore leaves
; element-wise arithmetic on it unwidened and only resolves the
; `feme.coopmat.*` calls SPIR-V -> LLVM produced:
;  * `splat` of a per-lane (divergent) scalar shuffles the widened scalar so
;    element k takes lane k % W's value; a uniform scalar is a plain splat.
;  * `load`/`store` copy between memory and a packed row-major entry-block
;    alloca through `feme.cpu.rt.coopmat.copy(packed, addr, stride, boundlo,
;    boundsize, rows, cols, colmajor, elemsize, tomemory, active)`, then load
;    (or after storing) the whole vector there. A matrix in a groupshared
;    array is bounded by that array even when its base is a getelementptr
;    into it. A <R*C> gather/scatter would encode the same layout, but X86
;    instruction selection of one takes seconds to minutes at the sizes
;    cooperative matrices use.
;  * A base or stride the analysis thinks is divergent (here: masked-loaded
;    under a divergent branch) is read from the first active lane, and the
;    whole access is enabled iff any lane is active.

; CHECK-LABEL: define void @uniform(
; CHECK: alloca float, i32 256, align 4
; CHECK: alloca float, i32 256, align 4
; CHECK: %s.wide = sitofp <4 x i32> %{{.*}} to <4 x float>
; CHECK: %m = shufflevector <4 x float> %s.wide, <4 x float> poison, <256 x i32> <i32 0, i32 1, i32 2, i32 3, i32 0, i32 1, i32 2, i32 3,
; CHECK: %[[ADDR:.*]] = ptrtoint ptr %shared.flat to i64
; CHECK: call void @feme.cpu.rt.coopmat.copy(ptr %[[LDP:[^,]+]], i64 %[[ADDR]], i64 64, i64 %[[ADDR]], i64 1024, i32 16, i32 16, i32 1, i32 4, i32 0, i32 1)
; CHECK: %v = load <256 x float>, ptr %[[LDP]], align 4
; CHECK: %a = fadd <256 x float> %v, %m
; CHECK: %b = fmul <256 x float> %a, splat (float 2.000000e+00)
; CHECK: %[[OFF:.*]] = getelementptr i8, ptr %shared.flat{{[0-9]*}}, i64 16
; CHECK: store <256 x float> %b, ptr %[[STP:[^,]+]], align 4
; CHECK: %[[OFFADDR:.*]] = ptrtoint ptr %[[OFF]] to i64
; CHECK: call void @feme.cpu.rt.coopmat.copy(ptr %[[STP]], i64 %[[OFFADDR]], i64 64, i64 %[[ADDR]], i64 1024, i32 16, i32 16, i32 0, i32 4, i32 1, i32 1)
; CHECK-NOT: @llvm.masked.gather
; CHECK-NOT: @llvm.masked.scatter
define void @uniform() #0 {
entry:
  %tid = call i32 @llvm.dx.thread.id.in.group(i32 0)
  %s = sitofp i32 %tid to float
  %m = call <256 x float> @feme.coopmat.splat.v256f32(float %s)
  %u = call <256 x float> @feme.coopmat.splat.v256f32(float 2.0)
  %v = call <256 x float> @feme.coopmat.load.v256f32.p3(ptr addrspace(3) @shared, i64 64, i32 16, i32 16, i32 1, i1 true)
  %a = fadd <256 x float> %v, %m
  %b = fmul <256 x float> %a, %u
  %off = getelementptr i8, ptr addrspace(3) @shared, i64 16
  call void @feme.coopmat.store.v256f32.p3(<256 x float> %b, ptr addrspace(3) %off, i64 64, i32 16, i32 16, i32 0, i1 true)
  ret void
}

; CHECK-LABEL: define void @divergent_stride(
; CHECK: %sd.wide = add <4 x i64>
; CHECK: %[[ACT:.*]] = and <4 x i1> %wave_entry_mask, %live.t.wide
; CHECK: %[[BITS:.*]] = bitcast <4 x i1> %[[ACT]] to i4
; CHECK: %[[FIRST:.*]] = call i4 @llvm.cttz.i4(i4 %[[BITS]], i1 false)
; CHECK: %[[LANE:.*]] = and i4 %[[FIRST]], 3
; CHECK: %[[STRIDE:.*]] = extractelement <4 x i64> %sd.wide, i4 %[[LANE]]
; CHECK: %[[ANY:.*]] = call i1 @llvm.vector.reduce.or.v4i1(
; CHECK: %[[ANYI:.*]] = zext i1 %[[ANY]] to i32
; CHECK: call void @feme.cpu.rt.coopmat.copy(ptr %{{.*}}, i64 %{{.*}}, i64 %[[STRIDE]], i64 %{{.*}}, i64 1024, i32 16, i32 16, i32 0, i32 4, i32 0, i32 %[[ANYI]])
; CHECK: call void @feme.cpu.rt.coopmat.copy(ptr %{{.*}}, i64 %{{.*}}, i64 64, i64 %{{.*}}, i64 1024, i32 16, i32 16, i32 0, i32 4, i32 1, i32 %{{.*}})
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