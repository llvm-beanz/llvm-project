//===- AccelerationStructureTest.cpp - VK_KHR_acceleration_structure ------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// End-to-end tests of the acceleration-structure and deferred-host-operation
// entry points (roadmap J1(b)/J3/J4). Structures are built through the API
// (device commands via a real queue submit, host commands directly and
// deferred), then checked white-box by traversing the resulting bytes with
// the shared engine's `RayQuery` against analytically known hits.
//
//===----------------------------------------------------------------------===//

#define VK_NO_PROTOTYPES
#include "AccelerationStructure.h"
#include "Buffer.h"
#include "DeferredOperation.h"
#include "Descriptor.h"
#include "DeviceAddress.h"
#include "EntryPoints.h"
#include "Icd.h"
#include "Objects.h"
#include "ProcAddr.h"
#include "RayTracingPipeline.h"

#include "feme/RayTracing/AccelerationStructure.h"
#include "feme/RayTracing/Traversal.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"

#include "gtest/gtest.h"

#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <thread>
#include <vector>

using namespace feme::vulkan;
namespace rt = feme::raytracing;

namespace {

/// glslangValidator -V --target-env vulkan1.2 (then spirv-opt --strip-debug)
/// of: local_size_x = 4; invocation I traces a +Z ray from
/// (0.25 + I, 0.25, 0) through the TLAS at set 0 binding 0 and stores
/// vec4(committed t, custom index, primitive index, 1) to R[I] of the
/// storage buffer at binding 1 on a committed triangle hit, else vec4(-1).
const uint32_t RayQueryComputeSpirv[] = {
    0x07230203, 0x00010500, 0x0008000b, 0x00000048, 0x00000000, 0x00020011,
    0x00000001, 0x00020011, 0x00001178, 0x0006000a, 0x5f565053, 0x5f52484b,
    0x5f796172, 0x72657571, 0x00000079, 0x0006000b, 0x00000001, 0x4c534c47,
    0x6474732e, 0x3035342e, 0x00000000, 0x0003000e, 0x00000000, 0x00000001,
    0x0009000f, 0x00000005, 0x00000004, 0x6e69616d, 0x00000000, 0x0000000b,
    0x00000012, 0x00000015, 0x00000036, 0x00060010, 0x00000004, 0x00000011,
    0x00000004, 0x00000001, 0x00000001, 0x00040047, 0x0000000b, 0x0000000b,
    0x0000001b, 0x00040047, 0x00000015, 0x00000021, 0x00000000, 0x00040047,
    0x00000015, 0x00000022, 0x00000000, 0x00040047, 0x00000033, 0x00000006,
    0x00000010, 0x00030047, 0x00000034, 0x00000002, 0x00050048, 0x00000034,
    0x00000000, 0x00000023, 0x00000000, 0x00040047, 0x00000036, 0x00000021,
    0x00000001, 0x00040047, 0x00000036, 0x00000022, 0x00000000, 0x00040047,
    0x00000047, 0x0000000b, 0x00000019, 0x00020013, 0x00000002, 0x00030021,
    0x00000003, 0x00000002, 0x00040015, 0x00000006, 0x00000020, 0x00000000,
    0x00040020, 0x00000007, 0x00000007, 0x00000006, 0x00040017, 0x00000009,
    0x00000006, 0x00000003, 0x00040020, 0x0000000a, 0x00000001, 0x00000009,
    0x0004003b, 0x0000000a, 0x0000000b, 0x00000001, 0x0004002b, 0x00000006,
    0x0000000c, 0x00000000, 0x00040020, 0x0000000d, 0x00000001, 0x00000006,
    0x00021178, 0x00000010, 0x00040020, 0x00000011, 0x00000006, 0x00000010,
    0x0004003b, 0x00000011, 0x00000012, 0x00000006, 0x000214dd, 0x00000013,
    0x00040020, 0x00000014, 0x00000000, 0x00000013, 0x0004003b, 0x00000014,
    0x00000015, 0x00000000, 0x0004002b, 0x00000006, 0x00000017, 0x000000ff,
    0x00030016, 0x00000018, 0x00000020, 0x0004002b, 0x00000018, 0x00000019,
    0x3e800000, 0x0004002b, 0x00000018, 0x0000001d, 0x00000000, 0x00040017,
    0x0000001e, 0x00000018, 0x00000003, 0x0004002b, 0x00000018, 0x00000020,
    0x3f800000, 0x0006002c, 0x0000001e, 0x00000021, 0x0000001d, 0x0000001d,
    0x00000020, 0x0004002b, 0x00000018, 0x00000022, 0x42c80000, 0x00020014,
    0x00000028, 0x00030029, 0x00000028, 0x0000002a, 0x00040015, 0x0000002b,
    0x00000020, 0x00000001, 0x0004002b, 0x0000002b, 0x0000002c, 0x00000001,
    0x0004002b, 0x00000006, 0x0000002e, 0x00000001, 0x00040017, 0x00000032,
    0x00000018, 0x00000004, 0x0003001d, 0x00000033, 0x00000032, 0x0003001e,
    0x00000034, 0x00000033, 0x00040020, 0x00000035, 0x0000000c, 0x00000034,
    0x0004003b, 0x00000035, 0x00000036, 0x0000000c, 0x0004002b, 0x0000002b,
    0x00000037, 0x00000000, 0x00040020, 0x0000003f, 0x0000000c, 0x00000032,
    0x0004002b, 0x00000018, 0x00000043, 0xbf800000, 0x0007002c, 0x00000032,
    0x00000044, 0x00000043, 0x00000043, 0x00000043, 0x00000043, 0x0004002b,
    0x00000006, 0x00000046, 0x00000004, 0x0006002c, 0x00000009, 0x00000047,
    0x00000046, 0x0000002e, 0x0000002e, 0x00050036, 0x00000002, 0x00000004,
    0x00000000, 0x00000003, 0x000200f8, 0x00000005, 0x0004003b, 0x00000007,
    0x00000008, 0x00000007, 0x00050041, 0x0000000d, 0x0000000e, 0x0000000b,
    0x0000000c, 0x0004003d, 0x00000006, 0x0000000f, 0x0000000e, 0x0003003e,
    0x00000008, 0x0000000f, 0x0004003d, 0x00000013, 0x00000016, 0x00000015,
    0x0004003d, 0x00000006, 0x0000001a, 0x00000008, 0x00040070, 0x00000018,
    0x0000001b, 0x0000001a, 0x00050081, 0x00000018, 0x0000001c, 0x00000019,
    0x0000001b, 0x00060050, 0x0000001e, 0x0000001f, 0x0000001c, 0x00000019,
    0x0000001d, 0x00091179, 0x00000012, 0x00000016, 0x0000000c, 0x00000017,
    0x0000001f, 0x0000001d, 0x00000021, 0x00000022, 0x000200f9, 0x00000023,
    0x000200f8, 0x00000023, 0x000400f6, 0x00000025, 0x00000026, 0x00000000,
    0x000200f9, 0x00000027, 0x000200f8, 0x00000027, 0x0004117d, 0x00000028,
    0x00000029, 0x00000012, 0x000400fa, 0x00000029, 0x00000024, 0x00000025,
    0x000200f8, 0x00000024, 0x000200f9, 0x00000026, 0x000200f8, 0x00000026,
    0x000200f9, 0x00000023, 0x000200f8, 0x00000025, 0x0005117f, 0x00000006,
    0x0000002d, 0x00000012, 0x0000002c, 0x000500aa, 0x00000028, 0x0000002f,
    0x0000002d, 0x0000002e, 0x000300f7, 0x00000031, 0x00000000, 0x000400fa,
    0x0000002f, 0x00000030, 0x00000041, 0x000200f8, 0x00000030, 0x0004003d,
    0x00000006, 0x00000038, 0x00000008, 0x00051782, 0x00000018, 0x00000039,
    0x00000012, 0x0000002c, 0x00051783, 0x0000002b, 0x0000003a, 0x00000012,
    0x0000002c, 0x0004006f, 0x00000018, 0x0000003b, 0x0000003a, 0x00051787,
    0x0000002b, 0x0000003c, 0x00000012, 0x0000002c, 0x0004006f, 0x00000018,
    0x0000003d, 0x0000003c, 0x00070050, 0x00000032, 0x0000003e, 0x00000039,
    0x0000003b, 0x0000003d, 0x00000020, 0x00060041, 0x0000003f, 0x00000040,
    0x00000036, 0x00000037, 0x00000038, 0x0003003e, 0x00000040, 0x0000003e,
    0x000200f9, 0x00000031, 0x000200f8, 0x00000041, 0x0004003d, 0x00000006,
    0x00000042, 0x00000008, 0x00060041, 0x0000003f, 0x00000045, 0x00000036,
    0x00000037, 0x00000042, 0x0003003e, 0x00000045, 0x00000044, 0x000200f9,
    0x00000031, 0x000200f8, 0x00000031, 0x000100fd, 0x00010038,
};

#include "RayTracingTestShaders.inc"

constexpr const char *GateVariable = "FEME_VULKAN_EXPERIMENTAL_RAY_TRACING";

void setGate(bool Enabled) {
#ifdef _WIN32
  _putenv_s(GateVariable, Enabled ? "1" : "");
#else
  if (Enabled)
    setenv(GateVariable, "1", 1);
  else
    unsetenv(GateVariable);
#endif
}

/// Restores the gate to "off" whatever a test does.
struct GateGuard {
  explicit GateGuard(bool Enabled) { setGate(Enabled); }
  ~GateGuard() { setGate(false); }
};

bool hasExtension(VkPhysicalDevice Physical, llvm::StringRef Name) {
  uint32_t Count = 0;
  vkEnumerateDeviceExtensionProperties(Physical, nullptr, &Count, nullptr);
  std::vector<VkExtensionProperties> Props(Count);
  vkEnumerateDeviceExtensionProperties(Physical, nullptr, &Count, Props.data());
  for (const VkExtensionProperties &P : Props)
    if (Name == P.extensionName)
      return true;
  return false;
}

struct BufferAlloc {
  VkBuffer Buf = VK_NULL_HANDLE;
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  uint8_t *Data = nullptr;
  VkDeviceAddress Address = 0;
};

VkTransformMatrixKHR translation(float X, float Y, float Z) {
  VkTransformMatrixKHR M{};
  M.matrix[0][0] = M.matrix[1][1] = M.matrix[2][2] = 1.0f;
  M.matrix[0][3] = X;
  M.matrix[1][3] = Y;
  M.matrix[2][3] = Z;
  return M;
}

struct Hit {
  bool Found = false;
  float T = 0.0f;
  uint32_t PrimitiveIndex = 0;
  uint32_t InstanceId = 0;
  uint32_t GeometryIndex = 0;
  rt::CommittedStatus Status = rt::CommittedStatus::Nothing;
};

/// Traces a +Z ray from (X, Y, 0) through \p TopLevel. Procedural
/// candidates are committed at \p ProceduralT.
Hit traceDown(llvm::ArrayRef<uint8_t> TopLevel,
              const rt::AddressResolver *Resolver, float X, float Y,
              float ProceduralT = 4.0f) {
  rt::Ray R;
  R.Origin = {X, Y, 0.0f};
  R.Direction = {0.0f, 0.0f, 1.0f};
  R.TMin = 0.0f;
  R.TMax = 100.0f;
  rt::RayQuery Q;
  Q.initialize(TopLevel, Resolver, rt::RayFlagNone, 0xFF, R);
  while (Q.proceed()) {
    if (Q.getCandidateType() == rt::CandidateType::ProceduralPrimitive)
      Q.commitProceduralPrimitiveHit(ProceduralT);
    else
      Q.commitNonOpaqueTriangleHit();
  }
  Hit H;
  H.Status = Q.getCommittedStatus();
  H.Found = H.Status != rt::CommittedStatus::Nothing;
  if (H.Found) {
    H.T = Q.getCommitted().T;
    H.PrimitiveIndex = Q.getCommitted().PrimitiveIndex;
    H.InstanceId = Q.getCommitted().InstanceId;
    H.GeometryIndex = Q.getCommitted().GeometryIndex;
  }
  return H;
}

class AccelerationStructureTest : public ::testing::Test {
protected:
  void SetUp() override {
    setGate(true);
    VkInstanceCreateInfo InstInfo{};
    ASSERT_EQ(vkCreateInstance(&InstInfo, nullptr, &Instance), VK_SUCCESS);
    uint32_t Count = 1;
    ASSERT_EQ(vkEnumeratePhysicalDevices(Instance, &Count, &Physical),
              VK_SUCCESS);

    float Priority = 1.0f;
    VkDeviceQueueCreateInfo QueueInfo{};
    QueueInfo.queueFamilyIndex = 0;
    QueueInfo.queueCount = 1;
    QueueInfo.pQueuePriorities = &Priority;
    const char *Extensions[] = {VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME,
                                VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
                                VK_KHR_RAY_QUERY_EXTENSION_NAME,
                                VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME,
                                VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME,
                                VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME};
    VkPhysicalDeviceRayTracingMaintenance1FeaturesKHR Maintenance1{};
    Maintenance1.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_MAINTENANCE_1_FEATURES_KHR;
    Maintenance1.rayTracingMaintenance1 = VK_TRUE;
    Maintenance1.rayTracingPipelineTraceRaysIndirect2 = VK_TRUE;
    VkPhysicalDeviceRayTracingPipelineFeaturesKHR PipelineFeatures{};
    PipelineFeatures.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR;
    PipelineFeatures.pNext = &Maintenance1;
    PipelineFeatures.rayTracingPipeline = VK_TRUE;
    PipelineFeatures.rayTracingPipelineTraceRaysIndirect = VK_TRUE;
    VkPhysicalDeviceRayQueryFeaturesKHR RayQueryFeatures{};
    RayQueryFeatures.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR;
    RayQueryFeatures.pNext = &PipelineFeatures;
    RayQueryFeatures.rayQuery = VK_TRUE;
    VkPhysicalDeviceAccelerationStructureFeaturesKHR ASFeatures{};
    ASFeatures.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
    ASFeatures.pNext = &RayQueryFeatures;
    ASFeatures.accelerationStructure = VK_TRUE;
    ASFeatures.accelerationStructureHostCommands = VK_TRUE;
    ASFeatures.accelerationStructureIndirectBuild = VK_TRUE;
    VkDeviceCreateInfo DevInfo{};
    DevInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    DevInfo.pNext = &ASFeatures;
    DevInfo.queueCreateInfoCount = 1;
    DevInfo.pQueueCreateInfos = &QueueInfo;
    DevInfo.enabledExtensionCount = std::size(Extensions);
    DevInfo.ppEnabledExtensionNames = Extensions;
    ASSERT_EQ(vkCreateDevice(Physical, &DevInfo, nullptr, &Device), VK_SUCCESS);
    vkGetDeviceQueue(Device, 0, 0, &Queue);

    VkCommandPoolCreateInfo PoolInfo{};
    PoolInfo.queueFamilyIndex = 0;
    ASSERT_EQ(vkCreateCommandPool(Device, &PoolInfo, nullptr, &Pool),
              VK_SUCCESS);
  }

