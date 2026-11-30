// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// REQUIRES: feme-warp-compiler, system-dxc-dxil
// RUN: %dxil_dxc -T cs_6_0 -E main -Fo %t.dxil %s
// RUN: feme-warp-compiler-test %t.dxil --dxil-images | FileCheck %s
// RUN: %dxil_dxc -T cs_6_0 -E guardedOwnedImage -DOWNED_IMAGE_GUARD=1 -Fo %t.guarded.dxil %s
// RUN: feme-warp-compiler-test %t.guarded.dxil --dxil-owned-image-access | FileCheck %s --check-prefix=GUARDED
// RUN: %dxil_dxc -T cs_6_0 -E wideBindings -DWIDE_BINDINGS=1 -Fo %t.wide.dxil %s
// RUN: feme-warp-compiler-test %t.wide.dxil --dxil-wide-bindings | FileCheck %s --check-prefix=WIDE
// RUN: %dxil_dxc -T cs_6_0 -E wideBindings -DWIDE_BINDINGS=1 -DRUNTIME_EXTENTS=1 -Fo %t.runtime.dxil %s
// RUN: feme-warp-compiler-test %t.runtime.dxil --dxil-runtime-extents | FileCheck %s --check-prefix=RUNTIME
// RUN: %dxil_dxc -T cs_6_0 -E wideBindings -DWIDE_BINDINGS=1 -DRUNTIME_EXTENTS=1 -DSTRUCTURED_RUNTIME=1 -Fo %t.structured.dxil %s
// RUN: feme-warp-compiler-test %t.structured.dxil --dxil-structured-runtime-extents | FileCheck %s --check-prefix=STRUCTURED
// RUN: %dxil_dxc -T cs_6_0 -E wideBindings -DWIDE_BINDINGS=1 -DRUNTIME_EXTENTS=1 -DTYPED_RUNTIME=1 -Fo %t.typed.dxil %s
// RUN: feme-warp-compiler-test %t.typed.dxil --dxil-typed-runtime-extents | FileCheck %s --check-prefix=TYPED
// RUN: %dxil_dxc -T cs_6_0 -E wideBindings -DWIDE_BINDINGS=1 -DRUNTIME_EXTENTS=1 -DCOMPARISON_RUNTIME=1 -Fo %t.comparison.dxil %s
// RUN: feme-warp-compiler-test %t.comparison.dxil --dxil-comparison-runtime-extents | FileCheck %s --check-prefix=COMPARISON

#ifdef WIDE_BINDINGS
#ifdef RUNTIME_EXTENTS
#ifdef STRUCTURED_RUNTIME
StructuredBuffer<uint3> wideBuffers[] : register(t0, space8);
#elif defined(TYPED_RUNTIME)
Buffer<uint> wideBuffers[] : register(t0, space8);
#else
ByteAddressBuffer wideBuffers[] : register(t0, space8);
#endif
Texture2D<float> wideImages[] : register(t3, space7);
#ifdef COMPARISON_RUNTIME
SamplerComparisonState wideSamplers[] : register(s3, space7);
#else
SamplerState wideSamplers[] : register(s3, space7);
#endif
ByteAddressBuffer wideSentinel[] : register(t2, space9);
#else
ByteAddressBuffer wideBuffers[300] : register(t0, space8);
Texture2D<float> wideImages[300] : register(t3, space7);
SamplerState wideSamplers[300] : register(s3, space7);
#endif
RWByteAddressBuffer wideOutput : register(u0);

[numthreads(5, 1, 1)]
void wideBindings(uint3 id : SV_DispatchThreadID) {
  uint index = NonUniformResourceIndex(id.x == 4 ? 299 : id.x * 86);
#ifdef COMPARISON_RUNTIME
  float value = wideImages[index].SampleCmpLevelZero(
      wideSamplers[index], float2(0.5, 0.5), 5.0);
#else
  float value =
      wideImages[index].SampleLevel(wideSamplers[index], float2(0.5, 0.5), 0);
#endif
#ifdef STRUCTURED_RUNTIME
  uint raw = wideBuffers[index].Load(1).x;
#else
  uint raw = wideBuffers[index].Load(0);
#endif
#ifdef RUNTIME_EXTENTS
  if (id.x == 0)
    raw += wideSentinel[0].Load(0);
#endif
  wideOutput.Store4(id.x * 16,
                   uint4(raw, asuint(value), index, id.x));
}
#elif defined(OWNED_IMAGE_GUARD)
Texture2DArray<uint4> guardedInput : register(t3, space7);
Texture2DArray<uint4> dormantMetadata : register(t9, space7);
RWByteAddressBuffer guardedOutput : register(u0);

[numthreads(5, 1, 1)]
void guardedOwnedImage(uint3 id : SV_DispatchThreadID) {
  guardedOutput.Store4(id.x * 16, guardedInput.Load(int4(id.x, 0, 1, 0)));
  if (id.x == 0) {
    uint width, height, layers, levels;
    dormantMetadata.GetDimensions(0, width, height, layers, levels);
    guardedOutput.Store4(80, uint4(width, height, layers, levels));
  }
}
#else

Texture2DArray<uint4> input[2] : register(t3, space7);
RWTexture2DArray<uint4> storage[2] : register(u3, space7);
RWByteAddressBuffer output : register(u0);

[numthreads(4, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  uint index = NonUniformResourceIndex(id.x & 1);
  output.Store4(id.x * 32, input[index].Load(int4(id.x >> 1, 1, 1, 1)));
  output.Store4(id.x * 32 + 16, storage[index][uint3(id.x >> 1, 0, 1)]);
}
#endif

// CHECK: native borrowed image/sampler execution and concurrent PSOs PASS
// GUARDED: owned pending image access and independent subresources PASS
// WIDE: count-sized native buffer/image/sampler bindings PASS
// RUNTIME: explicit native runtime buffer/image/sampler extents PASS
// STRUCTURED: owned runtime structured buffer stride validation PASS
// TYPED: owned runtime typed buffer component validation PASS
// COMPARISON: owned runtime sampler comparison mode validation PASS
