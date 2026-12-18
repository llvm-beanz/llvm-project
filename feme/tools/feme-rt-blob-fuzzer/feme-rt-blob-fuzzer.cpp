//===- feme-rt-blob-fuzzer.cpp - Fuzzer for acceleration structure blobs --===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Fuzzes the shared ray-tracing engine's handling of untrusted bytes (see
// "Acceleration structures and ray execution" in
// feme/docs/FeMeGraphicsDesign.md). The first input byte selects a mode:
//
//  - 0/1: the rest is an acceleration structure blob, used as a TLAS (0)
//    or as the BLAS a fixed TLAS instances (1). Validation, clone,
//    serialize/deserialize and ray traversal must never misbehave, and
//    must agree: a blob passes full validation iff it can be cloned, and a
//    round trip through serialization reproduces it byte for byte.
//  - 2/3: the rest is raw triangle (2) or AABB (3) data. A build must
//    succeed within its prebuild bound, produce a fully valid blob, and
//    refit in place to the same bytes.
//
//===----------------------------------------------------------------------===//

#include "feme/RayTracing/AccelerationStructure.h"
#include "feme/RayTracing/BuildInput.h"
#include "feme/RayTracing/Builder.h"
#include "feme/RayTracing/Traversal.h"

#include "llvm/Support/ErrorHandling.h"

#include <cstring>
#include <vector>

using namespace llvm;
using namespace feme::raytracing;

