// clang-format off
// REQUIRES: dxc-sm610
// RUN: split-file %s %t
// RUN: %dxc_sm610 -T cs_6_10 -HV 202x -E main -Fo %t/shader.dxil %t/shader.hlsl
// RUN: %feme-wave-size-sweep --feme-run=feme-run --filecheck=FileCheck \
// RUN:     --check-file=%s --wave-sizes=4,8 -- --groups=1,1,1 \
// RUN:     --heap=%t/heap.yaml %t/shader.dxil
// clang-format on

// Executes the SM 6.10 wave-scope LinAlg matrix ops on 32-bit integers (see
// "W8 Shader Model 6.9/6.10" in feme/docs/WARPRoadmap.md). A is the 8 x 8
// matrix A[i][j] = 4i + j - 10, loaded row-major; B is the 8 x 8 matrix
// B[k][n] = (k + 1) * (n % 3) - n, loaded column-major. The output holds:
//  - dwords 0-63: A * B - 3 (MatrixMultiplyAccumulate onto FillMatrix),
//    stored row-major;
//  - dwords 64-127: A * B (MatrixMultiply), stored column-major;
//  - dwords 128-191: A + 7 (MatrixAccumulate of the use-A matrix onto an
//    accumulator fill, which lays its elements out differently);
//  - dwords 192-255: the f32 transpose of A (CopyConvertMatrix to use B);
//  - dwords 256-319: 100 * row + column, written through MatrixSetElement
//    at each element's MatrixGetCoordinate;
//  - dword 320: the number of elements with in-range coordinates, summed
//    over the wave (64 whatever the wave size);
//  - dword 321: the sum of A * B - 3 read back through MatrixGetElement.
// Every wave of a 32-thread group runs the wave-scope ops redundantly and
// stores identical results, so the output does not depend on the wave size.
// The sweep stops at 8: like stock WARP's, a wave wider than a matrix
// dimension leaves padding lanes whose stores land outside the matrix.

// CHECK: binding[0:1][0]: 4294967293 4294967153 4294967013 153 13 4294967169 309 169 4294967293 4294967265 4294967237 57 29 1 117 89 4294967293 81 165 4294967257 45 129 4294967221 9 4294967293 193 389 4294967161 61 257 4294967029 4294967225 4294967293 305 613 4294967065 77 385 4294966837 4294967145 4294967293 417 837 4294966969 93 513 4294966645 4294967065 4294967293 529 1061 4294966873 109 641 4294966453 4294966985 4294967293 641 1285 4294966777 125 769 4294966261 4294966905 0 0 0 0 0 0 0 0 4294967156 4294967268 84 196 308 420 532 644 4294967016 4294967240 168 392 616 840 1064 1288 156 60 4294967260 4294967164 4294967068 4294966972 4294966876 4294966780 16 32 48 64 80 96 112 128 4294967172 4 132 260 388 516 644 772 312 120 4294967224 4294967032 4294966840 4294966648 4294966456 4294966264 172 92 12 4294967228 4294967148 4294967068 4294966988 4294966908 4294967293 4294967294 4294967295 0 1 2 3 4 1 2 3 4 5 6 7 8 5 6 7 8 9 10 11 12 9 10 11 12 13 14 15 16 13 14 15 16 17 18 19 20 17 18 19 20 21 22 23 24 21 22 23 24 25 26 27 28 25 26 27 28 29 30 31 32 3240099840 3233808384 3221225472 1073741824 1086324736 1092616192 1096810496 1099956224 3239051264 3231711232 3212836864 1077936128 1088421888 1093664768 1097859072 1100480512 3238002688 3229614080 0 1082130432 1090519040 1094713344 1098907648 1101004800 3235905536 3225419776 1065353216 1084227584 1091567616 1095761920 1099431936 1101529088 3233808384 3221225472 1073741824 1086324736 1092616192 1096810496 1099956224 1102053376 3231711232 3212836864 1077936128 1088421888 1093664768 1097859072 1100480512 1102577664 3229614080 0 1082130432 1090519040 1094713344 1098907648 1101004800 1103101952 3225419776 1065353216 1084227584 1091567616 1095761920 1099431936 1101529088 1103626240 0 1 2 3 4 5 6 7 100 101 102 103 104 105 106 107 200 201 202 203 204 205 206 207 300 301 302 303 304 305 306 307 400 401 402 403 404 405 406 407 500 501 502 503 504 505 506 507 600 601 602 603 604 605 606 607 700 701 702 703 704 705 706 707 64 3840{{$}}

