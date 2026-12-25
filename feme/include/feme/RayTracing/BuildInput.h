//===- BuildInput.h - API-neutral acceleration structure inputs -*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Build input descriptions covering D3D12_BUILD_RAYTRACING_ACCELERATION_
// STRUCTURE_INPUTS and VkAccelerationStructureBuildGeometryInfoKHR plus
// VkAccelerationStructureBuildRangeInfoKHR. Frontends resolve API addresses
// (including Vulkan primitiveOffset/firstVertex/transformOffset) into host
// byte spans; every read from a span is bounds checked, and a primitive
// whose vertices, indices or AABB fall outside its span is treated as
// inactive rather than read out of range.
//
// Inactive primitives follow both specifications: a triangle is inactive
// when the X component of any of its vertices is NaN (only float vertex
// formats can encode NaN), an AABB when its minimum X is NaN, an instance
// when its BLAS address is 0. The engine also treats a NaN Y/Z component,
// which both APIs leave undefined, as inactive.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_RAYTRACING_BUILDINPUT_H
#define FEME_RAYTRACING_BUILDINPUT_H

#include "feme/RayTracing/AccelerationStructure.h"

#include "llvm/ADT/ArrayRef.h"

#include <array>
#include <cstdint>

namespace feme::raytracing {

/// Every vertex format either API accepts for acceleration structure
/// builds: the D3D12 tier 1.1 list, which is a superset of the Vulkan
/// required list (VK_FORMAT_FEATURE_ACCELERATION_STRUCTURE_VERTEX_BUFFER).
enum class VertexFormat : uint32_t {
  R32G32Float,
  R32G32B32Float,
  R16G16Float,
  R16G16B16A16Float,
  R16G16SNorm,
  R16G16B16A16SNorm,
  R16G16B16A16UNorm,
  R16G16UNorm,
  R10G10B10A2UNorm,
  R8G8B8A8UNorm,
  R8G8UNorm,
  R8G8B8A8SNorm,
  R8G8SNorm,
};
constexpr unsigned VertexFormatCount = 13;

/// Bytes one vertex of \p Format occupies.
unsigned getVertexFormatSize(VertexFormat Format);
/// Bytes of a vertex of \p Format that hold its position: the fourth
/// component of a byte-aligned four-component format is never read, so a
/// tightly packed XYZ vertex buffer may omit it.
unsigned getVertexPositionSize(VertexFormat Format);
/// Decodes one vertex; two-component formats produce Z = 0 and the fourth
/// component of four-component formats is ignored. \p Bytes must hold
/// getVertexPositionSize(Format) bytes.
std::array<float, 3> decodeVertex(VertexFormat Format, const uint8_t *Bytes);

enum class IndexFormat : uint32_t { None, UInt16, UInt32 };

enum class GeometryType : uint32_t { Triangles = 0, AABBs = 1 };

struct TriangleGeometryDesc {
  /// Vertex bytes starting at the first addressable vertex.
  llvm::ArrayRef<uint8_t> VertexData;
  uint64_t VertexStride = 0;
  /// Number of addressable vertices (D3D VertexCount, Vulkan maxVertex+1).
  uint32_t VertexCount = 0;
  VertexFormat Format = VertexFormat::R32G32B32Float;
  /// Index bytes starting at the first index; ignored for IndexFormat::None,
  /// where triangle I uses vertices 3I, 3I+1, 3I+2.
  llvm::ArrayRef<uint8_t> IndexData;
  IndexFormat Indices = IndexFormat::None;
  uint32_t TriangleCount = 0;
  /// Optional 3x4 row-major affine geometry transform.
  bool HasTransform = false;
  std::array<float, 12> Transform = {};
};

struct AABBGeometryDesc {
  /// Six floats (min xyz, max xyz) per AABB at \p Stride bytes apart.
  llvm::ArrayRef<uint8_t> Data;
  uint64_t Stride = 24;
  uint32_t Count = 0;
};

enum class OmmIndexFormat : uint32_t { None, UInt8, UInt16, UInt32 };

/// Opacity micromap linkage of a triangle geometry
/// (D3D12_RAYTRACING_GEOMETRY_OMM_LINKAGE_DESC,
/// VkAccelerationStructureTrianglesOpacityMicromapEXT).
///
/// Triangle P's OMM index is P + BaseLocation without an index buffer.
/// With one, the stored value is read at P * Stride; a value whose
/// sign-extension is a special index (-1..-4) selects that uniform state
/// (so 0xFC..0xFF of a UInt8 and 0xFFFC..0xFFFF of a UInt16 buffer are
/// special), any other value V selects entry V + BaseLocation (mod 2^32).
/// A triangle whose index cannot be read is inactive.
struct OmmLinkageDesc {
  bool Enabled = false;
  /// The OMM array's API address; 0 when only special indices are used.
  uint64_t ArrayAddress = 0;
  /// Index bytes starting at the first triangle's index.
  llvm::ArrayRef<uint8_t> IndexData;
  /// Bytes between indices; 0 means tightly packed.
  uint64_t IndexStride = 0;
  OmmIndexFormat IndexFormat = OmmIndexFormat::None;
  uint32_t BaseLocation = 0;
};

struct GeometryDesc {
  GeometryType Type = GeometryType::Triangles;
  /// GeometryFlags.
  uint32_t Flags = 0;
  TriangleGeometryDesc Triangles;
  AABBGeometryDesc AABBs;
  /// Triangles only.
  OmmLinkageDesc Omm;

