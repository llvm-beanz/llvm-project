// clang-format off
// REQUIRES: dxc-sm610
// RUN: split-file %s %t
// RUN: %dxc_sm610 -T cs_6_10 -HV 202x -E main -Fo %t/shader.dxil %t/shader.hlsl
// RUN: %feme-wave-size-sweep --feme-run=feme-run --filecheck=FileCheck \
// RUN:     --check-file=%s --wave-sizes=4,8 -- --groups=1,1,1 \
// RUN:     --heap=%t/heap.yaml %t/shader.dxil
// clang-format on

// Out-of-bounds SM 6.10 LinAlg accesses behave like stock WARP's (see "W8
// Shader Model 6.9/6.10" in feme/docs/WARPRoadmap.md). In holds the 32
// dwords 1..32. Part (50 dwords of 999):
//  - dwords 16-49 receive the leading elements of P, an 8 x 8 i32 matrix
//    loaded with a 16-byte stride (P[i][j] = In[4i + j], or 0 past In's
//    end) and stored at byte 64 with a 32-byte stride; the elements past
//    Part's end are dropped.
// Out (228 dwords of 999):
//  - 0-63: zeros, from a load at byte offset 0xFFFFFF00 (a store at that
//    offset writes nothing);
//  - 64-127: a group-scope load from a 64-int groupshared array (3i) at
//    element 40, whose indices wrap at the array's end;
//  - 128-191: the same matrix stored column-major into another 64-int
//    groupshared array (999s) at element 50, wrapping again;
//  - 192-223: a thread-scope 4 x 8 i32 matrix loaded at byte 64 with a
//    16-byte stride (its last row partly past In's end, read as 0) times
//    GI + (1..8), per thread;
//  - 224-227: 999 plus the eight threads' vectors (GI, 1, 2, 3); the same
//    accumulation at byte 0xFFFFFFF0 is dropped.
// CHECK-DAG: binding[0:1][0]: 999 999 999 999 999 999 999 999 999 999 999 999 999 999 999 999 1 2 3 4 5 6 7 8 5 6 7 8 9 10 11 12 9 10 11 12 13 14 15 16 13 14 15 16 17 18 19 20 17 18{{$}}
// CHECK-DAG: binding[0:2][0]: 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 120 123 126 129 132 135 138 141 144 147 150 153 156 159 162 165 168 171 174 177 180 183 186 189 0 3 6 9 12 15 18 21 24 27 30 33 36 39 42 45 48 51 54 57 60 63 66 69 72 75 78 81 84 87 90 93 96 99 102 105 108 111 114 117 75 99 126 150 174 6 30 54 78 102 129 153 177 9 33 57 81 105 132 156 180 12 36 60 84 108 135 159 183 15 39 63 87 111 138 162 186 18 42 66 90 114 141 165 189 21 45 69 93 117 120 144 168 0 24 48 72 96 123 147 171 3 27 51 780 924 1068 310 944 1120 1296 432 1108 1316 1524 554 1272 1512 1752 676 1436 1708 1980 798 1600 1904 2208 920 1764 2100 2436 1042 1928 2296 2664 1164 1027 1007 1015 1023{{$}}

//--- shader.hlsl
#include <dx/linalg.h>
using namespace dx::linalg;

ByteAddressBuffer In : register(t0);
RWByteAddressBuffer Part : register(u1);
RWByteAddressBuffer Out : register(u2);
groupshared int GA[64];
groupshared int GB[64];

using CT =
    Matrix<ComponentType::I32, 8, 8, MatrixUse::Accumulator, MatrixScope::Wave>;
using GT = Matrix<ComponentType::I32, 8, 8, MatrixUse::Accumulator,
                  MatrixScope::ThreadGroup>;
using TT = Matrix<ComponentType::I32, 4, 8, MatrixUse::A, MatrixScope::Thread>;

[numthreads(8, 1, 1)]
void main(uint GI : SV_GroupIndex) {
  CT P = CT::Load(In, 0, 16, MatrixLayout::RowMajor);
  P.Store(Part, 64, 32, MatrixLayout::RowMajor);
  CT Far = CT::Load(In, 0xFFFFFF00, 32, MatrixLayout::RowMajor);
  Far.Store(Out, 0, 32, MatrixLayout::RowMajor);
  P.Store(Out, 0xFFFFFF00, 32, MatrixLayout::RowMajor);

  for (uint I = GI; I < 64; I += 8) {
    GA[I] = I * 3;
    GB[I] = 999;
  }
  GroupMemoryBarrierWithGroupSync();
  GT G = GT::Load(GA, 40, 8, MatrixLayout::RowMajor);
  G.Store(Out, 256, 32, MatrixLayout::RowMajor);
  G.Store(GB, 50, 8, MatrixLayout::ColMajor);
  GroupMemoryBarrierWithGroupSync();
  for (uint I = GI; I < 64; I += 8)
    Out.Store(512 + I * 4, asuint(GB[I]));

  TT T = TT::Load<MatrixLayout::RowMajor>(In, 64, 16);
  vector<int, 8> V = int(GI) + vector<int, 8>(1, 2, 3, 4, 5, 6, 7, 8);
  Out.Store<vector<int, 4> >(768 + GI * 16, Multiply<int>(T, V));
  InterlockedAccumulate(Out, 0xFFFFFFF0, uint4(GI, 1, 2, 3));
  InterlockedAccumulate(Out, 896, uint4(GI, 1, 2, 3));
}
//--- heap.yaml
bindings:
  - space: 0
    register: 0
    entries:
      - index: 0
        size: 128
        data: [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32]
  - space: 0
    register: 1
    entries:
      - index: 0
        size: 200
        data: [999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999]
  - space: 0
    register: 2
    entries:
      - index: 0
        size: 912
        data: [999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999, 999]
