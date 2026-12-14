// RUN: %clang_cc1 -finclude-default-header -triple dxil-pc-shadermodel6.6-library -fsyntax-only -verify -verify-ignore-unexpected=note %s
// RUN: %clang_cc1 -finclude-default-header -triple dxil-pc-shadermodel6.6-library -std=hlsl2021 -fsyntax-only -verify -verify-ignore-unexpected=note %s
// RUN: %clang_cc1 -finclude-default-header -triple dxil-pc-shadermodel6.6-library -Wno-vector-conversion -Wno-matrix-conversion -Wno-deprecated-declarations -fsyntax-only -verify=quiet %s

// quiet-no-diagnostics

float2 vector_truncation(float3 A, float2 B) {
  return min(A, B);
  // expected-warning@-1 {{implicit conversion truncates vector argument}}
}

float2x2 matrix_truncation(float2x3 A, float3x2 B) {
  return max(A, B);
  // expected-warning@-1 2{{implicit conversion truncates matrix argument}}
}

float min_float_int(float F, int I) {
  return min(F, I);
  // expected-warning@-1 {{In 202x mismatched float/int lowering for min is deprecated. Explicitly cast parameters.}}
}

float min_int_float(int I, float F) {
  return min(I, F);
  // expected-warning@-1 {{In 202x mismatched int/float lowering for min is deprecated. Explicitly cast parameters.}}
}

float max_float_int(float F, int I) {
  return max(F, I);
  // expected-warning@-1 {{In 202x mismatched float/int lowering for max is deprecated. Explicitly cast parameters.}}
}

float max_int_float(int I, float F) {
  return max(I, F);
  // expected-warning@-1 {{In 202x mismatched int/float lowering for max is deprecated. Explicitly cast parameters.}}
}

void scalar_warning_boundaries(float F, int I, uint U, double D, float1 F1,
                               int1 I1, float2 F2, int2 I2) {
  (void)min(F, F);
  (void)max(I, I);
  (void)min(F, U);
  (void)max(D, I);
  (void)min(F1, I1);
  (void)max(F2, I2);
}
