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
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DONE_DIMENSION=1 -DSCALAR_VIEW=1 -Fo %t.1d.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.1d.dxil -o %t.1d.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DONE_DIMENSION=1 -DSCALAR_VIEW=1 -DSTATIC_SAMPLERS=1 -Fo %t.static-1d.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.static-1d.dxil -o %t.static-1d.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DONE_DIMENSION=1 -Fo %t.1d-array.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.1d-array.dxil -o %t.1d-array.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DONE_DIMENSION=1 -DSTATIC_SAMPLERS=1 -Fo %t.static-1d-array.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.static-1d-array.dxil -o %t.static-1d-array.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DSCALAR_VIEW=1 -Fo %t.2d.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.2d.dxil -o %t.2d.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DSCALAR_VIEW=1 -DSTATIC_SAMPLERS=1 -Fo %t.static-2d.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.static-2d.dxil -o %t.static-2d.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DVOLUME=1 -Fo %t.3d.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.3d.dxil -o %t.3d.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DVOLUME=1 -DSTATIC_SAMPLERS=1 -Fo %t.static-3d.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.static-3d.dxil -o %t.static-3d.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DMIRROR_SAMPLERS=1 -DONE_DIMENSION=1 -DSCALAR_VIEW=1 -Fo %t.mirror-1d.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.mirror-1d.dxil -o %t.mirror-1d.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DMIRROR_SAMPLERS=1 -DONE_DIMENSION=1 -DSCALAR_VIEW=1 -DSTATIC_SAMPLERS=1 -Fo %t.static-mirror-1d.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.static-mirror-1d.dxil -o %t.static-mirror-1d.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DMIRROR_SAMPLERS=1 -DONE_DIMENSION=1 -Fo %t.mirror-1d-array.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.mirror-1d-array.dxil -o %t.mirror-1d-array.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DMIRROR_SAMPLERS=1 -DONE_DIMENSION=1 -DSTATIC_SAMPLERS=1 -Fo %t.static-mirror-1d-array.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.static-mirror-1d-array.dxil -o %t.static-mirror-1d-array.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DMIRROR_SAMPLERS=1 -DSCALAR_VIEW=1 -Fo %t.mirror-2d.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.mirror-2d.dxil -o %t.mirror-2d.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DMIRROR_SAMPLERS=1 -DSCALAR_VIEW=1 -DSTATIC_SAMPLERS=1 -Fo %t.static-mirror-2d.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.static-mirror-2d.dxil -o %t.static-mirror-2d.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DMIRROR_SAMPLERS=1 -DMIRROR_ROWS=1 -Fo %t.mirror-2d-array.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.mirror-2d-array.dxil -o %t.mirror-2d-array.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DMIRROR_SAMPLERS=1 -DMIRROR_ROWS=1 -DSTATIC_SAMPLERS=1 -Fo %t.static-mirror-2d-array.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.static-mirror-2d-array.dxil -o %t.static-mirror-2d-array.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DSRGB=1 -DMIRROR_SAMPLERS=1 -DMIRROR_ROWS=1 -Fo %t.mirror-srgb.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.mirror-srgb.dxil -o %t.mirror-srgb.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DSRGB=1 -DMIRROR_SAMPLERS=1 -DMIRROR_ROWS=1 -DSTATIC_SAMPLERS=1 -Fo %t.static-mirror-srgb.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.static-mirror-srgb.dxil -o %t.static-mirror-srgb.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DMIRROR_SAMPLERS=1 -DVOLUME=1 -Fo %t.mirror-3d.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.mirror-3d.dxil -o %t.mirror-3d.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DMIRROR_SAMPLERS=1 -DVOLUME=1 -DSTATIC_SAMPLERS=1 -Fo %t.static-mirror-3d.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.static-mirror-3d.dxil -o %t.static-mirror-3d.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DCUBE=1 -Fo %t.float-cube.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.float-cube.dxil -o %t.float-cube.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DCUBE=1 -DSTATIC_SAMPLERS=1 -Fo %t.static-float-cube.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.static-float-cube.dxil -o %t.static-float-cube.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DCUBE=1 -DCUBE_ARRAY=1 -Fo %t.float-cube-array.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.float-cube-array.dxil -o %t.float-cube-array.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DCUBE=1 -DCUBE_ARRAY=1 -DSTATIC_SAMPLERS=1 -Fo %t.static-float-cube-array.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.static-float-cube-array.dxil -o %t.static-float-cube-array.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DANISOTROPIC_SAMPLERS=1 -DSCALAR_VIEW=1 -Fo %t.anisotropic-2d.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.anisotropic-2d.dxil -o %t.anisotropic-2d.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DANISOTROPIC_SAMPLERS=1 -DSCALAR_VIEW=1 -DSTATIC_SAMPLERS=1 -Fo %t.static-anisotropic-2d.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.static-anisotropic-2d.dxil -o %t.static-anisotropic-2d.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DANISOTROPIC_SAMPLERS=1 -Fo %t.anisotropic-array.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.anisotropic-array.dxil -o %t.anisotropic-array.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DANISOTROPIC_SAMPLERS=1 -DSTATIC_SAMPLERS=1 -Fo %t.static-anisotropic-array.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.static-anisotropic-array.dxil -o %t.static-anisotropic-array.o
// The standalone owned/reference D3D12 sampler-view gates execute this fixture.
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DCUBE=1 -DCUBE_SEAMS=1 -Fo %t.seams.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.seams.dxil -o %t.seams.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DCUBE=1 -DCUBE_SEAMS=1 -DSTATIC_SAMPLERS=1 -Fo %t.static-seams.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.static-seams.dxil -o %t.static-seams.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DCUBE=1 -DCUBE_ARRAY=1 -DCUBE_SEAMS=1 -Fo %t.array-seams.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.array-seams.dxil -o %t.array-seams.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DCUBE=1 -DCUBE_ARRAY=1 -DCUBE_SEAMS=1 -DSTATIC_SAMPLERS=1 -Fo %t.static-array-seams.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.static-array-seams.dxil -o %t.static-array-seams.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DMIP_LOD=1 -DSCALAR_VIEW=1 -Fo %t.mip-2d.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.mip-2d.dxil -o %t.mip-2d.o
// RUN: %dxil_dxc -T cs_6_0 -E main -DFLOAT_SAMPLES=1 -DMIP_LOD=1 -DSTATIC_SAMPLERS=1 -Fo %t.static-mip-array.dxil %s
// RUN: feme --wave-size=4 --target=%feme_host_triple %t.static-mip-array.dxil -o %t.static-mip-array.o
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
#elif defined(ONE_DIMENSION) && defined(SCALAR_VIEW)
Texture1D<float4> input[2] : register(t3, space7);
#elif defined(ONE_DIMENSION)
Texture1DArray<float4> input[2] : register(t3, space7);
#elif defined(VOLUME)
Texture3D<float4> input[2] : register(t3, space7);
#elif defined(SCALAR_VIEW)
Texture2D<float4> input[2] : register(t3, space7);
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

