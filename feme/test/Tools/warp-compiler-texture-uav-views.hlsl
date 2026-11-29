// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// clang-format off
// REQUIRES: feme-warp-compiler, system-dxc-dxil
// RUN: %dxil_dxc -T cs_6_0 -E main -Fo %t.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.dxil -o %t.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DVOLUME=1 -Fo %t.volume.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.volume.dxil -o %t.volume.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DSIGNED_INTEGER=1 -Fo %t.signed.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.signed.dxil -o %t.signed.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOATING_IMAGE=1 -Fo %t.float.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.float.dxil -o %t.float.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DONE_DIMENSION=1 -Fo %t.1d-array.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.1d-array.dxil -o %t.1d-array.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DONE_DIMENSION=1 -DSCALAR_VIEW=1 -Fo %t.1d.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.1d.dxil -o %t.1d.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DSCALAR_VIEW=1 -Fo %t.2d.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.2d.dxil -o %t.2d.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOATING_IMAGE=1 -DONE_DIMENSION=1 -DSCALAR_VIEW=1 -Fo %t.float-1d.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.float-1d.dxil -o %t.float-1d.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOATING_IMAGE=1 -DONE_DIMENSION=1 -Fo %t.float-1d-array.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.float-1d-array.dxil -o %t.float-1d-array.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOATING_IMAGE=1 -DSCALAR_VIEW=1 -Fo %t.float-2d.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.float-2d.dxil -o %t.float-2d.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOATING_IMAGE=1 -DVOLUME=1 -Fo %t.float-3d.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.float-3d.dxil -o %t.float-3d.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DSIGNED_INTEGER=1 -DONE_DIMENSION=1 -DSCALAR_VIEW=1 -Fo %t.signed-1d.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.signed-1d.dxil -o %t.signed-1d.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DSIGNED_INTEGER=1 -DONE_DIMENSION=1 -Fo %t.signed-1d-array.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.signed-1d-array.dxil -o %t.signed-1d-array.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DSIGNED_INTEGER=1 -DSCALAR_VIEW=1 -Fo %t.signed-2d.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.signed-2d.dxil -o %t.signed-2d.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DSIGNED_INTEGER=1 -DVOLUME=1 -Fo %t.signed-3d.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.signed-3d.dxil -o %t.signed-3d.o
// Standalone owned/reference gates check selected writes and every subresource.
// clang-format on

#ifdef FLOATING_IMAGE
#define IMAGE_TYPE float4
#elif defined(SIGNED_INTEGER)
#define IMAGE_TYPE int4
#else
#define IMAGE_TYPE uint4
#endif

#ifdef VOLUME
RWTexture3D<IMAGE_TYPE> input[2] : register(u3, space7);
#elif defined(ONE_DIMENSION)
#ifdef SCALAR_VIEW
RWTexture1D<IMAGE_TYPE> input[2] : register(u3, space7);
#else
RWTexture1DArray<IMAGE_TYPE> input[2] : register(u3, space7);
#endif
#elif defined(SCALAR_VIEW)
RWTexture2D<IMAGE_TYPE> input[2] : register(u3, space7);
#else
RWTexture2DArray<IMAGE_TYPE> input[2] : register(u3, space7);
#endif
RWByteAddressBuffer output : register(u0);

[numthreads(4, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  uint index = NonUniformResourceIndex(id.x & 1);
  uint width, height = 1, layers = 1;
#ifdef ONE_DIMENSION
#ifdef SCALAR_VIEW
  input[1].GetDimensions(width);
  uint coordinate = id.x;
  uint outOfBounds = 99;
#else
  input[1].GetDimensions(width, layers);
  uint2 coordinate = uint2(id.x, id.x >> 1);
  uint2 outOfBounds = uint2(99, 0);
#endif
#elif defined(SCALAR_VIEW)
  input[1].GetDimensions(width, height);
  uint2 coordinate = uint2(id.x, 0);
  uint2 outOfBounds = uint2(99, 0);
#else
  input[1].GetDimensions(width, height, layers);
  uint3 coordinate = uint3(id.x, 0, id.x >> 1);
  uint3 outOfBounds = uint3(99, 0, 0);
#endif
#ifdef FLOATING_IMAGE
  input[index][coordinate] = float4(
      0.25 + 0.125 * id.x, -0.25 - 0.125 * id.x,
      1.5 + 0.125 * id.x, 0.75 - 0.125 * id.x);
#elif defined(SIGNED_INTEGER)
  input[index][coordinate] =
      int4(-70000 + int(id.x), 70000 + int(id.x),
           -129 - int(id.x), 129 + int(id.x));
#else
  input[index][coordinate] =
      uint4(256 + id.x, 65536 + id.x, 0xffffffff - id.x, 17 + id.x);
#endif
  input[index][outOfBounds] = uint4(777, 777, 777, 777);
#ifdef FLOATING_IMAGE
  float4 loaded = input[index][coordinate] + input[index][outOfBounds];
  uint4 value = asuint(int4(loaded * 256));
#else
  uint4 value = input[index][coordinate] + input[index][outOfBounds];
#endif
#ifdef VOLUME
  input[index][uint3(id.x, 0, 2)] = uint4(777, 777, 777, 777);
  value += uint4(input[index][uint3(id.x, 0, 2)]);
#endif
  output.Store4(4 + id.x * 32, value);
  output.Store4(20 + id.x * 32, uint4(width, height, layers, 1));
}
