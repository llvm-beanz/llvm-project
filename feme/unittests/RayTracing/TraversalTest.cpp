//===- TraversalTest.cpp - Ray traversal tests ----------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "RayTracingTestUtils.h"

#include <cmath>
#include <set>
#include <tuple>

using namespace feme::raytracing;
using namespace feme::raytracing::test;

namespace {

constexpr uint64_t BlasA = 0x10000;
constexpr uint64_t BlasB = 0x20000;

/// A scene of one BLAS instanced once (or more) by a TLAS.
struct Scene {
  std::vector<float> Vertices;
  std::vector<float> Boxes;
  Blob Blas;
  Blob Tlas;
  MapResolver Resolver;

  void finish(const std::vector<InstanceDesc> &Instances) {
    Resolver.Structures[BlasA] = &Blas;
    Tlas = buildTlas(Instances, Resolver);
  }
};

/// One triangle (0,0,Z),(1,0,Z),(0,1,Z) instanced with \p InstFlags.
void makeTriangleScene(Scene &S, uint32_t GeomFlags, uint32_t InstFlags,
                       float Z = 0.0f) {
  S.Vertices = {0, 0, Z, 1, 0, Z, 0, 1, Z};
  GeometryDesc G = triangleGeometry(S.Vertices, GeomFlags);
  S.Blas = buildBlas(G);
  S.finish({makeInstanceDesc(identity3x4(), 7, 0xFF, 3, InstFlags, BlasA)});
}

struct QueryOutcome {
  unsigned Candidates = 0;
  CommittedStatus Status = CommittedStatus::Nothing;
  HitState Committed;
};

/// Runs a query, committing every candidate when \p CommitAll.
QueryOutcome runQuery(const Scene &S, const Ray &R, uint32_t Flags,
                      bool CommitAll, uint32_t Mask = 0xFF) {
  RayQuery Q;
  Q.initialize(S.Tlas, &S.Resolver, Flags, Mask, R);
  QueryOutcome Out;
  while (Q.proceed()) {
    ++Out.Candidates;
    if (!CommitAll)
      continue;
    if (Q.getCandidateType() == CandidateType::NonOpaqueTriangle)
      Q.commitNonOpaqueTriangleHit();
    else
      Q.commitProceduralPrimitiveHit(Q.getCandidate().T);
  }
  Out.Status = Q.getCommittedStatus();
  Out.Committed = Q.getCommitted();
  return Out;
}

const Ray DownZ = makeRay({0.2f, 0.3f, -1.0f}, {0, 0, 1});
const Ray UpZ = makeRay({0.2f, 0.3f, 1.0f}, {0, 0, -1});

TEST(TraversalTest, SingleTriangleHitState) {
  Scene S;
  makeTriangleScene(S, GeometryOpaque, 0);
  QueryOutcome O = runQuery(S, DownZ, 0, true);
  ASSERT_EQ(O.Status, CommittedStatus::TriangleHit);
  EXPECT_EQ(O.Candidates, 0u);
  const HitState &H = O.Committed;
  EXPECT_FLOAT_EQ(H.T, 1.0f);
  EXPECT_FLOAT_EQ(H.Barycentrics[0], 0.2f);
  EXPECT_FLOAT_EQ(H.Barycentrics[1], 0.3f);
  // cross(v1 - v0, v2 - v0) = +Z, dot with +Z direction > 0: the vertices
  // wind counterclockwise seen from the origin, so the hit is a back face.
  EXPECT_FALSE(H.FrontFace);
  EXPECT_EQ(H.HitKind, HitKindTriangleBackFace);
  EXPECT_TRUE(H.Opaque);
  EXPECT_EQ(H.InstanceIndex, 0u);
  EXPECT_EQ(H.InstanceId, 7u);
  EXPECT_EQ(H.SbtRecordOffset, 3u);
  EXPECT_EQ(H.GeometryIndex, 0u);
  EXPECT_EQ(H.PrimitiveIndex, 0u);
  EXPECT_EQ(H.GeometryFlags, uint32_t(GeometryOpaque));
  std::array<std::array<float, 3>, 3> Expected = {
      {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}}};
  EXPECT_EQ(H.Positions, Expected);

  QueryOutcome Back = runQuery(S, UpZ, 0, true);
  ASSERT_EQ(Back.Status, CommittedStatus::TriangleHit);
  EXPECT_TRUE(Back.Committed.FrontFace);
  EXPECT_EQ(Back.Committed.HitKind, HitKindTriangleFrontFace);
  EXPECT_FLOAT_EQ(Back.Committed.Barycentrics[0], 0.2f);
  EXPECT_FLOAT_EQ(Back.Committed.Barycentrics[1], 0.3f);

  // Outside the triangle, and outside [TMin, TMax].
  EXPECT_EQ(runQuery(S, makeRay({0.6f, 0.6f, -1}, {0, 0, 1}), 0, true).Status,
            CommittedStatus::Nothing);
  EXPECT_EQ(
      runQuery(S, makeRay({0.2f, 0.3f, -1}, {0, 0, 1}, 0, 0.999f), 0, true)
          .Status,
      CommittedStatus::Nothing);
  EXPECT_EQ(
      runQuery(S, makeRay({0.2f, 0.3f, -1}, {0, 0, 1}, 1.001f, 5), 0, true)
          .Status,
      CommittedStatus::Nothing);
  // The range is inclusive at both ends.
  EXPECT_EQ(
      runQuery(S, makeRay({0.2f, 0.3f, -1}, {0, 0, 1}, 1, 1), 0, true).Status,
      CommittedStatus::TriangleHit);
}

TEST(TraversalTest, FrontCounterClockwiseFlipsFacing) {
  Scene S;
  makeTriangleScene(S, GeometryOpaque, InstanceTriangleFrontCounterClockwise);
  EXPECT_TRUE(runQuery(S, DownZ, 0, true).Committed.FrontFace);
  EXPECT_FALSE(runQuery(S, UpZ, 0, true).Committed.FrontFace);
  EXPECT_EQ(runQuery(S, DownZ, 0, true).Committed.HitKind,
            HitKindTriangleFrontFace);
}

TEST(TraversalTest, InvalidRaysNeverHit) {
  Scene S;
  makeTriangleScene(S, GeometryOpaque, 0);
  float NaN = std::nanf("");
  EXPECT_EQ(runQuery(S, makeRay({NaN, 0.3f, -1}, {0, 0, 1}), 0, true).Status,
            CommittedStatus::Nothing);
  EXPECT_EQ(runQuery(S, makeRay({0.2f, 0.3f, -1}, {0, NaN, 1}), 0, true).Status,
            CommittedStatus::Nothing);
  EXPECT_EQ(
      runQuery(S, makeRay({0.2f, 0.3f, -1}, {0, 0, 1}, 3, 2), 0, true).Status,
      CommittedStatus::Nothing);
  EXPECT_EQ(runQuery(S, makeRay({0.2f, 0.3f, -1}, {0, 0, 0}), 0, true).Status,
            CommittedStatus::Nothing);
  // A TLAS that is really a BLAS or garbage gives an empty query.
  RayQuery Q;
  Q.initialize(S.Blas, &S.Resolver, 0, 0xFF, DownZ);
  EXPECT_FALSE(Q.proceed());
  std::vector<uint8_t> Garbage(256, 0x5A);
  Q.initialize(Garbage, &S.Resolver, 0, 0xFF, DownZ);
  EXPECT_FALSE(Q.proceed());
  EXPECT_EQ(Q.getCommittedStatus(), CommittedStatus::Nothing);
}

