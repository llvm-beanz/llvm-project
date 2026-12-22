// RUN: feme-opt --feme-convert-spirv-to-llvm %s | FileCheck %s

// Checks the SPIR-V -> LLVM lowering of SPV_EXT_cooperative_matrix_maintenance1
// on small matrices so the shuffle masks and reduction orders stay readable.
// A 2x3 matrix is the row-major vector [a00 a01 a02 a10 a11 a12].

// Converting the use alone is the identity.
// CHECK-LABEL: llvm.func @use
// CHECK-NEXT: llvm.return %arg0 : vector<6xf32>

// Transposing 2x3 -> 3x2: result (r, c) is source (c, r), so the result
// [a00 a10 a01 a11 a02 a12] gathers source elements 0 3 1 4 2 5.
// CHECK-LABEL: llvm.func @transpose
// CHECK-NEXT: llvm.shufflevector %arg0, %arg0 [0, 3, 1, 4, 2, 5] : vector<6xf32>

// A transposing type conversion is split into the conversion followed by the
// transposing use conversion. (The conversion ops' verifiers require the same
// shape on both sides, so only square matrices can be transposed this way.)
// CHECK-LABEL: llvm.func @convert_transpose
// CHECK: %[[C:.*]] = llvm.fpext %arg0 : vector<4xf16> to vector<4xf32>
// CHECK: llvm.shufflevector %[[C]], %[[C]] [0, 2, 1, 3] : vector<4xf32>

// Element Index of this invocation is flat element Index * W + lane.
// CHECK-LABEL: llvm.func @coord
// CHECK: %[[W:.*]] = llvm.call_intrinsic "llvm.spv.subgroup.size"()
// CHECK: %[[L:.*]] = llvm.call_intrinsic "llvm.spv.subgroup.local.invocation.id"()
// CHECK: %[[M:.*]] = llvm.mul %arg1, %[[W]] : i32
// CHECK: %[[F:.*]] = llvm.add %[[M]], %[[L]] : i32
// CHECK: %[[C3:.*]] = llvm.mlir.constant(3 : i32) : i32
// CHECK: %[[R:.*]] = llvm.udiv %[[F]], %[[C3]] : i32
// CHECK: %[[COL:.*]] = llvm.urem %[[F]], %[[C3]] : i32
// CHECK: llvm.insertelement %[[R]]
// CHECK: llvm.insertelement %[[COL]]

// Reductions combine pairwise in place in an entry-block copy of the matrix,
// one loop nest per tree level: level s loops over the groups, and within a
// group over members k = 0, 2s, 4s, ... while k < K - s, combining member k
// with member k + s. A last loop copies each group's first member into the
// result's elements of a second copy, which is loaded whole.
// Row reduction of 2x3: 2 groups of 3; level 1 combines (0, 1), level 2
// combines (0, 2).
// CHECK-LABEL: llvm.func @reduce_row
// CHECK: %[[WORK:.*]] = llvm.alloca %{{.*}} x vector<6xf32>
// CHECK: %[[OUT:.*]] = llvm.alloca %{{.*}} x vector<6xf32>
// CHECK: llvm.store %arg0, %[[WORK]] : vector<6xf32>
// CHECK: ^bb1(%[[G1:.*]]: i32):
// CHECK: %[[NG1:.*]] = llvm.mlir.constant(2 : i32)
// CHECK: llvm.icmp "ult" %[[G1]], %[[NG1]]
// CHECK: ^bb3(%[[K1:.*]]: i32):
// CHECK: %[[NK1:.*]] = llvm.mlir.constant(2 : i32)
// CHECK: llvm.icmp "ult" %[[K1]], %[[NK1]]
// CHECK: %[[TO1:.*]] = llvm.getelementptr %[[WORK]][%{{.*}}] : (!llvm.ptr, i32) -> !llvm.ptr, f32
// CHECK: %[[FROM1:.*]] = llvm.getelementptr %[[WORK]][%{{.*}}] : (!llvm.ptr, i32) -> !llvm.ptr, f32
// CHECK: %[[A1:.*]] = llvm.load %[[TO1]] : !llvm.ptr -> f32
// CHECK: %[[B1:.*]] = llvm.load %[[FROM1]] : !llvm.ptr -> f32
// CHECK: %[[S1:.*]] = llvm.call @add(%[[A1]], %[[B1]])
// CHECK: llvm.store %[[S1]], %[[TO1]] : f32, !llvm.ptr
// CHECK: %[[STEP1:.*]] = llvm.mlir.constant(2 : i32)
// CHECK: llvm.add %[[K1]], %[[STEP1]]
// CHECK: ^bb9(%[[K2:.*]]: i32):
// CHECK: %[[NK2:.*]] = llvm.mlir.constant(1 : i32)
// CHECK: llvm.icmp "ult" %[[K2]], %[[NK2]]
// CHECK: llvm.call @add
// CHECK: %[[STEP2:.*]] = llvm.mlir.constant(4 : i32)
// CHECK: llvm.add %[[K2]], %[[STEP2]]
// CHECK: ^bb13(%[[J:.*]]: i32):
// CHECK: %[[NJ:.*]] = llvm.mlir.constant(6 : i32)
// CHECK: llvm.icmp "ult" %[[J]], %[[NJ]]
// CHECK: %[[SRC:.*]] = llvm.getelementptr %[[WORK]]
// CHECK: %[[E:.*]] = llvm.load %[[SRC]] : !llvm.ptr -> f32
// CHECK: %[[DST:.*]] = llvm.getelementptr %[[OUT]][%[[J]]]
// CHECK: llvm.store %[[E]], %[[DST]]
// CHECK: %[[R:.*]] = llvm.load %[[OUT]] : !llvm.ptr -> vector<6xf32>
// CHECK: llvm.return %[[R]]
// CHECK-NOT: llvm.call @add

