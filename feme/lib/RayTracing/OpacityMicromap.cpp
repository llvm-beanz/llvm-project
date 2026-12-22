//===- OpacityMicromap.cpp - Opacity micromap arrays ---------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/RayTracing/OpacityMicromap.h"
#include "BlobAccess.h"

#include "llvm/Support/CheckedArithmetic.h"

#include <algorithm>
#include <cmath>
#include <cstring>

using namespace llvm;
using namespace feme::raytracing;
using namespace feme::raytracing::blob;

namespace {

Error ommError(const Twine &Message) {
  return createStringError(inconvertibleErrorCode(),
                           "opacity micromap array: " + Message);
}

bool isValidFormat(uint32_t Format) {
  return Format == uint32_t(OmmFormat::OC1TwoState) ||
         Format == uint32_t(OmmFormat::OC1FourState);
}

/// Spreads the low 16 bits of \p X to the even bit positions.
uint32_t spreadBits(uint32_t X) {
  X &= 0xFFFF;
  X = (X | (X << 8)) & 0x00FF00FF;
  X = (X | (X << 4)) & 0x0F0F0F0F;
  X = (X | (X << 2)) & 0x33333333;
  X = (X | (X << 1)) & 0x55555555;
  return X;
}

/// Reads input descriptor \p Index; returns a Format 0 record when it is
/// unreadable or malformed.
OmmDescRecord readInputDesc(const OmmArrayInputs &Inputs, uint32_t Index) {
  OmmDescRecord D = {};
  std::optional<uint64_t> Offset =
      checkedMulUnsigned(uint64_t(Index), Inputs.DescStride);
  if (!Offset || !readAt(Inputs.Descs, *Offset, D) ||
      !isValidFormat(D.Format) || D.SubdivisionLevel > MaxOmmSubdivisionLevel)
    return {};
  return D;
}

} // namespace

uint64_t feme::raytracing::getOmmDataSize(uint32_t Level, OmmFormat Format) {
  uint64_t Bits = (uint64_t(1) << (2 * Level)) * uint64_t(Format);
  return (Bits + 7) / 8;
}

Error feme::raytracing::validateOmmArrayInputs(const OmmArrayInputs &Inputs) {
  uint64_t Total = 0;
  for (const OmmHistogramEntry &E : Inputs.Histogram) {
    if (!isValidFormat(E.Format))
      return ommError("unknown format " + Twine(E.Format));
    if (E.SubdivisionLevel > MaxOmmSubdivisionLevel)
      return ommError("subdivision level " + Twine(E.SubdivisionLevel) +
                      " exceeds " + Twine(MaxOmmSubdivisionLevel));
    Total += E.Count;
    if (Total > MaxOmmCount)
      return ommError("more than " + Twine(MaxOmmCount) + " entries");
  }
  if (Total != 0 && Inputs.DescStride < OmmDescRecordSize)
    return ommError("descriptor stride " + Twine(Inputs.DescStride) +
                    " below " + Twine(OmmDescRecordSize));
  return Error::success();
}

Expected<uint32_t> feme::raytracing::getOmmCount(const OmmArrayInputs &Inputs) {
  if (Error E = validateOmmArrayInputs(Inputs))
    return std::move(E);
  uint64_t Total = 0;
  for (const OmmHistogramEntry &E : Inputs.Histogram)
    Total += E.Count;
  return uint32_t(Total);
}

static Expected<uint64_t> getDataBudget(const OmmArrayInputs &Inputs) {
  if (Error E = validateOmmArrayInputs(Inputs))
    return std::move(E);
  // At most 2^29 entries of at most 2^22 bytes: no overflow.
  uint64_t Budget = 0;
  for (const OmmHistogramEntry &E : Inputs.Histogram)
    Budget += uint64_t(E.Count) *
              getOmmDataSize(E.SubdivisionLevel, OmmFormat(E.Format));
  return Budget;
}

Expected<uint64_t>
feme::raytracing::getOmmArrayPrebuildSize(const OmmArrayInputs &Inputs) {
  Expected<uint64_t> Budget = getDataBudget(Inputs);
  if (!Budget)
    return Budget.takeError();
  Expected<uint32_t> Count = getOmmCount(Inputs);
  if (!Count)
    return Count.takeError();
  return OmmArrayHeaderSize + uint64_t(*Count) * OmmDescRecordSize + *Budget;
}