  void TearDown() override {
    for (VkAccelerationStructureKHR AS : Structures)
      vkDestroyAccelerationStructureKHR(Device, AS, nullptr);
    for (BufferAlloc &B : Buffers) {
      vkDestroyBuffer(Device, B.Buf, nullptr);
      vkFreeMemory(Device, B.Memory, nullptr);
    }
    vkDestroyCommandPool(Device, Pool, nullptr);
    vkDestroyDevice(Device, nullptr);
    vkDestroyInstance(Instance, nullptr);
    setGate(false);
  }

  DeviceAddressRegistry &registry() {
    return fromHandle<feme::vulkan::Device>(Device)->getAddressRegistry();
  }

  BufferAlloc &createBuffer(
      VkDeviceSize Size,
      VkBufferUsageFlags Usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) {
    BufferAlloc B;
    VkBufferCreateInfo Info{};
    Info.size = Size;
    Info.usage = Usage;
    EXPECT_EQ(vkCreateBuffer(Device, &Info, nullptr, &B.Buf), VK_SUCCESS);
    VkMemoryRequirements Reqs{};
    vkGetBufferMemoryRequirements(Device, B.Buf, &Reqs);
    VkMemoryAllocateInfo Alloc{};
    Alloc.allocationSize = Reqs.size;
    EXPECT_EQ(vkAllocateMemory(Device, &Alloc, nullptr, &B.Memory), VK_SUCCESS);
    EXPECT_EQ(vkBindBufferMemory(Device, B.Buf, B.Memory, 0), VK_SUCCESS);
    void *Mapped = nullptr;
    EXPECT_EQ(vkMapMemory(Device, B.Memory, 0, VK_WHOLE_SIZE, 0, &Mapped),
              VK_SUCCESS);
    B.Data = static_cast<uint8_t *>(Mapped);
    std::memset(B.Data, 0, static_cast<size_t>(Size));
    VkBufferDeviceAddressInfo AddrInfo{};
    AddrInfo.buffer = B.Buf;
    B.Address = vkGetBufferDeviceAddress(Device, &AddrInfo);
    Buffers.push_back(B);
    return Buffers.back();
  }

  template <typename T>
  BufferAlloc &createBufferWith(const std::vector<T> &Contents) {
    BufferAlloc &B = createBuffer(Contents.size() * sizeof(T));
    std::memcpy(B.Data, Contents.data(), Contents.size() * sizeof(T));
    return B;
  }

  /// A structure of \p Size bytes at offset 0 of its own storage buffer.
  VkAccelerationStructureKHR
  createStructure(VkAccelerationStructureTypeKHR Type, VkDeviceSize Size,
                  BufferAlloc **Storage = nullptr) {
    BufferAlloc &B = createBuffer(
        Size, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                  VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
    if (Storage)
      *Storage = &B;
    VkAccelerationStructureCreateInfoKHR Info{};
    Info.buffer = B.Buf;
    Info.size = Size;
    Info.type = Type;
    VkAccelerationStructureKHR AS = VK_NULL_HANDLE;
    EXPECT_EQ(vkCreateAccelerationStructureKHR(Device, &Info, nullptr, &AS),
              VK_SUCCESS);
    Structures.push_back(AS);
    return AS;
  }

  VkDeviceAddress addressOf(VkAccelerationStructureKHR AS) {
    VkAccelerationStructureDeviceAddressInfoKHR Info{};
    Info.accelerationStructure = AS;
    return vkGetAccelerationStructureDeviceAddressKHR(Device, &Info);
  }

  llvm::ArrayRef<uint8_t> bytesOf(VkAccelerationStructureKHR AS) {
    const auto *Obj = fromHandle<AccelerationStructure>(AS);
    return llvm::ArrayRef<uint8_t>(
        reinterpret_cast<const uint8_t *>(Obj->address()), Obj->size());
  }

  uint64_t usedSize(VkAccelerationStructureKHR AS) {
    llvm::Expected<uint64_t> Used = rt::getUsedSize(bytesOf(AS));
    if (!Used) {
      llvm::consumeError(Used.takeError());
      return 0;
    }
    return *Used;
  }

  bool isValidBlob(VkAccelerationStructureKHR AS) {
    llvm::Expected<rt::BlobHeader> H =
        rt::validateBlob(bytesOf(AS), rt::ValidationLevel::Full);
    if (!H) {
      llvm::consumeError(H.takeError());
      return false;
    }
    return true;
  }

  template <typename Fn> void submit(Fn Record) {
    VkCommandBufferAllocateInfo Alloc{};
    Alloc.commandPool = Pool;
    Alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    Alloc.commandBufferCount = 1;
    VkCommandBuffer Cmd = VK_NULL_HANDLE;
    ASSERT_EQ(vkAllocateCommandBuffers(Device, &Alloc, &Cmd), VK_SUCCESS);
    VkCommandBufferBeginInfo Begin{};
    ASSERT_EQ(vkBeginCommandBuffer(Cmd, &Begin), VK_SUCCESS);
    Record(Cmd);
    ASSERT_EQ(vkEndCommandBuffer(Cmd), VK_SUCCESS);
    VkSubmitInfo Submit{};
    Submit.commandBufferCount = 1;
    Submit.pCommandBuffers = &Cmd;
    ASSERT_EQ(vkQueueSubmit(Queue, 1, &Submit, VK_NULL_HANDLE), VK_SUCCESS);
    ASSERT_EQ(vkQueueWaitIdle(Queue), VK_SUCCESS);
    vkFreeCommandBuffers(Device, Pool, 1, &Cmd);
  }

  /// One-triangle BLAS geometry: vertices (0,0,1) (1,0,1) (0,1,1), indexed
  /// with uint16, translated by +2 in Z by a geometry transform, so a +Z ray
  /// through the triangle from z = 0 hits at t = 3.
  struct TriangleBlasInputs {
    VkAccelerationStructureGeometryKHR Geometry{};
    VkAccelerationStructureBuildRangeInfoKHR Range{};
  };
  TriangleBlasInputs makeTriangleInputs() {
    BufferAlloc &Vertices =
        createBufferWith<float>({0, 0, 1, 1, 0, 1, 0, 1, 1});
    BufferAlloc &Indices = createBufferWith<uint16_t>({0, 1, 2, 0});
    BufferAlloc &Transform =
        createBufferWith<VkTransformMatrixKHR>({translation(0, 0, 2)});
    TriangleBlasInputs In;
    In.Geometry.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    In.Geometry.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
    In.Geometry.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    VkAccelerationStructureGeometryTrianglesDataKHR &T =
        In.Geometry.geometry.triangles;
    T.sType =
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
    T.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
    T.vertexData.deviceAddress = Vertices.Address;
    T.vertexStride = 12;
    T.maxVertex = 2;
    T.indexType = VK_INDEX_TYPE_UINT16;
    T.indexData.deviceAddress = Indices.Address;
    T.transformData.deviceAddress = Transform.Address;
    In.Range.primitiveCount = 1;
    return In;
  }

  VkAccelerationStructureBuildGeometryInfoKHR
  buildInfo(VkAccelerationStructureTypeKHR Type,
            const VkAccelerationStructureGeometryKHR *Geometries,
            uint32_t Count, VkAccelerationStructureKHR Dst,
            VkBuildAccelerationStructureFlagsKHR Flags = 0) {
    VkAccelerationStructureBuildGeometryInfoKHR Info{};
    Info.sType =
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    Info.type = Type;
    Info.flags = Flags;
    Info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    Info.dstAccelerationStructure = Dst;
    Info.geometryCount = Count;
    Info.pGeometries = Geometries;
    return Info;
  }

  VkDeviceSize sizeFor(const VkAccelerationStructureBuildGeometryInfoKHR &Info,
                       const uint32_t *MaxPrimitiveCounts) {
    VkAccelerationStructureBuildSizesInfoKHR Sizes{};
    vkGetAccelerationStructureBuildSizesKHR(
        Device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_HOST_OR_DEVICE_KHR, &Info,
        MaxPrimitiveCounts, &Sizes);
    // Round up to the structure offset alignment so every structure can sit
    // at the start of its own buffer and copies have headroom.
    return (Sizes.accelerationStructureSize + 255) & ~VkDeviceSize(255);
  }

  VkAccelerationStructureGeometryKHR
  instanceGeometry(VkDeviceAddress Data, bool ArrayOfPointers = false) {
    VkAccelerationStructureGeometryKHR G{};
    G.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    G.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    G.geometry.instances.sType =
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    G.geometry.instances.arrayOfPointers = ArrayOfPointers;
    G.geometry.instances.data.deviceAddress = Data;
    return G;
  }

  static VkAccelerationStructureInstanceKHR
  instance(uint64_t Reference, float X, uint32_t CustomIndex) {
    VkAccelerationStructureInstanceKHR I{};
    I.transform = translation(X, 0, 0);
    I.instanceCustomIndex = CustomIndex;
    I.mask = 0xFF;
    I.accelerationStructureReference = Reference;
    return I;
  }

  /// Builds the triangle BLAS on the device and returns it.
  VkAccelerationStructureKHR buildTriangleBlas(
      VkBuildAccelerationStructureFlagsKHR Flags =
          VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR) {
    TriangleBlasInputs In = makeTriangleInputs();
    VkAccelerationStructureBuildGeometryInfoKHR Info =
        buildInfo(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, &In.Geometry,
                  1, VK_NULL_HANDLE, Flags);
    uint32_t Max = 1;
    VkAccelerationStructureKHR Blas = createStructure(
        VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, sizeFor(Info, &Max));
    Info.dstAccelerationStructure = Blas;
    const VkAccelerationStructureBuildRangeInfoKHR *Ranges = &In.Range;
    submit([&](VkCommandBuffer Cmd) {
      vkCmdBuildAccelerationStructuresKHR(Cmd, 1, &Info, &Ranges);
    });
    return Blas;
  }

  /// Builds a device TLAS over \p Instances.
  VkAccelerationStructureKHR
  buildTlas(const std::vector<VkAccelerationStructureInstanceKHR> &Instances,
            VkBuildAccelerationStructureFlagsKHR Flags = 0) {
    BufferAlloc &Data = createBufferWith(Instances);
    VkAccelerationStructureGeometryKHR G = instanceGeometry(Data.Address);
    VkAccelerationStructureBuildGeometryInfoKHR Info =
        buildInfo(VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, &G, 1,
                  VK_NULL_HANDLE, Flags);
    uint32_t Count = static_cast<uint32_t>(Instances.size());
    VkAccelerationStructureKHR Tlas = createStructure(
        VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, sizeFor(Info, &Count));
    Info.dstAccelerationStructure = Tlas;
    VkAccelerationStructureBuildRangeInfoKHR Range{};
    Range.primitiveCount = Count;
    const VkAccelerationStructureBuildRangeInfoKHR *Ranges = &Range;
    submit([&](VkCommandBuffer Cmd) {
      vkCmdBuildAccelerationStructuresKHR(Cmd, 1, &Info, &Ranges);
    });
    return Tlas;
  }

  Hit trace(VkAccelerationStructureKHR Tlas, float X, float Y) {
    DeviceAddressRegistry::ReadScope Scope(registry());
    RegistryAddressResolver Resolver(Scope);
    return traceDown(bytesOf(Tlas), &Resolver, X, Y);
  }

  VkInstance Instance = VK_NULL_HANDLE;
  VkPhysicalDevice Physical = VK_NULL_HANDLE;
  VkDevice Device = VK_NULL_HANDLE;
  VkQueue Queue = VK_NULL_HANDLE;
  VkCommandPool Pool = VK_NULL_HANDLE;
  std::vector<VkAccelerationStructureKHR> Structures;
  std::deque<BufferAlloc> Buffers;
};

//===----------------------------------------------------------------------===//
// Gating (RT-D3)
//===----------------------------------------------------------------------===//

TEST(AccelerationStructureGateTest, GateOffExposesNothing) {
  GateGuard Gate(false);
  VkInstance Instance = VK_NULL_HANDLE;
  VkInstanceCreateInfo InstInfo{};
  ASSERT_EQ(vkCreateInstance(&InstInfo, nullptr, &Instance), VK_SUCCESS);
  uint32_t Count = 1;
  VkPhysicalDevice Physical = VK_NULL_HANDLE;
  ASSERT_EQ(vkEnumeratePhysicalDevices(Instance, &Count, &Physical),
            VK_SUCCESS);

  EXPECT_FALSE(hasExtension(Physical, "VK_KHR_acceleration_structure"));
  EXPECT_FALSE(hasExtension(Physical, "VK_KHR_deferred_host_operations"));
  EXPECT_FALSE(hasExtension(Physical, "VK_KHR_ray_query"));
  EXPECT_FALSE(hasExtension(Physical, "VK_KHR_ray_tracing_position_fetch"));
  EXPECT_FALSE(hasExtension(Physical, "VK_KHR_ray_tracing_pipeline"));
  EXPECT_FALSE(hasExtension(Physical, "VK_KHR_ray_tracing_maintenance1"));
  EXPECT_EQ(getInstanceProcAddr(Instance, "vkCreateAccelerationStructureKHR"),
            nullptr);
  EXPECT_EQ(getInstanceProcAddr(Instance, "vkCreateRayTracingPipelinesKHR"),
            nullptr);
  EXPECT_EQ(getInstanceProcAddr(Instance, "vkCmdTraceRaysIndirect2KHR"),
            nullptr);
  EXPECT_EQ(getInstanceProcAddr(Instance, "vkDeferredOperationJoinKHR"),
            nullptr);

  VkPhysicalDeviceAccelerationStructureFeaturesKHR Features{};
  Features.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &Features;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);
  EXPECT_FALSE(Features.accelerationStructure);
  EXPECT_FALSE(Features.accelerationStructureHostCommands);
  VkPhysicalDeviceRayTracingPipelineFeaturesKHR PipelineFeatures{};
  PipelineFeatures.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR;
  Features2.pNext = &PipelineFeatures;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);
  EXPECT_FALSE(PipelineFeatures.rayTracingPipeline);

