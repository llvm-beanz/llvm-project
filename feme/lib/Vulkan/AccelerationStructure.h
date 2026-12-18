//===- AccelerationStructure.h - VK_KHR_acceleration_structure --*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// `VkAccelerationStructureKHR` and the API half of
// VK_KHR_acceleration_structure (roadmap J4); see "Acceleration structures"
// in feme/docs/FeMeVulkanDesign.md. An acceleration structure is a window
// onto a buffer range holding a canonical FeMeRayTracing blob
// (feme/RayTracing/AccelerationStructure.h); its device address is the
// address of that range. Builds, copies and property queries translate the
// Vulkan inputs and call the shared engine. Device commands are recorded as
// one `AccelerationStructureCommand` each and executed on the queue thread;
// host commands run the same code on the calling thread, or later on a
// thread joining their `VkDeferredOperationKHR`.
//
// Invalid inputs a device command cannot reject (out-of-range addresses,
// misaligned offsets, an undersized destination, a corrupted source) never
// touch memory outside registered ranges; they leave the destination with
// a zeroed header, which every later consumer rejects. Host commands report
// the same failures as `VK_ERROR_UNKNOWN`.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_LIB_VULKAN_ACCELERATIONSTRUCTURE_H
#define FEME_LIB_VULKAN_ACCELERATIONSTRUCTURE_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/Support/Error.h"

#include <vulkan/vulkan_core.h>

#include <cstdint>

namespace feme::vulkan {

class Buffer;
class Device;

/// Required alignment of `VkAccelerationStructureCreateInfoKHR::offset`.
constexpr VkDeviceSize AccelerationStructureOffsetAlignment = 256;
/// Size of the serialized-data header: driver UUID, compatibility UUID,
/// serialized size, deserialized size and handle count.
constexpr uint64_t SerializedHeaderSize = 2 * VK_UUID_SIZE + 3 * 8;

class AccelerationStructure {
public:
  AccelerationStructure(Buffer *Buf, VkDeviceSize Offset, VkDeviceSize Size,
                        VkAccelerationStructureTypeKHR Type)
      : Buf(Buf), Offset(Offset), Size(Size), Type(Type) {}

  Buffer *buffer() const { return Buf; }
  VkDeviceSize offset() const { return Offset; }
  VkDeviceSize size() const { return Size; }
  VkAccelerationStructureTypeKHR type() const { return Type; }
  /// The device address: the host address of the backing range, or 0
  /// while the buffer is not bound yet (a structure may be created first).
  uint64_t address() const;

private:
  Buffer *Buf;
  VkDeviceSize Offset;
  VkDeviceSize Size;
  VkAccelerationStructureTypeKHR Type;
};

/// One recorded device-side acceleration-structure command (build, copy or
/// property write). Holds only snapshots of the structures' buffer ranges,
/// never `AccelerationStructure` pointers, so destroying a structure after
/// recording cannot leave a dangling reference.
class AccelerationStructureCommand {
public:
  virtual ~AccelerationStructureCommand();
  virtual llvm::Error execute(Device &Dev) const = 0;
};

/// The compatibility UUID written into serialized data and checked by
/// `vkGetDeviceAccelerationStructureCompatibilityKHR`: identifies the blob
/// format version.
void getAccelerationStructureCompatibilityUUID(uint8_t (&UUID)[VK_UUID_SIZE]);

/// True for the vertex formats the shared builder decodes; these, and only
/// these, report
/// `VK_FORMAT_FEATURE_ACCELERATION_STRUCTURE_VERTEX_BUFFER_BIT_KHR`.
bool isAccelerationStructureVertexFormat(VkFormat Format);

} // namespace feme::vulkan

#endif // FEME_LIB_VULKAN_ACCELERATIONSTRUCTURE_H
