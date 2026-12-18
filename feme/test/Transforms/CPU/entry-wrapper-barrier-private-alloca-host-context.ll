; RUN: feme-opt --llvm -passes=feme-cpu-prepare,feme-cpu-lower-resources,feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=4 -S %s | FileCheck %s

; A private allocation whose address is used after a group barrier cannot
; go through the straight-line region split, which would spill the address
; into a later region after the earlier region's frame is gone. The
; continuation lowering moves the allocation itself into the per-wave
; barrier context instead. Two 4-lane copies of a 32 KiB array are too
; large for a worker thread's stack, so the wrapper carves the context out
; of the host's per-group buffer (realigned at run time) and records how
; much of that buffer it uses in `!feme.cpu.group_scratch`.

; CHECK-LABEL: define internal void @main(
; CHECK-SAME: ptr %barrier_spill, ptr %barrier_pending)
; CHECK-NOT: alloca
; CHECK: %barrier.context = getelementptr [131168 x i8], ptr %barrier_spill, i64 %{{[0-9]+}}

; CHECK-LABEL: define void @feme_cpu_entry_main(ptr %args) {
; CHECK: getelementptr inbounds nuw i8, ptr %args, i64 128
; CHECK: %[[GSPTR:[0-9]+]] = getelementptr inbounds nuw i8, ptr %args, i64 128
; CHECK-NEXT: %[[GS:[0-9]+]] = load ptr, ptr %[[GSPTR]]
; CHECK-NEXT: %[[UNALIGNED:[0-9]+]] = getelementptr inbounds i8, ptr %[[GS]], i64 31
; CHECK-NEXT: %barrier.spill = call ptr @llvm.ptrmask.p0.i64(ptr %[[UNALIGNED]], i64 -32)
; CHECK-NEXT: call void @llvm.memset.p0.i64(ptr align 32 %barrier.spill, i8 0, i64 262336, i1 false)
; CHECK-NOT: alloca [{{.*}}barrier

; CHECK: !feme.cpu.group_scratch = !{![[SCRATCH:[0-9]+]]}
; CHECK: ![[SCRATCH]] = !{i64 262367}

define void @main() #0 {
  %arr = alloca [8192 x i32], align 4
  %tid = call i32 @llvm.dx.thread.id(i32 0)
  %slot = getelementptr [8192 x i32], ptr %arr, i32 0, i32 %tid
  store i32 %tid, ptr %slot
  call void @llvm.dx.group.memory.barrier.with.group.sync()
  %v = load i32, ptr %slot
  %h = call target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap(i32 0)
  call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %h, i32 %tid, i32 poison, i32 %v)
  ret void
}
declare target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap(i32)
declare void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
declare i32 @llvm.dx.thread.id(i32)
declare void @llvm.dx.group.memory.barrier.with.group.sync()
attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="8,1,1" }