; RUN: feme-opt --llvm -passes=feme-cpu-linearize,verify -S %s | FileCheck %s

; A nested loop advances its parent's counter. Folding the child's header
; exit into its active mask creates a new latch-to-exit edge. Exit-value
; captures must include that edge, not just the now-unreachable header relay.
; Otherwise cleanup replaces the child's final counter with poison.
; CHECK-LABEL: define void @main(
; CHECK: outer.header:
; CHECK-NEXT: %outer.counter = phi i32 [ 0, %entry ], [ %counter.lcssa.frozen, %outer.latch ]
; CHECK: %counter.lcssa.frozen = select i1 %active.live, i32 %counter, i32 %counter.lcssa
; CHECK: {{^}}exit:
; CHECK-NEXT: store i32 %outer.counter, ptr %out
define void @main(ptr %out) #0 {
entry:
  br label %outer.header

outer.header:
  %outer.counter = phi i32 [ 0, %entry ], [ %result, %outer.latch ]
  %outer.more = icmp slt i32 %outer.counter, 10
  br i1 %outer.more, label %inner.preheader, label %outer.exit

inner.preheader:
  br label %inner.header

inner.header:
  %previous = phi i32 [ %outer.counter, %inner.preheader ], [ %counter, %inner.latch ]
  %counter = add i32 %previous, 1
  %inner.more = icmp slt i32 %counter, 10
  br i1 %inner.more, label %body, label %inner.exit

inner.exit:
  br label %Flow1

body:
  %unused = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
  br label %Flow1

Flow1:
  %inner.done = phi i1 [ true, %inner.exit ], [ false, %body ]
  br i1 %inner.done, label %inner.merge, label %inner.latch

inner.latch:
  br label %inner.header

inner.merge:
  br label %Flow3

outer.exit:
  br label %Flow3

Flow3:
  %result = phi i32 [ %counter, %inner.merge ], [ %outer.counter, %outer.exit ]
  %outer.done = phi i1 [ false, %inner.merge ], [ true, %outer.exit ]
  br i1 %outer.done, label %exit, label %outer.latch

outer.latch:
  br label %outer.header

exit:
  store i32 %outer.counter, ptr %out
  ret void
}

; Complete/fold the active-mask PHIs only after freezing captured values,
; including when the loop's mask turns out to be uniformly true.
; CHECK-LABEL: define void @uniform_mask(
; CHECK: uniform.exit:
; CHECK: store i32 %{{.*}}, ptr %out
define void @uniform_mask(ptr %out) #0 {
entry:
  br label %header
header:
  %iteration = phi i32 [ 0, %entry ], [ %next, %latch ]
  %more = icmp slt i32 %iteration, 10
  br i1 %more, label %body, label %uniform.exit
body:
  %unused = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
  br label %latch
latch:
  %next = add i32 %iteration, 1
  br label %header
uniform.exit:
  store i32 %iteration, ptr %out
  ret void
}

declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
attributes #0 = { "feme.shader.stage"="fragment" "feme.cpu.wavesize"="4" }
