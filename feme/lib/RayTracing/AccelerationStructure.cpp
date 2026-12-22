//===- AccelerationStructure.cpp - Canonical AS blob ---------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/RayTracing/AccelerationStructure.h"
#include "BlobAccess.h"
#include "feme/RayTracing/OpacityMicromap.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/CheckedArithmetic.h"
#include "llvm/Support/MathExtras.h"

#include <cstring>
#include <optional>
#include <vector>

using namespace llvm;
using namespace feme::raytracing;

AddressResolver::~AddressResolver() = default;

bool AddressResolver::readMemory(uint64_t, MutableArrayRef<uint8_t>) const {
  return false;
}

uint32_t feme::raytracing::computeHeaderCheck(const BlobHeader &Header) {
  BlobHeader Copy = Header;
  Copy.HeaderCheck = 0;
  uint8_t Bytes[sizeof(BlobHeader)];
  std::memcpy(Bytes, &Copy, sizeof(Copy));
  uint32_t Hash = 2166136261u;
  for (uint8_t B : Bytes) {
    Hash ^= B;
    Hash *= 16777619u;
  }
  return Hash;
}

static Error blobError(const Twine &Message) {
  return createStringError(inconvertibleErrorCode(),
                           "invalid acceleration structure: " + Message);
}

uint64_t blob::getRecordSize(const BlobHeader &Header) {
  return Header.Kind == static_cast<uint32_t>(StructureKind::TopLevel)
             ? InstanceRecordSize
             : PrimitiveRecordSize;
}

/// Checks that [Offset, Offset + Count * Size) lies within [Begin, End) and
/// returns its end, or std::nullopt.
static std::optional<uint64_t> sectionEnd(uint64_t Offset, uint64_t Count,
                                          uint64_t Size, uint64_t Begin,
                                          uint64_t End) {
  if (Offset < Begin || Offset % 16 != 0)
    return std::nullopt;
  std::optional<uint64_t> Bytes = checkedMulUnsigned(Count, Size);
  if (!Bytes)
    return std::nullopt;
  std::optional<uint64_t> Last = checkedAddUnsigned(Offset, *Bytes);
  if (!Last || *Last > End)
    return std::nullopt;
  return Last;
}

static Error validateHeader(const BlobHeader &H, uint64_t Available) {
  if (H.Magic != BlobMagic)
    return blobError("bad magic");
  if (H.Version < BlobMinVersion || H.Version > BlobVersion)
    return blobError("unsupported version " + Twine(H.Version));
  if (H.HeaderCheck != computeHeaderCheck(H))
    return blobError("header check mismatch");
  bool IsTop = H.Kind == static_cast<uint32_t>(StructureKind::TopLevel);
  bool IsBottom = H.Kind == static_cast<uint32_t>(StructureKind::BottomLevel);
  if (!IsTop && !IsBottom)
    return blobError("bad kind");
  if (IsTop && H.PrimType != static_cast<uint32_t>(PrimitiveType::Instances))
    return blobError("top level structure without instances");
  if (IsBottom &&
      H.PrimType != static_cast<uint32_t>(PrimitiveType::Triangles) &&
      H.PrimType != static_cast<uint32_t>(PrimitiveType::AABBs))
    return blobError("bad primitive type");
  if (H.Flags & ~BuildKnownFlags)
    return blobError("unknown build flags");
  if (H.MaxDepth > MaxTreeDepth)
    return blobError("tree too deep");
  for (uint32_t R : H.Reserved)
    if (R != 0)
      return blobError("non-zero reserved field");
  // Version 1 kept the OMM offset's bytes reserved.
  if (H.OmmOffset != 0 &&
      (H.Version < 2 || !IsBottom ||
       H.PrimType != static_cast<uint32_t>(PrimitiveType::Triangles)))
    return blobError("opacity micromaps outside a version 2 triangle BLAS");
  if (H.UsedSize < BlobHeaderSize || H.UsedSize > Available)
    return blobError("used size " + Twine(H.UsedSize) +
                     " outside the available " + Twine(Available) + " bytes");
  if (H.PrimitiveCount > (IsTop ? MaxInstanceCount : MaxPrimitiveCount))
    return blobError("too many primitives");
  if (H.RecordCount > H.PrimitiveCount)
    return blobError("more records than primitives");
  if (IsTop && H.RecordCount != H.PrimitiveCount)
    return blobError("top level structure must store every instance");
  if (H.GeometryCount > MaxGeometryCount || (IsTop && H.GeometryCount != 0))
    return blobError("bad geometry count");
  if ((H.NodeCount == 0) != (H.RecordCount == 0))
    return blobError("node/record count mismatch");
  if (H.RecordCount != 0 &&
      uint64_t(H.NodeCount) > 2 * uint64_t(H.RecordCount) - 1)
    return blobError("too many nodes");
  std::optional<uint64_t> End =
      sectionEnd(H.GeometriesOffset, H.GeometryCount, GeometryRecordSize,
                 BlobHeaderSize, H.UsedSize);
  if (End)
    End = sectionEnd(H.NodesOffset, H.NodeCount, NodeRecordSize, *End,
                     H.UsedSize);
  if (End)
    End = sectionEnd(H.RecordsOffset, H.RecordCount, blob::getRecordSize(H),
                     *End, H.UsedSize);
  if (End && H.OmmOffset != 0) {
    End = sectionEnd(H.OmmOffset, H.GeometryCount, sizeof(uint64_t), *End,
                     H.UsedSize);
    // The addresses end within UsedSize, so aligning cannot overflow.
    if (End)
      End = sectionEnd(getOmmIndicesOffset(H), H.RecordCount, sizeof(uint32_t),
                       *End, H.UsedSize);
  }
  if (!End)
    return blobError("section out of range");
  return Error::success();
}

