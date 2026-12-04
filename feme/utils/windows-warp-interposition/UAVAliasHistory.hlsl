// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

RWByteAddressBuffer Data : register(u0);
RWByteAddressBuffer Output : register(u1);
cbuffer Constants : register(b0) { uint Phase; };

[numthreads(8, 1, 1)] void main(uint Index : SV_DispatchThreadID) {
  if (Index >= 10)
    return;
  uint Value = Data.Load(Index * 4) * 3 + Phase + 1;
  Data.Store(Index * 4, Value);
  Output.Store(Phase * 64 + Index * 4, Value);
}
