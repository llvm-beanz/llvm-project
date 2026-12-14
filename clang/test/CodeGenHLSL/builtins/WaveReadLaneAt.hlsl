// RUN: %clang_cc1 -std=hlsl2021 -finclude-default-header -fnative-half-type -fnative-int16-type -triple \
// RUN:   dxil-pc-shadermodel6.3-library %s -emit-llvm -o - | \
// RUN:   FileCheck %s --check-prefixes=CHECK,CHECK-DXIL
// RUN: %clang_cc1 -std=hlsl2021 -finclude-default-header -fnative-half-type -fnative-int16-type -triple \
// RUN:   spirv-pc-vulkan-library %s -emit-llvm -o - | \
// RUN:   FileCheck %s --check-prefixes=CHECK,CHECK-SPIRV

// Test basic lowering to runtime function call for int values.

// CHECK-LABEL: test_int
int test_int(int expr, uint idx) {
  // CHECK-SPIRV: %[[#entry_tok0:]] = call {{(noundef )?(nofpclass\(nan inf\) )?}}token @llvm.experimental.convergence.entry()
  // CHECK-SPIRV:  %[[RET:.*]] = call {{(noundef )?(nofpclass\(nan inf\) )?}}[[TY:.*]] @llvm.spv.wave.readlane.i32([[TY]] %[[#]], i32 %[[#]]) [ "convergencectrl"(token %[[#entry_tok0]]) ]
  // CHECK-DXIL:  %[[RET:.*]] = call {{(noundef )?(nofpclass\(nan inf\) )?}}[[TY:.*]] @llvm.dx.wave.readlane.i32([[TY]] %[[#]], i32 %[[#]])
  // CHECK:  ret [[TY]] %[[RET]]
  return WaveReadLaneAt(expr, idx);
}


// CHECK-LABEL: test_uint
uint test_uint(uint expr, uint idx) {
  // CHECK-SPIRV: %[[#entry_tok0:]] = call {{(noundef )?(nofpclass\(nan inf\) )?}}token @llvm.experimental.convergence.entry()
  // CHECK-SPIRV:  %[[RET:.*]] = call {{(noundef )?(nofpclass\(nan inf\) )?}}[[TY:.*]] @llvm.spv.wave.readlane.i32([[TY]] %[[#]], i32 %[[#]]) [ "convergencectrl"(token %[[#entry_tok0]]) ]
  // CHECK-DXIL:  %[[RET:.*]] = call {{(noundef )?(nofpclass\(nan inf\) )?}}[[TY:.*]] @llvm.dx.wave.readlane.i32([[TY]] %[[#]], i32 %[[#]])
  // CHECK:  ret [[TY]] %[[RET]]
  return WaveReadLaneAt(expr, idx);
}

// CHECK-LABEL: test_int64_t
int64_t test_int64_t(int64_t expr, uint idx) {
  // CHECK-SPIRV: %[[#entry_tok0:]] = call {{(noundef )?(nofpclass\(nan inf\) )?}}token @llvm.experimental.convergence.entry()
  // CHECK-SPIRV:  %[[RET:.*]] = call {{(noundef )?(nofpclass\(nan inf\) )?}}[[TY:.*]] @llvm.spv.wave.readlane.i64([[TY]] %[[#]], i32 %[[#]]) [ "convergencectrl"(token %[[#entry_tok0]]) ]
  // CHECK-DXIL:  %[[RET:.*]] = call {{(noundef )?(nofpclass\(nan inf\) )?}}[[TY:.*]] @llvm.dx.wave.readlane.i64([[TY]] %[[#]], i32 %[[#]])
  // CHECK:  ret [[TY]] %[[RET]]
  return WaveReadLaneAt(expr, idx);
}


// CHECK-LABEL: test_uint64_t
uint64_t test_uint64_t(uint64_t expr, uint idx) {
  // CHECK-SPIRV: %[[#entry_tok0:]] = call {{(noundef )?(nofpclass\(nan inf\) )?}}token @llvm.experimental.convergence.entry()
  // CHECK-SPIRV:  %[[RET:.*]] = call {{(noundef )?(nofpclass\(nan inf\) )?}}[[TY:.*]] @llvm.spv.wave.readlane.i64([[TY]] %[[#]], i32 %[[#]]) [ "convergencectrl"(token %[[#entry_tok0]]) ]
  // CHECK-DXIL:  %[[RET:.*]] = call {{(noundef )?(nofpclass\(nan inf\) )?}}[[TY:.*]] @llvm.dx.wave.readlane.i64([[TY]] %[[#]], i32 %[[#]])
  // CHECK:  ret [[TY]] %[[RET]]
  return WaveReadLaneAt(expr, idx);
}

#ifdef __HLSL_ENABLE_16_BIT
// CHECK-LABEL: test_int16
int16_t test_int16(int16_t expr, uint idx) {
  // CHECK-SPIRV: %[[#entry_tok1:]] = call {{(noundef )?(nofpclass\(nan inf\) )?}}token @llvm.experimental.convergence.entry()
  // CHECK-SPIRV:  %[[RET:.*]] = call {{(noundef )?(nofpclass\(nan inf\) )?}}[[TY:.*]] @llvm.spv.wave.readlane.i16([[TY]] %[[#]], i32 %[[#]]) [ "convergencectrl"(token %[[#entry_tok1]]) ]
  // CHECK-DXIL:  %[[RET:.*]] = call {{(noundef )?(nofpclass\(nan inf\) )?}}[[TY:.*]] @llvm.dx.wave.readlane.i16([[TY]] %[[#]], i32 %[[#]])
  // CHECK:  ret [[TY]] %[[RET]]
  return WaveReadLaneAt(expr, idx);
}


