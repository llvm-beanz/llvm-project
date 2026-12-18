; RUN: feme-opt --llvm -passes=feme-cpu-linearize,verify -S %s | FileCheck %s --check-prefix=LIN
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize -feme-cpu-wave-size=4 -S %s | FileCheck %s --check-prefix=WIDE

; `feme.stage.is_helper` (WaveIsHelperLane/IsHelperLane) must be true both for
; a lane demoted in this invocation and for a lane that entered the stage as
; a helper. Linearize's masks are relative to entry, where every lane is
; live with side effects, so it reads the entry state through
; `feme.cpu.mask.entry_helper`, which SIMDize resolves as the entry mask
; minus the side-effect mask the rasterizer passed in.

; LIN-LABEL: define void @main(
; LIN: %not.sideeffect = xor i1 %sideeffect.demote, true
; LIN: %entry.helper = call i1 @feme.cpu.mask.entry_helper()
; LIN: %no.sideeffect = or i1 %not.sideeffect, %entry.helper
; LIN: %is.helper = and i1 {{.*}}, %no.sideeffect

; WIDE-LABEL: define void @main(
; WIDE-NOT: @feme.cpu.mask.entry_helper
; WIDE: [[NOTSE:%.*]] = xor <4 x i1> %wave_sideeffect_mask, splat (i1 true)
; WIDE: [[ENTRY:%entry.helper.*]] = and <4 x i1> %wave_entry_mask, [[NOTSE]]
; WIDE: %no.sideeffect.wide = or <4 x i1> %{{.*}}, [[ENTRY]]
; WIDE: %is.helper.wide = and <4 x i1> {{.*}}, %no.sideeffect.wide
define void @main(i1 %cond) #0 {
  call void @feme.stage.demote(i1 %cond)
  %h = call i1 @feme.stage.is_helper()
  %v = zext i1 %h to i32
  call void @feme.stage.output.store.i32(i32 3, i32 0, i32 0, i32 %v, i32 0)
  ret void
}
declare void @feme.stage.demote(i1)
declare i1 @feme.stage.is_helper()
declare void @feme.stage.output.store.i32(i32, i32, i32, i32, i32)
attributes #0 = { "feme.shader.stage"="fragment" "hlsl.shader"="pixel" }