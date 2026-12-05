// RUN: feme-opt --feme-convert-spirv-to-llvm %s | FileCheck %s

// A real byte-array member must not be skipped as synthetic padding when
// remapping its enclosing no-offset struct. The following alignment gap
// remains padding, and the later nested struct still needs its own index.

!payload = !spirv.struct<(vector<3xi8>, i1, vector<4xi8>)>
!inner = !spirv.struct<(!spirv.array<1 x i8>, !payload)>
!outer = !spirv.struct<(!inner)>

// CHECK-LABEL: llvm.func @read_byte
// CHECK: %[[BASE:.*]] = llvm.mlir.addressof @shared
// CHECK: llvm.getelementptr %[[BASE]][%{{.*}}, 0, 0, %arg0]
// CHECK: llvm.load %{{.*}} : !llvm.ptr<3> -> i8
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader, Int8], []> {
  spirv.GlobalVariable @shared : !spirv.ptr<!outer, Workgroup>
  spirv.func @read_byte(%idx : i32) -> i8 "None" {
    %base = spirv.mlir.addressof @shared : !spirv.ptr<!outer, Workgroup>
    %zero = spirv.Constant 0 : i32
    %ptr = spirv.AccessChain %base[%zero, %zero, %idx] : !spirv.ptr<!outer, Workgroup>, i32, i32, i32 -> !spirv.ptr<i8, Workgroup>
    %value = spirv.Load "Workgroup" %ptr : i8
    spirv.ReturnValue %value : i8
  }

  // CHECK-LABEL: llvm.func @read_payload
  // CHECK: %[[BASE:.*]] = llvm.mlir.addressof @shared
  // CHECK: llvm.getelementptr %[[BASE]][%{{.*}}, 0, 2, 0]
  spirv.func @read_payload() -> vector<3xi8> "None" {
    %base = spirv.mlir.addressof @shared : !spirv.ptr<!outer, Workgroup>
    %zero = spirv.Constant 0 : i32
    %one = spirv.Constant 1 : i32
    %ptr = spirv.AccessChain %base[%zero, %one, %zero] : !spirv.ptr<!outer, Workgroup>, i32, i32, i32 -> !spirv.ptr<vector<3xi8>, Workgroup>
    %value = spirv.Load "Workgroup" %ptr : vector<3xi8>
    spirv.ReturnValue %value : vector<3xi8>
  }
}
