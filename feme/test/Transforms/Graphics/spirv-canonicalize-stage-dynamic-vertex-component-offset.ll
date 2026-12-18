; RUN: feme-opt --llvm -passes=feme-graphics-canonicalize-stage -S %s | FileCheck %s

; InstCombine can split a dynamically vertex-indexed per-vertex input
; component read (`v[i].y`) into a per-vertex `[16 x i8]` GEP followed by
; a constant `i8` byte-offset GEP. Both layers must fold into one
; `feme.stage.input.load` with the dynamic vertex and component 1.

target triple = "spirv-unknown-vulkan1.3-geometry"

@v = external addrspace(7) constant [3 x <4 x float>], !spirv.Decorations !0

; CHECK-LABEL: define float @main(i32 %i)
define float @main(i32 %i) #0 {
  %vtx = getelementptr [16 x i8], ptr addrspace(7) @v, i32 %i
  %y = getelementptr i8, ptr addrspace(7) %vtx, i32 4
  ; CHECK-NOT: addrspace(7)
  ; CHECK: call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 %i)
  %r = load float, ptr addrspace(7) %y, align 4
  ret float %r
}

attributes #0 = { "feme.shader.stage"="geometry" }

!0 = !{!1}
!1 = !{i32 30, i32 0} ; Location 0