uint64_t feme::raytracing::getOmmIndicesOffset(const BlobHeader &H) {
  return H.OmmOffset + alignTo(uint64_t(H.GeometryCount) * 8, 16);
}

/// The OMM array address of geometry \p G of a header-validated blob, or 0
/// when it has none (or is unreadable).
static uint64_t readOmmArrayAddress(ArrayRef<uint8_t> Blob, const BlobHeader &H,
                                    uint32_t G) {
  GeometryRecord R;
  uint64_t Address;
  if (H.OmmOffset == 0 ||
      !blob::readAt(Blob, H.GeometriesOffset + G * GeometryRecordSize, R) ||
      !(R.OmmFlags & GeometryHasOmm) ||
      !blob::readAt(Blob, H.OmmOffset + G * sizeof(uint64_t), Address))
    return 0;
  return Address;
}

static Error validateContents(ArrayRef<uint8_t> Blob, const BlobHeader &H) {
  bool IsTop = H.Kind == static_cast<uint32_t>(StructureKind::TopLevel);
  std::vector<GeometryRecord> Geometries(H.GeometryCount);
  uint64_t PrimitiveSum = 0;
  for (uint32_t I = 0; I < H.GeometryCount; ++I) {
    GeometryRecord &G = Geometries[I];
    if (!blob::readAt(Blob, H.GeometriesOffset + I * GeometryRecordSize, G))
      return blobError("truncated geometry table");
    if (G.Type != H.PrimType || (G.Flags & ~GeometryKnownFlags) ||
        (G.OmmFlags & ~uint32_t(GeometryHasOmm)) ||
        ((G.OmmFlags & GeometryHasOmm) && H.OmmOffset == 0))
      return blobError("bad geometry record " + Twine(I));
    uint64_t Address = 0;
    if (H.OmmOffset != 0 &&
        (!blob::readAt(Blob, H.OmmOffset + I * sizeof(uint64_t), Address) ||
         (Address != 0 && !(G.OmmFlags & GeometryHasOmm))))
      return blobError("bad opacity micromap address " + Twine(I));
    PrimitiveSum += G.PrimitiveCount;
  }
  if (!IsTop && PrimitiveSum != H.PrimitiveCount)
    return blobError("geometry primitive counts do not add up");

  // Children always have larger indices than their parent, so one ascending
  // pass sees every parent before its children.
  std::vector<uint8_t> HasParent(H.NodeCount, 0);
  std::vector<uint8_t> Depth(H.NodeCount, 0);
  std::vector<uint8_t> Covered(H.RecordCount, 0);
  for (uint32_t I = 0; I < H.NodeCount; ++I) {
    NodeRecord N;
    if (!blob::readAt(Blob, H.NodesOffset + uint64_t(I) * NodeRecordSize, N))
      return blobError("truncated node table");
    if (I != 0 && !HasParent[I])
      return blobError("unreachable node " + Twine(I));
    if (N.PrimitiveCount == 0) {
      uint64_t C = N.ChildOrFirst;
      if (C <= I || C + 1 >= H.NodeCount)
        return blobError("bad child index at node " + Twine(I));
      if (HasParent[C] || HasParent[C + 1])
        return blobError("shared child at node " + Twine(I));
      if (Depth[I] + 1u > H.MaxDepth)
        return blobError("node deeper than the recorded depth");
      HasParent[C] = HasParent[C + 1] = 1;
      Depth[C] = Depth[C + 1] = Depth[I] + 1;
      continue;
    }
    if (uint64_t(N.ChildOrFirst) + N.PrimitiveCount > H.RecordCount)
      return blobError("leaf range out of bounds at node " + Twine(I));
    for (uint32_t R = 0; R < N.PrimitiveCount; ++R) {
      if (Covered[N.ChildOrFirst + R])
        return blobError("record referenced twice");
      Covered[N.ChildOrFirst + R] = 1;
    }
  }
  for (uint8_t C : Covered)
    if (!C)
      return blobError("record not referenced by any leaf");

  if (IsTop) {
    std::vector<uint8_t> Seen(H.PrimitiveCount, 0);
    for (uint32_t I = 0; I < H.RecordCount; ++I) {
      InstanceRecord R;
      if (!blob::readAt(Blob,
                        H.RecordsOffset + uint64_t(I) * InstanceRecordSize, R))
        return blobError("truncated instance records");
      if (R.InstanceIndex >= H.PrimitiveCount || Seen[R.InstanceIndex])
        return blobError("bad instance index in record " + Twine(I));
      Seen[R.InstanceIndex] = 1;
      if (R.Flags & ~uint32_t(RecordInactive | InstanceSingular))
        return blobError("bad instance flags in record " + Twine(I));
      for (uint32_t P : R.Padding)
        if (P != 0)
          return blobError("non-zero instance padding");
    }
    return Error::success();
  }
  for (uint32_t I = 0; I < H.RecordCount; ++I) {
    PrimitiveRecord R;
    if (!blob::readAt(Blob, H.RecordsOffset + uint64_t(I) * PrimitiveRecordSize,
                      R))
      return blobError("truncated primitive records");
    if (R.GeometryIndex >= H.GeometryCount ||
        R.PrimitiveIndex >= Geometries[R.GeometryIndex].PrimitiveCount)
      return blobError("bad primitive reference in record " + Twine(I));
    if ((R.Flags & ~uint32_t(GeometryKnownFlags | RecordInactive)) ||
        (R.Flags & GeometryKnownFlags) != Geometries[R.GeometryIndex].Flags)
      return blobError("bad primitive flags in record " + Twine(I));
  }
  return Error::success();
}

