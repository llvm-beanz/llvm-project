; RUN: feme-opt --llvm -passes=feme-dxil-raise-metadata -S %s | FileCheck %s

; Shader Model 6.6 compute, mesh and amplification entries take implicit
; derivatives. feme::dxil::MetadataRaisingPass records the shader model on
; each entry (the target triple does not survive to codegen) and tiles the
; quads of a group whose X and Y sizes are both even as 2x2 blocks; any other
; group forms quads from four consecutive flattened threads. See "W6 SM 6.6"
; in feme/docs/WARPRoadmap.md.

target datalayout = "e-m:e-p:32:32-i1:32-i8:8-i16:32-i32:32-i64:64-f16:32-f32:32-f64:64-n8:16:32:64"
target triple = "dxil-ms-dx"

; CHECK: define void @tiled() [[TILED:#[0-9]+]]
define void @tiled() {
  ret void
}

; CHECK: define void @linear() [[LINEAR:#[0-9]+]]
define void @linear() {
  ret void
}

; CHECK-DAG: attributes [[TILED]] = {{{.*}}"feme.compute.derivative.group"="quads"{{.*}}"feme.dxil.shader_model"="6.6"{{.*}}"hlsl.numthreads"="4,2,1"{{.*}}}
; Attributes print sorted, so a derivative group would precede the model.
; CHECK-DAG: attributes [[LINEAR]] = { "feme.dxil.shader_model"="6.6"{{.*}}"hlsl.numthreads"="16,1,1"{{.*}}}

!dx.version = !{!0}
!dx.valver = !{!1}
!dx.shaderModel = !{!2}
!dx.entryPoints = !{!4, !7}

!0 = !{i32 1, i32 6}
!1 = !{i32 1, i32 10}
!2 = !{!"cs", i32 6, i32 6}
!3 = !{null, null, null, null}
!4 = !{ptr @tiled, !"tiled", null, !3, !5}
!5 = !{i32 4, !6}
!6 = !{i32 4, i32 2, i32 1}
!7 = !{ptr @linear, !"linear", null, !3, !8}
!8 = !{i32 4, !9}
!9 = !{i32 16, i32 1, i32 1}