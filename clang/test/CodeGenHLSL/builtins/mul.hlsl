// RUN: %clang_cc1 -finclude-default-header -O1 -triple dxil-pc-shadermodel6.3-library -fnative-half-type -emit-llvm -fmatrix-memory-layout=column-major -o - %s | FileCheck %s --check-prefixes=CHECK,COLMAJOR,DXIL
// RUN: %clang_cc1 -finclude-default-header -O1 -triple spirv-unknown-vulkan1.3-library -fnative-half-type -emit-llvm -fmatrix-memory-layout=column-major -o - %s | FileCheck %s --check-prefixes=CHECK,COLMAJOR,SPIRV
// RUN: %clang_cc1 -finclude-default-header -O1 -triple dxil-pc-shadermodel6.3-library -fnative-half-type -emit-llvm -fmatrix-memory-layout=row-major -o - %s | FileCheck %s --check-prefixes=CHECK,ROWMAJOR,DXIL
// RUN: %clang_cc1 -finclude-default-header -O1 -triple spirv-unknown-vulkan1.3-library -fnative-half-type -emit-llvm -fmatrix-memory-layout=row-major -o - %s | FileCheck %s --check-prefixes=CHECK,ROWMAJOR,SPIRV

// -- Case 1: scalar * scalar -> scalar --

// CHECK-LABEL: test_scalar_mulf
// CHECK: %mul.i{{(\.i[0-9]*)*}} = fmul {{.*}} float %b{{(\.i[0-9]*)*}}, %a{{(\.i[0-9]*)*}}
// CHECK: ret float %mul.i{{(\.i[0-9]*)*}}
export float test_scalar_mulf(float a, float b) { return mul(a, b); }

// CHECK-LABEL: test_scalar_muli
// CHECK: %mul.i{{(\.i[0-9]*)*}} = mul {{.*}} i32 %b{{(\.i[0-9]*)*}}, %a{{(\.i[0-9]*)*}}
// CHECK: ret i32 %mul.i{{(\.i[0-9]*)*}}
export int test_scalar_muli(int a, int b) { return mul(a, b); }

// -- Case 2: scalar * vector -> vector --

// CHECK-LABEL: test_scalar_vec_mul
// CHECK: %splat.splatinsert.i{{(\.i[0-9]*)*}} = insertelement <3 x float> poison, float %a{{(\.i[0-9]*)*}}, i64 0
// CHECK: %splat.splat.i{{(\.i[0-9]*)*}} = shufflevector <3 x float> %splat.splatinsert.i{{(\.i[0-9]*)*}}, <3 x float> poison, <3 x i32> zeroinitializer
// CHECK: %mul.i{{(\.i[0-9]*)*}} = fmul {{.*}} <3 x float> %splat.splat.i{{(\.i[0-9]*)*}}, %b{{(\.i[0-9]*)*}}
// CHECK: ret <3 x float> %mul.i{{(\.i[0-9]*)*}}
export float3 test_scalar_vec_mul(float a, float3 b) { return mul(a, b); }

// -- Case 3: scalar * matrix -> matrix --

// CHECK-LABEL: test_scalar_mat_mul
// CHECK: %scalar.splat.splatinsert.i{{(\.i[0-9]*)*}} = insertelement <6 x float> poison, float %a{{(\.i[0-9]*)*}}, i64 0
// CHECK: %scalar.splat.splat.i{{(\.i[0-9]*)*}} = shufflevector <6 x float> %scalar.splat.splatinsert.i{{(\.i[0-9]*)*}}, <6 x float> poison, <6 x i32> zeroinitializer
// CHECK: [[MUL:%.*]] = fmul {{.*}} <6 x float> {{.*}}%scalar.splat.splat.i{{(\.i[0-9]*)*}}{{.*}}
// CHECK: ret <6 x float> [[MUL]]
export float2x3 test_scalar_mat_mul(float a, float2x3 b) { return mul(a, b); }

// -- Case 4: vector * scalar -> vector --

