//===- AccelerationStructure.h - Canonical acceleration structure -*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The canonical, API-neutral acceleration structure (AS) blob shared by the
// Vulkan ICD (VK_KHR_acceleration_structure) and the Direct3D 12 UMD (DXR).
// See "Acceleration structures and ray execution" in
// feme/docs/FeMeGraphicsDesign.md.
//
// Blob format (version 2). The blob lives in API memory (a D3D AS buffer
// range or a Vulkan AS backing buffer range) and is therefore untrusted: it
// is self-contained and position independent (every reference is an index
// or a byte offset from the blob start), all integers and floats are
// little-endian, and every read goes through memcpy plus a bounds check, so
// alignment is never required and a corrupted blob can only produce wrong
// (never unsafe or non-terminating) results.
//
//   [BlobHeader          128 bytes, offset 0]
//   [GeometryRecord  * GeometryCount        ] at GeometriesOffset (BLAS only)
//   [NodeRecord      * NodeCount            ] at NodesOffset
//   [PrimitiveRecord * RecordCount          ] at RecordsOffset (BLAS), or
//   [InstanceRecord  * RecordCount          ] at RecordsOffset (TLAS)
//
// BlobHeader: Magic 'FMAS', Version, Kind (bottom/top level), PrimType
// (triangles/AABBs/instances), Flags (the build flags: allow-update,
// allow-compaction, allow-data-access, ...), MaxDepth (deepest leaf),
// UsedSize (bytes actually written: the compacted, clone and "current size"
// size), section offsets and counts, PrimitiveCount (input primitives or
// instances, including inactive ones), root bounds, zeroed reserved words
// and HeaderCheck, an FNV-1a hash over every other header byte. A blob
// whose header check fails is rejected.
//
// NodeRecord (32 bytes): float Min[3], Max[3]; uint32 ChildOrFirst,
// PrimitiveCount. PrimitiveCount == 0 marks an interior node whose two
// children are nodes ChildOrFirst and ChildOrFirst + 1 (strictly greater
// than the parent's index, so traversal always terminates); otherwise the
// node is a leaf over records [ChildOrFirst, ChildOrFirst + PrimitiveCount).
// Node 0 is the root; NodeCount == 0 is an empty structure.
//
// PrimitiveRecord (48 bytes): float Data[9]; uint32 GeometryIndex,
// PrimitiveIndex, Flags. Triangles store their three vertices after the
// optional geometry transform, as float32, in application order -- exactly
// the object-space positions VK_KHR_ray_tracing_position_fetch returns
// ("transformed by the geometry transform"); AABBs store Min[3], Max[3].
// Flags carries the geometry flags (OPAQUE, NO_DUPLICATE_ANYHIT) and
// RecordInactive for a primitive that became inactive during an update.
// Primitives inactive at build time are not stored at all.
//
// InstanceRecord (160 bytes): float ObjectToWorld[12], WorldToObject[12]
// (3x4 row-major), uint32 InstanceIdAndMask (custom index in bits 0-23,
// mask in 24-31), uint32 SbtOffsetAndFlags (SBT record offset/contribution
// in bits 0-23, instance flags in 24-31), uint64 BlasAddress (the API
// address of the referenced BLAS, 0 = inactive), uint32 InstanceIndex (the
// position in the build input array), uint32 Flags (RecordInactive,
// InstanceSingular), float WorldMin[3], WorldMax[3], zeroed padding. Every
// input instance is stored (inactive ones are never hit), so updates may
// change any instance field.
//
// GeometryRecord (16 bytes): uint32 Flags, PrimitiveCount, Type, OmmFlags
// (GeometryHasOmm for a triangle geometry with opacity micromap linkage),
// kept so updates can check that the input topology matches the source.
//
// Version 2 adds an optional opacity micromap (OMM) section to triangle
// BLASes, at OmmOffset (0 = none; header Reserved words in version 1)
// after the records:
//
//   [uint64 OMM array address * GeometryCount] (0 unless GeometryHasOmm)
//   [uint32 OMM index * RecordCount          ] 16-byte aligned
//
// Entry R of the index table is record R's OMM index: an entry of its
// geometry's OMM array (BaseLocation already added) or a negative special
// index (see OpacityMicromap.h). Version 1 blobs remain valid.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_RAYTRACING_ACCELERATIONSTRUCTURE_H
#define FEME_RAYTRACING_ACCELERATIONSTRUCTURE_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/Support/Error.h"

