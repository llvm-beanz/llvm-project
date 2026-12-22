// RUN: mlir-opt --split-input-file --verify-diagnostics %s | FileCheck %s

//===----------------------------------------------------------------------===//
// CooperativeMatrix maintenance1 (EXT) extension ops.
//===----------------------------------------------------------------------===//

// CHECK-LABEL: @convert_use
spirv.func @convert_use(%a : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc>,
                        %b : !spirv.coopmatrix<16x8xi8, Subgroup, MatrixB>) "None" {
  // CHECK: spirv.EXT.CooperativeMatrixConvertUse {{%.*}} : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc> to !spirv.coopmatrix<16x8xf16, Subgroup, MatrixA>
  %0 = spirv.EXT.CooperativeMatrixConvertUse %a : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc> to !spirv.coopmatrix<16x8xf16, Subgroup, MatrixA>
  // CHECK: spirv.EXT.CooperativeMatrixConvertUse {{%.*}} {cooperative_matrix_transpose_ext} : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc> to !spirv.coopmatrix<8x16xf16, Subgroup, MatrixB>
  %1 = spirv.EXT.CooperativeMatrixConvertUse %a {cooperative_matrix_transpose_ext} : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc> to !spirv.coopmatrix<8x16xf16, Subgroup, MatrixB>
  // CHECK: spirv.EXT.CooperativeMatrixConvertUse {{%.*}} : !spirv.coopmatrix<16x8xi8, Subgroup, MatrixB> to !spirv.coopmatrix<16x8xui8, Subgroup, MatrixAcc>
  %2 = spirv.EXT.CooperativeMatrixConvertUse %b : !spirv.coopmatrix<16x8xi8, Subgroup, MatrixB> to !spirv.coopmatrix<16x8xui8, Subgroup, MatrixAcc>
  spirv.Return
}

// -----

spirv.func @convert_use_same_use(%a : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixA>) "None" {
  // expected-error @+1 {{must convert between 'MatrixAcc' and 'MatrixA' or 'MatrixB'}}
  %0 = spirv.EXT.CooperativeMatrixConvertUse %a : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixA> to !spirv.coopmatrix<16x8xf16, Subgroup, MatrixB>
  spirv.Return
}

// -----

spirv.func @convert_use_bad_element(%a : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc>) "None" {
  // expected-error @+1 {{component types must match or be integers that differ only in signedness}}
  %0 = spirv.EXT.CooperativeMatrixConvertUse %a : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc> to !spirv.coopmatrix<16x8xf32, Subgroup, MatrixA>
  spirv.Return
}

// -----

spirv.func @convert_use_bad_size(%a : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc>) "None" {
  // expected-error @+1 {{matrix size mismatch}}
  %0 = spirv.EXT.CooperativeMatrixConvertUse %a : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc> to !spirv.coopmatrix<8x16xf16, Subgroup, MatrixA>
  spirv.Return
}

// -----

spirv.func @convert_use_bad_transpose(%a : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc>) "None" {
  // expected-error @+1 {{matrix size mismatch}}
  %0 = spirv.EXT.CooperativeMatrixConvertUse %a {cooperative_matrix_transpose_ext} : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc> to !spirv.coopmatrix<16x8xf16, Subgroup, MatrixA>
  spirv.Return
}

// -----

spirv.func @convert_use_bad_scope(%a : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc>) "None" {
  // expected-error @+1 {{matrix scope mismatch}}
  %0 = spirv.EXT.CooperativeMatrixConvertUse %a : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc> to !spirv.coopmatrix<16x8xf16, Workgroup, MatrixA>
  spirv.Return
}

// -----

// CHECK-LABEL: @get_coordinate
spirv.func @get_coordinate(%a : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixA>, %i : i32) "None" {
  // CHECK: spirv.EXT.CooperativeMatrixGetCoordinate {{%.*}}, {{%.*}} : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixA>, i32 -> vector<2xi32>
  %0 = spirv.EXT.CooperativeMatrixGetCoordinate %a, %i : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixA>, i32 -> vector<2xi32>
  spirv.Return
}

// -----

spirv.func @get_coordinate_bad_result(%a : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixA>, %i : i32) "None" {
  // expected-error @+1 {{result #0 must be vector of Int32 values of length 2}}
  %0 = spirv.EXT.CooperativeMatrixGetCoordinate %a, %i : !spirv.coopmatrix<16x8xf16, Subgroup, MatrixA>, i32 -> vector<3xi32>
  spirv.Return
}