  VkFormatProperties Props{};
  vkGetPhysicalDeviceFormatProperties(Physical, VK_FORMAT_R32G32B32_SFLOAT,
                                      &Props);
  EXPECT_FALSE(Props.bufferFeatures &
               VK_FORMAT_FEATURE_ACCELERATION_STRUCTURE_VERTEX_BUFFER_BIT_KHR);

  // Enabling the extension is rejected while it is not advertised.
  const char *Extension = VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME;
  float Priority = 1.0f;
  VkDeviceQueueCreateInfo QueueInfo{};
  QueueInfo.queueCount = 1;
  QueueInfo.pQueuePriorities = &Priority;
  VkDeviceCreateInfo DevInfo{};
  DevInfo.queueCreateInfoCount = 1;
  DevInfo.pQueueCreateInfos = &QueueInfo;
  DevInfo.enabledExtensionCount = 1;
  DevInfo.ppEnabledExtensionNames = &Extension;
  VkDevice Device = VK_NULL_HANDLE;
  EXPECT_EQ(vkCreateDevice(Physical, &DevInfo, nullptr, &Device),
            VK_ERROR_EXTENSION_NOT_PRESENT);

  DevInfo.enabledExtensionCount = 0;
  ASSERT_EQ(vkCreateDevice(Physical, &DevInfo, nullptr, &Device), VK_SUCCESS);
  VkQueryPoolCreateInfo QueryInfo{};
  QueryInfo.queryType = VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR;
  QueryInfo.queryCount = 1;
  VkQueryPool QueryPool = VK_NULL_HANDLE;
  EXPECT_NE(vkCreateQueryPool(Device, &QueryInfo, nullptr, &QueryPool),
            VK_SUCCESS);
  EXPECT_FALSE(
      isSupportedDescriptorType(VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR));
  vkDestroyDevice(Device, nullptr);
  vkDestroyInstance(Instance, nullptr);
}

TEST_F(AccelerationStructureTest, GateOnAdvertisesExtensionsAndFeatures) {
  EXPECT_TRUE(hasExtension(Physical, "VK_KHR_acceleration_structure"));
  EXPECT_TRUE(hasExtension(Physical, "VK_KHR_deferred_host_operations"));
  EXPECT_TRUE(hasExtension(Physical, "VK_KHR_ray_query"));
  EXPECT_TRUE(hasExtension(Physical, "VK_KHR_ray_tracing_position_fetch"));
  EXPECT_TRUE(hasExtension(Physical, "VK_KHR_ray_tracing_pipeline"));
  EXPECT_TRUE(hasExtension(Physical, "VK_KHR_ray_tracing_maintenance1"));
  EXPECT_NE(vkGetDeviceProcAddr(Device, "vkCreateAccelerationStructureKHR"),
            nullptr);
  EXPECT_NE(vkGetDeviceProcAddr(Device, "vkCreateRayTracingPipelinesKHR"),
            nullptr);
  EXPECT_NE(vkGetDeviceProcAddr(Device, "vkCmdTraceRaysIndirect2KHR"), nullptr);
  EXPECT_NE(vkGetDeviceProcAddr(Device, "vkDeferredOperationJoinKHR"), nullptr);

  VkPhysicalDeviceRayTracingMaintenance1FeaturesKHR Maintenance1{};
  Maintenance1.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_MAINTENANCE_1_FEATURES_KHR;
  VkPhysicalDeviceRayTracingPipelineFeaturesKHR PipelineFeatures{};
  PipelineFeatures.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR;
  PipelineFeatures.pNext = &Maintenance1;
  VkPhysicalDeviceRayTracingPositionFetchFeaturesKHR PositionFetch{};
  PositionFetch.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_POSITION_FETCH_FEATURES_KHR;
  PositionFetch.pNext = &PipelineFeatures;
  VkPhysicalDeviceRayQueryFeaturesKHR RayQuery{};
  RayQuery.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR;
  RayQuery.pNext = &PositionFetch;
  VkPhysicalDeviceAccelerationStructureFeaturesKHR Features{};
  Features.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
  Features.pNext = &RayQuery;
  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &Features;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);
  EXPECT_TRUE(RayQuery.rayQuery);
  EXPECT_TRUE(PositionFetch.rayTracingPositionFetch);
  EXPECT_TRUE(Features.accelerationStructure);
  EXPECT_TRUE(Features.accelerationStructureHostCommands);
  EXPECT_TRUE(Features.accelerationStructureIndirectBuild);
  EXPECT_FALSE(Features.accelerationStructureCaptureReplay);
  EXPECT_TRUE(PipelineFeatures.rayTracingPipeline);
  EXPECT_TRUE(PipelineFeatures.rayTracingPipelineTraceRaysIndirect);
  EXPECT_TRUE(PipelineFeatures.rayTraversalPrimitiveCulling);
  EXPECT_FALSE(
      PipelineFeatures.rayTracingPipelineShaderGroupHandleCaptureReplay);
  EXPECT_TRUE(Maintenance1.rayTracingMaintenance1);
  EXPECT_TRUE(Maintenance1.rayTracingPipelineTraceRaysIndirect2);

  VkPhysicalDeviceRayTracingPipelinePropertiesKHR PipelineProps{};
  PipelineProps.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR;
  VkPhysicalDeviceAccelerationStructurePropertiesKHR Props{};
  Props.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR;
  Props.pNext = &PipelineProps;
  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &Props;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);
  EXPECT_EQ(Props.maxGeometryCount, rt::MaxGeometryCount);
  EXPECT_EQ(Props.maxInstanceCount, rt::MaxInstanceCount);
  EXPECT_EQ(Props.maxPrimitiveCount, rt::MaxPrimitiveCount);
  EXPECT_GE(Props.maxPerStageDescriptorAccelerationStructures, 16u);
  EXPECT_EQ(Props.minAccelerationStructureScratchOffsetAlignment, 128u);
  EXPECT_EQ(PipelineProps.shaderGroupHandleSize, 32u);
  EXPECT_EQ(PipelineProps.maxRayRecursionDepth, 31u);
  EXPECT_EQ(PipelineProps.shaderGroupBaseAlignment % 32, 0u);

  VkFormatProperties FormatProps{};
  vkGetPhysicalDeviceFormatProperties(Physical, VK_FORMAT_R32G32B32_SFLOAT,
                                      &FormatProps);
  EXPECT_TRUE(FormatProps.bufferFeatures &
              VK_FORMAT_FEATURE_ACCELERATION_STRUCTURE_VERTEX_BUFFER_BIT_KHR);
  vkGetPhysicalDeviceFormatProperties(Physical, VK_FORMAT_R32_SFLOAT,
                                      &FormatProps);
  EXPECT_FALSE(FormatProps.bufferFeatures &
               VK_FORMAT_FEATURE_ACCELERATION_STRUCTURE_VERTEX_BUFFER_BIT_KHR);
}

//===----------------------------------------------------------------------===//
// Deferred host operations
//===----------------------------------------------------------------------===//

TEST(DeferredOperationTest, StateMachine) {
  DeferredOperation Op;
  EXPECT_EQ(Op.result(), VK_SUCCESS);
  EXPECT_EQ(Op.maxConcurrency(), 0u);
  EXPECT_EQ(Op.join(), VK_SUCCESS);

  int Runs = 0;
  ASSERT_TRUE(Op.defer([&] {
    ++Runs;
    return VK_ERROR_UNKNOWN;
  }));
  // Only one command may be deferred on an operation at a time.
  EXPECT_FALSE(Op.defer([] { return VK_SUCCESS; }));
  EXPECT_EQ(Op.result(), VK_NOT_READY);
  EXPECT_EQ(Op.maxConcurrency(), 1u);
  EXPECT_EQ(Op.join(), VK_SUCCESS);
  EXPECT_EQ(Runs, 1);
  // The command's own result is reported separately from the join.
  EXPECT_EQ(Op.result(), VK_ERROR_UNKNOWN);
  EXPECT_EQ(Op.join(), VK_SUCCESS);
  EXPECT_EQ(Runs, 1);
  EXPECT_EQ(Op.maxConcurrency(), 0u);
  // A completed operation may be reused.
  EXPECT_TRUE(Op.defer([] { return VK_SUCCESS; }));
  EXPECT_EQ(Op.join(), VK_SUCCESS);
  EXPECT_EQ(Op.result(), VK_SUCCESS);
}

TEST(DeferredOperationTest, SecondJoinerGetsThreadDone) {
  DeferredOperation Op;
  std::atomic<bool> Started{false}, Release{false};
  ASSERT_TRUE(Op.defer([&] {
    Started = true;
    while (!Release)
      std::this_thread::yield();
    return VK_SUCCESS;
  }));
  VkResult First = VK_ERROR_UNKNOWN;
  std::thread Worker([&] { First = Op.join(); });
  while (!Started)
    std::this_thread::yield();
  EXPECT_EQ(Op.join(), VK_THREAD_DONE_KHR);
  EXPECT_EQ(Op.result(), VK_NOT_READY);
  EXPECT_EQ(Op.maxConcurrency(), 0u);
  Release = true;
  Worker.join();
  EXPECT_EQ(First, VK_SUCCESS);
  EXPECT_EQ(Op.result(), VK_SUCCESS);
}

//===----------------------------------------------------------------------===//
// Address registry (J1(b))
//===----------------------------------------------------------------------===//

