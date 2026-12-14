// RUN: %clang_cc1 -finclude-default-header -x hlsl -triple dxil-pc-shadermodel6.3-library %s -fnative-half-type -fnative-int16-type -emit-llvm -o - | FileCheck %s

// CHECK-LABEL: test_lit_half
// CHECK: %cmp.i{{(\.i[0-9]*)*}} = fcmp fast olt half %{{.*}}, 0.000000e+00
// CHECK: %hlsl.select.i{{(\.i[0-9]*)*}} = select fast i1 %{{.*}}, half 0.000000e+00, half %{{.*}}
// CHECK: %vecinit.i{{(\.i[0-9]*)*}} = insertelement <4 x half> <half 1.000000e+00, half poison, half poison, half poison>, half %{{.*}}, i32 1
// CHECK: %vecinit2.i{{(\.i[0-9]*)*}} = insertelement <4 x half> %{{.*}}, half 1.000000e+00, i32 3
// CHECK: %cmp4.i{{(\.i[0-9]*)*}} = fcmp fast olt half %{{.*}}, 0.000000e+00
// CHECK: %hlsl.or.i{{(\.i[0-9]*)*}} = or i1 %{{.*}}, %{{.*}}
// CHECK: [[LOG:%.*]] = call fast {{(noundef )?(nofpclass\(nan inf\) )?}}half @llvm.log.f16(half %{{.*}})
// CHECK: [[MUL:%.*]] = fmul fast half [[LOG]], %{{.*}}
// CHECK: store half [[MUL]], ptr [[NORMAL_ADDR:%.*]]
// CHECK-NEXT: [[NORMAL:%.*]] = load half, ptr [[NORMAL_ADDR]]
// CHECK: [[EXP:%.*]] = call fast {{(noundef )?(nofpclass\(nan inf\) )?}}half @llvm.exp.f16(half [[NORMAL]])
// CHECK: [[SPECULAR:%.*]] = select fast i1 %{{.*}}, half 0.000000e+00, half %{{.*}}
// CHECK: [[PTR:%.*]] = getelementptr i8, ptr %Result.i{{(\.i[0-9]*)*}}, i32 4
// CHECK: store half [[SPECULAR]], ptr [[PTR]], align 2
// CHECK: ret <4 x half> %{{.*}}
half4 test_lit_half(half NDotL, half NDotH, half M) { return lit(NDotL, NDotH, M); }

// CHECK-LABEL: test_lit_float
// CHECK: %cmp.i{{(\.i[0-9]*)*}} = fcmp fast olt float %{{.*}}, 0.000000e+00
// CHECK: %hlsl.select.i{{(\.i[0-9]*)*}} = select fast i1 %{{.*}}, float 0.000000e+00, float %{{.*}}
// CHECK: %vecinit.i{{(\.i[0-9]*)*}} = insertelement <4 x float> <float 1.000000e+00, float poison, float poison, float poison>, float %{{.*}}, i32 1
// CHECK: %vecinit2.i{{(\.i[0-9]*)*}} = insertelement <4 x float> %{{.*}}, float 1.000000e+00, i32 3
// CHECK: %cmp4.i{{(\.i[0-9]*)*}} = fcmp fast olt float %{{.*}}, 0.000000e+00
// CHECK: %hlsl.or.i{{(\.i[0-9]*)*}} = or i1 %{{.*}}, %{{.*}}
// CHECK: [[LOG:%.*]] = call fast {{(noundef )?(nofpclass\(nan inf\) )?}}float @llvm.log.f32(float %{{.*}})
// CHECK: [[MUL:%.*]] = fmul fast float [[LOG]], %{{.*}}
// CHECK: store float [[MUL]], ptr [[NORMAL_ADDR:%.*]]
// CHECK-NEXT: [[NORMAL:%.*]] = load float, ptr [[NORMAL_ADDR]]
// CHECK: [[EXP:%.*]] = call fast {{(noundef )?(nofpclass\(nan inf\) )?}}float @llvm.exp.f32(float [[NORMAL]])
// CHECK: [[SPECULAR:%.*]] = select fast i1 %{{.*}}, float 0.000000e+00, float %{{.*}}
// CHECK: [[PTR:%.*]] = getelementptr i8, ptr %Result.i{{(\.i[0-9]*)*}}, i32 8
// CHECK: store float [[SPECULAR]], ptr [[PTR]], align 4
// CHECK: ret <4 x float> %{{.*}}
float4 test_lit_float(float NDotL, float NDotH, float M) { return lit(NDotL, NDotH, M); }
