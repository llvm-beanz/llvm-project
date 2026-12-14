// RUN: %clang_cc1 -finclude-default-header -x hlsl -triple dxil-pc-shadermodel6.3-library %s -fnative-half-type -fnative-int16-type -emit-llvm -o - | FileCheck %s

// CHECK-LABEL: define {{.*}}test_ldexp_half
// CHECK: [[EXP2:%.*]] = call fast {{(noundef )?(nofpclass\(nan inf\) )?}}half @llvm.exp2.f16(half %{{.*}})
// CHECK: [[MUL:%.*]] = fmul fast half [[EXP2]], %{{.*}}
// CHECK: ret half [[MUL]]
half test_ldexp_half(half X, half Exp) { return ldexp(X, Exp); }

// CHECK-LABEL: define {{.*}}test_ldexp_half2
// CHECK: [[EXP2:%.*]] = call fast {{(noundef )?(nofpclass\(nan inf\) )?}}<2 x half> @llvm.exp2.v2f16(<2 x half> %{{.*}})
// CHECK: [[MUL:%.*]] = fmul fast <2 x half> [[EXP2]], %{{.*}}
// CHECK: ret <2 x half> [[MUL]]
half2 test_ldexp_half2(half2 X, half2 Exp) { return ldexp(X, Exp); }

// CHECK-LABEL: define {{.*}}test_ldexp_half3
// CHECK: [[EXP2:%.*]] = call fast {{(noundef )?(nofpclass\(nan inf\) )?}}<3 x half> @llvm.exp2.v3f16(<3 x half> %{{.*}})
// CHECK: [[MUL:%.*]] = fmul fast <3 x half> [[EXP2]], %{{.*}}
// CHECK: ret <3 x half> [[MUL]]
half3 test_ldexp_half3(half3 X, half3 Exp) { return ldexp(X, Exp); }

// CHECK-LABEL: define {{.*}}test_ldexp_half4
// CHECK: [[EXP2:%.*]] = call fast {{(noundef )?(nofpclass\(nan inf\) )?}}<4 x half> @llvm.exp2.v4f16(<4 x half> %{{.*}})
// CHECK: [[MUL:%.*]] = fmul fast <4 x half> [[EXP2]], %{{.*}}
// CHECK: ret <4 x half> [[MUL]]
half4 test_ldexp_half4(half4 X, half4 Exp) { return ldexp(X, Exp); }

// CHECK-LABEL: define {{.*}}test_ldexp_float
// CHECK: [[EXP2:%.*]] = call fast {{(noundef )?(nofpclass\(nan inf\) )?}}float @llvm.exp2.f32(float %{{.*}})
// CHECK: [[MUL:%.*]] = fmul fast float [[EXP2]], %{{.*}}
// CHECK: ret float [[MUL]]
float test_ldexp_float(float X, float Exp) { return ldexp(X, Exp); }

// CHECK-LABEL: define {{.*}}test_ldexp_float2
// CHECK: [[EXP2:%.*]] = call fast {{(noundef )?(nofpclass\(nan inf\) )?}}<2 x float> @llvm.exp2.v2f32(<2 x float> %{{.*}})
// CHECK: [[MUL:%.*]] = fmul fast <2 x float> [[EXP2]], %{{.*}}
// CHECK: ret <2 x float> [[MUL]]
float2 test_ldexp_float2(float2 X, float2 Exp) { return ldexp(X, Exp); }

// CHECK-LABEL: define {{.*}}test_ldexp_float3
// CHECK: [[EXP2:%.*]] = call fast {{(noundef )?(nofpclass\(nan inf\) )?}}<3 x float> @llvm.exp2.v3f32(<3 x float> %{{.*}})
// CHECK: [[MUL:%.*]] = fmul fast <3 x float> [[EXP2]], %{{.*}}
// CHECK: ret <3 x float> [[MUL]]
float3 test_ldexp_float3(float3 X, float3 Exp) { return ldexp(X, Exp); }

// CHECK-LABEL: define {{.*}}test_ldexp_float4
// CHECK: [[EXP2:%.*]] = call fast {{(noundef )?(nofpclass\(nan inf\) )?}}<4 x float> @llvm.exp2.v4f32(<4 x float> %{{.*}})
// CHECK: [[MUL:%.*]] = fmul fast <4 x float> [[EXP2]], %{{.*}}
// CHECK: ret <4 x float> [[MUL]]
float4 test_ldexp_float4(float4 X, float4 Exp) { return ldexp(X, Exp); }

// CHECK-LABEL: define {{.*}}test_ldexp_float5
// CHECK: [[EXP2:%.*]] = call fast {{(noundef )?(nofpclass\(nan inf\) )?}}<5 x float> @llvm.exp2.v5f32(<5 x float> %{{.*}})
// CHECK: [[MUL:%.*]] = fmul fast <5 x float> [[EXP2]], %{{.*}}
// CHECK: ret <5 x float> [[MUL]]
vector<float, 5> test_ldexp_float5(vector<float, 5> X, vector<float, 5> Exp) { return ldexp(X, Exp); }