TEST_F(AccelerationStructureTest, RegistryResolvesOnlyLiveAddressableRanges) {
  size_t Before = registry().rangeCount();
  BufferAlloc &A = createBuffer(256);
  EXPECT_EQ(registry().rangeCount(), Before + 1);
  // A buffer without an addressable usage is never registered.
  createBuffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
  EXPECT_EQ(registry().rangeCount(), Before + 1);

  {
    DeviceAddressRegistry::ReadScope Scope(registry());
    EXPECT_EQ(registry().resolveLocked(Scope, A.Address, 256).data(), A.Data);
    EXPECT_EQ(registry().resolveLocked(Scope, A.Address + 16, 240).size(),
              240u);
    // One byte past the end, a wrapping range and an unrelated address.
    EXPECT_TRUE(registry().resolveLocked(Scope, A.Address, 257).empty());
    EXPECT_TRUE(registry().resolveLocked(Scope, A.Address + 1, ~0ull).empty());
    EXPECT_TRUE(registry().resolveLocked(Scope, 0x1000, 4).empty());
    EXPECT_EQ(
        registry().resolveAvailableLocked(Scope, A.Address + 200, 4096).size(),
        56u);
  }

  // Aliasing: a second buffer bound to the same memory resolves too, and
  // survives the first one's destruction.
  VkBufferCreateInfo Info{};
  Info.size = 128;
  Info.usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
  VkBuffer Alias = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBuffer(Device, &Info, nullptr, &Alias), VK_SUCCESS);
  ASSERT_EQ(vkBindBufferMemory(Device, Alias, A.Memory, 0), VK_SUCCESS);
  EXPECT_EQ(registry().rangeCount(), Before + 2);
  vkDestroyBuffer(Device, A.Buf, nullptr);
  A.Buf = VK_NULL_HANDLE;
  {
    DeviceAddressRegistry::ReadScope Scope(registry());
    EXPECT_EQ(registry().resolveLocked(Scope, A.Address, 128).size(), 128u);
    EXPECT_TRUE(registry().resolveLocked(Scope, A.Address, 256).empty());
  }
  // Freeing the memory drops every range it backs, even though the alias
  // buffer object itself is still alive.
  vkFreeMemory(Device, A.Memory, nullptr);
  A.Memory = VK_NULL_HANDLE;
  EXPECT_EQ(registry().rangeCount(), Before);
  {
    DeviceAddressRegistry::ReadScope Scope(registry());
    EXPECT_TRUE(registry().resolveLocked(Scope, A.Address, 1).empty());
  }
  vkDestroyBuffer(Device, Alias, nullptr);
}

//===----------------------------------------------------------------------===//
// Builds
//===----------------------------------------------------------------------===//

TEST_F(AccelerationStructureTest, DeviceBuildTriangleBlasAndTlas) {
  VkAccelerationStructureKHR Blas = buildTriangleBlas();
  ASSERT_TRUE(isValidBlob(Blas));
  VkAccelerationStructureKHR Tlas = buildTlas(
      {instance(addressOf(Blas), 0, 7), instance(addressOf(Blas), 10, 9)});
  ASSERT_TRUE(isValidBlob(Tlas));

  Hit H = trace(Tlas, 0.25f, 0.25f);
  ASSERT_TRUE(H.Found);
  EXPECT_FLOAT_EQ(H.T, 3.0f);
  EXPECT_EQ(H.InstanceId, 7u);
  H = trace(Tlas, 10.25f, 0.25f);
  ASSERT_TRUE(H.Found);
  EXPECT_FLOAT_EQ(H.T, 3.0f);
  EXPECT_EQ(H.InstanceId, 9u);
  EXPECT_FALSE(trace(Tlas, 0.75f, 0.75f).Found);
  EXPECT_FALSE(trace(Tlas, 5.25f, 0.25f).Found);
}

TEST_F(AccelerationStructureTest, HostBuildMatchesDeviceBuild) {
  VkAccelerationStructureKHR DeviceBlas = buildTriangleBlas();
  TriangleBlasInputs In = makeTriangleInputs();
  // Host builds take host addresses; this ICD's device memory is host
  // memory, so the same addresses serve as host pointers.
  VkAccelerationStructureBuildGeometryInfoKHR Info = buildInfo(
      VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, &In.Geometry, 1,
      VK_NULL_HANDLE, VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR);
  uint32_t Max = 1;
  VkAccelerationStructureKHR HostBlas = createStructure(
      VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, sizeFor(Info, &Max));
  Info.dstAccelerationStructure = HostBlas;
  const VkAccelerationStructureBuildRangeInfoKHR *Ranges = &In.Range;
  ASSERT_EQ(vkBuildAccelerationStructuresKHR(Device, VK_NULL_HANDLE, 1, &Info,
                                             &Ranges),
            VK_SUCCESS);
  ASSERT_TRUE(isValidBlob(HostBlas));
  uint64_t Used = usedSize(HostBlas);
  ASSERT_NE(Used, 0u);
  EXPECT_EQ(bytesOf(HostBlas).take_front(Used),
            bytesOf(DeviceBlas).take_front(Used));

  // Host TLAS referencing the BLAS by handle, through an array of pointers.
  VkAccelerationStructureInstanceKHR Instances[2] = {
      instance(reinterpret_cast<uint64_t>(HostBlas), 0, 3),
      instance(reinterpret_cast<uint64_t>(DeviceBlas), 20, 4)};
  const VkAccelerationStructureInstanceKHR *Pointers[2] = {&Instances[1],
                                                           &Instances[0]};
  VkAccelerationStructureGeometryKHR G = instanceGeometry(
      reinterpret_cast<VkDeviceAddress>(Pointers), /*ArrayOfPointers=*/true);
  VkAccelerationStructureBuildGeometryInfoKHR TlasInfo = buildInfo(
      VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, &G, 1, VK_NULL_HANDLE);
  uint32_t Count = 2;
  VkAccelerationStructureKHR Tlas = createStructure(
      VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, sizeFor(TlasInfo, &Count));
  TlasInfo.dstAccelerationStructure = Tlas;
  VkAccelerationStructureBuildRangeInfoKHR Range{};
  Range.primitiveCount = 2;
  const VkAccelerationStructureBuildRangeInfoKHR *TlasRanges = &Range;

  // Deferred: nothing happens until a join.
  VkDeferredOperationKHR Op = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDeferredOperationKHR(Device, nullptr, &Op), VK_SUCCESS);
  ASSERT_EQ(
      vkBuildAccelerationStructuresKHR(Device, Op, 1, &TlasInfo, &TlasRanges),
      VK_OPERATION_DEFERRED_KHR);
  EXPECT_FALSE(isValidBlob(Tlas));
  EXPECT_EQ(vkGetDeferredOperationResultKHR(Device, Op), VK_NOT_READY);
  EXPECT_EQ(vkGetDeferredOperationMaxConcurrencyKHR(Device, Op), 1u);
  EXPECT_EQ(vkDeferredOperationJoinKHR(Device, Op), VK_SUCCESS);
  EXPECT_EQ(vkGetDeferredOperationResultKHR(Device, Op), VK_SUCCESS);
  vkDestroyDeferredOperationKHR(Device, Op, nullptr);

  ASSERT_TRUE(isValidBlob(Tlas));
  Hit H = trace(Tlas, 0.25f, 0.25f);
  ASSERT_TRUE(H.Found);
  EXPECT_EQ(H.InstanceId, 3u);
  H = trace(Tlas, 20.25f, 0.25f);
  ASSERT_TRUE(H.Found);
  EXPECT_EQ(H.InstanceId, 4u);
  EXPECT_FLOAT_EQ(H.T, 3.0f);
}

TEST_F(AccelerationStructureTest, AabbBlasNonIndexedAndIndirectBuild) {
  // Geometry 0: two AABBs, the second at x in [2,3], z in [4,5], with a
  // 32-byte stride and primitiveOffset skipping a leading dummy box.
  std::vector<float> Boxes = {
      99, 99, 99, 99, 99, 99, 0, 0, // dummy, skipped via primitiveOffset
      0,  0,  4,  1,  1,  5,  0, 0, //
      2,  0,  4,  3,  1,  5,  0, 0};
  BufferAlloc &AabbData = createBufferWith(Boxes);
  VkAccelerationStructureGeometryKHR G{};
  G.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
  G.geometryType = VK_GEOMETRY_TYPE_AABBS_KHR;
  G.geometry.aabbs.sType =
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR;
  G.geometry.aabbs.data.deviceAddress = AabbData.Address;
  G.geometry.aabbs.stride = 32;
  VkAccelerationStructureBuildGeometryInfoKHR Info = buildInfo(
      VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, &G, 1, VK_NULL_HANDLE);
  uint32_t Max = 2;
  VkAccelerationStructureKHR Blas = createStructure(
      VK_ACCELERATION_STRUCTURE_TYPE_GENERIC_KHR, sizeFor(Info, &Max));
  Info.dstAccelerationStructure = Blas;

  // Indirect ranges come from device memory at execution time.
  VkAccelerationStructureBuildRangeInfoKHR Range{};
  Range.primitiveCount = 2;
  Range.primitiveOffset = 32;
  BufferAlloc &Indirect = createBufferWith(
      std::vector<VkAccelerationStructureBuildRangeInfoKHR>{Range});
  VkDeviceAddress IndirectAddress = Indirect.Address;
  uint32_t Stride = sizeof(Range);
  const uint32_t *MaxCounts = &Max;
  submit([&](VkCommandBuffer Cmd) {
    vkCmdBuildAccelerationStructuresIndirectKHR(Cmd, 1, &Info, &IndirectAddress,
                                                &Stride, &MaxCounts);
  });
  ASSERT_TRUE(isValidBlob(Blas));

  VkAccelerationStructureKHR Tlas =
      buildTlas({instance(addressOf(Blas), 0, 1)});
  Hit H = trace(Tlas, 2.5f, 0.5f);
  ASSERT_TRUE(H.Found);
  EXPECT_EQ(H.Status, rt::CommittedStatus::ProceduralPrimitiveHit);
  EXPECT_EQ(H.PrimitiveIndex, 1u);
  EXPECT_FALSE(trace(Tlas, 1.5f, 0.5f).Found);

  // An indirect primitiveCount above its maximum fails the build, leaving
  // an invalid (zeroed-header) destination rather than a partial result.
  Range.primitiveCount = 3;
  std::memcpy(Indirect.Data, &Range, sizeof(Range));
  submit([&](VkCommandBuffer Cmd) {
    vkCmdBuildAccelerationStructuresIndirectKHR(Cmd, 1, &Info, &IndirectAddress,
                                                &Stride, &MaxCounts);
  });
  EXPECT_FALSE(isValidBlob(Blas));
}

TEST_F(AccelerationStructureTest, UpdateMovesGeometry) {
  std::vector<float> Vertices = {0, 0, 1, 1, 0, 1, 0, 1, 1};
  BufferAlloc &VertexData = createBufferWith(Vertices);
  VkAccelerationStructureGeometryKHR G{};
  G.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
  G.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
  G.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
  G.geometry.triangles.sType =
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
  G.geometry.triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
  G.geometry.triangles.vertexData.deviceAddress = VertexData.Address;
  G.geometry.triangles.vertexStride = 12;
  G.geometry.triangles.maxVertex = 2;
  G.geometry.triangles.indexType = VK_INDEX_TYPE_NONE_KHR;
  VkAccelerationStructureBuildGeometryInfoKHR Info = buildInfo(
      VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, &G, 1, VK_NULL_HANDLE,
      VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR);
  uint32_t Max = 1;
  VkDeviceSize Size = sizeFor(Info, &Max);
  VkAccelerationStructureKHR Blas =
      createStructure(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, Size);
  VkAccelerationStructureKHR Updated =
      createStructure(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, Size);
  Info.dstAccelerationStructure = Blas;
  VkAccelerationStructureBuildRangeInfoKHR Range{};
  Range.primitiveCount = 1;
  const VkAccelerationStructureBuildRangeInfoKHR *Ranges = &Range;
  ASSERT_EQ(vkBuildAccelerationStructuresKHR(Device, VK_NULL_HANDLE, 1, &Info,
                                             &Ranges),
            VK_SUCCESS);

  // Move the triangle to z = 6 and update into a second structure.
  for (int I = 0; I != 3; ++I)
    Vertices[I * 3 + 2] = 6.0f;
  std::memcpy(VertexData.Data, Vertices.data(), Vertices.size() * 4);
  Info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
  Info.srcAccelerationStructure = Blas;
  Info.dstAccelerationStructure = Updated;
  submit([&](VkCommandBuffer Cmd) {
    vkCmdBuildAccelerationStructuresKHR(Cmd, 1, &Info, &Ranges);
  });
  ASSERT_TRUE(isValidBlob(Updated));

  VkAccelerationStructureKHR Tlas = buildTlas(
      {instance(addressOf(Blas), 0, 1), instance(addressOf(Updated), 10, 2)});
  Hit H = trace(Tlas, 0.25f, 0.25f);
  ASSERT_TRUE(H.Found);
  EXPECT_FLOAT_EQ(H.T, 1.0f);
  H = trace(Tlas, 10.25f, 0.25f);
  ASSERT_TRUE(H.Found);
  EXPECT_FLOAT_EQ(H.T, 6.0f);

  // An update whose source was not built with ALLOW_UPDATE fails.
  VkAccelerationStructureKHR NoUpdate = buildTriangleBlas(0);
  Info.srcAccelerationStructure = NoUpdate;
  ASSERT_NE(vkBuildAccelerationStructuresKHR(Device, VK_NULL_HANDLE, 1, &Info,
                                             &Ranges),
            VK_SUCCESS);
  EXPECT_FALSE(isValidBlob(Updated));
}

