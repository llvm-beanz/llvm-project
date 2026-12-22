//===- OpacityMicromap.h - Opacity micromap arrays --------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Opacity micromap (OMM) arrays: DXR 1.2 D3D12_RAYTRACING_ACCELERATION_
// STRUCTURE_TYPE_OPACITY_MICROMAP_ARRAY (and the data model of
// VK_EXT_opacity_micromap). See "Opacity micromaps" in
// feme/docs/FeMeGraphicsDesign.md.
//
// OMM array blob (version 1). Like the acceleration structure blob it lives
// in API memory, is position independent, little-endian and read only
// through bounds-checked copies:
//
//   [OmmArrayHeader  64 bytes, offset 0]
//   [OmmDescRecord * OmmCount          ] at DescsOffset (= 64)
//   [packed OMM bit data, DataSize     ] at DataOffset
//
// OmmArrayHeader: Magic 'FMOM', Version, OmmCount, UsedSize (DataOffset +
// DataSize: the compacted, clone and current size), DescsOffset,
// DataOffset, DataSize, zeroed reserved words and HeaderCheck (FNV-1a over
// the other header bytes).
//
// OmmDescRecord (8 bytes): uint32 ByteOffset (from DataOffset), uint16
// SubdivisionLevel, uint16 Format (1 = OC1 2-state, 2 = OC1 4-state). A
// build stores Format 0 for an input descriptor that is unreadable, has an
// unknown format or level, whose input bits fall outside the input buffer,
// or that does not fit the histogram's size; such an entry (and any index
// past OmmCount) behaves as if the triangle had no OMM, so it keeps its
// geometry opacity. This is a FeMe choice: the API leaves those inputs
// undefined.
//
// Micro-triangle I of an OMM with format F occupies bits [I * F, I * F + F)
// of its data, least significant bit first; micro-triangles follow the
// "bird curve" space-filling order over the uniformly subdivided
// barycentric domain.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_RAYTRACING_OPACITYMICROMAP_H
#define FEME_RAYTRACING_OPACITYMICROMAP_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/Support/Error.h"

#include <cstdint>
#include <optional>

namespace feme::raytracing {

constexpr uint32_t OmmArrayMagic = 0x4D4F4D46; // "FMOM"
constexpr uint32_t OmmArrayVersion = 1;
constexpr uint64_t OmmArrayHeaderSize = 64;
constexpr uint64_t OmmDescRecordSize = 8;
/// D3D12_RAYTRACING_OPACITY_MICROMAP_OC1_MAX_SUBDIVISION_LEVEL.
constexpr uint32_t MaxOmmSubdivisionLevel = 12;
/// Entries one array may hold.
constexpr uint32_t MaxOmmCount = (1u << 29) - 1;

/// D3D12_RAYTRACING_OPACITY_MICROMAP_FORMAT / VkOpacityMicromapFormatEXT.
enum class OmmFormat : uint32_t {
  Invalid = 0,
  OC1TwoState = 1,
  OC1FourState = 2
};

/// D3D12_RAYTRACING_OPACITY_MICROMAP_STATE / VkOpacityMicromapSpecialIndexEXT
/// complement.
enum OmmState : uint32_t {
  OmmTransparent = 0,
  OmmOpaque = 1,
  OmmUnknownTransparent = 2,
  OmmUnknownOpaque = 3,
};

/// D3D12_RAYTRACING_OPACITY_MICROMAP_SPECIAL_INDEX: a per-triangle OMM index
/// of ~State selects a uniform state without an array entry.
constexpr int32_t OmmSpecialFullyTransparent = -1;
constexpr int32_t OmmSpecialFullyOpaque = -2;
constexpr int32_t OmmSpecialFullyUnknownTransparent = -3;
constexpr int32_t OmmSpecialFullyUnknownOpaque = -4;

struct OmmArrayHeader {
  uint32_t Magic;
  uint32_t Version;
  uint32_t OmmCount;
  uint32_t Reserved0;
  uint64_t UsedSize;
  uint64_t DescsOffset;
  uint64_t DataOffset;
  uint64_t DataSize;
  uint32_t Reserved[3];
  uint32_t HeaderCheck;
};
static_assert(sizeof(OmmArrayHeader) == OmmArrayHeaderSize, "OMM header");

struct OmmDescRecord {
  uint32_t ByteOffset;
  uint16_t SubdivisionLevel;
  uint16_t Format;
};
static_assert(sizeof(OmmDescRecord) == OmmDescRecordSize, "OMM desc");

/// D3D12_RAYTRACING_OPACITY_MICROMAP_HISTOGRAM_ENTRY.
struct OmmHistogramEntry {
  uint32_t Count = 0;
  uint32_t SubdivisionLevel = 0;
  uint32_t Format = 0;
};

/// D3D12_RAYTRACING_OPACITY_MICROMAP_ARRAY_DESC with resolved spans.
struct OmmArrayInputs {
  llvm::ArrayRef<OmmHistogramEntry> Histogram;
  /// The raw OMM bits (InputBuffer to the end of its buffer).
  llvm::ArrayRef<uint8_t> InputData;
  /// D3D12_RAYTRACING_OPACITY_MICROMAP_DESC entries (uint32 ByteOffset,
  /// uint16 SubdivisionLevel, uint16 Format) at DescStride bytes apart.
  llvm::ArrayRef<uint8_t> Descs;
  uint64_t DescStride = OmmDescRecordSize;
};

/// Bytes one OMM of \p Level and \p Format occupies: ceil(4^Level * F / 8).
/// \p Level and \p Format must be valid.
uint64_t getOmmDataSize(uint32_t Level, OmmFormat Format);

/// Checks the histogram (levels, formats, total count).
llvm::Error validateOmmArrayInputs(const OmmArrayInputs &Inputs);
/// The number of OMMs the histogram declares.
llvm::Expected<uint32_t> getOmmCount(const OmmArrayInputs &Inputs);
/// The bound every build of \p Inputs fits in (the D3D
/// ResultDataMaxSizeInBytes); OMM array builds need no scratch.
llvm::Expected<uint64_t> getOmmArrayPrebuildSize(const OmmArrayInputs &Inputs);
/// Builds the array into \p Dest; returns the used size.
llvm::Expected<uint64_t> buildOmmArray(const OmmArrayInputs &Inputs,
                                       llvm::MutableArrayRef<uint8_t> Dest);

/// Whether \p Bytes starts with the OMM array magic (it may still be
/// invalid).
bool isOmmArrayBlob(llvm::ArrayRef<uint8_t> Bytes);
/// Validates the header (Full: also every descriptor's range) and returns
/// a copy of it.
llvm::Expected<OmmArrayHeader> validateOmmArray(llvm::ArrayRef<uint8_t> Blob,
                                                bool Full);
uint32_t computeOmmHeaderCheck(const OmmArrayHeader &Header);

/// The micro-triangle index along the bird curve of the point with
/// barycentric weights \p U (vertex 1) and \p V (vertex 2) in an OMM of
/// subdivision \p Level (at most MaxOmmSubdivisionLevel).
uint32_t getMicroTriangleIndex(float U, float V, uint32_t Level);

/// The OMM state at barycentrics (U, V) of entry \p Index in a
/// header-validated array, or std::nullopt when the entry is absent or
/// invalid (the triangle then keeps its geometry opacity).
std::optional<uint32_t> lookupOmmState(llvm::ArrayRef<uint8_t> Blob,
                                       const OmmArrayHeader &Header,
                                       uint32_t Index, float U, float V);

} // namespace feme::raytracing

#endif // FEME_RAYTRACING_OPACITYMICROMAP_H