/// Random triangles hit by rays toward random interior points: facing must
/// match the geometric normal rule in every direction (front when the
/// normal opposes the ray), and the
/// barycentrics must reconstruct the hit point.
TEST(TraversalTest, FacingAndBarycentricsMatchOracle) {
  Rng R(17);
  unsigned Checked = 0;
  for (int Iter = 0; Iter < 400; ++Iter) {
    Scene S;
    for (int I = 0; I < 9; ++I)
      S.Vertices.push_back(R.uniform(-4, 4));
    GeometryDesc G = triangleGeometry(S.Vertices);
    S.Blas = buildBlas(G);
    bool Flip = Iter & 1;
    S.finish({makeInstanceDesc(identity3x4(), 0, 0xFF, 0,
                               Flip ? InstanceTriangleFrontCounterClockwise : 0,
                               BlasA)});
    const float *V = S.Vertices.data();
    double E1[3], E2[3], N[3];
    for (int A = 0; A < 3; ++A) {
      E1[A] = double(V[3 + A]) - V[A];
      E2[A] = double(V[6 + A]) - V[A];
    }
    N[0] = E1[1] * E2[2] - E1[2] * E2[1];
    N[1] = E1[2] * E2[0] - E1[0] * E2[2];
    N[2] = E1[0] * E2[1] - E1[1] * E2[0];
    float B1 = R.uniform(0.05f, 0.45f), B2 = R.uniform(0.05f, 0.45f);
    std::array<float, 3> P, Dir, Origin;
    for (int A = 0; A < 3; ++A) {
      P[A] = V[A] + B1 * float(E1[A]) + B2 * float(E2[A]);
      Dir[A] = R.uniform(-1, 1);
      Origin[A] = P[A] - 3.0f * Dir[A];
    }
    double Dot = N[0] * Dir[0] + N[1] * Dir[1] + N[2] * Dir[2];
    double Len = std::sqrt(N[0] * N[0] + N[1] * N[1] + N[2] * N[2]) *
                 std::sqrt(double(Dir[0]) * Dir[0] + double(Dir[1]) * Dir[1] +
                           double(Dir[2]) * Dir[2]);
    if (std::fabs(Dot) < 0.05 * Len)
      continue; // Grazing; facing is still defined but T is ill-conditioned.
    QueryOutcome O = runQuery(S, makeRay(Origin, Dir), 0, true);
    ASSERT_EQ(O.Status, CommittedStatus::TriangleHit) << "iteration " << Iter;
    EXPECT_EQ(O.Committed.FrontFace, (Dot < 0) != Flip) << "iteration " << Iter;
    EXPECT_NEAR(O.Committed.T, 3.0f, 1e-3f);
    EXPECT_NEAR(O.Committed.Barycentrics[0], B1, 1e-3f);
    EXPECT_NEAR(O.Committed.Barycentrics[1], B2, 1e-3f);
    ++Checked;
  }
  EXPECT_GT(Checked, 300u);
}

/// Counts the candidates of an all-non-opaque query without committing.
unsigned countHits(const Blob &Tlas, const MapResolver &Resolver,
                   const Ray &R) {
  RayQuery Q;
  Q.initialize(Tlas, &Resolver, RayFlagForceNonOpaque, 0xFF, R);
  unsigned N = 0;
  while (Q.proceed())
    ++N;
  return N;
}

/// A closed grid of Size x Size quads, each split into two consistently
/// wound triangles, alternating the diagonal; vertex X/Y are jittered by
/// \p Jitter and Z follows a bumpy height field.
std::vector<float> makeGridMesh(int Size, float Jitter, Rng &R) {
  std::vector<std::array<float, 3>> P((Size + 1) * (Size + 1));
  for (int Y = 0; Y <= Size; ++Y)
    for (int X = 0; X <= Size; ++X) {
      bool Border = X == 0 || Y == 0 || X == Size || Y == Size;
      float JX = Border ? 0 : R.uniform(-Jitter, Jitter);
      float JY = Border ? 0 : R.uniform(-Jitter, Jitter);
      float Z = Jitter ? R.uniform(-0.1f, 0.1f) : 0.0f;
      P[Y * (Size + 1) + X] = {float(X) + JX, float(Y) + JY, Z};
    }
  std::vector<float> Out;
  auto Emit = [&](int A, int B, int C) {
    for (int I : {A, B, C})
      Out.insert(Out.end(), P[I].begin(), P[I].end());
  };
  for (int Y = 0; Y < Size; ++Y)
    for (int X = 0; X < Size; ++X) {
      int V00 = Y * (Size + 1) + X, V10 = V00 + 1, V01 = V00 + Size + 1,
          V11 = V01 + 1;
      if ((X + Y) & 1) {
        Emit(V00, V10, V11);
        Emit(V00, V11, V01);
      } else {
        Emit(V00, V10, V01);
        Emit(V10, V11, V01);
      }
    }
  return Out;
}

/// Rays through the exact vertices, edges and quarter points of an
/// unjittered grid (axis aligned and slanted, from both sides) must hit
/// exactly one triangle: shared edges and closed-fan vertices are neither
/// missed nor double-hit.
TEST(TraversalTest, WatertightOnExactEdgesAndVertices) {
  Rng R(5);
  constexpr int Size = 8;
  std::vector<float> Mesh = makeGridMesh(Size, 0, R);
  Scene S;
  GeometryDesc G = triangleGeometry(Mesh);
  S.Blas = buildBlas(G);
  S.finish({makeInstanceDesc(identity3x4(), 0, 0xFF, 0, 0, BlasA)});
  unsigned Rays = 0;
  for (int Y = 4; Y <= Size * 4 - 4; ++Y)
    for (int X = 4; X <= Size * 4 - 4; ++X) {
      float PX = X * 0.25f, PY = Y * 0.25f;
      for (std::array<float, 3> Dir :
           {std::array<float, 3>{0, 0, 1}, std::array<float, 3>{0, 0, -1},
            std::array<float, 3>{0.25f, 0.5f, 1},
            std::array<float, 3>{-0.5f, 0.25f, -1},
            std::array<float, 3>{0.5f, -0.5f, 1}}) {
        // Start 4 units away along the direction so the ray passes through
        // exactly (PX, PY, 0).
        std::array<float, 3> O = {PX - 4 * Dir[0], PY - 4 * Dir[1],
                                  -4 * Dir[2]};
        ASSERT_EQ(countHits(S.Tlas, S.Resolver, makeRay(O, Dir)), 1u)
            << "point (" << PX << ", " << PY << ") dir (" << Dir[0] << ", "
            << Dir[1] << ", " << Dir[2] << ")";
        ++Rays;
      }
    }
  EXPECT_GT(Rays, 3000u);
}