//===----------------------------------------------------------------------===//
// Queries, copies and serialization
//===----------------------------------------------------------------------===//

TEST_F(AccelerationStructureTest, QueriesCopiesAndSerialization) {
  VkAccelerationStructureKHR Blas = buildTriangleBlas();
  VkAccelerationStructureKHR Tlas =
      buildTlas({instance(addressOf(Blas), 0, 5)},
                VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR);

  // Host queries.
  VkAccelerationStructureKHR Both[2] = {Blas, Tlas};
  VkDeviceSize Compacted[2] = {}, Serialized[2] = {}, Used[2] = {},
               Pointers[2] = {};
  ASSERT_EQ(vkWriteAccelerationStructuresPropertiesKHR(
                Device, 2, Both,
                VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR,
                sizeof(Compacted), Compacted, sizeof(VkDeviceSize)),
            VK_SUCCESS);
  ASSERT_EQ(vkWriteAccelerationStructuresPropertiesKHR(
                Device, 2, Both,
                VK_QUERY_TYPE_ACCELERATION_STRUCTURE_SERIALIZATION_SIZE_KHR,
                sizeof(Serialized), Serialized, sizeof(VkDeviceSize)),
            VK_SUCCESS);
  ASSERT_EQ(vkWriteAccelerationStructuresPropertiesKHR(
                Device, 2, Both, VK_QUERY_TYPE_ACCELERATION_STRUCTURE_SIZE_KHR,
                sizeof(Used), Used, sizeof(VkDeviceSize)),
            VK_SUCCESS);
  ASSERT_EQ(
      vkWriteAccelerationStructuresPropertiesKHR(
          Device, 2, Both,
          VK_QUERY_TYPE_ACCELERATION_STRUCTURE_SERIALIZATION_BOTTOM_LEVEL_POINTERS_KHR,
          sizeof(Pointers), Pointers, sizeof(VkDeviceSize)),
      VK_SUCCESS);
  for (int I = 0; I != 2; ++I) {
    EXPECT_GT(Compacted[I], 0u);
    EXPECT_LE(Compacted[I], fromHandle<AccelerationStructure>(Both[I])->size());
    EXPECT_EQ(Used[I], usedSize(Both[I]));
    EXPECT_GT(Serialized[I], SerializedHeaderSize);
  }
  EXPECT_EQ(Pointers[0], 0u);
  EXPECT_EQ(Pointers[1], 1u);
  // A too-small output buffer is rejected.
  EXPECT_NE(vkWriteAccelerationStructuresPropertiesKHR(
                Device, 2, Both, VK_QUERY_TYPE_ACCELERATION_STRUCTURE_SIZE_KHR,
                sizeof(VkDeviceSize), Used, sizeof(VkDeviceSize)),
            VK_SUCCESS);

  // Device queries agree with the host ones.
  VkQueryPoolCreateInfo QueryInfo{};
  QueryInfo.queryType = VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR;
  QueryInfo.queryCount = 2;
  VkQueryPool QueryPool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateQueryPool(Device, &QueryInfo, nullptr, &QueryPool),
            VK_SUCCESS);
  submit([&](VkCommandBuffer Cmd) {
    vkCmdResetQueryPool(Cmd, QueryPool, 0, 2);
    vkCmdWriteAccelerationStructuresPropertiesKHR(
        Cmd, 2, Both, VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR,
        QueryPool, 0);
  });
  uint64_t DeviceCompacted[2] = {};
  ASSERT_EQ(
      vkGetQueryPoolResults(Device, QueryPool, 0, 2, sizeof(DeviceCompacted),
                            DeviceCompacted, sizeof(uint64_t),
                            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT),
      VK_SUCCESS);
  EXPECT_EQ(DeviceCompacted[0], Compacted[0]);
  EXPECT_EQ(DeviceCompacted[1], Compacted[1]);
  vkDestroyQueryPool(Device, QueryPool, nullptr);

  // Compact the BLAS on the device; clone the TLAS on the host.
  VkAccelerationStructureKHR CompactBlas = createStructure(
      VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, Compacted[0]);
  VkCopyAccelerationStructureInfoKHR Copy{};
  Copy.src = Blas;
  Copy.dst = CompactBlas;
  Copy.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR;
  submit([&](VkCommandBuffer Cmd) {
    vkCmdCopyAccelerationStructureKHR(Cmd, &Copy);
  });
  ASSERT_TRUE(isValidBlob(CompactBlas));
  VkAccelerationStructureKHR Clone =
      createStructure(VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
                      fromHandle<AccelerationStructure>(Tlas)->size());
  Copy.src = Tlas;
  Copy.dst = Clone;
  Copy.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_CLONE_KHR;
  ASSERT_EQ(vkCopyAccelerationStructureKHR(Device, VK_NULL_HANDLE, &Copy),
            VK_SUCCESS);
  Hit H = trace(Clone, 0.25f, 0.25f);
  ASSERT_TRUE(H.Found);
  EXPECT_EQ(H.InstanceId, 5u);

  // Serialize the TLAS (device), deserialize it (host) into a new
  // structure: the header is the spec's layout, and the result traverses.
  BufferAlloc &Serial = createBuffer(Serialized[1]);
  VkCopyAccelerationStructureToMemoryInfoKHR ToMemory{};
  ToMemory.src = Tlas;
  ToMemory.dst.deviceAddress = Serial.Address;
  ToMemory.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_SERIALIZE_KHR;
  submit([&](VkCommandBuffer Cmd) {
    vkCmdCopyAccelerationStructureToMemoryKHR(Cmd, &ToMemory);
  });
  VkPhysicalDeviceIDProperties IDProps{};
  IDProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &IDProps;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);
  EXPECT_EQ(std::memcmp(Serial.Data, IDProps.driverUUID, VK_UUID_SIZE), 0);
  uint64_t HeaderSizes[3];
  std::memcpy(HeaderSizes, Serial.Data + 32, sizeof(HeaderSizes));
  EXPECT_EQ(HeaderSizes[0], Serialized[1]);
  EXPECT_EQ(HeaderSizes[2], 1u);
  uint64_t Handle;
  std::memcpy(&Handle, Serial.Data + SerializedHeaderSize, sizeof(Handle));
  EXPECT_EQ(Handle, addressOf(Blas));

  VkAccelerationStructureVersionInfoKHR Version{};
  Version.pVersionData = Serial.Data;
  VkAccelerationStructureCompatibilityKHR Compatibility;
  vkGetDeviceAccelerationStructureCompatibilityKHR(Device, &Version,
                                                   &Compatibility);
  EXPECT_EQ(Compatibility,
            VK_ACCELERATION_STRUCTURE_COMPATIBILITY_COMPATIBLE_KHR);

  VkAccelerationStructureKHR Restored =
      createStructure(VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
                      (HeaderSizes[1] + 255) & ~uint64_t(255));
  VkCopyMemoryToAccelerationStructureInfoKHR FromMemory{};
  FromMemory.src.hostAddress = Serial.Data;
  FromMemory.dst = Restored;
  FromMemory.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_DESERIALIZE_KHR;
  ASSERT_EQ(vkCopyMemoryToAccelerationStructureKHR(Device, VK_NULL_HANDLE,
                                                   &FromMemory),
            VK_SUCCESS);
  H = trace(Restored, 0.25f, 0.25f);
  ASSERT_TRUE(H.Found);
  EXPECT_EQ(H.InstanceId, 5u);
  EXPECT_FLOAT_EQ(H.T, 3.0f);

  // Data from another driver is reported incompatible and not deserialized.
  Serial.Data[0] ^= 0xFF;
  vkGetDeviceAccelerationStructureCompatibilityKHR(Device, &Version,
                                                   &Compatibility);
  EXPECT_EQ(Compatibility,
            VK_ACCELERATION_STRUCTURE_COMPATIBILITY_INCOMPATIBLE_KHR);
  EXPECT_NE(vkCopyMemoryToAccelerationStructureKHR(Device, VK_NULL_HANDLE,
                                                   &FromMemory),
            VK_SUCCESS);
  EXPECT_FALSE(isValidBlob(Restored));
}

//===----------------------------------------------------------------------===//
// Validation
//===----------------------------------------------------------------------===//

TEST_F(AccelerationStructureTest, CreateValidatesBufferRange) {
  BufferAlloc &Storage = createBuffer(
      1024, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR);
  BufferAlloc &Plain = createBuffer(1024, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
  VkAccelerationStructureCreateInfoKHR Info{};
  Info.buffer = Storage.Buf;
  Info.size = 512;
  Info.offset = 256;
  Info.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
  VkAccelerationStructureKHR AS = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateAccelerationStructureKHR(Device, &Info, nullptr, &AS),
            VK_SUCCESS);
  EXPECT_EQ(addressOf(AS), Storage.Address + 256);
  vkDestroyAccelerationStructureKHR(Device, AS, nullptr);

  auto Rejects = [&](VkAccelerationStructureCreateInfoKHR Bad) {
    VkAccelerationStructureKHR Out = VK_NULL_HANDLE;
    return vkCreateAccelerationStructureKHR(Device, &Bad, nullptr, &Out) !=
           VK_SUCCESS;
  };
  VkAccelerationStructureCreateInfoKHR Bad = Info;
  Bad.offset = 128; // not 256-aligned
  EXPECT_TRUE(Rejects(Bad));
  Bad = Info;
  Bad.size = 1024; // past the end of the buffer
  EXPECT_TRUE(Rejects(Bad));
  Bad = Info;
  Bad.offset = ~VkDeviceSize(255); // offset + size wraps
  EXPECT_TRUE(Rejects(Bad));
  Bad = Info;
  Bad.buffer = Plain.Buf; // no ACCELERATION_STRUCTURE_STORAGE usage
  EXPECT_TRUE(Rejects(Bad));
  Bad = Info;
  Bad.createFlags =
      VK_ACCELERATION_STRUCTURE_CREATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT_KHR;
  EXPECT_TRUE(Rejects(Bad));
}

TEST_F(AccelerationStructureTest, CreateOnUnboundBufferResolvesAfterBind) {
  // Applications may create the structure before binding its buffer; the
  // registry must key it once the memory arrives.
  VkBufferCreateInfo BufInfo{};
  BufInfo.size = 4096;
  BufInfo.usage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                  VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
  BufferAlloc B;
  ASSERT_EQ(vkCreateBuffer(Device, &BufInfo, nullptr, &B.Buf), VK_SUCCESS);
  VkAccelerationStructureCreateInfoKHR Info{};
  Info.buffer = B.Buf;
  Info.size = BufInfo.size;
  Info.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
  VkAccelerationStructureKHR AS = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateAccelerationStructureKHR(Device, &Info, nullptr, &AS),
            VK_SUCCESS);
  Structures.push_back(AS);
  VkMemoryRequirements Reqs{};
  vkGetBufferMemoryRequirements(Device, B.Buf, &Reqs);
  VkMemoryAllocateInfo Alloc{};
  Alloc.allocationSize = Reqs.size;
  ASSERT_EQ(vkAllocateMemory(Device, &Alloc, nullptr, &B.Memory), VK_SUCCESS);
  Buffers.push_back(B);
  ASSERT_EQ(vkBindBufferMemory(Device, B.Buf, B.Memory, 0), VK_SUCCESS);
  VkBufferDeviceAddressInfo AddrInfo{};
  AddrInfo.buffer = B.Buf;
  EXPECT_EQ(addressOf(AS), vkGetBufferDeviceAddress(Device, &AddrInfo));

  // A zero-primitive host build reads no geometry memory, so placeholder
  // addresses and an unbounded maxVertex must not reject it.
  VkAccelerationStructureGeometryKHR G{};
  G.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
  G.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
  G.geometry.triangles.sType =
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
  G.geometry.triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
  G.geometry.triangles.vertexStride = 12;
  G.geometry.triangles.maxVertex = UINT32_MAX;
  G.geometry.triangles.indexType = VK_INDEX_TYPE_UINT16;
  VkAccelerationStructureBuildGeometryInfoKHR Build =
      buildInfo(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, &G, 1, AS);
  VkAccelerationStructureBuildRangeInfoKHR Range{};
  const VkAccelerationStructureBuildRangeInfoKHR *Ranges = &Range;
  ASSERT_EQ(vkBuildAccelerationStructuresKHR(Device, VK_NULL_HANDLE, 1, &Build,
                                             &Ranges),
            VK_SUCCESS);
  EXPECT_TRUE(isValidBlob(AS));
  EXPECT_FALSE(trace(AS, 0.25f, 0.25f).Found);
}

