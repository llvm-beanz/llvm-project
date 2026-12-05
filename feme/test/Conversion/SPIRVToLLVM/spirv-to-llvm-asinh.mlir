// RUN: feme-opt --feme-convert-spirv-to-llvm %s | FileCheck %s

// CHECK-LABEL: llvm.func @asinh
// CHECK: %[[ABS:.*]] = llvm.intr.fabs(%arg0)
// CHECK: %[[SQUARE:.*]] = llvm.fmul %[[ABS]], %[[ABS]]
// CHECK: %[[RADICAND:.*]] = llvm.fadd %[[SQUARE]],
// CHECK: %[[ROOT:.*]] = llvm.intr.sqrt(%[[RADICAND]])
// CHECK: %[[SUM:.*]] = llvm.fadd %[[ABS]], %[[ROOT]]
// CHECK: %[[LOG:.*]] = llvm.intr.log(%[[SUM]])
// CHECK: %[[RESULT:.*]] = llvm.intr.copysign(%[[LOG]], %arg0)
// CHECK: llvm.return %[[RESULT]]
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.func @asinh(%arg0 : vector<2xf32>) -> vector<2xf32> "None" {
    %result = spirv.GL.Asinh %arg0 : vector<2xf32>
    spirv.ReturnValue %result : vector<2xf32>
  }
}
