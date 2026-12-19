// RUN: feme-opt --feme-convert-spirv-to-llvm %s | FileCheck %s

// A ray-tracing `ShaderRecordBufferKHR` block reaches the conversion as a
// `Private` global (the import's ray lowering rewrites its storage class)
// but keeps its explicit layout. A whole-matrix load from it must honor the
// member's `MatrixStride`: each 3-component column of this `mat2x3` is
// padded to 16 bytes, not packed at 12.

// CHECK-LABEL: llvm.func @load_record_matrix
// CHECK: llvm.load %{{.*}} : !llvm.ptr -> !llvm.array<2 x struct<packed (array<3 x f32>, array<4 x i8>)>>
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.GlobalVariable @record : !spirv.ptr<!spirv.struct<(f32 [0], !spirv.array<3 x !spirv.matrix<2 x vector<3xf32>>, stride=32> [16, MatrixStride=16]), Block>, Private>
  spirv.func @load_record_matrix(%idx : si32) -> !spirv.matrix<2 x vector<3xf32>> "None" {
    %0 = spirv.mlir.addressof @record : !spirv.ptr<!spirv.struct<(f32 [0], !spirv.array<3 x !spirv.matrix<2 x vector<3xf32>>, stride=32> [16, MatrixStride=16]), Block>, Private>
    %c1 = spirv.Constant 1 : si32
    %ac = spirv.AccessChain %0[%c1, %idx] : !spirv.ptr<!spirv.struct<(f32 [0], !spirv.array<3 x !spirv.matrix<2 x vector<3xf32>>, stride=32> [16, MatrixStride=16]), Block>, Private>, si32, si32 -> !spirv.ptr<!spirv.matrix<2 x vector<3xf32>>, Private>
    %m = spirv.Load "Private" %ac : !spirv.matrix<2 x vector<3xf32>>
    spirv.ReturnValue %m : !spirv.matrix<2 x vector<3xf32>>
  }
}