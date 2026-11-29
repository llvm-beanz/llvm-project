// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// clang-format off
// REQUIRES: feme-warp-compiler, system-dxc-dxil
// RUN: %dxil_dxc -T cs_6_0 -E main -Fo %t.dxil %s
// RUN: feme-warp-compiler-test %t.dxil --dxil-compile-only | FileCheck %s
// CHECK: native stage=5 wave=4 artifact={{[1-9][0-9]*}} group=4,1,1
// CHECK-NEXT: native stage=5 wave=4 artifact={{[1-9][0-9]*}} group=4,1,1
// CHECK-NEXT: compiled and released twice
// clang-format on

RWByteAddressBuffer output : register(u3);
cbuffer A : register(b3) { uint4 a; };
cbuffer B : register(b3, space7) { uint2 b; };

[numthreads(4, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
  output.Store((a.y + id.x) * 4,
               a.x * 13 + a.z * 19 + a.w * 23 + b.x * 29 + b.y * 31 + id.x);
}
