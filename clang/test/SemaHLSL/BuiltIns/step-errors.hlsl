// RUN: %clang_cc1 -finclude-default-header -triple dxil-pc-shadermodel6.6-library %s -fnative-half-type -fnative-int16-type -disable-llvm-passes -verify -verify-ignore-unexpected=note

void test_too_few_arg()
{
  return step();
  // expected-error@-1 {{no matching function for call to 'step'}}
}

void test_too_many_arg(float2 p0)
{
  return step(p0, p0, p0);
  // expected-error@-1 {{no matching function for call to 'step'}}
}

bool test_bool_to_float_type_promotion(bool p1)
{
  return step(p1, p1);
  // expected-warning@-1 {{implicit conversion turns floating-point number into integer}}
  // expected-warning@-2 {{implicit conversion turns floating-point number into bool}}
}

float1 test_vec1_inputs(float1 p0, float1 p1)
{
  return step(p0, p1);
}
