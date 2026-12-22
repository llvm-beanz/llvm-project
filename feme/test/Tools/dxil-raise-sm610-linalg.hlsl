// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Covers raising the SM 6.10 linear-algebra DXIL ops (322-342; see "W8
// Shader Model 6.9/6.10" in feme/docs/WARPRoadmap.md) to `feme.linalg.*`
// calls. A raised call keeps the DXIL operands after the opcode, with each
// resource as its `target("dx.RawBuffer", ...)` handle and each groupshared
// array as its addrspace(3) pointer; the matrix types and their
// `dx.targetTypes` metadata (component type, M, N, use, scope) carry over.

// clang-format off
// REQUIRES: dxc-sm610
// RUN: %dxc_sm610 -T cs_6_10 -HV 202x -enable-16bit-types -E main -Fo %t.dxil %s
// RUN: feme-translate --import-dxil %t.dxil | feme-opt --llvm -passes=feme-dxil-raise-ops,verify -S | FileCheck %s

// CHECK-NOT: @dx.op.
// CHECK-LABEL: define void @main()
// CHECK: %[[A:.*]] = call %dx.types.LinAlgMatrixC8M8N8U0S1 @feme.linalg.load_desc.mC8M8N8U0S1(target("dx.RawBuffer", i8, 0, 0) %{{.*}}, i32 0, i32 16, i32 0, i32 16)
// CHECK: %[[B:.*]] = call %dx.types.LinAlgMatrixC8M8N8U1S1 @feme.linalg.load_desc.mC8M8N8U1S1(target("dx.RawBuffer", i8, 0, 0) %{{.*}}, i32 128, i32 16, i32 1, i32 16)
// CHECK: %[[FILL:.*]] = call %dx.types.LinAlgMatrixC9M8N8U2S1 @feme.linalg.fill.mC9M8N8U2S1.f32(i1 true, float 1.000000e+00)
// CHECK: %[[C:.*]] = call %dx.types.LinAlgMatrixC9M8N8U2S1 @feme.linalg.mma.mC9M8N8U2S1.mC8M8N8U0S1.mC8M8N8U1S1.mC9M8N8U2S1(%dx.types.LinAlgMatrixC8M8N8U0S1 %[[A]], %dx.types.LinAlgMatrixC8M8N8U1S1 %[[B]], %dx.types.LinAlgMatrixC9M8N8U2S1 %[[FILL]])
// CHECK: %[[MUL:.*]] = call %dx.types.LinAlgMatrixC9M8N8U2S1 @feme.linalg.mul.mC9M8N8U2S1.mC8M8N8U0S1.mC8M8N8U1S1(%dx.types.LinAlgMatrixC8M8N8U0S1 %[[A]], %dx.types.LinAlgMatrixC8M8N8U1S1 %[[B]])
// CHECK: %[[D:.*]] = call %dx.types.LinAlgMatrixC9M8N8U2S1 @feme.linalg.accumulate.mC9M8N8U2S1.mC9M8N8U2S1.mC8M8N8U0S1(%dx.types.LinAlgMatrixC9M8N8U2S1 %[[MUL]], %dx.types.LinAlgMatrixC8M8N8U0S1 %[[A]])
// CHECK: %[[E:.*]] = call %dx.types.LinAlgMatrixC9M8N8U2S1 @feme.linalg.copy_convert.mC9M8N8U2S1.mC8M8N8U0S1(%dx.types.LinAlgMatrixC8M8N8U0S1 %[[A]], i1 true)
// CHECK: call i32 @feme.linalg.length.mC9M8N8U2S1(%dx.types.LinAlgMatrixC9M8N8U2S1 %[[E]])
// CHECK: call <2 x i32> @feme.linalg.coord.mC9M8N8U2S1(%dx.types.LinAlgMatrixC9M8N8U2S1 %[[E]], i32 %{{.*}})
// CHECK: %[[GET:.*]] = call float @feme.linalg.get.f32.mC9M8N8U2S1(%dx.types.LinAlgMatrixC9M8N8U2S1 %[[C]], i32 %{{.*}})
// CHECK: %[[SET:.*]] = call %dx.types.LinAlgMatrixC9M8N8U2S1 @feme.linalg.set.mC9M8N8U2S1.mC9M8N8U2S1.f32(%dx.types.LinAlgMatrixC9M8N8U2S1 %[[E]], i32 0, float %[[GET]])
// CHECK: call void @feme.linalg.store_desc.mC9M8N8U2S1(%dx.types.LinAlgMatrixC9M8N8U2S1 %[[SET]], target("dx.RawBuffer", i8, 1, 0) %{{.*}}, i32 0, i32 32, i32 0, i32 16)
// CHECK: call void @feme.linalg.accum_desc.mC9M8N8U2S1(%dx.types.LinAlgMatrixC9M8N8U2S1 %[[D]], target("dx.RawBuffer", i8, 1, 0) %{{.*}}, i32 256, i32 32, i32 1, i32 16)
// CHECK: %[[G:.*]] = call %dx.types.LinAlgMatrixC9M8N8U2S2 @feme.linalg.load_mem.mC9M8N8U2S2.f32(ptr addrspace(3) @[[GS:.*]], i32 0, i32 8, i32 0)
// CHECK: call void @feme.linalg.store_mem.mC9M8N8U2S2.f32(%dx.types.LinAlgMatrixC9M8N8U2S2 %[[G]], ptr addrspace(3) @[[GS]], i32 64, i32 8, i32 1)
// CHECK: call void @feme.linalg.accum_mem.mC9M8N8U2S2.f32(%dx.types.LinAlgMatrixC9M8N8U2S2 %[[G]], ptr addrspace(3) @[[GS]], i32 128, i32 8, i32 0)
// CHECK: call i32 @feme.linalg.accumulator_layout()
// The thread-scope packed-int8 matrix-vector products keep the input
// interpretation (19, I8) after the packed <2 x i32> vector.
// CHECK: %[[T:.*]] = call %dx.types.LinAlgMatrixC19M4N8U0S0 @feme.linalg.load_desc.mC19M4N8U0S0(target("dx.RawBuffer", i8, 0, 0) %{{.*}}, i32 256, i32 0, i32 2, i32 128)
// CHECK: call <4 x i32> @feme.linalg.matvec.v4i32.mC19M4N8U0S0.v2i32(%dx.types.LinAlgMatrixC19M4N8U0S0 %[[T]], i1 true, <2 x i32> %{{.*}}, i32 19)
// CHECK: call <4 x i32> @feme.linalg.matvec_add.v4i32.mC19M4N8U0S0.v2i32.v4i32(%dx.types.LinAlgMatrixC19M4N8U0S0 %[[T]], i1 true, <2 x i32> %{{.*}}, i32 19, <4 x i32> %{{.*}})
// CHECK: %[[O:.*]] = call %dx.types.LinAlgMatrixC9M4N4U2S0 @feme.linalg.outer.mC9M4N4U2S0.v4f32.v4f32(i1 true, <4 x float> %[[F:.*]], <4 x float> %[[F]])
// CHECK: call void @feme.linalg.accum_desc.mC9M4N4U2S0(%dx.types.LinAlgMatrixC9M4N4U2S0 %[[O]], target("dx.RawBuffer", i8, 1, 0) %{{.*}}, i32 1024, i32 0, i32 4, i32 128)
// CHECK: call void @feme.linalg.vec_accum.v4f32(target("dx.RawBuffer", i8, 1, 0) %{{.*}}, i32 2048, i32 64, <4 x float> %[[F]])
// Four f32s convert to four F8_E4M3FN (21) bytes packed in one dword.
// CHECK: call <1 x i32> @feme.linalg.convert.v1i32.v4f32(<4 x float> %[[F]], i32 9, i32 21)
// CHECK: ret void
// clang-format on
#include <dx/linalg.h>
using namespace dx::linalg;

