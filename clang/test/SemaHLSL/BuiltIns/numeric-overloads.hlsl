// RUN: %clang_cc1 -finclude-default-header -triple dxil-pc-shadermodel6.6-library -std=hlsl2021 -fnative-half-type -fnative-int16-type -Wno-hlsl-202x-extensions -Wno-deprecated-declarations -Wno-vector-conversion -Wno-matrix-conversion -fsyntax-only -verify -verify-ignore-unexpected=note %s
// RUN: %clang_cc1 -finclude-default-header -triple spirv-unknown-vulkan-library -std=hlsl202x -fnative-half-type -fnative-int16-type -Wno-deprecated-declarations -Wno-vector-conversion -Wno-matrix-conversion -fsyntax-only -verify -verify-ignore-unexpected=note %s
// RUN: %clang_cc1 -finclude-default-header -triple dxil-pc-shadermodel6.6-library -std=hlsl202x -Wno-deprecated-declarations -Wno-vector-conversion -Wno-matrix-conversion -fsyntax-only -verify -verify-ignore-unexpected=note %s

using namespace hlsl;

#define CHECK_TYPE(E, ...) static_assert(__is_same(__decltype(E), __VA_ARGS__), #E)

static_assert(abs(-3) == 3, "signed abs remains constant evaluable");
static_assert(abs(3u) == 3u, "unsigned abs remains a constant identity");

void check_types(float F, float2 F2, float3 F3, int I, uint U, int64_t I64,
                 bool B, bool3 B3, float2x3 M23, float3x2 M32) {
  CHECK_TYPE(clamp(F, 0, 1), float);
  CHECK_TYPE(clamp(F2, 0, 1), float2);
  CHECK_TYPE(clamp(F3, 0.xx, 1.xx), float2);
  CHECK_TYPE(clamp(0, F3, 1), float3);
  CHECK_TYPE(clamp(F3, F, F3), float3);
  CHECK_TYPE(clamp(F, F, F3), float3);
  CHECK_TYPE(clamp(I, I, I), int);
  CHECK_TYPE(clamp(B, B, B), float);
  CHECK_TYPE(clamp(B, B, I), int);
  CHECK_TYPE(clamp(B3, B3, B3), float3);
  CHECK_TYPE(clamp(I64, U, I), uint64_t);
  CHECK_TYPE(clamp(M23, M32, F), float2x2);
  CHECK_TYPE(min(F3, I), float3);
  CHECK_TYPE(max(I, F3), float3);
  CHECK_TYPE(min(F, I), float);
  CHECK_TYPE(min(I, F), float);
  CHECK_TYPE(max(F, I), float);
  CHECK_TYPE(max(I, F), float);
  CHECK_TYPE(min(I64, U), uint64_t);
  CHECK_TYPE(max(U, I64), uint64_t);
  CHECK_TYPE(min(B, B), float);
  CHECK_TYPE(WavePrefixSum(B), float);
  CHECK_TYPE(WavePrefixSum(B3), float3);
  CHECK_TYPE(WavePrefixSum(U), uint);
}

#ifdef __HLSL_ENABLE_16_BIT
void check_16bit(half H, half3 H3, int I, int16_t I16, int16_t3 I163,
                uint16_t U16, float F) {
  CHECK_TYPE(clamp(H, I, I), half);
  CHECK_TYPE(clamp(H, F, H), float);
  CHECK_TYPE(clamp(H3, H, I), half3);
  CHECK_TYPE(min(I16, I16), int16_t);
  CHECK_TYPE(max(I163, I16), int16_t3);
  CHECK_TYPE(clamp(I16, I16, U16), uint16_t);
  CHECK_TYPE(WavePrefixSum(H), half);
  CHECK_TYPE(WavePrefixSum(I16), int16_t);
}
#endif

void check_shapes(vector<float, 1> V1, vector<float, 8> V8) {
  CHECK_TYPE(min(V1, V1), vector<float, 1>);
  CHECK_TYPE(clamp(V8, V8, V8), vector<float, 8>);
  CHECK_TYPE(all(V1), bool);
  CHECK_TYPE(any(V1), bool);
}

