// clang-format off
// REQUIRES: dxc-sm610
// RUN: split-file %s %t
// RUN: %dxc_sm610 -T cs_6_10 -HV 202x -enable-16bit-types -E main -Fo %t/wave.dxil %t/wave.hlsl
// RUN: %dxc_sm610 -T cs_6_10 -HV 202x -enable-16bit-types -E main -Fo %t/group.dxil %t/group.hlsl
// RUN: %feme-wave-size-sweep --feme-run=feme-run --filecheck=FileCheck \
// RUN:     --check-file=%s --wave-sizes=4 -- --groups=2,2,1 \
// RUN:     --heap=%t/heap.yaml %t/wave.dxil
// RUN: %feme-wave-size-sweep --feme-run=feme-run --filecheck=FileCheck \
// RUN:     --check-file=%s --wave-sizes=4,8 -- --groups=1,1,1 \
// RUN:     --heap=%t/heap.yaml %t/group.dxil
// clang-format on

// Runs the two-layer XOR network of the linalg-examples repository end to
// end (see "W8 Shader Model 6.9/6.10" in feme/docs/WARPRoadmap.md): once as
// 4 x 4 wave-scope tiles (MultiplyAccumulate over K tiles, one wave per
// output tile) and once as whole 8 x 8 threadgroup-scope matrices. The
// shaders are the examples' with the UAV moved to u3, because feme-run binds
// by register number. All matrices are f16 with stride 16. The sweeps stop at
// the widest wave with no padding lanes: like stock WARP, a wider wave also
// stores its padding columns (8 to W - 1 of each row), which land on the
// next row of this tightly packed output.
//
// Inputs rows 0-3 are (x, y, 0, 1) for the four XOR cases; rows 4-7 are
// zero. The hidden layer is h0 = sigmoid(20x + 20y - 10) and
// h1 = sigmoid(20x + 20y - 30); the output column 0 is
// sigmoid(20 h0 - 20 h1 - 10) and the other columns sigmoid(0). In f16:
//  - sigmoid(+-10) rounds to 1.0 (0x3C00) or 762 * 2^-24 (0x02FA);
//  - sigmoid(0) is 0.5 (0x3800).
// So rows 0-7 of column 0 are 0x02FA, 0x3C00, 0x3C00 and then 0x02FA (the
// zero rows see h0 = h1 = 0.5), and every other element is 0x3800. Each
// dword packs two columns: 0x380002FA = 939524858, 0x38003C00 = 939539456
// and 0x38003800 = 939538432.

// CHECK: binding[0:3][0]: 939524858 939538432 939538432 939538432 939539456 939538432 939538432 939538432 939539456 939538432 939538432 939538432 939524858 939538432 939538432 939538432 939524858 939538432 939538432 939538432 939524858 939538432 939538432 939538432 939524858 939538432 939538432 939538432 939524858 939538432 939538432 939538432{{$}}

//--- wave.hlsl
#include <dx/linalg.h>

using namespace dx::linalg;

ByteAddressBuffer Inputs : register(t0);
ByteAddressBuffer HiddenWeights : register(t1);
ByteAddressBuffer OutputWeights : register(t2);
RWByteAddressBuffer Outputs : register(u3);

static const uint MatrixDimension = 8;
static const uint TileSize = 4;
static const uint MatrixStride = MatrixDimension * sizeof(half);

using InputTile =
    Matrix<ComponentType::F16, TileSize, TileSize, MatrixUse::A, MatrixScope::Wave>;
using WeightTile =
    Matrix<ComponentType::F16, TileSize, TileSize, MatrixUse::B, MatrixScope::Wave>;
using ActivationTile =
    Matrix<ComponentType::F16, TileSize, TileSize, MatrixUse::A, MatrixScope::Wave>;
using AccumulatorTile =
    Matrix<ComponentType::F16, TileSize, TileSize, MatrixUse::Accumulator, MatrixScope::Wave>;

float Sigmoid(float value)
{
    return 1.0f / (1.0f + exp(-value));
}

