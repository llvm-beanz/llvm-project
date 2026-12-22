// clang-format off
// REQUIRES: dxc-sm610
// RUN: split-file %s %t
// RUN: %dxc_sm610 -T cs_6_10 -HV 202x -enable-16bit-types -E main -Fo %t/tiled.dxil %t/tiled.hlsl
// RUN: %dxc_sm610 -T cs_6_10 -HV 202x -enable-16bit-types -E main -Fo %t/wave.dxil %t/wave.hlsl
// RUN: %dxc_sm610 -T cs_6_10 -HV 202x -enable-16bit-types -E main -Fo %t/group.dxil %t/group.hlsl
// RUN: %python %t/gemm.py heap f32 %t/f32.yaml
// RUN: %python %t/gemm.py heap f16 %t/f16.yaml
// RUN: %python %t/gemm.py heap f16 %t/f16-beta0.yaml 0
// RUN: feme-run --wave-size=4 --groups=2,2,1 --heap=%t/f32.yaml %t/tiled.dxil | %python %t/gemm.py check
// RUN: feme-run --wave-size=16 --groups=2,2,1 --heap=%t/f32.yaml %t/tiled.dxil | %python %t/gemm.py check
// RUN: feme-run --wave-size=16 --groups=2,2,1 --heap=%t/f16.yaml %t/wave.dxil | %python %t/gemm.py check
// RUN: feme-run --wave-size=4 --groups=2,2,1 --heap=%t/f16-beta0.yaml %t/wave.dxil | %python %t/gemm.py check 0
// RUN: feme-run --wave-size=8 --groups=2,2,1 --heap=%t/f16-beta0.yaml %t/wave.dxil | %python %t/gemm.py check 0
// RUN: feme-run --wave-size=4 --groups=1,1,1 --heap=%t/f16-beta0.yaml %t/group.dxil | %python %t/gemm.py check 0
// RUN: feme-run --wave-size=8 --groups=1,1,1 --heap=%t/f16-beta0.yaml %t/group.dxil | %python %t/gemm.py check 0
// clang-format on

// Runs the three standalone GEMM shaders of the linalg-examples repository
// (C = alpha * A * B + beta * C, see "W8 Shader Model 6.9/6.10" in
// feme/docs/WARPRoadmap.md): gemm.hlsl with groupshared 16 x 16 tiles,
// linalg-wave.hlsl with 16 x 16 wave-scope linalg::Matrix tiles and
// linalg-threadgroup.hlsl with whole threadgroup-scope matrices. The shaders
// are the examples' with M = N = K = 32 instead of 1024 and explicit
// registers t0, t1 and u2, because feme-run binds by register number.
//
// gemm.py writes A[i][k] = (3i + k) % 7 - 3, B[k][j] = (k + 2j) % 5 - 2 and
// C[i][j] = (i - j) / 2 as f32 (gemm.hlsl) or f16 A and B (the linalg
// shaders), with alpha = 2 and beta = -0.5 in the root constants. Every
// input, product and partial sum is exact in f16 and f32, so all 1024
// results must equal the analytic values bit for bit.
//
// The linalg shaders read C, then write it, from every wave: a wave-scope
// tile belongs to each wave of its 16-thread group, and, as in stock WARP,
// every wave computes the whole threadgroup-scope matrix. Only one wave per
// group (linalg-wave.hlsl at wave size 16) gives the beta term its single
// read; with more waves a later wave reads what an earlier one stored. Those
// runs use beta = 0, which makes every wave's result the same.

//--- tiled.hlsl
cbuffer GemmConstants : register(b0)
{
    float alpha;
    float beta;
}

StructuredBuffer<float> MatrixA : register(t0);
StructuredBuffer<float> MatrixB : register(t1);
RWStructuredBuffer<float> MatrixC : register(u2);

#define M 32
#define N 32
#define K 32

#define TILE_SIZE 16
groupshared float tileA[TILE_SIZE][TILE_SIZE];
groupshared float tileB[TILE_SIZE][TILE_SIZE];