uint32_t feme::raytracing::computeOmmHeaderCheck(const OmmArrayHeader &Header) {
  OmmArrayHeader Copy = Header;
  Copy.HeaderCheck = 0;
  uint8_t Bytes[sizeof(OmmArrayHeader)];
  std::memcpy(Bytes, &Copy, sizeof(Copy));
  uint32_t Hash = 2166136261u;
  for (uint8_t B : Bytes) {
    Hash ^= B;
    Hash *= 16777619u;
  }
  return Hash;
}

Expected<uint64_t>
feme::raytracing::buildOmmArray(const OmmArrayInputs &Inputs,
                                MutableArrayRef<uint8_t> Dest) {
  Expected<uint64_t> Budget = getDataBudget(Inputs);
  if (!Budget)
    return Budget.takeError();
  Expected<uint32_t> Count = getOmmCount(Inputs);
  if (!Count)
    return Count.takeError();
  OmmArrayHeader H = {};
  H.Magic = OmmArrayMagic;
  H.Version = OmmArrayVersion;
  H.OmmCount = *Count;
  H.DescsOffset = OmmArrayHeaderSize;
  H.DataOffset = H.DescsOffset + uint64_t(H.OmmCount) * OmmDescRecordSize;

  // First pass: place every valid entry inside the histogram's budget.
  uint64_t DataSize = 0;
  for (uint32_t I = 0; I < H.OmmCount; ++I) {
    OmmDescRecord D = readInputDesc(Inputs, I);
    if (D.Format == 0)
      continue;
    uint64_t Size = getOmmDataSize(D.SubdivisionLevel, OmmFormat(D.Format));
    if (!inRange(Inputs.InputData.size(), D.ByteOffset, Size) ||
        Size > *Budget - DataSize)
      continue;
    DataSize += Size;
  }
  H.DataSize = DataSize;
  H.UsedSize = H.DataOffset + DataSize;
  if (Dest.size() < H.UsedSize)
    return ommError("destination holds " + Twine(Dest.size()) +
                    " bytes, the array needs " + Twine(H.UsedSize));
  H.HeaderCheck = computeOmmHeaderCheck(H);

  // Second pass: the same placement decisions, now writing. Inputs that
  // change in between (API-invalid aliasing) can only produce entries that
  // the bounds checks below turn into invalid ones.
  MutableArrayRef<uint8_t> Out = Dest.take_front(H.UsedSize);
  uint64_t Cursor = 0;
  for (uint32_t I = 0; I < H.OmmCount; ++I) {
    OmmDescRecord D = readInputDesc(Inputs, I);
    OmmDescRecord Stored = {};
    if (D.Format != 0) {
      uint64_t Size = getOmmDataSize(D.SubdivisionLevel, OmmFormat(D.Format));
      if (inRange(Inputs.InputData.size(), D.ByteOffset, Size) &&
          Size <= DataSize - Cursor) {
        std::memmove(Out.data() + H.DataOffset + Cursor,
                     Inputs.InputData.data() + D.ByteOffset, Size);
        Stored = D;
        Stored.ByteOffset = uint32_t(Cursor);
        Cursor += Size;
      }
    }
    writeAt(Out, H.DescsOffset + uint64_t(I) * OmmDescRecordSize, Stored);
  }
  if (Cursor < DataSize)
    std::memset(Out.data() + H.DataOffset + Cursor, 0, DataSize - Cursor);
  writeAt(Out, 0, H);
  return H.UsedSize;
}

bool feme::raytracing::isOmmArrayBlob(ArrayRef<uint8_t> Bytes) {
  uint32_t Magic;
  return readAt(Bytes, 0, Magic) && Magic == OmmArrayMagic;
}

