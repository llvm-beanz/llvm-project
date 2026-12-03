// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#ifdef RUNTIME_ARRAYS
#if defined(FINITE_IMAGE_BUFFERS) || defined(FINITE_BUFFER_TABLES)
#define RESOURCE_COUNT 300
#define SAMPLER_COUNT 2048
#else
#define RESOURCE_COUNT
#define SAMPLER_COUNT
#endif
#ifdef STRUCTURED_BUFFERS
StructuredBuffer<uint3> inputs[RESOURCE_COUNT] : register(t3, space7);
RWStructuredBuffer<uint3> extraInputs[RESOURCE_COUNT] : register(u3, space7);
#elif defined(TYPED_BUFFERS)
Buffer<uint> inputs[RESOURCE_COUNT] : register(t3, space7);
RWBuffer<uint> extraInputs[RESOURCE_COUNT] : register(u3, space7);
#else
ByteAddressBuffer inputs[RESOURCE_COUNT] : register(t3, space7);
#if defined(IMAGE1D_BUFFERS)
RWTexture1D<uint> extraInputs[RESOURCE_COUNT] : register(u3, space7);
#elif defined(IMAGE3D_BUFFERS)
RWTexture3D<uint> extraInputs[RESOURCE_COUNT] : register(u3, space7);
#elif defined(ARRAY1D_UAV)
RWTexture1DArray<uint> extraInputs[RESOURCE_COUNT] : register(u3, space7);
#elif defined(ARRAY2D_UAV)
RWTexture2DArray<uint> extraInputs[RESOURCE_COUNT] : register(u3, space7);
#elif defined(IMAGE_BUFFERS) || defined(FINITE_IMAGE_BUFFERS)
RWTexture2D<uint> extraInputs[RESOURCE_COUNT] : register(u3, space7);
#else
RWByteAddressBuffer extraInputs[] : register(u3, space7);
#endif
#endif
struct BiasData {
  uint bias;
};
ConstantBuffer<BiasData> biases[RESOURCE_COUNT] : register(b3, space7);
#ifdef ARRAY1D_SRV
Texture1DArray<float> images[RESOURCE_COUNT] : register(t3, space8);
#elif defined(ARRAY2D_SRV)
Texture2DArray<float> images[RESOURCE_COUNT] : register(t3, space8);
#elif defined(CUBE_SRV)
TextureCube<float> images[RESOURCE_COUNT] : register(t3, space8);
#elif defined(CUBE_ARRAY_SRV)
TextureCubeArray<float> images[RESOURCE_COUNT] : register(t3, space8);
#elif defined(IMAGE1D_SRV)
Texture1D<float> images[RESOURCE_COUNT] : register(t3, space8);
#elif defined(IMAGE3D_SRV)
Texture3D<float> images[RESOURCE_COUNT] : register(t3, space8);
#else
Texture2D<float> images[RESOURCE_COUNT] : register(t3, space8);
#endif
#ifdef COMPARISON_SAMPLERS
SamplerComparisonState samplers[SAMPLER_COUNT] : register(s3, space8);
#else
SamplerState samplers[SAMPLER_COUNT] : register(s3, space8);
#endif
#else
#ifdef TABLE_ALIAS
ByteAddressBuffer input : register(t7, space8);
#else
ByteAddressBuffer input : register(t3, space7);
#endif
cbuffer Bias : register(b3, space7) { uint bias; }
#endif
cbuffer Destination : register(b0) {
  uint firstWord;
  uint testBounds;
}
RWByteAddressBuffer output : register(u3);

