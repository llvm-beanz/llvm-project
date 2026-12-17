; RUN: feme-opt --llvm -passes=feme-dxil-raise-ops -S %s | FileCheck %s

; Covers feme::dxil::OpRaisingPass's raising of the SM 6.5 sampler feedback
; writes (raiseWriteSamplerFeedback in OpRaising.cpp): legacy `CreateHandle`
; feedback textures raise to `dx.FeedbackTexture` from their
; `SamplerFeedbackKind` extended property, and each
; `dx.op.writeSamplerFeedback{,Bias,Level,Grad}` (174-177) call becomes one
; `feme.dx.resource.writefeedback` call taking the feedback, texture and
; sampler handles, U, V, the array slice, flags (1 arrayed, 2 explicit level,
; 4 implicit derivatives), the level, the bias and dU/dx, dU/dy, dV/dx,
; dV/dy. The clamp operand is dropped.

target datalayout = "e-m:e-p:32:32-i1:32-i8:8-i16:32-i32:32-i64:64-f16:32-f32:32-f64:64-n8:16:32:64"
target triple = "dxil-unknown-shadermodel6.5-pixel"

%dx.types.Handle = type { ptr }

; CHECK-LABEL: define void @main(
define void @main(float %u, float %v, float %s, float %x) {
  ; CHECK-DAG: [[MIN:%.*]] = call target("dx.FeedbackTexture", 0, 17) @llvm.dx.resource.handlefrombinding{{.*}}(i32 0, i32 0, i32 1, i32 0, ptr null)
  ; CHECK-DAG: [[USED:%.*]] = call target("dx.FeedbackTexture", 1, 18) @llvm.dx.resource.handlefrombinding{{.*}}(i32 0, i32 1, i32 1, i32 0, ptr null)
  ; CHECK-DAG: [[TEX:%.*]] = call target("dx.Texture", <4 x float>, 0, 0, 1, 2) @llvm.dx.resource.handlefrombinding{{.*}}(i32 0, i32 0, i32 1, i32 0, ptr null)
  ; CHECK-DAG: [[ARR:%.*]] = call target("dx.Texture", <4 x float>, 0, 0, 1, 7) @llvm.dx.resource.handlefrombinding{{.*}}(i32 0, i32 1, i32 1, i32 0, ptr null)
  ; CHECK-DAG: [[SMP:%.*]] = call target("dx.Sampler", 0) @llvm.dx.resource.handlefrombinding{{.*}}(i32 0, i32 0, i32 1, i32 0, ptr null)
  %min = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 1, i32 0, i32 0, i1 false)
  %used = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 1, i32 1, i32 1, i1 false)
  %tex = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 0, i32 0, i1 false)
  %arr = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 1, i32 1, i1 false)
  %smp = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 3, i32 0, i32 0, i1 false)

  ; CHECK: call void @"feme.dx.resource.writefeedback.{{.*}}"(target("dx.FeedbackTexture", 0, 17) [[MIN]], target("dx.Texture", <4 x float>, 0, 0, 1, 2) [[TEX]], target("dx.Sampler", 0) [[SMP]], float %u, float %v, float 0.000000e+00, i32 4, float 0.000000e+00, float 0.000000e+00, float 0.000000e+00, float 0.000000e+00, float 0.000000e+00, float 0.000000e+00)
  call void @dx.op.writeSamplerFeedback(i32 174, %dx.types.Handle %min, %dx.types.Handle %tex, %dx.types.Handle %smp, float %u, float %v, float undef, float undef, float %x)
  ; CHECK: call void @"feme.dx.resource.writefeedback.{{.*}}"({{.*}} [[MIN]], {{.*}} [[TEX]], {{.*}} [[SMP]], float %u, float %v, float 0.000000e+00, i32 4, float 0.000000e+00, float %x, float 0.000000e+00, float 0.000000e+00, float 0.000000e+00, float 0.000000e+00)
  call void @dx.op.writeSamplerFeedbackBias(i32 175, %dx.types.Handle %min, %dx.types.Handle %tex, %dx.types.Handle %smp, float %u, float %v, float undef, float undef, float %x, float undef)
  ; CHECK: call void @"feme.dx.resource.writefeedback.{{.*}}"({{.*}} [[USED]], {{.*}} [[ARR]], {{.*}} [[SMP]], float %u, float %v, float %s, i32 3, float %x, float 0.000000e+00, float 0.000000e+00, float 0.000000e+00, float 0.000000e+00, float 0.000000e+00)
  call void @dx.op.writeSamplerFeedbackLevel(i32 176, %dx.types.Handle %used, %dx.types.Handle %arr, %dx.types.Handle %smp, float %u, float %v, float %s, float undef, float %x)
  ; Grad's operands are ddx0, ddx1, ddx2, ddy0, ddy1, ddy2: dU/dx, dV/dx, -,
  ; dU/dy, dV/dy, -.
  ; CHECK: call void @"feme.dx.resource.writefeedback.{{.*}}"({{.*}} [[USED]], {{.*}} [[ARR]], {{.*}} [[SMP]], float %u, float %v, float %s, i32 1, float 0.000000e+00, float 0.000000e+00, float 1.000000e+00, float 3.000000e+00, float 2.000000e+00, float 4.000000e+00)
  call void @dx.op.writeSamplerFeedbackGrad(i32 177, %dx.types.Handle %used, %dx.types.Handle %arr, %dx.types.Handle %smp, float %u, float %v, float %s, float undef, float 1.0, float 2.0, float undef, float 3.0, float 4.0, float undef, float %x)
  ; CHECK-NOT: dx.op.writeSamplerFeedback
  ret void
}

declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1)
declare void @dx.op.writeSamplerFeedback(i32, %dx.types.Handle, %dx.types.Handle, %dx.types.Handle, float, float, float, float, float)
declare void @dx.op.writeSamplerFeedbackBias(i32, %dx.types.Handle, %dx.types.Handle, %dx.types.Handle, float, float, float, float, float, float)
declare void @dx.op.writeSamplerFeedbackLevel(i32, %dx.types.Handle, %dx.types.Handle, %dx.types.Handle, float, float, float, float, float)
declare void @dx.op.writeSamplerFeedbackGrad(i32, %dx.types.Handle, %dx.types.Handle, %dx.types.Handle, float, float, float, float, float, float, float, float, float, float, float)

!dx.resources = !{!0}

!0 = !{!1, !4, null, !10}
!1 = !{!2, !3}
!2 = !{i32 0, ptr undef, !"", i32 0, i32 0, i32 1, i32 2, i32 0, !11}
!3 = !{i32 1, ptr undef, !"", i32 0, i32 1, i32 1, i32 7, i32 0, !11}
!4 = !{!5, !6}
!5 = !{i32 0, ptr undef, !"", i32 0, i32 0, i32 1, i32 17, i1 false, i1 false, i1 false, !7}
!6 = !{i32 1, ptr undef, !"", i32 0, i32 1, i32 1, i32 18, i1 false, i1 false, i1 false, !8}
!7 = !{i32 2, i32 0}
!8 = !{i32 2, i32 1}
!10 = !{!12}
!11 = !{i32 0, i32 9}
!12 = !{i32 0, ptr undef, !"", i32 0, i32 0, i32 1, i32 0, null}