/// A jittered, non-planar mesh under a dense grid of random rays, with an
/// instance transform applied: still exactly one hit per ray.
TEST(TraversalTest, WatertightJitteredMesh) {
  Rng R(11);
  constexpr int Size = 16;
  std::vector<float> Mesh = makeGridMesh(Size, 0.2f, R);
  Scene S;
  GeometryDesc G = triangleGeometry(Mesh);
  S.Blas = buildBlas(G);
  // Rotate 30 degrees about Z and translate.
  float C = std::cos(0.5235988f), Sn = std::sin(0.5235988f);
  std::array<float, 12> M = {C, -Sn, 0, 3, Sn, C, 0, -2, 0, 0, 1, 0.5f};
  S.finish({makeInstanceDesc(M, 0, 0xFF, 0, 0, BlasA)});
  for (int I = 0; I < 20000; ++I) {
    // Object-space target well inside the mesh, mapped to world space.
    float OX = R.uniform(1, Size - 1), OY = R.uniform(1, Size - 1);
    std::array<float, 3> Target = {M[0] * OX + M[1] * OY + M[3],
                                   M[4] * OX + M[5] * OY + M[7], M[11]};
    std::array<float, 3> Dir = {R.uniform(-0.2f, 0.2f), R.uniform(-0.2f, 0.2f),
                                (I & 1) ? 1.0f : -1.0f};
    std::array<float, 3> O = {Target[0] - 5 * Dir[0], Target[1] - 5 * Dir[1],
                              Target[2] - 5 * Dir[2]};
    ASSERT_EQ(countHits(S.Tlas, S.Resolver, makeRay(O, Dir)), 1u)
        << "ray " << I;
  }
}

TEST(TraversalTest, DegenerateTrianglesNeverHit) {
  Scene S;
  S.Vertices = {0, 0, 0, 1, 1, 0, 2, 2, 0,  // collinear
                0, 0, 0, 0, 0, 0, 0, 0, 0}; // a point
  GeometryDesc G = triangleGeometry(S.Vertices);
  S.Blas = buildBlas(G);
  S.finish({makeInstanceDesc(identity3x4(), 0, 0xFF, 0, 0, BlasA)});
  EXPECT_EQ(runQuery(S, makeRay({1, 1, -1}, {0, 0, 1}), 0, true).Status,
            CommittedStatus::Nothing);
  EXPECT_EQ(runQuery(S, makeRay({-1, -1, -1}, {0, 0, 1}), 0, true).Status,
            CommittedStatus::Nothing);
  // Edge-on: the ray lies in the triangle's plane.
  Scene E;
  makeTriangleScene(E, GeometryOpaque, 0);
  EXPECT_EQ(runQuery(E, makeRay({-1, 0.2f, 0}, {1, 0, 0}), 0, true).Status,
            CommittedStatus::Nothing);
}

struct FlagCase {
  uint32_t GeomFlags;
  uint32_t InstFlags;
  uint32_t RayFlags;
  bool FromBelow; // Ray along +Z (front face) or -Z (back face).
  // Expected: 0 = nothing, 1 = committed opaque, 2 = non-opaque candidate.
  int Expect;
};

TEST(TraversalTest, FlagsMatrix) {
  const uint32_t O = GeometryOpaque;
  const FlagCase Cases[] = {
      {O, 0, 0, true, 1},
      {0, 0, 0, true, 2},
      {0, InstanceForceOpaque, 0, true, 1},
      {O, InstanceForceNonOpaque, 0, true, 2},
      {O, InstanceForceNonOpaque, RayFlagForceOpaque, true, 1},
      {0, InstanceForceOpaque, RayFlagForceNonOpaque, true, 2},
      {0, 0, RayFlagForceOpaque, true, 1},
      {O, 0, RayFlagForceNonOpaque, true, 2},
      {O, 0, RayFlagCullOpaque, true, 0},
      {0, 0, RayFlagCullOpaque, true, 2},
      {0, 0, RayFlagCullNonOpaque, true, 0},
      {O, 0, RayFlagCullNonOpaque, true, 1},
      {0, InstanceForceOpaque, RayFlagCullOpaque, true, 0},
      {O, 0, RayFlagForceNonOpaque | RayFlagCullNonOpaque, true, 0},
      {O, 0, RayFlagCullBackFacingTriangles, true, 0},
      {O, 0, RayFlagCullBackFacingTriangles, false, 1},
      {O, 0, RayFlagCullFrontFacingTriangles, true, 1},
      {O, 0, RayFlagCullFrontFacingTriangles, false, 0},
      {O, InstanceTriangleCullDisable, RayFlagCullBackFacingTriangles, true, 1},
      {O, InstanceTriangleCullDisable, RayFlagCullFrontFacingTriangles, false,
       1},
      {O, InstanceTriangleFrontCounterClockwise, RayFlagCullBackFacingTriangles,
       false, 0},
      {O, InstanceTriangleFrontCounterClockwise,
       RayFlagCullFrontFacingTriangles, true, 0},
      {O, 0, RayFlagSkipTriangles, true, 0},
      {0, 0, RayFlagSkipTriangles, true, 0},
      {O, 0, RayFlagSkipProceduralPrimitives, true, 1},
      {O, 0, RayFlagSkipClosestHitShader, true, 1},
  };
  for (const FlagCase &C : Cases) {
    Scene S;
    makeTriangleScene(S, C.GeomFlags, C.InstFlags);
    QueryOutcome Out =
        runQuery(S, C.FromBelow ? DownZ : UpZ, C.RayFlags, false);
    int Got = Out.Candidates                               ? 2
              : Out.Status == CommittedStatus::TriangleHit ? 1
                                                           : 0;
    EXPECT_EQ(Got, C.Expect)
        << "geom " << C.GeomFlags << " inst " << C.InstFlags << " ray "
        << C.RayFlags << " below " << C.FromBelow;
    if (Got == 2)
      EXPECT_EQ(Out.Candidates, 1u);
  }
}

/// Opacity and culling apply to procedural primitives as well, and the
/// skip flags select by primitive type.
TEST(TraversalTest, ProceduralFlags) {
  for (uint32_t GeomFlags : {0u, uint32_t(GeometryOpaque)}) {
    Scene S;
    S.Boxes = {0, 0, 0, 1, 1, 1};
    GeometryDesc G = aabbGeometry(S.Boxes, GeomFlags);
    S.Blas = buildBlas(G);
    S.finish({makeInstanceDesc(identity3x4(), 0, 0xFF, 0, 0, BlasA)});
    Ray R = makeRay({0.5f, 0.5f, -1}, {0, 0, 1});
    EXPECT_EQ(runQuery(S, R, 0, false).Candidates, 1u);
    EXPECT_EQ(runQuery(S, R, RayFlagSkipTriangles, false).Candidates, 1u);
    EXPECT_EQ(runQuery(S, R, RayFlagSkipProceduralPrimitives, false).Candidates,
              0u);
    bool Opaque = GeomFlags;
    EXPECT_EQ(runQuery(S, R, RayFlagCullOpaque, false).Candidates,
              Opaque ? 0u : 1u);
    EXPECT_EQ(runQuery(S, R, RayFlagCullNonOpaque, false).Candidates,
              Opaque ? 1u : 0u);
    // Facing culls never apply to AABBs.
    EXPECT_EQ(runQuery(S, R,
                       RayFlagCullBackFacingTriangles |
                           RayFlagCullFrontFacingTriangles,
                       false)
                  .Candidates,
              1u);
  }
}

