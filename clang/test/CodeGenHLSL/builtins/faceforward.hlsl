// RUN: %clang_cc1 -finclude-default-header -triple \
// RUN:   dxil-pc-shadermodel6.3-library %s -fnative-half-type -fnative-int16-type \
// RUN:   -emit-llvm -o - | FileCheck %s --check-prefixes=CHECK,DXCHECK
// RUN: %clang_cc1 -finclude-default-header -triple \
// RUN:   spirv-unknown-vulkan-library %s -fnative-half-type -fnative-int16-type \
// RUN:   -emit-llvm -o - | FileCheck %s --check-prefixes=CHECK,SPVCHECK

// CHECK-LABEL: test_faceforward_half
// CHECK: %hlsl.dot.i{{(\.i[0-9]*)*}} = fmul fast half %{{.*}}, %{{.*}}
// CHECK: %cmp.i{{(\.i[0-9]*)*}} = fcmp fast olt half %hlsl.dot.i{{(\.i[0-9]*)*}}, 0.000000e+00
// CHECK: %fneg.i{{(\.i[0-9]*)*}} = fneg fast half %{{.*}}
// CHECK: %hlsl.select.i{{(\.i[0-9]*)*}} = select fast i1 %cmp.i{{(\.i[0-9]*)*}}, half %{{.*}}, half %fneg.i{{(\.i[0-9]*)*}}
// CHECK: ret half %hlsl.select.i{{(\.i[0-9]*)*}}
half test_faceforward_half(half N, half I, half Ng) { return faceforward(N, I, Ng); }

// CHECK-LABEL: test_faceforward_half1
// CHECK: %[[HALF_DOT:.*]] = fmul fast half
// CHECK: %[[HALF_CMP:.*]] = fcmp fast olt half %[[HALF_DOT]], 0.000000e+00
// CHECK: %[[HALF_NEG:.*]] = fneg fast <1 x half>
// CHECK: %[[HALF_RESULT:.*]] = select fast i1 %[[HALF_CMP]], <1 x half> %{{.*}}, <1 x half> %[[HALF_NEG]]
// CHECK: ret <1 x half> %[[HALF_RESULT]]
half1 test_faceforward_half1(half1 N, half1 I, half1 Ng) { return faceforward(N, I, Ng); }

// CHECK-LABEL: test_faceforward_half2
// DXCHECK: %hlsl.dot.i{{(\.i[0-9]*)*}} = call fast {{(noundef )?(nofpclass\(nan inf\) )?}}half @llvm.[[ICF:dx]].fdot.v2f16(<2 x half> %{{.*}}, <2 x half> %{{.*}})
// SPVCHECK: %hlsl.dot.i{{(\.i[0-9]*)*}} = call fast {{(noundef )?(nofpclass\(nan inf\) )?}}half @llvm.[[ICF:spv]].fdot.v2f16(<2 x half> %{{.*}}, <2 x half> %{{.*}})
// CHECK: %cmp.i{{(\.i[0-9]*)*}} = fcmp fast olt half %hlsl.dot.i{{(\.i[0-9]*)*}}, 0.000000e+00
// CHECK: %fneg.i{{(\.i[0-9]*)*}} = fneg fast <2 x half> %{{.*}}
// CHECK: %hlsl.select.i{{(\.i[0-9]*)*}} = select fast i1 %cmp.i{{(\.i[0-9]*)*}}, <2 x half> %{{.*}}, <2 x half> %fneg.i{{(\.i[0-9]*)*}}
// CHECK: ret <2 x half> %hlsl.select.i{{(\.i[0-9]*)*}}
half2 test_faceforward_half2(half2 N, half2 I, half2 Ng) { return faceforward(N, I, Ng); }

// CHECK-LABEL: test_faceforward_half3
// CHECK: %hlsl.dot.i{{(\.i[0-9]*)*}} = call fast {{(noundef )?(nofpclass\(nan inf\) )?}}half @llvm.[[ICF]].fdot.v3f16(<3 x half> %{{.*}}, <3 x half> %{{.*}})
// CHECK: %cmp.i{{(\.i[0-9]*)*}} = fcmp fast olt half %hlsl.dot.i{{(\.i[0-9]*)*}}, 0.000000e+00
// CHECK: %fneg.i{{(\.i[0-9]*)*}} = fneg fast <3 x half> %{{.*}}
// CHECK: %hlsl.select.i{{(\.i[0-9]*)*}} = select fast i1 %cmp.i{{(\.i[0-9]*)*}}, <3 x half> %{{.*}}, <3 x half> %fneg.i{{(\.i[0-9]*)*}}
// CHECK: ret <3 x half> %hlsl.select.i{{(\.i[0-9]*)*}}
half3 test_faceforward_half3(half3 N, half3 I, half3 Ng) { return faceforward(N, I, Ng); }

// CHECK-LABEL: test_faceforward_half4
// CHECK: %hlsl.dot.i{{(\.i[0-9]*)*}} = call fast {{(noundef )?(nofpclass\(nan inf\) )?}}half @llvm.[[ICF]].fdot.v4f16(<4 x half> %{{.*}}, <4 x half> %{{.*}})
// CHECK: %cmp.i{{(\.i[0-9]*)*}} = fcmp fast olt half %hlsl.dot.i{{(\.i[0-9]*)*}}, 0.000000e+00
// CHECK: %fneg.i{{(\.i[0-9]*)*}} = fneg fast <4 x half> %{{.*}}
// CHECK: %hlsl.select.i{{(\.i[0-9]*)*}} = select fast i1 %cmp.i{{(\.i[0-9]*)*}}, <4 x half> %{{.*}}, <4 x half> %fneg.i{{(\.i[0-9]*)*}}
// CHECK: ret <4 x half> %hlsl.select.i{{(\.i[0-9]*)*}}
half4 test_faceforward_half4(half4 N, half4 I, half4 Ng) { return faceforward(N, I, Ng); }

