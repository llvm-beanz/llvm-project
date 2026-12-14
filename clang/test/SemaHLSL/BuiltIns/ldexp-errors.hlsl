// RUN: %clang_cc1 -finclude-default-header -triple dxil-pc-shadermodel6.6-library %s -fnative-half-type -fnative-int16-type -emit-llvm-only -disable-llvm-passes -verify -verify-ignore-unexpected=note

float test_double_inputs(double p0, double p1) {
  return ldexp(p0, p1);
  // expected-warning@-1 {{In 202x 64 bit API lowering for ldexp is deprecated}}
}

float test_int_inputs(int p0, int p1, int p2) {
  return ldexp(p0, p1);
  // expected-warning@-1 {{In 202x int lowering for ldexp is deprecated}}
}

float1 test_vec1_inputs(float1 p0, float1 p1) {
  return ldexp(p0, p1);
}