/// The committed T starts at TMax, so a query can compare a candidate's
/// distance against it before anything is committed, and a committed
/// procedural hit then culls the farther boxes.
TEST(TraversalTest, CommittedTStartsAtTMax) {
  Scene S;
  for (float Z : {1.0f, 2.0f, 3.0f, 4.0f})
    S.Boxes.insert(S.Boxes.end(), {0, 0, Z, 1, 1, Z});
  GeometryDesc G = aabbGeometry(S.Boxes, 0);
  S.Blas = buildBlas(G);
  S.finish({makeInstanceDesc(identity3x4(), 0, 0xFF, 0, 0, BlasA)});
  RayQuery Q;
  Q.initialize(S.Tlas, &S.Resolver, 0, 0xFF,
               makeRay({0.5f, 0.5f, 0}, {0, 0, 1}, 0, 10));
  EXPECT_EQ(Q.getCommittedStatus(), CommittedStatus::Nothing);
  EXPECT_FLOAT_EQ(Q.getCommitted().T, 10.0f);
  unsigned Candidates = 0;
  while (Q.proceed()) {
    ++Candidates;
    float T = float(Q.getCandidate().PrimitiveIndex + 1);
    if (T < Q.getCommitted().T)
      Q.commitProceduralPrimitiveHit(T);
  }
  EXPECT_EQ(Candidates, 1u);
  EXPECT_EQ(Q.getCommittedStatus(), CommittedStatus::ProceduralPrimitiveHit);
  EXPECT_FLOAT_EQ(Q.getCommitted().T, 1.0f);
}

TEST(TraversalTest, InstanceAndCullMasks) {
  Scene S;
  S.Vertices = {0, 0, 0, 1, 0, 0, 0, 1, 0};
  GeometryDesc G = triangleGeometry(S.Vertices);
  S.Blas = buildBlas(G);
  S.finish({makeInstanceDesc(identity3x4(), 0, 0x0F, 0, 0, BlasA),
            makeInstanceDesc(translation(0, 0, 1), 1, 0x30, 0, 0, BlasA),
            makeInstanceDesc(translation(0, 0, 2), 2, 0x00, 0, 0, BlasA)});
  auto Hit = [&](uint32_t Mask) -> int {
    QueryOutcome O = runQuery(S, DownZ, 0, true, Mask);
    return O.Status == CommittedStatus::Nothing ? -1
                                                : int(O.Committed.InstanceId);
  };
  EXPECT_EQ(Hit(0xFF), 0);
  EXPECT_EQ(Hit(0x01), 0);
  EXPECT_EQ(Hit(0x10), 1);
  EXPECT_EQ(Hit(0xC0), -1);
  EXPECT_EQ(Hit(0x00), -1);
  // Only the low 8 bits of the cull mask are used.
  EXPECT_EQ(Hit(0x100), -1);
  EXPECT_EQ(Hit(0x120), 1);
}

TEST(TraversalTest, TwoLevelTransforms) {
  Scene S;
  S.Vertices = {0, 0, 0, 1, 0, 0, 0, 1, 0};
  GeometryDesc G = triangleGeometry(S.Vertices);
  // A geometry transform: scale by 2 and lift to z = 1.
  G.Triangles.HasTransform = true;
  G.Triangles.Transform = {2, 0, 0, 0, 0, 2, 0, 0, 0, 0, 1, 1};
  S.Blas = buildBlas(G);
  // Instance 0: rotate 90 degrees about X (y -> z, z -> -y) and translate.
  std::array<float, 12> Rot = {1, 0, 0, 10, 0, 0, -1, 0, 0, 1, 0, 0};
  // Instance 1: uniform scale 0.5, translated in Y.
  std::array<float, 12> Scale = {0.5f, 0, 0, 0, 0, 0.5f, 0, 20, 0, 0, 0.5f, 0};
  S.finish({makeInstanceDesc(Rot, 100, 0xFF, 11, 0, BlasA),
            makeInstanceDesc(Scale, 200, 0xFF, 22, 0, BlasA)});

  // Instance 0's triangle spans object (0..2, 0..2, 1): world x 10..12,
  // y = -1, z 0..2. The object normal +Z maps to world -Y, so a +Y ray
  // sees the front face.
  QueryOutcome O = runQuery(S, makeRay({10.5f, -5, 0.5f}, {0, 1, 0}), 0, true);
  ASSERT_EQ(O.Status, CommittedStatus::TriangleHit);
  const HitState &H = O.Committed;
  EXPECT_FLOAT_EQ(H.T, 4.0f);
  EXPECT_EQ(H.InstanceIndex, 0u);
  EXPECT_EQ(H.InstanceId, 100u);
  EXPECT_EQ(H.SbtRecordOffset, 11u);
  EXPECT_TRUE(H.FrontFace);
  EXPECT_NEAR(H.Barycentrics[0], 0.25f, 1e-6f);
  EXPECT_NEAR(H.Barycentrics[1], 0.25f, 1e-6f);
  std::array<float, 3> ExpectedOrigin = {0.5f, 0.5f, 5};
  std::array<float, 3> ExpectedDir = {0, 0, -1};
  for (int A = 0; A < 3; ++A) {
    EXPECT_NEAR(H.ObjectRayOrigin[A], ExpectedOrigin[A], 1e-6f);
    EXPECT_NEAR(H.ObjectRayDirection[A], ExpectedDir[A], 1e-6f);
  }
  EXPECT_EQ(H.ObjectToWorld, Rot);
  std::array<float, 12> Inv = {1, 0, 0, -10, 0, 0, 1, 0, 0, -1, 0, 0};
  for (int I = 0; I < 12; ++I)
    EXPECT_NEAR(H.WorldToObject[I], Inv[I], 1e-6f) << I;
  std::array<float, 12> T4x3 = transpose3x4(Rot);
  EXPECT_EQ(T4x3[3 * 3 + 0], 10.0f); // Row 3 of the 4x3 is the translation.
  EXPECT_EQ(T4x3[1 * 3 + 2], 1.0f);
  // Position fetch returns the post-geometry-transform object positions.
  std::array<std::array<float, 3>, 3> Positions = {
      {{0, 0, 1}, {2, 0, 1}, {0, 2, 1}}};
  EXPECT_EQ(H.Positions, Positions);

  // Instance 1: scaled; world triangle (0..1, 20..21, z = 0.5).
  QueryOutcome O1 =
      runQuery(S, makeRay({0.25f, 20.25f, 10}, {0, 0, -1}), 0, true);
  ASSERT_EQ(O1.Status, CommittedStatus::TriangleHit);
  EXPECT_EQ(O1.Committed.InstanceIndex, 1u);
  EXPECT_EQ(O1.Committed.SbtRecordOffset, 22u);
  EXPECT_FLOAT_EQ(O1.Committed.T, 9.5f);
  EXPECT_TRUE(O1.Committed.FrontFace);
  EXPECT_NEAR(O1.Committed.ObjectRayDirection[2], -2.0f, 1e-6f);
}