ByteAddressBuffer In : register(t0);
RWByteAddressBuffer Out : register(u0);
groupshared float GS[256];

using AT = Matrix<ComponentType::F16, 8, 8, MatrixUse::A, MatrixScope::Wave>;
using BT = Matrix<ComponentType::F16, 8, 8, MatrixUse::B, MatrixScope::Wave>;
using CT = Matrix<ComponentType::F32, 8, 8, MatrixUse::Accumulator,
                  MatrixScope::Wave>;
using GT = Matrix<ComponentType::F32, 8, 8, MatrixUse::Accumulator,
                  MatrixScope::ThreadGroup>;
using TT = Matrix<ComponentType::I8, 4, 8, MatrixUse::A, MatrixScope::Thread>;
using OT = Matrix<ComponentType::F32, 4, 4, MatrixUse::Accumulator,
                  MatrixScope::Thread>;

[numthreads(64, 1, 1)]
void main(uint GI : SV_GroupIndex) {
  AT A = AT::Load(In, 0, 16, MatrixLayout::RowMajor);
  BT B = BT::Load(In, 128, 16, MatrixLayout::ColMajor);
  CT C = CT::Splat(1.0f);
  C.MultiplyAccumulate(A, B);
  CT D = Multiply<ComponentType::F32>(A, B);
  D.Accumulate(A);
  CT E = A.Cast<ComponentType::F32, MatrixUse::Accumulator, true>();
  uint2 Co = E.GetCoordinate(GI % E.Length());
  E.Set(0, C.Get(Co.x));
  E.Store(Out, 0, 32, MatrixLayout::RowMajor);
  D.InterlockedAccumulate(Out, 256, 32, MatrixLayout::ColMajor);
  GT G = GT::Load(GS, 0, 8, MatrixLayout::RowMajor);
  G.Store(GS, 64, 8, MatrixLayout::ColMajor);
  G.InterlockedAccumulate(GS, 128, 8, MatrixLayout::RowMajor);
  Out.Store(512, (uint)AccumulatorLayout());

  TT T = TT::Load<MatrixLayout::MulOptimal>(In, 256, 0);
  vector<uint, 2> Packed = In.Load<vector<uint, 2> >(512);
  vector<int, 4> V =
      Multiply<int>(T, MakeInterpretedVector<ComponentType::I8>(Packed));
  vector<int, 4> Bias = In.Load<vector<int, 4> >(528);
  vector<int, 4> W =
      MultiplyAdd<int>(T, MakeInterpretedVector<ComponentType::I8>(Packed), Bias);
  Out.Store<vector<int, 4> >(544, V + W);
  vector<float, 4> F = In.Load<vector<float, 4> >(560);
  OT O = OuterProduct<ComponentType::F32>(F, F);
  O.InterlockedAccumulate(Out, 1024);
  InterlockedAccumulate(Out, 2048, F);
  InterpretedVector<uint, 1, ComponentType::F8_E4M3FN> Q =
      Convert<ComponentType::F8_E4M3FN, ComponentType::F32>(F);
  Out.Store(576, Q.Data.x);
}