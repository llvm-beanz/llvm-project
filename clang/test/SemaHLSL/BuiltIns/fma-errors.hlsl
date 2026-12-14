// RUN: %clang_cc1 -finclude-default-header -fnative-half-type -x hlsl \
// RUN:   -triple dxil-pc-shadermodel6.6-library %s -Wdouble-promotion \
// RUN:   -emit-llvm-only -disable-llvm-passes -verify \
// RUN:   -verify-ignore-unexpected=note
// RUN: %clang_cc1 -finclude-default-header -fnative-half-type -x hlsl \
// RUN:   -triple spirv-unknown-vulkan-library %s -Wdouble-promotion \
// RUN:   -emit-llvm-only -disable-llvm-passes -verify \
// RUN:   -verify-ignore-unexpected=note

float bad_float(float a, float b, float c) {
  return fma(a, b, c);
  // expected-error@-1 {{no matching function for call to 'fma'}}
}

float2 bad_float2(float2 a, float2 b, float2 c) {
  return fma(a, b, c);
  // expected-error@-1 {{no matching function for call to 'fma'}}
}

float2x2 bad_float2x2(float2x2 a, float2x2 b, float2x2 c) {
  return fma(a, b, c);
  // expected-error@-1 {{no matching function for call to 'fma'}}
}

half bad_half(half a, half b, half c) {
  return fma(a, b, c);
  // expected-error@-1 {{no matching function for call to 'fma'}}
}

half2 bad_half2(half2 a, half2 b, half2 c) {
  return fma(a, b, c);
  // expected-error@-1 {{no matching function for call to 'fma'}}
}

half2x2 bad_half2x2(half2x2 a, half2x2 b, half2x2 c) {
  return fma(a, b, c);
  // expected-error@-1 {{no matching function for call to 'fma'}}
}

double mixed_bad_second(double a, float b, double c) {
  return fma(a, b, c);
  // expected-error@-1 {{no matching function for call to 'fma'}}
}

double mixed_bad_third(double a, double b, half c) {
  return fma(a, b, c);
  // expected-error@-1 {{no matching function for call to 'fma'}}
}

double2 mixed_bad_second_vec(double2 a, float2 b, double2 c) {
  return fma(a, b, c);
  // expected-error@-1 {{no matching function for call to 'fma'}}
}

double2 mixed_bad_third_vec(double2 a, double2 b, float2 c) {
  return fma(a, b, c);
  // expected-error@-1 {{no matching function for call to 'fma'}}
}

double2x2 mixed_bad_second_mat(double2x2 a, float2x2 b, double2x2 c) {
  return fma(a, b, c);
  // expected-error@-1 {{no matching function for call to 'fma'}}
}

double2x2 mixed_bad_third_mat(double2x2 a, double2x2 b, half2x2 c) {
  return fma(a, b, c);
  // expected-error@-1 {{no matching function for call to 'fma'}}
}

double shape_mismatch_second(double a, double2 b, double c) {
  return fma(a, b, c);
  // expected-warning@-1 {{mismatched vector/scalar lowering for fma is deprecated}}
  // expected-warning@-2 {{implicit conversion turns vector to scalar}}
}

double2 shape_mismatch_third(double2 a, double2 b, double c) {
  return fma(a, b, c);
  // expected-warning@-1 {{mismatched vector/scalar lowering for fma is deprecated}}
}

double2x2 shape_mismatch_scalar_mat(double2x2 a, double b, double2x2 c) {
  return fma(a, b, c);
}

double2x2 shape_mismatch_vec_mat(double2x2 a, double2 b, double2x2 c) {
  return fma(a, b, c);
  // expected-error@-1 {{no matching function for call to 'fma'}}
}

int bad_int(int a, int b, int c) {
  return fma(a, b, c);
  // expected-error@-1 {{no matching function for call to 'fma'}}
}

int2 bad_int2(int2 a, int2 b, int2 c) {
  return fma(a, b, c);
  // expected-error@-1 {{no matching function for call to 'fma'}}
}

bool bad_bool(bool a, bool b, bool c) {
  return fma(a, b, c);
  // expected-error@-1 {{no matching function for call to 'fma'}}
}

bool2 bad_bool2(bool2 a, bool2 b, bool2 c) {
  return fma(a, b, c);
  // expected-error@-1 {{no matching function for call to 'fma'}}
}

bool2x2 bad_bool2x2(bool2x2 a, bool2x2 b, bool2x2 c) {
  return fma(a, b, c);
  // expected-error@-1 {{no matching function for call to 'fma'}}
}
