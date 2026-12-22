// clang-format off
// REQUIRES: dxc-sm610
// RUN: split-file %s %t
// RUN: %dxc_sm610 -T cs_6_10 -E main -Fo %t/shader.dxil %t/shader.hlsl
// RUN: not feme-run --heap=%t/heap.yaml %t/shader.dxil 2>&1 | FileCheck %s
// clang-format on

// SM 6.10 linear-algebra matrices live in per-wave stack storage (see
// "Linear algebra" in feme/docs/FeMeCPUDesign.md). A shader whose matrices
// need more than FeMe's 1 MiB storage budget -- here one 1024 x 1024 f32
// wave-scope matrix -- is rejected at compile time instead of overflowing
// the stack.

// CHECK: feme-cpu-linalg-lowering: 'main': linear-algebra matrix storage exceeds 1048576 bytes

//--- shader.hlsl
RWByteAddressBuffer Out : register(u0);

[numthreads(1, 1, 1)]
void main() {
  __builtin_LinAlgMatrix [[__LinAlgMatrix_Attributes(9, 1024, 1024, 2, 1)]] Mat;
  dx::__builtin_LinAlg_FillMatrix(Mat, true, 1);
  Out.Store(0, dx::__builtin_LinAlg_MatrixLength(Mat));
}

//--- heap.yaml
bindings:
  - space: 0
    register: 0
    entries:
      - index: 0
        size: 16