// CHECK-LABEL: test_vec_scalar_mul
// CHECK: %splat.splatinsert.i{{(\.i[0-9]*)*}} = insertelement <3 x float> poison, float %b{{(\.i[0-9]*)*}}, i64 0
// CHECK: %splat.splat.i{{(\.i[0-9]*)*}} = shufflevector <3 x float> %splat.splatinsert.i{{(\.i[0-9]*)*}}, <3 x float> poison, <3 x i32> zeroinitializer
// CHECK: %mul.i{{(\.i[0-9]*)*}} = fmul {{.*}} <3 x float> %splat.splat.i{{(\.i[0-9]*)*}}, %a{{(\.i[0-9]*)*}}
// CHECK: ret <3 x float> %mul.i{{(\.i[0-9]*)*}}
export float3 test_vec_scalar_mul(float3 a, float b) { return mul(a, b); }

// -- Case 5: vector * vector -> scalar (dot product) --

// CHECK-LABEL: test_vec_vec_mul
// DXIL: %hlsl.dot.i{{(\.i[0-9]*)*}} = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} float @llvm.dx.fdot.v3f32(<3 x float> {{.*}} %a{{(\.i[0-9]*)*}}, <3 x float> {{.*}} %b{{(\.i[0-9]*)*}})
// SPIRV: %hlsl.dot.i{{(\.i[0-9]*)*}} = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} float @llvm.spv.fdot.v3f32(<3 x float> {{.*}} %a{{(\.i[0-9]*)*}}, <3 x float> {{.*}} %b{{(\.i[0-9]*)*}})
// CHECK: ret float %hlsl.dot.i{{(\.i[0-9]*)*}}
export float test_vec_vec_mul(float3 a, float3 b) { return mul(a, b); }

// CHECK-LABEL: test_vec_vec_muli
// DXIL: %hlsl.dot.i{{(\.i[0-9]*)*}} = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} i32 @llvm.dx.sdot.v3i32(<3 x i32> %a{{(\.i[0-9]*)*}}, <3 x i32> %b{{(\.i[0-9]*)*}})
// SPIRV: %hlsl.dot.i{{(\.i[0-9]*)*}} = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} i32 @llvm.spv.sdot.v3i32(<3 x i32> %a{{(\.i[0-9]*)*}}, <3 x i32> %b{{(\.i[0-9]*)*}})
// CHECK: ret i32 %hlsl.dot.i{{(\.i[0-9]*)*}}
export int test_vec_vec_muli(int3 a, int3 b) { return mul(a, b); }

// CHECK-LABEL: test_vec_vec_mulu
// DXIL: %hlsl.dot.i{{(\.i[0-9]*)*}} = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} i32 @llvm.dx.udot.v3i32(<3 x i32> %a{{(\.i[0-9]*)*}}, <3 x i32> %b{{(\.i[0-9]*)*}})
// SPIRV: %hlsl.dot.i{{(\.i[0-9]*)*}} = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} i32 @llvm.spv.udot.v3i32(<3 x i32> %a{{(\.i[0-9]*)*}}, <3 x i32> %b{{(\.i[0-9]*)*}})
// CHECK: ret i32 %hlsl.dot.i{{(\.i[0-9]*)*}}
export uint test_vec_vec_mulu(uint3 a, uint3 b) { return mul(a, b); }

// Double vector dot product: uses fmul + fmuladd.
// The initial fmul may be vectorized by VectorCombine depending on build configuration.
// CHECK-LABEL: test_vec_vec_muld
// CHECK-NOT: @llvm.dx.fdot
// CHECK-NOT: @llvm.spv.fdot
// CHECK: fmul {{.*}} double
// CHECK: %hlsl.fmad.i{{(\.i[0-9]*)*}} = {{.*}}call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} double @llvm.fmuladd.f64(double {{.*}}%{{.*}}, double {{.*}}%{{.*}}, double {{.*}}%{{.*}})
// CHECK: %hlsl.fmad.i.1{{(\.i[0-9]*)*}} = {{.*}}call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} double @llvm.fmuladd.f64(double {{.*}}%{{.*}}, double {{.*}}%{{.*}}, double {{.*}}%hlsl.fmad.i{{(\.i[0-9]*)*}})
// CHECK: ret double %hlsl.fmad.i.1{{(\.i[0-9]*)*}}
export double test_vec_vec_muld(double3 a, double3 b) { return mul(a, b); }

