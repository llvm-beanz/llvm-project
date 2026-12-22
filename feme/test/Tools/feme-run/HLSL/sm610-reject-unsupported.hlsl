// clang-format off
// REQUIRES: dxc-sm610
// RUN: split-file %s %t
// RUN: %dxc_sm610 -T cs_6_10 -E main -Fo %t/shader.dxil %t/shader.hlsl
// RUN: not feme-run --heap=%t/heap.yaml %t/shader.dxil 2>&1 | FileCheck %s
// clang-format on

// SM 6.10 ops FeMe does not implement yet -- here the linear-algebra ops
// (DX-B in "W8 Shader Model 6.9/6.10" of feme/docs/WARPRoadmap.md) -- stay
// unraised and reach the FeMe CPU target's unsupported-operation check,
// which rejects the shader instead of miscompiling it.

// CHECK: unsupported raised operation: 'dx.op.linAlgFillMatrix.{{.*}}' was not raised to idiomatic LLVM IR before reaching the FeMe CPU target

//--- shader.hlsl
RWByteAddressBuffer Out : register(u0);

[numthreads(1, 1, 1)]
void main() {
  __builtin_LinAlgMatrix [[__LinAlgMatrix_Attributes(4, 5, 4, 1, 2)]] Mat;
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
