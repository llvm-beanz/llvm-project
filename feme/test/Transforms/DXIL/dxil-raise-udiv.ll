; RUN: feme-opt --llvm -passes=feme-dxil-raise-ops,verify -S %s | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-dxil-raise-ops,instcombine,verify -S %s | FileCheck %s --check-prefix=FOLD

%dx.types.twoi32 = type { i32, i32 }
%invalid = type { i32, i64 }

; CHECK-LABEL: define i32 @divide(
; CHECK: %[[ZERO:.*]] = icmp eq i32 %b, 0
; CHECK: %[[SAFE:.*]] = select i1 %[[ZERO]], i32 1, i32 %b
; CHECK: %[[QUOT:.*]] = udiv i32 %a, %[[SAFE]]
; CHECK: %[[REM:.*]] = urem i32 %a, %[[SAFE]]
; CHECK: select i1 %[[ZERO]], i32 -1, i32 %[[QUOT]]
; CHECK: select i1 %[[ZERO]], i32 -1, i32 %[[REM]]
define i32 @divide(i32 %a, i32 %b) {
  %r = call %dx.types.twoi32 @dx.op.binaryWithTwoOuts.i32(i32 43, i32 %a, i32 %b)
  %q = extractvalue %dx.types.twoi32 %r, 0
  %m = extractvalue %dx.types.twoi32 %r, 1
  %sum = add i32 %q, %m
  ret i32 %sum
}

; FOLD-LABEL: define i32 @zero(
; FOLD-NEXT: ret i32 -2
define i32 @zero(i32 %a) {
  %r = call %dx.types.twoi32 @dx.op.binaryWithTwoOuts.i32(i32 43, i32 %a, i32 0)
  %q = extractvalue %dx.types.twoi32 %r, 0
  %m = extractvalue %dx.types.twoi32 %r, 1
  %sum = add i32 %q, %m
  ret i32 %sum
}

; FOLD-LABEL: define i32 @high_bits(
; FOLD-NEXT: ret i32 -2147483648
define i32 @high_bits() {
  %r = call %dx.types.twoi32 @dx.op.binaryWithTwoOuts.i32(i32 43, i32 -1, i32 2)
  %q = extractvalue %dx.types.twoi32 %r, 0
  %m = extractvalue %dx.types.twoi32 %r, 1
  %sum = add i32 %q, %m
  ret i32 %sum
}

; CHECK-LABEL: define %invalid @wrong_shape(
; CHECK: call %invalid @dx.op.wrong(i32 43, i32 %a, i32 %b)
define %invalid @wrong_shape(i32 %a, i32 %b) {
  %r = call %invalid @dx.op.wrong(i32 43, i32 %a, i32 %b)
  ret %invalid %r
}

declare %dx.types.twoi32 @dx.op.binaryWithTwoOuts.i32(i32, i32, i32)
declare %invalid @dx.op.wrong(i32, i32, i32)