TEST_F(AccelerationStructureTest, ForgedAndStaleAddressesNeverResolve) {
  VkAccelerationStructureKHR Blas = buildTriangleBlas();
  // A TLAS instance referencing an address that is not a live structure
  // (the BLAS address + 256, then a wild pointer) is inactive, not read.
  VkAccelerationStructureKHR Tlas = buildTlas(
      {instance(addressOf(Blas) + 256, 0, 1), instance(0xDEAD0000ull, 10, 2),
       instance(addressOf(Blas), 20, 3)});
  ASSERT_TRUE(isValidBlob(Tlas));
  EXPECT_FALSE(trace(Tlas, 0.25f, 0.25f).Found);
  EXPECT_FALSE(trace(Tlas, 10.25f, 0.25f).Found);
  EXPECT_TRUE(trace(Tlas, 20.25f, 0.25f).Found);

  // Vertex data at an address outside any registered buffer: the build
  // still succeeds (the triangle is inactive) and nothing is hit.
  TriangleBlasInputs In = makeTriangleInputs();
  In.Geometry.geometry.triangles.vertexData.deviceAddress = 0x10000;
  VkAccelerationStructureBuildGeometryInfoKHR Info =
      buildInfo(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, &In.Geometry,
                1, VK_NULL_HANDLE);
  uint32_t Max = 1;
  VkAccelerationStructureKHR Forged = createStructure(
      VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, sizeFor(Info, &Max));
  Info.dstAccelerationStructure = Forged;
  const VkAccelerationStructureBuildRangeInfoKHR *Ranges = &In.Range;
  submit([&](VkCommandBuffer Cmd) {
    vkCmdBuildAccelerationStructuresKHR(Cmd, 1, &Info, &Ranges);
  });
  ASSERT_TRUE(isValidBlob(Forged));
  VkAccelerationStructureKHR ForgedTlas =
      buildTlas({instance(addressOf(Forged), 0, 1)});
  EXPECT_FALSE(trace(ForgedTlas, 0.25f, 0.25f).Found);

  // A malformed stride fails the build and leaves an invalid destination.
  In = makeTriangleInputs();
  In.Geometry.geometry.triangles.vertexStride = 13;
  Info.pGeometries = &In.Geometry;
  submit([&](VkCommandBuffer Cmd) {
    vkCmdBuildAccelerationStructuresKHR(Cmd, 1, &Info, &Ranges);
  });
  EXPECT_FALSE(isValidBlob(Forged));

  // Once the BLAS's memory is freed, the TLAS's reference stops resolving.
  BufferAlloc *Storage = nullptr;
  for (BufferAlloc &B : Buffers)
    if (fromHandle<Buffer>(B.Buf) ==
        fromHandle<AccelerationStructure>(Blas)->buffer())
      Storage = &B;
  ASSERT_NE(Storage, nullptr);
  vkFreeMemory(Device, Storage->Memory, nullptr);
  Storage->Memory = VK_NULL_HANDLE;
  EXPECT_FALSE(trace(Tlas, 20.25f, 0.25f).Found);
}

//===----------------------------------------------------------------------===//
// Descriptors
//===----------------------------------------------------------------------===//

TEST_F(AccelerationStructureTest, DescriptorWriteCopyAndTemplate) {
  BufferAlloc *Storage = nullptr;
  VkAccelerationStructureKHR AS = createStructure(
      VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, 512, &Storage);

  VkDescriptorSetLayoutBinding Binding{};
  Binding.binding = 0;
  Binding.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
  Binding.descriptorCount = 2;
  Binding.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  VkDescriptorSetLayoutCreateInfo LayoutInfo{};
  LayoutInfo.bindingCount = 1;
  LayoutInfo.pBindings = &Binding;
  VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);
  VkDescriptorPoolSize PoolSize{VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
                                4};
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 2;
  PoolInfo.poolSizeCount = 1;
  PoolInfo.pPoolSizes = &PoolSize;
  VkDescriptorPool DescPool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &DescPool),
            VK_SUCCESS);
  VkDescriptorSetLayout Layouts[2] = {Layout, Layout};
  VkDescriptorSetAllocateInfo AllocInfo{};
  AllocInfo.descriptorPool = DescPool;
  AllocInfo.descriptorSetCount = 2;
  AllocInfo.pSetLayouts = Layouts;
  VkDescriptorSet Sets[2] = {};
  ASSERT_EQ(vkAllocateDescriptorSets(Device, &AllocInfo, Sets), VK_SUCCESS);

  VkAccelerationStructureKHR Handles[2] = {VK_NULL_HANDLE, AS};
  VkWriteDescriptorSetAccelerationStructureKHR ASWrite{};
  ASWrite.sType =
      VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR;
  ASWrite.accelerationStructureCount = 2;
  ASWrite.pAccelerationStructures = Handles;
  VkWriteDescriptorSet Write{};
  Write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  Write.pNext = &ASWrite;
  Write.dstSet = Sets[0];
  Write.descriptorCount = 2;
  Write.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
  vkUpdateDescriptorSets(Device, 1, &Write, 0, nullptr);

  auto Elements = [&](VkDescriptorSet Set) {
    return fromHandle<DescriptorSet>(Set)->bindingArray(0);
  };
  std::vector<DescriptorBufferBinding> Written = Elements(Sets[0]);
  ASSERT_EQ(Written.size(), 2u);
  EXPECT_EQ(Written[0].Buf, nullptr);
  EXPECT_EQ(Written[1].Buf, fromHandle<Buffer>(Storage->Buf));
  EXPECT_EQ(Written[1].Offset, 0u);
  EXPECT_EQ(Written[1].Range, 512u);
  // The bound data pointer is exactly the structure's device address.
  EXPECT_EQ(reinterpret_cast<uint64_t>(Written[1].Buf->data()) +
                Written[1].Offset,
            addressOf(AS));

  VkCopyDescriptorSet CopyInfo{};
  CopyInfo.sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET;
  CopyInfo.srcSet = Sets[0];
  CopyInfo.srcArrayElement = 1;
  CopyInfo.dstSet = Sets[1];
  CopyInfo.dstArrayElement = 0;
  CopyInfo.descriptorCount = 1;
  vkUpdateDescriptorSets(Device, 0, nullptr, 1, &CopyInfo);
  EXPECT_EQ(Elements(Sets[1])[0].Buf, fromHandle<Buffer>(Storage->Buf));

  VkDescriptorUpdateTemplateEntry Entry{};
  Entry.dstBinding = 0;
  Entry.dstArrayElement = 1;
  Entry.descriptorCount = 1;
  Entry.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
  Entry.stride = sizeof(VkAccelerationStructureKHR);
  VkDescriptorUpdateTemplateCreateInfo TemplateInfo{};
  TemplateInfo.descriptorUpdateEntryCount = 1;
  TemplateInfo.pDescriptorUpdateEntries = &Entry;
  TemplateInfo.templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET;
  TemplateInfo.descriptorSetLayout = Layout;
  VkDescriptorUpdateTemplate Template = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorUpdateTemplate(Device, &TemplateInfo, nullptr,
                                             &Template),
            VK_SUCCESS);
  vkUpdateDescriptorSetWithTemplate(Device, Sets[1], Template, &AS);
  EXPECT_EQ(Elements(Sets[1])[1].Buf, fromHandle<Buffer>(Storage->Buf));
  EXPECT_EQ(Elements(Sets[1])[1].Range, 512u);

  vkDestroyDescriptorUpdateTemplate(Device, Template, nullptr);
  vkDestroyDescriptorPool(Device, DescPool, nullptr);
  vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
}

//===----------------------------------------------------------------------===//
// Inline ray queries (VK_KHR_ray_query)
//===----------------------------------------------------------------------===//

TEST_F(AccelerationStructureTest, ComputeRayQueryReadsDescriptorAddress) {
  VkAccelerationStructureKHR Blas = buildTriangleBlas();
  VkAccelerationStructureKHR Tlas = buildTlas(
      {instance(addressOf(Blas), 0, 7), instance(addressOf(Blas), 2, 9)});
  BufferAlloc &Out =
      createBuffer(4 * 4 * sizeof(float), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);

  VkDescriptorSetLayoutBinding Bindings[2] = {};
  Bindings[0].binding = 0;
  Bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
  Bindings[0].descriptorCount = 1;
  Bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  Bindings[1].binding = 1;
  Bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Bindings[1].descriptorCount = 1;
  Bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  VkDescriptorSetLayoutCreateInfo SetLayoutInfo{};
  SetLayoutInfo.bindingCount = 2;
  SetLayoutInfo.pBindings = Bindings;
  VkDescriptorSetLayout SetLayout = VK_NULL_HANDLE;
  ASSERT_EQ(
      vkCreateDescriptorSetLayout(Device, &SetLayoutInfo, nullptr, &SetLayout),
      VK_SUCCESS);
  VkDescriptorPoolSize PoolSizes[2] = {
      {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1},
      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 1;
  PoolInfo.poolSizeCount = 2;
  PoolInfo.pPoolSizes = PoolSizes;
  VkDescriptorPool DescPool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &DescPool),
            VK_SUCCESS);
  VkDescriptorSetAllocateInfo AllocInfo{};
  AllocInfo.descriptorPool = DescPool;
  AllocInfo.descriptorSetCount = 1;
  AllocInfo.pSetLayouts = &SetLayout;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateDescriptorSets(Device, &AllocInfo, &Set), VK_SUCCESS);

  VkWriteDescriptorSetAccelerationStructureKHR ASWrite{};
  ASWrite.sType =
      VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR;
  ASWrite.accelerationStructureCount = 1;
  ASWrite.pAccelerationStructures = &Tlas;
  VkDescriptorBufferInfo OutInfo{Out.Buf, 0, VK_WHOLE_SIZE};
  VkWriteDescriptorSet Writes[2] = {};
  Writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  Writes[0].pNext = &ASWrite;
  Writes[0].dstSet = Set;
  Writes[0].dstBinding = 0;
  Writes[0].descriptorCount = 1;
  Writes[0].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
  Writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  Writes[1].dstSet = Set;
  Writes[1].dstBinding = 1;
  Writes[1].descriptorCount = 1;
  Writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Writes[1].pBufferInfo = &OutInfo;
  vkUpdateDescriptorSets(Device, 2, Writes, 0, nullptr);

  VkPipelineLayoutCreateInfo LayoutInfo{};
  LayoutInfo.setLayoutCount = 1;
  LayoutInfo.pSetLayouts = &SetLayout;
  VkPipelineLayout Layout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreatePipelineLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);
  VkShaderModuleCreateInfo ShaderInfo{};
  ShaderInfo.codeSize = sizeof(RayQueryComputeSpirv);
  ShaderInfo.pCode = RayQueryComputeSpirv;
  VkShaderModule Module = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateShaderModule(Device, &ShaderInfo, nullptr, &Module),
            VK_SUCCESS);
  VkComputePipelineCreateInfo PipelineInfo{};
  PipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
  PipelineInfo.stage.module = Module;
  PipelineInfo.stage.pName = "main";
  PipelineInfo.layout = Layout;
  VkPipeline Pipeline = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateComputePipelines(Device, VK_NULL_HANDLE, 1, &PipelineInfo,
                                     nullptr, &Pipeline),
            VK_SUCCESS);

  submit([&](VkCommandBuffer Cmd) {
    vkCmdBindPipeline(Cmd, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
    vkCmdBindDescriptorSets(Cmd, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                            &Set, 0, nullptr);
    vkCmdDispatch(Cmd, 1, 1, 1);
  });

  // Lanes 0 and 2 land in the instances at x = 0 and x = 2; the geometry
  // transform puts the triangle at z = 3. Lanes 1 and 3 pass between them.
  const auto *R = reinterpret_cast<const float *>(Out.Data);
  const float Expected[4][4] = {{3.0f, 7.0f, 0.0f, 1.0f},
                                {-1.0f, -1.0f, -1.0f, -1.0f},
                                {3.0f, 9.0f, 0.0f, 1.0f},
                                {-1.0f, -1.0f, -1.0f, -1.0f}};
  for (int Lane = 0; Lane != 4; ++Lane)
    for (int C = 0; C != 4; ++C)
      EXPECT_FLOAT_EQ(R[Lane * 4 + C], Expected[Lane][C])
          << "lane " << Lane << " component " << C;

  vkDestroyPipeline(Device, Pipeline, nullptr);
  vkDestroyShaderModule(Device, Module, nullptr);
  vkDestroyPipelineLayout(Device, Layout, nullptr);
  vkDestroyDescriptorPool(Device, DescPool, nullptr);
  vkDestroyDescriptorSetLayout(Device, SetLayout, nullptr);
}

//===----------------------------------------------------------------------===//
// Ray tracing pipelines (roadmap J6/J7)
//===----------------------------------------------------------------------===//

