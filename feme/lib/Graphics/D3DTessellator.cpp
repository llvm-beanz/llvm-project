//===- D3DTessellator.cpp - Direct3D 11 reference tessellator -------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The Direct3D 11 tessellator works in unsigned 16.16 fixed point. Each
// factor is split into two halves mirrored about the middle of its edge;
// a fractional factor is a lerp between the point placements for the
// floor and the ceiling of the half factor, and the points that differ
// between those two placements appear in "ruler function" order, so a
// slowly increasing factor splits one point at a time. Triangle and quad
// patches are concentric rings: the outer ring follows the edge factors,
// the inner rings the inside factors, and the first inner ring is joined
// to the outer one by a transition stitch that walks both half edges in
// that same ruler order. This file depends only on the standard library;
// see D3DTessellator.h.
//
//===----------------------------------------------------------------------===//

#include "feme/Graphics/D3DTessellator.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace feme::graphics {
namespace {

using Fixed = std::uint32_t;

constexpr unsigned FractionBits = 16;
constexpr Fixed One = 1u << FractionBits;
constexpr Fixed Half = One >> 1;
constexpr Fixed OneThird = 0x5555;
constexpr Fixed TwoThirds = 0xaaaa;
constexpr Fixed FractionMask = One - 1;
constexpr Fixed IntegerMask = 0x7fff0000;

constexpr float MinOddFactor = 1.0f;
constexpr float MaxOddFactor = 63.0f;
constexpr float MinEvenFactor = 2.0f;
constexpr float MaxEvenFactor = 64.0f;
constexpr float MaxFactor = 64.0f;
// The smallest positive 16.16 fraction.
constexpr float Epsilon = 1.0f / 65536.0f;

Fixed fixedFloor(Fixed X) { return X & IntegerMask; }
Fixed fixedCeil(Fixed X) {
  return (X & FractionMask) ? (X & IntegerMask) + One : X;
}

// Rounds to the nearest 16.16 value, ties to even. Factors are already
// clamped to [0, 64], so the product is exact in double.
Fixed toFixed(float X) {
  return Fixed(std::nearbyint(double(X) * double(One)));
}

float toFloat(Fixed X) { return float(double(X) / double(One)); }

// round(1 / N) in 16.16, for the segment counts a half factor can have.
Fixed reciprocal(int N) {
  if (N <= 0)
    return 0xffffffffu;
  return Fixed((2 * One + Fixed(N)) / (2 * Fixed(N)));
}

int clearHighestBit(int X) {
  if (X <= 0)
    return 0;
  int Bit = 1;
  while (Bit <= X / 2)
    Bit <<= 1;
  return X & ~Bit;
}

bool isEvenInteger(float X) { return (int(X) & 1) == 0; }

/// Where the points of one fixed-point factor go along its edge.
struct FactorPlacement {
  bool Odd = false;
  Fixed Fraction = 0;
  int HalfPoints = 0;
  int SplitPoint = 0;
  Fixed InvFloorSegments = 0;
  Fixed InvCeilSegments = 0;
  int Points = 0;
};

int pointCount(Fixed Factor, bool Odd) {
  if (Odd)
    return int((fixedCeil(Half + (Factor + 1) / 2) * 2) >> FractionBits);
  return int((fixedCeil((Factor + 1) / 2) * 2) >> FractionBits) + 1;
}

FactorPlacement placement(Fixed Factor, bool Odd) {
  FactorPlacement P;
  P.Odd = Odd;
  Fixed HalfFactor = (Factor + 1) / 2;
  // A factor of 1 has a half factor of exactly 1/2; it is placed as if odd.
  if (Odd || HalfFactor == Half)
    HalfFactor += Half;
  Fixed Floor = fixedFloor(HalfFactor);
  Fixed Ceil = fixedCeil(HalfFactor);
  P.Fraction = HalfFactor - Floor;
  P.HalfPoints = int(Ceil >> FractionBits);
  if (Ceil == Floor)
    P.SplitPoint = P.HalfPoints + 1;
  else if (Odd)
    P.SplitPoint =
        Floor == One
            ? 0
            : (clearHighestBit(int(Floor >> FractionBits) - 1) << 1) + 1;
  else
    P.SplitPoint = (clearHighestBit(int(Floor >> FractionBits)) << 1) + 1;
  int FloorSegments = int((Floor * 2) >> FractionBits);
  int CeilSegments = int((Ceil * 2) >> FractionBits);
  if (Odd) {
    FloorSegments -= 1;
    CeilSegments -= 1;
  }
  P.InvFloorSegments = reciprocal(FloorSegments);
  P.InvCeilSegments = reciprocal(CeilSegments);
  P.Points = pointCount(Factor, Odd);
  return P;
}

// The location of point \p Index along an edge with placement \p P.
Fixed place(const FactorPlacement &P, int Index) {
  bool Mirror = false;
  if (Index >= P.HalfPoints) {
    Index = (P.HalfPoints << 1) - Index;
    if (P.Odd)
      Index -= 1;
    Mirror = true;
  }
  if (Index == P.HalfPoints)
    return Half;
  unsigned CeilIndex = unsigned(Index);
  unsigned FloorIndex = CeilIndex;
  if (Index > P.SplitPoint)
    FloorIndex -= 1;
  Fixed OnFloor = FloorIndex * P.InvFloorSegments;
  Fixed OnCeil = CeilIndex * P.InvCeilSegments;
  Fixed Location = OnFloor * (One - P.Fraction) + OnCeil * P.Fraction;
  Location = (Location + Half) >> FractionBits;
  return Mirror ? One - Location : Location;
}

// Where vertex I of a half edge lands at the largest factor, in ruler
// order; a row with N half-edge points uses the entries below N.
constexpr int RulerOrder[33] = {0,  32, 16, 8,  17, 4,  18, 9,  19, 2,  20,
                                10, 21, 5,  22, 11, 23, 1,  24, 12, 25, 6,
                                26, 13, 27, 3,  28, 14, 29, 7,  30, 15, 31};

enum class Diagonals { InsideToOutside, InsideToOutsideExceptMiddle, Mirrored };

/// Accumulates points and indices, with the two index rewrites the ring
/// stitcher uses to treat a wrapped-around ring as two increasing rows.
class Builder {
public:
  Builder(TessellatorDomain Domain, TessOutputPrimitive Output)
      : Domain(Domain), Output(Output) {}

