// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#if TEXTURE
RWTexture2DArray<uint> Data : register(u0);
#else
RWByteAddressBuffer Data : register(u0);
#endif
RWByteAddressBuffer Output : register(u1);
cbuffer Constants : register(b0) { uint Phase; };

[numthreads(8, 1, 1)] void main(uint Index : SV_DispatchThreadID) {
  if (Index >= 10)
    return;
#if TEXTURE
  uint3 Location = uint3(Index % 4, Index / 4, 0);
  uint Value = Data[Location] * 3 + Phase + 1;
  Data[Location] = Value;
#else
  uint Value = Data.Load(Index * 4) * 3 + Phase + 1;
  Data.Store(Index * 4, Value);
#endif
  Output.Store(Phase * 64 + Index * 4, Value);
}