/// One TLAS with the triangle BLAS instanced at x = 0 (custom index 7) and
/// x = 2 (custom index 9), traced by `RayGenSpirv` with launch width 4: lanes
/// 0 and 2 hit at t = 3 - Z, lanes 1 and 3 miss.
class RayTracingPipelineTest : public AccelerationStructureTest {
protected:
  void SetUp() override {
    AccelerationStructureTest::SetUp();
    if (HasFatalFailure())
      return;
    VkAccelerationStructureKHR Blas = buildTriangleBlas();
    Tlas = buildTlas(
        {instance(addressOf(Blas), 0, 7), instance(addressOf(Blas), 2, 9)});
    Out = &createBuffer(4 * 4 * sizeof(float),
                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);

    VkDescriptorSetLayoutBinding Bindings[2] = {};
    Bindings[0].binding = 0;
    Bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    Bindings[0].descriptorCount = 1;
    Bindings[0].stageFlags = VK_SHADER_STAGE_RAYGEN_BIT_KHR;
    Bindings[1].binding = 1;
    Bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    Bindings[1].descriptorCount = 1;
    Bindings[1].stageFlags = VK_SHADER_STAGE_RAYGEN_BIT_KHR;
    VkDescriptorSetLayoutCreateInfo SetLayoutInfo{};
    SetLayoutInfo.bindingCount = 2;
    SetLayoutInfo.pBindings = Bindings;
    ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &SetLayoutInfo, nullptr,
                                          &SetLayout),
              VK_SUCCESS);
    VkDescriptorPoolSize PoolSizes[2] = {
        {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
    VkDescriptorPoolCreateInfo PoolInfo{};
    PoolInfo.maxSets = 1;
    PoolInfo.poolSizeCount = 2;
    PoolInfo.pPoolSizes = PoolSizes;
    ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &DescPool),
              VK_SUCCESS);
    VkDescriptorSetAllocateInfo AllocInfo{};
    AllocInfo.descriptorPool = DescPool;
    AllocInfo.descriptorSetCount = 1;
    AllocInfo.pSetLayouts = &SetLayout;
    ASSERT_EQ(vkAllocateDescriptorSets(Device, &AllocInfo, &Set), VK_SUCCESS);
    VkWriteDescriptorSetAccelerationStructureKHR ASWrite{};
    ASWrite.sType =
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR;
    ASWrite.accelerationStructureCount = 1;
    ASWrite.pAccelerationStructures = &Tlas;
    VkDescriptorBufferInfo OutInfo{Out->Buf, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet Writes[2] = {};
    Writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    Writes[0].pNext = &ASWrite;
    Writes[0].dstSet = Set;
    Writes[0].dstBinding = 0;
    Writes[0].descriptorCount = 1;
    Writes[0].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    Writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    Writes[1].dstSet = Set;
    Writes[1].dstBinding = 1;
    Writes[1].descriptorCount = 1;
    Writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    Writes[1].pBufferInfo = &OutInfo;
    vkUpdateDescriptorSets(Device, 2, Writes, 0, nullptr);

    VkPushConstantRange Push{VK_SHADER_STAGE_RAYGEN_BIT_KHR, 0, 4};
    VkPipelineLayoutCreateInfo LayoutInfo{};
    LayoutInfo.setLayoutCount = 1;
    LayoutInfo.pSetLayouts = &SetLayout;
    LayoutInfo.pushConstantRangeCount = 1;
    LayoutInfo.pPushConstantRanges = &Push;
    ASSERT_EQ(vkCreatePipelineLayout(Device, &LayoutInfo, nullptr, &Layout),
              VK_SUCCESS);
    RayGen = createModule(RayGenSpirv, sizeof(RayGenSpirv));
    Miss = createModule(MissSpirv, sizeof(MissSpirv));
    ClosestHit = createModule(ClosestHitSpirv, sizeof(ClosestHitSpirv));
  }

  void TearDown() override {
    for (VkPipeline P : Pipelines)
      vkDestroyPipeline(Device, P, nullptr);
    for (VkShaderModule M : {RayGen, Miss, ClosestHit})
      vkDestroyShaderModule(Device, M, nullptr);
    vkDestroyPipelineLayout(Device, Layout, nullptr);
    vkDestroyDescriptorPool(Device, DescPool, nullptr);
    vkDestroyDescriptorSetLayout(Device, SetLayout, nullptr);
    AccelerationStructureTest::TearDown();
  }

  VkShaderModule createModule(const uint32_t *Code, size_t Size) {
    VkShaderModuleCreateInfo Info{};
    Info.codeSize = Size;
    Info.pCode = Code;
    VkShaderModule M = VK_NULL_HANDLE;
    EXPECT_EQ(vkCreateShaderModule(Device, &Info, nullptr, &M), VK_SUCCESS);
    return M;
  }

  static VkPipelineShaderStageCreateInfo stage(VkShaderStageFlagBits Bit,
                                               VkShaderModule M) {
    VkPipelineShaderStageCreateInfo S{};
    S.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    S.stage = Bit;
    S.module = M;
    S.pName = "main";
    return S;
  }

  static VkRayTracingShaderGroupCreateInfoKHR
  group(VkRayTracingShaderGroupTypeKHR Type, uint32_t General,
        uint32_t ClosestHit = VK_SHADER_UNUSED_KHR) {
    VkRayTracingShaderGroupCreateInfoKHR G{};
    G.sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR;
    G.type = Type;
    G.generalShader = General;
    G.closestHitShader = ClosestHit;
    G.anyHitShader = VK_SHADER_UNUSED_KHR;
    G.intersectionShader = VK_SHADER_UNUSED_KHR;
    return G;
  }

  /// Raygen, miss and closest-hit stages in groups 0, 1 and 2.
  VkRayTracingPipelineCreateInfoKHR fullPipelineInfo() {
    StageInfos = {stage(VK_SHADER_STAGE_RAYGEN_BIT_KHR, RayGen),
                  stage(VK_SHADER_STAGE_MISS_BIT_KHR, Miss),
                  stage(VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, ClosestHit)};
    GroupInfos = {
        group(VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR, 0),
        group(VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR, 1),
        group(VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR,
              VK_SHADER_UNUSED_KHR, 2)};
    VkRayTracingPipelineCreateInfoKHR Info{};
    Info.sType = VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR;
    Info.stageCount = StageInfos.size();
    Info.pStages = StageInfos.data();
    Info.groupCount = GroupInfos.size();
    Info.pGroups = GroupInfos.data();
    Info.maxPipelineRayRecursionDepth = 1;
    Info.layout = Layout;
    return Info;
  }

  VkPipeline create(const VkRayTracingPipelineCreateInfoKHR &Info) {
    VkPipeline P = VK_NULL_HANDLE;
    EXPECT_EQ(vkCreateRayTracingPipelinesKHR(Device, VK_NULL_HANDLE,
                                             VK_NULL_HANDLE, 1, &Info, nullptr,
                                             &P),
              VK_SUCCESS);
    if (P)
      Pipelines.push_back(P);
    return P;
  }

  std::vector<uint8_t> handles(VkPipeline P, uint32_t Count) {
    std::vector<uint8_t> H(Count * RayShaderGroupHandleSize);
    EXPECT_EQ(vkGetRayTracingShaderGroupHandlesKHR(Device, P, 0, Count,
                                                   H.size(), H.data()),
              VK_SUCCESS);
    return H;
  }

  /// A shader binding table with the raygen record at 0, the miss record at
  /// 64 and the hit record at 128; miss and hit records hold \p MissValue and
  /// \p HitValue after their handles.
  BufferAlloc &shaderTable(const uint8_t *RayGenHandle,
                           const uint8_t *MissHandle, float MissValue,
                           const uint8_t *HitHandle, float HitValue) {
    BufferAlloc &B =
        createBuffer(192, VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR |
                              VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
    std::memcpy(B.Data, RayGenHandle, RayShaderGroupHandleSize);
    std::memcpy(B.Data + 64, MissHandle, RayShaderGroupHandleSize);
    std::memcpy(B.Data + 64 + RayShaderGroupHandleSize, &MissValue, 4);
    std::memcpy(B.Data + 128, HitHandle, RayShaderGroupHandleSize);
    std::memcpy(B.Data + 128 + RayShaderGroupHandleSize, &HitValue, 4);
    return B;
  }

  static std::array<VkStridedDeviceAddressRegionKHR, 4>
  regions(const BufferAlloc &Table) {
    return {VkStridedDeviceAddressRegionKHR{Table.Address, 64, 64},
            {Table.Address + 64, 64, 64},
            {Table.Address + 128, 64, 64},
            {0, 0, 0}};
  }

  /// Binds \p P with the fixture's descriptor set and push constant \p Z.
  void bind(VkCommandBuffer Cmd, VkPipeline P, float Z) {
    vkCmdBindPipeline(Cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, P);
    vkCmdBindDescriptorSets(Cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, Layout,
                            0, 1, &Set, 0, nullptr);
    vkCmdPushConstants(Cmd, Layout, VK_SHADER_STAGE_RAYGEN_BIT_KHR, 0, 4, &Z);
  }

  void traceRays(VkPipeline P, const BufferAlloc &Table, float Z = 0.0f) {
    std::memset(Out->Data, 0, 4 * 4 * sizeof(float));
    std::array<VkStridedDeviceAddressRegionKHR, 4> R = regions(Table);
    submit([&](VkCommandBuffer Cmd) {
      bind(Cmd, P, Z);
      vkCmdTraceRaysKHR(Cmd, &R[0], &R[1], &R[2], &R[3], 4, 1, 1);
    });
  }

  /// Checks lanes 0 and 2 against a closest-hit payload (\p Hit standing in
  /// for the whole payload when it is not a real hit) and lanes 1 and 3
  /// against the miss payload.
  void expectResults(float MissValue, float HitValue, float Z = 0.0f,
                     bool HitRuns = true) {
    const auto *R = reinterpret_cast<const float *>(Out->Data);
    for (int Lane = 0; Lane != 4; ++Lane) {
      float Expected[4] = {-1.0f, MissValue, 0.0f, 0.0f};
      if (Lane % 2 == 0) {
        float CustomIndex = Lane == 0 ? 7.0f : 9.0f;
        float HitPayload[4] = {3.0f - Z, CustomIndex, HitValue, float(Lane)};
        for (int C = 0; C != 4; ++C)
          Expected[C] = HitRuns ? HitPayload[C] : -2.0f;
      }
      for (int C = 0; C != 4; ++C)
        EXPECT_FLOAT_EQ(R[Lane * 4 + C], Expected[C])
            << "lane " << Lane << " component " << C;
    }
  }

  VkAccelerationStructureKHR Tlas = VK_NULL_HANDLE;
  BufferAlloc *Out = nullptr;
  VkDescriptorSetLayout SetLayout = VK_NULL_HANDLE;
  VkDescriptorPool DescPool = VK_NULL_HANDLE;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  VkPipelineLayout Layout = VK_NULL_HANDLE;
  VkShaderModule RayGen = VK_NULL_HANDLE;
  VkShaderModule Miss = VK_NULL_HANDLE;
  VkShaderModule ClosestHit = VK_NULL_HANDLE;
  std::vector<VkPipelineShaderStageCreateInfo> StageInfos;
  std::vector<VkRayTracingShaderGroupCreateInfoKHR> GroupInfos;
  std::vector<VkPipeline> Pipelines;
};

TEST_F(RayTracingPipelineTest, TraceRaysRunsStagesWithShaderRecords) {
  VkPipeline P = create(fullPipelineInfo());
  ASSERT_NE(P, VK_NULL_HANDLE);
  std::vector<uint8_t> H = handles(P, 3);
  BufferAlloc &Table = shaderTable(&H[0], &H[32], 5.0f, &H[64], 6.0f);
  traceRays(P, Table);
  expectResults(5.0f, 6.0f);
  // Push constants reach the raygen stage at the ray tracing bind point.
  traceRays(P, Table, 1.0f);
  expectResults(5.0f, 6.0f, 1.0f);
  // Shader records are read at execution time.
  float NewHit = 8.0f;
  std::memcpy(Table.Data + 128 + RayShaderGroupHandleSize, &NewHit, 4);
  traceRays(P, Table);
  expectResults(5.0f, 8.0f);

  EXPECT_EQ(vkGetRayTracingShaderGroupStackSizeKHR(
                Device, P, 2, VK_SHADER_GROUP_SHADER_ANY_HIT_KHR),
            0u);
  EXPECT_GT(vkGetRayTracingShaderGroupStackSizeKHR(
                Device, P, 2, VK_SHADER_GROUP_SHADER_CLOSEST_HIT_KHR),
            0u);
}

