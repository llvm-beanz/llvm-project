//===- BuilderTest.cpp - Acceleration structure builder tests -------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "RayTracingTestUtils.h"

#include <chrono>
#include <cmath>
#include <cstdio>

using namespace feme::raytracing;
using namespace feme::raytracing::test;

namespace {

constexpr uint64_t BlasA = 0x10000;

/// Random primitive data with a mix of distributions that stress the SAH
/// (uniform, coincident, collinear, huge and inactive values).
std::vector<float> randomData(Rng &R, unsigned Floats, unsigned Mode) {
  std::vector<float> Out(Floats);
  for (unsigned I = 0; I < Floats; ++I) {
    switch (Mode) {
    case 0:
      Out[I] = R.uniform(-10, 10);
      break;
    case 1: // Everything coincident.
      Out[I] = float(I % 6);
      break;
    case 2: // Clustered on a line.
      Out[I] = I % 3 == 0 ? R.uniform(-1000, 1000) : float(I % 6) * 0.01f;
      break;
    case 3: // Huge and tiny magnitudes, some inactive.
      Out[I] = R.below(10) == 0  ? std::nanf("")
               : R.below(4) == 0 ? R.uniform(-1, 1) * 1e30f
                                 : R.uniform(-1, 1) * 1e-30f;
      break;
    default: // Overflowing to infinity.
      Out[I] = R.below(3) == 0 ? INFINITY : R.uniform(-1, 1);
      break;
    }
  }
  return Out;
}

/// Makes AABB data well formed (min <= max) where it is finite.
void sortBoxes(std::vector<float> &Boxes) {
  for (size_t B = 0; B + 6 <= Boxes.size(); B += 6)
    for (int A = 0; A < 3; ++A)
      if (Boxes[B + A] > Boxes[B + 3 + A])
        std::swap(Boxes[B + A], Boxes[B + 3 + A]);
}

/// Randomized: the prebuild bound is never exceeded, every blob passes
/// full validation within the depth cap, and builds are deterministic.
TEST(BuilderTest, PrebuildBoundNeverExceeded) {
  Rng R(42);
  for (int Iter = 0; Iter < 300; ++Iter) {
    bool Boxes = R.below(2);
    unsigned GeomCount = 1 + R.below(4);
    std::vector<std::vector<float>> Data(GeomCount);
    std::vector<GeometryDesc> Geoms;
    for (unsigned G = 0; G < GeomCount; ++G) {
      unsigned Count = R.below(4) == 0 ? R.below(3) : R.below(300);
      Data[G] = randomData(R, Count * (Boxes ? 6 : 9), R.below(5));
      if (Boxes) {
        sortBoxes(Data[G]);
        Geoms.push_back(aabbGeometry(Data[G], R.below(4)));
      } else {
        Geoms.push_back(triangleGeometry(Data[G], R.below(4)));
      }
    }
    BuildInputs In;
    In.Geometries = Geoms;
    In.Flags = R.below(64);
    llvm::Expected<PrebuildInfo> Info = getPrebuildInfo(In);
    ASSERT_THAT_EXPECTED(Info, llvm::Succeeded());
    EXPECT_GE(Info->ScratchDataSize, 1u);
    EXPECT_GE(Info->UpdateScratchDataSize, 1u);
    Blob Out(Info->ResultDataMaxSize);
    llvm::Expected<uint64_t> Used = buildAccelerationStructure(In, Out);
    ASSERT_THAT_EXPECTED(Used, llvm::Succeeded());
    ASSERT_LE(*Used, Info->ResultDataMaxSize) << "iteration " << Iter;
    llvm::Expected<BlobHeader> H = validateBlob(
        llvm::ArrayRef(Out).take_front(*Used), ValidationLevel::Full);
    ASSERT_THAT_EXPECTED(H, llvm::Succeeded()) << "iteration " << Iter;
    EXPECT_LE(H->MaxDepth, MaxTreeDepth);
    EXPECT_EQ(H->Flags, In.Flags);
    EXPECT_THAT_EXPECTED(getUsedSize(Out), llvm::HasValue(*Used));

    // Byte-identical when rebuilt into a dirty buffer.
    Blob Again(Info->ResultDataMaxSize, 0xEE);
    ASSERT_THAT_EXPECTED(buildAccelerationStructure(In, Again),
                         llvm::HasValue(*Used));
    EXPECT_TRUE(std::equal(Out.begin(), Out.begin() + *Used, Again.begin()));

    // Any smaller destination than the used size is rejected.
    Blob Small(*Used - 1);
    EXPECT_THAT_EXPECTED(buildAccelerationStructure(In, Small), llvm::Failed());
  }
}

TEST(BuilderTest, TopLevelPrebuildBoundNeverExceeded) {
  Rng R(7);
  std::vector<float> Verts = randomData(R, 9 * 50, 0);
  GeometryDesc G = triangleGeometry(Verts);
  Blob Blas = buildBlas(G);
  MapResolver Resolver;
  Resolver.Structures[BlasA] = &Blas;
  for (int Iter = 0; Iter < 100; ++Iter) {
    std::vector<InstanceDesc> Instances;
    unsigned Count = R.below(4) == 0 ? R.below(2) : R.below(200);
    for (unsigned I = 0; I < Count; ++I) {
      std::array<float, 12> M;
      for (float &F : M)
        F = R.below(8) == 0 ? 0.0f : R.uniform(-5, 5);
      uint64_t Address = R.below(6) == 0 ? R.next() : BlasA;
      Instances.push_back(makeInstanceDesc(M, R.next(), R.next(), R.next(),
                                           R.below(16), Address));
    }
    Blob Tlas = buildTlas(Instances, Resolver, BuildAllowUpdate);
    llvm::Expected<BlobHeader> H = validateBlob(Tlas, ValidationLevel::Full);
    ASSERT_THAT_EXPECTED(H, llvm::Succeeded());
    EXPECT_EQ(H->RecordCount, Count);
    EXPECT_EQ(H->PrimitiveCount, Count);
    EXPECT_THAT_EXPECTED(getBottomLevelPointerCount(Tlas),
                         llvm::HasValue(Count));
  }
}

/// A heightfield mesh in several encodings must give identical hits.
TEST(BuilderTest, IndexedAndEncodedGeometryMatchesFloat) {
  constexpr int N = 12;
  std::vector<float> Positions;
  for (int Y = 0; Y <= N; ++Y)
    for (int X = 0; X <= N; ++X)
      Positions.insert(Positions.end(),
                       {X * 0.5f, Y * 0.5f, ((X * 7 + Y * 3) % 5) * 0.25f});
  std::vector<uint32_t> Indices32;
  for (int Y = 0; Y < N; ++Y)
    for (int X = 0; X < N; ++X) {
      uint32_t V00 = Y * (N + 1) + X, V10 = V00 + 1, V01 = V00 + N + 1,
               V11 = V01 + 1;
      Indices32.insert(Indices32.end(), {V00, V10, V01, V10, V11, V01});
    }
  std::vector<uint16_t> Indices16(Indices32.begin(), Indices32.end());
  std::vector<float> Expanded;
  for (uint32_t I : Indices32)
    Expanded.insert(Expanded.end(), Positions.begin() + I * 3,
                    Positions.begin() + I * 3 + 3);
  // Half-float vertices in a padded 12-byte stride (all values are exact
  // in half precision).
  std::vector<uint8_t> Halves;
  auto ToHalf = [](float F) -> uint16_t {
    if (F == 0)
      return 0;
    int E;
    float M = std::frexp(F, &E); // F = M * 2^E, M in [0.5, 1).
    return uint16_t(((E - 1 + 15) << 10) |
                    (uint32_t((M * 2 - 1) * 1024.0f) & 0x3FF));
  };
  for (size_t V = 0; V < Positions.size() / 3; ++V) {
    for (int A = 0; A < 3; ++A) {
      uint16_t H = ToHalf(Positions[V * 3 + A]);
      Halves.push_back(H & 0xFF);
      Halves.push_back(H >> 8);
    }
    Halves.insert(Halves.end(), {0, 0, 0xAB, 0xCD, 0xEF, 0x01});
  }

  GeometryDesc Plain = triangleGeometry(Expanded);
  GeometryDesc I32 = triangleGeometry(Positions);
  I32.Triangles.IndexData = bytesOf(Indices32);
  I32.Triangles.Indices = IndexFormat::UInt32;
  I32.Triangles.TriangleCount = Indices32.size() / 3;
  GeometryDesc I16 = I32;
  I16.Triangles.IndexData = bytesOf(Indices16);
  I16.Triangles.Indices = IndexFormat::UInt16;
  GeometryDesc Half = I16;
  Half.Triangles.VertexData = Halves;
  Half.Triangles.VertexStride = 12;
  Half.Triangles.Format = VertexFormat::R16G16B16A16Float;
  // Tightly packed XYZ halves: the unread W of the last vertex may be absent.
  std::vector<uint8_t> PackedHalves;
  for (size_t V = 0; V < Halves.size() / 12; ++V)
    PackedHalves.insert(PackedHalves.end(), Halves.begin() + V * 12,
                        Halves.begin() + V * 12 + 6);
  GeometryDesc Packed = Half;
  Packed.Triangles.VertexData = PackedHalves;
  Packed.Triangles.VertexStride = 6;

  std::vector<Blob> Blobs;
  for (const GeometryDesc &G : {Plain, I32, I16, Half, Packed})
    Blobs.push_back(buildBlas(G));
  // Identical primitive records give byte-identical blobs.
  for (size_t I = 1; I < Blobs.size(); ++I)
    EXPECT_EQ(Blobs[I], Blobs[0]) << "encoding " << I;

  // An out-of-range index or a truncated vertex span makes just the
  // affected triangle inactive.
  std::vector<uint32_t> BadIndices = Indices32;
  BadIndices[4] = 100000;
  GeometryDesc Bad = I32;
  Bad.Triangles.IndexData = bytesOf(BadIndices);
  Blob BadBlob = buildBlas(Bad);
  llvm::Expected<BlobHeader> H = validateBlob(BadBlob, ValidationLevel::Full);
  ASSERT_THAT_EXPECTED(H, llvm::Succeeded());
  EXPECT_EQ(H->RecordCount, Indices32.size() / 3 - 1);
  EXPECT_EQ(H->PrimitiveCount, Indices32.size() / 3);
  GeometryDesc Short = Plain;
  Short.Triangles.VertexData = Short.Triangles.VertexData.drop_back(4);
  Blob ShortBlob = buildBlas(Short);
  H = validateBlob(ShortBlob, ValidationLevel::Full);
  ASSERT_THAT_EXPECTED(H, llvm::Succeeded());
  EXPECT_EQ(H->RecordCount, Indices32.size() / 3 - 1);
}

TEST(BuilderTest, ArrayOfPointersMatchesArray) {
  std::vector<float> Verts = {0, 0, 0, 1, 0, 0, 0, 1, 0};
  GeometryDesc G = triangleGeometry(Verts);
  Blob Blas = buildBlas(G);
  MapResolver Resolver;
  Resolver.Structures[BlasA] = &Blas;
  std::vector<InstanceDesc> Instances;
  std::vector<uint64_t> Pointers;
  for (int I = 0; I < 10; ++I) {
    Instances.push_back(makeInstanceDesc(translation(I * 2.0f, 0, 0), I, 0xFF,
                                         I * 3, 0, BlasA));
    uint64_t Address = 0x900000 + (9 - I) * 0x100;
    std::vector<uint8_t> Bytes(64);
    std::memcpy(Bytes.data(), &Instances.back(), 64);
    Resolver.Memory[Address] = Bytes;
    Pointers.push_back(Address);
  }
  Blob ArrayBlob = buildTlas(Instances, Resolver);

  BuildInputs In;
  In.Kind = StructureKind::TopLevel;
  In.Instances.Data = bytesOf(Pointers);
  In.Instances.Layout = InstanceLayout::ArrayOfPointers;
  In.Instances.Count = Pointers.size();
  Blob PointerBlob = build(In, &Resolver);
  EXPECT_EQ(PointerBlob, ArrayBlob);

  // An unreadable pointer makes that instance inactive.
  Pointers[3] = 0xBAD;
  In.Instances.Data = bytesOf(Pointers);
  Blob Missing = build(In, &Resolver);
  ClosestHit Hit =
      closestHit(Missing, Resolver, makeRay({6.2f, 0.2f, -1}, {0, 0, 1}));
  EXPECT_FALSE(Hit.Hit);
  Hit = closestHit(Missing, Resolver, makeRay({8.2f, 0.2f, -1}, {0, 0, 1}));
  ASSERT_TRUE(Hit.Hit);
  EXPECT_EQ(Hit.State.InstanceId, 4u);
  EXPECT_EQ(Hit.State.SbtRecordOffset, 12u);
}

TEST(BuilderTest, EmptyStructures) {
  BuildInputs Empty;
  Blob EmptyBlas = build(Empty);
  llvm::Expected<BlobHeader> H = validateBlob(EmptyBlas, ValidationLevel::Full);
  ASSERT_THAT_EXPECTED(H, llvm::Succeeded());
  EXPECT_EQ(H->NodeCount, 0u);

  std::vector<float> NoVerts;
  GeometryDesc G = triangleGeometry(NoVerts);
  Blob ZeroPrims = buildBlas(G);
  MapResolver Resolver;
  Resolver.Structures[BlasA] = &ZeroPrims;
  Blob Tlas = buildTlas({makeInstanceDesc(identity3x4(), 0, 0xFF, 0, 0, BlasA)},
                        Resolver);
  EXPECT_FALSE(closestHit(Tlas, Resolver, makeRay({0, 0, -1}, {0, 0, 1})).Hit);
  Blob EmptyTlas = buildTlas({}, Resolver);
  EXPECT_THAT_EXPECTED(validateBlob(EmptyTlas, ValidationLevel::Full),
                       llvm::Succeeded());
  EXPECT_FALSE(
      closestHit(EmptyTlas, Resolver, makeRay({0, 0, -1}, {0, 0, 1})).Hit);
}

/// Many coincident primitives force median splits; the depth stays under
/// the cap and traversal still reports every primitive exactly once.
TEST(BuilderTest, CoincidentPrimitivesStayWithinDepthCap) {
  std::vector<float> Verts;
  for (int I = 0; I < 5000; ++I)
    Verts.insert(Verts.end(), {0, 0, 0, 1, 0, 0, 0, 1, 0});
  GeometryDesc G = triangleGeometry(Verts, 0);
  Blob Blas = buildBlas(G);
  llvm::Expected<BlobHeader> H = validateBlob(Blas, ValidationLevel::Full);
  ASSERT_THAT_EXPECTED(H, llvm::Succeeded());
  EXPECT_LE(H->MaxDepth, MaxTreeDepth);
  MapResolver Resolver;
  Resolver.Structures[BlasA] = &Blas;
  Blob Tlas = buildTlas({makeInstanceDesc(identity3x4(), 0, 0xFF, 0, 0, BlasA)},
                        Resolver);
  RayQuery Q;
  Q.initialize(Tlas, &Resolver, 0, 0xFF, makeRay({0.2f, 0.2f, -1}, {0, 0, 1}));
  std::vector<bool> Seen(5000);
  unsigned Count = 0;
  while (Q.proceed()) {
    uint32_t P = Q.getCandidate().PrimitiveIndex;
    ASSERT_LT(P, 5000u);
    EXPECT_FALSE(Seen[P]);
    Seen[P] = true;
    ++Count;
  }
  EXPECT_EQ(Count, 5000u);
}

std::vector<float> perturb(const std::vector<float> &V, Rng &R, float Amount) {
  std::vector<float> Out = V;
  for (float &F : Out)
    F += R.uniform(-Amount, Amount);
  return Out;
}

void expectSameHits(const Blob &TlasA, const MapResolver &ResA,
                    const Blob &TlasB, const MapResolver &ResB, Rng &R,
                    unsigned Rays = 500) {
  unsigned Hits = 0;
  for (unsigned I = 0; I < Rays; ++I) {
    Ray Q = makeRay({R.uniform(-6, 6), R.uniform(-6, 6), -20},
                    {R.uniform(-0.3f, 0.3f), R.uniform(-0.3f, 0.3f), 1});
    ClosestHit A = closestHit(TlasA, ResA, Q), B = closestHit(TlasB, ResB, Q);
    EXPECT_TRUE(sameHit(A, B)) << "ray " << I;
    Hits += A.Hit;
  }
  EXPECT_GT(Hits, Rays / 10);
}

TEST(BuilderTest, RefitMatchesRebuild) {
  Rng R(1234);
  std::vector<float> Verts;
  for (int I = 0; I < 400; ++I) {
    float CX = R.uniform(-5, 5), CY = R.uniform(-5, 5), CZ = R.uniform(-5, 5);
    for (int K = 0; K < 3; ++K)
      Verts.insert(Verts.end(),
                   {CX + R.uniform(-0.8f, 0.8f), CY + R.uniform(-0.8f, 0.8f),
                    CZ + R.uniform(-0.8f, 0.8f)});
  }
  GeometryDesc G = triangleGeometry(Verts);
  Blob Source = buildBlas(G, BuildAllowUpdate);

  for (int Step = 0; Step < 4; ++Step) {
    std::vector<float> Moved = perturb(Verts, R, 2.0f);
    GeometryDesc MG = triangleGeometry(Moved);
    BuildInputs In;
    In.Flags = BuildAllowUpdate;
    In.Geometries = llvm::ArrayRef(&MG, 1);

    Blob Updated(Source.size() + 64, 0xCC);
    ASSERT_THAT_EXPECTED(updateAccelerationStructure(In, Source, Updated),
                         llvm::HasValue(Source.size()));
    Updated.resize(Source.size());
    ASSERT_THAT_EXPECTED(validateBlob(Updated, ValidationLevel::Full),
                         llvm::Succeeded());
    // In place gives the same bytes.
    Blob InPlace = Source;
    ASSERT_THAT_EXPECTED(updateAccelerationStructure(In, InPlace, InPlace),
                         llvm::Succeeded());
    EXPECT_EQ(InPlace, Updated);

    Blob Rebuilt = buildBlas(MG, BuildAllowUpdate);
    MapResolver RU, RR;
    RU.Structures[BlasA] = &Updated;
    RR.Structures[BlasA] = &Rebuilt;
    std::vector<InstanceDesc> Inst = {
        makeInstanceDesc(identity3x4(), 0, 0xFF, 0, 0, BlasA)};
    expectSameHits(buildTlas(Inst, RU), RU, buildTlas(Inst, RR), RR, R);
    // Chain further updates from the updated blob.
    Source = Updated;
  }
}

TEST(BuilderTest, TopLevelRefitMatchesRebuild) {
  Rng R(77);
  std::vector<float> Verts;
  for (int I = 0; I < 9 * 100; ++I)
    Verts.push_back(R.uniform(-1, 1));
  GeometryDesc G = triangleGeometry(Verts);
  Blob Blas = buildBlas(G);
  MapResolver Resolver;
  Resolver.Structures[BlasA] = &Blas;
  auto RandomInstances = [&](unsigned Seed) {
    Rng IR(Seed);
    std::vector<InstanceDesc> Out;
    for (int I = 0; I < 30; ++I) {
      float S = IR.uniform(0.5f, 2);
      std::array<float, 12> M = {S, 0, 0, IR.uniform(-5, 5),
                                 0, S, 0, IR.uniform(-5, 5),
                                 0, 0, S, IR.uniform(-5, 5)};
      Out.push_back(makeInstanceDesc(M, IR.below(100), 0xF0 | IR.below(16),
                                     IR.below(50), IR.below(16), BlasA));
    }
    return Out;
  };
  Blob Source = buildTlas(RandomInstances(1), Resolver, BuildAllowUpdate);
  std::vector<InstanceDesc> Next = RandomInstances(2);
  BuildInputs In;
  In.Kind = StructureKind::TopLevel;
  In.Flags = BuildAllowUpdate;
  In.Instances.Data = bytesOf(Next);
  In.Instances.Count = Next.size();
  Blob Updated = Source;
  ASSERT_THAT_EXPECTED(
      updateAccelerationStructure(In, Updated, Updated, &Resolver),
      llvm::Succeeded());
  Blob Rebuilt = buildTlas(Next, Resolver, BuildAllowUpdate);
  expectSameHits(Updated, Resolver, Rebuilt, Resolver, R);
}

TEST(BuilderTest, UpdateRejectsMismatchedInputs) {
  std::vector<float> Verts = {0, 0, 0, 1, 0, 0, 0, 1, 0,
                              0, 0, 1, 1, 0, 1, 0, 1, 1};
  GeometryDesc G = triangleGeometry(Verts);
  Blob NoUpdate = buildBlas(G);
  Blob Updatable = buildBlas(G, BuildAllowUpdate);
  BuildInputs In;
  In.Flags = BuildAllowUpdate;
  In.Geometries = llvm::ArrayRef(&G, 1);
  Blob Dest(Updatable.size());
  EXPECT_THAT_EXPECTED(updateAccelerationStructure(In, NoUpdate, Dest),
                       llvm::Failed());
  EXPECT_THAT_EXPECTED(updateAccelerationStructure(In, Updatable, Dest),
                       llvm::Succeeded());
  // Different primitive count, geometry flags, geometry count or kind.
  GeometryDesc Fewer = G;
  Fewer.Triangles.TriangleCount = 1;
  In.Geometries = llvm::ArrayRef(&Fewer, 1);
  EXPECT_THAT_EXPECTED(updateAccelerationStructure(In, Updatable, Dest),
                       llvm::Failed());
  GeometryDesc OtherFlags = G;
  OtherFlags.Flags = 0;
  In.Geometries = llvm::ArrayRef(&OtherFlags, 1);
  EXPECT_THAT_EXPECTED(updateAccelerationStructure(In, Updatable, Dest),
                       llvm::Failed());
  GeometryDesc Two[] = {G, G};
  In.Geometries = Two;
  EXPECT_THAT_EXPECTED(updateAccelerationStructure(In, Updatable, Dest),
                       llvm::Failed());
  BuildInputs Top;
  Top.Kind = StructureKind::TopLevel;
  EXPECT_THAT_EXPECTED(updateAccelerationStructure(Top, Updatable, Dest),
                       llvm::Failed());
  // Destination too small and corrupted source.
  In.Geometries = llvm::ArrayRef(&G, 1);
  Blob Small(Updatable.size() - 1);
  EXPECT_THAT_EXPECTED(updateAccelerationStructure(In, Updatable, Small),
                       llvm::Failed());
  Blob Corrupt = Updatable;
  Corrupt[0] ^= 1;
  EXPECT_THAT_EXPECTED(updateAccelerationStructure(In, Corrupt, Dest),
                       llvm::Failed());
}

TEST(BuilderTest, UpdateToInactivePrimitiveIsNeverHit) {
  std::vector<float> Verts = {0, 0, 0, 1, 0, 0, 0, 1, 0,
                              0, 0, 1, 1, 0, 1, 0, 1, 1};
  GeometryDesc G = triangleGeometry(Verts);
  Blob Blas = buildBlas(G, BuildAllowUpdate);
  std::vector<float> Moved = Verts;
  Moved[0] = std::nanf("");
  GeometryDesc MG = triangleGeometry(Moved);
  BuildInputs In;
  In.Flags = BuildAllowUpdate;
  In.Geometries = llvm::ArrayRef(&MG, 1);
  ASSERT_THAT_EXPECTED(updateAccelerationStructure(In, Blas, Blas),
                       llvm::Succeeded());
  ASSERT_THAT_EXPECTED(validateBlob(Blas, ValidationLevel::Full),
                       llvm::Succeeded());
  MapResolver Resolver;
  Resolver.Structures[BlasA] = &Blas;
  Blob Tlas = buildTlas({makeInstanceDesc(identity3x4(), 0, 0xFF, 0, 0, BlasA)},
                        Resolver);
  ClosestHit Hit =
      closestHit(Tlas, Resolver, makeRay({0.2f, 0.2f, -1}, {0, 0, 1}));
  ASSERT_TRUE(Hit.Hit);
  EXPECT_EQ(Hit.State.PrimitiveIndex, 1u);
}

/// Not run by default: --gtest_also_run_disabled_tests to time a build of
/// about one million triangles.
TEST(BuilderTest, DISABLED_BuildOneMillionTriangles) {
  Rng R(5);
  std::vector<float> Verts;
  Verts.reserve(9 << 20);
  for (int I = 0; I < (1 << 20); ++I) {
    float CX = R.uniform(-100, 100), CY = R.uniform(-100, 100),
          CZ = R.uniform(-100, 100);
    for (int K = 0; K < 3; ++K)
      Verts.insert(Verts.end(),
                   {CX + R.uniform(-0.5f, 0.5f), CY + R.uniform(-0.5f, 0.5f),
                    CZ + R.uniform(-0.5f, 0.5f)});
  }
  GeometryDesc G = triangleGeometry(Verts);
  auto Start = std::chrono::steady_clock::now();
  Blob Blas = buildBlas(G);
  auto Seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - Start)
          .count();
  llvm::Expected<BlobHeader> H = validateBlob(Blas, ValidationLevel::Full);
  ASSERT_THAT_EXPECTED(H, llvm::Succeeded());
  printf("built %u triangles in %.2f s (%u nodes, depth %u)\n", H->RecordCount,
         Seconds, H->NodeCount, H->MaxDepth);
}

} // namespace
