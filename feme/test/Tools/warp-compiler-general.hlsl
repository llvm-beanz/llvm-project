// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// clang-format off
// REQUIRES: feme-warp-compiler, system-dxc-dxil
// RUN: %dxil_dxc -T cs_6_0 -E main -Od -Fo %t.dxil %s
// RUN: feme-warp-compiler-isolation-test %t.dxil --dxil --general --owned | FileCheck %s
// CHECK: Transported general execution helpers=1 duplicate-requirements=1 stride12=1 typed-sint=1 rebinding=1 denied=1 cancelled=1 unwind=1 recovery=1: PASS
// CHECK: Production runtime transported bindings=5 workspace-owner=1 metadata-retained=1: PASS
// CHECK: Owned runtime adoption case=0 result=0x00000000 source-owner=0 retired=1
// CHECK: Owned runtime job case=0 ledger-before=0 after=0: PASS
// CHECK: Owned compiler transport experiment PASS
// clang-format on

struct Payload {
  uint x, y, z;
};
StructuredBuffer<Payload> structuredInput : register(t11, space17);
Buffer<int> signedInput : register(t2, space9);
cbuffer Constants : register(b5, space13) { uint bias; };
RWByteAddressBuffer output : register(u3, space4);

[noinline] uint first(uint index) {
  Payload value = structuredInput[index];
  return value.x + 3 * value.y + 5 * value.z;
}

    [noinline] uint second(uint index) {
  Payload value = structuredInput[(index + 3) & 7];
  return 7 * value.x + 11 * value.y + 13 * value.z;
}

[numthreads(2, 2, 1)] void main(uint3 id : SV_DispatchThreadID) {
  uint index = id.x + 4 * id.y;
  output.Store(4 * index, first(index) + second(index) +
                              asuint(signedInput[index]) + bias);
}