// -- Case 6: vector * matrix -> vector --

// CHECK-LABEL: test_vec_mat_mul
// ROWMAJOR: %[[STORED:.*]] = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <6 x float> @llvm.matrix.transpose.v6f32(<6 x float> %m{{(\.i[0-9]*)*}}, i32 2, i32 3)
// ROWMAJOR: %[[TRANSPOSE:.*]] = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <6 x float> @llvm.matrix.transpose.v6f32(<6 x float> %[[STORED]], i32 3, i32 2)
// ROWMAJOR: %hlsl.mul{{(\.i[0-9]*)*}} = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <3 x float> @llvm.matrix.multiply.v3f32.v2f32.v6f32(<2 x float> %v{{(\.i[0-9]*)*}}, <6 x float> %[[TRANSPOSE]], i32 1, i32 2, i32 3)
// COLMAJOR: %hlsl.mul{{(\.i[0-9]*)*}} = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <3 x float> @llvm.matrix.multiply.v3f32.v2f32.v6f32(<2 x float> %v{{(\.i[0-9]*)*}}, <6 x float> %m{{(\.i[0-9]*)*}}, i32 1, i32 2, i32 3)
// CHECK: ret <3 x float> %hlsl.mul{{(\.i[0-9]*)*}}
export float3 test_vec_mat_mul(float2 v, float2x3 m) { return mul(v, m); }

// -- Case 7: matrix * scalar -> matrix --

// CHECK-LABEL: test_mat_scalar_mul
// CHECK: %scalar.splat.splatinsert.i{{(\.i[0-9]*)*}} = insertelement <6 x float> poison, float %b{{(\.i[0-9]*)*}}, i64 0
// CHECK: %scalar.splat.splat.i{{(\.i[0-9]*)*}} = shufflevector <6 x float> %scalar.splat.splatinsert.i{{(\.i[0-9]*)*}}, <6 x float> poison, <6 x i32> zeroinitializer
// CHECK: [[MUL:%.*]] = fmul {{.*}} <6 x float> {{.*}}%scalar.splat.splat.i{{(\.i[0-9]*)*}}{{.*}}
// CHECK: ret <6 x float> [[MUL]]
export float2x3 test_mat_scalar_mul(float2x3 a, float b) { return mul(a, b); }

// -- Case 8: matrix * vector -> vector --

// CHECK-LABEL: test_mat_vec_mul
// ROWMAJOR: %[[STORED:.*]] = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <6 x float> @llvm.matrix.transpose.v6f32(<6 x float> %m{{(\.i[0-9]*)*}}, i32 2, i32 3)
// ROWMAJOR: %[[TRANSPOSE:.*]] = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <6 x float> @llvm.matrix.transpose.v6f32(<6 x float> %[[STORED]], i32 3, i32 2)
// ROWMAJOR: %hlsl.mul{{(\.i[0-9]*)*}} = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <2 x float> @llvm.matrix.multiply.v2f32.v6f32.v3f32(<6 x float> %[[TRANSPOSE]], <3 x float> %v{{(\.i[0-9]*)*}}, i32 2, i32 3, i32 1)
// COLMAJOR: %hlsl.mul{{(\.i[0-9]*)*}} = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <2 x float> @llvm.matrix.multiply.v2f32.v6f32.v3f32(<6 x float> %m{{(\.i[0-9]*)*}}, <3 x float> %v{{(\.i[0-9]*)*}}, i32 2, i32 3, i32 1)
// CHECK: ret <2 x float> %hlsl.mul{{(\.i[0-9]*)*}}
export float2 test_mat_vec_mul(float2x3 m, float3 v) { return mul(m, v); }

// -- Case 9: matrix * matrix -> matrix --

