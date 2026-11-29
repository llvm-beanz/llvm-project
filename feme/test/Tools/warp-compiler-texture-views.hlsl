// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// clang-format off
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

// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOATING_IMAGE=1 -Fo %t.float-array.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.float-array.dxil -o %t.float-array.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOATING_IMAGE=1 -DSCALAR_VIEW=1 -Fo %t.float.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.float.dxil -o %t.float.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DSIGNED_INTEGER=1 -DLOAD_BOUNDS=1 -Fo %t.sint-array.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.sint-array.dxil -o %t.sint-array.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DSIGNED_INTEGER=1 -DLOAD_BOUNDS=1 -DSCALAR_VIEW=1 -Fo %t.sint.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.sint.dxil -o %t.sint.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOATING_IMAGE=1 -DLOAD_BOUNDS=1 -DONE_DIMENSION=1 -DSCALAR_VIEW=1 -Fo %t.float-1d.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.float-1d.dxil -o %t.float-1d.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOATING_IMAGE=1 -DLOAD_BOUNDS=1 -DVOLUME=1 -Fo %t.float-3d.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.float-3d.dxil -o %t.float-3d.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DSIGNED_INTEGER=1 -DLOAD_BOUNDS=1 -DVOLUME=1 -Fo %t.sint-3d.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.sint-3d.dxil -o %t.sint-3d.o
// clang-format on

#ifndef IMAGE_COUNT
#define IMAGE_COUNT 2
#endif
#ifndef IMAGE_BASE
#define IMAGE_BASE 0
#endif
#ifdef FLOATING_IMAGE
#define VIEW_TYPE float4
#elif defined(SIGNED_INTEGER)
#define VIEW_TYPE int4
#else
#define VIEW_TYPE uint4
#endif
#ifdef VOLUME
Texture3D<VIEW_TYPE> input[IMAGE_COUNT] : register(t3, space7);
#elif defined(ONE_DIMENSION)
#ifdef SCALAR_VIEW
Texture1D<VIEW_TYPE> input[IMAGE_COUNT] : register(t3, space7);
#else
Texture1DArray<VIEW_TYPE> input[IMAGE_COUNT] : register(t3, space7);
#endif
#elif defined(SCALAR_VIEW)
Texture2D<VIEW_TYPE> input[IMAGE_COUNT] : register(t3, space7);
#else
Texture2DArray<VIEW_TYPE> input[IMAGE_COUNT] : register(t3, space7);
#endif
RWByteAddressBuffer output : register(u0);

[numthreads(4, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  uint index = NonUniformResourceIndex(IMAGE_BASE + (id.x & 1));
  uint width, height = 1, layers = 1, mips;
#ifdef ONE_DIMENSION
#ifdef SCALAR_VIEW
  input[IMAGE_BASE + 1].GetDimensions(0, width, mips);
  VIEW_TYPE value = input[index].Load(int2(id.x, 0));
#ifdef LOAD_BOUNDS
  int2 outside = id.x == 0 ? int2(-1, 0) : id.x == 1 ? int2(4, 0)
                         : id.x == 2 ? int2(0, 1) : int2(0, -1);
  value += input[index].Load(outside);
#else
  value += input[index].Load(int2(99, 0));
#endif
#else
  input[IMAGE_BASE + 1].GetDimensions(0, width, layers, mips);
  VIEW_TYPE value = input[index].Load(int3(id.x, id.x >> 1, 0));
#ifdef LOAD_BOUNDS
  int3 outside = id.x == 0 ? int3(-1, 0, 0) : id.x == 1 ? int3(4, 0, 0)
                         : id.x == 2 ? int3(0, 2, 0) : int3(0, 0, 1);
  value += input[index].Load(outside);
#else
  value += input[index].Load(int3(99, 0, 0));
#endif
#endif
#elif defined(SCALAR_VIEW)
  input[IMAGE_BASE + 1].GetDimensions(0, width, height, mips);
  VIEW_TYPE value = input[index].Load(int3(id.x, 0, 0));
#if defined(FLOATING_IMAGE) || defined(LOAD_BOUNDS)
  int3 outside = id.x == 0 ? int3(-1, 0, 0) : id.x == 1 ? int3(4, 0, 0)
                         : id.x == 2 ? int3(0, 2, 0) : int3(0, 0, 1);
  value += input[index].Load(outside);
#else
  value += input[index].Load(int3(99, 0, 0));
#endif
#else
  input[IMAGE_BASE + 1].GetDimensions(0, width, height, layers, mips);
  VIEW_TYPE value = input[index].Load(int4(id.x, 0, id.x >> 1, 0));
#if defined(FLOATING_IMAGE) || defined(LOAD_BOUNDS)
#ifdef VOLUME
  int4 outside = id.x == 0 ? int4(-1, 0, 0, 0) : id.x == 1 ? int4(4, 0, 0, 0)
                         : id.x == 2 ? int4(0, 0, 4, 0) : int4(0, 0, 0, 1);
#else
  int4 outside = id.x == 0 ? int4(-1, 0, 0, 0) : id.x == 1 ? int4(4, 0, 0, 0)
                         : id.x == 2 ? int4(0, 0, 2, 0) : int4(0, 0, 0, 1);
#endif
  value += input[index].Load(outside);
#else
  value += input[index].Load(int4(99, 0, 0, 0));
#endif
#endif
#if defined(FLOATING_IMAGE) || defined(SIGNED_INTEGER)
  output.Store4(4 + id.x * 32, asuint(value));
#else
  output.Store4(4 + id.x * 32, value);
#endif
  output.Store4(20 + id.x * 32, uint4(width, height, layers, mips));
}
