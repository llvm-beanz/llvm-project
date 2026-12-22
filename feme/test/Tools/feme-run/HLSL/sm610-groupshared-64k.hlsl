// clang-format off
// REQUIRES: dxc-sm610
// RUN: split-file %s %t
// RUN: %dxc_sm610 -T cs_6_10 -E main -Fo %t/shader.dxil %t/shader.hlsl
// RUN: feme-run --groups=1,1,1 --heap=%t/heap.yaml %t/shader.dxil | FileCheck %s
// clang-format on

// A group uses the full 64 KiB that the variable groupshared limit reports
// (W8 row A3; stock reports 64 KiB for CS, AS and MS). Each of the 64 threads
// stores every 64th of the 16384 dwords (Big[J] = J), then, after a barrier,
// thread GI sums the 256 dwords at Big[16383 - 256 * GI - K], K < 256, so
// every thread reads words other threads stored on both sides of 32 KiB:
// 256 * 16383 - 65536 * GI - 32640.

// CHECK: binding[0:0][0]: 4161408 4095872 4030336 3964800 3899264 3833728 3768192 3702656 3637120 3571584 3506048 3440512 3374976 3309440 3243904 3178368 3112832 3047296 2981760 2916224 2850688 2785152 2719616 2654080 2588544 2523008 2457472 2391936 2326400 2260864 2195328 2129792 2064256 1998720 1933184 1867648 1802112 1736576 1671040 1605504 1539968 1474432 1408896 1343360 1277824 1212288 1146752 1081216 1015680 950144 884608 819072 753536 688000 622464 556928 491392 425856 360320 294784 229248 163712 98176 32640{{$}}

//--- shader.hlsl
RWStructuredBuffer<uint> Out : register(u0);

groupshared uint Big[16384];

[GroupSharedLimit(65536)]
[numthreads(64, 1, 1)]
void main(uint GI : SV_GroupIndex) {
  for (uint J = GI; J < 16384; J += 64)
    Big[J] = J;
  GroupMemoryBarrierWithGroupSync();
  uint Sum = 0;
  for (uint K = 0; K < 256; ++K)
    Sum += Big[16383 - 256 * GI - K];
  Out[GI] = Sum;
}

//--- heap.yaml
bindings:
  - space: 0
    register: 0
    entries:
      - index: 0
        size: 256