// CHECK-LABEL: test_mat_mat_mul
// ROWMAJOR: %[[STORED_A:.*]] = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <6 x float> @llvm.matrix.transpose.v6f32(<6 x float> %a{{(\.i[0-9]*)*}}, i32 2, i32 3)
// ROWMAJOR: %[[STORED_B:.*]] = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <12 x float> @llvm.matrix.transpose.v12f32(<12 x float> %b{{(\.i[0-9]*)*}}, i32 3, i32 4)
// ROWMAJOR: %[[TRANSPOSE_A:.*]] = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <6 x float> @llvm.matrix.transpose.v6f32(<6 x float> %[[STORED_A]], i32 3, i32 2)
// ROWMAJOR: %[[TRANSPOSE_B:.*]] = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <12 x float> @llvm.matrix.transpose.v12f32(<12 x float> %[[STORED_B]], i32 4, i32 3)
// ROWMAJOR: %hlsl.mul{{(\.i[0-9]*)*}} = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <8 x float> @llvm.matrix.multiply.v8f32.v6f32.v12f32(<6 x float> %[[TRANSPOSE_A]], <12 x float> %[[TRANSPOSE_B]], i32 2, i32 3, i32 4)
// COLMAJOR: %hlsl.mul{{(\.i[0-9]*)*}} = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <8 x float> @llvm.matrix.multiply.v8f32.v6f32.v12f32(<6 x float> %a{{(\.i[0-9]*)*}}, <12 x float> %b{{(\.i[0-9]*)*}}, i32 2, i32 3, i32 4)
// CHECK: ret <8 x float> %hlsl.mul{{(\.i[0-9]*)*}}
export float2x4 test_mat_mat_mul(float2x3 a, float3x4 b) { return mul(a, b); }

// -- Integer matrix multiply --

// CHECK-LABEL: test_mat_mat_muli
// ROWMAJOR: %[[STORED_A:.*]] = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}<6 x i32> @llvm.matrix.transpose.v6i32(<6 x i32> %a{{(\.i[0-9]*)*}}, i32 2, i32 3)
// ROWMAJOR: %[[STORED_B:.*]] = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}<12 x i32> @llvm.matrix.transpose.v12i32(<12 x i32> %b{{(\.i[0-9]*)*}}, i32 3, i32 4)
// ROWMAJOR: %[[TRANSPOSE_A:.*]] = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}<6 x i32> @llvm.matrix.transpose.v6i32(<6 x i32> %[[STORED_A]], i32 3, i32 2)
// ROWMAJOR: %[[TRANSPOSE_B:.*]] = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}<12 x i32> @llvm.matrix.transpose.v12i32(<12 x i32> %[[STORED_B]], i32 4, i32 3)
// ROWMAJOR: %hlsl.mul{{(\.i[0-9]*)*}} = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}<8 x i32> @llvm.matrix.multiply.v8i32.v6i32.v12i32(<6 x i32> %[[TRANSPOSE_A]], <12 x i32> %[[TRANSPOSE_B]], i32 2, i32 3, i32 4)
// COLMAJOR: %hlsl.mul{{(\.i[0-9]*)*}} = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}<8 x i32> @llvm.matrix.multiply.v8i32.v6i32.v12i32(<6 x i32> %a{{(\.i[0-9]*)*}}, <12 x i32> %b{{(\.i[0-9]*)*}}, i32 2, i32 3, i32 4)
// CHECK: ret <8 x i32> %hlsl.mul{{(\.i[0-9]*)*}}
export int2x4 test_mat_mat_muli(int2x3 a, int3x4 b) { return mul(a, b); }

// -- Half-type overloads (native half) --

// CHECK-LABEL: test_scalar_mulh
// CHECK: %mul.i{{(\.i[0-9]*)*}} = fmul {{.*}} half %b{{(\.i[0-9]*)*}}, %a{{(\.i[0-9]*)*}}
// CHECK: ret half %mul.i{{(\.i[0-9]*)*}}
export half test_scalar_mulh(half a, half b) { return mul(a, b); }

// CHECK-LABEL: test_scalar_vec_mulh
// CHECK: %splat.splatinsert.i{{(\.i[0-9]*)*}} = insertelement <3 x half> poison, half %a{{(\.i[0-9]*)*}}, i64 0
// CHECK: %splat.splat.i{{(\.i[0-9]*)*}} = shufflevector <3 x half> %splat.splatinsert.i{{(\.i[0-9]*)*}}, <3 x half> poison, <3 x i32> zeroinitializer
// CHECK: %mul.i{{(\.i[0-9]*)*}} = fmul {{.*}} <3 x half> %splat.splat.i{{(\.i[0-9]*)*}}, %b{{(\.i[0-9]*)*}}
// CHECK: ret <3 x half> %mul.i{{(\.i[0-9]*)*}}
export half3 test_scalar_vec_mulh(half a, half3 b) { return mul(a, b); }

