// clang-format off
// REQUIRES: dxc-sm610
// RUN: split-file %s %t
// RUN: %dxc_sm610 -T cs_6_10 -E main -Fo %t/shader.dxil %t/shader.hlsl
// RUN: feme-run --wave-size=4 --groups=1,1,1 --heap=%t/heap.yaml %t/shader.dxil | FileCheck %s --check-prefix=W4
// RUN: feme-run --wave-size=8 --groups=1,1,1 --heap=%t/heap.yaml %t/shader.dxil | FileCheck %s --check-prefix=W8
// RUN: feme-run --wave-size=16 --groups=1,1,1 --heap=%t/heap.yaml %t/shader.dxil | FileCheck %s --check-prefix=W16
// RUN: feme-run --wave-size=32 --groups=1,1,1 --heap=%t/heap.yaml %t/shader.dxil | FileCheck %s --check-prefix=W32
// clang-format on

// Executes the SM 6.10 GetGroupWaveIndex/GetGroupWaveCount (312/313) and
// DebugBreak/IsDebuggingEnabled (343/344) ops (see "W8 Shader Model 6.9/6.10"
// in feme/docs/WARPRoadmap.md) in a 5 x 4 group of 20 threads, which no
// tested wave size divides evenly. Thread GI writes:
//  - dword GI: GetGroupWaveIndex() + 100 * GetGroupWaveCount(), i.e.
//    GI / W + 100 * ceil(20 / W);
//  - dword 20 + GI: 1 when its wave's first lane holds flattened index
//    GetGroupWaveIndex() * WaveGetLaneCount() and every lane of the wave
//    agrees on the index -- the waves hold consecutive flattened indices;
//  - dword 40 + GI: 9, since no debugger is attached (IsDebuggingEnabled is
//    false and DebugBreak does nothing, as stock WARP's default conditional
//    break mode does then).

// W4:  binding[0:0][0]: 500 500 500 500 501 501 501 501 502 502 502 502 503 503 503 503 504 504 504 504 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 9 9 9 9 9 9 9 9 9 9 9 9 9 9 9 9 9 9 9 9{{$}}
// W8:  binding[0:0][0]: 300 300 300 300 300 300 300 300 301 301 301 301 301 301 301 301 302 302 302 302 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 9 9 9 9 9 9 9 9 9 9 9 9 9 9 9 9 9 9 9 9{{$}}
// W16: binding[0:0][0]: 200 200 200 200 200 200 200 200 200 200 200 200 200 200 200 200 201 201 201 201 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 9 9 9 9 9 9 9 9 9 9 9 9 9 9 9 9 9 9 9 9{{$}}
// W32: binding[0:0][0]: 100 100 100 100 100 100 100 100 100 100 100 100 100 100 100 100 100 100 100 100 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 9 9 9 9 9 9 9 9 9 9 9 9 9 9 9 9 9 9 9 9{{$}}

//--- shader.hlsl
RWStructuredBuffer<uint> Out : register(u0);

[numthreads(5, 4, 1)]
void main(uint GI : SV_GroupIndex) {
  uint Index = GetGroupWaveIndex();
  Out[GI] = Index + 100 * GetGroupWaveCount();
  Out[20 + GI] = WaveReadLaneFirst(GI) == Index * WaveGetLaneCount() &&
                 WaveActiveAllEqual(Index);
  DebugBreak();
  Out[40 + GI] = dx::IsDebuggingEnabled() ? 7 : 9;
}

//--- heap.yaml
bindings:
  - space: 0
    register: 0
    entries:
      - index: 0
        size: 240
