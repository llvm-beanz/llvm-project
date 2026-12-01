; RUN: feme-opt --llvm -passes=feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=4 -S %s | FileCheck %s

; A self-loop containing a barrier yields every iteration.
; CHECK-LABEL: define internal void @main(
; CHECK: barrier.dispatch:
; CHECK: switch i32
; CHECK: fence syncscope("singlethread") acq_rel
; CHECK: store i32 1, ptr %barrier.pc
; CHECK: store i1 true, ptr %barrier_pending
; CHECK-NEXT: ret void
; CHECK-LABEL: define void @feme_cpu_entry_main(
; CHECK: barrier.phase:
; CHECK: call void @main(
; CHECK: br i1 {{.*}}, label %barrier.phase, label %barrier.complete
define void @main() #0 {
entry:
  br label %header

header:
  %i = phi i32 [ 0, %entry ], [ %i.next, %header ]
  call void @llvm.dx.group.memory.barrier.with.group.sync()
  %i.next = add i32 %i, 1
  %cond = icmp ult i32 %i.next, 4
  br i1 %cond, label %header, label %after

after:
  ret void
}
declare void @llvm.dx.group.memory.barrier.with.group.sync()
attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="8,1,1" }
