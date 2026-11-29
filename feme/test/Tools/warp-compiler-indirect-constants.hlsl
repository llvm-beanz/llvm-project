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
// CHECK: native stage=5 wave=4 artifact={{[1-9][0-9]*}} group=4,1,1
// CHECK-NEXT: native stage=5 wave=4 artifact={{[1-9][0-9]*}} group=4,1,1
// CHECK-NEXT: compiled and released twice
// clang-format on

RWByteAddressBuffer output : register(u3);
#ifdef INDIRECT_ROOT_SRV
ByteAddressBuffer A : register(t3);
#elif defined(INDIRECT_ROOT_UAV)
RWByteAddressBuffer A : register(u7);
#else
cbuffer A : register(b3) { uint4 a; };
#endif
cbuffer B : register(b3, space7) { uint2 b; };

[numthreads(4, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
#if defined(INDIRECT_ROOT_SRV) || defined(INDIRECT_ROOT_UAV)
  uint4 a = A.Load4(0);
#endif
  output.Store((a.y + id.x) * 4,
               a.x * 13 + a.z * 19 + a.w * 23 + b.x * 29 + b.y * 31 + id.x);
}
