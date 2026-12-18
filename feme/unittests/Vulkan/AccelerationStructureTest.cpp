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

#include "feme/RayTracing/AccelerationStructure.h"
#include "feme/RayTracing/Traversal.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"

#include "gtest/gtest.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <thread>
#include <vector>

using namespace feme::vulkan;
namespace rt = feme::raytracing;

namespace {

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
                                VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME};
    VkPhysicalDeviceAccelerationStructureFeaturesKHR ASFeatures{};
    ASFeatures.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
    ASFeatures.accelerationStructure = VK_TRUE;
    ASFeatures.accelerationStructureHostCommands = VK_TRUE;
    ASFeatures.accelerationStructureIndirectBuild = VK_TRUE;
    VkDeviceCreateInfo DevInfo{};
    DevInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    DevInfo.pNext = &ASFeatures;
    DevInfo.queueCreateInfoCount = 1;
    DevInfo.pQueueCreateInfos = &QueueInfo;
    DevInfo.enabledExtensionCount = 2;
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
  EXPECT_EQ(getInstanceProcAddr(Instance, "vkCreateAccelerationStructureKHR"),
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
  EXPECT_NE(vkGetDeviceProcAddr(Device, "vkCreateAccelerationStructureKHR"),
            nullptr);
  EXPECT_NE(vkGetDeviceProcAddr(Device, "vkDeferredOperationJoinKHR"), nullptr);

  VkPhysicalDeviceAccelerationStructureFeaturesKHR Features{};
  Features.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
  VkPhysicalDeviceFeatures2 Features2{};
  Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  Features2.pNext = &Features;
  vkGetPhysicalDeviceFeatures2(Physical, &Features2);
  EXPECT_TRUE(Features.accelerationStructure);
  EXPECT_TRUE(Features.accelerationStructureHostCommands);
  EXPECT_TRUE(Features.accelerationStructureIndirectBuild);
  EXPECT_FALSE(Features.accelerationStructureCaptureReplay);

  VkPhysicalDeviceAccelerationStructurePropertiesKHR Props{};
  Props.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR;
  VkPhysicalDeviceProperties2 Props2{};
  Props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  Props2.pNext = &Props;
  vkGetPhysicalDeviceProperties2(Physical, &Props2);
  EXPECT_EQ(Props.maxGeometryCount, rt::MaxGeometryCount);
  EXPECT_EQ(Props.maxInstanceCount, rt::MaxInstanceCount);
  EXPECT_EQ(Props.maxPrimitiveCount, rt::MaxPrimitiveCount);
  EXPECT_GE(Props.maxPerStageDescriptorAccelerationStructures, 16u);
  EXPECT_EQ(Props.minAccelerationStructureScratchOffsetAlignment, 128u);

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

} // namespace
