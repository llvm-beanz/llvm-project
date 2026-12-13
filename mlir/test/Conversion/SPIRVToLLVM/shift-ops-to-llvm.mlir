// RUN: mlir-opt --convert-spirv-to-llvm %s | FileCheck %s
// RUN: mlir-opt --convert-spirv-to-llvm='allow-pattern-rollback=0' %s | FileCheck %s

//===----------------------------------------------------------------------===//
// spirv.ShiftRightArithmetic
//===----------------------------------------------------------------------===//

// CHECK-LABEL: @wider_shift_scalar
spirv.func @wider_shift_scalar(%base: i8, %shift16: si16, %shift32: ui32) "None" {
  // CHECK: %[[T0:.*]] = llvm.trunc %{{.*}} : i16 to i8
  // CHECK: %[[C0:.*]] = llvm.intr.umin(%[[T0]], %{{.*}}) : (i8, i8) -> i8
  // CHECK: llvm.ashr %{{.*}}, %[[C0]] : i8
  %0 = spirv.ShiftRightArithmetic %base, %shift16 : i8, si16
  // CHECK: %[[T1:.*]] = llvm.trunc %{{.*}} : i32 to i8
  // CHECK: %[[C1:.*]] = llvm.intr.umin(%[[T1]], %{{.*}}) : (i8, i8) -> i8
  // CHECK: llvm.lshr %{{.*}}, %[[C1]] : i8
  %1 = spirv.ShiftRightLogical %base, %shift32 : i8, ui32
  // CHECK: %[[T2:.*]] = llvm.trunc %{{.*}} : i32 to i8
  // CHECK: %[[C2:.*]] = llvm.intr.umin(%[[T2]], %{{.*}}) : (i8, i8) -> i8
  // CHECK: llvm.shl %{{.*}}, %[[C2]] : i8
  %2 = spirv.ShiftLeftLogical %base, %shift32 : i8, ui32
  spirv.Return
}

// CHECK-LABEL: @wider_shift_vector
spirv.func @wider_shift_vector(%base: vector<3xi16>, %shift: vector<3xui32>) "None" {
  // CHECK: %[[T0:.*]] = llvm.trunc %{{.*}} : vector<3xi32> to vector<3xi16>
  // CHECK: %[[C0:.*]] = llvm.intr.umin(%[[T0]], %{{.*}}) : (vector<3xi16>, vector<3xi16>) -> vector<3xi16>
  // CHECK: llvm.ashr %{{.*}}, %[[C0]] : vector<3xi16>
  %0 = spirv.ShiftRightArithmetic %base, %shift : vector<3xi16>, vector<3xui32>
  // CHECK: %[[T1:.*]] = llvm.trunc %{{.*}} : vector<3xi32> to vector<3xi16>
  // CHECK: %[[C1:.*]] = llvm.intr.umin(%[[T1]], %{{.*}}) : (vector<3xi16>, vector<3xi16>) -> vector<3xi16>
  // CHECK: llvm.lshr %{{.*}}, %[[C1]] : vector<3xi16>
  %1 = spirv.ShiftRightLogical %base, %shift : vector<3xi16>, vector<3xui32>
  // CHECK: %[[T2:.*]] = llvm.trunc %{{.*}} : vector<3xi32> to vector<3xi16>
  // CHECK: %[[C2:.*]] = llvm.intr.umin(%[[T2]], %{{.*}}) : (vector<3xi16>, vector<3xi16>) -> vector<3xi16>
  // CHECK: llvm.shl %{{.*}}, %[[C2]] : vector<3xi16>
  %2 = spirv.ShiftLeftLogical %base, %shift : vector<3xi16>, vector<3xui32>
  spirv.Return
}