Expected<BlobHeader> feme::raytracing::validateBlob(ArrayRef<uint8_t> Blob,
                                                    ValidationLevel Level) {
  BlobHeader H;
  if (!blob::readAt(Blob, 0, H))
    return blobError("truncated header");
  if (Error E = validateHeader(H, Blob.size()))
    return std::move(E);
  if (Level == ValidationLevel::Full)
    if (Error E = validateContents(Blob, H))
      return std::move(E);
  return H;
}

Expected<uint64_t> feme::raytracing::getUsedSize(ArrayRef<uint8_t> Blob) {
  if (isOmmArrayBlob(Blob)) {
    Expected<OmmArrayHeader> H = validateOmmArray(Blob, /*Full=*/false);
    if (!H)
      return H.takeError();
    return H->UsedSize;
  }
  Expected<BlobHeader> H = validateBlob(Blob, ValidationLevel::Header);
  if (!H)
    return H.takeError();
  return H->UsedSize;
}

/// Fully validates either kind of blob and returns its used size.
static Expected<uint64_t> validateAnyBlob(ArrayRef<uint8_t> Blob) {
  if (isOmmArrayBlob(Blob)) {
    Expected<OmmArrayHeader> H = validateOmmArray(Blob, /*Full=*/true);
    if (!H)
      return H.takeError();
    return H->UsedSize;
  }
  Expected<BlobHeader> H = validateBlob(Blob, ValidationLevel::Full);
  if (!H)
    return H.takeError();
  return H->UsedSize;
}

