//===- OpacityMicromapTest.cpp - Opacity micromap tests -------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "RayTracingTestUtils.h"

#include "feme/RayTracing/OpacityMicromap.h"

#include <set>

using namespace llvm;
using namespace feme::raytracing;
using namespace feme::raytracing::test;

namespace {

/// Centroids of every micro-triangle of a level-\p Level subdivision.
std::vector<std::array<float, 2>> microCentroids(uint32_t Level) {
  std::vector<std::array<float, 2>> Out;
  float N = float(1u << Level);
  for (uint32_t V = 0; V < (1u << Level); ++V)
    for (uint32_t U = 0; U + V < (1u << Level); ++U) {
      Out.push_back({(U + 1.0f / 3) / N, (V + 1.0f / 3) / N});
      if (U + V + 1 < (1u << Level))
        Out.push_back({(U + 2.0f / 3) / N, (V + 2.0f / 3) / N});
    }
  return Out;
}

TEST(OpacityMicromapTest, MicroTriangleIndexLevelOne) {
  // The bird curve's first level: corner at vertex 0, the inverted middle
  // triangle, then the corners at vertex 1 and vertex 2.
  EXPECT_EQ(getMicroTriangleIndex(1.0f / 6, 1.0f / 6, 1), 0u);
  EXPECT_EQ(getMicroTriangleIndex(1.0f / 3, 1.0f / 3, 1), 1u);
  EXPECT_EQ(getMicroTriangleIndex(2.0f / 3, 1.0f / 6, 1), 2u);
  EXPECT_EQ(getMicroTriangleIndex(1.0f / 6, 2.0f / 3, 1), 3u);
  for (float U : {0.0f, 0.3f, 1.0f})
    EXPECT_EQ(getMicroTriangleIndex(U, 0.0f, 0), 0u);
  // Out-of-domain and NaN barycentrics clamp into the triangle.
  EXPECT_EQ(getMicroTriangleIndex(2.0f, -1.0f, 1), 2u);
  EXPECT_EQ(getMicroTriangleIndex(NAN, NAN, 3), 0u);
  EXPECT_LT(getMicroTriangleIndex(1.0f, 1.0f, 3), 64u);
}

TEST(OpacityMicromapTest, MicroTriangleIndexIsHierarchicalBijection) {
  for (uint32_t Level = 1; Level <= 6; ++Level) {
    std::set<uint32_t> Seen;
    for (auto [U, V] : microCentroids(Level)) {
      uint32_t I = getMicroTriangleIndex(U, V, Level);
      EXPECT_LT(I, 1u << (2 * Level));
      Seen.insert(I);
      // Micro-triangle I of level L splits into 4I..4I+3 at level L + 1,
      // and so contains the parent's point.
      EXPECT_EQ(I >> 2, getMicroTriangleIndex(U, V, Level - 1))
          << "level " << Level << " at " << U << "," << V;
    }
    EXPECT_EQ(Seen.size(), size_t(1) << (2 * Level)) << "level " << Level;
  }
}

/// Raw D3D12_RAYTRACING_OPACITY_MICROMAP_DESC inputs.
struct RawDesc {
  uint32_t ByteOffset;
  uint16_t Level;
  uint16_t Format;
};

Blob buildArray(ArrayRef<OmmHistogramEntry> Histogram,
                const std::vector<uint8_t> &Data,
                const std::vector<RawDesc> &Descs,
                uint64_t *Prebuild = nullptr) {
  OmmArrayInputs In;
  In.Histogram = Histogram;
  In.InputData = Data;
  In.Descs = bytesOf(Descs);
  In.DescStride = sizeof(RawDesc);
  Expected<uint64_t> Bound = getOmmArrayPrebuildSize(In);
  EXPECT_THAT_EXPECTED(Bound, Succeeded());
  if (!Bound)
    return {};
  if (Prebuild)
    *Prebuild = *Bound;
  Blob Out(*Bound, 0xCD);
  Expected<uint64_t> Used = buildOmmArray(In, Out);
  EXPECT_THAT_EXPECTED(Used, Succeeded());
  if (!Used)
    return {};
  Out.resize(*Used);
  EXPECT_THAT_EXPECTED(validateOmmArray(Out, /*Full=*/true), Succeeded());
  return Out;
}

std::optional<uint32_t> lookup(const Blob &Array, uint32_t Index, float U,
                               float V) {
  Expected<OmmArrayHeader> H = validateOmmArray(Array, /*Full=*/false);
  EXPECT_THAT_EXPECTED(H, Succeeded());
  if (!H)
    return std::nullopt;
  return lookupOmmState(Array, *H, Index, U, V);
}

TEST(OpacityMicromapTest, ArrayBuildAndLookup) {
  // Entry 0: level 1, 4-state, micro-triangles 0..3 = transparent, opaque,
  // unknown-transparent, unknown-opaque (0b11'10'01'00). Entry 1: level 0,
  // 2-state, opaque. Entry 2: level 2, 2-state, only micro-triangle 9 set.
  std::vector<uint8_t> Data = {0x00, 0xE4, 0x01, 0x00, 0x02};
  std::vector<OmmHistogramEntry> Histogram = {{1, 1, 2}, {1, 0, 1}, {1, 2, 1}};
  std::vector<RawDesc> Descs = {{1, 1, 2}, {2, 0, 1}, {3, 2, 1}};
  uint64_t Prebuild = 0;
  Blob A = buildArray(Histogram, Data, Descs, &Prebuild);
  // 1 + 1 + 2 data bytes.
  EXPECT_EQ(Prebuild, OmmArrayHeaderSize + 3 * OmmDescRecordSize + 4);
  EXPECT_EQ(A.size(), Prebuild);
  EXPECT_EQ(lookup(A, 0, 1.0f / 6, 1.0f / 6), 0u);
  EXPECT_EQ(lookup(A, 0, 1.0f / 3, 1.0f / 3), 1u);
  EXPECT_EQ(lookup(A, 0, 2.0f / 3, 1.0f / 6), 2u);
  EXPECT_EQ(lookup(A, 0, 1.0f / 6, 2.0f / 3), 3u);
  EXPECT_EQ(lookup(A, 1, 0.5f, 0.2f), 1u);
  for (auto [U, V] : microCentroids(2))
    EXPECT_EQ(lookup(A, 2, U, V),
              getMicroTriangleIndex(U, V, 2) == 9 ? 1u : 0u);
  EXPECT_EQ(lookup(A, 3, 0.1f, 0.1f), std::nullopt);
  EXPECT_EQ(lookup(A, ~0u, 0.1f, 0.1f), std::nullopt);
}

TEST(OpacityMicromapTest, InvalidInputDescriptorsBecomeInvalidEntries) {
  std::vector<uint8_t> Data = {0xFF, 0xFF};
  std::vector<OmmHistogramEntry> Histogram = {{4, 0, 1}};
  // Valid, unknown format, level above 12, data past the input buffer.
  std::vector<RawDesc> Descs = {{0, 0, 1}, {0, 0, 3}, {0, 13, 1}, {2, 0, 1}};
  Blob A = buildArray(Histogram, Data, Descs);
  EXPECT_EQ(A.size(), OmmArrayHeaderSize + 4 * OmmDescRecordSize + 1);
  EXPECT_EQ(lookup(A, 0, 0.2f, 0.2f), 1u);
  for (uint32_t I = 1; I < 4; ++I)
    EXPECT_EQ(lookup(A, I, 0.2f, 0.2f), std::nullopt) << I;

  // An entry larger than the histogram's data budget is dropped.
  std::vector<OmmHistogramEntry> Small = {{1, 0, 1}};
  std::vector<RawDesc> Big = {{0, 2, 2}};
  std::vector<uint8_t> Wide(8, 0xFF);
  Blob B = buildArray(Small, Wide, Big);
  EXPECT_EQ(lookup(B, 0, 0.2f, 0.2f), std::nullopt);
}

TEST(OpacityMicromapTest, RejectsBadHistograms) {
  OmmArrayInputs In;
  std::vector<OmmHistogramEntry> Level = {{1, 13, 1}};
  In.Histogram = Level;
  EXPECT_THAT_EXPECTED(getOmmArrayPrebuildSize(In), Failed());
  std::vector<OmmHistogramEntry> Format = {{1, 1, 0}};
  In.Histogram = Format;
  EXPECT_THAT_EXPECTED(getOmmArrayPrebuildSize(In), Failed());
  std::vector<OmmHistogramEntry> Count = {{MaxOmmCount, 0, 1}, {1, 0, 1}};
  In.Histogram = Count;
  EXPECT_THAT_EXPECTED(getOmmArrayPrebuildSize(In), Failed());
  std::vector<OmmHistogramEntry> Stride = {{1, 0, 1}};
  In.Histogram = Stride;
  In.DescStride = 4;
  EXPECT_THAT_EXPECTED(getOmmArrayPrebuildSize(In), Failed());
  // Too small a destination.
  In.DescStride = 8;
  std::vector<RawDesc> Descs = {{0, 0, 1}};
  std::vector<uint8_t> Data = {1};
  In.Descs = bytesOf(Descs);
  In.InputData = Data;
  Blob Out(OmmArrayHeaderSize);
  EXPECT_THAT_EXPECTED(buildOmmArray(In, Out), Failed());
}

TEST(OpacityMicromapTest, RejectsCorruptArrays) {
  std::vector<uint8_t> Data = {0xE4};
  std::vector<OmmHistogramEntry> Histogram = {{1, 1, 2}};
  std::vector<RawDesc> Descs = {{0, 1, 2}};
  Blob A = buildArray(Histogram, Data, Descs);
  auto WithHeader = [&](function_ref<void(OmmArrayHeader &)> Edit) {
    Blob Copy = A;
    OmmArrayHeader H;
    std::memcpy(&H, Copy.data(), sizeof(H));
    Edit(H);
    H.HeaderCheck = computeOmmHeaderCheck(H);
    std::memcpy(Copy.data(), &H, sizeof(H));
    return Copy;
  };
  auto WithDesc = [&](OmmDescRecord D) {
    Blob Copy = A;
    std::memcpy(Copy.data() + OmmArrayHeaderSize, &D, sizeof(D));
    return Copy;
  };
  Blob BadCheck = A;
  BadCheck[8] ^= 1;
  std::vector<std::pair<const char *, Blob>> Cases = {
      {"bad check", BadCheck},
      {"truncated", Blob(A.begin(), A.end() - 1)},
      {"version", WithHeader([](OmmArrayHeader &H) { H.Version = 2; })},
      {"reserved", WithHeader([](OmmArrayHeader &H) { H.Reserved[1] = 1; })},
      {"count", WithHeader([](OmmArrayHeader &H) { H.OmmCount = 2; })},
      {"data size",
       WithHeader([](OmmArrayHeader &H) { H.DataSize = H.UsedSize = 0; })},
  };
  for (auto &[Name, Bytes] : Cases)
    EXPECT_THAT_EXPECTED(validateOmmArray(Bytes, /*Full=*/false), Failed())
        << Name;
  std::vector<std::pair<const char *, Blob>> Entries = {
      {"data out of range", WithDesc({1, 1, 2})},
      {"level", WithDesc({0, 13, 2})},
      {"format", WithDesc({0, 1, 3})},
      {"non-zero invalid entry", WithDesc({0, 1, 0})},
  };
  for (auto &[Name, Bytes] : Entries) {
    EXPECT_THAT_EXPECTED(validateOmmArray(Bytes, /*Full=*/false), Succeeded())
        << Name;
    EXPECT_THAT_EXPECTED(validateOmmArray(Bytes, /*Full=*/true), Failed())
        << Name;
    // Lookup bounds-checks what header validation does not.
    Expected<OmmArrayHeader> H = validateOmmArray(Bytes, /*Full=*/false);
    if (H)
      EXPECT_EQ(lookupOmmState(Bytes, *H, 0, 0.1f, 0.1f), std::nullopt) << Name;
  }
}

constexpr uint64_t BlasAddress = 0x1000;
constexpr uint64_t ArrayAddress = 0x2000;

/// The unit right triangle in z = 0, translated by X along x: a ray at
/// (X + U, V) hits it with barycentrics (U, V).
std::vector<float> rightTriangles(unsigned Count) {
  std::vector<float> V;
  for (unsigned I = 0; I < Count; ++I) {
    float X = 2.0f * I;
    V.insert(V.end(), {X, 0, 0, X + 1, 0, 0, X, 1, 0});
  }
  return V;
}

enum class Outcome { Miss, Opaque, Candidate };

const char *name(Outcome O) {
  switch (O) {
  case Outcome::Miss:
    return "miss";
  case Outcome::Opaque:
    return "opaque hit";
  default:
    return "non-opaque candidate";
  }
}

/// A BLAS (with a TLAS of one instance) whose geometries link OMM arrays
/// registered at their addresses.
struct OmmScene {
  std::vector<float> Vertices;
  std::vector<GeometryDesc> Geometries;
  Blob Blas, Tlas;
  MapResolver Resolver;

