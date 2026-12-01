; RUN: feme-opt --llvm -passes=feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=4 -S %s | FileCheck %s

; The branch's merge phi survives suspension through the per-wave context.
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
  %gid = call i32 @llvm.dx.group.id(i32 0)
  %cond = icmp eq i32 %gid, 0
  br i1 %cond, label %a, label %b
a:
  call void @llvm.dx.group.memory.barrier.with.group.sync()
  br label %exit
b:
  br label %exit
exit:
  %val = phi i32 [ 1, %a ], [ 2, %b ]
  %doubled = mul i32 %val, 2
  ret void
}
declare i32 @llvm.dx.group.id(i32)
declare void @llvm.dx.group.memory.barrier.with.group.sync()
attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="8,1,1" }