TEST_F(RayTracingPipelineTest, IndirectTracesReadArgumentsAtExecution) {
  VkPipeline P = create(fullPipelineInfo());
  ASSERT_NE(P, VK_NULL_HANDLE);
  std::vector<uint8_t> H = handles(P, 3);
  BufferAlloc &Table = shaderTable(&H[0], &H[32], 5.0f, &H[64], 6.0f);
  std::array<VkStridedDeviceAddressRegionKHR, 4> R = regions(Table);
  BufferAlloc &Args =
      createBuffer(sizeof(VkTraceRaysIndirectCommand2KHR),
                   VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                       VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);

  submit([&](VkCommandBuffer Cmd) {
    bind(Cmd, P, 0.0f);
    vkCmdTraceRaysIndirectKHR(Cmd, &R[0], &R[1], &R[2], &R[3], Args.Address);
    VkTraceRaysIndirectCommandKHR Launch{4, 1, 1};
    std::memcpy(Args.Data, &Launch, sizeof(Launch));
  });
  expectResults(5.0f, 6.0f);

  std::memset(Out->Data, 0, 4 * 4 * sizeof(float));
  submit([&](VkCommandBuffer Cmd) {
    bind(Cmd, P, 0.0f);
    vkCmdTraceRaysIndirect2KHR(Cmd, Args.Address);
    VkTraceRaysIndirectCommand2KHR Launch{};
    Launch.raygenShaderRecordAddress = R[0].deviceAddress;
    Launch.raygenShaderRecordSize = R[0].size;
    Launch.missShaderBindingTableAddress = R[1].deviceAddress;
    Launch.missShaderBindingTableSize = R[1].size;
    Launch.missShaderBindingTableStride = R[1].stride;
    Launch.hitShaderBindingTableAddress = R[2].deviceAddress;
    Launch.hitShaderBindingTableSize = R[2].size;
    Launch.hitShaderBindingTableStride = R[2].stride;
    Launch.width = 4;
    Launch.height = 1;
    Launch.depth = 1;
    std::memcpy(Args.Data, &Launch, sizeof(Launch));
  });
  expectResults(5.0f, 6.0f);

  // A zero-size indirect launch runs nothing.
  std::memset(Out->Data, 0, 4 * 4 * sizeof(float));
  std::memset(Args.Data, 0, sizeof(VkTraceRaysIndirectCommand2KHR));
  submit([&](VkCommandBuffer Cmd) {
    bind(Cmd, P, 0.0f);
    vkCmdTraceRaysIndirectKHR(Cmd, &R[0], &R[1], &R[2], &R[3], Args.Address);
  });
  for (int I = 0; I != 16; ++I)
    EXPECT_EQ(reinterpret_cast<const float *>(Out->Data)[I], 0.0f);
}

TEST_F(RayTracingPipelineTest, PipelineLibraryGroupsFollowOwnGroups) {
  VkRayTracingPipelineCreateInfoKHR Full = fullPipelineInfo();
  // The library holds the miss and hit stages as its groups 0 and 1.
  VkPipelineShaderStageCreateInfo LibStages[2] = {StageInfos[1], StageInfos[2]};
  VkRayTracingShaderGroupCreateInfoKHR LibGroups[2] = {
      group(VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR, 0),
      group(VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR,
            VK_SHADER_UNUSED_KHR, 1)};
  VkRayTracingPipelineInterfaceCreateInfoKHR Interface{};
  Interface.sType =
      VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_INTERFACE_CREATE_INFO_KHR;
  Interface.maxPipelineRayPayloadSize = 16;
  Interface.maxPipelineRayHitAttributeSize = 8;
  VkRayTracingPipelineCreateInfoKHR LibInfo = Full;
  LibInfo.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
  LibInfo.stageCount = 2;
  LibInfo.pStages = LibStages;
  LibInfo.groupCount = 2;
  LibInfo.pGroups = LibGroups;
  LibInfo.pLibraryInterface = &Interface;
  VkPipeline Library = create(LibInfo);
  ASSERT_NE(Library, VK_NULL_HANDLE);

  VkPipelineLibraryCreateInfoKHR Libraries{};
  Libraries.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
  Libraries.libraryCount = 1;
  Libraries.pLibraries = &Library;
  VkRayTracingPipelineCreateInfoKHR LinkedInfo = Full;
  LinkedInfo.stageCount = 1;
  LinkedInfo.groupCount = 1;
  LinkedInfo.pLibraryInfo = &Libraries;
  LinkedInfo.pLibraryInterface = &Interface;
  VkPipeline Linked = create(LinkedInfo);
  ASSERT_NE(Linked, VK_NULL_HANDLE);

  std::vector<uint8_t> H = handles(Linked, 3);
  // A library's group handles stay valid in the pipelines linking it.
  EXPECT_EQ(handles(Library, 2), std::vector<uint8_t>(H.begin() + 32, H.end()));
  BufferAlloc &Table = shaderTable(&H[0], &H[32], 5.0f, &H[64], 6.0f);
  traceRays(Linked, Table);
  expectResults(5.0f, 6.0f);

  // A linked pipeline's handle query range is bounds-checked against all of
  // its groups.
  uint8_t Extra[64];
  EXPECT_NE(vkGetRayTracingShaderGroupHandlesKHR(Device, Linked, 2, 2,
                                                 sizeof(Extra), Extra),
            VK_SUCCESS);
}

TEST_F(RayTracingPipelineTest, LinkedGroupsMayNameLibraryStages) {
  VkRayTracingPipelineCreateInfoKHR Full = fullPipelineInfo();
  VkRayTracingPipelineInterfaceCreateInfoKHR Interface{};
  Interface.sType =
      VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_INTERFACE_CREATE_INFO_KHR;
  Interface.maxPipelineRayPayloadSize = 16;
  Interface.maxPipelineRayHitAttributeSize = 8;
  // Two group-less libraries split the stages: raygen + miss, then hit.
  VkRayTracingPipelineCreateInfoKHR LibInfo = Full;
  LibInfo.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
  LibInfo.groupCount = 0;
  LibInfo.pGroups = nullptr;
  LibInfo.pLibraryInterface = &Interface;
  LibInfo.stageCount = 2;
  VkPipeline Libs[2];
  Libs[0] = create(LibInfo);
  LibInfo.pStages += 2;
  LibInfo.stageCount = 1;
  Libs[1] = create(LibInfo);
  ASSERT_NE(Libs[0], VK_NULL_HANDLE);
  ASSERT_NE(Libs[1], VK_NULL_HANDLE);

  // With no stages of its own, the linked pipeline's groups index the
  // libraries' stages in `pLibraries` order.
  VkPipelineLibraryCreateInfoKHR Libraries{};
  Libraries.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
  Libraries.libraryCount = 2;
  Libraries.pLibraries = Libs;
  VkRayTracingPipelineCreateInfoKHR LinkedInfo = Full;
  LinkedInfo.stageCount = 0;
  LinkedInfo.pStages = nullptr;
  LinkedInfo.pLibraryInfo = &Libraries;
  LinkedInfo.pLibraryInterface = &Interface;
  VkPipeline Linked = create(LinkedInfo);
  ASSERT_NE(Linked, VK_NULL_HANDLE);
  std::vector<uint8_t> H = handles(Linked, 3);
  traceRays(Linked, shaderTable(&H[0], &H[32], 5.0f, &H[64], 6.0f));
  expectResults(5.0f, 6.0f);

  // Indices past the libraries' stages are still rejected.
  GroupInfos[2].closestHitShader = 3;
  VkPipeline Bad = VK_NULL_HANDLE;
  EXPECT_EQ(vkCreateRayTracingPipelinesKHR(Device, VK_NULL_HANDLE,
                                           VK_NULL_HANDLE, 1, &LinkedInfo,
                                           nullptr, &Bad),
            VK_ERROR_INITIALIZATION_FAILED);
  EXPECT_EQ(Bad, VK_NULL_HANDLE);
}

TEST_F(RayTracingPipelineTest, NullAndForgedShaderRecordsAreContained) {
  VkPipeline P = create(fullPipelineInfo());
  ASSERT_NE(P, VK_NULL_HANDLE);
  std::vector<uint8_t> H = handles(P, 3);
  // A null hit group accepts the hit without running any shader.
  uint8_t Null[32] = {};
  BufferAlloc &NullHit = shaderTable(&H[0], &H[32], 5.0f, Null, 6.0f);
  traceRays(P, NullHit);
  expectResults(5.0f, 0.0f, 0.0f, /*HitRuns=*/false);

  // Handles of another pipeline, flipped bits, and a hit table running off
  // the end of its buffer never run a shader the table does not name.
  VkPipeline Other = create(fullPipelineInfo());
  std::vector<uint8_t> OtherH = handles(Other, 3);
  // Corrupting the group id, the check word (keeping a valid id), or the
  // reserved tail each yields a handle that names no group.
  uint8_t Flipped[3][32];
  for (int I = 0; I != 3; ++I)
    std::memcpy(Flipped[I], &H[64], 32);
  Flipped[0][3] ^= 1;
  Flipped[1][8] ^= 1;
  Flipped[2][20] ^= 1;
  for (const uint8_t *Bad :
       {OtherH.data() + 64, +Flipped[0], +Flipped[1], +Flipped[2]}) {
    BufferAlloc &Table = shaderTable(&H[0], &H[32], 5.0f, Bad, 6.0f);
    traceRays(P, Table);
    const auto *R = reinterpret_cast<const float *>(Out->Data);
    for (int Lane : {0, 2})
      EXPECT_NE(R[Lane * 4 + 2], 6.0f) << "lane " << Lane;
  }
  // A miss group in the ray generation table (which would run the miss
  // shader with no payload) runs nothing.
  traceRays(P, shaderTable(&H[32], &H[32], 5.0f, &H[64], 6.0f));
  const auto *Words = reinterpret_cast<const uint32_t *>(Out->Data);
  for (int I = 0; I != 16; ++I)
    EXPECT_EQ(Words[I], 0u) << "word " << I;
  BufferAlloc &Table = shaderTable(&H[0], &H[32], 5.0f, &H[64], 6.0f);
  std::array<VkStridedDeviceAddressRegionKHR, 4> R = regions(Table);
  R[2].deviceAddress += 64;
  R[2].size = 1 << 20;
  submit([&](VkCommandBuffer Cmd) {
    bind(Cmd, P, 0.0f);
    vkCmdTraceRaysKHR(Cmd, &R[0], &R[1], &R[2], &R[3], 4, 1, 1);
  });

  // The pipeline still traces correctly afterwards.
  traceRays(P, Table);
  expectResults(5.0f, 6.0f);
}

TEST_F(RayTracingPipelineTest, DeferredCreationCompletesOnJoin) {
  VkRayTracingPipelineCreateInfoKHR Info = fullPipelineInfo();
  VkDeferredOperationKHR Op = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDeferredOperationKHR(Device, nullptr, &Op), VK_SUCCESS);
  VkPipeline P = reinterpret_cast<VkPipeline>(uintptr_t(1));
  ASSERT_EQ(vkCreateRayTracingPipelinesKHR(Device, Op, VK_NULL_HANDLE, 1, &Info,
                                           nullptr, &P),
            VK_OPERATION_DEFERRED_KHR);
  EXPECT_EQ(P, VK_NULL_HANDLE);
  EXPECT_EQ(vkGetDeferredOperationResultKHR(Device, Op), VK_NOT_READY);
  EXPECT_EQ(vkDeferredOperationJoinKHR(Device, Op), VK_SUCCESS);
  EXPECT_EQ(vkGetDeferredOperationResultKHR(Device, Op), VK_SUCCESS);
  vkDestroyDeferredOperationKHR(Device, Op, nullptr);
  ASSERT_NE(P, VK_NULL_HANDLE);
  Pipelines.push_back(P);

  std::vector<uint8_t> H = handles(P, 3);
  BufferAlloc &Table = shaderTable(&H[0], &H[32], 5.0f, &H[64], 6.0f);
  traceRays(P, Table);
  expectResults(5.0f, 6.0f);
}

TEST_F(RayTracingPipelineTest, CreationRejectsInvalidGroups) {
  VkRayTracingPipelineCreateInfoKHR Info = fullPipelineInfo();
  auto Rejects = [&] {
    VkPipeline P = VK_NULL_HANDLE;
    EXPECT_NE(vkCreateRayTracingPipelinesKHR(Device, VK_NULL_HANDLE,
                                             VK_NULL_HANDLE, 1, &Info, nullptr,
                                             &P),
              VK_SUCCESS);
    EXPECT_EQ(P, VK_NULL_HANDLE);
    Info = fullPipelineInfo();
  };
  // A general group naming a closest-hit stage.
  GroupInfos[1].generalShader = 2;
  Rejects();
  // A stage index past the end.
  GroupInfos[2].closestHitShader = 3;
  Rejects();
  // A triangle hit group with an intersection shader.
  GroupInfos[2].intersectionShader = 2;
  Rejects();
  // Recursion deeper than maxRayRecursionDepth.
  Info.maxPipelineRayRecursionDepth = MaxRayRecursionDepth + 1;
  Rejects();
  // Linking something that is not a ray tracing library.
  VkPipeline NotLibrary = create(fullPipelineInfo());
  VkPipelineLibraryCreateInfoKHR Libraries{};
  Libraries.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
  Libraries.libraryCount = 1;
  Libraries.pLibraries = &NotLibrary;
  Info.pLibraryInfo = &Libraries;
  Rejects();
}

} // namespace