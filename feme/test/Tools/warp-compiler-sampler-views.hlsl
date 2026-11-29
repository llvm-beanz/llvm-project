// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// clang-format off
// REQUIRES: feme-warp-compiler, system-dxc-dxil
// RUN: %dxil_dxc -T cs_6_0 -E main -Fo %t.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.dxil -o %t.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DSTATIC_SAMPLERS=1 -Fo %t.static.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.static.dxil -o %t.static.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DCUBE=1 -Fo %t.cube.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.cube.dxil -o %t.cube.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DCUBE=1 -DCUBE_ARRAY=1 -Fo %t.cube-array.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.cube-array.dxil -o %t.cube-array.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DCOMPARISON=1 -Fo %t.comparison.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.comparison.dxil -o %t.comparison.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DCOMPARISON=1 -DSTATIC_SAMPLERS=1 -Fo %t.static-comparison.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.static-comparison.dxil -o %t.static-comparison.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DSRGB=1 -Fo %t.srgb.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.srgb.dxil -o %t.srgb.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DSRGB=1 -DSTATIC_SAMPLERS=1 -Fo %t.static-srgb.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.static-srgb.dxil -o %t.static-srgb.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -Fo %t.float.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.float.dxil -o %t.float.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DSTATIC_SAMPLERS=1 -Fo %t.static-float.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.static-float.dxil -o %t.static-float.o
// The standalone owned/reference D3D12 sampler-view gates execute this fixture.
// clang-format on

#ifdef COMPARISON
Texture2DArray<float> input[2] : register(t3, space7);
#define SAMPLER_TYPE SamplerComparisonState
#else
#define SAMPLER_TYPE SamplerState
#ifdef CUBE_ARRAY
TextureCubeArray<float4> input[2] : register(t3, space7);
#elif defined(CUBE)
TextureCube<float4> input[2] : register(t3, space7);
#else
Texture2DArray<float4> input[2] : register(t3, space7);
#endif
#endif
#ifdef STATIC_SAMPLERS
SAMPLER_TYPE sampling0 : register(s3, space7);
SAMPLER_TYPE sampling1 : register(s4, space7);
#else
SAMPLER_TYPE sampling[2] : register(s3, space7);
#endif
RWByteAddressBuffer output : register(u0);

#ifdef CUBE
[numthreads(8, 1, 1)]
#else
[numthreads(4, 1, 1)]
#endif
    void main(uint3 id : SV_DispatchThreadID) {
      uint index = NonUniformResourceIndex(id.x & 1);
      uint width, height, layers = 1, mips;
#if defined(CUBE) && !defined(CUBE_ARRAY)
      input[1].GetDimensions(0, width, height, mips);
#else
      input[1].GetDimensions(0, width, height, layers, mips);
#endif
#ifdef CUBE
      float horizontal = 0.75 - 0.5 * (id.x & 3);
      float3 direction = float3(1, 0.75, horizontal);
      float3 opposite = float3(-1, 0.75, -horizontal);
      if (id.x % 3 == 1) {
        direction = float3(-horizontal, 1, -0.75);
        opposite = float3(-horizontal, -1, 0.75);
      } else if (id.x % 3 == 2) {
        direction = float3(-horizontal, 0.75, 1);
        opposite = float3(horizontal, 0.75, -1);
      }
#ifdef CUBE_ARRAY
      float4 coordinate = float4(direction, id.x >> 2);
      float4 secondCoordinate = float4(opposite, id.x >> 2);
#else
      float3 coordinate = direction;
      float3 secondCoordinate = opposite;
#endif
#else
      float3 coordinate = float3((id.x + 0.25) / 4.0, 0.25, id.x >> 1);
      float3 secondCoordinate = float3(-0.5, 0.25, id.x >> 1);
#endif
      float4 value;
#ifdef COMPARISON
      float reference = 140.5 + 1000 * index + 40 * (id.x >> 1);
#define SAMPLE_VALUES(S)                                                       \
  float4(                                                                      \
      input[index].SampleCmpLevelZero(S, coordinate, reference),               \
      input[index].SampleCmpLevelZero(S, secondCoordinate, reference),         \
      input[index].SampleCmpLevelZero(S, coordinate, reference - 0.5 + id.x),  \
      0)
#ifdef STATIC_SAMPLERS
      if (index)
        value = SAMPLE_VALUES(sampling1);
      else
        value = SAMPLE_VALUES(sampling0);
#else
      value = SAMPLE_VALUES(sampling[index]);
#endif
      value.w = value.x + value.y;
      value *= 256;
#else
#ifdef STATIC_SAMPLERS
      if (index) {
        value = input[index].SampleLevel(sampling1, coordinate, 0);
        value += input[index].SampleLevel(sampling1, secondCoordinate, 0);
      } else {
        value = input[index].SampleLevel(sampling0, coordinate, 0);
        value += input[index].SampleLevel(sampling0, secondCoordinate, 0);
      }
#else
      value = input[index].SampleLevel(sampling[index], coordinate, 0);
      value += input[index].SampleLevel(sampling[index], secondCoordinate, 0);
#endif
#endif
#if defined(SRGB) || defined(FLOAT_SAMPLES)
      output.Store4(4 + id.x * 32, asuint(value));
#else
      output.Store4(4 + id.x * 32, uint4(value));
#endif
      output.Store4(20 + id.x * 32, uint4(width, height, layers, mips));
    }
