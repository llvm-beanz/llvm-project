// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// clang-format off
// REQUIRES: feme-warp-compiler, system-dxc-dxil
// RUN: %dxil_dxc -T cs_6_0 -E main -Fo %t.2d.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.2d.dxil -o %t.2d.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DARRAY=1 -Fo %t.array.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.array.dxil -o %t.array.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DCUBE=1 -Fo %t.cube.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.cube.dxil -o %t.cube.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DCUBE=1 -DARRAY=1 -Fo %t.cube-array.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.cube-array.dxil -o %t.cube-array.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DINTEGER=1 -Fo %t.int.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.int.dxil -o %t.int.o
// RUN: %dxil_dxc -T cs_6_6 -E main -DHEAP=1 -Fo %t.heap.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.heap.dxil -o %t.heap.o
// The standalone owned/reference D3D12 gather gates execute the same
// operations from DXBC.
// clang-format on

#ifdef INTEGER
#define ELEMENT uint4
#else
#define ELEMENT float4
#endif

#if defined(CUBE) && defined(ARRAY)
#define TEXTURE TextureCubeArray
#define COORD float4(1.0, 0.25, -0.5, 1.0)
#elif defined(CUBE)
#define TEXTURE TextureCube
#define COORD float3(1.0, 0.25, -0.5)
#elif defined(ARRAY)
#define TEXTURE Texture2DArray
#define COORD float3(0.3, 0.6, 1.0)
#else
#define TEXTURE Texture2D
#define COORD float2(0.3, 0.6)
#endif

#ifndef HEAP
TEXTURE<ELEMENT> input : register(t0);
TEXTURE<float> depth : register(t1);
SamplerState sampling : register(s0);
SamplerComparisonState comparing : register(s1);
#endif
RWByteAddressBuffer output : register(u0);

[numthreads(4, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
#ifdef HEAP
  TEXTURE<ELEMENT> input = ResourceDescriptorHeap[0];
  TEXTURE<float> depth = ResourceDescriptorHeap[1];
  SamplerState sampling = SamplerDescriptorHeap[0];
  SamplerComparisonState comparing = SamplerDescriptorHeap[1];
#endif
  float reference = 0.25 * id.x;
  uint4 r = (uint4)input.Gather(sampling, COORD);
  r ^= (uint4)input.GatherRed(sampling, COORD);
  r ^= (uint4)input.GatherGreen(sampling, COORD);
  r ^= (uint4)input.GatherBlue(sampling, COORD);
  r ^= (uint4)input.GatherAlpha(sampling, COORD);
  r ^= asuint(depth.GatherCmp(comparing, COORD, reference));
  r ^= asuint(depth.GatherCmpRed(comparing, COORD, reference));
#ifndef CUBE
  int2 offset = int2(id.x, -(int)id.x);
  r ^= (uint4)input.Gather(sampling, COORD, int2(-8, 7));
  r ^= (uint4)input.GatherGreen(sampling, COORD, offset);
  r ^= asuint(depth.GatherCmp(comparing, COORD, reference, offset));
#endif
  output.Store4(id.x * 16, r);
}