TEST(TraversalTest, ClosestOfOverlappingInstances) {
  Scene S;
  S.Vertices = {-5, -5, 0, 5, -5, 0, -5, 5, 0}; // Covers (-1, -1).
  GeometryDesc G = triangleGeometry(S.Vertices);
  S.Blas = buildBlas(G);
  std::vector<InstanceDesc> Instances;
  for (int I = 0; I < 20; ++I)
    Instances.push_back(makeInstanceDesc(translation(0, 0, float((I * 7) % 20)),
                                         I, 0xFF, 0, 0, BlasA));
  S.finish(Instances);
  QueryOutcome O = runQuery(S, makeRay({-1, -1, -3}, {0, 0, 1}), 0, true);
  ASSERT_EQ(O.Status, CommittedStatus::TriangleHit);
  EXPECT_EQ(O.Committed.InstanceIndex, 0u); // Z = 0.
  EXPECT_FLOAT_EQ(O.Committed.T, 3.0f);
  QueryOutcome Down = runQuery(S, makeRay({-1, -1, 30}, {0, 0, -1}), 0, true);
  ASSERT_EQ(Down.Status, CommittedStatus::TriangleHit);
  EXPECT_FLOAT_EQ(Down.Committed.T, 11.0f); // Z = 19.
  // Accept-first-hit ends after the first commit with some hit.
  QueryOutcome First = runQuery(S, makeRay({-1, -1, -3}, {0, 0, 1}),
                                RayFlagAcceptFirstHitAndEndSearch, true);
  EXPECT_EQ(First.Status, CommittedStatus::TriangleHit);
}

TEST(TraversalTest, AcceptFirstHitStopsAfterNonOpaqueCommit) {
  Scene S;
  S.Vertices = {-5, -5, 0, 5, -5, 0, -5, 5, 0}; // Covers (-1, -1).
  GeometryDesc G = triangleGeometry(S.Vertices, 0);
  S.Blas = buildBlas(G);
  S.finish({makeInstanceDesc(translation(0, 0, 1), 0, 0xFF, 0, 0, BlasA),
            makeInstanceDesc(translation(0, 0, 2), 1, 0xFF, 0, 0, BlasA),
            makeInstanceDesc(translation(0, 0, 3), 2, 0xFF, 0, 0, BlasA)});
  Ray R = makeRay({-1, -1, 0}, {0, 0, 1});
  EXPECT_EQ(runQuery(S, R, 0, false).Candidates, 3u);
  QueryOutcome O = runQuery(S, R, RayFlagAcceptFirstHitAndEndSearch, true);
  EXPECT_EQ(O.Candidates, 1u);
  EXPECT_EQ(O.Status, CommittedStatus::TriangleHit);
  // Committing shrinks TCurrent: with commits, later farther candidates
  // are not generated, so only nearer-or-equal ones appear.
  QueryOutcome All = runQuery(S, R, 0, true);
  EXPECT_EQ(All.Status, CommittedStatus::TriangleHit);
  EXPECT_FLOAT_EQ(All.Committed.T, 1.0f);
}

TEST(TraversalTest, ProceduralCandidatesAndCommit) {
  Scene S;
  S.Boxes = {0, 0, 0, 1, 1, 1, 0, 0, 4, 1, 1, 5};
  GeometryDesc G = aabbGeometry(S.Boxes);
  S.Blas = buildBlas(G);
  S.finish({makeInstanceDesc(identity3x4(), 9, 0xFF, 0, 0, BlasA)});
  Ray R = makeRay({0.5f, 0.5f, -1}, {0, 0, 1}, 0.0f, 100.0f);

  RayQuery Q;
  Q.initialize(S.Tlas, &S.Resolver, 0, 0xFF, R);
  // Before any commit, the committed T (CommittedRayT()) is TMax.
  EXPECT_FLOAT_EQ(Q.getCommitted().T, 100.0f);
  std::set<uint32_t> Seen;
  while (Q.proceed()) {
    ASSERT_EQ(Q.getCandidateType(), CandidateType::ProceduralPrimitive);
    EXPECT_FALSE(Q.getCandidate().Opaque);
    EXPECT_EQ(Q.getCandidate().InstanceId, 9u);
    uint32_t P = Q.getCandidate().PrimitiveIndex;
    Seen.insert(P);
    // Out-of-range commits are ignored.
    Q.commitProceduralPrimitiveHit(-1.0f);
    Q.commitProceduralPrimitiveHit(1000.0f);
    EXPECT_EQ(Q.getCommittedStatus(), CommittedStatus::Nothing);
    Q.commitProceduralPrimitiveHit(P == 0 ? 1.5f : 5.5f);
  }
  EXPECT_EQ(Q.getCommittedStatus(), CommittedStatus::ProceduralPrimitiveHit);
  EXPECT_FLOAT_EQ(Q.getCommitted().T, 1.5f);
  EXPECT_EQ(Q.getCommitted().PrimitiveIndex, 0u);
  EXPECT_FLOAT_EQ(Q.getCurrentT(), 1.5f);
  EXPECT_TRUE(Seen.count(0));

  // Abort keeps the committed hit and ends the query.
  Q.initialize(S.Tlas, &S.Resolver, 0, 0xFF, R);
  ASSERT_TRUE(Q.proceed());
  Q.commitProceduralPrimitiveHit(5.0f);
  Q.abort();
  EXPECT_FALSE(Q.proceed());
  EXPECT_TRUE(Q.isFinished());
  EXPECT_EQ(Q.getCommittedStatus(), CommittedStatus::ProceduralPrimitiveHit);
  EXPECT_FLOAT_EQ(Q.getCommitted().T, 5.0f);
  // Commits after the query finished are ignored.
  Q.commitProceduralPrimitiveHit(4.5f);
  EXPECT_FLOAT_EQ(Q.getCommitted().T, 5.0f);

  // An AABB behind TMax is not a candidate.
  Q.initialize(S.Tlas, &S.Resolver, 0, 0xFF,
               makeRay({0.5f, 0.5f, -1}, {0, 0, 1}, 0.0f, 0.5f));
  EXPECT_FALSE(Q.proceed());
}

/// Records every callback; behaviour configured per test.
struct RecordingCallbacks : TraceCallbacks {
  AnyHitResult Result = AnyHitResult::Accept;
  // Per procedural candidate: hits to report as (t, hit kind).
  std::vector<std::pair<float, uint32_t>> Reports;
  std::vector<std::tuple<uint32_t, uint32_t, uint32_t>> AnyHits;
  std::vector<float> AnyHitT;
  std::vector<uint32_t> AnyHitKinds;
  unsigned Intersections = 0;
  unsigned ReportsAccepted = 0;

