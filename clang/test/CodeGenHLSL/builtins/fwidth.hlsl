// RUN: %clang_cc1 -finclude-default-header  -x hlsl  -triple dxil-pc-shadermodel6.3-library %s \
// RUN:  -emit-llvm  -fnative-half-type -o - | \
// RUN:  FileCheck %s --check-prefixes=CHECK
// RUN: %clang_cc1 -finclude-default-header  -x hlsl  -triple spirv-unknown-vulkan1.3-library  %s \
// RUN:  -emit-llvm  -fnative-half-type -o - | \
// RUN:  FileCheck %s --check-prefixes=CHECK-SPIRV

// CHECK-LABEL: define {{.*}}test_f16_fwidth
// CHECK: %hlsl.ddx.coarse{{(\.i[0-9]*)*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} half @llvm.dx.ddx.coarse.f16(half %{{.*}})
// CHECK: %{{.*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} half @llvm.fabs.f16(half %{{.*}})
// CHECK: %hlsl.ddy.coarse{{(\.i[0-9]*)*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} half @llvm.dx.ddy.coarse.f16(half %{{.*}})
// CHECK: %{{.*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} half @llvm.fabs.f16(half %{{.*}})
// CHECK: %{{.*}} = fadd {{.*}} %{{.*}}, %{{.*}}
// CHECK: ret half %{{.*}}
// CHECK-SPIRV-LABEL: half @_Z15test_f16_fwidthDh
// CHECK-SPIRV: %spv.fwidth{{(\.i[0-9]*)*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} half @llvm.spv.fwidth.f16(half %{{.*}})
// CHECK-SPIRV: ret half %spv.fwidth{{(\.i[0-9]*)*}}
half test_f16_fwidth(half val) {
    return fwidth(val);
}

// CHECK-LABEL: define {{.*}}test_f16_fwidth2
// CHECK: %hlsl.ddx.coarse{{(\.i[0-9]*)*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <2 x half> @llvm.dx.ddx.coarse.v2f16(<2 x half> %{{.*}})
// CHECK: %{{.*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <2 x half> @llvm.fabs.v2f16(<2 x half> %{{.*}})
// CHECK: %hlsl.ddy.coarse{{(\.i[0-9]*)*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <2 x half> @llvm.dx.ddy.coarse.v2f16(<2 x half> %{{.*}})
// CHECK: %{{.*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <2 x half> @llvm.fabs.v2f16(<2 x half> %{{.*}})
// CHECK: %{{.*}} = fadd {{.*}} %{{.*}}, %{{.*}}
// CHECK: ret <2 x half> %{{.*}}
// CHECK-SPIRV-LABEL: <2 x half> @_Z16test_f16_fwidth2Dv2_Dh
// CHECK-SPIRV: %spv.fwidth{{(\.i[0-9]*)*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <2 x half> @llvm.spv.fwidth.v2f16(<2 x half> %{{.*}})
// CHECK-SPIRV: ret <2 x half> %spv.fwidth{{(\.i[0-9]*)*}}
half2 test_f16_fwidth2(half2 val) {
    return fwidth(val);
}

// CHECK-LABEL: define {{.*}}test_f16_fwidth3
// CHECK: %hlsl.ddx.coarse{{(\.i[0-9]*)*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <3 x half> @llvm.dx.ddx.coarse.v3f16(<3 x half> %{{.*}})
// CHECK: %{{.*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <3 x half> @llvm.fabs.v3f16(<3 x half> %{{.*}})
// CHECK: %hlsl.ddy.coarse{{(\.i[0-9]*)*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <3 x half> @llvm.dx.ddy.coarse.v3f16(<3 x half> %{{.*}})
// CHECK: %{{.*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <3 x half> @llvm.fabs.v3f16(<3 x half> %{{.*}})
// CHECK: %{{.*}} = fadd {{.*}} %{{.*}}, %{{.*}}
// CHECK: ret <3 x half> %{{.*}}
// CHECK-SPIRV-LABEL: <3 x half> @_Z16test_f16_fwidth3Dv3_Dh
// CHECK-SPIRV: %spv.fwidth{{(\.i[0-9]*)*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <3 x half> @llvm.spv.fwidth.v3f16(<3 x half> %{{.*}})
// CHECK-SPIRV: ret <3 x half> %spv.fwidth{{(\.i[0-9]*)*}}
half3 test_f16_fwidth3(half3 val) {
    return fwidth(val);
}

// CHECK-LABEL: define {{.*}}test_f16_fwidth4
// CHECK: %hlsl.ddx.coarse{{(\.i[0-9]*)*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <4 x half> @llvm.dx.ddx.coarse.v4f16(<4 x half> %{{.*}})
// CHECK: %{{.*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <4 x half> @llvm.fabs.v4f16(<4 x half> %{{.*}})
// CHECK: %hlsl.ddy.coarse{{(\.i[0-9]*)*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <4 x half> @llvm.dx.ddy.coarse.v4f16(<4 x half> %{{.*}})
// CHECK: %{{.*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <4 x half> @llvm.fabs.v4f16(<4 x half> %{{.*}})
// CHECK: %{{.*}} = fadd {{.*}} %{{.*}}, %{{.*}}
// CHECK: ret <4 x half> %{{.*}}
// CHECK-SPIRV-LABEL: <4 x half> @_Z16test_f16_fwidth4Dv4_Dh
// CHECK-SPIRV: %spv.fwidth{{(\.i[0-9]*)*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <4 x half> @llvm.spv.fwidth.v4f16(<4 x half> %{{.*}})
// CHECK-SPIRV: ret <4 x half> %spv.fwidth{{(\.i[0-9]*)*}}
half4 test_f16_fwidth4(half4 val) {
    return fwidth(val);
}

