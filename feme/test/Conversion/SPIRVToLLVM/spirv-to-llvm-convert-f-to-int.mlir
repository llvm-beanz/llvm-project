// RUN: feme-opt --feme-convert-spirv-to-llvm %s | FileCheck %s

// ConvertFToS/ConvertFToU lower to the saturating LLVM intrinsics, so an
// out-of-range input clamps (and NaN gives 0) instead of being poison; this
// keeps scalar and vector results consistent.

// CHECK-LABEL: llvm.func @f32_to_u32
// CHECK: llvm.call_intrinsic "llvm.fptoui.sat"(%arg0) : (f32) -> i32
// CHECK-LABEL: llvm.func @v2f32_to_s32
// CHECK: llvm.call_intrinsic "llvm.fptosi.sat"(%arg0) : (vector<2xf32>) -> vector<2xi32>
// CHECK-LABEL: llvm.func @f16_to_u32
// CHECK: llvm.call_intrinsic "llvm.fptoui.sat"(%arg0) : (f16) -> i32

// Narrow floats are decoded to f32 first: bf16 (carried as i16) widens by
// shifting its bits into the top half of an f32.
// CHECK-LABEL: llvm.func @v2bf16_to_u32(%arg0: vector<2xi16>)
// CHECK: %[[E:.*]] = llvm.zext %arg0 : vector<2xi16> to vector<2xi32>
// CHECK: %[[S:.*]] = llvm.shl %[[E]]
// CHECK: %[[F:.*]] = llvm.bitcast %[[S]] : vector<2xi32> to vector<2xf32>
// CHECK: llvm.call_intrinsic "llvm.fptoui.sat"(%[[F]]) : (vector<2xf32>) -> vector<2xi32>

// Cooperative matrices (whole-matrix vectors) use the same saturating form.
// CHECK-LABEL: llvm.func @coopmat_to_s8
// CHECK: llvm.call_intrinsic "llvm.fptosi.sat"(%arg0) : (vector<256xf32>) -> vector<256xi8>
spirv.module Logical GLSL450 requires #spirv.vce<v1.6, [Shader, Int8, Float16, CooperativeMatrixKHR, BFloat16TypeKHR, VulkanMemoryModel], [SPV_KHR_cooperative_matrix, SPV_KHR_bfloat16]> {
  spirv.func @f32_to_u32(%a : f32) -> i32 "None" {
    %0 = spirv.ConvertFToU %a : f32 to i32
    spirv.ReturnValue %0 : i32
  }
  spirv.func @v2f32_to_s32(%a : vector<2xf32>) -> vector<2xi32> "None" {
    %0 = spirv.ConvertFToS %a : vector<2xf32> to vector<2xi32>
    spirv.ReturnValue %0 : vector<2xi32>
  }
  spirv.func @f16_to_u32(%a : f16) -> i32 "None" {
    %0 = spirv.ConvertFToU %a : f16 to i32
    spirv.ReturnValue %0 : i32
  }
  spirv.func @v2bf16_to_u32(%a : vector<2xbf16>) -> vector<2xi32> "None" {
    %0 = spirv.ConvertFToU %a : vector<2xbf16> to vector<2xi32>
    spirv.ReturnValue %0 : vector<2xi32>
  }
  spirv.func @coopmat_to_s8(%a : !spirv.coopmatrix<16x16xf32, Subgroup, MatrixAcc>) -> !spirv.coopmatrix<16x16xi8, Subgroup, MatrixAcc> "None" {
    %0 = spirv.ConvertFToS %a : !spirv.coopmatrix<16x16xf32, Subgroup, MatrixAcc> to !spirv.coopmatrix<16x16xi8, Subgroup, MatrixAcc>
    spirv.ReturnValue %0 : !spirv.coopmatrix<16x16xi8, Subgroup, MatrixAcc>
  }
}