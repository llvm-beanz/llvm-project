// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// REQUIRES: feme-warp-compiler, system-dxc-dxil
// RUN: %dxil_dxc -T cs_6_0 -E main -Fo %t.dxil %s
// RUN: feme-warp-compiler-test %t.dxil --dxil-root-compatibility | FileCheck %s
// RUN: env FEME_WARP_MEMORY_BUDGET_BYTES=1073741824 feme-warp-compiler-isolation-test %t.dxil --dxil --mixed | FileCheck %S/warp-compiler-mixed.dxasm --check-prefix=MIXED
// RUN: env FEME_WARP_MEMORY_BUDGET_BYTES=1073741824 feme-warp-compiler-isolation-test %t.dxil --dxil --mixed --owned | FileCheck %S/warp-compiler-isolation.dxasm --check-prefixes=OWNED,OWNED-MIXED

Texture2D<float4> input[2] : register(t3, space7);
RWTexture2D<float4> storage : register(u2, space9);
SamplerState sampling : register(s5, space8);
RWByteAddressBuffer output : register(u0);
cbuffer Bias : register(b4, space6) { uint4 value; }

[numthreads(1, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  storage[id.xy] = input[NonUniformResourceIndex(id.x & 1)].SampleLevel(
      sampling, float2(0.5, 0.5), 0);
  output.Store(id.x * 4, value.x);
}

// CHECK: retained compute root compatibility and native PSOs PASS
