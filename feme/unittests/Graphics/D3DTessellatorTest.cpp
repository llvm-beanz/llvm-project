//===- D3DTessellatorTest.cpp - Tests for feme::graphics::tessellateD3D ---===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Graphics/D3DTessellator.h"

#include "gtest/gtest.h"

#include <cmath>
#include <limits>
#include <set>
#include <utility>

using namespace feme::graphics;

namespace {

TessFactors uniform(float Edge, float Inside) {
  TessFactors F;
  F.Edges = {Edge, Edge, Edge, Edge};
  F.Inside = {Inside, Inside};
  return F;
}

double signedArea(const TessellatedPatch &P, size_t T) {
  const DomainPoint &A = P.Points[P.Indices[T * 3]];
  const DomainPoint &B = P.Points[P.Indices[T * 3 + 1]];
  const DomainPoint &C = P.Points[P.Indices[T * 3 + 2]];
  return (double(B.U) - A.U) * (double(C.V) - A.V) -
         (double(C.U) - A.U) * (double(B.V) - A.V);
}

TEST(D3DTessellatorTest, NonPositiveOrNaNEdgeFactorCullsThePatch) {
  for (float Bad : {0.0f, -1.0f, std::numeric_limits<float>::quiet_NaN()}) {
    TessFactors F = uniform(4.0f, 4.0f);
    F.Edges[1] = Bad;
    for (TessellatorDomain D :
         {TessellatorDomain::Triangle, TessellatorDomain::Quad}) {
      TessellatedPatch P = tessellateD3D(D, TessPartitioning::Integer,
                                         TessOutputPrimitive::TriangleCw, F);
      EXPECT_TRUE(P.Points.empty()) << "factor " << Bad;
      EXPECT_TRUE(P.Indices.empty()) << "factor " << Bad;
    }
  }
}

TEST(D3DTessellatorTest, IntegerQuadIsARegularGrid) {
  TessellatedPatch P =
      tessellateD3D(TessellatorDomain::Quad, TessPartitioning::Integer,
                    TessOutputPrimitive::TriangleCw, uniform(2.0f, 2.0f));
  ASSERT_EQ(P.Points.size(), 9u);
  ASSERT_EQ(P.Indices.size(), 8u * 3);
  std::set<std::pair<float, float>> Coords;
  for (const DomainPoint &Pt : P.Points) {
    EXPECT_EQ(Pt.U * 2, std::round(Pt.U * 2));
    EXPECT_EQ(Pt.V * 2, std::round(Pt.V * 2));
    Coords.insert({Pt.U, Pt.V});
  }
  EXPECT_EQ(Coords.size(), 9u);
  // The outer ring starts at the (0, 1) corner of the U == 0 edge.
  EXPECT_EQ(P.Points[0].U, 0.0f);
  EXPECT_EQ(P.Points[0].V, 1.0f);
}

TEST(D3DTessellatorTest, WindingFollowsTheOutputPrimitive) {
  for (TessellatorDomain D :
       {TessellatorDomain::Triangle, TessellatorDomain::Quad}) {
    TessellatedPatch Cw =
        tessellateD3D(D, TessPartitioning::FractionalOdd,
                      TessOutputPrimitive::TriangleCw, uniform(3.5f, 2.25f));
    TessellatedPatch Ccw =
        tessellateD3D(D, TessPartitioning::FractionalOdd,
                      TessOutputPrimitive::TriangleCcw, uniform(3.5f, 2.25f));
    ASSERT_EQ(Cw.Indices.size(), Ccw.Indices.size());
    ASSERT_FALSE(Cw.Indices.empty());
    for (size_t T = 0; T != Cw.Indices.size() / 3; ++T) {
      double A = signedArea(Cw, T);
      double B = signedArea(Ccw, T);
      EXPECT_NE(A, 0.0);
      EXPECT_EQ(A > 0, B < 0) << "triangle " << T;
    }
  }
}

TEST(D3DTessellatorTest, TriangleWIsOneMinusUMinusVInFloat) {
  TessellatedPatch P = tessellateD3D(
      TessellatorDomain::Triangle, TessPartitioning::FractionalEven,
      TessOutputPrimitive::TriangleCw, uniform(5.3f, 3.7f));
  ASSERT_FALSE(P.Points.empty());
  for (const DomainPoint &Pt : P.Points)
    EXPECT_EQ(Pt.W, 1.0f - Pt.U - Pt.V);
}

TEST(D3DTessellatorTest, Pow2TessellatesAsInteger) {
  TessFactors F = uniform(3.0f, 5.0f);
  TessellatedPatch Pow2 =
      tessellateD3D(TessellatorDomain::Quad, TessPartitioning::Pow2,
                    TessOutputPrimitive::TriangleCw, F);
  TessellatedPatch Int =
      tessellateD3D(TessellatorDomain::Quad, TessPartitioning::Integer,
                    TessOutputPrimitive::TriangleCw, F);
  ASSERT_EQ(Pow2.Points.size(), Int.Points.size());
  EXPECT_EQ(Pow2.Indices, Int.Indices);
  for (size_t I = 0; I != Pow2.Points.size(); ++I) {
    EXPECT_EQ(Pow2.Points[I].U, Int.Points[I].U);
    EXPECT_EQ(Pow2.Points[I].V, Int.Points[I].V);
  }
}

TEST(D3DTessellatorTest, IsolineTakesDetailThenDensity) {
  TessFactors F;
  F.Edges = {3.0f, 2.0f, 1.0f, 1.0f};
  TessellatedPatch P =
      tessellateD3D(TessellatorDomain::Isoline, TessPartitioning::Integer,
                    TessOutputPrimitive::Line, F);
  // Two lines (density 2) of three segments (detail 3) each.
  ASSERT_EQ(P.Points.size(), 8u);
  ASSERT_EQ(P.Indices.size(), 6u * 2);
  std::set<float> Vs;
  for (const DomainPoint &Pt : P.Points)
    Vs.insert(Pt.V);
  EXPECT_EQ(Vs, (std::set<float>{0.0f, 0.5f}));
}

TEST(D3DTessellatorTest, FactorsClampToTheHardwareMaximum) {
  TessellatedPatch Huge =
      tessellateD3D(TessellatorDomain::Quad, TessPartitioning::Integer,
                    TessOutputPrimitive::TriangleCw, uniform(1000.0f, 1000.0f));
  TessellatedPatch Max =
      tessellateD3D(TessellatorDomain::Quad, TessPartitioning::Integer,
                    TessOutputPrimitive::TriangleCw, uniform(64.0f, 64.0f));
  EXPECT_EQ(Huge.Points.size(), 65u * 65u);
  EXPECT_EQ(Huge.Indices, Max.Indices);
}

} // namespace