[numthreads(TILE_SIZE, TILE_SIZE, 1)]
void main(uint3 groupThreadID : SV_GroupThreadID,
           uint3 dispatchThreadID : SV_DispatchThreadID)
{
    uint row = dispatchThreadID.y;
    uint col = dispatchThreadID.x;

    float sum = 0.0f;

    uint numTiles = (K + TILE_SIZE - 1) / TILE_SIZE;

    for (uint tileIdx = 0; tileIdx < numTiles; tileIdx++)
    {
        uint aRow = row;
        uint aCol = tileIdx * TILE_SIZE + groupThreadID.x;

        if (aRow < M && aCol < K)
        {
            tileA[groupThreadID.y][groupThreadID.x] = MatrixA[aRow * K + aCol];
        }
        else
        {
            tileA[groupThreadID.y][groupThreadID.x] = 0.0f;
        }

        uint bRow = tileIdx * TILE_SIZE + groupThreadID.y;
        uint bCol = col;

        if (bRow < K && bCol < N)
        {
            tileB[groupThreadID.y][groupThreadID.x] = MatrixB[bRow * N + bCol];
        }
        else
        {
            tileB[groupThreadID.y][groupThreadID.x] = 0.0f;
        }

        GroupMemoryBarrierWithGroupSync();

        for (uint k = 0; k < TILE_SIZE; k++)
        {
            sum += tileA[groupThreadID.y][k] * tileB[k][groupThreadID.x];
        }

        GroupMemoryBarrierWithGroupSync();
    }

    if (row < M && col < N)
    {
        uint cIndex = row * N + col;
        float existingC = MatrixC[cIndex];
        MatrixC[cIndex] = alpha * sum + beta * existingC;
    }
}

//--- wave.hlsl
#include <dx/linalg.h>

using namespace dx::linalg;

cbuffer GemmConstants : register(b0)
{
    float alpha;
    float beta;
}

ByteAddressBuffer MatrixA : register(t0);
ByteAddressBuffer MatrixB : register(t1);
RWByteAddressBuffer MatrixC : register(u2);

#define M 32
#define N 32
#define K 32
#define TILE_SIZE 16

[numthreads(TILE_SIZE, 1, 1)]
void main(uint3 group_id : SV_GroupID)
{
    using MatrixATy = Matrix<ComponentType::F16, TILE_SIZE, TILE_SIZE, MatrixUse::A, MatrixScope::Wave>;
    using MatrixBTy = Matrix<ComponentType::F16, TILE_SIZE, TILE_SIZE, MatrixUse::B, MatrixScope::Wave>;
    using MatrixResultTy = Matrix<ComponentType::F32, TILE_SIZE, TILE_SIZE, MatrixUse::Accumulator, MatrixScope::Wave>;

    uint tile_row = group_id.y;
    uint tile_col = group_id.x;

    MatrixResultTy c_tile = MatrixResultTy::Splat(0.0f);

    for (uint k = 0; k < K; k += TILE_SIZE)
    {
        uint a_offset = ((tile_row * TILE_SIZE) * K + k) * sizeof(half);
        uint b_offset = (k * N + (tile_col * TILE_SIZE)) * sizeof(half);

        MatrixATy a_k_tile = MatrixATy::Load(
            MatrixA, a_offset, K * sizeof(half), MatrixLayout::RowMajor);

        MatrixBTy b_k_tile = MatrixBTy::Load(
            MatrixB, b_offset, N * sizeof(half), MatrixLayout::RowMajor);

        c_tile.MultiplyAccumulate(a_k_tile, b_k_tile);
    }

    uint c_offset = ((tile_row * TILE_SIZE) * N + (tile_col * TILE_SIZE)) * sizeof(float);

    MatrixResultTy c_existing = MatrixResultTy::Load(MatrixC, c_offset, N * sizeof(float), MatrixLayout::RowMajor);

    for (uint i = 0; i < c_tile.Length(); i++) {
        float ab_val = c_tile.Get(i);
        float c_val = c_existing.Get(i);
        float result = alpha * ab_val + beta * c_val;
        c_tile.Set(i, result);
    }

    c_tile.Store(MatrixC, c_offset, N * sizeof(float), MatrixLayout::RowMajor);
}

