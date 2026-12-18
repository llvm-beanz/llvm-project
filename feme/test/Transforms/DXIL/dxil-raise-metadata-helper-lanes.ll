; RUN: feme-opt --llvm -passes=feme-dxil-raise-metadata -S %s | FileCheck %s

; D3D wave operations in a pixel shader exclude helper lanes unless the entry
; carries Shader Model 6.7's [WaveOpsIncludeHelperLanes], which DXC emits as
; the `waveops-include-helper-lanes` function attribute. The pass marks the
; excluding entries `feme.wave.exclude-helper-lanes`; see "W6 SM 6.7" in
; feme/docs/WARPRoadmap.md.

target triple = "dxil-ms-dx"

; CHECK: define void @excluded() [[EXCLUDED:#[0-9]+]]
define void @excluded() {
  ret void
}

; CHECK: define void @included() [[INCLUDED:#[0-9]+]]
define void @included() #0 {
  ret void
}

; CHECK: attributes [[EXCLUDED]] = {{{.*}}"feme.wave.exclude-helper-lanes"
; CHECK-NOT: attributes [[INCLUDED]] = {{{.*}}"feme.wave.exclude-helper-lanes"
; CHECK: attributes [[INCLUDED]] = {{{.*}}"waveops-include-helper-lanes"

attributes #0 = { "waveops-include-helper-lanes" }

!dx.shaderModel = !{!0}
!dx.entryPoints = !{!1, !2}

!0 = !{!"ps", i32 6, i32 7}
!1 = !{ptr @excluded, !"excluded", null, null, null}
!2 = !{ptr @included, !"included", null, null, null}
