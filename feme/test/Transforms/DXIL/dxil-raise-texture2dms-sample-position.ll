; RUN: feme-opt --llvm -passes=feme-dxil-raise-ops,verify -S %s | FileCheck %s

; Covers raiseTexture2DMSGetSamplePosition (OpRaising.cpp): a
; `dx.op.texture2DMSGetSamplePosition` (75) call reads the resource's sample
; count through `getdimensions.samples` and indexes the standard Direct3D
; pattern table, which starts count N's pattern at entry N - 1.

target datalayout = "e-m:e-p:32:32-i1:32-i8:8-i16:16-i32:32-i64:64-f16:16-f32:32-f64:64-n8:16:32:64"
target triple = "dxil-ms-dx"

%dx.types.Handle = type { ptr }
%dx.types.SamplePos = type { float, float }

; CHECK-LABEL: define float @position(
; CHECK: [[D:%.*]] = call <3 x i32> @llvm.dx.resource.getdimensions.samples.xy
; CHECK: [[N:%.*]] = extractelement <3 x i32> [[D]], i32 2
; CHECK: [[BASE:%.*]] = sub i32 [[N]], 1
; CHECK: [[I:%.*]] = add i32 [[BASE]], %s
; CHECK: [[IDX:%.*]] = select i1 [[VALID:%.*]], i32 [[I]], i32 0
; CHECK-DAG: extractelement <32 x float> <float 0.000000e+00, float 2.500000e-01, float -2.500000e-01, float -1.250000e-01, {{.*}}>, i32 [[IDX]]
; CHECK-DAG: extractelement <32 x float> <float 0.000000e+00, float 2.500000e-01, float -2.500000e-01, float -3.750000e-01, {{.*}}>, i32 [[IDX]]
; CHECK-NOT: @dx.op.texture2DMSGetSamplePosition
define float @position(i32 %s) {
  %h = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 0, i32 0, i1 false)
  %p = call %dx.types.SamplePos @dx.op.texture2DMSGetSamplePosition(i32 75, %dx.types.Handle %h, i32 %s)
  %x = extractvalue %dx.types.SamplePos %p, 0
  %y = extractvalue %dx.types.SamplePos %p, 1
  %sum = fadd float %x, %y
  ret float %sum
}

declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1)
declare %dx.types.SamplePos @dx.op.texture2DMSGetSamplePosition(i32, %dx.types.Handle, i32)

!dx.resources = !{!0}
!0 = !{!1, null, null, null}
!1 = !{!2}
!2 = !{i32 0, ptr undef, !"", i32 0, i32 0, i32 1, i32 3, i32 4, !3}
!3 = !{i32 0, i32 9}