// Column reduction of 2 rows is a single level.
// CHECK-LABEL: llvm.func @reduce_col
// CHECK-COUNT-1: llvm.call @add
// CHECK-NOT: llvm.call @add
// CHECK: llvm.return

// Row|Column reduces all 6 elements as one group: levels 1, 2 and 4.
// CHECK-LABEL: llvm.func @reduce_all
// CHECK-COUNT-3: llvm.call @add
// CHECK-NOT: llvm.call @add
// CHECK: llvm.return

// 2x2 reduction of a 2x4 matrix: 2 groups of 4 members; group g starts at
// element 2g and member k is at (k / 2) * 4 + k % 2. Two levels.
// CHECK-LABEL: llvm.func @reduce_2x2
// CHECK-COUNT-2: llvm.call @add
// CHECK-NOT: llvm.call @add
// CHECK: llvm.return %{{.*}} : vector<2xf32>

// Per-element op: loop i < Length over flat element i * W + lane, passing
// row, column, the element and the matching element of matrix operands.
// CHECK-LABEL: llvm.func @per_element
// CHECK: %[[W:.*]] = llvm.call_intrinsic "llvm.spv.subgroup.size"()
// CHECK: %[[L:.*]] = llvm.call_intrinsic "llvm.spv.subgroup.local.invocation.id"()
// CHECK: %[[N:.*]] = llvm.udiv %{{.*}}, %[[W]] : i32
// CHECK: llvm.br ^[[H:.*]](%{{.*}}, %arg0 : i32, vector<6xf32>)
// CHECK: ^[[H]](%[[I:.*]]: i32, %[[ACC:.*]]: vector<6xf32>):
// CHECK: %[[IN:.*]] = llvm.icmp "ult" %[[I]], %[[N]] : i32
// CHECK: llvm.cond_br %[[IN]], ^[[B:.*]], ^[[X:.*]]
// CHECK: ^[[B]]:
// CHECK: %[[IW:.*]] = llvm.mul %[[I]], %[[W]] : i32
// CHECK: %[[F:.*]] = llvm.add %[[IW]], %[[L]] : i32
// CHECK: %[[R:.*]] = llvm.udiv %[[F]], %{{.*}} : i32
// CHECK: %[[C:.*]] = llvm.urem %[[F]], %{{.*}} : i32
// CHECK: %[[E:.*]] = llvm.call @feme.coopmat.extract.v6f32(%arg0, %[[I]])
// CHECK: %[[E2:.*]] = llvm.call @feme.coopmat.extract.v6f32(%arg1, %[[I]])
// CHECK: %[[V:.*]] = llvm.call @scale(%[[R]], %[[C]], %[[E]], %[[E2]], %arg2)
// CHECK: %[[NA:.*]] = llvm.call @feme.coopmat.insert.v6f32(%[[ACC]], %[[V]], %[[I]])
// CHECK: llvm.br ^[[H]](%{{.*}}, %[[NA]] : i32, vector<6xf32>)
// CHECK: ^[[X]]:
// CHECK: llvm.return %[[ACC]] : vector<6xf32>
spirv.module Logical GLSL450 requires #spirv.vce<v1.6, [Shader, Float16, CooperativeMatrixKHR, CooperativeMatrixConversionsEXT, CooperativeMatrixReductionsEXT, CooperativeMatrixPerElementOperationsEXT, VulkanMemoryModel], [SPV_KHR_cooperative_matrix, SPV_EXT_cooperative_matrix_maintenance1]> {
  spirv.func @add(%a: f32, %b: f32) -> f32 "None" {
    %0 = spirv.FAdd %a, %b : f32
    spirv.ReturnValue %0 : f32
  }
  spirv.func @scale(%r: i32, %c: i32, %e: f32, %o: f32, %s: f32) -> f32 "None" {
    %0 = spirv.FMul %e, %s : f32
    spirv.ReturnValue %0 : f32
  }
  spirv.func @use(%m: !spirv.coopmatrix<2x3xf32, Subgroup, MatrixAcc>) -> !spirv.coopmatrix<2x3xf32, Subgroup, MatrixA> "None" {
    %0 = spirv.EXT.CooperativeMatrixConvertUse %m : !spirv.coopmatrix<2x3xf32, Subgroup, MatrixAcc> to !spirv.coopmatrix<2x3xf32, Subgroup, MatrixA>
    spirv.ReturnValue %0 : !spirv.coopmatrix<2x3xf32, Subgroup, MatrixA>
  }
  spirv.func @transpose(%m: !spirv.coopmatrix<2x3xf32, Subgroup, MatrixAcc>) -> !spirv.coopmatrix<3x2xf32, Subgroup, MatrixB> "None" {
    %0 = spirv.EXT.CooperativeMatrixConvertUse %m {cooperative_matrix_transpose_ext} : !spirv.coopmatrix<2x3xf32, Subgroup, MatrixAcc> to !spirv.coopmatrix<3x2xf32, Subgroup, MatrixB>
    spirv.ReturnValue %0 : !spirv.coopmatrix<3x2xf32, Subgroup, MatrixB>
  }
  spirv.func @convert_transpose(%m: !spirv.coopmatrix<2x2xf16, Subgroup, MatrixAcc>) -> !spirv.coopmatrix<2x2xf32, Subgroup, MatrixB> "None" {
    %0 = spirv.FConvert %m {cooperative_matrix_transpose_ext} : !spirv.coopmatrix<2x2xf16, Subgroup, MatrixAcc> to !spirv.coopmatrix<2x2xf32, Subgroup, MatrixB>
    spirv.ReturnValue %0 : !spirv.coopmatrix<2x2xf32, Subgroup, MatrixB>
  }
  spirv.func @coord(%m: !spirv.coopmatrix<2x3xf32, Subgroup, MatrixAcc>, %i: i32) -> vector<2xi32> "None" {
    %0 = spirv.EXT.CooperativeMatrixGetCoordinate %m, %i : !spirv.coopmatrix<2x3xf32, Subgroup, MatrixAcc>, i32 -> vector<2xi32>
    spirv.ReturnValue %0 : vector<2xi32>
  }
  spirv.func @reduce_row(%m: !spirv.coopmatrix<2x3xf32, Subgroup, MatrixAcc>) -> !spirv.coopmatrix<2x3xf32, Subgroup, MatrixAcc> "None" {
    %0 = spirv.EXT.CooperativeMatrixReduce %m, <Row>, @add : !spirv.coopmatrix<2x3xf32, Subgroup, MatrixAcc> -> !spirv.coopmatrix<2x3xf32, Subgroup, MatrixAcc>
    spirv.ReturnValue %0 : !spirv.coopmatrix<2x3xf32, Subgroup, MatrixAcc>
  }
  spirv.func @reduce_col(%m: !spirv.coopmatrix<2x3xf32, Subgroup, MatrixAcc>) -> !spirv.coopmatrix<2x3xf32, Subgroup, MatrixAcc> "None" {
    %0 = spirv.EXT.CooperativeMatrixReduce %m, <Column>, @add : !spirv.coopmatrix<2x3xf32, Subgroup, MatrixAcc> -> !spirv.coopmatrix<2x3xf32, Subgroup, MatrixAcc>
    spirv.ReturnValue %0 : !spirv.coopmatrix<2x3xf32, Subgroup, MatrixAcc>
  }
  spirv.func @reduce_all(%m: !spirv.coopmatrix<2x3xf32, Subgroup, MatrixAcc>) -> !spirv.coopmatrix<2x3xf32, Subgroup, MatrixAcc> "None" {
    %0 = spirv.EXT.CooperativeMatrixReduce %m, <Row|Column>, @add : !spirv.coopmatrix<2x3xf32, Subgroup, MatrixAcc> -> !spirv.coopmatrix<2x3xf32, Subgroup, MatrixAcc>
    spirv.ReturnValue %0 : !spirv.coopmatrix<2x3xf32, Subgroup, MatrixAcc>
  }
  spirv.func @reduce_2x2(%m: !spirv.coopmatrix<2x4xf32, Subgroup, MatrixAcc>) -> !spirv.coopmatrix<1x2xf32, Subgroup, MatrixAcc> "None" {
    %0 = spirv.EXT.CooperativeMatrixReduce %m, <Reduce2x2>, @add : !spirv.coopmatrix<2x4xf32, Subgroup, MatrixAcc> -> !spirv.coopmatrix<1x2xf32, Subgroup, MatrixAcc>
    spirv.ReturnValue %0 : !spirv.coopmatrix<1x2xf32, Subgroup, MatrixAcc>
  }
  spirv.func @per_element(%m: !spirv.coopmatrix<2x3xf32, Subgroup, MatrixAcc>, %o: !spirv.coopmatrix<2x3xf32, Subgroup, MatrixAcc>, %s: f32) -> !spirv.coopmatrix<2x3xf32, Subgroup, MatrixAcc> "None" {
    %0 = spirv.EXT.CooperativeMatrixPerElementOp %m, @scale(%o, %s) : !spirv.coopmatrix<2x3xf32, Subgroup, MatrixAcc>, !spirv.coopmatrix<2x3xf32, Subgroup, MatrixAcc>, f32
    spirv.ReturnValue %0 : !spirv.coopmatrix<2x3xf32, Subgroup, MatrixAcc>
  }
}
