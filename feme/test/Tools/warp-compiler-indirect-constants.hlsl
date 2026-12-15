// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// clang-format off
// REQUIRES: feme-warp-compiler, system-dxc-dxil
// RUN: %dxil_dxc -T cs_6_0 -E main -Fo %t.dxil %s
// RUN: feme-warp-compiler-test %t.dxil --dxil-compile-only | FileCheck %s
// RUN: %dxil_dxc -T cs_6_0 -E main -DINDIRECT_ROOT_SRV=1 -Fo %t.srv.dxil %s
// RUN: feme-warp-compiler-test %t.srv.dxil --dxil-compile-only | FileCheck %s
// RUN: %dxil_dxc -T cs_6_0 -E main -DINDIRECT_ROOT_UAV=1 -Fo %t.uav.dxil %s
// RUN: feme-warp-compiler-test %t.uav.dxil --dxil-compile-only | FileCheck %s
// RUN: %dxil_dxc -T cs_6_0 -E main -DINDIRECT_ROOT_SRV=1 -DSTRUCTURED_STRIDE=20 -Fo %t.s20.dxil %s
// RUN: feme-warp-compiler-test %t.s20.dxil --dxil-root-stride srv 20 | FileCheck %s --check-prefix=STRIDE
// RUN: %dxil_dxc -T cs_6_0 -E main -DINDIRECT_ROOT_UAV=1 -DSTRUCTURED_STRIDE=32 -Fo %t.u32.dxil %s
// RUN: feme-warp-compiler-test %t.u32.dxil --dxil-root-stride uav 32 | FileCheck %s --check-prefix=STRIDE
// RUN: %dxil_dxc -T cs_6_0 -E main -DINDIRECT_ROOT_SRV=1 -DSTRUCTURED_STRIDE=2048 -Fo %t.s2048.dxil %s
// RUN: feme-warp-compiler-test %t.s2048.dxil --dxil-root-stride srv 2048 | FileCheck %s --check-prefix=STRIDE
// RUN: %dxil_dxc -T cs_6_0 -E main -DINDIRECT_ROOT_SRV=1 -DSTRUCTURED_STRIDE=12 -Fo %t.s12.dxil %s
// RUN: feme-warp-compiler-test %t.s12.dxil --dxil-root-stride srv 12 | FileCheck %s --check-prefix=STRIDE
// RUN: %dxil_dxc -T cs_6_0 -E main -DINDIRECT_ROOT_UAV=1 -DSTRUCTURED_STRIDE=12 -Fo %t.u12.dxil %s
// RUN: feme-warp-compiler-test %t.u12.dxil --dxil-root-stride uav 12 | FileCheck %s --check-prefix=STRIDE
// CHECK: native stage=5 wave=4 artifact={{[1-9][0-9]*}} group=4,1,1
// CHECK-NEXT: native stage=5 wave=4 artifact={{[1-9][0-9]*}} group=4,1,1
// CHECK-NEXT: compiled and released twice
// STRIDE: retained root buffer stride and GPUVA validation PASS
// clang-format on

RWByteAddressBuffer output : register(u3);
#ifdef STRUCTURED_STRIDE
struct Record {
  uint words[STRUCTURED_STRIDE / 4];
};
#ifdef INDIRECT_ROOT_SRV
StructuredBuffer<Record> A : register(t3);
#else
RWStructuredBuffer<Record> A : register(u7);
#endif
#else
#ifdef INDIRECT_ROOT_SRV
ByteAddressBuffer A : register(t3);
#elif defined(INDIRECT_ROOT_UAV)
RWByteAddressBuffer A : register(u7);
#else
cbuffer A : register(b3) { uint4 a; };
#endif
#endif
cbuffer B : register(b3, space7) { uint2 b; };

[numthreads(4, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
#ifdef STRUCTURED_STRIDE
#define WORD(I) A[0].words[(I) % (STRUCTURED_STRIDE / 4)]
  uint4 a = uint4(WORD(0), WORD(1), WORD(2), WORD(3));
#elif defined(INDIRECT_ROOT_SRV) || defined(INDIRECT_ROOT_UAV)
  uint4 a = A.Load4(0);
#endif
  output.Store((a.y + id.x) * 4,
               a.x * 13 + a.z * 19 + a.w * 23 + b.x * 29 + b.y * 31 + id.x);
}
