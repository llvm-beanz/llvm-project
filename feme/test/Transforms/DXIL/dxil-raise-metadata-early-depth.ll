; RUN: feme-opt --llvm -passes=feme-dxil-raise-metadata -S %s | FileCheck %s

; HLSL's `[earlydepthstencil]` sets `ShaderFlags::ForceEarlyDepthStencil`
; (bit 3) in the entry's `ShaderFlagsTag` (0) property. The pass carries it
; as `feme.fragment.early_fragment_tests`, the attribute SPIR-V's
; `EarlyFragmentTests` execution mode also produces; other flags do not.

target triple = "dxil-ms-dx"

; CHECK: define void @early() [[EARLY:#[0-9]+]]
define void @early() {
  ret void
}

; CHECK: define void @late() [[LATE:#[0-9]+]]
define void @late() {
  ret void
}

; CHECK: attributes [[EARLY]] = { "feme.dxil.shader_model"="6.0" "feme.fragment.early_fragment_tests" "feme.shader.stage"="fragment"
; CHECK: attributes [[LATE]] = { "feme.dxil.shader_model"="6.0" "feme.shader.stage"="fragment" "feme.wave.exclude-helper-lanes" "hlsl.shader"="pixel" }

!dx.shaderModel = !{!0}
!dx.entryPoints = !{!1, !3}

!0 = !{!"ps", i32 6, i32 0}
!1 = !{ptr @early, !"early", null, null, !2}
!2 = !{i32 0, i64 24}
!3 = !{ptr @late, !"late", null, null, !4}
!4 = !{i32 0, i64 16}
