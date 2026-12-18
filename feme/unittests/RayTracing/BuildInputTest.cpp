//===- BuildInputTest.cpp - Ray-tracing build input tests -----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "RayTracingTestUtils.h"

using namespace feme::raytracing;
using namespace feme::raytracing::test;

namespace {

template <typename T, size_t N>
std::vector<uint8_t> packBytes(const std::array<T, N> &Values) {
  std::vector<uint8_t> Out(sizeof(T) * N);
  std::memcpy(Out.data(), Values.data(), Out.size());
  return Out;
}

void expectVertex(VertexFormat Format, const std::vector<uint8_t> &Bytes,
                  std::array<float, 3> Expected) {
  ASSERT_EQ(Bytes.size(), getVertexFormatSize(Format));
  std::array<float, 3> V = decodeVertex(Format, Bytes.data());
  for (int I = 0; I < 3; ++I)
    EXPECT_FLOAT_EQ(V[I], Expected[I])
        << "format " << unsigned(Format) << " component " << I;
}

TEST(BuildInputTest, DecodesEveryVertexFormat) {
  expectVertex(VertexFormat::R32G32Float,
               packBytes(std::array<float, 2>{1.5f, -2.25f}),
               {1.5f, -2.25f, 0});
  expectVertex(VertexFormat::R32G32B32Float,
               packBytes(std::array<float, 3>{1.5f, -2.25f, 1e6f}),
               {1.5f, -2.25f, 1e6f});
  // Half: 1.0 = 0x3C00, -2.0 = 0xC000, 0.5 = 0x3800, denormal 2^-24 = 0x0001.
  expectVertex(VertexFormat::R16G16Float,
               packBytes(std::array<uint16_t, 2>{0x3C00, 0xC000}), {1, -2, 0});
  expectVertex(VertexFormat::R16G16B16A16Float,
               packBytes(std::array<uint16_t, 4>{0x3800, 0x0001, 0x7BFF, 0}),
               {0.5f, 5.9604645e-8f, 65504.0f});
  expectVertex(VertexFormat::R16G16SNorm,
               packBytes(std::array<int16_t, 2>{32767, -32768}), {1, -1, 0});
  expectVertex(VertexFormat::R16G16B16A16SNorm,
               packBytes(std::array<int16_t, 4>{-32767, 0, 16384, 5}),
               {-1, 0, 16384.0f / 32767.0f});
  expectVertex(VertexFormat::R16G16B16A16UNorm,
               packBytes(std::array<uint16_t, 4>{65535, 0, 32768, 7}),
               {1, 0, 32768.0f / 65535.0f});
  expectVertex(VertexFormat::R16G16UNorm,
               packBytes(std::array<uint16_t, 2>{0, 65535}), {0, 1, 0});
  uint32_t Packed = 1023u | (0u << 10) | (512u << 20) | (3u << 30);
  expectVertex(VertexFormat::R10G10B10A2UNorm,
               packBytes(std::array<uint32_t, 1>{Packed}),
               {1, 0, 512.0f / 1023.0f});
  expectVertex(VertexFormat::R8G8B8A8UNorm,
               packBytes(std::array<uint8_t, 4>{255, 0, 51, 9}),
               {1, 0, 51.0f / 255.0f});
  expectVertex(VertexFormat::R8G8UNorm,
               packBytes(std::array<uint8_t, 2>{0, 255}), {0, 1, 0});
  expectVertex(VertexFormat::R8G8B8A8SNorm,
               packBytes(std::array<int8_t, 4>{-128, 127, 64, -1}),
               {-1, 1, 64.0f / 127.0f});
  expectVertex(VertexFormat::R8G8SNorm,
               packBytes(std::array<int8_t, 2>{-127, 0}), {-1, 0, 0});
}

TEST(BuildInputTest, HalfFloatSpecialValuesDecode) {
  std::array<float, 3> V = decodeVertex(
      VertexFormat::R16G16B16A16Float,
      packBytes(std::array<uint16_t, 4>{0x7E00, 0x7C00, 0xFC00, 0}).data());
  EXPECT_TRUE(std::isnan(V[0]));
  EXPECT_TRUE(std::isinf(V[1]) && V[1] > 0);
  EXPECT_TRUE(std::isinf(V[2]) && V[2] < 0);
}

TEST(BuildInputTest, InstanceDescPacking) {
  InstanceDesc D = makeInstanceDesc(identity3x4(), 0xABCDEF, 0x5A, 0x123456,
                                    InstanceForceOpaque, 0x1000);
  EXPECT_EQ(D.getInstanceId(), 0xABCDEFu);
  EXPECT_EQ(D.getMask(), 0x5Au);
  EXPECT_EQ(D.getSbtOffset(), 0x123456u);
  EXPECT_EQ(D.getFlags(), uint32_t(InstanceForceOpaque));
  EXPECT_EQ(D.AccelerationStructure, 0x1000u);
  // Bytes 48..51: InstanceID in the low 24 bits, mask in the high 8.
  uint8_t Raw[64];
  std::memcpy(Raw, &D, 64);
  EXPECT_EQ(Raw[48], 0xEF);
  EXPECT_EQ(Raw[51], 0x5A);
  EXPECT_EQ(Raw[55], uint8_t(InstanceForceOpaque));
}

TEST(BuildInputTest, ValidationRejectsBadShapes) {
  std::vector<float> Tri = {0, 0, 0, 1, 0, 0, 0, 1, 0};
  std::vector<float> Box = {0, 0, 0, 1, 1, 1};
  GeometryDesc Geoms[] = {triangleGeometry(Tri), aabbGeometry(Box)};

  BuildInputs In;
  In.Geometries = llvm::ArrayRef(Geoms, 1);
  EXPECT_THAT_ERROR(validateBuildInputs(In), llvm::Succeeded());

  // Mixed geometry types.
  In.Geometries = Geoms;
  EXPECT_THAT_ERROR(validateBuildInputs(In), llvm::Failed());

  // Unknown build flag.
  In.Geometries = llvm::ArrayRef(Geoms, 1);
  In.Flags = 0x80000000u;
  EXPECT_THAT_ERROR(validateBuildInputs(In), llvm::Failed());
  In.Flags = 0;

  // Unknown geometry flag.
  GeometryDesc Bad = triangleGeometry(Tri, 0x10);
  In.Geometries = llvm::ArrayRef(&Bad, 1);
  EXPECT_THAT_ERROR(validateBuildInputs(In), llvm::Failed());

  // Bad enum values.
  Bad = triangleGeometry(Tri);
  Bad.Triangles.Format = VertexFormat(99);
  EXPECT_THAT_ERROR(validateBuildInputs(In), llvm::Failed());
  Bad = triangleGeometry(Tri);
  Bad.Triangles.Indices = IndexFormat(7);
  EXPECT_THAT_ERROR(validateBuildInputs(In), llvm::Failed());

  // Primitive counts over the limit.
  Bad = triangleGeometry(Tri);
  Bad.Triangles.TriangleCount = MaxPrimitiveCount + 1;
  EXPECT_THAT_ERROR(validateBuildInputs(In), llvm::Failed());

  // A top level with geometries, or too many instances.
  BuildInputs Top;
  Top.Kind = StructureKind::TopLevel;
  Top.Geometries = llvm::ArrayRef(Geoms, 1);
  EXPECT_THAT_ERROR(validateBuildInputs(Top), llvm::Failed());
  Top.Geometries = {};
  Top.Instances.Count = MaxInstanceCount + 1;
  EXPECT_THAT_ERROR(validateBuildInputs(Top), llvm::Failed());
  Top.Instances.Count = 3;
  EXPECT_THAT_ERROR(validateBuildInputs(Top), llvm::Succeeded());

  BuildInputs BadKind;
  BadKind.Kind = StructureKind(5);
  EXPECT_THAT_ERROR(validateBuildInputs(BadKind), llvm::Failed());
}

} // namespace
