// RUN: mlir-translate --no-implicit-module --test-spirv-roundtrip \
// RUN:  --split-input-file %s | FileCheck %s

// RUN: %if spirv-tools %{ rm -rf %t %}
// RUN: %if spirv-tools %{ mkdir %t %}
// RUN: %if spirv-tools %{ mlir-translate --no-implicit-module --serialize-spirv --split-input-file --spirv-save-validation-files-with-prefix=%t/module %s %}
// RUN: %if spirv-tools %{ spirv-val %t %}

spirv.module Logical Vulkan requires
  #spirv.vce<v1.6, [Shader, Int8, Float16, Linkage, CooperativeMatrixKHR,
                    CooperativeMatrixConversionsEXT,
                    CooperativeMatrixReductionsEXT,
                    CooperativeMatrixPerElementOperationsEXT,
                    CooperativeMatrixGetCoordinateEXT],
                   [SPV_KHR_cooperative_matrix,
                    SPV_EXT_cooperative_matrix_maintenance1]> {

  // CHECK-LABEL: @convert_use
  spirv.func @convert_use(%a : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc>,
                          %b : !spirv.coopmatrix<16x8xi8, Subgroup, MatrixA>) "None" {
    // CHECK: {{%.+}} = spirv.EXT.CooperativeMatrixConvertUse {{%.+}} : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc> to !spirv.coopmatrix<16x8xf16, Subgroup, MatrixA>
    %0 = spirv.EXT.CooperativeMatrixConvertUse %a : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc> to !spirv.coopmatrix<16x8xf16, Subgroup, MatrixA>
    // CHECK: {{%.+}} = spirv.EXT.CooperativeMatrixConvertUse {{%.+}} {cooperative_matrix_transpose_ext} : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc> to !spirv.coopmatrix<8x16xf16, Subgroup, MatrixB>
    %1 = spirv.EXT.CooperativeMatrixConvertUse %a {cooperative_matrix_transpose_ext} : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc> to !spirv.coopmatrix<8x16xf16, Subgroup, MatrixB>
    // CHECK: {{%.+}} = spirv.EXT.CooperativeMatrixConvertUse {{%.+}} : !spirv.coopmatrix<16x8xi8, Subgroup, MatrixA> to !spirv.coopmatrix<16x8xi8, Subgroup, MatrixAcc>
    %2 = spirv.EXT.CooperativeMatrixConvertUse %b : !spirv.coopmatrix<16x8xi8, Subgroup, MatrixA> to !spirv.coopmatrix<16x8xi8, Subgroup, MatrixAcc>
    spirv.Return
  }

  // CHECK-LABEL: @convert_transpose
  spirv.func @convert_transpose(%a : !spirv.coopmatrix<16x16xf32, Subgroup, MatrixAcc>) "None" {
    // CHECK: {{%.+}} = spirv.FConvert {{%.+}} {cooperative_matrix_transpose_ext} : !spirv.coopmatrix<16x16xf32, Subgroup, MatrixAcc> to !spirv.coopmatrix<16x16xf16, Subgroup, MatrixB>
    %0 = spirv.FConvert %a {cooperative_matrix_transpose_ext} : !spirv.coopmatrix<16x16xf32, Subgroup, MatrixAcc> to !spirv.coopmatrix<16x16xf16, Subgroup, MatrixB>
    spirv.Return
  }

  // CHECK-LABEL: @get_coordinate
  spirv.func @get_coordinate(%a : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc>, %i : i32) "None" {
    // CHECK: {{%.+}} = spirv.EXT.CooperativeMatrixGetCoordinate {{%.+}}, {{%.+}} : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc>, i32 -> vector<2xi32>
    %0 = spirv.EXT.CooperativeMatrixGetCoordinate %a, %i : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc>, i32 -> vector<2xi32>
    spirv.Return
  }

  spirv.func @combine(%x : f16, %y : f16) -> f16 "None" {
    %0 = spirv.FAdd %x, %y : f16
    spirv.ReturnValue %0 : f16
  }

  // CHECK-LABEL: @reduce
  spirv.func @reduce(%a : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc>) "None" {
    // CHECK: {{%.+}} = spirv.EXT.CooperativeMatrixReduce {{%.+}}, <Row>, @combine : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc> -> !spirv.coopmatrix<16x4xf16, Subgroup, MatrixAcc>
    %0 = spirv.EXT.CooperativeMatrixReduce %a, <Row>, @combine : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc> -> !spirv.coopmatrix<16x4xf16, Subgroup, MatrixAcc>
    // CHECK: {{%.+}} = spirv.EXT.CooperativeMatrixReduce {{%.+}}, <Column>, @combine : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc> -> !spirv.coopmatrix<4x8xf16, Subgroup, MatrixAcc>
    %1 = spirv.EXT.CooperativeMatrixReduce %a, <Column>, @combine : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc> -> !spirv.coopmatrix<4x8xf16, Subgroup, MatrixAcc>
    // CHECK: {{%.+}} = spirv.EXT.CooperativeMatrixReduce {{%.+}}, <Row|Column>, @combine : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc> -> !spirv.coopmatrix<1x1xf16, Subgroup, MatrixAcc>
    %2 = spirv.EXT.CooperativeMatrixReduce %a, <Row|Column>, @combine : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc> -> !spirv.coopmatrix<1x1xf16, Subgroup, MatrixAcc>
    // CHECK: {{%.+}} = spirv.EXT.CooperativeMatrixReduce {{%.+}}, <Reduce2x2>, @combine : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc> -> !spirv.coopmatrix<8x4xf16, Subgroup, MatrixAcc>
    %3 = spirv.EXT.CooperativeMatrixReduce %a, <Reduce2x2>, @combine : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc> -> !spirv.coopmatrix<8x4xf16, Subgroup, MatrixAcc>
    spirv.Return
  }

  spirv.func @scale(%row : i32, %col : i32, %e : f16, %s : f16, %m : f16) -> f16 "None" {
    %0 = spirv.FMul %e, %s : f16
    %1 = spirv.FAdd %0, %m : f16
    spirv.ReturnValue %1 : f16
  }

  spirv.func @identity(%row : i32, %col : i32, %e : f16) -> f16 "None" {
    spirv.ReturnValue %e : f16
  }

  // CHECK-LABEL: @per_element
  spirv.func @per_element(%a : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc>, %s : f16) "None" {
    // CHECK: {{%.+}} = spirv.EXT.CooperativeMatrixPerElementOp {{%.+}}, @scale({{%.+}}, {{%.+}}) : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc>, f16, !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc>{{$}}
    %0 = spirv.EXT.CooperativeMatrixPerElementOp %a, @scale(%s, %a) : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc>, f16, !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc>
    // CHECK: {{%.+}} = spirv.EXT.CooperativeMatrixPerElementOp {{%.+}}, @identity() : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc>{{$}}
    %1 = spirv.EXT.CooperativeMatrixPerElementOp %a, @identity() : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc>
    spirv.Return
  }
}