  void resize(size_t Count) { Points.resize(Count); }

  void point(Fixed U, Fixed V, size_t Slot) {
    DomainPoint &P = Points[Slot];
    P.U = toFloat(U);
    P.V = toFloat(V);
    if (Domain == TessellatorDomain::Triangle)
      P.W = 1.0f - P.U - P.V;
  }

  void index(int I) { Indices.push_back(std::uint32_t(patch(I))); }

  // Takes a clockwise triangle and emits it in the output winding.
  void triangle(int A, int B, int C) {
    index(A);
    if (Output == TessOutputPrimitive::TriangleCcw) {
      index(C);
      index(B);
    } else {
      index(B);
      index(C);
    }
  }

  void allPoints() {
    for (size_t I = 0; I < Points.size(); ++I)
      Indices.push_back(std::uint32_t(I));
  }

  void pointsAsLines() {
    for (size_t I = 1; I < Points.size(); ++I) {
      Indices.push_back(std::uint32_t(I - 1));
      Indices.push_back(std::uint32_t(I));
    }
  }

  /// Rewrite 1: indices below OutsideBase are offsets into the inner row,
  /// indices from OutsideBase up are offsets into the outer row; the last
  /// point of either row wraps to the first point of the ring.
  struct RowPatch {
    int InsideDelta = 0, InsideLast = 0, InsideFirst = 0;
    int OutsideBase = 0, OutsideDelta = 0, OutsideLast = 0, OutsideFirst = 0;
  };
  /// Rewrite 2: indices from Base up run backwards from End; Corner, when
  /// not -1, maps to CornerTarget.
  struct InvertPatch {
    int Base = 0, End = 0, Corner = -1, CornerTarget = -1;
  };

  void setRowPatch(const RowPatch &P) {
    Row = P;
    UseRow = true;
  }
  void setInvertPatch(const InvertPatch &P) {
    Invert = P;
    UseInvert = true;
  }
  void clearPatches() { UseRow = UseInvert = false; }

  void stitchRegular(bool Trapezoid, Diagonals D, int InsidePoints, int Inside,
                     int Outside);
  void stitchTransition(int Inside, int InsideHalfPoints, bool InsideOdd,
                        int Outside, int OutsideHalfPoints, bool OutsideOdd);

  TessellatedPatch take() {
    TessellatedPatch Result;
    Result.Points = std::move(Points);
    Result.Indices = std::move(Indices);
    return Result;
  }