  AnyHitResult anyHit(const RayQuery &, const HitState &C) override {
    AnyHits.emplace_back(C.InstanceIndex, C.GeometryIndex, C.PrimitiveIndex);
    AnyHitT.push_back(C.T);
    AnyHitKinds.push_back(C.HitKind);
    return Result;
  }
  void intersection(const RayQuery &, HitReporter &Reporter) override {
    ++Intersections;
    for (auto [T, Kind] : Reports) {
      if (Reporter.reportHit(T, Kind))
        ++ReportsAccepted;
      if (Reporter.shouldTerminate())
        return;
    }
  }
};

TEST(TraversalTest, TraceRayAnyHitResults) {
  Scene S;
  S.Vertices = {-5, -5, 0, 5, -5, 0, -5, 5, 0}; // Covers (-1, -1).
  GeometryDesc G = triangleGeometry(S.Vertices, 0);
  S.Blas = buildBlas(G);
  S.finish({makeInstanceDesc(translation(0, 0, 3), 0, 0xFF, 0, 0, BlasA),
            makeInstanceDesc(translation(0, 0, 1), 1, 0xFF, 0, 0, BlasA),
            makeInstanceDesc(translation(0, 0, 2), 2, 0xFF, 0, 0, BlasA)});
  Ray R = makeRay({-1, -1, 0}, {0, 0, 1});
  RayQuery Q;

  RecordingCallbacks Ignore;
  Ignore.Result = AnyHitResult::Ignore;
  Q.initialize(S.Tlas, &S.Resolver, 0, 0xFF, R);
  traceRay(Q, Ignore);
  EXPECT_EQ(Q.getCommittedStatus(), CommittedStatus::Nothing);
  EXPECT_EQ(Ignore.AnyHits.size(), 3u);

  RecordingCallbacks Accept;
  Q.initialize(S.Tlas, &S.Resolver, 0, 0xFF, R);
  traceRay(Q, Accept);
  ASSERT_EQ(Q.getCommittedStatus(), CommittedStatus::TriangleHit);
  EXPECT_FLOAT_EQ(Q.getCommitted().T, 1.0f);
  EXPECT_EQ(Q.getCommitted().InstanceIndex, 1u);
  EXPECT_LE(Accept.AnyHits.size(), 3u);

  RecordingCallbacks End;
  End.Result = AnyHitResult::AcceptAndEndSearch;
  Q.initialize(S.Tlas, &S.Resolver, 0, 0xFF, R);
  traceRay(Q, End);
  EXPECT_EQ(End.AnyHits.size(), 1u);
  EXPECT_EQ(Q.getCommittedStatus(), CommittedStatus::TriangleHit);
  EXPECT_EQ(Q.getCommitted().InstanceIndex, std::get<0>(End.AnyHits[0]));

  // Opaque geometry never calls any-hit.
  RecordingCallbacks Opaque;
  Q.initialize(S.Tlas, &S.Resolver, RayFlagForceOpaque, 0xFF, R);
  traceRay(Q, Opaque);
  EXPECT_TRUE(Opaque.AnyHits.empty());
  EXPECT_FLOAT_EQ(Q.getCommitted().T, 1.0f);
}

TEST(TraversalTest, TraceRayIntersectionReportHit) {
  for (uint32_t GeomFlags : {0u, uint32_t(GeometryOpaque)}) {
    Scene S;
    S.Boxes = {0, 0, 0, 1, 1, 1};
    GeometryDesc G = aabbGeometry(S.Boxes, GeomFlags);
    S.Blas = buildBlas(G);
    S.finish({makeInstanceDesc(identity3x4(), 0, 0xFF, 0, 0, BlasA)});
    Ray R = makeRay({0.5f, 0.5f, -1}, {0, 0, 1}, 0.5f, 10.0f);
    RayQuery Q;

    RecordingCallbacks CB;
    // Out of range (below TMin, above TMax), then 3.0, then a nearer 2.0,
    // then a farther 2.5 that is now beyond TCurrent.
    CB.Reports = {{0.25f, 1}, {11.0f, 2}, {3.0f, 3}, {2.0f, 4}, {2.5f, 5}};
    Q.initialize(S.Tlas, &S.Resolver, 0, 0xFF, R);
    traceRay(Q, CB);
    EXPECT_EQ(CB.Intersections, 1u);
    EXPECT_EQ(CB.ReportsAccepted, 2u);
    ASSERT_EQ(Q.getCommittedStatus(), CommittedStatus::ProceduralPrimitiveHit);
    EXPECT_FLOAT_EQ(Q.getCommitted().T, 2.0f);
    EXPECT_EQ(Q.getCommitted().HitKind, 4u);
    if (GeomFlags) {
      EXPECT_TRUE(CB.AnyHits.empty());
    } else {
      ASSERT_EQ(CB.AnyHitT.size(), 2u);
      EXPECT_EQ(CB.AnyHitT[0], 3.0f);
      EXPECT_EQ(CB.AnyHitKinds[0], 3u);
      EXPECT_EQ(CB.AnyHitT[1], 2.0f);
    }

    // Any-hit ignoring a report leaves nothing committed.
    RecordingCallbacks Ignore;
    Ignore.Result = AnyHitResult::Ignore;
    Ignore.Reports = {{3.0f, 1}};
    Q.initialize(S.Tlas, &S.Resolver, 0, 0xFF, R);
    traceRay(Q, Ignore);
    EXPECT_EQ(Q.getCommittedStatus(),
              GeomFlags ? CommittedStatus::ProceduralPrimitiveHit
                        : CommittedStatus::Nothing);

    // Accept-and-end (or the ray flag) terminates the intersection shader.
    RecordingCallbacks End;
    End.Result = AnyHitResult::AcceptAndEndSearch;
    End.Reports = {{3.0f, 1}, {2.0f, 2}};
    Q.initialize(S.Tlas, &S.Resolver,
                 GeomFlags ? RayFlagAcceptFirstHitAndEndSearch : 0, 0xFF, R);
    traceRay(Q, End);
    EXPECT_EQ(End.ReportsAccepted, 1u);
    EXPECT_FLOAT_EQ(Q.getCommitted().T, 3.0f);
  }
}

/// Any-hit runs at most once per primitive and ray, so geometries with
/// NO_DUPLICATE_ANYHIT are always satisfied.
TEST(TraversalTest, AnyHitAtMostOncePerPrimitive) {
  Rng R(23);
  Scene S;
  for (int I = 0; I < 600; ++I) {
    float CX = R.uniform(-2, 2), CY = R.uniform(-2, 2), CZ = R.uniform(0, 10);
    for (int K = 0; K < 3; ++K) {
      S.Vertices.push_back(CX + R.uniform(-1.5f, 1.5f));
      S.Vertices.push_back(CY + R.uniform(-1.5f, 1.5f));
      S.Vertices.push_back(CZ + R.uniform(-0.5f, 0.5f));
    }
  }
  GeometryDesc G = triangleGeometry(S.Vertices, GeometryNoDuplicateAnyHit);
  S.Blas = buildBlas(G);
  S.finish({makeInstanceDesc(identity3x4(), 0, 0xFF, 0, 0, BlasA),
            makeInstanceDesc(translation(0.5f, 0, 0), 1, 0xFF, 0, 0, BlasA)});
  for (int I = 0; I < 200; ++I) {
    RecordingCallbacks CB;
    CB.Result = AnyHitResult::Ignore;
    RayQuery Q;
    Q.initialize(S.Tlas, &S.Resolver, 0, 0xFF,
                 makeRay({R.uniform(-1, 1), R.uniform(-1, 1), -1},
                         {R.uniform(-0.1f, 0.1f), R.uniform(-0.1f, 0.1f), 1}));
    traceRay(Q, CB);
    std::set<std::tuple<uint32_t, uint32_t, uint32_t>> Unique(
        CB.AnyHits.begin(), CB.AnyHits.end());
    EXPECT_EQ(Unique.size(), CB.AnyHits.size());
    for (const auto &H : CB.AnyHits)
      EXPECT_EQ(std::get<1>(H), 0u);
  }
}

