// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// clang-format off
// REQUIRES: feme-warp-compiler, system-dxc-dxil
// RUN: %dxil_dxc -T cs_6_0 -E main -Fo %t.dxil %s
// RUN: feme-warp-compiler-test %t.dxil --dxil-samplers | FileCheck %s
// RUN: %dxil_dxc -T cs_6_6 -E main -DNATIVE_IMAGE_HEAP=1 -Fo %t.image.dxil %s
// RUN: feme-warp-compiler-test %t.image.dxil --dxil-native-image-heap-reject | FileCheck %s
// RUN: feme-warp-compiler-isolation-test %t.image.dxil --dxil --native-heaps --owned | FileCheck %s --check-prefix=NATIVE-OWNED
// RUN: %dxil_dxc -T cs_6_6 -E main -DNATIVE_SAMPLER_HEAP=1 -Fo %t.sampler.dxil %s
// RUN: feme-warp-compiler-test %t.sampler.dxil --dxil-native-image-heap-reject | FileCheck %s
// RUN: feme-warp-compiler-isolation-test %t.sampler.dxil --dxil --native-heaps --owned | FileCheck %s --check-prefix=NATIVE-OWNED
// RUN: %dxil_dxc -T cs_6_0 -E main -DSRGB=1 -Fo %t.srgb.dxil %s
// RUN: feme-warp-compiler-test %t.srgb.dxil --dxil-srgb-images | FileCheck %s
// RUN: feme-warp-compiler-test %t.srgb.dxil --dxil-bc-images | FileCheck %s
// NATIVE-OWNED: Production runtime transported native-image-sampler-heap=1 retained-owner=1 rejected-before-execution=1: PASS
// NATIVE-OWNED: Owned runtime adoption case=0 result=0x00000000 source-owner=0 retired=1
// NATIVE-OWNED: Owned runtime job case=0 ledger-before=0 after=0: PASS
// NATIVE-OWNED: Owned compiler transport experiment PASS
// clang-format on

#ifdef SRGB
Texture2D<float4> input[2] : register(t3, space7);
#else
Texture2D<float> input[2] : register(t3, space7);
#endif
SamplerState samplers[2] : register(s3, space7);
RWByteAddressBuffer output : register(u0);

[numthreads(4, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  uint index = NonUniformResourceIndex(id.x & 1);
#ifdef NATIVE_IMAGE_HEAP
  Texture2D<float> image = ResourceDescriptorHeap[0];
  float value = image.Load(int3(0, 0, 0));
#elif defined(NATIVE_SAMPLER_HEAP)
  SamplerState sampler = SamplerDescriptorHeap[0];
  float value = input[index].SampleLevel(sampler, float2(0.5, 0.5), 0);
#elif defined(SRGB)
  float4 value = input[index].SampleLevel(samplers[index], float2(0.5, 0.5), 0);
#else
  float value = input[index].SampleLevel(samplers[index], float2(0.5, 0.5), 0);
#endif
#ifdef SRGB
  output.Store4(id.x * 48, asuint(value));
  output.Store4(id.x * 48 + 16,
                asuint(input[index].SampleLevel(samplers[index],
                                               float2(1.5, -0.5), 0)));
  uint2 location = uint2(id.x & 1, id.x >> 1);
  if (id.x == 3)
    location.x = 2;
  output.Store4(id.x * 48 + 32, asuint(input[index].Load(int3(location, 0))));
#else
  output.Store(id.x * 4, asuint(value));
#if !defined(NATIVE_IMAGE_HEAP) && !defined(NATIVE_SAMPLER_HEAP)
  output.Store(16 + id.x * 4,
               asuint(input[index].SampleLevel(samplers[index],
                                               float2(1.5, -0.5), 0)));
#endif
#endif
}

// CHECK: native borrowed image/sampler execution and concurrent PSOs PASS