#ifdef CUBE_SEAMS
[numthreads(80, 1, 1)]
#elif defined(MIP_LOD)
[numthreads(12, 1, 1)]
#elif defined(CUBE) || defined(ANISOTROPIC_SAMPLERS)
[numthreads(8, 1, 1)]
#else
[numthreads(4, 1, 1)]
#endif
    void main(uint3 id : SV_DispatchThreadID) {
      uint index = NonUniformResourceIndex(id.x & 1);
      uint width, height = 1, layers = 1, mips;
#if defined(ONE_DIMENSION) && defined(SCALAR_VIEW)
      input[1].GetDimensions(0, width, mips);
#elif defined(ONE_DIMENSION)
      input[1].GetDimensions(0, width, layers, mips);
#elif defined(SCALAR_VIEW) || defined(CUBE) && !defined(CUBE_ARRAY)
      input[1].GetDimensions(0, width, height, mips);
#else
      input[1].GetDimensions(0, width, height, layers, mips);
#endif
#ifdef CUBE
#ifdef CUBE_SEAMS
      uint seam = id.x >> 2;
      uint signs = seam < 12 ? seam & 3 : seam - 12;
      float first = signs & 1 ? -1 : 1;
      float second = signs & 2 ? -1 : 1;
      float3 direction;
      if (seam < 4)
        direction = float3(first, second, 0.5);
      else if (seam < 8)
        direction = float3(first, 0.5, second);
      else if (seam < 12)
        direction = float3(0.5, first, second);
      else
        direction = float3(first, second, signs & 4 ? -1 : 1);
      // Point controls select a unique major face; linear controls hit the seam.
      if (!index) {
        if (seam >= 8 && seam < 12)
          direction.y *= 1.125;
        else
          direction.x *= 1.125;
      }
      float3 opposite = direction;
      uint cubeLayer = (id.x >> 1) & 1;
#else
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
      uint cubeLayer = id.x >> 2;
#endif
#ifdef CUBE_ARRAY
      float4 coordinate = float4(direction, cubeLayer);
      float4 secondCoordinate = float4(opposite, cubeLayer);
#else
      float3 coordinate = direction;
      float3 secondCoordinate = opposite;
#endif
#else
#ifdef MIRROR_SAMPLERS
      float outside = -1.4;
#else
      float outside = -0.5;
#endif
#ifndef ONE_DIMENSION
#if defined(MIRROR_SAMPLERS) &&                                                  \
    (defined(VOLUME) || defined(SCALAR_VIEW) || defined(MIRROR_ROWS))
      float vertical = id.x == 2 ? 1.8125 : id.x == 1 ? 1.3125 : -0.8125;
#else
      float vertical = 0.25;
#endif
#endif
#if defined(ONE_DIMENSION) && defined(SCALAR_VIEW)
      float coordinate = (id.x + 0.25) / 4.0;
      float secondCoordinate = outside;
#elif defined(ONE_DIMENSION)
      float2 coordinate = float2((id.x + 0.25) / 4.0, id.x >> 1);
      float2 secondCoordinate = float2(outside, id.x >> 1);
#elif defined(VOLUME)
      float depth = (float(id.x >> 1) + 0.5) / 4.0;
      float3 coordinate = float3((id.x + 0.25) / 4.0, 0.25, depth);
#ifdef MIRROR_SAMPLERS
      float3 secondCoordinate = float3(outside, vertical, outside);
#else
      float3 secondCoordinate = float3(outside, 0.25, depth);
#endif
#elif defined(SCALAR_VIEW)
      float2 coordinate = float2((id.x + 0.25) / 4.0, 0.25);
      float2 secondCoordinate = float2(outside, vertical);
#else
      float3 coordinate = float3((id.x + 0.25) / 4.0, 0.25, id.x >> 1);
      float3 secondCoordinate = float3(outside, vertical, id.x >> 1);
#endif
#endif
#ifdef MIP_LOD
      static const float lods[] = {-1, -0.25, 0, 0.5, 0.75, 2};
      float lod = lods[id.x >> 1];
#ifdef SCALAR_VIEW
      coordinate = float2(0.5, 0.5);
#else
      coordinate = float3(0.5, 0.5, (id.x >> 1) & 1);
#endif
      secondCoordinate = coordinate;
#else
      float lod = 0;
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
#ifdef ANISOTROPIC_SAMPLERS
      bool verticalFootprint = id.x >= 4;
      float2 first = verticalFootprint ? float2(0.0625, 0.5)
                                      : float2(0.5, 0.125);
      float2 second = verticalFootprint ? float2(0.1875, 0.5)
                                       : float2(0.5, 0.375);
      float2 gradient = verticalFootprint
                            ? float2(0, (id.x & 1) ? -1.0 : 1.0)
                            : float2(0.5, 0);
#ifdef SCALAR_VIEW
      coordinate = first;
      secondCoordinate = second;
#else
      coordinate = float3(first, (id.x >> 1) & 1);
      secondCoordinate = float3(second, (id.x >> 1) & 1);
#endif
#define SAMPLE_ANISOTROPIC(S)                                                  \
  (input[index].SampleGrad(S, coordinate, gradient, float2(0, 0)) +               \
   input[index].SampleGrad(S, secondCoordinate, gradient, float2(0, 0)))
#ifdef STATIC_SAMPLERS
      if (index)
        value = SAMPLE_ANISOTROPIC(sampling1);
      else
        value = SAMPLE_ANISOTROPIC(sampling0);
#else
      value = SAMPLE_ANISOTROPIC(sampling[index]);
#endif
#elif defined(STATIC_SAMPLERS)
      if (index) {
        value = input[index].SampleLevel(sampling1, coordinate, lod);
#ifndef CUBE_SEAMS
        value += input[index].SampleLevel(sampling1, secondCoordinate, lod);
#endif
      } else {
        value = input[index].SampleLevel(sampling0, coordinate, lod);
#ifndef CUBE_SEAMS
        value += input[index].SampleLevel(sampling0, secondCoordinate, lod);
#endif
      }
#else
      value = input[index].SampleLevel(sampling[index], coordinate, lod);
#ifndef CUBE_SEAMS
      value += input[index].SampleLevel(sampling[index], secondCoordinate, lod);
#endif
#endif
#endif
#if defined(SRGB) || defined(FLOAT_SAMPLES)
      output.Store4(4 + id.x * 32, asuint(value));
#else
      output.Store4(4 + id.x * 32, uint4(value));
#endif
      output.Store4(20 + id.x * 32, uint4(width, height, layers, mips));
    }