TEST(TraversalTest, InactiveAndInvalidInstancesAreSkipped) {
  Scene S;
  S.Vertices = {-5, -5, 0, 5, -5, 0, -5, 5, 0}; // Covers (-1, -1).
  GeometryDesc G = triangleGeometry(S.Vertices);
  S.Blas = buildBlas(G);
  std::array<float, 12> Singular = {1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 1};
  S.finish({makeInstanceDesc(translation(0, 0, 1), 0, 0xFF, 0, 0, 0),
            makeInstanceDesc(Singular, 1, 0xFF, 0, 0, BlasA),
            makeInstanceDesc(translation(0, 0, 3), 2, 0xFF, 0, 0, 0xDEAD000),
            makeInstanceDesc(translation(0, 0, 4), 3, 0xFF, 0, 0, BlasA)});
  QueryOutcome O = runQuery(S, makeRay({-1, -1, -1}, {0, 0, 1}), 0, true);
  ASSERT_EQ(O.Status, CommittedStatus::TriangleHit);
  EXPECT_EQ(O.Committed.InstanceIndex, 3u);
  EXPECT_FLOAT_EQ(O.Committed.T, 5.0f);
  // A TLAS traced without a resolver finds nothing.
  RayQuery Q;
  Q.initialize(S.Tlas, nullptr, 0, 0xFF, makeRay({-1, -1, -1}, {0, 0, 1}));
  EXPECT_FALSE(Q.proceed());
  EXPECT_EQ(Q.getCommittedStatus(), CommittedStatus::Nothing);
  // A resolver returning a TLAS where a BLAS is expected is skipped.
  S.Resolver.Structures[BlasA] = &S.Tlas;
  EXPECT_EQ(runQuery(S, makeRay({-1, -1, -1}, {0, 0, 1}), 0, true).Status,
            CommittedStatus::Nothing);
}

TEST(TraversalTest, InactivePrimitivesNeverHit) {
  float NaN = std::nanf("");
  Scene S;
  S.Vertices = {NaN, 0, 0, 1, 0, 0, 0, 1, 0, // inactive (vertex 0 X NaN)
                0,   0, 1, 1, 0, 1, 0, 1, 1};
  GeometryDesc G = triangleGeometry(S.Vertices);
  S.Blas = buildBlas(G);
  S.finish({makeInstanceDesc(identity3x4(), 0, 0xFF, 0, 0, BlasA)});
  QueryOutcome O = runQuery(S, DownZ, 0, true);
  ASSERT_EQ(O.Status, CommittedStatus::TriangleHit);
  EXPECT_EQ(O.Committed.PrimitiveIndex, 1u);
  EXPECT_FLOAT_EQ(O.Committed.T, 2.0f);

  Scene A;
  A.Boxes = {NaN, 0, 0, 1, 1, 1, 0, 0, 2, 1, 1, 3};
  GeometryDesc AG = aabbGeometry(A.Boxes);
  A.Blas = buildBlas(AG);
  A.finish({makeInstanceDesc(identity3x4(), 0, 0xFF, 0, 0, BlasA)});
  RayQuery Q;
  Q.initialize(A.Tlas, &A.Resolver, 0, 0xFF,
               makeRay({0.5f, 0.5f, -1}, {0, 0, 1}));
  unsigned N = 0;
  while (Q.proceed()) {
    ++N;
    EXPECT_EQ(Q.getCandidate().PrimitiveIndex, 1u);
  }
  EXPECT_EQ(N, 1u);
}

/// Double-precision Moller-Trumbore reference.
bool referenceTriangle(const float *V, const double O[3], const double D[3],
                       double &T, double &MinBary) {
  double E1[3], E2[3], P[3], S[3], Q[3];
  for (int A = 0; A < 3; ++A) {
    E1[A] = double(V[3 + A]) - V[A];
    E2[A] = double(V[6 + A]) - V[A];
    S[A] = O[A] - V[A];
  }
  P[0] = D[1] * E2[2] - D[2] * E2[1];
  P[1] = D[2] * E2[0] - D[0] * E2[2];
  P[2] = D[0] * E2[1] - D[1] * E2[0];
  double Det = E1[0] * P[0] + E1[1] * P[1] + E1[2] * P[2];
  if (std::fabs(Det) < 1e-12)
    return false;
  double U = (S[0] * P[0] + S[1] * P[1] + S[2] * P[2]) / Det;
  Q[0] = S[1] * E1[2] - S[2] * E1[1];
  Q[1] = S[2] * E1[0] - S[0] * E1[2];
  Q[2] = S[0] * E1[1] - S[1] * E1[0];
  double W = (D[0] * Q[0] + D[1] * Q[1] + D[2] * Q[2]) / Det;
  T = (E2[0] * Q[0] + E2[1] * Q[1] + E2[2] * Q[2]) / Det;
  MinBary = std::min({U, W, 1 - U - W});
  return MinBary >= 0;
}