[numthreads(5, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
  uint element = testBounds && id.x == 4 ? 5 : id.x;
#ifdef RUNTIME_ARRAYS
  uint index = NonUniformResourceIndex(id.x == 4 ? 299 : id.x * 67);
  uint samplerIndex = NonUniformResourceIndex(id.x == 4 ? 2047 : id.x * 521);
#ifdef FILTERED_COMPARISON
  float2 uv = float2(id.x & 1 ? 1.125 : 0.375, 0.5);
#elif defined(ADDRESS_SAMPLERS)
  float2 uv = float2(id.x & 1 ? 1.375 : -0.375, 0.5);
#elif defined(ARRAY1D_SRV)
  float2 uv = float2(id.x & 1 ? 2.0 : 0.5, 0.0);
#else
  float2 uv = float2(id.x & 1 ? 2.0 : 0.5, 0.5);
#endif
#ifdef STRUCTURED_BUFFERS
  uint3 input = inputs[index].Load(element);
  uint3 extra = extraInputs[index][0];
  uint bufferValue = input.x + input.y * 3 + input.z * 7;
  uint extraValue = extra.x + extra.y * 5 + extra.z * 11;
#elif defined(TYPED_BUFFERS)
  uint bufferValue = inputs[index].Load(element);
  uint extraValue = extraInputs[index][0];
#elif defined(IMAGE_BUFFERS) || defined(IMAGE1D_BUFFERS) || \
    defined(IMAGE3D_BUFFERS) || defined(ARRAY1D_UAV) || defined(ARRAY2D_UAV) || \
    defined(FINITE_IMAGE_BUFFERS)
  uint bufferValue = inputs[index].Load(element * 4);
#ifdef IMAGE1D_BUFFERS
  uint coordinate = id.x;
#elif defined(IMAGE3D_BUFFERS) || defined(ARRAY2D_UAV)
  uint3 coordinate = uint3(id.x, 0, 0);
#else
  uint2 coordinate = uint2(id.x, 0);
#endif
  uint extraValue = extraInputs[index][coordinate];
  extraInputs[index][coordinate] = extraValue + 100 + id.x;
#if defined(ARRAY1D_UAV) || defined(ARRAY2D_UAV)
#ifdef ARRAY1D_UAV
  uint2 outsideView = uint2(id.x, 1);
#else
  uint3 outsideView = uint3(id.x, 0, 1);
#endif
  extraValue += 3 * extraInputs[index][outsideView];
  extraInputs[index][outsideView] = 0x12345678;
#endif
#else
  uint bufferValue = inputs[index].Load(element * 4);
  uint extraValue = extraInputs[index].Load(0);
#endif
#if defined(CUBE_SRV) || defined(CUBE_ARRAY_SRV)
  float3 direction = float3(0, 0, 1);
  if (id.x < 2)
    direction = float3(id.x == 0 ? 1 : -1, 0, 0);
  else if (id.x < 4)
    direction = float3(0, id.x == 2 ? 1 : -1, 0);
  uint width, height, levels;
  uint cubes = 0;
#ifdef CUBE_ARRAY_SRV
#define CUBE_DIMENSIONS(slot)                                                  \
  images[slot].GetDimensions(0, width, height, cubes, levels)
#else
#define CUBE_DIMENSIONS(slot)                                                  \
  images[slot].GetDimensions(0, width, height, levels)
#endif
#ifdef BRANCH_CUBE_DIMENSIONS
  [branch] if (id.x == 0) { CUBE_DIMENSIONS(0); }
  else if (id.x == 1) {
    CUBE_DIMENSIONS(67);
  }
  else if (id.x == 2) {
    CUBE_DIMENSIONS(134);
  }
  else if (id.x == 3) {
    CUBE_DIMENSIONS(201);
  }
  else {
    CUBE_DIMENSIONS(299);
  }
#else
  CUBE_DIMENSIONS(index);
#endif
  output.Store((firstWord + 5 + id.x) * 4,
               width | (height << 8) | (levels << 16) | (cubes << 24));
#ifdef CUBE_ARRAY_SRV
  uint sample = (uint)images[index].SampleLevel(samplers[samplerIndex],
                                                float4(direction, 0), 0) +
                3 * (uint)images[index].SampleLevel(samplers[samplerIndex],
                                                    float4(-direction, 0), 0) +
                width + 3 * height + 7 * levels + 11 * cubes;
#else
  uint sample =
      (uint)images[index].SampleLevel(samplers[samplerIndex], direction, 0) +
      3 * (uint)images[index].SampleLevel(samplers[samplerIndex], -direction,
                                          0) +
      width + 3 * height + 7 * levels;
#endif
#elif defined(COMPARISON_SAMPLERS)
  uint sample =
#ifdef FILTERED_COMPARISON
      (uint)(4 *
             images[index].SampleCmpLevelZero(samplers[samplerIndex], uv, 0.5));
#else
      (uint)images[index].SampleCmpLevelZero(samplers[samplerIndex], uv, 0.5);
#endif
#elif defined(IMAGE1D_SRV)
  uint sample = (uint)images[index].SampleLevel(samplers[samplerIndex], 0.5, 0);
#elif defined(IMAGE3D_SRV)
  uint sample = (uint)images[index].SampleLevel(samplers[samplerIndex],
                                                float3(0.5, 0.5, 0.5), 0);
#elif defined(ARRAY2D_SRV)
  uint sample =
      (uint)images[index].SampleLevel(samplers[samplerIndex], float3(uv, 0), 0);
#else
  uint sample = (uint)images[index].SampleLevel(samplers[samplerIndex], uv, 0);
#endif
#ifdef ARRAY1D_SRV
  uint live = (uint)images[index].Load(int3(0, 0, 0));
  uint outsideView = (uint)images[index].Load(int3(0, 1, 0));
  sample += 2 * live + 4 * outsideView;
#elif defined(ARRAY2D_SRV)
  uint live = (uint)images[index].Load(int4(0, 0, 0, 0));
  uint outsideView = (uint)images[index].Load(int4(0, 0, 1, 0));
  sample += 2 * live + 4 * outsideView;
#endif
  uint value = bufferValue + biases[index].bias + extraValue + sample;
#else
  uint value = input.Load(element * 4) + bias;
#endif
  output.Store((firstWord + id.x) * 4, value + id.x);
}
