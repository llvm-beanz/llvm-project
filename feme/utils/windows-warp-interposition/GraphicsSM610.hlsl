// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Shader model 6.9 and 6.10 operations for WarpGraphicsSM610Probe.cpp. In
// holds 128 floats with In[K] = K; each shader writes its results to Out.

RWByteAddressBuffer Out : register(u0);
ByteAddressBuffer In : register(t0);

// Native long vectors: RawBufferVectorLoad/Store (ops 303 and 304),
// elementwise arithmetic, FDot (311), FMax and VectorReduceAnd/Or (309, 310)
// on 32- and 40-element vectors. Thread I loads A[J] = I + J.
[numthreads(64, 1, 1)]
void LongVecCS(uint I : SV_GroupIndex) {
  vector<float, 32> A = In.Load<vector<float, 32> >(4 * I);
  Out.Store<vector<float, 32> >(128 * I, A * 2.0f + 1.0f);
  vector<float, 32> Ones = 1.0f;
  vector<uint, 40> U;
  for (uint J = 0; J < 40; ++J)
    U[J] = I + J;
  vector<float, 32> Clamped = max(A, 40.0f);
  float Sum = 0.0f;
  for (uint K = 0; K < 32; ++K)
    Sum += Clamped[K];
  uint Base = 8192 + 16 * I;
  Out.Store(Base, asuint(dot(A, Ones)));
  Out.Store(Base + 4, all(U < 72) ? 1u : 0u);
  Out.Store(Base + 8, any(U == 50) ? 1u : 0u);
  Out.Store(Base + 12, asuint(Sum));
}

// Shader model 6.10: GetGroupWaveIndex and GetGroupWaveCount (ops 312, 313)
// and IsDebuggingEnabled (344).
[numthreads(64, 1, 1)]
void WaveIndexCS(uint I : SV_GroupIndex) {
  uint Base = 16 * I;
  Out.Store(Base, GetGroupWaveIndex());
  Out.Store(Base + 4, GetGroupWaveCount());
  Out.Store(Base + 8, WaveGetLaneCount());
  Out.Store(Base + 12, dx::IsDebuggingEnabled() ? 1u : 0u);
}
