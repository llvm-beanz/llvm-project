//===- RayTracingTestUtils.h - Shared ray-tracing test helpers --*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_UNITTESTS_RAYTRACING_RAYTRACINGTESTUTILS_H
#define FEME_UNITTESTS_RAYTRACING_RAYTRACINGTESTUTILS_H

#include "feme/RayTracing/AccelerationStructure.h"
#include "feme/RayTracing/BuildInput.h"
#include "feme/RayTracing/Builder.h"
#include "feme/RayTracing/Traversal.h"

#include "llvm/Testing/Support/Error.h"
#include "gtest/gtest.h"

#include <array>
#include <cstring>
#include <map>
#include <vector>

namespace feme::raytracing::test {

using Blob = std::vector<uint8_t>;

/// Maps fake API addresses to blobs and raw memory.
class MapResolver : public AddressResolver {
public:
  std::map<uint64_t, const Blob *> Structures;
  std::map<uint64_t, std::vector<uint8_t>> Memory;

  llvm::ArrayRef<uint8_t>
  resolveAccelerationStructure(uint64_t Address) const override {
    auto It = Structures.find(Address);
    if (It == Structures.end())
      return {};
    return *It->second;
  }
  bool readMemory(uint64_t Address,
                  llvm::MutableArrayRef<uint8_t> Out) const override {
    auto It = Memory.find(Address);
    if (It == Memory.end() || It->second.size() < Out.size())
      return false;
    std::memcpy(Out.data(), It->second.data(), Out.size());
    return true;
  }
};

template <typename T> llvm::ArrayRef<uint8_t> bytesOf(const std::vector<T> &V) {
  return llvm::ArrayRef<uint8_t>(reinterpret_cast<const uint8_t *>(V.data()),
                                 V.size() * sizeof(T));
}

/// A triangle-list geometry over float3 vertices (non-indexed).
inline GeometryDesc triangleGeometry(const std::vector<float> &Vertices,
                                     uint32_t Flags = GeometryOpaque) {
  GeometryDesc G;
  G.Type = GeometryType::Triangles;
  G.Flags = Flags;
  G.Triangles.VertexData = bytesOf(Vertices);
  G.Triangles.VertexStride = 12;
  G.Triangles.VertexCount = Vertices.size() / 3;
  G.Triangles.Format = VertexFormat::R32G32B32Float;
  G.Triangles.TriangleCount = Vertices.size() / 9;
  return G;
}

inline GeometryDesc aabbGeometry(const std::vector<float> &Boxes,
                                 uint32_t Flags = 0) {
  GeometryDesc G;
  G.Type = GeometryType::AABBs;
  G.Flags = Flags;
  G.AABBs.Data = bytesOf(Boxes);
  G.AABBs.Stride = 24;
  G.AABBs.Count = Boxes.size() / 6;
  return G;
}

/// Builds \p Inputs into a blob sized by the prebuild query, checks the
/// bound, and trims the blob to its used size.
inline Blob build(const BuildInputs &Inputs,
                  const AddressResolver *Resolver = nullptr) {
  llvm::Expected<PrebuildInfo> Info = getPrebuildInfo(Inputs);
  EXPECT_THAT_EXPECTED(Info, llvm::Succeeded());
  if (!Info)
    return {};
  Blob Out(Info->ResultDataMaxSize, 0xCD);
  llvm::Expected<uint64_t> Used =
      buildAccelerationStructure(Inputs, Out, Resolver);
  EXPECT_THAT_EXPECTED(Used, llvm::Succeeded());
  if (!Used)
    return {};
  EXPECT_LE(*Used, Info->ResultDataMaxSize);
  Out.resize(*Used);
  return Out;
}

inline Blob buildBlas(llvm::ArrayRef<GeometryDesc> Geometries,
                      uint32_t Flags = 0) {
  BuildInputs In;
  In.Kind = StructureKind::BottomLevel;
  In.Flags = Flags;
  In.Geometries = Geometries;
  return build(In);
}

inline std::array<float, 12> identity3x4() {
  return {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
}

inline std::array<float, 12> translation(float X, float Y, float Z) {
  return {1, 0, 0, X, 0, 1, 0, Y, 0, 0, 1, Z};
}

inline Blob buildTlas(const std::vector<InstanceDesc> &Instances,
                      const AddressResolver &Resolver, uint32_t Flags = 0) {
  BuildInputs In;
  In.Kind = StructureKind::TopLevel;
  In.Flags = Flags;
  In.Instances.Data = bytesOf(Instances);
  In.Instances.Count = Instances.size();
  return build(In, &Resolver);
}

inline Ray makeRay(std::array<float, 3> Origin, std::array<float, 3> Dir,
                   float TMin = 0.0f, float TMax = 1e30f) {
  Ray R;
  R.Origin = Origin;
  R.Direction = Dir;
  R.TMin = TMin;
  R.TMax = TMax;
  return R;
}

/// Result of an all-opaque closest-hit query.
struct ClosestHit {
  bool Hit = false;
  HitState State;
};

inline ClosestHit closestHit(const Blob &Tlas, const AddressResolver &Resolver,
                             const Ray &R, uint32_t Flags = 0,
                             uint32_t Mask = 0xFF) {
  RayQuery Q;
  Q.initialize(Tlas, &Resolver, Flags, Mask, R);
  while (Q.proceed()) {
    if (Q.getCandidateType() == CandidateType::NonOpaqueTriangle)
      Q.commitNonOpaqueTriangleHit();
  }
  ClosestHit Out;
  Out.Hit = Q.getCommittedStatus() != CommittedStatus::Nothing;
  Out.State = Q.getCommitted();
  return Out;
}

inline bool sameHit(const ClosestHit &A, const ClosestHit &B) {
  if (A.Hit != B.Hit)
    return false;
  if (!A.Hit)
    return true;
  return A.State.T == B.State.T &&
         A.State.PrimitiveIndex == B.State.PrimitiveIndex &&
         A.State.GeometryIndex == B.State.GeometryIndex &&
         A.State.InstanceIndex == B.State.InstanceIndex &&
         A.State.Barycentrics == B.State.Barycentrics &&
         A.State.FrontFace == B.State.FrontFace;
}

/// Deterministic xorshift generator for property tests.
class Rng {
public:
  explicit Rng(uint64_t Seed) : State(Seed * 2654435761u + 1) {}
  uint32_t next() {
    State ^= State << 13;
    State ^= State >> 7;
    State ^= State << 17;
    return uint32_t(State >> 16);
  }
  float uniform(float Lo, float Hi) {
    return Lo + (Hi - Lo) * float(next() % 1000000) / 1000000.0f;
  }
  uint32_t below(uint32_t N) { return N ? next() % N : 0; }

private:
  uint64_t State;
};

} // namespace feme::raytracing::test

#endif // FEME_UNITTESTS_RAYTRACING_RAYTRACINGTESTUTILS_H
