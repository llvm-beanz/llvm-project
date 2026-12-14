// RUN: %clang_cc1 -finclude-default-header -triple dxil-pc-shadermodel6.6-library -fnative-half-type -fnative-int16-type -Wno-deprecated-declarations -Wno-vector-conversion -Wno-matrix-conversion -emit-llvm -o - %s | FileCheck %s --check-prefixes=CHECK,NATIVE_HALF -DTARGET=dx
// RUN: %clang_cc1 -finclude-default-header -triple spirv-unknown-vulkan-library -Wno-deprecated-declarations -Wno-vector-conversion -Wno-matrix-conversion -emit-llvm -o - %s | FileCheck %s --check-prefixes=CHECK,NO_HALF -DTARGET=spv

// CHECK-LABEL: define {{.*}}test_clamp_mixed
// CHECK: sitofp {{.*}}i32 {{.*}} to float
// CHECK: shufflevector <3 x float>
// CHECK: call {{.*}}<3 x float> @llvm.[[TARGET]].nclamp.v3f32(
// CHECK: ret <3 x float>
float3 test_clamp_mixed(float3 V, int Lo, int Hi) {
  return clamp(V, Lo, Hi);
}

// CHECK-LABEL: define {{.*}}test_clamp_truncate
// CHECK: shufflevector <3 x float> {{.*}}<2 x i32> <i32 0, i32 1>
// CHECK: call {{.*}}<2 x float> @llvm.[[TARGET]].nclamp.v2f32(
// CHECK: ret <2 x float>
float2 test_clamp_truncate(float3 V, int2 Lo, uint3 Hi) {
  return clamp(V, Lo, Hi);
}

// CHECK-LABEL: define {{.*}}test_max_wide_signed
// CHECK: zext i32 {{.*}} to i64
// CHECK: call {{.*}}i64 @llvm.umax.i64(
// CHECK: ret i64
uint64_t test_max_wide_signed(int64_t V, uint Lo) {
  return max(V, Lo);
}

// CHECK-LABEL: define {{.*}}test_wave_bool
// CHECK: uitofp {{.*}}<3 x i1> {{.*}} to <3 x float>
// CHECK: call {{.*}}<3 x float> @llvm.[[TARGET]].wave.prefix.sum.v3f32(
// CHECK: ret <3 x float>
float3 test_wave_bool(bool3 V) {
  return WavePrefixSum(V);
}

// CHECK-LABEL: define {{.*}}test_clamp_matrices
// CHECK: call {{.*}}<4 x float> @llvm.[[TARGET]].nclamp.v4f32(
// CHECK: ret {{.*}}<4 x float>
float2x2 test_clamp_matrices(float2x3 A, float3x2 B, float Lo) {
  return clamp(A, B, Lo);
}

// CHECK-LABEL: define {{.*}}test_min_half
// NATIVE_HALF: call {{.*}}<3 x half> @llvm.minnum.v3f16(
// NO_HALF: call {{.*}}<3 x float> @llvm.minnum.v3f32(
half3 test_min_half(half3 V, int3 Lo) {
  return min(V, Lo);
}

// CHECK-LABEL: define {{.*}}test_abs_bool
// CHECK: uitofp {{.*}}<3 x i1> {{.*}} to <3 x float>
// CHECK: call {{.*}}<3 x float> @llvm.fabs.v3f32(
// CHECK: ret <3 x float>
float3 test_abs_bool(bool3 V) {
  return abs(V);
}

// CHECK-LABEL: define {{.*}}test_mad_mixed
// CHECK: sitofp {{.*}}<2 x i32> {{.*}} to <2 x float>
// CHECK: call {{.*}}<2 x float> @llvm.fmuladd.v2f32(
// CHECK: ret <2 x float>
float2 test_mad_mixed(float3 V, int2 Scale, float Bias) {
  return mad(V, Scale, Bias);
}

// CHECK-LABEL: define {{.*}}test_mad_half
// NATIVE_HALF: call {{.*}}half @llvm.fmuladd.f16(
// NO_HALF: call {{.*}}float @llvm.fmuladd.f32(
half test_mad_half(half V, int Scale, half Bias) {
  return mad(V, Scale, Bias);
}

#ifdef __HLSL_ENABLE_16_BIT
// NATIVE_HALF-LABEL: define {{.*}}test_mad_int16
// NATIVE_HALF: call {{.*}}i16 @llvm.[[TARGET]].imad.i16(
// NATIVE_HALF: ret i16
int16_t test_mad_int16(int16_t V, int16_t Scale, int16_t Bias) {
  return mad(V, Scale, Bias);
}
#endif

// CHECK-LABEL: define {{.*}}test_mad_matrices
// CHECK: call {{.*}}<4 x float> @llvm.fmuladd.v4f32(
// CHECK: ret <4 x float>
float2x2 test_mad_matrices(float2x3 A, int3x2 B, float Bias) {
  return mad(A, B, Bias);
}

// CHECK-LABEL: define {{.*}}test_predicate_integer
// CHECK: sitofp {{.*}}<3 x i32> {{.*}} to <3 x float>
// CHECK: call {{.*}}<3 x i1> @llvm.[[TARGET]].isnan.v3f32(
// CHECK: ret <3 x i1>
bool3 test_predicate_integer(int3 V) {
  return isnan(V);
}

// CHECK-LABEL: define {{.*}}test_sign_half
// NATIVE_HALF: call {{.*}}i32 @llvm.[[TARGET]].sign.f16(half
// NO_HALF: call {{.*}}i32 @llvm.[[TARGET]].sign.f32(float
int test_sign_half(half V) {
  return sign(V);
}

// CHECK-LABEL: define {{.*}}test_dst_integer
// CHECK: mul i32
// CHECK-NOT: @llvm.fmuladd
// CHECK: ret <4 x i32>
uint4 test_dst_integer(int4 A, uint4 B) {
  return dst(A, B);
}

// CHECK-LABEL: define {{.*}}test_all_vector1
// CHECK: call {{.*}}i1 @llvm.vector.reduce.and.v1i1(
// CHECK: ret i1
bool test_all_vector1(float1 V) {
  return all(V);
}
