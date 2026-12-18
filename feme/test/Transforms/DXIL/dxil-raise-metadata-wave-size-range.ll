; RUN: feme-opt --llvm -passes=feme-dxil-raise-metadata -S %s | FileCheck %s

; Shader Model 6.8's ranged [WaveSize(min, max[, preferred])] is entry
; property tag 23, beside SM 6.6's single-size tag 11. Both become the
; (min, max, preferred) `hlsl.wavesize` spelling LLVM's DXILMetadataAnalysis
; expects; an omitted preferred size is 0. See "W6 SM 6.8" in
; feme/docs/WARPRoadmap.md.

target triple = "dxil-ms-dx"

; CHECK: define void @preferred() [[PREFERRED:#[0-9]+]]
define void @preferred() {
  ret void
}

; CHECK: define void @range() [[RANGE:#[0-9]+]]
define void @range() {
  ret void
}

; CHECK-DAG: attributes [[PREFERRED]] = {{{.*}}"hlsl.wavesize"="4,16,8"
; CHECK-DAG: attributes [[RANGE]] = {{{.*}}"hlsl.wavesize"="8,64,0"

!dx.shaderModel = !{!0}
!dx.entryPoints = !{!1, !5}

!0 = !{!"cs", i32 6, i32 8}
!1 = !{ptr @preferred, !"preferred", null, null, !2}
!2 = !{i32 4, !3, i32 23, !4}
!3 = !{i32 8, i32 1, i32 1}
!4 = !{i32 4, i32 16, i32 8}
!5 = !{ptr @range, !"range", null, null, !6}
!6 = !{i32 4, !3, i32 23, !7}
!7 = !{i32 8, i32 64, i32 0}