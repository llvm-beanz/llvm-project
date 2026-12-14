// RUN: %clang_cc1 -finclude-default-header -x hlsl -triple dxil-pc-shadermodel6.6-library %s -fnative-int16-type -emit-llvm-only -disable-llvm-passes -verify -verify-ignore-unexpected=note

// Public calls diagnose domain and shape normalization rather than implicit
// parameter conversions.

uint builtin_f32tof16_too_few_arg() {
  return __builtin_hlsl_elementwise_f32tof16();
  // expected-error@-1 {{too few arguments to function call, expected 1, have 0}}
}

uint builtin_f32tof16_too_many_arg(uint p0) {
  return __builtin_hlsl_elementwise_f32tof16(p0, p0);
  // expected-error@-1 {{too many arguments to function call, expected 1, have 2}}
}

uint builtin_f32tof16_bool(bool p0) {
  return __builtin_hlsl_elementwise_f32tof16(p0);
  // expected-error@-1 {{1st argument must be a scalar or vector of floating-point types (was 'bool')}}
}

uint builtin_f32tof16_bool4(bool4 p0) {
  return __builtin_hlsl_elementwise_f32tof16(p0);
  // expected-error@-1 {{1st argument must be a scalar or vector of floating-point types (was 'bool4' (aka 'vector<bool, 4>')}}
}

uint builtin_f32tof16_short(short p0) {
  return __builtin_hlsl_elementwise_f32tof16(p0);
  // expected-error@-1 {{1st argument must be a scalar or vector of floating-point types (was 'short')}}
}

uint builtin_f32tof16_unsigned_short(unsigned short p0) {
  return __builtin_hlsl_elementwise_f32tof16(p0);
  // expected-error@-1 {{1st argument must be a scalar or vector of floating-point types (was 'unsigned short')}}
}

uint builtin_f32tof16_int(int p0) {
  return __builtin_hlsl_elementwise_f32tof16(p0);
  // expected-error@-1 {{1st argument must be a scalar or vector of floating-point types (was 'int')}}
}

uint builtin_f32tof16_int64_t(long p0) {
  return __builtin_hlsl_elementwise_f32tof16(p0);
  // expected-error@-1 {{1st argument must be a scalar or vector of floating-point types (was 'long')}}
}

uint2 builtin_f32tof16_int2_to_float2_promotion(int2 p0) {
  return __builtin_hlsl_elementwise_f32tof16(p0);
  // expected-error@-1 {{1st argument must be a scalar or vector of floating-point types (was 'int2' (aka 'vector<int, 2>'))}}
}

uint builtin_f32tof16_half(half p0) {
  return __builtin_hlsl_elementwise_f32tof16(p0);
  // expected-error@-1 {{1st argument must be a scalar or vector of floating-point types (was 'half')}}
}

uint builtin_f32tof16_half4(half4 p0) {
  return __builtin_hlsl_elementwise_f32tof16(p0);
  // expected-error@-1 {{1st argument must be a scalar or vector of floating-point types (was 'half4' (aka 'vector<half, 4>'))}}
}

uint builtin_f32tof16_float(unsigned int p0) {
  return __builtin_hlsl_elementwise_f32tof16(p0);
  // expected-error@-1 {{1st argument must be a scalar or vector of floating-point types (was 'unsigned int')}}
}

uint builtin_f32tof16_double(double p0) {
  return __builtin_hlsl_elementwise_f32tof16(p0);
  // expected-error@-1 {{1st argument must be a scalar or vector of floating-point types (was 'double')}}
}

uint f32tof16_too_few_arg() {
  return f32tof16();
  // expected-error@-1 {{no matching function for call to 'f32tof16'}}
}

uint f32tof16_too_many_arg(uint p0) {
  return f32tof16(p0, p0);
  // expected-error@-1 {{no matching function for call to 'f32tof16'}}
}

// Header normalization converts bool to float.
uint f32tof16_bool(bool p0) {
  return f32tof16(p0);
}

// Header normalization converts bool3 to float3.
uint f32tof16_bool3(bool3 p0) {
  return f32tof16(p0);
  // expected-warning@-1 {{implicit conversion turns vector to scalar}}
}


// Header normalization converts short to float.
uint f32tof16_int16_t(short p0) {
  return f32tof16(p0);
  // expected-warning@-1 {{In 202x int lowering for f32tof16 is deprecated}}
}

// Header normalization converts unsigned short to float.
uint f32tof16_int16_t(unsigned short p0) {
  return f32tof16(p0);
  // expected-warning@-1 {{In 202x int lowering for f32tof16 is deprecated}}
}

// Header normalization converts int to float.
uint f32tof16_int(int p0) {
  return f32tof16(p0);
  // expected-warning@-1 {{In 202x int lowering for f32tof16 is deprecated}}
}

// Header normalization converts long to float.
uint f32tof16_int64_t(long p0) {
  return f32tof16(p0);
  // expected-warning@-1 {{In 202x int lowering for f32tof16 is deprecated}}
}

// Header normalization converts int3 to float3.
uint2 f32tof16_int2_to_float2_promotion(int3 p0) {
  return f32tof16(p0);
  // expected-warning@-1 {{In 202x int lowering for f32tof16 is deprecated}}
  // expected-warning@-2 {{implicit conversion truncates vector}}
}

// Header normalization converts half to float.
uint f32tof16_half(half p0) {
  return f32tof16(p0);
}

// Header normalization converts half2 to float2.
uint f32tof16_half2(half2 p0) {
  return f32tof16(p0);
  // expected-warning@-1 {{implicit conversion turns vector to scalar}}
}

// Header normalization converts uint to float.
uint f32tof16_float(uint p0) {
  return f32tof16(p0);
  // expected-warning@-1 {{In 202x int lowering for f32tof16 is deprecated}}
}

// Header normalization converts double to float.
uint f32tof16_double(double p0) {
  return f32tof16(p0);
  // expected-warning@-1 {{In 202x 64 bit API lowering for f32tof16 is deprecated}}
}
