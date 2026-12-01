; RUN: feme-opt --llvm -passes=feme-cpu-linearize -S %s | FileCheck %s

; A resource-dependent body exit does not make the single-check lowering
; appropriate when ordinary memory also feeds loop control. Keep this
; shape on whole-body lowering, which handles the masked induction load.
; Reduced from stable-binarysearch-tree-nested-if-and-conditional.
; CHECK-LABEL: define void @main(
; CHECK: call i32 @feme.cpu.masked.load.i32(
; CHECK: ret void

define void @main(i1 %take, ptr %values, ptr %heap) {
entry:
  br label %header
header:
  %index = phi i32 [0, %entry], [%next, %Flow.back]
  %more = icmp slt i32 %index, 10
  br i1 %more, label %body, label %header.exit
header.exit:
  br label %Flow
body:
  %value = load i32, ptr %values
  br i1 %take, label %read.check, label %Flow1
read.check:
  %limit = call float @feme.cpu.resource.load.raw.f32(
      ptr %heap, i32 1, i32 0, i64 0, i1 true)
  %stop = fcmp ule float 0.0, %limit
  br label %Flow1
Flow1:
  %leave = phi i1 [%stop, %read.check], [false, %body]
  br label %Flow
Flow:
  %next = phi i32 [%value, %Flow1], [0, %header.exit]
  %exit = phi i1 [%leave, %Flow1], [true, %header.exit]
  br i1 %exit, label %done, label %Flow.back
Flow.back:
  br label %header
done:
  ret void
}
declare float @feme.cpu.resource.load.raw.f32(ptr, i32, i32, i64, i1)