#include <cstdint>

namespace feme::raytracing {

constexpr uint32_t BlobMagic = 0x53414D46; // "FMAS"
constexpr uint32_t BlobVersion = 2;
/// The oldest version validation accepts.
constexpr uint32_t BlobMinVersion = 1;
constexpr uint64_t BlobHeaderSize = 128;
constexpr uint64_t NodeRecordSize = 32;
constexpr uint64_t PrimitiveRecordSize = 48;
constexpr uint64_t InstanceRecordSize = 160;
constexpr uint64_t GeometryRecordSize = 16;
/// The size of one API instance descriptor: D3D12_RAYTRACING_INSTANCE_DESC
/// and VkAccelerationStructureInstanceKHR share this layout.
constexpr uint64_t InstanceDescSize = 64;

/// Limits every build input is checked against. They meet the Vulkan
/// minimums for maxGeometryCount, maxInstanceCount and maxPrimitiveCount.
constexpr uint32_t MaxGeometryCount = (1u << 24) - 1;
constexpr uint32_t MaxInstanceCount = (1u << 24) - 1;
constexpr uint32_t MaxPrimitiveCount = (1u << 29) - 1;
/// The deepest leaf the builder emits and validation accepts (root = 0).
constexpr uint32_t MaxTreeDepth = 64;

enum class StructureKind : uint32_t { BottomLevel = 1, TopLevel = 2 };

enum class PrimitiveType : uint32_t { Triangles = 0, AABBs = 1, Instances = 2 };

/// Build flags. The low five bits share their values with both
/// D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS and
/// VkBuildAccelerationStructureFlagBitsKHR.
enum BuildFlags : uint32_t {
  BuildAllowUpdate = 0x1,
  BuildAllowCompaction = 0x2,
  BuildPreferFastTrace = 0x4,
  BuildPreferFastBuild = 0x8,
  BuildMinimizeMemory = 0x10,
  /// VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_DATA_ACCESS_BIT_KHR (position
  /// fetch). Recorded only: triangle positions are always retained.
  BuildAllowDataAccess = 0x20,
  /// D3D12 ALLOW_OMM_LINKAGE_UPDATE / Vulkan
  /// ALLOW_OPACITY_MICROMAP_DATA_UPDATE_BIT_EXT. Recorded only: updates
  /// always recompute the OMM linkage.
  BuildAllowOmmLinkageUpdate = 0x40,
  /// D3D12 ALLOW_DISABLE_OMMS / Vulkan
  /// ALLOW_DISABLE_OPACITY_MICROMAPS_BIT_EXT. Recorded only: the instance
  /// DISABLE_OMMS flag is always honored.
  BuildAllowDisableOmms = 0x80,
  BuildKnownFlags = 0xFF,
};

/// Geometry flags, matching D3D12_RAYTRACING_GEOMETRY_FLAGS and
/// VkGeometryFlagBitsKHR.
enum GeometryFlags : uint32_t {
  GeometryOpaque = 0x1,
  GeometryNoDuplicateAnyHit = 0x2,
  GeometryKnownFlags = 0x3,
};

/// Instance flags, matching D3D12_RAYTRACING_INSTANCE_FLAGS and
/// VkGeometryInstanceFlagBitsKHR (TRIANGLE_FRONT_COUNTERCLOCKWISE is
/// Vulkan's TRIANGLE_FLIP_FACING).
enum InstanceFlags : uint32_t {
  InstanceTriangleCullDisable = 0x1,
  InstanceTriangleFrontCounterClockwise = 0x2,
  InstanceForceOpaque = 0x4,
  InstanceForceNonOpaque = 0x8,
  /// D3D12 FORCE_OMM_2_STATE / Vulkan FORCE_OPACITY_MICROMAP_2_STATE_EXT.
  InstanceForceOmm2State = 0x10,
  /// D3D12 DISABLE_OMMS / Vulkan DISABLE_OPACITY_MICROMAPS_EXT.
  InstanceDisableOmms = 0x20,
};

/// GeometryRecord::OmmFlags bits.
enum GeometryOmmFlags : uint32_t {
  GeometryHasOmm = 0x1,
};

/// Bits of PrimitiveRecord::Flags / InstanceRecord::Flags beyond the
/// geometry flags.
enum RecordFlags : uint32_t {
  RecordInactive = 0x100,
  /// The instance transform is not invertible; the instance is never hit.
  InstanceSingular = 0x200,
  RecordKnownFlags = GeometryKnownFlags | RecordInactive | InstanceSingular,
};

struct BlobHeader {
  uint32_t Magic;
  uint32_t Version;
  uint32_t Kind;
  uint32_t PrimType;
  uint32_t Flags;
  uint32_t MaxDepth;
  uint64_t UsedSize;
  uint64_t GeometriesOffset;
  uint64_t NodesOffset;
  uint64_t RecordsOffset;
  uint32_t GeometryCount;
  uint32_t NodeCount;
  uint32_t RecordCount;
  uint32_t PrimitiveCount;
  float RootMin[3];
  float RootMax[3];
  /// The OMM section (version 2, triangle BLAS only), or 0.
  uint64_t OmmOffset;
  uint32_t Reserved[5];
  uint32_t HeaderCheck;
};
static_assert(sizeof(BlobHeader) == BlobHeaderSize, "header layout");

struct NodeRecord {
  float Min[3];
  float Max[3];
  uint32_t ChildOrFirst;
  uint32_t PrimitiveCount;
};
static_assert(sizeof(NodeRecord) == NodeRecordSize, "node layout");

struct PrimitiveRecord {
  float Data[9];
  uint32_t GeometryIndex;
  uint32_t PrimitiveIndex;
  uint32_t Flags;
};
static_assert(sizeof(PrimitiveRecord) == PrimitiveRecordSize, "prim layout");

struct InstanceRecord {
  float ObjectToWorld[12];
  float WorldToObject[12];
  uint32_t InstanceIdAndMask;
  uint32_t SbtOffsetAndFlags;
  uint64_t BlasAddress;
  uint32_t InstanceIndex;
  uint32_t Flags;
  float WorldMin[3];
  float WorldMax[3];
  uint32_t Padding[4];
};
static_assert(sizeof(InstanceRecord) == InstanceRecordSize, "inst layout");

struct GeometryRecord {
  uint32_t Flags;
  uint32_t PrimitiveCount;
  uint32_t Type;
  uint32_t OmmFlags;
};
static_assert(sizeof(GeometryRecord) == GeometryRecordSize, "geom layout");

/// Frontend-supplied view of API memory.
class AddressResolver {
public:
  virtual ~AddressResolver();
  /// Returns the bytes of the acceleration structure at API address
  /// \p Address (from the address to the end of its AS range), or an empty
  /// span when the address names no acceleration structure. The engine
  /// validates the returned bytes before use.
  virtual llvm::ArrayRef<uint8_t>
  resolveAccelerationStructure(uint64_t Address) const = 0;
  /// Copies Out.size() bytes of API memory at \p Address into \p Out; used
  /// for array-of-pointers instance inputs. Returns false when the range is
  /// not readable.
  virtual bool readMemory(uint64_t Address,
                          llvm::MutableArrayRef<uint8_t> Out) const;
};

enum class ValidationLevel {
  /// O(1): header fields, sizes and section placement. Used on every
  /// traversal entry; per-access bounds checks cover the rest.
  Header,
  /// O(n): additionally every node, leaf range and record (tree shape,
  /// depth, coverage). Used for update sources, copies and deserialization.
  Full,
};

/// Validates \p Blob and returns a copy of its header.
llvm::Expected<BlobHeader> validateBlob(llvm::ArrayRef<uint8_t> Blob,
                                        ValidationLevel Level);

/// Computes the BlobHeader::HeaderCheck value over the other header bytes.
uint32_t computeHeaderCheck(const BlobHeader &Header);

/// The bytes a valid blob occupies: the compacted size, the copy size, and
/// the D3D CURRENT_SIZE / Vulkan ACCELERATION_STRUCTURE_SIZE query value.
llvm::Expected<uint64_t> getUsedSize(llvm::ArrayRef<uint8_t> Blob);

/// Copies \p Src into \p Dest (clone copy). Returns the bytes written.
llvm::Expected<uint64_t> cloneBlob(llvm::ArrayRef<uint8_t> Src,
                                   llvm::MutableArrayRef<uint8_t> Dest);

/// Compaction. Blobs are always packed, so the compacted size is the used
/// size and compaction is a checked copy of the used bytes.
llvm::Expected<uint64_t> getCompactedSize(llvm::ArrayRef<uint8_t> Src);
llvm::Expected<uint64_t> compactBlob(llvm::ArrayRef<uint8_t> Src,
                                     llvm::MutableArrayRef<uint8_t> Dest);

/// The offset of the OMM index table of a BLAS with OmmOffset != 0.
uint64_t getOmmIndicesOffset(const BlobHeader &Header);

/// What a serialized form's pointers are.
enum class SerializedPointerKind : uint32_t {
  None,
  /// TLAS: pointer I is the BLAS address of the instance at input index I.
  BottomLevel,
  /// BLAS with OMMs: the non-zero OMM array addresses of its geometries in
  /// geometry order (the D3D HEADER1 OPACITY_MICROMAPS block).
  OpacityMicromaps,
};

/// Serialization. The frontend writes its own API header (D3D driver
/// matching identifier and sizes, or Vulkan driver/compatibility UUIDs and
/// sizes), followed by the pointer table (D3D bottom-level pointers or OMM
/// array block, Vulkan instance handles) and then the payload.
///
/// getUsedSize, cloneBlob, compaction and serialization also accept an
/// opacity micromap array blob (OpacityMicromap.h), which has no pointers.
struct SerializationInfo {
  uint64_t PayloadSize;
  uint64_t DeserializedSize;
  uint64_t PointerCount;
  SerializedPointerKind PointerKind = SerializedPointerKind::None;
};
llvm::Expected<SerializationInfo>
getSerializationInfo(llvm::ArrayRef<uint8_t> Src);
llvm::Error serializeBlob(llvm::ArrayRef<uint8_t> Src,
                          llvm::MutableArrayRef<uint64_t> Pointers,
                          llvm::MutableArrayRef<uint8_t> Payload);
/// Validates \p Payload fully, copies it into \p Dest and rewrites every
/// instance's BLAS address from the (possibly application-patched) pointer
/// table. Returns the bytes written.
llvm::Expected<uint64_t> deserializeBlob(llvm::ArrayRef<uint8_t> Payload,
                                         llvm::ArrayRef<uint64_t> Pointers,
                                         llvm::MutableArrayRef<uint8_t> Dest);

/// Number of bottom-level pointers / instance handles a serialized form
/// carries (Vulkan's SERIALIZATION_BOTTOM_LEVEL_POINTERS query); 0 for a
/// BLAS or an OMM array.
llvm::Expected<uint64_t>
getBottomLevelPointerCount(llvm::ArrayRef<uint8_t> Src);

} // namespace feme::raytracing

#endif // FEME_RAYTRACING_ACCELERATIONSTRUCTURE_H
