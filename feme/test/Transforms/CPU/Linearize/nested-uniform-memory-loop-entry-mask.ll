; RUN: feme-opt --llvm -passes=feme-cpu-linearize -S %s | FileCheck %s
; RUN: feme-opt --llvm -passes='feme-cpu-linearize,feme-cpu-simdize,verify' %s -o %t.bc

; A uniform child with ordinary memory operations must inherit the parent's
; active mask. The parent still executes its body once after its header mask
; becomes false, so leaving the child's memory unmasked corrupts the array.
; Exercise both a resource-dependent and a constant child trip count.

; CHECK-LABEL: define void @resource_bound(
; CHECK: outer:
; CHECK: %[[OUTER:active.header.live[0-9]*]] = and i1
; CHECK: inner:
; CHECK: %[[ENTRY:active.live[0-9]*]] = phi i1 [ %[[OUTER]], %body ]
; CHECK: %[[ACTIVE:active.header.live[0-9]*]] = and i1 %[[ENTRY]], %continue
; CHECK: inner.body:
; CHECK: call i32 @feme.cpu.masked.load.i32({{.*}}i1 %[[ACTIVE]]
; CHECK: call void @feme.cpu.masked.store.i32(
define void @resource_bound(ptr %heap, i32 %heap_count) #0 {
entry:
  %array = alloca [4 x i32], align 4
  store [4 x i32] zeroinitializer, ptr %array
  br label %outer
outer:
  %i = phi i32 [0, %entry], [%next, %latch]
  %bound = call i32 @feme.cpu.resource.load.raw.i32(ptr %heap, i32 %heap_count, i32 0, i64 0, i1 true)
  %outer.continue = icmp slt i32 %i, %bound
  br i1 %outer.continue, label %body, label %exit
body:
  br label %inner
inner:
  %j = phi i32 [0, %body], [%j.next, %inner.body]
  %continue = icmp slt i32 %j, %i
  br i1 %continue, label %inner.body, label %latch
inner.body:
  %element = getelementptr [4 x i32], ptr %array, i32 0, i32 %i
  %old = load i32, ptr %element
  %incremented = add i32 %old, 1
  store i32 %incremented, ptr %element
  %j.next = add i32 %j, 1
  br label %inner
latch:
  %next = add i32 %i, 1
  br label %outer
exit:
  ret void
}

; CHECK-LABEL: define void @constant_bound(
; CHECK: outer:
; CHECK: %[[OUTER:active.header.live[0-9]*]] = and i1
; CHECK: inner:
; CHECK: %[[ENTRY:active.live[0-9]*]] = phi i1 [ %[[OUTER]], %body ]
; CHECK: %[[ACTIVE:active.header.sideeffect[0-9]*]] = and i1
; CHECK: inner.body:
; CHECK: call void @feme.cpu.masked.store.i32({{.*}}i1 %[[ACTIVE]]
define void @constant_bound(ptr %heap, i32 %heap_count, ptr %result) #0 {
entry:
  br label %outer
outer:
  %i = phi i32 [0, %entry], [%next, %latch]
  %bound = call i32 @feme.cpu.resource.load.raw.i32(ptr %heap, i32 %heap_count, i32 0, i64 0, i1 true)
  %outer.continue = icmp slt i32 %i, %bound
  br i1 %outer.continue, label %body, label %exit
body:
  br label %inner
inner:
  %j = phi i32 [0, %body], [%j.next, %inner.body]
  %continue = icmp slt i32 %j, 2
  br i1 %continue, label %inner.body, label %latch
inner.body:
  store i32 %i, ptr %result
  %j.next = add i32 %j, 1
  br label %inner
latch:
  %next = add i32 %i, 1
  br label %outer
exit:
  ret void
}

declare i32 @feme.cpu.resource.load.raw.i32(ptr, i32, i32, i64, i1)
attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