void check_catalog(float F, float3 F3, int I, int2 I2, uint U, uint3 U3,
                   int64_t I64, bool B, bool3 B3, double D, double3 D3,
                   float2x3 M23, float3x2 M32) {
  CHECK_TYPE(abs(U), uint);
  CHECK_TYPE(abs(B3), float3);
  CHECK_TYPE(abs(M23), float2x3);
  CHECK_TYPE(acos(I2), float2);
  CHECK_TYPE(sin(D3), float3);
  CHECK_TYPE(sign(D3), int3);
  CHECK_TYPE(countbits(F3), uint3);
  CHECK_TYPE(firstbitlow(D3), uint3);
  CHECK_TYPE(isnan(I2), bool2);
  CHECK_TYPE(isfinite(M23), bool2x3);
  CHECK_TYPE(all(F3), bool);
  CHECK_TYPE(any(M23), bool);

  CHECK_TYPE(mad(F, I, U), float);
  CHECK_TYPE(mad(F3, I2, U3), float2);
  CHECK_TYPE(mad(I64, U, I), uint64_t);
  CHECK_TYPE(mad(B3, B3, B3), float3);
  CHECK_TYPE(mad(M23, M32, I), float2x2);
  CHECK_TYPE(dot(F3, I2), float);
  CHECK_TYPE(dot(D3, I), double);
  CHECK_TYPE(length(I2), float);
  CHECK_TYPE(asdouble(I, U), double);
  CHECK_TYPE(cross(B, B), float3);
  CHECK_TYPE(dst(I, U), uint4);
  CHECK_TYPE(lit(F, I, U), float4);
  CHECK_TYPE(lit(F3, I2, U3), float4);
  CHECK_TYPE(refract(F3, I2, D3), float2);
  CHECK_TYPE(refract(F3, F3, U3), float3);
  CHECK_TYPE(normalize(F), float);
  CHECK_TYPE(faceforward(F, F, F), float);
  CHECK_TYPE(reflect(F, F), float);
  CHECK_TYPE(refract(F, F, F), float);
  CHECK_TYPE(clip(D), void);

  CHECK_TYPE(WaveActiveAllEqual(F3), bool3);
  CHECK_TYPE(WaveActiveBallot(B3), uint4);
  CHECK_TYPE(WaveActiveAllTrue(B3), bool);
  CHECK_TYPE(WaveActiveCountBits(B3), uint);
  CHECK_TYPE(WaveReadLaneAt(B3, I), bool3);
  CHECK_TYPE(WaveReadLaneFirst(B3), bool3);
  CHECK_TYPE(WaveActiveBitAnd(U), uint);
  CHECK_TYPE(WaveMultiPrefixSum(B, uint4(1, 2, 4, 8)), float);
}

#ifdef __HLSL_ENABLE_16_BIT
void check_catalog_16bit(half H, half3 H3, int16_t I16, uint16_t U16, float F) {
  CHECK_TYPE(abs(U16), uint16_t);
  CHECK_TYPE(abs(I16), int16_t);
  CHECK_TYPE(sign(H), int);
  CHECK_TYPE(mad(H3, I16, H), half3);
  CHECK_TYPE(mad(H, F, H), float);
  CHECK_TYPE(refract(H3, H3, F), float3);
  CHECK_TYPE(lit(H, H, H), half4);
}
#endif

struct S { float F; };

void reject_invalid(S Obj, float A[2], float2 V, float2x3 M,
                    vector<float, 8> Long) {
  min(Obj, Obj); // expected-error {{no matching function for call to 'min'}}
  max(Obj, V); // expected-error {{no matching function for call to 'max'}}
  clamp(A, 0, 1); // expected-error {{no matching function for call to 'clamp'}}
  clamp(M, V, V); // expected-error {{no matching function for call to 'clamp'}}
  WavePrefixSum(M); // expected-error {{no matching function for call to 'WavePrefixSum'}}
  WavePrefixSum(Long); // expected-error {{no matching function for call to 'WavePrefixSum'}}
  WavePrefixSum(); // expected-error {{no matching function for call to 'WavePrefixSum'}}
  abs(Obj); // expected-error {{no matching function for call to 'abs'}}
  mad(Obj, V, V); // expected-error {{no matching function for call to 'mad'}}
  mad(M, V, V); // expected-error {{no matching function for call to 'mad'}}
  all(Obj); // expected-error {{no matching function for call to 'all'}}
  clip(Obj); // expected-error {{no matching function for call to 'clip'}}
  lit(Obj, 0, 0); // expected-error {{no matching function for call to 'lit'}}
  WaveActiveBitAnd(1); // expected-error {{no matching function for call to 'WaveActiveBitAnd'}}
  WaveActiveBitOr(true); // expected-error {{no matching function for call to 'WaveActiveBitOr'}}
  WaveActiveBitXor(1.0); // expected-error {{no matching function for call to 'WaveActiveBitXor'}}
}

template <typename T, typename U>
__detail::intrinsic_result_t<
    __detail::strict_element_type_set<float>,
    __detail::intrinsic_shapes<true, 28, 65535, false>, T,
    __detail::shape_argument<U>>
shape_only(T, U);

void check_shape_only(float F, uint3 U3, S Obj) {
  CHECK_TYPE(shape_only(F, U3), float3);
  shape_only(F, Obj); // expected-error {{no matching function for call to 'shape_only'}}
}