// CHECK-LABEL: test_scalar_mat_mulh
// CHECK: %scalar.splat.splatinsert.i{{(\.i[0-9]*)*}} = insertelement <6 x half> poison, half %a{{(\.i[0-9]*)*}}, i64 0
// CHECK: %scalar.splat.splat.i{{(\.i[0-9]*)*}} = shufflevector <6 x half> %scalar.splat.splatinsert.i{{(\.i[0-9]*)*}}, <6 x half> poison, <6 x i32> zeroinitializer
// CHECK: [[MUL:%.*]] = fmul {{.*}} <6 x half> {{.*}}%scalar.splat.splat.i{{(\.i[0-9]*)*}}{{.*}}
// CHECK: ret <6 x half> [[MUL]]
export half2x3 test_scalar_mat_mulh(half a, half2x3 b) { return mul(a, b); }

// CHECK-LABEL: test_vec_scalar_mulh
// CHECK: %splat.splatinsert.i{{(\.i[0-9]*)*}} = insertelement <3 x half> poison, half %b{{(\.i[0-9]*)*}}, i64 0
// CHECK: %splat.splat.i{{(\.i[0-9]*)*}} = shufflevector <3 x half> %splat.splatinsert.i{{(\.i[0-9]*)*}}, <3 x half> poison, <3 x i32> zeroinitializer
// CHECK: %mul.i{{(\.i[0-9]*)*}} = fmul {{.*}} <3 x half> %splat.splat.i{{(\.i[0-9]*)*}}, %a{{(\.i[0-9]*)*}}
// CHECK: ret <3 x half> %mul.i{{(\.i[0-9]*)*}}
export half3 test_vec_scalar_mulh(half3 a, half b) { return mul(a, b); }

// CHECK-LABEL: test_vec_vec_mulh
// DXIL: %hlsl.dot.i{{(\.i[0-9]*)*}} = {{.*}}call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} half @llvm.dx.fdot.v3f16(<3 x half> {{.*}} %a{{(\.i[0-9]*)*}}, <3 x half> {{.*}} %b{{(\.i[0-9]*)*}})
// SPIRV: %hlsl.dot.i{{(\.i[0-9]*)*}} = {{.*}}call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} half @llvm.spv.fdot.v3f16(<3 x half> {{.*}} %a{{(\.i[0-9]*)*}}, <3 x half> {{.*}} %b{{(\.i[0-9]*)*}})
// CHECK: ret half %hlsl.dot.i{{(\.i[0-9]*)*}}
export half test_vec_vec_mulh(half3 a, half3 b) { return mul(a, b); }

// CHECK-LABEL: test_mat_scalar_mulh
// CHECK: %scalar.splat.splatinsert.i{{(\.i[0-9]*)*}} = insertelement <6 x half> poison, half %b{{(\.i[0-9]*)*}}, i64 0
// CHECK: %scalar.splat.splat.i{{(\.i[0-9]*)*}} = shufflevector <6 x half> %scalar.splat.splatinsert.i{{(\.i[0-9]*)*}}, <6 x half> poison, <6 x i32> zeroinitializer
// CHECK: [[MUL:%.*]] = fmul {{.*}} <6 x half> {{.*}}%scalar.splat.splat.i{{(\.i[0-9]*)*}}{{.*}}
// CHECK: ret <6 x half> [[MUL]]
export half2x3 test_mat_scalar_mulh(half2x3 a, half b) { return mul(a, b); }

