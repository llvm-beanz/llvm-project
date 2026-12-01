// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#ifdef RUNTIME_ARRAYS
ByteAddressBuffer inputs[] : register(t3, space7);
struct BiasData {
  uint bias;
};
ConstantBuffer<BiasData> biases[] : register(b3, space7);
RWByteAddressBuffer extraInputs[] : register(u3, space7);
Texture2D<float> images[] : register(t3, space8);
SamplerState samplers[] : register(s3, space8);
#else
ByteAddressBuffer input : register(t3, space7);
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
  float2 uv = float2(id.x & 1 ? 2.0 : 0.5, 0.5);
  uint value = inputs[index].Load(element * 4) + biases[index].bias +
               extraInputs[index].Load(0) +
               (uint)images[index].SampleLevel(samplers[samplerIndex], uv, 0);
#else
  uint value = input.Load(element * 4) + bias;
#endif
  output.Store((firstWord + id.x) * 4, value + id.x);
}
