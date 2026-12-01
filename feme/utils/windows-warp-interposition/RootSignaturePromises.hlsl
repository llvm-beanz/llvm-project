// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

ByteAddressBuffer input : register(t3, space7);
cbuffer Bias : register(b3, space7) { uint bias; }
cbuffer Destination : register(b0) {
  uint firstWord;
  uint testBounds;
}
RWByteAddressBuffer output : register(u3);

[numthreads(5, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
  uint element = testBounds && id.x == 4 ? 5 : id.x;
  output.Store((firstWord + id.x) * 4, input.Load(element * 4) + bias + id.x);
}