  uint32_t getPrimitiveCount() const {
    return Type == GeometryType::Triangles ? Triangles.TriangleCount
                                           : AABBs.Count;
  }
};

enum class InstanceLayout : uint32_t {
  /// Data holds Count 64-byte instance descriptors back to back.
  Array,
  /// Data holds Count little-endian uint64 API addresses of 64-byte
  /// instance descriptors, read through AddressResolver::readMemory (D3D
  /// ARRAY_OF_POINTERS, Vulkan arrayOfPointers).
  ArrayOfPointers,
};

struct InstancesDesc {
  llvm::ArrayRef<uint8_t> Data;
  InstanceLayout Layout = InstanceLayout::Array;
  uint32_t Count = 0;
};

/// The 64-byte D3D12_RAYTRACING_INSTANCE_DESC /
/// VkAccelerationStructureInstanceKHR layout.
struct InstanceDesc {
  float Transform[12];
  uint32_t InstanceIdAndMask;
  uint32_t SbtOffsetAndFlags;
  uint64_t AccelerationStructure;

  uint32_t getInstanceId() const { return InstanceIdAndMask & 0xFFFFFF; }
  uint32_t getMask() const { return InstanceIdAndMask >> 24; }
  uint32_t getSbtOffset() const { return SbtOffsetAndFlags & 0xFFFFFF; }
  uint32_t getFlags() const { return SbtOffsetAndFlags >> 24; }
};
static_assert(sizeof(InstanceDesc) == InstanceDescSize, "instance layout");

/// Packs an instance descriptor the way both APIs lay it out.
InstanceDesc makeInstanceDesc(const std::array<float, 12> &Transform,
                              uint32_t InstanceId, uint32_t Mask,
                              uint32_t SbtOffset, uint32_t Flags,
                              uint64_t Blas);

struct BuildInputs {
  StructureKind Kind = StructureKind::BottomLevel;
  /// BuildFlags.
  uint32_t Flags = 0;
  /// Bottom level only; every geometry must have the same GeometryType.
  llvm::ArrayRef<GeometryDesc> Geometries;
  /// Top level only.
  InstancesDesc Instances;
};

/// Checks the input shape: kind/type consistency, known flags and enum
/// values and counts against the Max* limits. Data spans are not checked
/// here (prebuild queries have none); out-of-span reads during a build make
/// the affected primitive inactive instead.
llvm::Error validateBuildInputs(const BuildInputs &Inputs);

} // namespace feme::raytracing

#endif // FEME_RAYTRACING_BUILDINPUT_H
