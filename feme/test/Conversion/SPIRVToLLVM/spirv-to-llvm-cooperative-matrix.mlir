// RUN: feme-opt --feme-convert-spirv-to-llvm %s | FileCheck %s

// Checks the SPIR-V -> LLVM lowering of cooperative matrices. A
// `!spirv.coopmatrix<RxCxT>` becomes the wave-uniform `vector<R*C x T>` holding
// the whole matrix (bf16 carried as i16), so element-wise ops lower to vector
// ops, and Workgroup loads/stores become whole-matrix `feme.coopmat.load/store`
// calls that SIMDize later widens.

// Signed/unsigned SPIR-V integer splats become signless LLVM splats.
// CHECK-LABEL: llvm.func @consts
// CHECK: llvm.mlir.constant(dense<-3> : vector<256xi8>) : vector<256xi8>

// bf16 constants are their bit pattern: 1.5 = 0x3FC0.
// CHECK-LABEL: llvm.func @bfconst
// CHECK: llvm.mlir.constant(dense<16320> : vector<256xi16>) : vector<256xi16>

// Length is the per-invocation element count: R*C / subgroup size.
// CHECK-LABEL: llvm.func @len
// CHECK: %[[N:.*]] = llvm.mlir.constant(256 : i32) : i32
// CHECK: %[[W:.*]] = llvm.call_intrinsic "llvm.spv.subgroup.size"()
// CHECK: llvm.udiv %[[N]], %[[W]] : i32

// Construct from a (possibly per-lane) scalar is a splat call SIMDize resolves.
// CHECK-LABEL: llvm.func @splat
// CHECK: llvm.call @feme.coopmat.splat.v256f32(%arg0) : (f32) -> vector<256xf32>

// CHECK-LABEL: llvm.func @sconv
// CHECK: llvm.sext %arg0 : vector<256xi8> to vector<256xi32>
// CHECK-LABEL: llvm.func @uconv
// CHECK: llvm.zext %arg0 : vector<256xi8> to vector<256xi32>

// f32 -> bf16 rounds to nearest even and quietens NaNs.
// CHECK-LABEL: llvm.func @fconv
// CHECK: llvm.fcmp "uno" %arg0, %arg0 : vector<256xf32>
// CHECK: llvm.mlir.constant(dense<32767> : vector<256xi32>)
// CHECK: llvm.trunc %{{.*}} : vector<256xi32> to vector<256xi16>

// The stride is in elements; the call takes bytes, rows, cols, column-major
// and an active mask.
// CHECK-LABEL: llvm.func @load
// CHECK: %[[S:.*]] = llvm.sext %arg1 : i32 to i64
// CHECK: %[[ESZ:.*]] = llvm.mlir.constant(4 : i64) : i64
// CHECK: %[[B:.*]] = llvm.mul %[[S]], %[[ESZ]] : i64
// CHECK: %[[CM:.*]] = llvm.mlir.constant(1 : i32) : i32
// CHECK: %[[T:.*]] = llvm.mlir.constant(true) : i1
// CHECK: llvm.call @feme.coopmat.load.v256f32.p3(%arg0, %[[B]], %{{.*}}, %{{.*}}, %[[CM]], %[[T]])

// CHECK-LABEL: llvm.func @store
// CHECK: %[[RM:.*]] = llvm.mlir.constant(0 : i32) : i32
// CHECK: llvm.call @feme.coopmat.store.v256f32.p3(%arg2, %arg0, %{{.*}}, %{{.*}}, %{{.*}}, %[[RM]], %{{.*}})

