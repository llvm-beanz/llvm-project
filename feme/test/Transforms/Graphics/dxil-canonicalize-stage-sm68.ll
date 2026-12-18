; RUN: feme-opt --llvm -passes=feme-dxil-raise-metadata,feme-graphics-canonicalize-stage -S %s | FileCheck %s

; Shader Model 6.8's SV_StartVertexLocation and SV_StartInstanceLocation are
; read through the StartVertexLocation (256) and StartInstanceLocation (257)
; ops rather than the input signature. feme::dxil::MetadataRaisingPass
; appends an unpacked input for each one the entry calls, and
; feme::graphics::CanonicalizeStagePass loads it like SV_ViewID. See "W6 SM
; 6.8" in feme/docs/WARPRoadmap.md.

target triple = "dxil-ms-dx"

; The signature's output is element 0; the appended inputs follow it.
; CHECK-LABEL: define void @main()
; CHECK: [[V:%.*]] = call i32 @feme.stage.input.load.i32(i32 1, i32 0, i32 0, i32 0)
; CHECK: [[I:%.*]] = call i32 @feme.stage.input.load.i32(i32 2, i32 0, i32 0, i32 0)
; CHECK: call void @feme.stage.output.store.i32(i32 0, i32 0, i32 0, i32 [[V]], i32 0)
; CHECK: call void @feme.stage.output.store.i32(i32 0, i32 0, i32 1, i32 [[I]], i32 0)
; CHECK-NOT: call {{.*}}@dx.op.start
; CHECK: !{{[0-9]+}} = !{{.*}}SV_StartVertexLocation{{.*}}SV_StartInstanceLocation
define void @main() {
  %v = call i32 @dx.op.startVertexLocation.i32(i32 256)
  %i = call i32 @dx.op.startInstanceLocation.i32(i32 257)
  call void @dx.op.storeOutput.i32(i32 5, i32 0, i32 0, i8 0, i32 %v)
  call void @dx.op.storeOutput.i32(i32 5, i32 0, i32 0, i8 1, i32 %i)
  ret void
}

declare i32 @dx.op.startVertexLocation.i32(i32)
declare i32 @dx.op.startInstanceLocation.i32(i32)
declare void @dx.op.storeOutput.i32(i32, i32, i32, i8, i32)

!dx.shaderModel = !{!0}
!dx.entryPoints = !{!1}

!0 = !{!"vs", i32 6, i32 8}
!1 = !{ptr @main, !"main", !2, null, null}
!2 = !{null, !3, null}
!3 = !{!4}
!4 = !{i32 0, !"OUT", i8 5, i8 0, null, i8 0, i32 1, i8 2, i32 0, i8 0, null}