namespace {

constexpr uint64_t BlasAddress = 0x1000;

class SingleResolver : public AddressResolver {
public:
  ArrayRef<uint8_t> Blas;
  ArrayRef<uint8_t>
  resolveAccelerationStructure(uint64_t Address) const override {
    return Address == BlasAddress ? Blas : ArrayRef<uint8_t>();
  }
};

void check(bool Condition, const char *Message) {
  if (!Condition)
    report_fatal_error(Twine("feme-rt-blob-fuzzer: ") + Message);
}

template <typename T> bool succeeded(Expected<T> &E) {
  if (E)
    return true;
  consumeError(E.takeError());
  return false;
}

void traceRays(ArrayRef<uint8_t> Tlas, const AddressResolver &Resolver,
               ArrayRef<uint8_t> Seed) {
  for (unsigned I = 0; I < 16; ++I) {
    uint8_t B = Seed.empty() ? uint8_t(I) : Seed[I % Seed.size()];
    Ray R;
    R.Origin = {float(int(B & 7) - 4), float(int(B >> 3 & 7) - 4), -50.0f};
    R.Direction = {float(int(I & 3)) * 0.1f - 0.15f,
                   float(int(I >> 2)) * 0.1f - 0.15f, 1.0f};
    R.TMin = 0.0f;
    R.TMax = I & 1 ? 1e30f : 100.0f;
    RayQuery Q;
    Q.initialize(Tlas, &Resolver, B & 0x3FF, 0xFF, R);
    unsigned Steps = 0;
    while (Q.proceed()) {
      check(++Steps < (1u << 26), "traversal did not terminate");
      if (Q.getCandidateType() == CandidateType::NonOpaqueTriangle)
        Q.commitNonOpaqueTriangleHit();
      else
        Q.commitProceduralPrimitiveHit(Q.getCandidate().T * 0.5f);
    }
  }
}

void fuzzBlob(ArrayRef<uint8_t> Bytes, bool AsTopLevel) {
  Expected<BlobHeader> Full = validateBlob(Bytes, ValidationLevel::Full);
  bool Valid = succeeded(Full);

  std::vector<uint8_t> Copy(Bytes.size());
  Expected<uint64_t> Cloned = cloneBlob(Bytes, Copy);
  check(succeeded(Cloned) == Valid, "clone disagrees with validation");

  if (Valid) {
    Expected<SerializationInfo> Info = getSerializationInfo(Bytes);
    check(succeeded(Info), "valid blob without serialization info");
    std::vector<uint64_t> Pointers(Info->PointerCount);
    std::vector<uint8_t> Payload(Info->PayloadSize);
    check(!errorToBool(serializeBlob(Bytes, Pointers, Payload)),
          "valid blob failed to serialize");
    std::vector<uint8_t> Restored(Info->DeserializedSize);
    Expected<uint64_t> Used = deserializeBlob(Payload, Pointers, Restored);
    check(succeeded(Used), "serialized blob failed to deserialize");
    check(std::memcmp(Restored.data(), Bytes.data(), Restored.size()) == 0,
          "serialization round trip changed the blob");
  }

  SingleResolver Resolver;
  if (AsTopLevel) {
    traceRays(Bytes, Resolver, Bytes);
    return;
  }
  // A fixed TLAS over the fuzzed BLAS (its bounds come from the fuzzed
  // header) with a few instance flag combinations.
  Resolver.Blas = Bytes;
  std::vector<InstanceDesc> Instances;
  const std::array<float, 12> Identity = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
  for (uint32_t Flags = 0; Flags < 16; Flags += 5)
    Instances.push_back(
        makeInstanceDesc(Identity, Flags, 0xFF, 0, Flags, BlasAddress));
  BuildInputs In;
  In.Kind = StructureKind::TopLevel;
  In.Instances.Data =
      ArrayRef<uint8_t>(reinterpret_cast<const uint8_t *>(Instances.data()),
                        Instances.size() * sizeof(InstanceDesc));
  In.Instances.Count = Instances.size();
  Expected<PrebuildInfo> Prebuild = getPrebuildInfo(In);
  check(succeeded(Prebuild), "prebuild of a fixed TLAS failed");
  std::vector<uint8_t> Tlas(Prebuild->ResultDataMaxSize);
  Expected<uint64_t> Used = buildAccelerationStructure(In, Tlas, &Resolver);
  check(succeeded(Used), "build of a fixed TLAS failed");
  traceRays(Tlas, Resolver, Bytes);
}

void fuzzBuild(ArrayRef<uint8_t> Bytes, bool Boxes) {
  GeometryDesc G;
  if (Boxes) {
    G.Type = GeometryType::AABBs;
    G.AABBs.Data = Bytes;
    G.AABBs.Stride = 24;
    G.AABBs.Count = Bytes.size() / 24;
  } else {
    G.Type = GeometryType::Triangles;
    G.Triangles.VertexData = Bytes;
    G.Triangles.VertexStride = 12;
    G.Triangles.VertexCount = Bytes.size() / 12;
    G.Triangles.TriangleCount = Bytes.size() / 36;
  }
  BuildInputs In;
  In.Flags = BuildAllowUpdate;
  In.Geometries = ArrayRef<GeometryDesc>(&G, 1);
  Expected<PrebuildInfo> Prebuild = getPrebuildInfo(In);
  check(succeeded(Prebuild), "prebuild failed");
  std::vector<uint8_t> Blob(Prebuild->ResultDataMaxSize);
  Expected<uint64_t> Used = buildAccelerationStructure(In, Blob);
  check(succeeded(Used), "build failed");
  check(*Used <= Prebuild->ResultDataMaxSize, "build exceeded its bound");
  Blob.resize(*Used);
  Expected<BlobHeader> H = validateBlob(Blob, ValidationLevel::Full);
  check(succeeded(H), "built blob failed validation");
  std::vector<uint8_t> Refit = Blob;
  Expected<uint64_t> Updated = updateAccelerationStructure(In, Refit, Refit);
  check(succeeded(Updated), "refit failed");
  check(Refit == Blob, "refit with identical inputs changed the blob");
  fuzzBlob(Blob, /*AsTopLevel=*/false);
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *Data, size_t Size) {
  if (Size == 0)
    return 0;
  ArrayRef<uint8_t> Bytes(Data + 1, Size - 1);
  switch (Data[0] & 3) {
  case 0:
    fuzzBlob(Bytes, /*AsTopLevel=*/true);
    break;
  case 1:
    fuzzBlob(Bytes, /*AsTopLevel=*/false);
    break;
  case 2:
    fuzzBuild(Bytes, /*Boxes=*/false);
    break;
  default:
    fuzzBuild(Bytes, /*Boxes=*/true);
    break;
  }
  return 0;
}