  void build(uint32_t InstanceFlags, uint32_t BuildFlags = 0) {
    Blas = buildBlas(Geometries, BuildFlags);
    Resolver.Structures[BlasAddress] = &Blas;
    Tlas = buildTlas({makeInstanceDesc(identity3x4(), 0, 0xFF, 0, InstanceFlags,
                                       BlasAddress)},
                     Resolver);
  }

  /// Traces down +z at (X, Y) without accepting candidates.
  Outcome trace(float X, float Y, uint32_t RayFlags = 0,
                bool Allow = true) const {
    RayQuery Q;
    Q.initialize(Tlas, &Resolver, RayFlags, 0xFF,
                 makeRay({X, Y, -1}, {0, 0, 1}), Allow);
    bool Candidate = false;
    while (Q.proceed())
      Candidate = true;
    if (Q.getCommittedStatus() == CommittedStatus::TriangleHit) {
      EXPECT_FALSE(Candidate);
      return Outcome::Opaque;
    }
    return Candidate ? Outcome::Candidate : Outcome::Miss;
  }
};

/// The four level-1 micro-triangles of the unit right triangle hold the
/// four states in order (see ArrayBuildAndLookup).
const std::array<std::array<float, 2>, 4> StatePoints = {
    {{1.0f / 6, 1.0f / 6},
     {1.0f / 3, 1.0f / 3},
     {2.0f / 3, 1.0f / 6},
     {1.0f / 6, 2.0f / 3}}};

struct FourStateCase {
  const char *Name;
  uint32_t RayFlags;
  uint32_t InstanceFlags;
  bool Allow;
  uint32_t GeometryFlags;
  std::array<Outcome, 4> Expected;
};

TEST(OpacityMicromapTest, FourStateTraversal) {
  std::vector<uint8_t> Data = {0xE4};
  std::vector<OmmHistogramEntry> Histogram = {{1, 1, 2}};
  std::vector<RawDesc> Descs = {{0, 1, 2}};
  Blob Array = buildArray(Histogram, Data, Descs);

  constexpr Outcome M = Outcome::Miss, O = Outcome::Opaque,
                    C = Outcome::Candidate;
  const FourStateCase Cases[] = {
      // Geometry opacity is ignored under an OMM.
      {"4-state", 0, 0, true, GeometryOpaque, {M, O, C, C}},
      {"4-state non-opaque geometry", 0, 0, true, 0, {M, O, C, C}},
      {"ray 2-state",
       RayFlagForceOpacityMicromap2State,
       0,
       true,
       GeometryOpaque,
       {M, O, M, O}},
      {"instance 2-state", 0, InstanceForceOmm2State, true, 0, {M, O, M, O}},
      // Force flags apply after classification: transparent stays a miss.
      {"ray force opaque", RayFlagForceOpaque, 0, true, 0, {M, O, O, O}},
      {"ray force non-opaque",
       RayFlagForceNonOpaque,
       0,
       true,
       GeometryOpaque,
       {M, C, C, C}},
      {"instance force opaque", 0, InstanceForceOpaque, true, 0, {M, O, O, O}},
      {"instance force non-opaque",
       0,
       InstanceForceNonOpaque,
       true,
       GeometryOpaque,
       {M, C, C, C}},
      {"cull opaque", RayFlagCullOpaque, 0, true, GeometryOpaque, {M, M, C, C}},
      {"cull non-opaque", RayFlagCullNonOpaque, 0, true, 0, {M, O, M, M}},
      {"2-state cull opaque",
       RayFlagForceOpacityMicromap2State | RayFlagCullOpaque,
       0,
       true,
       0,
       {M, M, M, M}},
      // Without OMMs the geometry (and its overrides) decide.
      {"disabled opaque",
       0,
       InstanceDisableOmms,
       true,
       GeometryOpaque,
       {O, O, O, O}},
      {"disabled non-opaque",
       0,
       InstanceDisableOmms | InstanceForceOmm2State,
       true,
       0,
       {C, C, C, C}},
      {"not allowed", 0, 0, false, GeometryOpaque, {O, O, O, O}},
      {"not allowed non-opaque",
       RayFlagForceOpacityMicromap2State,
       0,
       false,
       0,
       {C, C, C, C}},
  };
  for (const FourStateCase &Case : Cases) {
    OmmScene S;
    S.Vertices = rightTriangles(1);
    GeometryDesc G = triangleGeometry(S.Vertices, Case.GeometryFlags);
    G.Omm.Enabled = true;
    G.Omm.ArrayAddress = ArrayAddress;
    S.Geometries = {G};
    S.Resolver.Structures[ArrayAddress] = &Array;
    S.build(Case.InstanceFlags, BuildAllowDisableOmms);
    for (unsigned I = 0; I < 4; ++I) {
      Outcome Got = S.trace(StatePoints[I][0], StatePoints[I][1], Case.RayFlags,
                            Case.Allow);
      EXPECT_EQ(Got, Case.Expected[I])
          << Case.Name << ", state " << I << ": got " << name(Got)
          << ", expected " << name(Case.Expected[I]);
    }
  }
}

TEST(OpacityMicromapTest, SpecialIndices) {
  constexpr Outcome M = Outcome::Miss, O = Outcome::Opaque,
                    C = Outcome::Candidate;
  std::vector<uint8_t> R8 = {0xFF, 0xFE, 0xFD, 0xFC};
  std::vector<uint16_t> R16 = {0xFFFF, 0xFFFE, 0xFFFD, 0xFFFC};
  std::vector<int32_t> R32 = {-1, -2, -3, -4};
  struct {
    OmmIndexFormat Format;
    ArrayRef<uint8_t> Data;
  } Buffers[] = {{OmmIndexFormat::UInt8, R8},
                 {OmmIndexFormat::UInt16, bytesOf(R16)},
                 {OmmIndexFormat::UInt32, bytesOf(R32)}};
  for (auto &Buffer : Buffers)
    for (bool TwoState : {false, true}) {
      OmmScene S;
      S.Vertices = rightTriangles(4);
      GeometryDesc G = triangleGeometry(S.Vertices, GeometryOpaque);
      G.Omm.Enabled = true;
      // Only special indices: no array.
      G.Omm.IndexFormat = Buffer.Format;
      G.Omm.IndexData = Buffer.Data;
      G.Omm.BaseLocation = 7;
      S.Geometries = {G};
      S.build(TwoState ? InstanceForceOmm2State : 0);
      std::array<Outcome, 4> Expected =
          TwoState ? std::array<Outcome, 4>{M, O, M, O}
                   : std::array<Outcome, 4>{M, O, C, C};
      for (unsigned I = 0; I < 4; ++I)
        EXPECT_EQ(S.trace(2.0f * I + 0.25f, 0.25f), Expected[I])
            << "format " << unsigned(Buffer.Format) << ", triangle " << I
            << (TwoState ? ", 2-state" : "");
    }
}

TEST(OpacityMicromapTest, IndexFormatsAndBaseLocation) {
  // Entry 0 is fully transparent, entry 1 fully opaque (2-state, level 0).
  std::vector<uint8_t> Data = {0x00, 0x01};
  std::vector<OmmHistogramEntry> Histogram = {{2, 0, 1}};
  std::vector<RawDesc> Descs = {{0, 0, 1}, {1, 0, 1}};
  Blob Array = buildArray(Histogram, Data, Descs);
  constexpr Outcome M = Outcome::Miss, O = Outcome::Opaque,
                    C = Outcome::Candidate;

  std::vector<uint8_t> R8 = {1, 0, 2};
  std::vector<uint16_t> R16Strided = {1, 0xAAAA, 0, 0xAAAA, 0xFFFB, 0xAAAA};
  std::vector<uint32_t> R32 = {0, 0, 1};
  struct {
    const char *Name;
    OmmIndexFormat Format;
    ArrayRef<uint8_t> Indices;
    uint64_t Stride;
    uint32_t Base;
    std::array<Outcome, 3> Expected;
  } Cases[] = {
      // Out-of-range entries keep the (non-opaque) geometry opacity.
      {"none", OmmIndexFormat::None, {}, 0, 0, {M, O, C}},
      {"none base 1", OmmIndexFormat::None, {}, 0, 1, {O, C, C}},
      {"r8", OmmIndexFormat::UInt8, R8, 0, 0, {O, M, C}},
      // 0xFFFB is no special index: entry 0xFFFB + 1 does not exist.
      {"r16 stride 4",
       OmmIndexFormat::UInt16,
       bytesOf(R16Strided),
       4,
       0,
       {O, M, C}},
      {"r32 base 1", OmmIndexFormat::UInt32, bytesOf(R32), 0, 1, {O, O, C}},
      // A stride below the index size reads tightly packed indices.
      {"r32 stride 1", OmmIndexFormat::UInt32, bytesOf(R32), 1, 0, {M, M, O}},
  };
  for (auto &Case : Cases) {
    OmmScene S;
    S.Vertices = rightTriangles(3);
    GeometryDesc G = triangleGeometry(S.Vertices, 0);
    G.Omm.Enabled = true;
    G.Omm.ArrayAddress = ArrayAddress;
    G.Omm.IndexFormat = Case.Format;
    G.Omm.IndexData = Case.Indices;
    G.Omm.IndexStride = Case.Stride;
    G.Omm.BaseLocation = Case.Base;
    S.Geometries = {G};
    S.Resolver.Structures[ArrayAddress] = &Array;
    S.build(0);
    for (unsigned I = 0; I < 3; ++I)
      EXPECT_EQ(S.trace(2.0f * I + 0.25f, 0.25f), Case.Expected[I])
          << Case.Name << ", triangle " << I;
  }

  // A triangle whose index cannot be read is inactive; an unresolvable
  // array keeps the geometry opacity.
  OmmScene S;
  S.Vertices = rightTriangles(3);
  GeometryDesc G = triangleGeometry(S.Vertices, GeometryOpaque);
  G.Omm.Enabled = true;
  G.Omm.ArrayAddress = ArrayAddress + 8;
  G.Omm.IndexFormat = OmmIndexFormat::UInt16;
  std::vector<uint16_t> Short = {0, 0xFFFF};
  G.Omm.IndexData = bytesOf(Short);
  S.Geometries = {G};
  S.Resolver.Structures[ArrayAddress] = &Array;
  S.build(InstanceDisableOmms, BuildAllowDisableOmms);
  EXPECT_EQ(S.trace(2.25f, 0.25f), O);
  EXPECT_EQ(S.trace(4.25f, 0.25f), M);
  S.build(0);
  EXPECT_EQ(S.trace(0.25f, 0.25f), O);
  EXPECT_EQ(S.trace(2.25f, 0.25f), M);
  EXPECT_EQ(S.trace(4.25f, 0.25f), M);
}

TEST(OpacityMicromapTest, MixedGeometriesAndPrebuild) {
  std::vector<uint8_t> Data = {0x00};
  std::vector<OmmHistogramEntry> Histogram = {{1, 0, 1}};
  std::vector<RawDesc> Descs = {{0, 0, 1}};
  Blob Array = buildArray(Histogram, Data, Descs);
  OmmScene S;
  S.Vertices = rightTriangles(2);
  std::vector<float> Second(S.Vertices.begin() + 9, S.Vertices.end());
  std::vector<float> First(S.Vertices.begin(), S.Vertices.begin() + 9);
  GeometryDesc Plain = triangleGeometry(First);
  GeometryDesc Linked = triangleGeometry(Second);
  Linked.Omm.Enabled = true;
  Linked.Omm.ArrayAddress = ArrayAddress;
  S.Geometries = {Plain, Linked};
  S.Resolver.Structures[ArrayAddress] = &Array;
  S.build(0);
  Expected<BlobHeader> H = validateBlob(S.Blas, ValidationLevel::Full);
  ASSERT_THAT_EXPECTED(H, Succeeded());
  EXPECT_EQ(H->Version, BlobVersion);
  EXPECT_EQ(H->OmmOffset, H->RecordsOffset + 2 * PrimitiveRecordSize);
  EXPECT_EQ(H->UsedSize, getOmmIndicesOffset(*H) + 2 * sizeof(uint32_t));
  EXPECT_EQ(S.trace(0.25f, 0.25f), Outcome::Opaque);
  EXPECT_EQ(S.trace(2.25f, 0.25f), Outcome::Miss);

  // Without linkage the BLAS has no OMM section.
  Linked.Omm.Enabled = false;
  Blob NoOmm = buildBlas({Plain, Linked});
  Expected<BlobHeader> NoOmmH = validateBlob(NoOmm, ValidationLevel::Full);
  ASSERT_THAT_EXPECTED(NoOmmH, Succeeded());
  EXPECT_EQ(NoOmmH->OmmOffset, 0u);

  // AABBs cannot link OMMs.
  std::vector<float> Box = {0, 0, 0, 1, 1, 1};
  GeometryDesc Aabb = aabbGeometry(Box);
  Aabb.Omm.Enabled = true;
  BuildInputs In;
  In.Geometries = ArrayRef<GeometryDesc>(&Aabb, 1);
  EXPECT_THAT_EXPECTED(getPrebuildInfo(In), Failed());
}

TEST(OpacityMicromapTest, VersionOneBlobsStayValid) {
  std::vector<float> V = rightTriangles(1);
  Blob B = buildBlas({triangleGeometry(V)});
  BlobHeader H;
  std::memcpy(&H, B.data(), sizeof(H));
  H.Version = 1;
  H.HeaderCheck = computeHeaderCheck(H);
  std::memcpy(B.data(), &H, sizeof(H));
  EXPECT_THAT_EXPECTED(validateBlob(B, ValidationLevel::Full), Succeeded());
}

TEST(OpacityMicromapTest, UpdateRecomputesLinkage) {
  std::vector<uint8_t> Data = {0x00, 0x01};
  std::vector<OmmHistogramEntry> Histogram = {{2, 0, 1}};
  std::vector<RawDesc> Descs = {{0, 0, 1}, {1, 0, 1}};
  Blob Array = buildArray(Histogram, Data, Descs);
  OmmScene S;
  S.Vertices = rightTriangles(2);
  std::vector<uint8_t> Indices = {0, 1};
  GeometryDesc G = triangleGeometry(S.Vertices);
  G.Omm.Enabled = true;
  G.Omm.ArrayAddress = ArrayAddress;
  G.Omm.IndexFormat = OmmIndexFormat::UInt8;
  G.Omm.IndexData = Indices;
  S.Geometries = {G};
  S.Resolver.Structures[ArrayAddress] = &Array;
  S.build(0, BuildAllowUpdate | BuildAllowOmmLinkageUpdate);
  EXPECT_EQ(S.trace(0.25f, 0.25f), Outcome::Miss);
  EXPECT_EQ(S.trace(2.25f, 0.25f), Outcome::Opaque);

  Indices = {0xFE, 0xFF};
  BuildInputs In;
  In.Flags = BuildAllowUpdate | BuildAllowOmmLinkageUpdate;
  In.Geometries = S.Geometries;
  ASSERT_THAT_EXPECTED(updateAccelerationStructure(In, S.Blas, S.Blas),
                       Succeeded());
  EXPECT_THAT_EXPECTED(validateBlob(S.Blas, ValidationLevel::Full),
                       Succeeded());
  EXPECT_EQ(S.trace(0.25f, 0.25f), Outcome::Opaque);
  EXPECT_EQ(S.trace(2.25f, 0.25f), Outcome::Miss);

  // An index that becomes unreadable makes its triangle inactive.
  S.Geometries[0].Omm.IndexData = ArrayRef<uint8_t>(Indices).take_front(1);
  In.Geometries = S.Geometries;
  ASSERT_THAT_EXPECTED(updateAccelerationStructure(In, S.Blas, S.Blas),
                       Succeeded());
  EXPECT_EQ(S.trace(2.25f, 0.25f), Outcome::Miss);

  // Linkage cannot be added or removed by an update.
  S.Geometries[0].Omm.Enabled = false;
  In.Geometries = S.Geometries;
  Blob Out(S.Blas.size());
  EXPECT_THAT_EXPECTED(updateAccelerationStructure(In, S.Blas, Out), Failed());
}

TEST(OpacityMicromapTest, CopyAndSerialization) {
  std::vector<uint8_t> Data = {0x00, 0x01};
  std::vector<OmmHistogramEntry> Histogram = {{2, 0, 1}};
  std::vector<RawDesc> Descs = {{0, 0, 1}, {1, 0, 1}};
  Blob Array = buildArray(Histogram, Data, Descs);

  // OMM arrays clone, compact and serialize without pointers.
  EXPECT_THAT_EXPECTED(getUsedSize(Array), HasValue(Array.size()));
  EXPECT_THAT_EXPECTED(getBottomLevelPointerCount(Array), HasValue(0u));
  Blob Clone(Array.size() + 16);
  EXPECT_THAT_EXPECTED(cloneBlob(Array, Clone), HasValue(Array.size()));
  EXPECT_TRUE(std::equal(Array.begin(), Array.end(), Clone.begin()));
  Expected<SerializationInfo> ArrayInfo = getSerializationInfo(Array);
  ASSERT_THAT_EXPECTED(ArrayInfo, Succeeded());
  EXPECT_EQ(ArrayInfo->PointerCount, 0u);
  EXPECT_EQ(ArrayInfo->PointerKind, SerializedPointerKind::None);
  Blob Payload(ArrayInfo->PayloadSize);
  ASSERT_THAT_ERROR(serializeBlob(Array, {}, Payload), Succeeded());
  Blob Restored(ArrayInfo->DeserializedSize);
  EXPECT_THAT_EXPECTED(deserializeBlob(Payload, {}, Restored),
                       HasValue(Array.size()));
  EXPECT_EQ(Restored, Array);
  Blob Corrupt = Array;
  Corrupt[OmmArrayHeaderSize + 2] = 9;
  EXPECT_THAT_EXPECTED(cloneBlob(Corrupt, Clone), Failed());

  // A BLAS serializes the non-zero OMM array addresses of its geometries.
  OmmScene S;
  S.Vertices = rightTriangles(3);
  std::vector<uint8_t> Index1 = {1};
  std::vector<uint8_t> Special = {0xFE};
  for (unsigned I = 0; I < 3; ++I) {
    GeometryDesc G = triangleGeometry(S.Vertices);
    G.Triangles.VertexData = bytesOf(S.Vertices).slice(I * 36, 36);
    G.Triangles.VertexCount = 3;
    G.Triangles.TriangleCount = 1;
    G.Omm.Enabled = true;
    G.Omm.IndexFormat = OmmIndexFormat::UInt8;
    G.Omm.IndexData = I == 1 ? Special : Index1;
    G.Omm.ArrayAddress = I == 1 ? 0 : ArrayAddress + I;
    S.Geometries.push_back(G);
  }
  S.Blas = buildBlas(S.Geometries);
  Expected<SerializationInfo> Info = getSerializationInfo(S.Blas);
  ASSERT_THAT_EXPECTED(Info, Succeeded());
  EXPECT_EQ(Info->PointerKind, SerializedPointerKind::OpacityMicromaps);
  ASSERT_EQ(Info->PointerCount, 2u);
  EXPECT_THAT_EXPECTED(getBottomLevelPointerCount(S.Blas), HasValue(0u));
  std::vector<uint64_t> Pointers(2);
  Blob BlasPayload(Info->PayloadSize);
  ASSERT_THAT_ERROR(serializeBlob(S.Blas, Pointers, BlasPayload), Succeeded());
  EXPECT_EQ(Pointers, (std::vector<uint64_t>{ArrayAddress, ArrayAddress + 2}));
  EXPECT_EQ(BlasPayload, S.Blas);

  // Deserialization patches the (relocated) array addresses.
  std::vector<uint64_t> Moved = {0x9000, 0xA000};
  Blob Deserialized(Info->DeserializedSize);
  ASSERT_THAT_EXPECTED(deserializeBlob(BlasPayload, Moved, Deserialized),
                       Succeeded());
  S.Blas = Deserialized;
  S.Resolver.Structures[BlasAddress] = &S.Blas;
  S.Tlas =
      buildTlas({makeInstanceDesc(identity3x4(), 0, 0xFF, 0, 0, BlasAddress)},
                S.Resolver);
  S.Resolver.Structures[0x9000] = &Array;
  // Geometry 2 still names the old address, which resolves to nothing.
  EXPECT_EQ(S.trace(0.25f, 0.25f), Outcome::Opaque);
  EXPECT_EQ(S.trace(2.25f, 0.25f), Outcome::Opaque);
  S.Resolver.Structures.erase(0x9000);
  S.Resolver.Structures[ArrayAddress] = &Array;
  // Geometry 0 now names 0x9000: geometry opacity (opaque) again.
  EXPECT_EQ(S.trace(0.25f, 0.25f), Outcome::Opaque);
  EXPECT_THAT_EXPECTED(deserializeBlob(BlasPayload,
                                       ArrayRef<uint64_t>(Moved).take_front(1),
                                       Deserialized),
                       Failed());
}

} // namespace
