// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// REQUIRES: feme-warp-compiler, system-dxc-dxil
// RUN: %dxil_dxc -T cs_6_0 -E main -Fo %t.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.dxil -o %t.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DONE_DIMENSION=1 -Fo %t.1d-array.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.1d-array.dxil -o %t.1d-array.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DONE_DIMENSION=1 -DSCALAR_VIEW=1 -Fo %t.1d.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.1d.dxil -o %t.1d.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DSCALAR_VIEW=1 -Fo %t.2d.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.2d.dxil -o %t.2d.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DVOLUME=1 -Fo %t.volume.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.volume.dxil -o %t.volume.o
// The standalone owned/reference D3D12 texture-view gates execute this fixture.
// RUN: %dxil_dxc -T cs_6_0 -E main -DIMAGE_COUNT=128 -DIMAGE_BASE=126 -Fo %t.full.dxil %s
// RUN: feme-warp-compiler-test %t.full.dxil --dxil-full-image-range | FileCheck %s
// CHECK: full image declaration PASS

#ifndef IMAGE_COUNT
#define IMAGE_COUNT 2
#endif
#ifndef IMAGE_BASE
#define IMAGE_BASE 0
#endif
#ifdef VOLUME
Texture3D<uint4> input[IMAGE_COUNT] : register(t3, space7);
#elif defined(ONE_DIMENSION)
#ifdef SCALAR_VIEW
Texture1D<uint4> input[IMAGE_COUNT] : register(t3, space7);
#else
Texture1DArray<uint4> input[IMAGE_COUNT] : register(t3, space7);
#endif
#elif defined(SCALAR_VIEW)
Texture2D<uint4> input[IMAGE_COUNT] : register(t3, space7);
#else
Texture2DArray<uint4> input[IMAGE_COUNT] : register(t3, space7);
#endif
RWByteAddressBuffer output : register(u0);

[numthreads(4, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  uint index = NonUniformResourceIndex(IMAGE_BASE + (id.x & 1));
  uint width, height = 1, layers = 1, mips;
#ifdef ONE_DIMENSION
#ifdef SCALAR_VIEW
  input[IMAGE_BASE + 1].GetDimensions(0, width, mips);
  uint4 value = input[index].Load(int2(id.x, 0));
  value += input[index].Load(int2(99, 0));
#else
  input[IMAGE_BASE + 1].GetDimensions(0, width, layers, mips);
  uint4 value = input[index].Load(int3(id.x, id.x >> 1, 0));
  value += input[index].Load(int3(99, 0, 0));
#endif
#elif defined(SCALAR_VIEW)
  input[IMAGE_BASE + 1].GetDimensions(0, width, height, mips);
  uint4 value = input[index].Load(int3(id.x, 0, 0));
  value += input[index].Load(int3(99, 0, 0));
#else
  input[IMAGE_BASE + 1].GetDimensions(0, width, height, layers, mips);
  uint4 value = input[index].Load(int4(id.x, 0, id.x >> 1, 0));
  value += input[index].Load(int4(99, 0, 0, 0));
#endif
  output.Store4(4 + id.x * 32, value);
  output.Store4(20 + id.x * 32, uint4(width, height, layers, mips));
}