// CHECK-LABEL: define {{.*}}test_f32_fwidth
// CHECK: %hlsl.ddx.coarse{{(\.i[0-9]*)*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} float @llvm.dx.ddx.coarse.f32(float %{{.*}})
// CHECK: %{{.*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} float @llvm.fabs.f32(float %{{.*}})
// CHECK: %hlsl.ddy.coarse{{(\.i[0-9]*)*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} float @llvm.dx.ddy.coarse.f32(float %{{.*}})
// CHECK: %{{.*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} float @llvm.fabs.f32(float %{{.*}})
// CHECK: %{{.*}} = fadd {{.*}} %{{.*}}, %{{.*}}
// CHECK: ret float %{{.*}}
// CHECK-SPIRV-LABEL: float @_Z15test_f32_fwidthf
// CHECK-SPIRV: %spv.fwidth{{(\.i[0-9]*)*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} float @llvm.spv.fwidth.f32(float %{{.*}})
// CHECK-SPIRV: ret float %spv.fwidth{{(\.i[0-9]*)*}}
float test_f32_fwidth(float val) {
    return fwidth(val);
}

// CHECK-LABEL: define {{.*}}test_f32_fwidth2
// CHECK: %hlsl.ddx.coarse{{(\.i[0-9]*)*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <2 x float> @llvm.dx.ddx.coarse.v2f32(<2 x float> %{{.*}})
// CHECK: %{{.*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <2 x float> @llvm.fabs.v2f32(<2 x float> %{{.*}})
// CHECK: %hlsl.ddy.coarse{{(\.i[0-9]*)*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <2 x float> @llvm.dx.ddy.coarse.v2f32(<2 x float> %{{.*}})
// CHECK: %{{.*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <2 x float> @llvm.fabs.v2f32(<2 x float> %{{.*}})
// CHECK: %{{.*}} = fadd {{.*}} %{{.*}}, %{{.*}}
// CHECK: ret <2 x float> %{{.*}}
// CHECK-SPIRV-LABEL: <2 x float> @_Z16test_f32_fwidth2Dv2_f
// CHECK-SPIRV: %spv.fwidth{{(\.i[0-9]*)*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <2 x float> @llvm.spv.fwidth.v2f32(<2 x float> %{{.*}})
// CHECK-SPIRV: ret <2 x float> %spv.fwidth{{(\.i[0-9]*)*}}
float2 test_f32_fwidth2(float2 val) {
    return fwidth(val);
}

// CHECK-LABEL: define {{.*}}test_f32_fwidth3
// CHECK: %hlsl.ddx.coarse{{(\.i[0-9]*)*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <3 x float> @llvm.dx.ddx.coarse.v3f32(<3 x float> %{{.*}})
// CHECK: %{{.*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <3 x float> @llvm.fabs.v3f32(<3 x float> %{{.*}})
// CHECK: %hlsl.ddy.coarse{{(\.i[0-9]*)*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <3 x float> @llvm.dx.ddy.coarse.v3f32(<3 x float> %{{.*}})
// CHECK: %{{.*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <3 x float> @llvm.fabs.v3f32(<3 x float> %{{.*}})
// CHECK: %{{.*}} = fadd {{.*}} %{{.*}}, %{{.*}}
// CHECK: ret <3 x float> %{{.*}}
// CHECK-SPIRV-LABEL: <3 x float> @_Z16test_f32_fwidth3Dv3_f
// CHECK-SPIRV: %spv.fwidth{{(\.i[0-9]*)*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <3 x float> @llvm.spv.fwidth.v3f32(<3 x float> %{{.*}})
// CHECK-SPIRV: ret <3 x float> %spv.fwidth{{(\.i[0-9]*)*}}
float3 test_f32_fwidth3(float3 val) {
    return fwidth(val);
}

// CHECK-LABEL: define {{.*}}test_f32_fwidth4
// CHECK: %hlsl.ddx.coarse{{(\.i[0-9]*)*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <4 x float> @llvm.dx.ddx.coarse.v4f32(<4 x float> %{{.*}})
// CHECK: %{{.*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <4 x float> @llvm.fabs.v4f32(<4 x float> %{{.*}})
// CHECK: %hlsl.ddy.coarse{{(\.i[0-9]*)*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <4 x float> @llvm.dx.ddy.coarse.v4f32(<4 x float> %{{.*}})
// CHECK: %{{.*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <4 x float> @llvm.fabs.v4f32(<4 x float> %{{.*}})
// CHECK: %{{.*}} = fadd {{.*}} %{{.*}}, %{{.*}}
// CHECK: ret <4 x float> %{{.*}}
// CHECK-SPIRV-LABEL: <4 x float> @_Z16test_f32_fwidth4Dv4_f
// CHECK-SPIRV: %spv.fwidth{{(\.i[0-9]*)*}} = call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <4 x float> @llvm.spv.fwidth.v4f32(<4 x float> %{{.*}})
// CHECK-SPIRV: ret <4 x float> %spv.fwidth{{(\.i[0-9]*)*}}
float4 test_f32_fwidth4(float4 val) {
    return fwidth(val);
}
