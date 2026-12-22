//===- BlobTest.cpp - Acceleration structure blob tests -------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "RayTracingTestUtils.h"

#include <cstddef>
#include <functional>

using namespace feme::raytracing;
using namespace feme::raytracing::test;

namespace {

constexpr uint64_t BlasA = 0x10000;
constexpr uint64_t BlasB = 0x20000;

BlobHeader readHeader(const Blob &B) {
  BlobHeader H;
  std::memcpy(&H, B.data(), sizeof(H));
  return H;
}

/// Applies \p Edit to the header and re-seals it with a valid check, so
/// the corruption is only caught by the deeper checks.
Blob withHeader(Blob B, const std::function<void(BlobHeader &)> &Edit) {
  BlobHeader H = readHeader(B);
  Edit(H);
  H.HeaderCheck = computeHeaderCheck(H);
  std::memcpy(B.data(), &H, sizeof(H));
  return B;
}

template <typename T>
Blob withRecord(Blob B, uint64_t Offset, const std::function<void(T &)> &Edit) {
  T R;
  std::memcpy(&R, B.data() + Offset, sizeof(T));
  Edit(R);
  std::memcpy(B.data() + Offset, &R, sizeof(T));
  return B;
}

Blob withNode(Blob B, uint32_t Index,
              const std::function<void(NodeRecord &)> &Edit) {
  BlobHeader H = readHeader(B);
  return withRecord<NodeRecord>(std::move(B),
                                H.NodesOffset + Index * NodeRecordSize, Edit);
}

/// A two-level scene: a 200-triangle BLAS, a 50-box BLAS and a TLAS
/// instancing each several times.
struct TestScene {
  std::vector<float> Verts, Boxes;
  Blob Tri, Box, Tlas;
  MapResolver Resolver;