// CHECK-LABEL: test_faceforward_float
// CHECK: %hlsl.dot.i{{(\.i[0-9]*)*}} = fmul fast float %{{.*}}, %{{.*}}
// CHECK: %cmp.i{{(\.i[0-9]*)*}} = fcmp fast olt float %hlsl.dot.i{{(\.i[0-9]*)*}}, 0.000000e+00
// CHECK: %fneg.i{{(\.i[0-9]*)*}} = fneg fast float %{{.*}}
// CHECK: %hlsl.select.i{{(\.i[0-9]*)*}} = select fast i1 %cmp.i{{(\.i[0-9]*)*}}, float %{{.*}}, float %fneg.i{{(\.i[0-9]*)*}}
// CHECK: ret float %hlsl.select.i{{(\.i[0-9]*)*}}
float test_faceforward_float(float N, float I, float Ng) { return faceforward(N, I, Ng); }

// CHECK-LABEL: test_faceforward_float1
// CHECK: %[[FLOAT_DOT:.*]] = fmul fast float
// CHECK: %[[FLOAT_CMP:.*]] = fcmp fast olt float %[[FLOAT_DOT]], 0.000000e+00
// CHECK: %[[FLOAT_NEG:.*]] = fneg fast <1 x float>
// CHECK: %[[FLOAT_RESULT:.*]] = select fast i1 %[[FLOAT_CMP]], <1 x float> %{{.*}}, <1 x float> %[[FLOAT_NEG]]
// CHECK: ret <1 x float> %[[FLOAT_RESULT]]
float1 test_faceforward_float1(float1 N, float1 I, float1 Ng) { return faceforward(N, I, Ng); }

// CHECK-LABEL: test_faceforward_float2
// CHECK: %hlsl.dot.i{{(\.i[0-9]*)*}} = call fast {{(noundef )?(nofpclass\(nan inf\) )?}}float @llvm.[[ICF]].fdot.v2f32(<2 x float> %{{.*}}, <2 x float> %{{.*}})
// CHECK: %cmp.i{{(\.i[0-9]*)*}} = fcmp fast olt float %hlsl.dot.i{{(\.i[0-9]*)*}}, 0.000000e+00
// CHECK: %fneg.i{{(\.i[0-9]*)*}} = fneg fast <2 x float> %{{.*}}
// CHECK: %hlsl.select.i{{(\.i[0-9]*)*}} = select fast i1 %cmp.i{{(\.i[0-9]*)*}}, <2 x float> %{{.*}}, <2 x float> %fneg.i{{(\.i[0-9]*)*}}
// CHECK: ret <2 x float> %hlsl.select.i{{(\.i[0-9]*)*}}
float2 test_faceforward_float2(float2 N, float2 I, float2 Ng) { return faceforward(N, I, Ng); }

// CHECK-LABEL: test_faceforward_float3
// CHECK: %hlsl.dot.i{{(\.i[0-9]*)*}} = call fast {{(noundef )?(nofpclass\(nan inf\) )?}}float @llvm.[[ICF]].fdot.v3f32(<3 x float> %{{.*}}, <3 x float> %{{.*}})
// CHECK: %cmp.i{{(\.i[0-9]*)*}} = fcmp fast olt float %hlsl.dot.i{{(\.i[0-9]*)*}}, 0.000000e+00
// CHECK: %fneg.i{{(\.i[0-9]*)*}} = fneg fast <3 x float> %{{.*}}
// CHECK: %hlsl.select.i{{(\.i[0-9]*)*}} = select fast i1 %cmp.i{{(\.i[0-9]*)*}}, <3 x float> %{{.*}}, <3 x float> %fneg.i{{(\.i[0-9]*)*}}
// CHECK: ret <3 x float> %hlsl.select.i{{(\.i[0-9]*)*}}
float3 test_faceforward_float3(float3 N, float3 I, float3 Ng) { return faceforward(N, I, Ng); }

// CHECK-LABEL: test_faceforward_float4
// CHECK: %hlsl.dot.i{{(\.i[0-9]*)*}} = call fast {{(noundef )?(nofpclass\(nan inf\) )?}}float @llvm.[[ICF]].fdot.v4f32(<4 x float> %{{.*}}, <4 x float> %{{.*}})
// CHECK: %cmp.i{{(\.i[0-9]*)*}} = fcmp fast olt float %hlsl.dot.i{{(\.i[0-9]*)*}}, 0.000000e+00
// CHECK: %fneg.i{{(\.i[0-9]*)*}} = fneg fast <4 x float> %{{.*}}
// CHECK: %hlsl.select.i{{(\.i[0-9]*)*}} = select fast i1 %cmp.i{{(\.i[0-9]*)*}}, <4 x float> %{{.*}}, <4 x float> %fneg.i{{(\.i[0-9]*)*}}
// CHECK: ret <4 x float> %hlsl.select.i{{(\.i[0-9]*)*}}
float4 test_faceforward_float4(float4 N, float4 I, float4 Ng) { return faceforward(N, I, Ng); }
