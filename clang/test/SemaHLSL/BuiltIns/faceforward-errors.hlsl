// RUN: %clang_cc1 -finclude-default-header -triple dxil-pc-shadermodel6.6-library %s -fnative-half-type -fnative-int16-type -emit-llvm-only -disable-llvm-passes -verify -verify-ignore-unexpected=note

float test_double_inputs(double p0, double p1, double p2) {
  return faceforward(p0, p1, p2);
  // expected-warning@-1 {{In 202x 64 bit API lowering for faceforward is deprecated}}
}

float test_int_inputs(int p0, int p1, int p2) {
  return faceforward(p0, p1, p2);
  // expected-warning@-1 {{In 202x int lowering for faceforward is deprecated}}
}

float1 test_vec1_inputs(float1 p0, float1 p1, float1 p2) {
  return faceforward(p0, p1, p2);
}

typedef float float5 __attribute__((ext_vector_type(5)));

float5 test_vec5_inputs(float5 p0, float5 p1, float5 p2) {
  return faceforward(p0, p1, p2);
  // expected-error@-1  {{no matching function for call to 'faceforward'}}
}