[numthreads(4, 1, 1)]
void main(uint2 tile : SV_GroupID)
{
    AccumulatorTile output = AccumulatorTile::Splat(0.0h);

    for (uint hiddenColumn = 0; hiddenColumn < MatrixDimension;
         hiddenColumn += TileSize)
    {
        AccumulatorTile hidden = AccumulatorTile::Splat(0.0h);

        for (uint inputColumn = 0; inputColumn < MatrixDimension;
             inputColumn += TileSize)
        {
            uint inputOffset =
                ((tile.y * TileSize) * MatrixDimension + inputColumn) * sizeof(half);
            uint hiddenWeightOffset =
                (inputColumn * MatrixDimension + hiddenColumn) * sizeof(half);

            InputTile inputTile = InputTile::Load(
                Inputs, inputOffset, MatrixStride, MatrixLayout::RowMajor);
            WeightTile hiddenWeightTile = WeightTile::Load(
                HiddenWeights, hiddenWeightOffset, MatrixStride,
                MatrixLayout::RowMajor);
            hidden.MultiplyAccumulate(inputTile, hiddenWeightTile);
        }

        for (uint element = 0; element < hidden.Length(); ++element)
            hidden.Set(element, (half)Sigmoid(hidden.Get(element)));

        ActivationTile activations =
            hidden.Cast<ComponentType::F16, MatrixUse::A>();
        uint outputWeightOffset =
            (hiddenColumn * MatrixDimension + tile.x * TileSize) * sizeof(half);
        WeightTile outputWeightTile = WeightTile::Load(
            OutputWeights, outputWeightOffset, MatrixStride,
            MatrixLayout::RowMajor);
        output.MultiplyAccumulate(activations, outputWeightTile);
    }

    for (uint element = 0; element < output.Length(); ++element)
    {
        uint2 coordinate = output.GetCoordinate(element);
        uint outputColumn = tile.x * TileSize + coordinate.y;
        float bias = outputColumn == 0 ? -10.0f : 0.0f;
        output.Set(element, (half)Sigmoid(output.Get(element) + bias));
    }

    uint outputOffset =
        ((tile.y * TileSize) * MatrixDimension + tile.x * TileSize) * sizeof(half);
    output.Store(Outputs, outputOffset, MatrixStride, MatrixLayout::RowMajor);
}

//--- group.hlsl
#include <dx/linalg.h>

using namespace dx::linalg;

ByteAddressBuffer Inputs : register(t0);
ByteAddressBuffer HiddenWeights : register(t1);
ByteAddressBuffer OutputWeights : register(t2);
RWByteAddressBuffer Outputs : register(u3);

using InputMatrix =
    Matrix<ComponentType::F16, 8, 8, MatrixUse::A, MatrixScope::ThreadGroup>;
using HiddenWeightMatrix =
    Matrix<ComponentType::F16, 8, 8, MatrixUse::B, MatrixScope::ThreadGroup>;
using HiddenActivationMatrix =
    Matrix<ComponentType::F16, 8, 8, MatrixUse::A, MatrixScope::ThreadGroup>;
using OutputWeightMatrix =
    Matrix<ComponentType::F16, 8, 8, MatrixUse::B, MatrixScope::ThreadGroup>;
using AccumulatorMatrix =
    Matrix<ComponentType::F16, 8, 8, MatrixUse::Accumulator, MatrixScope::ThreadGroup>;

float Sigmoid(float value)
{
    return 1.0f / (1.0f + exp(-value));
}

[numthreads(32, 1, 1)]
void main()
{
    InputMatrix inputs = InputMatrix::Load(
        Inputs, 0, 16, MatrixLayout::RowMajor);
    HiddenWeightMatrix hiddenWeights = HiddenWeightMatrix::Load(
        HiddenWeights, 0, 16, MatrixLayout::RowMajor);
    AccumulatorMatrix hidden = Multiply(inputs, hiddenWeights);

    for (uint element = 0; element < hidden.Length(); ++element)
        hidden.Set(element, (half)Sigmoid(hidden.Get(element)));

    HiddenActivationMatrix activations =
        hidden.Cast<ComponentType::F16, MatrixUse::A>();
    OutputWeightMatrix outputWeights = OutputWeightMatrix::Load(
        OutputWeights, 0, 16, MatrixLayout::RowMajor);
    AccumulatorMatrix logits = Multiply(activations, outputWeights);

    for (uint element = 0; element < logits.Length(); ++element)
    {
        uint2 coordinate = logits.GetCoordinate(element);
        float bias = coordinate.y == 0 ? -10.0f : 0.0f;
        logits.Set(element, (half)Sigmoid(logits.Get(element) + bias));
    }

    logits.Store(Outputs, 0, 16, MatrixLayout::RowMajor);
}

//--- heap.yaml
bindings:
  - space: 0
    register: 0
    entries:
      - index: 0
        size: 128
        data: [0, 1006632960, 0, 0, 1006632960, 1006632960, 0, 0, 15360, 1006632960, 0, 0, 1006648320, 1006632960, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]
  - space: 0
    register: 1
    entries:
      - index: 0
        size: 128
        data: [1291865344, 0, 0, 0, 1291865344, 0, 0, 0, 0, 0, 0, 0, 3481323776, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]
  - space: 0
    register: 2
    entries:
      - index: 0
        size: 128
        data: [19712, 0, 0, 0, 52480, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]
  - space: 0
    register: 3
    entries:
      - index: 0
        size: 128