  size_t indexCount() const { return Indices.size(); }

private:
  int patch(int I) const {
    if (UseRow) {
      if (I >= Row.OutsideBase)
        return I == Row.OutsideLast ? Row.OutsideFirst : I + Row.OutsideDelta;
      return I == Row.InsideLast ? Row.InsideFirst : I + Row.InsideDelta;
    }
    if (UseInvert) {
      if (I == Invert.Corner)
        return Invert.CornerTarget;
      if (I >= Invert.Base)
        return Invert.End - I;
    }
    return I;
  }

  TessellatorDomain Domain;
  TessOutputPrimitive Output;
  std::vector<DomainPoint> Points;
  std::vector<std::uint32_t> Indices;
  RowPatch Row;
  InvertPatch Invert;
  bool UseRow = false, UseInvert = false;
};

void Builder::stitchRegular(bool Trapezoid, Diagonals D, int InsidePoints,
                            int Inside, int Outside) {
  if (Trapezoid) {
    triangle(Outside, Outside + 1, Inside);
    ++Outside;
  }
  int P = 0;
  switch (D) {
  case Diagonals::InsideToOutside:
    for (; P < InsidePoints - 1; ++P, ++Inside, ++Outside) {
      triangle(Inside, Outside, Outside + 1);
      triangle(Inside, Outside + 1, Inside + 1);
    }
    break;
  case Diagonals::InsideToOutsideExceptMiddle:
    // The first triangle of each pair starts from its outside edge.
    for (; P < InsidePoints / 2 - 1; ++P, ++Inside, ++Outside) {
      triangle(Outside, Outside + 1, Inside);
      triangle(Inside, Outside + 1, Inside + 1);
    }
    triangle(Outside, Inside + 1, Inside);
    triangle(Outside, Outside + 1, Inside + 1);
    ++Inside;
    ++Outside;
    P += 2;
    for (; P < InsidePoints; ++P, ++Inside, ++Outside) {
      triangle(Outside, Outside + 1, Inside);
      triangle(Inside, Outside + 1, Inside + 1);
    }
    break;
  case Diagonals::Mirrored:
    for (; P < InsidePoints / 2; ++P, ++Inside, ++Outside) {
      triangle(Outside, Inside + 1, Inside);
      triangle(Outside, Outside + 1, Inside + 1);
    }
    for (; P < InsidePoints - 1; ++P, ++Inside, ++Outside) {
      triangle(Inside, Outside, Outside + 1);
      triangle(Inside, Outside + 1, Inside + 1);
    }
    break;
  }
  if (Trapezoid)
    triangle(Outside, Outside + 1, Inside);
}

void Builder::stitchTransition(int Inside, int InsideHalfPoints, bool InsideOdd,
                               int Outside, int OutsideHalfPoints,
                               bool OutsideOdd) {
  if (InsideOdd)
    InsideHalfPoints -= 1;
  if (OutsideOdd)
    OutsideHalfPoints -= 1;
  auto AdvanceInside = [&] {
    triangle(Inside, Outside, Inside + 1);
    ++Inside;
  };
  auto AdvanceOutside = [&] {
    triangle(Outside, Outside + 1, Inside);
    ++Outside;
  };
  if (RulerOrder[0] < OutsideHalfPoints)
    AdvanceOutside();
  for (int I = 1; I < 33; ++I) {
    if (RulerOrder[I] < InsideHalfPoints)
      AdvanceInside();
    if (RulerOrder[I] < OutsideHalfPoints)
      AdvanceOutside();
  }
  if (InsideOdd != OutsideOdd || InsideOdd) {
    if (InsideOdd == OutsideOdd) {
      triangle(Inside, Outside, Inside + 1);
      triangle(Inside + 1, Outside, Outside + 1);
      ++Inside;
      ++Outside;
    } else if (!InsideOdd) {
      triangle(Inside, Outside, Outside + 1);
      ++Outside;
    } else {
      triangle(Inside, Outside, Inside + 1);
      ++Inside;
    }
  }
  for (int I = 32; I >= 1; --I) {
    if (RulerOrder[I] < OutsideHalfPoints)
      AdvanceOutside();
    if (RulerOrder[I] < InsideHalfPoints)
      AdvanceInside();
  }
  if (RulerOrder[0] < OutsideHalfPoints)
    AdvanceOutside();
}

/// The clamp range of an edge factor under \p Partitioning.
void factorBounds(TessPartitioning Partitioning, float &Low, float &High) {
  switch (Partitioning) {
  case TessPartitioning::Integer:
  case TessPartitioning::Pow2:
    Low = MinOddFactor;
    High = MaxFactor;
    return;
  case TessPartitioning::FractionalEven:
    Low = MinEvenFactor;
    High = MaxEvenFactor;
    return;
  case TessPartitioning::FractionalOdd:
    Low = MinOddFactor;
    High = MaxOddFactor;
    return;
  }
}

bool isIntegerPartitioning(TessPartitioning P) {
  return P == TessPartitioning::Integer || P == TessPartitioning::Pow2;
}

// fmin(High, fmax(Low, X)), where NaN becomes Low.
float clampFactor(float X, float Low, float High) {
  return std::fmin(High, std::fmax(Low, X));
}

/// Clamped, rounded edge and inside factors of a triangle or quad patch,
/// with each one's parity.
struct ProcessedFactors {
  bool Culled = false;
  bool Minimum = false;
  int EdgeCount = 0, AxisCount = 0;
  FactorPlacement Edges[4];
  FactorPlacement Insides[2];
};

ProcessedFactors processFactors(TessPartitioning Partitioning,
                                const float *EdgeIn, int EdgeCount,
                                const float *InsideIn, int AxisCount) {
  ProcessedFactors R;
  R.EdgeCount = EdgeCount;
  R.AxisCount = AxisCount;
  for (int E = 0; E < EdgeCount; ++E)
    if (!(EdgeIn[E] > 0.0f)) {
      R.Culled = true;
      return R;
    }
  bool Integer = isIntegerPartitioning(Partitioning);
  bool Odd = Partitioning == TessPartitioning::FractionalOdd;
  float Low, High;
  factorBounds(Partitioning, Low, High);
  float Edges[4], Insides[2];
  for (int E = 0; E < EdgeCount; ++E) {
    Edges[E] = clampFactor(EdgeIn[E], Low, High);
    if (Integer)
      Edges[E] = std::ceil(Edges[E]);
  }
  if (Odd) {
    // Any factor that stays above 1 in fixed point forces the inside
    // factors above 1, so the patch keeps a ring around its centre.
    constexpr float Threshold = MinOddFactor + Epsilon / 2;
    bool Frame = false;
    for (int E = 0; E < EdgeCount; ++E)
      Frame |= Edges[E] > Threshold;
    if (AxisCount == 2)
      for (int A = 0; A < AxisCount; ++A)
        Frame |= InsideIn[A] > Threshold;
    if (Frame)
      Low = MinOddFactor + Epsilon;
  }
  for (int A = 0; A < AxisCount; ++A) {
    Insides[A] = clampFactor(InsideIn[A], Low, High);
    if (Integer)
      Insides[A] = std::ceil(Insides[A]);
  }
  bool EdgeOdd[4], InsideOdd[2];
  for (int E = 0; E < EdgeCount; ++E)
    EdgeOdd[E] = Integer ? !isEvenInteger(Edges[E]) : Odd;
  for (int A = 0; A < AxisCount; ++A)
    InsideOdd[A] =
        Integer ? !(isEvenInteger(Insides[A]) || Insides[A] == 1.0f) : Odd;
  Fixed EdgeFixed[4], InsideFixed[2];
  for (int E = 0; E < EdgeCount; ++E)
    EdgeFixed[E] = toFixed(Edges[E]);
  for (int A = 0; A < AxisCount; ++A)
    InsideFixed[A] = toFixed(Insides[A]);
  if (Integer || Odd) {
    bool AllOne = true;
    for (int E = 0; E < EdgeCount; ++E)
      AllOne &= EdgeFixed[E] == One;
    for (int A = 0; A < AxisCount; ++A)
      AllOne &= InsideFixed[A] == One;
    if (AllOne) {
      R.Minimum = true;
      return R;
    }
  }
  for (int E = 0; E < EdgeCount; ++E)
    R.Edges[E] = placement(EdgeFixed[E], EdgeOdd[E]);
  for (int A = 0; A < AxisCount; ++A) {
    R.Insides[A] = placement(InsideFixed[A], InsideOdd[A]);
    // A degenerate transition region keeps inside factors of 1 working.
    R.Insides[A].Points = std::max(InsideOdd[A] ? 4 : 3, R.Insides[A].Points);
  }
  return R;
}

void emitMinimum(Builder &B, TessellatorDomain Domain,
                 TessOutputPrimitive Output) {
  if (Domain == TessellatorDomain::Triangle) {
    B.resize(3);
    B.point(0, One, 0);
    B.point(0, 0, 1);
    B.point(One, 0, 2);
  } else {
    B.resize(4);
    B.point(0, 0, 0);
    B.point(One, 0, 1);
    B.point(One, One, 2);
    B.point(0, One, 3);
  }
  switch (Output) {
  case TessOutputPrimitive::Point:
    B.allPoints();
    return;
  case TessOutputPrimitive::Line:
    B.pointsAsLines();
    return;
  case TessOutputPrimitive::TriangleCw:
  case TessOutputPrimitive::TriangleCcw:
    if (Domain == TessellatorDomain::Triangle) {
      B.triangle(0, 1, 2);
    } else {
      B.triangle(0, 1, 3);
      B.triangle(1, 2, 3);
    }
    return;
  }
}

//===----------------------------------------------------------------------===//
// Quad domain
//===----------------------------------------------------------------------===//

constexpr int U = 0, V = 1;

int quadPoints(ProcessedFactors &F, int &InsideBase) {
  int Count = 0;
  for (int E = 0; E < 4; ++E)
    Count += F.Edges[E].Points;
  Count -= 4;
  InsideBase = Count;
  return Count + (F.Insides[U].Points - 2) * (F.Insides[V].Points - 2);
}

void quadGeneratePoints(Builder &B, const ProcessedFactors &F) {
  size_t Slot = 0;
  // The outer ring, clockwise from (0, 1): U == 0, V == 0, U == 1, V == 1.
  for (int E = 0; E < 4; ++E) {
    int End = F.Edges[E].Points - 1;
    for (int P = 0; P < End; ++P, ++Slot) {
      int Q = (E == 1 || E == 2) ? P : End - P;
      Fixed Param = place(F.Edges[E], Q);
      if (E & 1)
        B.point(Param, E == 3 ? One : 0, Slot);
      else
        B.point(E == 2 ? One : 0, Param, Slot);
    }
  }
  // Inner rings, spiralling inwards in the same order.
  int Rings = std::min(F.Insides[U].Points, F.Insides[V].Points) >> 1;
  for (int Ring = 1; Ring < Rings; ++Ring) {
    int Start = Ring;
    int End[2] = {F.Insides[U].Points - 1 - Start,
                  F.Insides[V].Points - 1 - Start};
    for (int E = 0; E < 4; ++E) {
      int Across = E & 1, Along = (E + 1) & 1;
      int PerpPoint = E < 2 ? Start : End[Across];
      Fixed Perp = place(F.Insides[Across], PerpPoint);
      for (int P = Start; P < End[Along]; ++P, ++Slot) {
        int Q = (E == 1 || E == 2) ? P : End[Along] - (P - Start);
        Fixed Param = place(F.Insides[Along], Q);
        if (Along)
          B.point(Perp, Param, Slot);
        else
          B.point(Param, Perp, Slot);
      }
    }
  }
  // An even axis leaves a degenerate innermost ring: a row of points.
  if (F.Insides[U].Points > F.Insides[V].Points && !F.Insides[V].Odd) {
    int End = F.Insides[U].Points - 1 - Rings;
    for (int P = Rings; P <= End; ++P, ++Slot)
      B.point(place(F.Insides[U], P), Half, Slot);
  } else if (F.Insides[V].Points >= F.Insides[U].Points && !F.Insides[U].Odd) {
    int End = F.Insides[V].Points - 1 - Rings;
    for (int P = End; P >= Rings; --P, ++Slot)
      B.point(Half, place(F.Insides[V], P), Slot);
  }
}

void quadGenerateConnectivity(Builder &B, const ProcessedFactors &F,
                              int InsideBaseStart) {
  int RowsToCenter[2] = {(F.Insides[U].Points + 1) >> 1,
                         (F.Insides[V].Points + 1) >> 1};
  int Rings = std::min(RowsToCenter[U], RowsToCenter[V]);
  // The ring whose edges along each axis are a degenerate row of points.
  int DegenerateRing[2] = {!F.Insides[V].Odd ? RowsToCenter[V] - 1 : -1,
                           !F.Insides[U].Odd ? RowsToCenter[U] - 1 : -1};
  const FactorPlacement *Outer[4] = {&F.Edges[0], &F.Edges[1], &F.Edges[2],
                                     &F.Edges[3]};
  int OuterPoints[4] = {F.Edges[0].Points, F.Edges[1].Points, F.Edges[2].Points,
                        F.Edges[3].Points};
  int InsideBase = InsideBaseStart;
  int OutsideBase = 0;
  for (int Ring = 1; Ring < Rings; ++Ring) {
    int InnerPoints[2] = {F.Insides[U].Points - 2 * Ring,
                          F.Insides[V].Points - 2 * Ring};
    int RingInsideStart = InsideBase;
    int RingOutsideStart = OutsideBase;
    for (int E = 0; E < 4; ++E) {
      int Axis = (E + 1) & 1;
      int InsideRow = InsideBase, OutsideRow = OutsideBase;
      bool Degenerate = Ring == DegenerateRing[Axis];
      if (E == 3) {
        if (Degenerate) {
          Builder::InvertPatch P;
          P.Base = InsideBase + 1;
          P.Corner = OutsideBase + OuterPoints[E] - 1;
          P.CornerTarget = RingOutsideStart;
          P.End = (P.Base << 1) - 1;
          B.setInvertPatch(P);
          InsideRow = P.Base;
        } else {
          Builder::RowPatch P;
          P.InsideDelta = InsideBase;
          P.InsideLast = InnerPoints[Axis] - 1;
          P.InsideFirst = RingInsideStart;
          P.OutsideBase = P.InsideLast + 1;
          P.OutsideDelta = OutsideBase - P.OutsideBase;
          P.OutsideLast = P.OutsideBase + OuterPoints[E] - 1;
          P.OutsideFirst = RingOutsideStart;
          B.setRowPatch(P);
          InsideRow = 0;
          OutsideRow = P.OutsideBase;
        }
      } else if (E == 2 && Degenerate) {
        Builder::InvertPatch P;
        P.Base = InsideBase;
        P.End = P.Base << 1;
        B.setInvertPatch(P);
        InsideRow = P.Base;
      }
      if (Ring == 1)
        B.stitchTransition(InsideRow, F.Insides[Axis].HalfPoints,
                           F.Insides[Axis].Odd, OutsideRow,
                           Outer[E]->HalfPoints, Outer[E]->Odd);
      else
        B.stitchRegular(true, Diagonals::Mirrored, InnerPoints[Axis], InsideRow,
                        OutsideRow);
      B.clearPatches();
      OutsideBase += OuterPoints[E] - 1;
      if (E == 2 && Degenerate)
        InsideBase -= InnerPoints[Axis] - 1;
      else
        InsideBase += InnerPoints[Axis] - 1;
      OuterPoints[E] = InnerPoints[Axis];
    }
    if (Ring == 1)
      for (int E = 0; E < 4; ++E)
        Outer[E] = &F.Insides[E & 1];
  }
  // The centre: a strip of quads when the shorter axis is odd.
  if (F.Insides[U].Points > F.Insides[V].Points && F.Insides[V].Odd) {
    int Quads =
        (((F.Insides[U].Points >> 1) - (F.Insides[V].Points >> 1)) << 1) +
        (!F.Insides[U].Odd ? 2 : 1);
    Builder::InvertPatch P;
    P.Base = OutsideBase + Quads + 2;
    P.Corner = P.Base;
    P.CornerTarget = OutsideBase;
    P.End = P.Base + P.Base + Quads;
    B.setInvertPatch(P);
    B.stitchRegular(false, Diagonals::InsideToOutside, Quads + 1, P.Base,
                    OutsideBase + 1);
    B.clearPatches();
  } else if (F.Insides[V].Points >= F.Insides[U].Points && F.Insides[U].Odd) {
    int Quads =
        (((F.Insides[V].Points >> 1) - (F.Insides[U].Points >> 1)) << 1) +
        (!F.Insides[V].Odd ? 2 : 1);
    Builder::InvertPatch P;
    P.Base = OutsideBase + Quads + 1;
    P.End = P.Base + P.Base + Quads;
    B.setInvertPatch(P);
    B.stitchRegular(false,
                    !F.Insides[V].Odd ? Diagonals::InsideToOutside
                                      : Diagonals::InsideToOutsideExceptMiddle,
                    Quads + 1, P.Base, OutsideBase);
    B.clearPatches();
  }
}

TessellatedPatch tessellateQuad(TessPartitioning Partitioning,
                                TessOutputPrimitive Output,
                                const TessFactors &Factors) {
  Builder B(TessellatorDomain::Quad, Output);
  ProcessedFactors F = processFactors(Partitioning, Factors.Edges.data(), 4,
                                      Factors.Inside.data(), 2);
  if (F.Culled)
    return {};
  if (F.Minimum) {
    emitMinimum(B, TessellatorDomain::Quad, Output);
    return B.take();
  }
  int InsideBase = 0;
  B.resize(size_t(quadPoints(F, InsideBase)));
  quadGeneratePoints(B, F);
  if (Output == TessOutputPrimitive::Point)
    B.allPoints();
  else if (Output == TessOutputPrimitive::Line)
    B.pointsAsLines();
  else
    quadGenerateConnectivity(B, F, InsideBase);
  return B.take();
}

//===----------------------------------------------------------------------===//
// Triangle domain
//===----------------------------------------------------------------------===//

int triPoints(ProcessedFactors &F, int &InsideBase) {
  int Count = 0;
  for (int E = 0; E < 3; ++E)
    Count += F.Edges[E].Points;
  Count -= 3;
  InsideBase = Count;
  int InnerRings = (F.Insides[0].Points >> 1) - 1;
  if (F.Insides[0].Odd)
    return Count + 3 * (InnerRings * (InnerRings + 1) - InnerRings);
  return Count + 3 * (InnerRings * (InnerRings + 1)) + 1;
}

void triGeneratePoints(Builder &B, const ProcessedFactors &F) {
  size_t Slot = 0;
  // The outer ring, clockwise from V == 1: U == 0, V == 0, W == 0.
  for (int E = 0; E < 3; ++E) {
    int End = F.Edges[E].Points - 1;
    for (int P = 0; P < End; ++P, ++Slot) {
      int Q = (E & 1) ? P : End - P;
      Fixed Param = place(F.Edges[E], Q);
      if (E == 0)
        B.point(0, Param, Slot);
      else
        B.point(Param, E == 2 ? One - Param : 0, Slot);
    }
  }
  const FactorPlacement &In = F.Insides[0];
  int Rings = In.Points >> 1;
  for (int Ring = 1; Ring < Rings; ++Ring) {
    int Start = Ring;
    int End = In.Points - 1 - Start;
    for (int E = 0; E < 3; ++E) {
      // Scale the ring's 1D offset into barycentric space.
      Fixed Perp = place(In, Start) * TwoThirds;
      Perp = (Perp + Half) >> FractionBits;
      Fixed Shift = (Perp + 1) / 2;
      for (int P = Start; P < End; ++P, ++Slot) {
        int Q = (E & 1) ? P : End - (P - Start);
        Fixed Param = place(In, Q);
        switch (E) {
        case 0:
          B.point(Perp, Param - Shift, Slot);
          break;
        case 1:
          B.point(Param - Shift, Perp, Slot);
          break;
        default:
          B.point(Param - Shift, One - (Param - Shift) - Perp, Slot);
          break;
        }
      }
    }
  }
  if (!In.Odd)
    B.point(OneThird, OneThird, Slot);
}

void triGenerateConnectivity(Builder &B, const ProcessedFactors &F,
                             int InsideBaseStart) {
  const FactorPlacement &In = F.Insides[0];
  int Rings = (In.Points + 1) >> 1;
  const FactorPlacement *Outer[3] = {&F.Edges[0], &F.Edges[1], &F.Edges[2]};
  int OuterPoints[3] = {F.Edges[0].Points, F.Edges[1].Points,
                        F.Edges[2].Points};
  int InsideBase = InsideBaseStart;
  int OutsideBase = 0;
  for (int Ring = 1; Ring < Rings; ++Ring) {
    int InnerPoints = In.Points - 2 * Ring;
    int RingInsideStart = InsideBase;
    int RingOutsideStart = OutsideBase;
    for (int E = 0; E < 3; ++E) {
      int InsideRow = InsideBase, OutsideRow = OutsideBase;
      if (E == 2) {
        Builder::RowPatch P;
        P.InsideDelta = InsideBase;
        P.InsideLast = InnerPoints - 1;
        P.InsideFirst = RingInsideStart;
        P.OutsideBase = P.InsideLast + 1;
        P.OutsideDelta = OutsideBase - P.OutsideBase;
        P.OutsideLast = P.OutsideBase + OuterPoints[E] - 1;
        P.OutsideFirst = RingOutsideStart;
        B.setRowPatch(P);
        InsideRow = 0;
        OutsideRow = P.OutsideBase;
      }
      if (Ring == 1)
        B.stitchTransition(InsideRow, In.HalfPoints, In.Odd, OutsideRow,
                           Outer[E]->HalfPoints, Outer[E]->Odd);
      else
        B.stitchRegular(true, Diagonals::Mirrored, InnerPoints, InsideRow,
                        OutsideRow);
      B.clearPatches();
      OutsideBase += OuterPoints[E] - 1;
      InsideBase += InnerPoints - 1;
      OuterPoints[E] = InnerPoints;
    }
    if (Ring == 1)
      for (int E = 0; E < 3; ++E)
        Outer[E] = &In;
  }
  if (In.Odd)
    B.triangle(OutsideBase, OutsideBase + 1, OutsideBase + 2);
}

TessellatedPatch tessellateTriangle(TessPartitioning Partitioning,
                                    TessOutputPrimitive Output,
                                    const TessFactors &Factors) {
  Builder B(TessellatorDomain::Triangle, Output);
  ProcessedFactors F = processFactors(Partitioning, Factors.Edges.data(), 3,
                                      Factors.Inside.data(), 1);
  if (F.Culled)
    return {};
  if (F.Minimum) {
    emitMinimum(B, TessellatorDomain::Triangle, Output);
    return B.take();
  }
  int InsideBase = 0;
  B.resize(size_t(triPoints(F, InsideBase)));
  triGeneratePoints(B, F);
  if (Output == TessOutputPrimitive::Point)
    B.allPoints();
  else if (Output == TessOutputPrimitive::Line)
    B.pointsAsLines();
  else
    triGenerateConnectivity(B, F, InsideBase);
  return B.take();
}

//===----------------------------------------------------------------------===//
// Isoline domain
//===----------------------------------------------------------------------===//

TessellatedPatch tessellateIsoline(TessPartitioning Partitioning,
                                   TessOutputPrimitive Output,
                                   const TessFactors &Factors) {
  float Detail = Factors.Edges[0];
  float Density = Factors.Edges[1];
  if (!(Detail > 0.0f) || !(Density > 0.0f))
    return {};
  float Low, High;
  factorBounds(Partitioning, Low, High);
  bool Integer = isIntegerPartitioning(Partitioning);
  Density = std::ceil(clampFactor(Density, MinOddFactor, MaxFactor));
  Detail = clampFactor(Detail, Low, High);
  if (Integer)
    Detail = std::ceil(Detail);
  bool DetailOdd = Integer ? !isEvenInteger(Detail)
                           : Partitioning == TessPartitioning::FractionalOdd;
  FactorPlacement Lines = placement(toFixed(Density), !isEvenInteger(Density));
  FactorPlacement Along = placement(toFixed(Detail), DetailOdd);
  // The line at V == 1 is not drawn.
  int LineCount = Lines.Points - 1;
  int PerLine = Along.Points;
  Builder B(TessellatorDomain::Isoline, Output);
  B.resize(size_t(LineCount * PerLine));
  size_t Slot = 0;
  for (int L = 0; L < LineCount; ++L)
    for (int P = 0; P < PerLine; ++P, ++Slot)
      B.point(place(Along, P), place(Lines, L), Slot);
  if (Output == TessOutputPrimitive::Point) {
    B.allPoints();
    return B.take();
  }
  TessellatedPatch Result = B.take();
  for (int L = 0; L < LineCount; ++L)
    for (int P = 1; P < PerLine; ++P) {
      Result.Indices.push_back(std::uint32_t(L * PerLine + P - 1));
      Result.Indices.push_back(std::uint32_t(L * PerLine + P));
    }
  return Result;
}

} // namespace

TessellatedPatch tessellateD3D(TessellatorDomain Domain,
                               TessPartitioning Partitioning,
                               TessOutputPrimitive OutputPrimitive,
                               const TessFactors &Factors) {
  switch (Domain) {
  case TessellatorDomain::Quad:
    return tessellateQuad(Partitioning, OutputPrimitive, Factors);
  case TessellatorDomain::Triangle:
    return tessellateTriangle(Partitioning, OutputPrimitive, Factors);
  case TessellatorDomain::Isoline:
    return tessellateIsoline(Partitioning, OutputPrimitive, Factors);
  }
  return {};
}

} // namespace feme::graphics
