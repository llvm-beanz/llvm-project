// RUN: mlir-translate --no-implicit-module --test-spirv-roundtrip --split-input-file %s | FileCheck %s

// RUN: %if spirv-tools %{ rm -rf %t %}
// RUN: %if spirv-tools %{ mkdir %t %}
// RUN: %if spirv-tools %{ mlir-translate --no-implicit-module --serialize-spirv --split-input-file --spirv-save-validation-files-with-prefix=%t/module %s %}
// RUN: %if spirv-tools %{ spirv-val %t %}

// CHECK:      spirv.GlobalVariable @var0 bind(1, 0) : !spirv.ptr<f32, Input>
// CHECK-NEXT: spirv.GlobalVariable @var1 bind(0, 1) : !spirv.ptr<f32, Output>
// CHECK-NEXT: spirv.GlobalVariable @var2 built_in("GlobalInvocationId") : !spirv.ptr<vector<3xi32>, Input>
// CHECK-NEXT: spirv.GlobalVariable @var3 built_in("GlobalInvocationId") : !spirv.ptr<vector<3xi32>, Input>

spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader, Linkage], []> {
  spirv.GlobalVariable @var0 bind(1, 0) : !spirv.ptr<f32, Input>
  spirv.GlobalVariable @var1 bind(0, 1) : !spirv.ptr<f32, Output>
  spirv.GlobalVariable @var2 {built_in = "GlobalInvocationId"} : !spirv.ptr<vector<3xi32>, Input>
  spirv.GlobalVariable @var3 built_in("GlobalInvocationId") : !spirv.ptr<vector<3xi32>, Input>
}

// -----

// Alignment and MaxByteOffset are also preserved on module-scope variables.
spirv.module Physical64 OpenCL requires #spirv.vce<v1.1, [Addresses, Kernel, Linkage], []> {
  // CHECK: spirv.GlobalVariable @aligned {alignment = 16 : i32} : !spirv.ptr<f32, CrossWorkgroup>
  // CHECK: spirv.GlobalVariable @high_bit {alignment = -2147483648 : i32} : !spirv.ptr<f32, CrossWorkgroup>
  // CHECK: spirv.GlobalVariable @bounded {max_byte_offset = 64 : i32} : !spirv.ptr<f32, CrossWorkgroup>
  spirv.GlobalVariable @aligned {alignment = 16 : i32} : !spirv.ptr<f32, CrossWorkgroup>
  spirv.GlobalVariable @high_bit {alignment = 2147483648 : i32} : !spirv.ptr<f32, CrossWorkgroup>
  spirv.GlobalVariable @bounded {max_byte_offset = 64 : i32} : !spirv.ptr<f32, CrossWorkgroup>
}

// -----

spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader, Linkage, Int8], []> {
  // CHECK:         spirv.SpecConstant @sc = 1 : i8
  // CHECK-NEXT:    spirv.GlobalVariable @var initializer(@sc) : !spirv.ptr<i8, Uniform>
  spirv.SpecConstant @sc = 1 : i8

  spirv.GlobalVariable @var initializer(@sc) : !spirv.ptr<i8, Uniform>
}

// -----

spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader, Linkage, Int8], []> {
  // CHECK:         spirv.SpecConstantComposite @scc (@sc0, @sc1, @sc2) : !spirv.array<3 x i8>
  // CHECK-NEXT:    spirv.GlobalVariable @var initializer(@scc) : !spirv.ptr<!spirv.array<3 x i8>, Uniform>
  spirv.SpecConstant @sc0 = 1 : i8
  spirv.SpecConstant @sc1 = 2 : i8
  spirv.SpecConstant @sc2 = 3 : i8

  spirv.SpecConstantComposite @scc (@sc0, @sc1, @sc2) : !spirv.array<3 x i8>

  spirv.GlobalVariable @var initializer(@scc) : !spirv.ptr<!spirv.array<3 x i8>, Uniform>
}

// -----

spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader, Linkage], []> {
  spirv.GlobalVariable @globalInvocationID built_in("GlobalInvocationId") : !spirv.ptr<vector<3xi32>, Input>
  spirv.func @foo() "None" {
    // CHECK: %[[ADDR:.*]] = spirv.mlir.addressof @globalInvocationID : !spirv.ptr<vector<3xi32>, Input>
    %0 = spirv.mlir.addressof @globalInvocationID : !spirv.ptr<vector<3xi32>, Input>
    %1 = spirv.Constant 0: i32
    // CHECK: spirv.AccessChain %[[ADDR]]
    %2 = spirv.AccessChain %0[%1] : !spirv.ptr<vector<3xi32>, Input>, i32 -> !spirv.ptr<i32, Input>
    spirv.Return
  }
}

// -----

spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader, Linkage], []> {
  // CHECK: linkage_attributes = #spirv.linkage_attributes<linkage_name = "outSideGlobalVar1", linkage_type = <Import>>
  spirv.GlobalVariable @var1 {
    linkage_attributes=#spirv.linkage_attributes<
      linkage_name="outSideGlobalVar1", 
      linkage_type=<Import>
    >
  } : !spirv.ptr<f32, Private>
}

// -----

// `zero_initializer` (SPV_KHR_zero_initialize_workgroup_memory): round trips
// through an `OpConstantNull` Initializer operand with no symbol of its own
// (see `spirv.GlobalVariable`'s own doc comment), for a scalar, an array, a
// struct, and a matrix pointee -- the four shapes `getNullAttrForType`'s
// deserializer counterpart builds a null value for.
spirv.module Logical GLSL450 requires #spirv.vce<v1.3, [Shader], []> {
  // CHECK: spirv.GlobalVariable @scalar zero_initializer : !spirv.ptr<f32, Workgroup>
  spirv.GlobalVariable @scalar zero_initializer : !spirv.ptr<f32, Workgroup>
  // CHECK: spirv.GlobalVariable @arr zero_initializer : !spirv.ptr<!spirv.array<4 x i32>, Workgroup>
  spirv.GlobalVariable @arr zero_initializer : !spirv.ptr<!spirv.array<4 x i32>, Workgroup>
  // CHECK: spirv.GlobalVariable @st zero_initializer : !spirv.ptr<!spirv.struct<(i32, f32)>, Workgroup>
  spirv.GlobalVariable @st zero_initializer : !spirv.ptr<!spirv.struct<(i32, f32)>, Workgroup>
  // CHECK: spirv.GlobalVariable @mat zero_initializer : !spirv.ptr<!spirv.matrix<2 x vector<2xf32>>, Workgroup>
  spirv.GlobalVariable @mat zero_initializer : !spirv.ptr<!spirv.matrix<2 x vector<2xf32>>, Workgroup>
}

// -----

// `initial_value` (roadmap L124(b)): round trips through a plain
// `OpConstant`/`OpConstantComposite` Initializer operand with no symbol of
// its own (see `spirv.GlobalVariable`'s own doc comment) -- unlike
// `zero_initializer`, this carries the literal value itself, for both a
// scalar and a composite (array) pointee, and for both the `Private` and
// `StorageBuffer` storage classes SPIR-V allows an ordinary constant
// initializer for (`dEQP-VK.compute.pipeline.basic.remove_global_load_pass`'s
// own real shape uses `Private`).
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader, Linkage], []> {
  // CHECK: spirv.GlobalVariable @count initial_value(0 : i32) : !spirv.ptr<i32, Private>
  spirv.GlobalVariable @count initial_value(0 : i32) : !spirv.ptr<i32, Private>
  // CHECK: spirv.GlobalVariable @arr initial_value([1 : i32, 2 : i32, 3 : i32]) : !spirv.ptr<!spirv.array<3 x i32>, Private>
  spirv.GlobalVariable @arr initial_value([1 : i32, 2 : i32, 3 : i32]) : !spirv.ptr<!spirv.array<3 x i32>, Private>
}
