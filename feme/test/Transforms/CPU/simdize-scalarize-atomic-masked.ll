; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize -feme-cpu-wave-size=4 -S %s | FileCheck %s

; Each lane's atomic uses the widened side-effect mask. An inactive physical
; pointer may be invalid, so the scalar helper must skip the dereference
; rather than merely substituting the operation's identity operand.

; CHECK-LABEL: define void @main(
; CHECK: %atomicrmw.mask = and <4 x i1> %wave_sideeffect_mask, %sideeffect.t.wide
; CHECK: %lane.mask = extractelement <4 x i1> %atomicrmw.mask, i32 0
; CHECK-NEXT: call i32 @main.masked.atomicrmw(ptr @g, i32 1, i1 %lane.mask)
; CHECK-COUNT-3: call i32 @main.masked.atomicrmw(ptr @g, i32 1, i1 %{{.*}})
; CHECK-LABEL: define internal i32 @main.masked.atomicrmw(
; CHECK-SAME: ptr %[[PTR:.*]], i32 %[[VAL:.*]], i1 %[[MASK:.*]])
; CHECK: entry:
; CHECK-NEXT: br i1 %[[MASK]], label %active, label %inactive
; CHECK: active:
; CHECK-NEXT: %[[OLD:.*]] = atomicrmw add ptr %[[PTR]], i32 %[[VAL]] seq_cst
; CHECK-NEXT: ret i32 %[[OLD]]
; CHECK: inactive:
; CHECK-NEXT: ret i32 0
define void @main() #0 {
entry:
  %tid = call i32 @llvm.dx.thread.id(i32 0)
  %c = icmp eq i32 %tid, 0
  br i1 %c, label %t, label %f
t:
  %old = atomicrmw add ptr @g, i32 1 monotonic
  br label %end
f:
  br label %end
end:
  ret void
}
@g = global i32 0
declare i32 @llvm.dx.thread.id(i32)
attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
