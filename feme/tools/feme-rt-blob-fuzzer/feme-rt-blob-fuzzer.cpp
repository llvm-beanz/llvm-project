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
//  - 4: the rest is an opacity micromap array blob, checked like 0/1 and
//    then linked from a fixed BLAS whose rays allow OMMs.
//  - 5: the rest is an OMM array build (a small histogram, descriptors and
//    OMM bits) plus a per-triangle OMM index buffer. The array build must
//    stay within its bound and validate; a BLAS linking it must build,
//    refit, round-trip and trace like mode 2.
//
//===----------------------------------------------------------------------===//

#include "feme/RayTracing/AccelerationStructure.h"
#include "feme/RayTracing/BuildInput.h"
#include "feme/RayTracing/Builder.h"
#include "feme/RayTracing/OpacityMicromap.h"
#include "feme/RayTracing/Traversal.h"

#include "llvm/Support/ErrorHandling.h"

#include <cstring>
#include <vector>

using namespace llvm;
using namespace feme::raytracing;

namespace {

constexpr uint64_t BlasAddress = 0x1000;
constexpr uint64_t OmmArrayAddress = 0x2000;

class SingleResolver : public AddressResolver {
public:
  ArrayRef<uint8_t> Blas;
  ArrayRef<uint8_t> OmmArray;
  ArrayRef<uint8_t>
  resolveAccelerationStructure(uint64_t Address) const override {
    if (Address == BlasAddress)
      return Blas;
    return Address == OmmArrayAddress ? OmmArray : ArrayRef<uint8_t>();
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
               ArrayRef<uint8_t> Seed, bool AllowOmms = false) {
  for (unsigned I = 0; I < 16; ++I) {
    uint8_t B = Seed.empty() ? uint8_t(I) : Seed[I % Seed.size()];
    Ray R;
    R.Origin = {float(int(B & 7) - 4), float(int(B >> 3 & 7) - 4), -50.0f};
    R.Direction = {float(int(I & 3)) * 0.1f - 0.15f,
                   float(int(I >> 2)) * 0.1f - 0.15f, 1.0f};
    R.TMin = 0.0f;
    R.TMax = I & 1 ? 1e30f : 100.0f;
    RayQuery Q;
    uint32_t Flags = B;
    if (AllowOmms && (I & 2))
      Flags |= RayFlagForceOpacityMicromap2State;
    Q.initialize(Tlas, &Resolver, Flags, 0xFF, R, AllowOmms);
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

void traceThroughTlas(const SingleResolver &Resolver,
                      ArrayRef<uint32_t> InstanceFlags, ArrayRef<uint8_t> Seed,
                      bool AllowOmms);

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
  traceThroughTlas(Resolver, {0, 5, 10, 15}, Bytes, /*AllowOmms=*/false);
}

void traceThroughTlas(const SingleResolver &Resolver,
                      ArrayRef<uint32_t> InstanceFlags, ArrayRef<uint8_t> Seed,
                      bool AllowOmms) {
  std::vector<InstanceDesc> Instances;
  const std::array<float, 12> Identity = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
  for (uint32_t Flags : InstanceFlags)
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
  traceRays(Tlas, Resolver, Seed, AllowOmms);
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

const uint32_t OmmInstanceFlags[] = {
    0, InstanceForceOmm2State, InstanceDisableOmms,
    InstanceForceOmm2State | InstanceForceNonOpaque};

/// Builds four triangles tiling x in [-4, 4) that link the OMM array at
/// OmmArrayAddress through \p Indices, checks the build, and traces rays
/// that allow OMMs through it.
void fuzzLinkedBlas(SingleResolver &Resolver, ArrayRef<uint8_t> Indices,
                    OmmIndexFormat Format, ArrayRef<uint8_t> Seed) {
  std::vector<float> Vertices;
  for (int I = 0; I < 4; ++I) {
    float X = float(-4 + 2 * I);
    for (float V : {X, -4.0f, 0.0f, X + 2, -4.0f, 0.0f, X, 4.0f, 0.0f})
      Vertices.push_back(V);
  }
  GeometryDesc G;
  G.Type = GeometryType::Triangles;
  G.Triangles.VertexData =
      ArrayRef<uint8_t>(reinterpret_cast<const uint8_t *>(Vertices.data()),
                        Vertices.size() * sizeof(float));
  G.Triangles.VertexStride = 12;
  G.Triangles.VertexCount = 12;
  G.Triangles.TriangleCount = 4;
  G.Omm.Enabled = true;
  G.Omm.ArrayAddress = OmmArrayAddress;
  G.Omm.IndexData = Indices;
  G.Omm.IndexFormat = Format;
  G.Omm.BaseLocation = Seed.empty() ? 0 : Seed[0] & 3;
  BuildInputs In;
  In.Flags = BuildAllowUpdate;
  In.Geometries = ArrayRef<GeometryDesc>(&G, 1);
  Expected<PrebuildInfo> Prebuild = getPrebuildInfo(In);
  check(succeeded(Prebuild), "OMM-linked prebuild failed");
  std::vector<uint8_t> Blas(Prebuild->ResultDataMaxSize);
  Expected<uint64_t> Used = buildAccelerationStructure(In, Blas);
  check(succeeded(Used), "OMM-linked build failed");
  Blas.resize(*Used);
  Expected<BlobHeader> H = validateBlob(Blas, ValidationLevel::Full);
  check(succeeded(H), "OMM-linked blob failed validation");
  std::vector<uint8_t> Refit = Blas;
  Expected<uint64_t> Updated = updateAccelerationStructure(In, Refit, Refit);
  check(succeeded(Updated), "OMM-linked refit failed");
  check(Refit == Blas, "OMM-linked refit changed the blob");
  fuzzBlob(Blas, /*AsTopLevel=*/false);
  Resolver.Blas = Blas;
  traceThroughTlas(Resolver, OmmInstanceFlags, Seed, /*AllowOmms=*/true);
}

void fuzzOmmArrayBlob(ArrayRef<uint8_t> Bytes) {
  Expected<OmmArrayHeader> Full = validateOmmArray(Bytes, /*Full=*/true);
  bool Valid = succeeded(Full);
  std::vector<uint8_t> Copy(Bytes.size());
  Expected<uint64_t> Cloned = cloneBlob(Bytes, Copy);
  check(succeeded(Cloned) == Valid, "OMM clone disagrees with validation");
  if (Valid) {
    Expected<SerializationInfo> Info = getSerializationInfo(Bytes);
    check(succeeded(Info), "valid OMM array without serialization info");
    check(Info->PointerCount == 0, "OMM array with pointers");
    std::vector<uint8_t> Payload(Info->PayloadSize);
    check(!errorToBool(serializeBlob(Bytes, {}, Payload)),
          "valid OMM array failed to serialize");
    std::vector<uint8_t> Restored(Info->DeserializedSize);
    Expected<uint64_t> Used = deserializeBlob(Payload, {}, Restored);
    check(succeeded(Used), "serialized OMM array failed to deserialize");
    check(std::memcmp(Restored.data(), Bytes.data(), Restored.size()) == 0,
          "OMM serialization round trip changed the array");
  }

  Expected<OmmArrayHeader> Header = validateOmmArray(Bytes, /*Full=*/false);
  if (succeeded(Header))
    for (uint32_t I = 0; I < 64; ++I) {
      uint8_t B = Bytes[I % Bytes.size()];
      std::optional<uint32_t> State =
          lookupOmmState(Bytes, *Header, I, (B & 15) / 16.0f, (B >> 4) / 16.0f);
      check(!State || *State <= OmmUnknownOpaque, "OMM state out of range");
    }

  SingleResolver Resolver;
  Resolver.OmmArray = Bytes;
  // Indices 0..2 and the four special indices.
  const uint8_t Indices[] = {0, 1, 0xFF, 0xFC, 2, 0xFE, 0xFD, 3};
  fuzzLinkedBlas(Resolver, Indices, OmmIndexFormat::UInt8, Bytes);
}

void fuzzOmmBuild(ArrayRef<uint8_t> Bytes) {
  if (Bytes.size() < 2)
    return;
  OmmHistogramEntry Entries[4];
  unsigned EntryCount = 1 + (Bytes[0] & 3);
  OmmIndexFormat IndexFormat = OmmIndexFormat(Bytes[0] >> 2 & 3);
  Bytes = Bytes.drop_front();
  if (Bytes.size() < EntryCount * 3)
    return;
  for (unsigned I = 0; I < EntryCount; ++I) {
    Entries[I].Count = Bytes[3 * I] & 3;
    Entries[I].SubdivisionLevel = Bytes[3 * I + 1] % 14;
    Entries[I].Format = Bytes[3 * I + 2] % 3;
  }
  Bytes = Bytes.drop_front(EntryCount * 3);
  OmmArrayInputs In;
  In.Histogram = ArrayRef<OmmHistogramEntry>(Entries, EntryCount);
  // Descriptors come first in the remaining bytes, OMM bits from the middle
  // on (the two may overlap), and indices from the end.
  In.Descs = Bytes;
  In.InputData = Bytes.drop_front(Bytes.size() / 2);
  Expected<uint64_t> Bound = getOmmArrayPrebuildSize(In);
  if (!succeeded(Bound)) {
    std::vector<uint8_t> Scratch(4096);
    Expected<uint64_t> Rejected = buildOmmArray(In, Scratch);
    check(!succeeded(Rejected),
          "OMM build accepted inputs its prebuild rejected");
    return;
  }
  std::vector<uint8_t> Array(*Bound);
  Expected<uint64_t> Used = buildOmmArray(In, Array);
  check(succeeded(Used), "OMM build failed");
  check(*Used <= *Bound, "OMM build exceeded its bound");
  Array.resize(*Used);
  Expected<OmmArrayHeader> Built = validateOmmArray(Array, /*Full=*/true);
  check(succeeded(Built), "built OMM array failed validation");
  fuzzOmmArrayBlob(Array);

  SingleResolver Resolver;
  Resolver.OmmArray = Array;
  fuzzLinkedBlas(Resolver, Bytes.take_back(16), IndexFormat, Bytes);
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *Data, size_t Size) {
  if (Size == 0)
    return 0;
  ArrayRef<uint8_t> Bytes(Data + 1, Size - 1);
  switch (Data[0] & 7) {
  case 0:
    fuzzBlob(Bytes, /*AsTopLevel=*/true);
    break;
  case 1:
    fuzzBlob(Bytes, /*AsTopLevel=*/false);
    break;
  case 2:
    fuzzBuild(Bytes, /*Boxes=*/false);
    break;
  case 3:
    fuzzBuild(Bytes, /*Boxes=*/true);
    break;
  case 4:
    if (!Bytes.empty())
      fuzzOmmArrayBlob(Bytes);
    break;
  default:
    fuzzOmmBuild(Bytes);
    break;
  }
  return 0;
}
