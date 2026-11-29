// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// clang-format off
// REQUIRES: feme-warp-compiler, system-dxc-dxil
// RUN: %dxil_dxc -T cs_6_0 -E main -Fo %t.dxil %s
// RUN: feme-warp-compiler-test %t.dxil --dxil-image-atomics | FileCheck %s
// RUN: %dxil_dxc -T cs_6_0 -E main -DSIGNED=1 -Fo %t.signed.dxil %s
// RUN: feme-warp-compiler-test %t.signed.dxil --dxil-signed-image-atomics | FileCheck %s
// CHECK: image atomics PASS
// clang-format on

#ifdef SIGNED
#define Element int
#define OrValue int(0x80000100u)
#else
#define Element uint
#define OrValue 0x100u
#endif
#if defined(ONE_DIMENSION) && !defined(ARRAY_IMAGE)
#define Image RWTexture1D
#define Coordinate(x, y, z) (x)
#define CoordinateType uint
#elif defined(ONE_DIMENSION)
#define Image RWTexture1DArray
#define Coordinate(x, y, z) uint2(x, z)
#define CoordinateType uint2
#elif defined(ARRAY_IMAGE) || defined(VOLUME)
#ifdef VOLUME
#define Image RWTexture3D
#else
#define Image RWTexture2DArray
#endif
#define Coordinate(x, y, z) uint3(x, y, z)
#define CoordinateType uint3
#else
#define Image RWTexture2D
#define Coordinate(x, y, z) uint2(x, y)
#define CoordinateType uint2
#endif
#ifdef NATIVE
Image<Element> images[2] : register(u3, space7);
#else
Image<Element> images[3] : register(u3, space7);
#endif
RWByteAddressBuffer output : register(u0);

[numthreads(4, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
  uint index = NonUniformResourceIndex(id.x & 1);
#ifdef NATIVE
  CoordinateType coordinate = Coordinate(id.x, 0, id.x / 2);
#else
  CoordinateType coordinate = Coordinate(2 + id.x, 0, 0);
#endif
  Element old[12];
  InterlockedAdd(images[index][coordinate], Element(3), old[0]);
  InterlockedAnd(images[index][coordinate], Element(0xff), old[1]);
  InterlockedOr(images[index][coordinate], OrValue, old[2]);
  InterlockedXor(images[index][coordinate], Element(0x80), old[3]);
  InterlockedMin(images[index][coordinate], Element(8), old[4]);
  InterlockedMax(images[index][coordinate], Element(20), old[5]);
  InterlockedExchange(images[index][coordinate], Element(33), old[6]);
  InterlockedCompareExchange(images[index][coordinate], Element(32),
                             Element(44), old[7]);
  InterlockedCompareExchange(images[index][coordinate], Element(33),
                             Element(55), old[8]);
  InterlockedCompareStore(images[index][coordinate], Element(55), Element(66));
  InterlockedCompareStore(images[index][coordinate], Element(55), Element(99));
  old[9] = images[index][coordinate];
  InterlockedAdd(images[index][Coordinate(99, 0, 0)], Element(3), old[10]);
#ifdef NATIVE
#if defined(ONE_DIMENSION) && !defined(ARRAY_IMAGE)
  InterlockedAdd(images[index][Coordinate(99, 0, 0)], Element(3), old[11]);
#elif defined(ARRAY_IMAGE) || defined(VOLUME)
  InterlockedAdd(images[index][Coordinate(0, 0, 99)], Element(3), old[11]);
#else
  InterlockedAdd(images[index][Coordinate(0, 99, 0)], Element(3), old[11]);
#endif
  uint base = 4 + 64 * id.x;
#else
  InterlockedAdd(images[2][coordinate], Element(3), old[11]);
  uint base = 64 * (2 + id.x);
#endif
  [unroll] for (uint i = 0; i < 12; ++i)
      output.Store(base + 4 * i, uint(old[i]));
}