// CHECK-LABEL: test_uint16
uint16_t test_uint16(uint16_t expr, uint idx) {
  // CHECK-SPIRV: %[[#entry_tok1:]] = call {{(noundef )?(nofpclass\(nan inf\) )?}}token @llvm.experimental.convergence.entry()
  // CHECK-SPIRV:  %[[RET:.*]] = call {{(noundef )?(nofpclass\(nan inf\) )?}}[[TY:.*]] @llvm.spv.wave.readlane.i16([[TY]] %[[#]], i32 %[[#]]) [ "convergencectrl"(token %[[#entry_tok1]]) ]
  // CHECK-DXIL:  %[[RET:.*]] = call {{(noundef )?(nofpclass\(nan inf\) )?}}[[TY:.*]] @llvm.dx.wave.readlane.i16([[TY]] %[[#]], i32 %[[#]])
  // CHECK:  ret [[TY]] %[[RET]]
  return WaveReadLaneAt(expr, idx);
}
#endif

// Test basic lowering to runtime function call with array and float values.

// CHECK-LABEL: test_half
half test_half(half expr, uint idx) {
  // CHECK-SPIRV: %[[#entry_tok2:]] = call {{(noundef )?(nofpclass\(nan inf\) )?}}token @llvm.experimental.convergence.entry()
  // CHECK-SPIRV:  %[[RET:.*]] = call fast {{(noundef )?(nofpclass\(nan inf\) )?}}[[TY:.*]] @llvm.spv.wave.readlane.f16([[TY]] %[[#]], i32 %[[#]]) [ "convergencectrl"(token %[[#entry_tok2]]) ]
  // CHECK-DXIL:  %[[RET:.*]] = call fast {{(noundef )?(nofpclass\(nan inf\) )?}}[[TY:.*]] @llvm.dx.wave.readlane.f16([[TY]] %[[#]], i32 %[[#]])
  // CHECK:  ret [[TY]] %[[RET]]
  return WaveReadLaneAt(expr, idx);
}


// CHECK-LABEL: test_double
double test_double(double expr, uint idx) {
  // CHECK-SPIRV: %[[#entry_tok3:]] = call {{(noundef )?(nofpclass\(nan inf\) )?}}token @llvm.experimental.convergence.entry()
  // CHECK-SPIRV:  %[[RET:.*]] = call fast {{(noundef )?(nofpclass\(nan inf\) )?}}[[TY:.*]] @llvm.spv.wave.readlane.f64([[TY]] %[[#]], i32 %[[#]]) [ "convergencectrl"(token %[[#entry_tok3]]) ]
  // CHECK-DXIL:  %[[RET:.*]] = call fast {{(noundef )?(nofpclass\(nan inf\) )?}}[[TY:.*]] @llvm.dx.wave.readlane.f64([[TY]] %[[#]], i32 %[[#]])
  // CHECK:  ret [[TY]] %[[RET]]
  return WaveReadLaneAt(expr, idx);
}


// CHECK-LABEL: test_floatv4
float4 test_floatv4(float4 expr, uint idx) {
  // CHECK-SPIRV: %[[#entry_tok4:]] = call {{(noundef )?(nofpclass\(nan inf\) )?}}token @llvm.experimental.convergence.entry()
  // CHECK-SPIRV:  %[[RET1:.*]] = call fast {{(noundef )?(nofpclass\(nan inf\) )?}}[[TY1:.*]] @llvm.spv.wave.readlane.v4f32([[TY1]] %[[#]], i32 %[[#]]) [ "convergencectrl"(token %[[#entry_tok4]]) ]
  // CHECK-DXIL:  %[[RET1:.*]] = call fast {{(noundef )?(nofpclass\(nan inf\) )?}}[[TY1:.*]] @llvm.dx.wave.readlane.v4f32([[TY1]] %[[#]], i32 %[[#]])
  // CHECK:  ret [[TY1]] %[[RET1]]
  return WaveReadLaneAt(expr, idx);
}

// CHECK-DXIL: declare i32 @llvm.dx.wave.readlane.i32(i32, i32) #[[#attr:]]
// CHECK-SPIRV: declare i32 @llvm.spv.wave.readlane.i32(i32, i32) #[[#attr:]]
// CHECK-DXIL: declare i64 @llvm.dx.wave.readlane.i64(i64, i32) #[[#attr:]]
// CHECK-SPIRV: declare i64 @llvm.spv.wave.readlane.i64(i64, i32) #[[#attr:]]
// CHECK-DXIL: declare i16 @llvm.dx.wave.readlane.i16(i16, i32) #[[#attr:]]
// CHECK-SPIRV: declare i16 @llvm.spv.wave.readlane.i16(i16, i32) #[[#attr:]]
// CHECK-DXIL: declare half @llvm.dx.wave.readlane.f16(half, i32) #[[#attr:]]
// CHECK-SPIRV: declare half @llvm.spv.wave.readlane.f16(half, i32) #[[#attr:]]
// CHECK-DXIL: declare double @llvm.dx.wave.readlane.f64(double, i32) #[[#attr:]]
// CHECK-SPIRV: declare double @llvm.spv.wave.readlane.f64(double, i32) #[[#attr:]]
// CHECK-DXIL: declare <4 x float> @llvm.dx.wave.readlane.v4f32(<4 x float>, i32) #[[#attr]]
// CHECK-SPIRV: declare <4 x float> @llvm.spv.wave.readlane.v4f32(<4 x float>, i32) #[[#attr]]

// CHECK: attributes #[[#attr]] = {{{.*}} convergent {{.*}}}