// bf16 vectors, including struct members, are carried as i16 vectors.
// CHECK-LABEL: llvm.func @bfvec(%arg0: vector<2xi16>, %arg1: !llvm.ptr<11>) -> vector<2xi16>
spirv.module Logical GLSL450 requires #spirv.vce<v1.6, [Shader, Int8, Float16, CooperativeMatrixKHR, BFloat16TypeKHR, BFloat16CooperativeMatrixKHR, VulkanMemoryModel], [SPV_KHR_cooperative_matrix, SPV_KHR_bfloat16]> {
  spirv.func @consts() -> !spirv.coopmatrix<16x16xsi8, Subgroup, MatrixA> "None" {
    %0 = spirv.Constant dense<-3> : !spirv.coopmatrix<16x16xsi8, Subgroup, MatrixA>
    spirv.ReturnValue %0 : !spirv.coopmatrix<16x16xsi8, Subgroup, MatrixA>
  }
  spirv.func @bfconst() -> !spirv.coopmatrix<16x16xbf16, Subgroup, MatrixA> "None" {
    %0 = spirv.Constant dense<1.5> : !spirv.coopmatrix<16x16xbf16, Subgroup, MatrixA>
    spirv.ReturnValue %0 : !spirv.coopmatrix<16x16xbf16, Subgroup, MatrixA>
  }
  spirv.func @len() -> i32 "None" {
    %0 = spirv.KHR.CooperativeMatrixLength : !spirv.coopmatrix<16x16xf32, Subgroup, MatrixAcc>
    spirv.ReturnValue %0 : i32
  }
  spirv.func @splat(%s : f32) -> !spirv.coopmatrix<16x16xf32, Subgroup, MatrixAcc> "None" {
    %0 = spirv.CompositeConstruct %s : (f32) -> !spirv.coopmatrix<16x16xf32, Subgroup, MatrixAcc>
    spirv.ReturnValue %0 : !spirv.coopmatrix<16x16xf32, Subgroup, MatrixAcc>
  }
  spirv.func @sconv(%a : !spirv.coopmatrix<16x16xi8, Subgroup, MatrixA>) -> !spirv.coopmatrix<16x16xi32, Subgroup, MatrixA> "None" {
    %0 = spirv.SConvert %a : !spirv.coopmatrix<16x16xi8, Subgroup, MatrixA> to !spirv.coopmatrix<16x16xi32, Subgroup, MatrixA>
    spirv.ReturnValue %0 : !spirv.coopmatrix<16x16xi32, Subgroup, MatrixA>
  }
  spirv.func @uconv(%a : !spirv.coopmatrix<16x16xi8, Subgroup, MatrixA>) -> !spirv.coopmatrix<16x16xi32, Subgroup, MatrixA> "None" {
    %0 = spirv.UConvert %a : !spirv.coopmatrix<16x16xi8, Subgroup, MatrixA> to !spirv.coopmatrix<16x16xi32, Subgroup, MatrixA>
    spirv.ReturnValue %0 : !spirv.coopmatrix<16x16xi32, Subgroup, MatrixA>
  }
  spirv.func @fconv(%a : !spirv.coopmatrix<16x16xf32, Subgroup, MatrixA>) -> !spirv.coopmatrix<16x16xbf16, Subgroup, MatrixA> "None" {
    %0 = spirv.FConvert %a : !spirv.coopmatrix<16x16xf32, Subgroup, MatrixA> to !spirv.coopmatrix<16x16xbf16, Subgroup, MatrixA>
    spirv.ReturnValue %0 : !spirv.coopmatrix<16x16xbf16, Subgroup, MatrixA>
  }
  spirv.func @load(%p : !spirv.ptr<f32, Workgroup>, %st : i32) -> !spirv.coopmatrix<16x16xf32, Subgroup, MatrixAcc> "None" {
    %0 = spirv.KHR.CooperativeMatrixLoad %p, %st, <ColumnMajor> : !spirv.ptr<f32, Workgroup>, i32 -> !spirv.coopmatrix<16x16xf32, Subgroup, MatrixAcc>
    spirv.ReturnValue %0 : !spirv.coopmatrix<16x16xf32, Subgroup, MatrixAcc>
  }
  spirv.func @store(%p : !spirv.ptr<f32, Workgroup>, %st : i32, %m : !spirv.coopmatrix<16x16xf32, Subgroup, MatrixAcc>) "None" {
    spirv.KHR.CooperativeMatrixStore %p, %m, %st, <RowMajor> : !spirv.ptr<f32, Workgroup>, !spirv.coopmatrix<16x16xf32, Subgroup, MatrixAcc>, i32
    spirv.Return
  }
  spirv.func @bfvec(%a : vector<2xbf16>, %p : !spirv.ptr<!spirv.struct<(bf16 [0], vector<2xbf16> [4])>, StorageBuffer>) -> vector<2xbf16> "None" {
    spirv.ReturnValue %a : vector<2xbf16>
  }
}