/// Random two-level scenes: the BVH traversal agrees with a brute-force
/// loop over every instance and triangle whenever the reference answer is
/// unambiguous (not within a tolerance of an edge or of a second hit).
TEST(TraversalTest, MatchesBruteForceReference) {
  Rng R(99);
  unsigned Compared = 0, Hits = 0;
  for (int SceneIndex = 0; SceneIndex < 12; ++SceneIndex) {
    std::vector<float> VA, VB;
    for (int I = 0; I < 300 * 9; ++I)
      VA.push_back(R.uniform(-3, 3));
    for (int I = 0; I < 50; ++I) {
      float CX = R.uniform(-3, 3), CY = R.uniform(-3, 3), CZ = R.uniform(-3, 3);
      for (int K = 0; K < 3; ++K) {
        VB.push_back(CX + R.uniform(-0.4f, 0.4f));
        VB.push_back(CY + R.uniform(-0.4f, 0.4f));
        VB.push_back(CZ + R.uniform(-0.4f, 0.4f));
      }
    }
    GeometryDesc GA = triangleGeometry(VA), GB = triangleGeometry(VB);
    Blob BlobA = buildBlas(GA), BlobB = buildBlas(GB);
    MapResolver Resolver;
    Resolver.Structures[BlasA] = &BlobA;
    Resolver.Structures[BlasB] = &BlobB;
    std::vector<InstanceDesc> Instances;
    std::vector<const std::vector<float> *> InstanceVerts;
    for (int I = 0; I < 8; ++I) {
      // Random rotation (from a random unit quaternion), scale and offset.
      float Q[4];
      double Len = 0;
      for (float &C : Q) {
        C = R.uniform(-1, 1);
        Len += C * C;
      }
      for (float &C : Q)
        C = float(C / std::sqrt(Len));
      float Sc = R.uniform(0.5f, 2.0f);
      float W = Q[0], X = Q[1], Y = Q[2], Z = Q[3];
      std::array<float, 12> M = {
          Sc * (1 - 2 * (Y * Y + Z * Z)), Sc * 2 * (X * Y - Z * W),
          Sc * 2 * (X * Z + Y * W),       R.uniform(-8, 8),
          Sc * 2 * (X * Y + Z * W),       Sc * (1 - 2 * (X * X + Z * Z)),
          Sc * 2 * (Y * Z - X * W),       R.uniform(-8, 8),
          Sc * 2 * (X * Z - Y * W),       Sc * 2 * (Y * Z + X * W),
          Sc * (1 - 2 * (X * X + Y * Y)), R.uniform(-8, 8)};
      bool UseA = R.below(2);
      Instances.push_back(
          makeInstanceDesc(M, I, 0xFF, 0, 0, UseA ? BlasA : BlasB));
      InstanceVerts.push_back(UseA ? &VA : &VB);
    }
    Blob Tlas = buildTlas(Instances, Resolver);

    for (int RayIndex = 0; RayIndex < 400; ++RayIndex) {
      std::array<float, 3> O = {R.uniform(-15, 15), R.uniform(-15, 15),
                                R.uniform(-15, 15)};
      std::array<float, 3> Target = {R.uniform(-8, 8), R.uniform(-8, 8),
                                     R.uniform(-8, 8)};
      std::array<float, 3> D = {Target[0] - O[0], Target[1] - O[1],
                                Target[2] - O[2]};
      // Reference: transform the triangles to world space in double.
      // NearEdgeT is the nearest crossing within a tolerance of an edge;
      // SecondT the second-nearest clean hit.
      double BestT = 1e30, SecondT = 1e30, NearEdgeT = 1e30;
      int BestInst = -1, BestPrim = -1;
      double DO[3] = {O[0], O[1], O[2]}, DD[3] = {D[0], D[1], D[2]};
      for (size_t I = 0; I < Instances.size(); ++I) {
        const float *M = Instances[I].Transform;
        const std::vector<float> &V = *InstanceVerts[I];
        for (size_t P = 0; P < V.size() / 9; ++P) {
          float WV[9];
          for (int K = 0; K < 3; ++K)
            for (int Row = 0; Row < 3; ++Row)
              WV[K * 3 + Row] =
                  float(double(M[Row * 4]) * V[P * 9 + K * 3] +
                        double(M[Row * 4 + 1]) * V[P * 9 + K * 3 + 1] +
                        double(M[Row * 4 + 2]) * V[P * 9 + K * 3 + 2] +
                        M[Row * 4 + 3]);
          double T = -1, Margin = -1;
          bool Hit = referenceTriangle(WV, DO, DD, T, Margin);
          if (T < 0)
            continue;
          if (std::fabs(Margin) < 1e-3) {
            NearEdgeT = std::min(NearEdgeT, T);
            continue;
          }
          if (!Hit)
            continue;
          if (T < BestT) {
            SecondT = BestT;
            BestT = T;
            BestInst = int(I);
            BestPrim = int(P);
          } else {
            SecondT = std::min(SecondT, T);
          }
        }
      }
      double Tolerance = 1e-3 * std::max(1.0, BestT < 1e29 ? BestT : 1.0);
      if (NearEdgeT <= BestT + Tolerance ||
          (BestInst >= 0 && (SecondT - BestT < Tolerance || BestT < Tolerance)))
        continue; // Ambiguous.
      ClosestHit Got = closestHit(Tlas, Resolver, makeRay(O, D));
      ++Compared;
      ASSERT_EQ(Got.Hit, BestInst >= 0)
          << "scene " << SceneIndex << " ray " << RayIndex;
      if (!Got.Hit)
        continue;
      ++Hits;
      EXPECT_EQ(Got.State.InstanceIndex, uint32_t(BestInst));
      EXPECT_EQ(Got.State.PrimitiveIndex, uint32_t(BestPrim));
      EXPECT_NEAR(Got.State.T, BestT, 1e-3 * std::max(1.0, BestT));
    }
  }
  EXPECT_GT(Compared, 2500u);
  EXPECT_GT(Hits, 500u);
}

/// Random AABB scenes: the set of procedural candidates matches a
/// brute-force slab test (away from box faces).
TEST(TraversalTest, ProceduralCandidatesMatchBruteForce) {
  Rng R(3);
  std::vector<float> Boxes;
  for (int I = 0; I < 400; ++I) {
    float C[3] = {R.uniform(-5, 5), R.uniform(-5, 5), R.uniform(-5, 5)};
    for (int A = 0; A < 3; ++A)
      Boxes.push_back(C[A] - R.uniform(0.05f, 0.5f));
    for (int A = 0; A < 3; ++A)
      Boxes.push_back(C[A] + R.uniform(0.05f, 0.5f));
  }
  Scene S;
  S.Boxes = Boxes;
  GeometryDesc G = aabbGeometry(S.Boxes);
  S.Blas = buildBlas(G);
  S.finish({makeInstanceDesc(identity3x4(), 0, 0xFF, 0, 0, BlasA)});
  unsigned Compared = 0;
  for (int I = 0; I < 500; ++I) {
    std::array<float, 3> O = {R.uniform(-10, 10), R.uniform(-10, 10), -12};
    std::array<float, 3> D = {R.uniform(-0.5f, 0.5f), R.uniform(-0.5f, 0.5f),
                              1};
    std::set<uint32_t> Expected;
    bool Ambiguous = false;
    for (size_t B = 0; B < Boxes.size() / 6; ++B) {
      double Near = -1e30, Far = 1e30, Slack = 1e30;
      for (int A = 0; A < 3; ++A) {
        double T0 = (Boxes[B * 6 + A] - double(O[A])) / D[A];
        double T1 = (Boxes[B * 6 + 3 + A] - double(O[A])) / D[A];
        if (T0 > T1)
          std::swap(T0, T1);
        Near = std::max(Near, T0);
        Far = std::min(Far, T1);
      }
      Slack = Far - Near;
      if (std::fabs(Slack) < 1e-3) {
        Ambiguous = true;
        break;
      }
      if (Slack > 0 && Far >= 0)
        Expected.insert(B);
    }
    if (Ambiguous)
      continue;
    RayQuery Q;
    Q.initialize(S.Tlas, &S.Resolver, 0, 0xFF, makeRay(O, D));
    std::set<uint32_t> Got;
    while (Q.proceed())
      EXPECT_TRUE(Got.insert(Q.getCandidate().PrimitiveIndex).second);
    EXPECT_EQ(Got, Expected) << "ray " << I;
    ++Compared;
  }
  EXPECT_GT(Compared, 400u);
}

} // namespace