// CHECK-LABEL: @shift_right_arithmetic_scalar
spirv.func @shift_right_arithmetic_scalar(%arg0: i32, %arg1: si32, %arg2 : i16, %arg3 : ui16) "None" {
  // CHECK: llvm.intr.umin
  // CHECK: llvm.ashr %{{.*}}, %{{.*}} : i32
  %0 = spirv.ShiftRightArithmetic %arg0, %arg0 : i32, i32

  // CHECK: llvm.intr.umin
  // CHECK: llvm.ashr %{{.*}}, %{{.*}} : i32
  %1 = spirv.ShiftRightArithmetic %arg0, %arg1 : i32, si32

  // CHECK: %[[SEXT:.*]] = llvm.sext %{{.*}} : i16 to i32
  // CHECK: llvm.intr.umin
  // CHECK: llvm.ashr %{{.*}}, %{{.*}} : i32
  %2 = spirv.ShiftRightArithmetic %arg0, %arg2 : i32, i16

  // CHECK: %[[ZEXT:.*]] = llvm.zext %{{.*}} : i16 to i32
  // CHECK: llvm.intr.umin
  // CHECK: llvm.ashr %{{.*}}, %{{.*}} : i32
  %3 = spirv.ShiftRightArithmetic %arg0, %arg3 : i32, ui16
  spirv.Return
}

// CHECK-LABEL: @shift_right_arithmetic_vector
spirv.func @shift_right_arithmetic_vector(%arg0: vector<4xi64>, %arg1: vector<4xui64>, %arg2: vector<4xi32>, %arg3: vector<4xui32>) "None" {
  // CHECK: llvm.intr.umin
  // CHECK: llvm.ashr %{{.*}}, %{{.*}} : vector<4xi64>
  %0 = spirv.ShiftRightArithmetic %arg0, %arg0 : vector<4xi64>, vector<4xi64>

  // CHECK: llvm.intr.umin
  // CHECK: llvm.ashr %{{.*}}, %{{.*}} : vector<4xi64>
  %1 = spirv.ShiftRightArithmetic %arg0, %arg1 : vector<4xi64>, vector<4xui64>

  // CHECK: %[[SEXT:.*]] = llvm.sext %{{.*}} : vector<4xi32> to vector<4xi64>
  // CHECK: llvm.intr.umin
  // CHECK: llvm.ashr %{{.*}}, %{{.*}} : vector<4xi64>
  %2 = spirv.ShiftRightArithmetic %arg0, %arg2 : vector<4xi64>,  vector<4xi32>

  // CHECK: %[[ZEXT:.*]] = llvm.zext %{{.*}} : vector<4xi32> to vector<4xi64>
  // CHECK: llvm.intr.umin
  // CHECK: llvm.ashr %{{.*}}, %{{.*}} : vector<4xi64>
  %3 = spirv.ShiftRightArithmetic %arg0, %arg3 : vector<4xi64>, vector<4xui32>
  spirv.Return
}

//===----------------------------------------------------------------------===//
// spirv.ShiftRightLogical
//===----------------------------------------------------------------------===//

// CHECK-LABEL: @shift_right_logical_scalar
spirv.func @shift_right_logical_scalar(%arg0: i32, %arg1: si32, %arg2 : si16, %arg3 : ui16) "None" {
  // CHECK: llvm.intr.umin
  // CHECK: llvm.lshr %{{.*}}, %{{.*}} : i32
  %0 = spirv.ShiftRightLogical %arg0, %arg0 : i32, i32

  // CHECK: llvm.intr.umin
  // CHECK: llvm.lshr %{{.*}}, %{{.*}} : i32
  %1 = spirv.ShiftRightLogical %arg0, %arg1 : i32, si32

  // CHECK: %[[SEXT:.*]] = llvm.sext %{{.*}} : i16 to i32
  // CHECK: llvm.intr.umin
  // CHECK: llvm.lshr %{{.*}}, %{{.*}} : i32
  %2 = spirv.ShiftRightLogical %arg0, %arg2 : i32, si16

  // CHECK: %[[ZEXT:.*]] = llvm.zext %{{.*}} : i16 to i32
  // CHECK: llvm.intr.umin
  // CHECK: llvm.lshr %{{.*}}, %{{.*}} : i32
  %3 = spirv.ShiftRightLogical %arg0, %arg3 : i32, ui16
  spirv.Return
}