// CHECK-LABEL: test_vec_mat_mulh
// ROWMAJOR: %[[STORED:.*]] = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <6 x half> @llvm.matrix.transpose.v6f16(<6 x half> %m{{(\.i[0-9]*)*}}, i32 2, i32 3)
// ROWMAJOR: %[[TRANSPOSE:.*]] = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <6 x half> @llvm.matrix.transpose.v6f16(<6 x half> %[[STORED]], i32 3, i32 2)
// ROWMAJOR: %hlsl.mul{{(\.i[0-9]*)*}} = {{.*}}call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <3 x half> @llvm.matrix.multiply.v3f16.v2f16.v6f16(<2 x half> %v{{(\.i[0-9]*)*}}, <6 x half> %[[TRANSPOSE]], i32 1, i32 2, i32 3)
// COLMAJOR: %hlsl.mul{{(\.i[0-9]*)*}} = {{.*}}call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <3 x half> @llvm.matrix.multiply.v3f16.v2f16.v6f16(<2 x half> %v{{(\.i[0-9]*)*}}, <6 x half> %m{{(\.i[0-9]*)*}}, i32 1, i32 2, i32 3)
// CHECK: ret <3 x half> %hlsl.mul{{(\.i[0-9]*)*}}
export half3 test_vec_mat_mulh(half2 v, half2x3 m) { return mul(v, m); }

// CHECK-LABEL: test_mat_vec_mulh
// ROWMAJOR: %[[STORED:.*]] = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <6 x half> @llvm.matrix.transpose.v6f16(<6 x half> %m{{(\.i[0-9]*)*}}, i32 2, i32 3)
// ROWMAJOR: %[[TRANSPOSE:.*]] = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <6 x half> @llvm.matrix.transpose.v6f16(<6 x half> %[[STORED]], i32 3, i32 2)
// ROWMAJOR: %hlsl.mul{{(\.i[0-9]*)*}} = {{.*}}call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <2 x half> @llvm.matrix.multiply.v2f16.v6f16.v3f16(<6 x half> %[[TRANSPOSE]], <3 x half> %v{{(\.i[0-9]*)*}}, i32 2, i32 3, i32 1)
// COLMAJOR: %hlsl.mul{{(\.i[0-9]*)*}} = {{.*}}call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <2 x half> @llvm.matrix.multiply.v2f16.v6f16.v3f16(<6 x half> %m{{(\.i[0-9]*)*}}, <3 x half> %v{{(\.i[0-9]*)*}}, i32 2, i32 3, i32 1)
// CHECK: ret <2 x half> %hlsl.mul{{(\.i[0-9]*)*}}
export half2 test_mat_vec_mulh(half2x3 m, half3 v) { return mul(m, v); }

// CHECK-LABEL: test_mat_mat_mulh
// ROWMAJOR: %[[STORED_A:.*]] = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <6 x half> @llvm.matrix.transpose.v6f16(<6 x half> %a{{(\.i[0-9]*)*}}, i32 2, i32 3)
// ROWMAJOR: %[[STORED_B:.*]] = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <12 x half> @llvm.matrix.transpose.v12f16(<12 x half> %b{{(\.i[0-9]*)*}}, i32 3, i32 4)
// ROWMAJOR: %[[TRANSPOSE_A:.*]] = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <6 x half> @llvm.matrix.transpose.v6f16(<6 x half> %[[STORED_A]], i32 3, i32 2)
// ROWMAJOR: %[[TRANSPOSE_B:.*]] = {{.*}} call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <12 x half> @llvm.matrix.transpose.v12f16(<12 x half> %[[STORED_B]], i32 4, i32 3)
// ROWMAJOR: %hlsl.mul{{(\.i[0-9]*)*}} = {{.*}}call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <8 x half> @llvm.matrix.multiply.v8f16.v6f16.v12f16(<6 x half> %[[TRANSPOSE_A]], <12 x half> %[[TRANSPOSE_B]], i32 2, i32 3, i32 4)
// COLMAJOR: %hlsl.mul{{(\.i[0-9]*)*}} = {{.*}}call {{(noundef )?(nofpclass\(nan inf\) )?}}{{.*}} <8 x half> @llvm.matrix.multiply.v8f16.v6f16.v12f16(<6 x half> %a{{(\.i[0-9]*)*}}, <12 x half> %b{{(\.i[0-9]*)*}}, i32 2, i32 3, i32 4)
// CHECK: ret <8 x half> %hlsl.mul{{(\.i[0-9]*)*}}
export half2x4 test_mat_mat_mulh(half2x3 a, half3x4 b) { return mul(a, b); }
