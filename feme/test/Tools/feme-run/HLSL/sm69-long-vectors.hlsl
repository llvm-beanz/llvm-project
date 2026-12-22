// clang-format off
// REQUIRES: dxc-sm610
// RUN: split-file %s %t
// RUN: %dxc_sm610 -T cs_6_9 -E main -Fo %t/shader.dxil %t/shader.hlsl
// RUN: %feme-wave-size-sweep --feme-run=feme-run --filecheck=FileCheck \
// RUN:     --check-file=%s --wave-sizes=4,8,16,32 -- --groups=1,1,1 \
// RUN:     --heap=%t/heap.yaml %t/shader.dxil
// clang-format on

// Executes SM 6.9 native long vectors (see "W8 Shader Model 6.9/6.10" in
// feme/docs/WARPRoadmap.md): RawBufferVectorLoad/Store (303/304) of 16- and
// 17-element vectors at per-thread offsets, element-wise arithmetic and
// conversions, FDot (311) and VectorReduceAnd/Or (309/310). Thread t reads
// u[k] = t + 1 + k, so the oracles are closed forms in t:
//  - dwords 64 + 17t .. : 3 * (t + 1 + k) for k in [0, 17);
//  - dword 160 + t: dot(u, u) = sum (t + k)^2 for k in [1, 16];
//  - dword 170 + t: all(u > t) | any(u > t + 15) << 1 | all(u > t + 8) << 2
//    = 1 | 2 | 0;
//  - dword 180 + t: sum max(t + k, 8) for k in [1, 16].

// CHECK: binding[0:0][0]: 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 3 6 9 12 15 18 21 24 27 30 33 36 39 42 45 48 51 6 9 12 15 18 21 24 27 30 33 36 39 42 45 48 51 54 9 12 15 18 21 24 27 30 33 36 39 42 45 48 51 54 57 12 15 18 21 24 27 30 33 36 39 42 45 48 51 54 57 60 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 1496 1784 2104 2456 0 0 0 0 0 0 3 3 3 3 0 0 0 0 0 0 164 173 183 194 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0{{$}}

//--- shader.hlsl
RWByteAddressBuffer Buf : register(u0);

[numthreads(4, 1, 1)]
void main(uint3 TID : SV_DispatchThreadID) {
  uint T = TID.x;
  vector<uint, 16> U = Buf.Load<vector<uint, 16> >(T * 4);
  vector<float, 16> F = (vector<float, 16>)U;
  vector<uint, 17> Wide = Buf.Load<vector<uint, 17> >(T * 4) * 3;
  Buf.Store<vector<uint, 17> >(256 + T * 68, Wide);
  Buf.Store(640 + T * 4, (uint)dot(F, F));
  Buf.Store(680 + T * 4, (uint)all(U > T) | ((uint)any(U > T + 15) << 1) |
                             ((uint)all(U > T + 8) << 2));
  vector<float, 16> Ones = 1.0f;
  Buf.Store(720 + T * 4, (uint)dot(max(F, 8.0f), Ones));
}

//--- heap.yaml
bindings:
  - space: 0
    register: 0
    entries:
      - index: 0
        size: 1024
        data: [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20]