// -----

spirv.func @add(%x : f32, %y : f32) -> f32 "None" {
  %0 = spirv.FAdd %x, %y : f32
  spirv.ReturnValue %0 : f32
}

// CHECK-LABEL: @reduce
spirv.func @reduce(%a : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc>) "None" {
  // CHECK: spirv.EXT.CooperativeMatrixReduce {{%.*}}, <Row>, @add : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc> -> !spirv.coopmatrix<16x1xf32, Subgroup, MatrixAcc>
  %0 = spirv.EXT.CooperativeMatrixReduce %a, <Row>, @add : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc> -> !spirv.coopmatrix<16x1xf32, Subgroup, MatrixAcc>
  // CHECK: spirv.EXT.CooperativeMatrixReduce {{%.*}}, <Column>, @add : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc> -> !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc>
  %1 = spirv.EXT.CooperativeMatrixReduce %a, <Column>, @add : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc> -> !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc>
  // CHECK: spirv.EXT.CooperativeMatrixReduce {{%.*}}, <Row|Column>, @add : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc> -> !spirv.coopmatrix<4x4xf32, Subgroup, MatrixAcc>
  %2 = spirv.EXT.CooperativeMatrixReduce %a, <Row|Column>, @add : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc> -> !spirv.coopmatrix<4x4xf32, Subgroup, MatrixAcc>
  // CHECK: spirv.EXT.CooperativeMatrixReduce {{%.*}}, <Reduce2x2>, @add : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc> -> !spirv.coopmatrix<8x4xf32, Subgroup, MatrixAcc>
  %3 = spirv.EXT.CooperativeMatrixReduce %a, <Reduce2x2>, @add : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc> -> !spirv.coopmatrix<8x4xf32, Subgroup, MatrixAcc>
  spirv.Return
}

// -----

spirv.func @add(%x : f32, %y : f32) -> f32 "None" {
  %0 = spirv.FAdd %x, %y : f32
  spirv.ReturnValue %0 : f32
}

spirv.func @reduce_bad_use(%a : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixA>) "None" {
  // expected-error @+1 {{matrices must be of use 'MatrixAcc'}}
  %0 = spirv.EXT.CooperativeMatrixReduce %a, <Row>, @add : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixA> -> !spirv.coopmatrix<16x8xf32, Subgroup, MatrixA>
  spirv.Return
}

// -----

spirv.func @add(%x : f32, %y : f32) -> f32 "None" {
  %0 = spirv.FAdd %x, %y : f32
  spirv.ReturnValue %0 : f32
}

spirv.func @reduce_bad_row(%a : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc>) "None" {
  // expected-error @+1 {{'Row' reduction must preserve the number of rows}}
  %0 = spirv.EXT.CooperativeMatrixReduce %a, <Row>, @add : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc> -> !spirv.coopmatrix<8x8xf32, Subgroup, MatrixAcc>
  spirv.Return
}

// -----

spirv.func @add(%x : f32, %y : f32) -> f32 "None" {
  %0 = spirv.FAdd %x, %y : f32
  spirv.ReturnValue %0 : f32
}

spirv.func @reduce_bad_column(%a : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc>) "None" {
  // expected-error @+1 {{'Column' reduction must preserve the number of columns}}
  %0 = spirv.EXT.CooperativeMatrixReduce %a, <Column>, @add : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc> -> !spirv.coopmatrix<16x4xf32, Subgroup, MatrixAcc>
  spirv.Return
}

// -----

spirv.func @add(%x : f32, %y : f32) -> f32 "None" {
  %0 = spirv.FAdd %x, %y : f32
  spirv.ReturnValue %0 : f32
}

spirv.func @reduce_bad_2x2(%a : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc>) "None" {
  // expected-error @+1 {{'Reduce2x2' result dimensions must be half of the matrix dimensions}}
  %0 = spirv.EXT.CooperativeMatrixReduce %a, <Reduce2x2>, @add : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc> -> !spirv.coopmatrix<8x8xf32, Subgroup, MatrixAcc>
  spirv.Return
}

// -----

spirv.func @add(%x : f32, %y : f32) -> f32 "None" {
  %0 = spirv.FAdd %x, %y : f32
  spirv.ReturnValue %0 : f32
}

spirv.func @reduce_bad_2x2_combined(%a : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc>) "None" {
  // expected-error @+1 {{'Reduce2x2' cannot be combined with 'Row' or 'Column'}}
  %0 = spirv.EXT.CooperativeMatrixReduce %a, <Row|Reduce2x2>, @add : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc> -> !spirv.coopmatrix<8x4xf32, Subgroup, MatrixAcc>
  spirv.Return
}

