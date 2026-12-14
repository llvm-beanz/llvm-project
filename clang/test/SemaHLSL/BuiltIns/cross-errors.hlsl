// RUN: %clang_cc1 -finclude-default-header -triple dxil-pc-shadermodel6.6-library %s -fnative-half-type -fnative-int16-type -disable-llvm-passes -verify -verify-ignore-unexpected=note

void test_too_few_arg()
{
  return cross();
  // expected-error@-1 {{no matching function for call to 'cross'}}
}

void test_too_many_arg(float3 p0)
{
  return cross(p0, p0, p0);
  // expected-error@-1 {{no matching function for call to 'cross'}}
}

float2 test_cross_float2(float2 p1, float2 p2)
{
  return cross(p1, p2);
  // expected-error@-1 {{no matching function for call to 'cross'}}
}

float3 test_integer_splat(int p0)
{
  return cross(p0,p0);
  // expected-warning@-1 {{In 202x int lowering for cross is deprecated}}
}