  TestScene() {
    Rng R(31);
    for (int I = 0; I < 200 * 9; ++I)
      Verts.push_back(R.uniform(-2, 2));
    for (int I = 0; I < 50; ++I) {
      float C[3] = {R.uniform(-2, 2), R.uniform(-2, 2), R.uniform(-2, 2)};
      for (int A = 0; A < 3; ++A)
        Boxes.push_back(C[A] - 0.2f);
      for (int A = 0; A < 3; ++A)
        Boxes.push_back(C[A] + 0.2f);
    }
    GeometryDesc G = triangleGeometry(Verts);
    GeometryDesc BG = aabbGeometry(Boxes, GeometryOpaque);
    Tri = buildBlas(G, BuildAllowCompaction);
    Box = buildBlas(BG, BuildAllowCompaction);
    Resolver.Structures[BlasA] = &Tri;
    Resolver.Structures[BlasB] = &Box;
    std::vector<InstanceDesc> Instances;
    for (int I = 0; I < 6; ++I)
      Instances.push_back(makeInstanceDesc(translation(I * 3.0f - 7, 0, 0), I,
                                           0xFF, I, 0,
                                           I % 3 == 2 ? BlasB : BlasA));
    Tlas = buildTlas(Instances, Resolver, BuildAllowCompaction);
  }
};

/// Closest hits (committing procedural candidates at t = 10) over a
/// fixed set of rays, as a comparable fingerprint of a scene.
std::vector<ClosestHit> fingerprint(const Blob &Tlas,
                                    const AddressResolver &Resolver) {
  Rng R(8);
  std::vector<ClosestHit> Out;
  for (int I = 0; I < 300; ++I) {
    Ray Q = makeRay({R.uniform(-10, 10), R.uniform(-3, 3), -10},
                    {R.uniform(-0.2f, 0.2f), R.uniform(-0.2f, 0.2f), 1});
    RayQuery Query;
    Query.initialize(Tlas, &Resolver, 0, 0xFF, Q);
    while (Query.proceed()) {
      if (Query.getCandidateType() == CandidateType::NonOpaqueTriangle)
        Query.commitNonOpaqueTriangleHit();
      else
        Query.commitProceduralPrimitiveHit(10.0f);
    }
    ClosestHit H;
    H.Hit = Query.getCommittedStatus() != CommittedStatus::Nothing;
    H.State = Query.getCommitted();
    Out.push_back(H);
  }
  return Out;
}

void expectSameFingerprint(const std::vector<ClosestHit> &A,
                           const std::vector<ClosestHit> &B) {
  ASSERT_EQ(A.size(), B.size());
  unsigned Hits = 0;
  for (size_t I = 0; I < A.size(); ++I) {
    EXPECT_TRUE(sameHit(A[I], B[I])) << "ray " << I;
    Hits += A[I].Hit;
  }
  EXPECT_GT(Hits, 30u);
}

TEST(BlobTest, CloneAndCompactRoundTrip) {
  TestScene S;
  std::vector<ClosestHit> Original = fingerprint(S.Tlas, S.Resolver);
  for (const Blob *Src : {&S.Tri, &S.Box, &S.Tlas}) {
    llvm::Expected<uint64_t> Compacted = getCompactedSize(*Src);
    ASSERT_THAT_EXPECTED(Compacted, llvm::HasValue(Src->size()));
    // Clone into an oversized buffer, compact into an exact one.
    Blob Clone(Src->size() + 100, 0x77);
    ASSERT_THAT_EXPECTED(cloneBlob(*Src, Clone), llvm::HasValue(Src->size()));
    EXPECT_TRUE(std::equal(Src->begin(), Src->end(), Clone.begin()));
    Blob Compact(*Compacted);
    ASSERT_THAT_EXPECTED(compactBlob(Clone, Compact),
                         llvm::HasValue(*Compacted));
    EXPECT_EQ(Compact, *Src);
    Blob Small(*Compacted - 16);
    EXPECT_THAT_EXPECTED(cloneBlob(*Src, Small), llvm::Failed());
    EXPECT_THAT_EXPECTED(compactBlob(*Src, Small), llvm::Failed());
  }
  // Traversal through compacted copies of everything is unchanged.
  Blob TriCopy = S.Tri, BoxCopy = S.Box, TlasCopy(S.Tlas.size());
  ASSERT_THAT_EXPECTED(compactBlob(S.Tlas, TlasCopy), llvm::Succeeded());
  MapResolver Copied;
  Copied.Structures[BlasA] = &TriCopy;
  Copied.Structures[BlasB] = &BoxCopy;
  expectSameFingerprint(Original, fingerprint(TlasCopy, Copied));
}

TEST(BlobTest, SerializeDeserializeRoundTrip) {
  TestScene S;
  std::vector<ClosestHit> Original = fingerprint(S.Tlas, S.Resolver);

  // Serialize every structure; BLASes carry no pointers.
  auto Serialize = [](const Blob &Src, std::vector<uint64_t> &Pointers,
                      Blob &Payload) {
    llvm::Expected<SerializationInfo> Info = getSerializationInfo(Src);
    ASSERT_THAT_EXPECTED(Info, llvm::Succeeded());
    EXPECT_EQ(Info->PayloadSize, Src.size());
    EXPECT_EQ(Info->DeserializedSize, Src.size());
    Pointers.assign(Info->PointerCount, 0);
    Payload.assign(Info->PayloadSize, 0);
    ASSERT_THAT_ERROR(serializeBlob(Src, Pointers, Payload), llvm::Succeeded());
  };
  std::vector<uint64_t> TriPtrs, BoxPtrs, TlasPtrs;
  Blob TriPayload, BoxPayload, TlasPayload;
  Serialize(S.Tri, TriPtrs, TriPayload);
  Serialize(S.Box, BoxPtrs, BoxPayload);
  Serialize(S.Tlas, TlasPtrs, TlasPayload);
  EXPECT_TRUE(TriPtrs.empty());
  EXPECT_TRUE(BoxPtrs.empty());
  std::vector<uint64_t> Expected = {BlasA, BlasA, BlasB, BlasA, BlasA, BlasB};
  EXPECT_EQ(TlasPtrs, Expected);

  // Deserialize to new addresses, rewriting the pointer table the way an
  // application relocates its bottom-level structures.
  constexpr uint64_t NewA = 0x5550000, NewB = 0x6660000;
  Blob NewTri(TriPayload.size()), NewBox(BoxPayload.size()),
      NewTlas(TlasPayload.size() + 32);
  ASSERT_THAT_EXPECTED(deserializeBlob(TriPayload, {}, NewTri),
                       llvm::HasValue(TriPayload.size()));
  ASSERT_THAT_EXPECTED(deserializeBlob(BoxPayload, {}, NewBox),
                       llvm::HasValue(BoxPayload.size()));
  std::vector<uint64_t> Patched;
  for (uint64_t P : TlasPtrs)
    Patched.push_back(P == BlasA ? NewA : NewB);
  ASSERT_THAT_EXPECTED(deserializeBlob(TlasPayload, Patched, NewTlas),
                       llvm::HasValue(TlasPayload.size()));
  NewTlas.resize(TlasPayload.size());
  MapResolver Moved;
  Moved.Structures[NewA] = &NewTri;
  Moved.Structures[NewB] = &NewBox;
  expectSameFingerprint(Original, fingerprint(NewTlas, Moved));
  // The old addresses no longer resolve through the new TLAS.
  EXPECT_EQ(fingerprint(NewTlas, S.Resolver).size(), Original.size());
  unsigned OldHits = 0;
  for (const ClosestHit &H : fingerprint(NewTlas, S.Resolver))
    OldHits += H.Hit;
  EXPECT_EQ(OldHits, 0u);

  // In-place deserialization (payload aliasing the destination).
  Blob InPlace = TlasPayload;
  ASSERT_THAT_EXPECTED(deserializeBlob(InPlace, Patched, InPlace),
                       llvm::Succeeded());
  EXPECT_EQ(InPlace, NewTlas);

  // Pointer count mismatches and small buffers are rejected.
  Blob Dest(TlasPayload.size());
  EXPECT_THAT_EXPECTED(
      deserializeBlob(TlasPayload, llvm::ArrayRef(Patched).drop_back(), Dest),
      llvm::Failed());
  EXPECT_THAT_EXPECTED(deserializeBlob(TriPayload, Patched, NewTri),
                       llvm::Failed());
  Blob SmallDest(TlasPayload.size() - 1);
  EXPECT_THAT_EXPECTED(deserializeBlob(TlasPayload, Patched, SmallDest),
                       llvm::Failed());
  std::vector<uint64_t> FewPointers(2);
  EXPECT_THAT_ERROR(serializeBlob(S.Tlas, FewPointers, Dest), llvm::Failed());
  EXPECT_THAT_ERROR(serializeBlob(S.Tlas, TlasPtrs, SmallDest), llvm::Failed());
}

/// Each corruption is rejected by full validation, and traversal over the
/// corrupted structure terminates without touching anything out of range.
TEST(BlobTest, RejectsCorruptedBlobs) {
  TestScene S;
  BlobHeader TriH = readHeader(S.Tri), TlasH = readHeader(S.Tlas);
  ASSERT_GT(TriH.NodeCount, 3u);

  struct Case {
    const char *Name;
    Blob Bytes;
    bool IsTop;
  };
  std::vector<Case> Cases;
  auto Add = [&](const char *Name, Blob B, bool IsTop = false) {
    Cases.push_back({Name, std::move(B), IsTop});
  };
  Add("empty", {});
  Add("truncated header", Blob(S.Tri.begin(), S.Tri.begin() + 100));
  Add("truncated body", Blob(S.Tri.begin(), S.Tri.end() - 1));
  Add("truncated tlas", Blob(S.Tlas.begin(), S.Tlas.end() - 160), true);
  Add("bad magic", withHeader(S.Tri, [](BlobHeader &H) { H.Magic ^= 0xFF; }));
  Blob BadCheck = S.Tri;
  BadCheck[offsetof(BlobHeader, RootMin)] ^= 1;
  Add("bad header check", BadCheck);
  Add("bad version",
      withHeader(S.Tri, [](BlobHeader &H) { H.Version = BlobVersion + 1; }));
  Add("version 0", withHeader(S.Tri, [](BlobHeader &H) { H.Version = 0; }));
  Add("OMM offset in version 1", withHeader(S.Tri, [](BlobHeader &H) {
        H.Version = 1;
        H.OmmOffset = H.UsedSize;
      }));
  Add("OMM offset on AABBs",
      withHeader(S.Box, [](BlobHeader &H) { H.OmmOffset = H.UsedSize; }));
  Add("bad kind", withHeader(S.Tri, [](BlobHeader &H) { H.Kind = 3; }));
  Add("bad prim type",
      withHeader(S.Tri, [](BlobHeader &H) { H.PrimType = 2; }));
  Add("tlas with triangles",
      withHeader(S.Tlas, [](BlobHeader &H) { H.PrimType = 0; }), true);
  Add("unknown flags",
      withHeader(S.Tri, [](BlobHeader &H) { H.Flags |= 0x1000; }));
  Add("reserved", withHeader(S.Tri, [](BlobHeader &H) { H.Reserved[3] = 1; }));
  Add("used size beyond span",
      withHeader(S.Tri, [](BlobHeader &H) { H.UsedSize += 16; }));
  Add("misaligned nodes",
      withHeader(S.Tri, [](BlobHeader &H) { H.NodesOffset += 4; }));
  Add("nodes beyond end", withHeader(S.Tri, [](BlobHeader &H) {
        H.NodesOffset = 0xFFFFFFFFFFFFFFF0ull;
      }));
  Add("overlapping sections", withHeader(S.Tri, [](BlobHeader &H) {
        H.RecordsOffset = H.NodesOffset;
      }));
  Add("node count overflow",
      withHeader(S.Tri, [](BlobHeader &H) { H.NodeCount = 0xFFFFFFFF; }));
  Add("too many nodes", withHeader(S.Tri, [](BlobHeader &H) {
        H.NodeCount = 2 * H.RecordCount;
      }));
  Add("records without nodes",
      withHeader(S.Tri, [](BlobHeader &H) { H.NodeCount = 0; }));
  Add("depth over cap",
      withHeader(S.Tri, [](BlobHeader &H) { H.MaxDepth = MaxTreeDepth + 1; }));
  Add("depth under actual",
      withHeader(S.Tri, [](BlobHeader &H) { H.MaxDepth = 1; }));
  Add("primitive count mismatch",
      withHeader(S.Tri, [](BlobHeader &H) { H.PrimitiveCount += 1; }));
  Add("tlas record count",
      withHeader(S.Tlas, [](BlobHeader &H) { H.PrimitiveCount += 1; }), true);
  Add("child cycle", withNode(S.Tri, 0, [](NodeRecord &N) {
        N.PrimitiveCount = 0;
        N.ChildOrFirst = 0;
      }));
  Add("child out of range", withNode(S.Tri, 0, [&](NodeRecord &N) {
        N.PrimitiveCount = 0;
        N.ChildOrFirst = TriH.NodeCount - 1;
      }));
  Add("shared child", withNode(S.Tri, 2, [](NodeRecord &N) {
        N.PrimitiveCount = 0;
        N.ChildOrFirst = 3;
      }));
  Add("leaf range out of bounds",
      withNode(S.Tri, TriH.NodeCount - 1,
               [&](NodeRecord &N) { N.ChildOrFirst = TriH.RecordCount; }));
  Add("leaf range overflow",
      withNode(S.Tri, TriH.NodeCount - 1, [](NodeRecord &N) {
        N.ChildOrFirst = 0xFFFFFFFF;
        N.PrimitiveCount = 2;
      }));
  Add("bad geometry record",
      withRecord<GeometryRecord>(S.Tri, TriH.GeometriesOffset,
                                 [](GeometryRecord &G) { G.Flags = 0x40; }));
  Add("bad primitive geometry index",
      withRecord<PrimitiveRecord>(
          S.Tri, TriH.RecordsOffset,
          [](PrimitiveRecord &R) { R.GeometryIndex = 5; }));
  Add("bad primitive index",
      withRecord<PrimitiveRecord>(
          S.Tri, TriH.RecordsOffset,
          [](PrimitiveRecord &R) { R.PrimitiveIndex = 1000; }));
  Add("bad primitive flags",
      withRecord<PrimitiveRecord>(S.Tri, TriH.RecordsOffset,
                                  [](PrimitiveRecord &R) { R.Flags = 0x80; }));
  Add("duplicate instance index",
      withRecord<InstanceRecord>(S.Tlas, TlasH.RecordsOffset,
                                 [&](InstanceRecord &R) {
                                   InstanceRecord Next;
                                   std::memcpy(&Next,
                                               S.Tlas.data() +
                                                   TlasH.RecordsOffset +
                                                   InstanceRecordSize,
                                               sizeof(Next));
                                   R.InstanceIndex = Next.InstanceIndex;
                                 }),
      true);
  Add("instance padding",
      withRecord<InstanceRecord>(S.Tlas, TlasH.RecordsOffset,
                                 [](InstanceRecord &R) { R.Padding[1] = 9; }),
      true);

  Rng R(4);
  for (const Case &C : Cases) {
    EXPECT_THAT_EXPECTED(validateBlob(C.Bytes, ValidationLevel::Full),
                         llvm::Failed())
        << C.Name;
    Blob Dest(S.Tlas.size() * 2);
    EXPECT_THAT_EXPECTED(cloneBlob(C.Bytes, Dest), llvm::Failed()) << C.Name;
    std::vector<uint64_t> Pointers(TlasH.RecordCount);
    EXPECT_THAT_EXPECTED(deserializeBlob(C.Bytes, Pointers, Dest),
                         llvm::Failed())
        << C.Name;
    // Traversal: use the corrupted bytes in their role.
    MapResolver Res = S.Resolver;
    Blob Tlas = S.Tlas;
    if (C.IsTop)
      Tlas = C.Bytes;
    else
      Res.Structures[BlasA] = &C.Bytes;
    for (int I = 0; I < 50; ++I) {
      RayQuery Q;
      Q.initialize(
          Tlas, &Res, 0, 0xFF,
          makeRay({R.uniform(-10, 10), R.uniform(-3, 3), -10},
                  {R.uniform(-0.2f, 0.2f), R.uniform(-0.2f, 0.2f), 1}));
      unsigned Steps = 0;
      while (Q.proceed() && ++Steps < 100000)
        Q.commitNonOpaqueTriangleHit();
      EXPECT_LT(Steps, 100000u) << C.Name;
    }
  }
}

/// Random byte corruption (with and without a re-sealed header) never
/// makes validation, copies or traversal misbehave; anything that passes
/// full validation is also safely traversable and copyable.
TEST(BlobTest, RandomCorruptionIsSafe) {
  TestScene S;
  Rng R(2024);
  unsigned Accepted = 0;
  for (int Iter = 0; Iter < 3000; ++Iter) {
    bool Top = Iter & 1;
    Blob B = Top ? S.Tlas : S.Tri;
    unsigned Flips = 1 + R.below(8);
    for (unsigned F = 0; F < Flips; ++F) {
      // Bias toward the header and node table.
      size_t Limit = R.below(2) ? std::min<size_t>(B.size(), 512) : B.size();
      B[R.below(Limit)] ^= uint8_t(1u << R.below(8));
    }
    if (R.below(4))
      B = withHeader(B, [](BlobHeader &) {});
    if (R.below(8) == 0)
      B.resize(R.below(B.size()));
    if (B.size() < BlobHeaderSize)
      B.resize(BlobHeaderSize);
    bool Valid =
        bool(llvm::expectedToOptional(validateBlob(B, ValidationLevel::Full)));
    Accepted += Valid;
    Blob Dest(B.size());
    llvm::Expected<uint64_t> Cloned = cloneBlob(B, Dest);
    EXPECT_EQ(bool(Cloned), Valid);
    if (!Cloned)
      llvm::consumeError(Cloned.takeError());
    MapResolver Res = S.Resolver;
    Blob Tlas = S.Tlas;
    if (Top)
      Tlas = B;
    else
      Res.Structures[BlasA] = &B;
    for (int I = 0; I < 4; ++I) {
      RayQuery Q;
      Q.initialize(
          Tlas, &Res, R.below(1024), R.next(),
          makeRay({R.uniform(-10, 10), R.uniform(-3, 3), -10},
                  {R.uniform(-0.2f, 0.2f), R.uniform(-0.2f, 0.2f), 1}));
      unsigned Steps = 0;
      while (Q.proceed() && ++Steps < 100000) {
        if (Q.getCandidateType() == CandidateType::NonOpaqueTriangle)
          Q.commitNonOpaqueTriangleHit();
        else
          Q.commitProceduralPrimitiveHit(Q.getCandidate().T);
      }
      ASSERT_LT(Steps, 100000u);
    }
  }
  // Flips in float payloads keep the structure valid, so some survive.
  EXPECT_GT(Accepted, 0u);
}

TEST(BlobTest, QueriesOnValidBlobs) {
  TestScene S;
  EXPECT_THAT_EXPECTED(getUsedSize(S.Tri), llvm::HasValue(S.Tri.size()));
  EXPECT_THAT_EXPECTED(getBottomLevelPointerCount(S.Tri), llvm::HasValue(0u));
  EXPECT_THAT_EXPECTED(getBottomLevelPointerCount(S.Tlas), llvm::HasValue(6u));
  // Trailing bytes beyond the used size (an oversized AS range) are fine.
  Blob Padded = S.Tri;
  Padded.resize(Padded.size() + 1000, 0xAB);
  EXPECT_THAT_EXPECTED(validateBlob(Padded, ValidationLevel::Full),
                       llvm::Succeeded());
  EXPECT_THAT_EXPECTED(getUsedSize(Padded), llvm::HasValue(S.Tri.size()));
  BlobHeader H = readHeader(S.Tlas);
  EXPECT_EQ(H.Flags, uint32_t(BuildAllowCompaction));
  EXPECT_EQ(H.Kind, uint32_t(StructureKind::TopLevel));
  EXPECT_EQ(H.HeaderCheck, computeHeaderCheck(H));
}

} // namespace