// -----

spirv.func @add(%x : f32, %y : f32) -> f32 "None" {
  %0 = spirv.FAdd %x, %y : f32
  spirv.ReturnValue %0 : f32
}

spirv.func @reduce_bad_element(%a : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc>) "None" {
  // expected-error @+1 {{component type mismatch}}
  %0 = spirv.EXT.CooperativeMatrixReduce %a, <Row>, @add : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc> -> !spirv.coopmatrix<16x8xf16, Subgroup, MatrixAcc>
  spirv.Return
}

// -----

spirv.func @add(%x : f16, %y : f16) -> f16 "None" {
  %0 = spirv.FAdd %x, %y : f16
  spirv.ReturnValue %0 : f16
}

spirv.func @reduce_bad_func(%a : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc>) "None" {
  // expected-error @+1 {{combine function must take two parameters and return a value of the matrix component type 'f32'}}
  %0 = spirv.EXT.CooperativeMatrixReduce %a, <Row>, @add : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc> -> !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc>
  spirv.Return
}

// -----

spirv.func @reduce_missing_func(%a : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc>) "None" {
  // expected-error @+1 {{function 'missing' not found in nearest symbol table}}
  %0 = spirv.EXT.CooperativeMatrixReduce %a, <Row>, @missing : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc> -> !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc>
  spirv.Return
}

// -----

spirv.func @f(%r : i32, %c : i32, %e : f32, %s : f32, %m : f32) -> f32 "None" {
  spirv.ReturnValue %e : f32
}

// CHECK-LABEL: @per_element
spirv.func @per_element(%a : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc>, %s : f32) "None" {
  // CHECK: spirv.EXT.CooperativeMatrixPerElementOp {{%.*}}, @f({{%.*}}, {{%.*}}) : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc>, f32, !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc>
  %0 = spirv.EXT.CooperativeMatrixPerElementOp %a, @f(%s, %a) : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc>, f32, !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc>
  spirv.Return
}

// -----

spirv.func @f(%r : i32, %c : i32, %e : f32) -> f32 "None" {
  spirv.ReturnValue %e : f32
}

spirv.func @per_element_bad_arity(%a : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc>, %s : f32) "None" {
  // expected-error @+1 {{function must take 4 parameters}}
  %0 = spirv.EXT.CooperativeMatrixPerElementOp %a, @f(%s) : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc>, f32
  spirv.Return
}

// -----

spirv.func @f(%r : i32, %c : i32, %e : f32) -> f16 "None" {
  %0 = spirv.FConvert %e : f32 to f16
  spirv.ReturnValue %0 : f16
}

spirv.func @per_element_bad_return(%a : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc>) "None" {
  // expected-error @+1 {{function must return the matrix component type 'f32'}}
  %0 = spirv.EXT.CooperativeMatrixPerElementOp %a, @f() : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc>
  spirv.Return
}

// -----

spirv.func @f(%r : i16, %c : i32, %e : f32) -> f32 "None" {
  spirv.ReturnValue %e : f32
}

spirv.func @per_element_bad_coord(%a : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc>) "None" {
  // expected-error @+1 {{function's first two parameters must be 32-bit integers}}
  %0 = spirv.EXT.CooperativeMatrixPerElementOp %a, @f() : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc>
  spirv.Return
}

// -----

spirv.func @f(%r : i32, %c : i32, %e : f16) -> f32 "None" {
  %0 = spirv.FConvert %e : f16 to f32
  spirv.ReturnValue %0 : f32
}

spirv.func @per_element_bad_element(%a : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc>) "None" {
  // expected-error @+1 {{function's third parameter must be the matrix component type 'f32'}}
  %0 = spirv.EXT.CooperativeMatrixPerElementOp %a, @f() : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc>
  spirv.Return
}

// -----

spirv.func @f(%r : i32, %c : i32, %e : f32, %s : f16) -> f32 "None" {
  spirv.ReturnValue %e : f32
}

spirv.func @per_element_bad_operand(%a : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc>, %s : f32) "None" {
  // expected-error @+1 {{operand #0 does not match function parameter type 'f16'}}
  %0 = spirv.EXT.CooperativeMatrixPerElementOp %a, @f(%s) : !spirv.coopmatrix<16x8xf32, Subgroup, MatrixAcc>, f32
  spirv.Return
}