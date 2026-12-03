; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,verify -S %s -o /dev/null

; Exit capture from the first loop makes the later memory-dependent resource
; exit divergent. Prove its closed prefix before choosing single-exit lowering.
; Reduced from stable-colorgrid-modulo-double-always-false-discard.

define void @main(i1 %more, i1 %take, ptr %values, ptr %heap) #0 {
entry:
  br label %bb84
bb84:
  br label %Flow20
Flow20:
  %first = call float @feme.cpu.resource.load.raw.f32(
      ptr %heap, i32 1, i32 0, i64 0, i1 true)
  %keep.first = fcmp ule float %first, 0.0
  br i1 %keep.first, label %bb108, label %Flow20.Flow21_crit_edge
Flow20.Flow21_crit_edge:
  br label %Flow21
bb108:
  %input = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
  %stop.first = fcmp ugt float %input, 0.0
  br label %Flow21
Flow18._crit_edge:
  br label %bb84
Flow21:
  %exit.first = phi i1 [%stop.first, %bb108], [true, %Flow20.Flow21_crit_edge]
  br i1 %exit.first, label %bb155, label %Flow18._crit_edge
bb155:
  br i1 %more, label %bb180, label %.Flow10_crit_edge
.Flow10_crit_edge:
  br label %Flow10
bb180:
  %value = load float, ptr %values, align 4
  %skip.exit = fcmp ult float %value, 0.0
  br i1 %take, label %bb192, label %Flow10
Flow10:
  %exit.second = phi i1 [true, %.Flow10_crit_edge], [%stop.second, %bb192],
                       [%skip.exit, %bb180]
  br i1 %exit.second, label %loop.exit.guard7, label %Flow10._crit_edge
Flow10._crit_edge:
  br label %bb155
bb192:
  %second = call float @feme.cpu.resource.load.raw.f32(
      ptr %heap, i32 1, i32 0, i64 0, i1 true)
  %stop.second = fcmp ule float %second, 0.0
  br label %Flow10
loop.exit.guard7:
  ret void
}

declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
declare float @feme.cpu.resource.load.raw.f32(ptr, i32, i32, i64, i1)
attributes #0 = { "feme.shader.stage"="fragment" }
