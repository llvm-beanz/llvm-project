; RUN: feme-opt --llvm -passes=feme-cpu-simdize -feme-cpu-wave-size=4 -S %s | FileCheck %s

; Reconstruct nested aggregates, including vector leaves, before each lane's
; private store. Preserve the whole volatile access and its memory metadata.

%Record = type { i8, [2 x i32], <2 x float> }

; CHECK-LABEL: define void @main(
; CHECK: alloca [4 x %Record], align 16
; CHECK: alloca [4 x [1 x %Record]], align 16
; CHECK-COUNT-4: store volatile %Record {{.*}}, ptr {{.*}}, align 16, !nontemporal ![[NT:[0-9]+]]
; CHECK-COUNT-4: store %Record {{.*}}, ptr {{.*}}, align 16
; CHECK-NOT: store %Record
; CHECK: ret void
; CHECK: ![[NT]] = !{i32 1}
define void @main() #0 {
  %scratch = alloca %Record, align 16
  %array = alloca [1 x %Record], align 16
  %slot = getelementptr [1 x %Record], ptr %array, i32 0, i32 0
  %tid = call i32 @llvm.dx.thread.id(i32 0)
  %tag = trunc i32 %tid to i8
  %next = add i32 %tid, 1
  %a0 = insertvalue [2 x i32] poison, i32 %tid, 0
  %a1 = insertvalue [2 x i32] %a0, i32 %next, 1
  %f = uitofp i32 %tid to float
  %v0 = insertelement <2 x float> poison, float %f, i32 0
  %v1 = insertelement <2 x float> %v0, float 1.0, i32 1
  %r0 = insertvalue %Record poison, i8 %tag, 0
  %r1 = insertvalue %Record %r0, [2 x i32] %a1, 1
  %r2 = insertvalue %Record %r1, <2 x float> %v1, 2
  store volatile %Record %r2, ptr %scratch, align 16, !nontemporal !0
  store %Record %r2, ptr %slot, align 16
  ret void
}

declare i32 @llvm.dx.thread.id(i32)
attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
!0 = !{i32 1}