//--- shader.hlsl
#include <dx/linalg.h>
using namespace dx::linalg;

ByteAddressBuffer In : register(t0);
RWByteAddressBuffer Out : register(u1);

using AT = Matrix<ComponentType::I32, 8, 8, MatrixUse::A, MatrixScope::Wave>;
using BT = Matrix<ComponentType::I32, 8, 8, MatrixUse::B, MatrixScope::Wave>;
using CT =
    Matrix<ComponentType::I32, 8, 8, MatrixUse::Accumulator, MatrixScope::Wave>;
using FT = Matrix<ComponentType::F32, 8, 8, MatrixUse::B, MatrixScope::Wave>;

[numthreads(32, 1, 1)]
void main(uint GI : SV_GroupIndex) {
  AT A = AT::Load(In, 0, 32, MatrixLayout::RowMajor);
  BT B = BT::Load(In, 256, 32, MatrixLayout::ColMajor);
  CT C = CT::Splat(-3);
  C.MultiplyAccumulate(A, B);
  C.Store(Out, 0, 32, MatrixLayout::RowMajor);
  CT D = Multiply(A, B);
  D.Store(Out, 256, 32, MatrixLayout::ColMajor);
  CT E = CT::Splat(7u);
  E.Accumulate(A);
  E.Store(Out, 512, 32, MatrixLayout::RowMajor);
  FT F = A.Cast<ComponentType::F32, MatrixUse::B, true>();
  F.Store(Out, 768, 32, MatrixLayout::RowMajor);
  CT G = CT::Splat(0);
  uint Valid = 0;
  int Sum = 0;
  for (uint I = 0; I < G.Length(); ++I) {
    uint2 Co = G.GetCoordinate(I);
    if (Co.x < 8 && Co.y < 8) {
      ++Valid;
      Sum += C.Get(I);
    }
    G.Set(I, Co.x * 100 + Co.y);
  }
  G.Store(Out, 1024, 32, MatrixLayout::RowMajor);
  uint TotalValid = WaveActiveSum(Valid);
  int TotalSum = WaveActiveSum(Sum);
  if (WaveIsFirstLane()) {
    Out.Store(1280, TotalValid);
    Out.Store(1284, TotalSum);
  }
}

//--- heap.yaml
bindings:
  - space: 0
    register: 0
    entries:
      - index: 0
        size: 512
        data: [4294967286, 4294967287, 4294967288, 4294967289, 4294967290, 4294967291, 4294967292, 4294967293, 4294967290, 4294967291, 4294967292, 4294967293, 4294967294, 4294967295, 0, 1, 4294967294, 4294967295, 0, 1, 2, 3, 4, 5, 2, 3, 4, 5, 6, 7, 8, 9, 6, 7, 8, 9, 10, 11, 12, 13, 10, 11, 12, 13, 14, 15, 16, 17, 14, 15, 16, 17, 18, 19, 20, 21, 18, 19, 20, 21, 22, 23, 24, 25, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 0, 2, 4, 6, 8, 10, 12, 14, 4294967293, 4294967293, 4294967293, 4294967293, 4294967293, 4294967293, 4294967293, 4294967293, 4294967293, 4294967294, 4294967295, 0, 1, 2, 3, 4, 4294967293, 4294967295, 1, 3, 5, 7, 9, 11, 4294967290, 4294967290, 4294967290, 4294967290, 4294967290, 4294967290, 4294967290, 4294967290, 4294967290, 4294967291, 4294967292, 4294967293, 4294967294, 4294967295, 0, 1]
  - space: 0
    register: 1
    entries:
      - index: 0
        size: 1288