// CHECK-LABEL: @shift_right_logical_vector
spirv.func @shift_right_logical_vector(%arg0: vector<4xi64>, %arg1: vector<4xsi64>, %arg2: vector<4xi32>, %arg3: vector<4xui32>) "None" {
  // CHECK: llvm.intr.umin
  // CHECK: llvm.lshr %{{.*}}, %{{.*}} : vector<4xi64>
  %0 = spirv.ShiftRightLogical %arg0, %arg0 : vector<4xi64>, vector<4xi64>

  // CHECK: llvm.intr.umin
  // CHECK: llvm.lshr %{{.*}}, %{{.*}} : vector<4xi64>
  %1 = spirv.ShiftRightLogical %arg0, %arg1 : vector<4xi64>, vector<4xsi64>

  // CHECK: %[[SEXT:.*]] = llvm.sext %{{.*}} : vector<4xi32> to vector<4xi64>
  // CHECK: llvm.intr.umin
  // CHECK: llvm.lshr %{{.*}}, %{{.*}} : vector<4xi64>
  %2 = spirv.ShiftRightLogical %arg0, %arg2 : vector<4xi64>,  vector<4xi32>

  // CHECK: %[[ZEXT:.*]] = llvm.zext %{{.*}} : vector<4xi32> to vector<4xi64>
  // CHECK: llvm.intr.umin
  // CHECK: llvm.lshr %{{.*}}, %{{.*}} : vector<4xi64>
  %3 = spirv.ShiftRightLogical %arg0, %arg3 : vector<4xi64>, vector<4xui32>
  spirv.Return
}

//===----------------------------------------------------------------------===//
// spirv.ShiftLeftLogical
//===----------------------------------------------------------------------===//

// CHECK-LABEL: @shift_left_logical_scalar
spirv.func @shift_left_logical_scalar(%arg0: i32, %arg1: si32, %arg2 : i16, %arg3 : ui16) "None" {
  // CHECK: llvm.intr.umin
  // CHECK: llvm.shl %{{.*}}, %{{.*}} : i32
  %0 = spirv.ShiftLeftLogical %arg0, %arg0 : i32, i32

  // CHECK: llvm.intr.umin
  // CHECK: llvm.shl %{{.*}}, %{{.*}} : i32
  %1 = spirv.ShiftLeftLogical %arg0, %arg1 : i32, si32

  // CHECK: %[[SEXT:.*]] = llvm.sext %{{.*}} : i16 to i32
  // CHECK: llvm.intr.umin
  // CHECK: llvm.shl %{{.*}}, %{{.*}} : i32
  %2 = spirv.ShiftLeftLogical %arg0, %arg2 : i32, i16

  // CHECK: %[[ZEXT:.*]] = llvm.zext %{{.*}} : i16 to i32
  // CHECK: llvm.intr.umin
  // CHECK: llvm.shl %{{.*}}, %{{.*}} : i32
  %3 = spirv.ShiftLeftLogical %arg0, %arg3 : i32, ui16
  spirv.Return
}

// CHECK-LABEL: @shift_left_logical_vector
spirv.func @shift_left_logical_vector(%arg0: vector<4xi64>, %arg1: vector<4xsi64>, %arg2: vector<4xi32>, %arg3: vector<4xui32>) "None" {
  // CHECK: llvm.intr.umin
  // CHECK: llvm.shl %{{.*}}, %{{.*}} : vector<4xi64>
  %0 = spirv.ShiftLeftLogical %arg0, %arg0 : vector<4xi64>, vector<4xi64>

  // CHECK: llvm.intr.umin
  // CHECK: llvm.shl %{{.*}}, %{{.*}} : vector<4xi64>
  %1 = spirv.ShiftLeftLogical %arg0, %arg1 : vector<4xi64>, vector<4xsi64>

  // CHECK: %[[SEXT:.*]] = llvm.sext %{{.*}} : vector<4xi32> to vector<4xi64>
  // CHECK: llvm.intr.umin
  // CHECK: llvm.shl %{{.*}}, %{{.*}} : vector<4xi64>
  %2 = spirv.ShiftLeftLogical %arg0, %arg2 : vector<4xi64>,  vector<4xi32>

  // CHECK: %[[ZEXT:.*]] = llvm.zext %{{.*}} : vector<4xi32> to vector<4xi64>
  // CHECK: llvm.intr.umin
  // CHECK: llvm.shl %{{.*}}, %{{.*}} : vector<4xi64>
  %3 = spirv.ShiftLeftLogical %arg0, %arg3 : vector<4xi64>, vector<4xui32>
  spirv.Return
}