Expected<uint64_t> feme::raytracing::cloneBlob(ArrayRef<uint8_t> Src,
                                               MutableArrayRef<uint8_t> Dest) {
  Expected<uint64_t> Used = validateAnyBlob(Src);
  if (!Used)
    return Used.takeError();
  if (Dest.size() < *Used)
    return createStringError(inconvertibleErrorCode(),
                             "copy destination too small: " +
                                 Twine(Dest.size()) + " < " + Twine(*Used));
  std::memmove(Dest.data(), Src.data(), *Used);
  return *Used;
}

Expected<uint64_t> feme::raytracing::getCompactedSize(ArrayRef<uint8_t> Src) {
  return getUsedSize(Src);
}

Expected<uint64_t>
feme::raytracing::compactBlob(ArrayRef<uint8_t> Src,
                              MutableArrayRef<uint8_t> Dest) {
  return cloneBlob(Src, Dest);
}

Expected<uint64_t>
feme::raytracing::getBottomLevelPointerCount(ArrayRef<uint8_t> Src) {
  Expected<uint64_t> Used = getUsedSize(Src);
  if (!Used)
    return Used.takeError();
  if (isOmmArrayBlob(Src))
    return 0;
  BlobHeader H;
  blob::readAt(Src, 0, H);
  return H.Kind == static_cast<uint32_t>(StructureKind::TopLevel)
             ? H.RecordCount
             : 0;
}

/// The serialized pointers of a header-validated blob: instance BLAS
/// addresses by input index (TLAS) or non-zero OMM array addresses by
/// geometry (BLAS).
static SerializationInfo getPointerInfo(ArrayRef<uint8_t> Src,
                                        const BlobHeader &H) {
  SerializationInfo Info;
  Info.PayloadSize = H.UsedSize;
  Info.DeserializedSize = H.UsedSize;
  Info.PointerCount = 0;
  if (H.Kind == static_cast<uint32_t>(StructureKind::TopLevel)) {
    Info.PointerCount = H.RecordCount;
    Info.PointerKind = SerializedPointerKind::BottomLevel;
    return Info;
  }
  if (H.OmmOffset == 0)
    return Info;
  for (uint32_t G = 0; G < H.GeometryCount; ++G)
    Info.PointerCount += readOmmArrayAddress(Src, H, G) != 0;
  Info.PointerKind = SerializedPointerKind::OpacityMicromaps;
  return Info;
}

Expected<SerializationInfo>
feme::raytracing::getSerializationInfo(ArrayRef<uint8_t> Src) {
  if (isOmmArrayBlob(Src)) {
    Expected<uint64_t> Used = getUsedSize(Src);
    if (!Used)
      return Used.takeError();
    SerializationInfo Info;
    Info.PayloadSize = *Used;
    Info.DeserializedSize = *Used;
    Info.PointerCount = 0;
    return Info;
  }
  Expected<BlobHeader> H = validateBlob(Src, ValidationLevel::Header);
  if (!H)
    return H.takeError();
  return getPointerInfo(Src, *H);
}

