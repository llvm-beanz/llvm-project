// RUN: feme-opt --feme-convert-spirv-to-llvm --split-input-file %s | FileCheck %s

// Tightening the trailing vec3 must not shrink a sibling matrix's explicitly
// padded columns: element stride is 60, but matrix column stride is still 16.
// CHECK-LABEL: llvm.func @read_padded_matrix
// CHECK: llvm.getelementptr inbounds
// CHECK-SAME: array<3 x struct<"feme.tight_vector.f32x3.pad4", (array<3 x f32>, array<4 x i8>)>>
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.GlobalVariable @padded_matrix bind(0, 4) : !spirv.ptr<!spirv.struct<(i32 [0], !spirv.rtarray<!spirv.struct<(!spirv.matrix<3 x vector<3xf32>> [0, ColMajor, MatrixStride=16], vector<3xf32> [48])>, stride=60> [4]), BufferBlock>, Uniform>
  spirv.func @read_padded_matrix(%idx : i32) -> f32 "None" {
    %p = spirv.mlir.addressof @padded_matrix : !spirv.ptr<!spirv.struct<(i32 [0], !spirv.rtarray<!spirv.struct<(!spirv.matrix<3 x vector<3xf32>> [0, ColMajor, MatrixStride=16], vector<3xf32> [48])>, stride=60> [4]), BufferBlock>, Uniform>
    %zero = spirv.Constant 0 : i32
    %one = spirv.Constant 1 : i32
    %q = spirv.AccessChain %p[%one, %idx, %zero, %one, %one] : !spirv.ptr<!spirv.struct<(i32 [0], !spirv.rtarray<!spirv.struct<(!spirv.matrix<3 x vector<3xf32>> [0, ColMajor, MatrixStride=16], vector<3xf32> [48])>, stride=60> [4]), BufferBlock>, Uniform>, i32, i32, i32, i32, i32 -> !spirv.ptr<f32, Uniform>
    %v = spirv.Load "Uniform" %q : f32
    spirv.ReturnValue %v : f32
  }
}

// -----

// The packed container can put a naturally 16-byte-aligned array at byte eight,
// including when an explicit gap precedes it.
// CHECK-LABEL: llvm.func @read_unaligned_array_gap
// CHECK: llvm.call_intrinsic "llvm.spv.resource.handlefrombinding"
// CHECK-SAME: !llvm.target<"spirv.VulkanBuffer"
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.GlobalVariable @unaligned_array bind(0, 2) : !spirv.ptr<!spirv.struct<(!spirv.struct<(f32 [0])> [0], !spirv.rtarray<!spirv.matrix<4 x vector<4xf32>>, stride=64> [8, ColMajor, MatrixStride=16]), BufferBlock>, Uniform>
  spirv.func @read_unaligned_array_gap() -> f32 "None" {
    %p = spirv.mlir.addressof @unaligned_array : !spirv.ptr<!spirv.struct<(!spirv.struct<(f32 [0])> [0], !spirv.rtarray<!spirv.matrix<4 x vector<4xf32>>, stride=64> [8, ColMajor, MatrixStride=16]), BufferBlock>, Uniform>
    %zero = spirv.Constant 0 : i32
    %q = spirv.AccessChain %p[%zero, %zero] : !spirv.ptr<!spirv.struct<(!spirv.struct<(f32 [0])> [0], !spirv.rtarray<!spirv.matrix<4 x vector<4xf32>>, stride=64> [8, ColMajor, MatrixStride=16]), BufferBlock>, Uniform>, i32, i32 -> !spirv.ptr<f32, Uniform>
    %v = spirv.Load "Uniform" %q : f32
    spirv.ReturnValue %v : f32
  }
}

// -----

// A runtime-array element ending in vec3 must fit its declared scalar stride,
// rather than silently retaining the vector's ABI-rounded size.
// CHECK-LABEL: llvm.func @read_scalar_struct_array
// CHECK: llvm.call_intrinsic "llvm.spv.resource.handlefrombinding"
// CHECK-SAME: array<0 x struct<packed (struct<"feme.tight_vector.f32x3", (array<3 x f32>)>)>>
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.GlobalVariable @struct_array bind(0, 3) : !spirv.ptr<!spirv.struct<(i32 [0], !spirv.rtarray<!spirv.struct<(vector<3xf32> [0])>, stride=12> [4]), BufferBlock>, Uniform>
  spirv.func @read_scalar_struct_array(%idx : i32) -> vector<3xf32> "None" {
    %p = spirv.mlir.addressof @struct_array : !spirv.ptr<!spirv.struct<(i32 [0], !spirv.rtarray<!spirv.struct<(vector<3xf32> [0])>, stride=12> [4]), BufferBlock>, Uniform>
    %zero = spirv.Constant 0 : i32
    %one = spirv.Constant 1 : i32
    %q = spirv.AccessChain %p[%one, %idx, %zero] : !spirv.ptr<!spirv.struct<(i32 [0], !spirv.rtarray<!spirv.struct<(vector<3xf32> [0])>, stride=12> [4]), BufferBlock>, Uniform>, i32, i32, i32 -> !spirv.ptr<vector<3xf32>, Uniform>
    %v = spirv.Load "Uniform" %q : vector<3xf32>
    spirv.ReturnValue %v : vector<3xf32>
  }
  // CHECK-LABEL: llvm.func @read_scalar_struct_component
  // CHECK: llvm.getelementptr inbounds
  // CHECK-SAME: !llvm.array<0 x struct<packed (struct<"feme.tight_vector.f32x3", (array<3 x f32>)>)>>
  // CHECK: llvm.load %{{.*}} : !llvm.ptr<12> -> f32
  spirv.func @read_scalar_struct_component(%idx : i32) -> f32 "None" {
    %p = spirv.mlir.addressof @struct_array : !spirv.ptr<!spirv.struct<(i32 [0], !spirv.rtarray<!spirv.struct<(vector<3xf32> [0])>, stride=12> [4]), BufferBlock>, Uniform>
    %zero = spirv.Constant 0 : i32
    %one = spirv.Constant 1 : i32
    %q = spirv.AccessChain %p[%one, %idx, %zero, %one] : !spirv.ptr<!spirv.struct<(i32 [0], !spirv.rtarray<!spirv.struct<(vector<3xf32> [0])>, stride=12> [4]), BufferBlock>, Uniform>, i32, i32, i32, i32 -> !spirv.ptr<f32, Uniform>
    %v = spirv.Load "Uniform" %q : f32
    spirv.ReturnValue %v : f32
  }
}
