// RUN: %clang_cc1 -finclude-default-header -triple dxil-pc-shadermodel6.6-library %s -fnative-half-type -fnative-int16-type -emit-llvm-only -disable-llvm-passes -verify -verify-ignore-unexpected=note

void test_too_few_arg()
{
  return length();
  // expected-error@-1 {{no matching function for call to 'length'}}
}

void test_too_many_arg(float2 p0)
{
  return length(p0, p0);
  // expected-error@-1 {{no matching function for call to 'length'}}
}

float double_to_float_type(double p0) {
  return length(p0);
  // expected-warning@-1 {{In 202x 64 bit API lowering for length is deprecated}}
}


float bool_to_float_type_promotion(bool p1)
{
  return length(p1);
}

float length_int_to_float_promotion(int p1)
{
  return length(p1);
  // expected-warning@-1 {{In 202x int lowering for length is deprecated}}
}

float2 length_int2_to_float2_promotion(int2 p1)
{
  return length(p1);
  // expected-warning@-1 {{In 202x int lowering for length is deprecated}}
}

float1 test_vec1_inputs(float1 p0) {
  return length(p0);
}