Error feme::raytracing::serializeBlob(ArrayRef<uint8_t> Src,
                                      MutableArrayRef<uint64_t> Pointers,
                                      MutableArrayRef<uint8_t> Payload) {
  if (isOmmArrayBlob(Src)) {
    Expected<uint64_t> Used = validateAnyBlob(Src);
    if (!Used)
      return Used.takeError();
    if (Payload.size() < *Used)
      return createStringError(inconvertibleErrorCode(),
                               "serialization destination too small");
    std::memmove(Payload.data(), Src.data(), *Used);
    return Error::success();
  }
  Expected<BlobHeader> H = validateBlob(Src, ValidationLevel::Full);
  if (!H)
    return H.takeError();
  SerializationInfo Info = getPointerInfo(Src, *H);
  if (Payload.size() < H->UsedSize || Pointers.size() < Info.PointerCount)
    return createStringError(inconvertibleErrorCode(),
                             "serialization destination too small");
  if (Info.PointerKind == SerializedPointerKind::OpacityMicromaps) {
    uint64_t Next = 0;
    for (uint32_t G = 0; G < H->GeometryCount; ++G)
      if (uint64_t Address = readOmmArrayAddress(Src, *H, G))
        Pointers[Next++] = Address;
  } else {
    for (uint64_t I = 0; I < Info.PointerCount; ++I) {
      InstanceRecord R;
      if (!blob::readAt(Src, H->RecordsOffset + I * InstanceRecordSize, R))
        return blobError("truncated instance records");
      Pointers[R.InstanceIndex] = R.BlasAddress;
    }
  }
  std::memmove(Payload.data(), Src.data(), H->UsedSize);
  return Error::success();
}

Expected<uint64_t>
feme::raytracing::deserializeBlob(ArrayRef<uint8_t> Payload,
                                  ArrayRef<uint64_t> Pointers,
                                  MutableArrayRef<uint8_t> Dest) {
  if (isOmmArrayBlob(Payload)) {
    if (!Pointers.empty())
      return createStringError(inconvertibleErrorCode(),
                               "an opacity micromap array has no pointers");
    return cloneBlob(Payload, Dest);
  }
  Expected<BlobHeader> H = validateBlob(Payload, ValidationLevel::Full);
  if (!H)
    return H.takeError();
  SerializationInfo Info = getPointerInfo(Payload, *H);
  if (Pointers.size() != Info.PointerCount)
    return createStringError(inconvertibleErrorCode(),
                             "expected " + Twine(Info.PointerCount) +
                                 " serialized pointers, got " +
                                 Twine(Pointers.size()));
  if (Dest.size() < H->UsedSize)
    return createStringError(inconvertibleErrorCode(),
                             "deserialization destination too small");
  // Read what gets patched from the validated payload before writing Dest,
  // which the application may have aliased with the payload.
  if (Info.PointerKind == SerializedPointerKind::OpacityMicromaps) {
    std::vector<uint32_t> Geometries;
    for (uint32_t G = 0; G < H->GeometryCount; ++G)
      if (readOmmArrayAddress(Payload, *H, G))
        Geometries.push_back(G);
    std::memmove(Dest.data(), Payload.data(), H->UsedSize);
    for (auto [I, G] : enumerate(Geometries))
      blob::writeAt(Dest, H->OmmOffset + G * sizeof(uint64_t), Pointers[I]);
    return H->UsedSize;
  }
  uint64_t PointerCount = Info.PointerCount;
  std::vector<InstanceRecord> Records(PointerCount);
  for (uint64_t I = 0; I < PointerCount; ++I)
    if (!blob::readAt(Payload, H->RecordsOffset + I * InstanceRecordSize,
                      Records[I]))
      return blobError("truncated instance records");
  std::memmove(Dest.data(), Payload.data(), H->UsedSize);
  for (uint64_t I = 0; I < PointerCount; ++I) {
    Records[I].BlasAddress = Pointers[Records[I].InstanceIndex];
    blob::writeAt(Dest, H->RecordsOffset + I * InstanceRecordSize, Records[I]);
  }
  return H->UsedSize;
}
