// REQUIRES: system-dxc-dxil
// RUN: split-file %s %t
// RUN: %dxil_dxc /nologo /WX /T cs_6_5 /E main /Fo %t/shader.dxil %t/shader.hlsl
// RUN: %feme-wave-size-sweep --feme-run=feme-run --filecheck=FileCheck \
// RUN:     --check-file=%s --wave-sizes=4,8,16,32 -- --groups=1,1,1 \
// RUN:     --heap=%t/heap.yaml %t/shader.dxil

// A divergent do-while loop whose exit check sits in the latch and whose
// header opens a nested diamond (`if (a) { if (b) ... else ... }`) with
// side effects before that check. Each lane runs a different number of
// iterations and takes a different mix of arms. DXC emits the shape of a
// `while (Q.Proceed())` inline ray query loop with a candidate-type test
// around the commit tests, found by the W5 ray tracing corpus
// (feme/docs/WARPRoadmap.md).

// CHECK: binding[0:1][0]: 443 343 243 143{{$}}

//--- shader.hlsl
StructuredBuffer<uint> In : register(t0);
RWStructuredBuffer<uint> Out : register(u1);

[numthreads(4, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
  uint i = tid.x;
  Out[tid.x] = 0;
  do {
    if (In[i + 1] == 1) {
      if (In[i + 2] & 2)
        Out[tid.x] += In[i + 3] * 10 + 1;
      else
        Out[tid.x] += 100;
    }
    ++i;
  } while (In[i] != 0);
}

//--- heap.yaml
bindings:
  - space: 0
    register: 0
    entries:
      - index: 0
        size: 64
        data: [1, 1, 1, 1, 1, 6, 1, 6, 3, 1, 1, 6, 0, 0, 0, 0]
  - space: 0
    register: 1
    entries:
      - index: 0
        size: 16