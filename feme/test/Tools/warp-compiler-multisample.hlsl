// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// REQUIRES: feme-warp-compiler, system-dxc-dxil
// RUN: %dxil_dxc -T cs_6_0 -E main -Fo %t.dxil %s
// RUN: feme-warp-compiler-test %t.dxil --dxil-multisample | FileCheck %s

Texture2DMS<uint4, 4> input : register(t3, space7);
Texture2DMSArray<float4, 4> arrayInput : register(t4, space7);
Texture2DMS<uint4, 4> nullInput : register(t5, space7);
RWByteAddressBuffer output : register(u0);

[numthreads(5, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  int2 coord = int2(id.x & 1, (id.x >> 1) & 1);
  int2 singleCoord = id.x == 2 ? int2(-1, 1) : coord;
  uint layer = id.x == 3 ? 2 : id.x & 1;
  output.Store4(id.x * 80, input.Load(singleCoord, id.x));
  output.Store4(id.x * 80 + 16,
                asuint(arrayInput.Load(int3(coord, layer), id.x)));
  uint width, height, samples, layers;
  input.GetDimensions(width, height, samples);
  output.Store4(id.x * 80 + 32, uint4(width, height, samples, id.x));
  arrayInput.GetDimensions(width, height, layers, samples);
  output.Store4(id.x * 80 + 48, uint4(width, height, layers, samples));
  output.Store4(id.x * 80 + 64, nullInput.Load(int2(0, 0), 0));
}

// CHECK: borrowed multisample image addressing and validation PASS