//--- group.hlsl
#include <dx/linalg.h>

using namespace dx::linalg;

cbuffer GemmConstants : register(b0)
{
    float alpha;
    float beta;
}

ByteAddressBuffer MatrixA : register(t0);
ByteAddressBuffer MatrixB : register(t1);
RWByteAddressBuffer MatrixC : register(u2);

#define M 32
#define N 32
#define K 32

[numthreads(1024, 1, 1)]
void main()
{
    using MatrixATy = Matrix<ComponentType::F16, M, K, MatrixUse::A, MatrixScope::ThreadGroup>;
    using MatrixBTy = Matrix<ComponentType::F16, K, N, MatrixUse::B, MatrixScope::ThreadGroup>;
    using MatrixResultTy = Matrix<ComponentType::F32, M, N, MatrixUse::Accumulator, MatrixScope::ThreadGroup>;

    MatrixATy a_matrix = MatrixATy::Load(MatrixA, 0, K * sizeof(half), MatrixLayout::RowMajor);

    MatrixBTy b_matrix = MatrixBTy::Load(MatrixB, 0, N * sizeof(half), MatrixLayout::RowMajor);

    MatrixResultTy c_existing = MatrixResultTy::Load(MatrixC, 0, N * sizeof(float), MatrixLayout::RowMajor);

    MatrixResultTy ab_result = Multiply<ComponentType::F32>(a_matrix, b_matrix);

    for (uint i = 0; i < ab_result.Length(); i++) {
        float ab_val = ab_result.Get(i);
        float c_val = c_existing.Get(i);
        float result = alpha * ab_val + beta * c_val;
        ab_result.Set(i, result);
    }

    ab_result.Store(MatrixC, 0, N * sizeof(float), MatrixLayout::RowMajor);
}

//--- gemm.py
import struct
import sys

M = N = K = 32
ALPHA = 2.0


def a(i, k):
    return (3 * i + k) % 7 - 3


def b(k, j):
    return (k + 2 * j) % 5 - 2


def c(i, j):
    return (i - j) / 2


def words(values, fmt):
    data = b"".join(struct.pack("<" + fmt, v) for v in values)
    return list(struct.unpack("<%dI" % (len(data) // 4), data))


def binding(register, data):
    return (
        "  - space: 0\n    register: %d\n    entries:\n      - index: 0\n"
        "        size: %d\n        data: [%s]\n"
        % (register, len(data) * 4, ", ".join(map(str, data)))
    )


if sys.argv[1] == "heap":
    BETA = float(sys.argv[4]) if len(sys.argv) > 4 else -0.5
    fmt = "f" if sys.argv[2] == "f32" else "e"
    A = [a(i, k) for i in range(M) for k in range(K)]
    B = [b(k, j) for k in range(K) for j in range(N)]
    C = [c(i, j) for i in range(M) for j in range(N)]
    with open(sys.argv[3], "w") as out:
        out.write("root-constants: [%s, 0, 0]\n" % ", ".join(
            map(str, words([ALPHA, BETA], "f"))))
        out.write("bindings:\n")
        out.write(binding(0, words(A, fmt)))
        out.write(binding(1, words(B, fmt)))
        out.write(binding(2, words(C, "f")))
    sys.exit(0)

BETA = float(sys.argv[2]) if len(sys.argv) > 2 else -0.5
expected = [
    ALPHA * sum(a(i, k) * b(k, j) for k in range(K)) + BETA * c(i, j)
    for i in range(M)
    for j in range(N)
]
lines = [l for l in sys.stdin.read().splitlines() if l.startswith("binding[0:2][0]:")]
if len(lines) != 1:
    sys.exit("expected one binding[0:2][0] line, got %d" % len(lines))
got = [int(w) for w in lines[0].split(":", 2)[2].split()]
want = words(expected, "f")
if got != want:
    bad = [n for n in range(len(want)) if n >= len(got) or got[n] != want[n]]
    sys.exit("%d of %d results differ, first at %d: got %s, expected %r"
             % (len(bad), len(want), bad[0],
                got[bad[0]] if bad[0] < len(got) else None, expected[bad[0]]))
print("gemm %d results match" % len(want))