Expected<OmmArrayHeader>
feme::raytracing::validateOmmArray(ArrayRef<uint8_t> Blob, bool Full) {
  OmmArrayHeader H;
  if (!readAt(Blob, 0, H))
    return ommError("truncated header");
  if (H.Magic != OmmArrayMagic)
    return ommError("bad magic");
  if (H.Version != OmmArrayVersion)
    return ommError("unsupported version " + Twine(H.Version));
  if (H.HeaderCheck != computeOmmHeaderCheck(H))
    return ommError("header check mismatch");
  if (H.Reserved0 != 0 || H.Reserved[0] != 0 || H.Reserved[1] != 0 ||
      H.Reserved[2] != 0)
    return ommError("non-zero reserved field");
  if (H.OmmCount > MaxOmmCount || H.DescsOffset != OmmArrayHeaderSize ||
      H.DataOffset !=
          H.DescsOffset + uint64_t(H.OmmCount) * OmmDescRecordSize ||
      H.DataSize > UINT32_MAX)
    return ommError("bad section layout");
  if (H.UsedSize != H.DataOffset + H.DataSize || H.UsedSize > Blob.size())
    return ommError("used size " + Twine(H.UsedSize) + " outside the " +
                    Twine(Blob.size()) + " available bytes");
  if (!Full)
    return H;
  for (uint32_t I = 0; I < H.OmmCount; ++I) {
    OmmDescRecord D;
    readAt(Blob, H.DescsOffset + uint64_t(I) * OmmDescRecordSize, D);
    if (D.Format == 0) {
      if (D.ByteOffset != 0 || D.SubdivisionLevel != 0)
        return ommError("non-zero invalid entry " + Twine(I));
      continue;
    }
    if (!isValidFormat(D.Format) || D.SubdivisionLevel > MaxOmmSubdivisionLevel)
      return ommError("bad entry " + Twine(I));
    if (!inRange(H.DataSize, D.ByteOffset,
                 getOmmDataSize(D.SubdivisionLevel, OmmFormat(D.Format))))
      return ommError("entry " + Twine(I) + " data out of range");
  }
  return H;
}

uint32_t feme::raytracing::getMicroTriangleIndex(float U, float V,
                                                 uint32_t Level) {
  Level = std::min(Level, MaxOmmSubdivisionLevel);
  // NaN clamps to 0.
  U = U > 0.0f ? std::min(U, 1.0f) : 0.0f;
  V = V > 0.0f ? std::min(V, 1.0f) : 0.0f;
  const uint32_t N = 1u << Level;
  const uint32_t Mask = N - 1;
  // Quantize to the grid of N x N rhombi; the fractional parts decide
  // between the "down" triangle (sum < 1) and the "up" one in a rhombus.
  float SU = U * float(N), SV = V * float(N);
  uint32_t IU = uint32_t(SU), IV = uint32_t(SV);
  bool Upper = (SU - float(IU)) + (SV - float(IV)) >= 1.0f;
  IU = std::min(IU, Mask);
  IV = std::min(IV, Mask);
  uint32_t Sum = IU + IV;
  // Points past the hypotenuse (rounding) fold back onto the last row.
  if (Sum >= N)
    IU -= Sum - N + 1;
  // The third discrete coordinate, complemented; an upper triangle shares
  // its row/column with the down triangle but sits one step further in W.
  uint32_t IW = ~(IU + IV);
  if (Upper && Sum < N - 1)
    --IW;
  // Bird-curve digits from the most significant level down: B0 marks
  // levels where the U and W coordinates agree; at those levels T records
  // where U and V differ, and its prefix parity selects the orientation of
  // the remaining digits.
  uint32_t B0 = ~(IU ^ IW) & Mask;
  uint32_t T = (IU ^ IV) & B0;
  uint32_t Parity = T;
  Parity ^= Parity >> 1;
  Parity ^= Parity >> 2;
  Parity ^= Parity >> 4;
  Parity ^= Parity >> 8;
  uint32_t B1 = ((Parity ^ IU) & ~B0) | T;
  return spreadBits(B0) | (spreadBits(B1) << 1);
}

std::optional<uint32_t>
feme::raytracing::lookupOmmState(ArrayRef<uint8_t> Blob,
                                 const OmmArrayHeader &H, uint32_t Index,
                                 float U, float V) {
  if (Index >= H.OmmCount)
    return std::nullopt;
  OmmDescRecord D;
  if (!readAt(Blob, H.DescsOffset + uint64_t(Index) * OmmDescRecordSize, D) ||
      !isValidFormat(D.Format) || D.SubdivisionLevel > MaxOmmSubdivisionLevel)
    return std::nullopt;
  uint64_t Size = getOmmDataSize(D.SubdivisionLevel, OmmFormat(D.Format));
  if (!inRange(H.DataSize, D.ByteOffset, Size))
    return std::nullopt;
  uint64_t Bit =
      uint64_t(getMicroTriangleIndex(U, V, D.SubdivisionLevel)) * D.Format;
  uint8_t Byte;
  if (!readAt(Blob, H.DataOffset + D.ByteOffset + Bit / 8, Byte))
    return std::nullopt;
  return (Byte >> (Bit % 8)) & ((1u << D.Format) - 1);
}
