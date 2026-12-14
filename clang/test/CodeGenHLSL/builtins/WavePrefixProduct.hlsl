// RUN: %clang_cc1 -std=hlsl2021 -finclude-default-header -triple \
// RUN:   dxil-pc-shadermodel6.3-library %s -emit-llvm -o - | \
// RUN:   FileCheck %s --check-prefixes=CHECK,CHECK-DXIL
// RUN: %clang_cc1 -std=hlsl2021 -finclude-default-header -triple \
// RUN:   spirv-pc-vulkan-library %s -emit-llvm -o - | \
// RUN:   FileCheck %s --check-prefixes=CHECK,CHECK-SPIRV

// Test basic lowering to runtime function call.

// CHECK-LABEL: test_int
int test_int(int expr) {
  // CHECK-SPIRV:  %[[RET:.*]] = call {{(noundef )?(nofpclass\(nan inf\) )?}}[[TY:.*]] @llvm.spv.wave.prefix.product.i32([[TY]] %[[#]])
  // CHECK-DXIL:  %[[RET:.*]] = call {{(noundef )?(nofpclass\(nan inf\) )?}}[[TY:.*]] @llvm.dx.wave.prefix.product.i32([[TY]] %[[#]])
  // CHECK:  ret [[TY]] %[[RET]]
  return WavePrefixProduct(expr);
}


// CHECK-LABEL: test_uint64_t
uint64_t test_uint64_t(uint64_t expr) {
  // CHECK-SPIRV:  %[[RET:.*]] = call {{(noundef )?(nofpclass\(nan inf\) )?}}[[TY:.*]] @llvm.spv.wave.prefix.product.i64([[TY]] %[[#]])
  // CHECK-DXIL:  %[[RET:.*]] = call {{(noundef )?(nofpclass\(nan inf\) )?}}[[TY:.*]] @llvm.dx.wave.prefix.uproduct.i64([[TY]] %[[#]])
  // CHECK:  ret [[TY]] %[[RET]]
  return WavePrefixProduct(expr);
}


// Test basic lowering to runtime function call with array and float value.

// CHECK-LABEL: test_floatv4
float4 test_floatv4(float4 expr) {
  // CHECK-SPIRV:  %[[RET1:.*]] = call fast {{(noundef )?(nofpclass\(nan inf\) )?}}[[TY1:.*]] @llvm.spv.wave.prefix.product.v4f32([[TY1]] %[[#]]
  // CHECK-DXIL:  %[[RET1:.*]] = call fast {{(noundef )?(nofpclass\(nan inf\) )?}}[[TY1:.*]] @llvm.dx.wave.prefix.product.v4f32([[TY1]] %[[#]])
  // CHECK:  ret [[TY1]] %[[RET1]]
  return WavePrefixProduct(expr);
}



// CHECK-DXIL: declare i32 @llvm.dx.wave.prefix.product.i32(i32) #[[#attr:]]
// CHECK-SPIRV: declare i32 @llvm.spv.wave.prefix.product.i32(i32) #[[#attr:]]
// CHECK-DXIL: declare i64 @llvm.dx.wave.prefix.uproduct.i64(i64) #[[#attr:]]
// CHECK-SPIRV: declare i64 @llvm.spv.wave.prefix.product.i64(i64) #[[#attr:]]
// CHECK-DXIL: declare <4 x float> @llvm.dx.wave.prefix.product.v4f32(<4 x float>) #[[#attr]]
// CHECK-SPIRV: declare <4 x float> @llvm.spv.wave.prefix.product.v4f32(<4 x float>) #[[#attr]]

// CHECK: attributes #[[#attr]] = {{{.*}} convergent {{.*}}}
