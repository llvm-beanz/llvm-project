//===- feme-vulkan-sbt-fuzzer.cpp - Fuzzer for shader binding tables ------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Fuzzes the ICD's vkCmdTraceRays* commands (roadmap J6; see "Ray tracing
// pipelines" in feme/docs/FeMeVulkanDesign.md) through the real entry points
// and a real queue submit. Everything a trace reads from the shader binding
// table is application-controlled: the region addresses, strides and sizes,
// the shader group handles in each record (which may be forged, stale, from
// another pipeline, or partly overwritten), the shader record data after
// them, and the indirect argument address. None of it may make the ICD read
// outside a live, addressable buffer or run a shader the record does not
// name.
//
// Input layout: a 64-byte parameter header followed by a payload copied to
// the start of a 64 KiB addressable shader binding table buffer. Header byte
// 0 selects the command (direct, indirect, indirect2); then come four
// regions (address selector, stride, size), up to four real group handles
// placed at input-chosen offsets, the launch size and the indirect address
// selector. The fixed pipeline is the unit tests' raygen / miss /
// closest-hit pipeline over a one-triangle scene.
//
//===----------------------------------------------------------------------===//

#define VK_NO_PROTOTYPES
#include "DeviceAddress.h"
#include "EntryPoints.h"
#include "Icd.h"
#include "Objects.h"
#include "RayTracingPipeline.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/Support/ErrorHandling.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <optional>

using namespace feme::vulkan;

namespace {

#include "RayTracingTestShaders.inc"

constexpr VkDeviceSize BufferSize = 64 * 1024;
constexpr size_t HeaderSize = 64;
constexpr uint32_t GroupCount = 3;

struct BufferAlloc {
  VkBuffer Buf = VK_NULL_HANDLE;
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  uint8_t *Data = nullptr;
  VkDeviceAddress Address = 0;
};

class Cursor {
public:
  explicit Cursor(llvm::ArrayRef<uint8_t> Bytes) : Bytes(Bytes) {}
  template <typename T> T read() {
    T Value{};
    size_t N = std::min(sizeof(T), Bytes.size());
    std::memcpy(&Value, Bytes.data(), N);
    Bytes = Bytes.drop_front(N);
    return Value;
  }

private:
  llvm::ArrayRef<uint8_t> Bytes;
};

struct Context {
  VkInstance Instance = VK_NULL_HANDLE;
  VkPhysicalDevice Physical = VK_NULL_HANDLE;
  VkDevice Device = VK_NULL_HANDLE;
  VkQueue Queue = VK_NULL_HANDLE;
  VkCommandPool Pool = VK_NULL_HANDLE;
  BufferAlloc Table, Indirect, Out, Geometry, BlasStorage, TlasStorage;
  VkAccelerationStructureKHR Blas = VK_NULL_HANDLE;
  VkAccelerationStructureKHR Tlas = VK_NULL_HANDLE;
  VkDescriptorSetLayout SetLayout = VK_NULL_HANDLE;
  VkDescriptorPool DescPool = VK_NULL_HANDLE;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  VkPipelineLayout Layout = VK_NULL_HANDLE;
  VkPipeline Pipeline = VK_NULL_HANDLE;
  VkPipeline OtherPipeline = VK_NULL_HANDLE;
  std::array<uint8_t, GroupCount * RayShaderGroupHandleSize> Handles{};
  std::array<uint8_t, RayShaderGroupHandleSize> OtherHit{};
  size_t InitialRanges = 0;

  void check(bool Condition, const char *What) {
    if (!Condition)
      llvm::report_fatal_error(llvm::Twine("feme-vulkan-sbt-fuzzer: ") + What);
  }

  BufferAlloc createBuffer(VkBufferUsageFlags Usage) {
    BufferAlloc B;
    VkBufferCreateInfo Info{};
    Info.size = BufferSize;
    Info.usage = Usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    check(vkCreateBuffer(Device, &Info, nullptr, &B.Buf) == VK_SUCCESS,
          "vkCreateBuffer");
    VkMemoryAllocateInfo Alloc{};
    Alloc.allocationSize = BufferSize;
    check(vkAllocateMemory(Device, &Alloc, nullptr, &B.Memory) == VK_SUCCESS,
          "vkAllocateMemory");
    check(vkBindBufferMemory(Device, B.Buf, B.Memory, 0) == VK_SUCCESS,
          "vkBindBufferMemory");
    void *Mapped = nullptr;
    check(vkMapMemory(Device, B.Memory, 0, VK_WHOLE_SIZE, 0, &Mapped) ==
              VK_SUCCESS,
          "vkMapMemory");
    B.Data = static_cast<uint8_t *>(Mapped);
    VkBufferDeviceAddressInfo AddrInfo{};
    AddrInfo.buffer = B.Buf;
    B.Address = vkGetBufferDeviceAddress(Device, &AddrInfo);
    return B;
  }

  VkAccelerationStructureKHR createStructure(const BufferAlloc &B,
                                             VkAccelerationStructureTypeKHR T) {
    VkAccelerationStructureCreateInfoKHR Info{};
    Info.buffer = B.Buf;
    Info.size = BufferSize;
    Info.type = T;
    VkAccelerationStructureKHR AS = VK_NULL_HANDLE;
    check(vkCreateAccelerationStructureKHR(Device, &Info, nullptr, &AS) ==
              VK_SUCCESS,
          "vkCreateAccelerationStructureKHR");
    return AS;
  }

  template <typename Fn> void submit(Fn Record) {
    VkCommandBufferAllocateInfo Alloc{};
    Alloc.commandPool = Pool;
    Alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    Alloc.commandBufferCount = 1;
    VkCommandBuffer Cmd = VK_NULL_HANDLE;
    check(vkAllocateCommandBuffers(Device, &Alloc, &Cmd) == VK_SUCCESS,
          "vkAllocateCommandBuffers");
    VkCommandBufferBeginInfo Begin{};
    vkBeginCommandBuffer(Cmd, &Begin);
    Record(Cmd);
    vkEndCommandBuffer(Cmd);
    VkSubmitInfo Submit{};
    Submit.commandBufferCount = 1;
    Submit.pCommandBuffers = &Cmd;
    check(vkQueueSubmit(Queue, 1, &Submit, VK_NULL_HANDLE) == VK_SUCCESS,
          "vkQueueSubmit");
    check(vkQueueWaitIdle(Queue) == VK_SUCCESS, "vkQueueWaitIdle");
    vkFreeCommandBuffers(Device, Pool, 1, &Cmd);
  }

  void createDevice() {
    VkInstanceCreateInfo InstInfo{};
    check(vkCreateInstance(&InstInfo, nullptr, &Instance) == VK_SUCCESS,
          "vkCreateInstance");
    uint32_t Count = 1;
    vkEnumeratePhysicalDevices(Instance, &Count, &Physical);
    float Priority = 1.0f;
    VkDeviceQueueCreateInfo QueueInfo{};
    QueueInfo.queueCount = 1;
    QueueInfo.pQueuePriorities = &Priority;
    const char *Extensions[] = {
        VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME,
        VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
        VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME,
        VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME};
    VkPhysicalDeviceRayTracingMaintenance1FeaturesKHR Maintenance1{};
    Maintenance1.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_MAINTENANCE_1_FEATURES_KHR;
    Maintenance1.rayTracingPipelineTraceRaysIndirect2 = VK_TRUE;
    VkPhysicalDeviceRayTracingPipelineFeaturesKHR PipelineFeatures{};
    PipelineFeatures.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR;
    PipelineFeatures.pNext = &Maintenance1;
    PipelineFeatures.rayTracingPipeline = VK_TRUE;
    PipelineFeatures.rayTracingPipelineTraceRaysIndirect = VK_TRUE;
    VkPhysicalDeviceAccelerationStructureFeaturesKHR ASFeatures{};
    ASFeatures.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
    ASFeatures.pNext = &PipelineFeatures;
    ASFeatures.accelerationStructure = VK_TRUE;
    VkDeviceCreateInfo DevInfo{};
    DevInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    DevInfo.pNext = &ASFeatures;
    DevInfo.queueCreateInfoCount = 1;
    DevInfo.pQueueCreateInfos = &QueueInfo;
    DevInfo.enabledExtensionCount = std::size(Extensions);
    DevInfo.ppEnabledExtensionNames = Extensions;
    check(vkCreateDevice(Physical, &DevInfo, nullptr, &Device) == VK_SUCCESS,
          "vkCreateDevice");
    vkGetDeviceQueue(Device, 0, 0, &Queue);
    VkCommandPoolCreateInfo PoolInfo{};
    check(vkCreateCommandPool(Device, &PoolInfo, nullptr, &Pool) == VK_SUCCESS,
          "vkCreateCommandPool");
  }

  VkDeviceAddress addressOf(VkAccelerationStructureKHR AS) {
    VkAccelerationStructureDeviceAddressInfoKHR Info{};
    Info.accelerationStructure = AS;
    return vkGetAccelerationStructureDeviceAddressKHR(Device, &Info);
  }

  void build(VkAccelerationStructureTypeKHR Type,
             const VkAccelerationStructureGeometryKHR &G,
             VkAccelerationStructureKHR Dst) {
    VkAccelerationStructureBuildGeometryInfoKHR Info{};
    Info.type = Type;
    Info.dstAccelerationStructure = Dst;
    Info.geometryCount = 1;
    Info.pGeometries = &G;
    VkAccelerationStructureBuildRangeInfoKHR Range{};
    Range.primitiveCount = 1;
    const VkAccelerationStructureBuildRangeInfoKHR *Ranges = &Range;
    submit([&](VkCommandBuffer Cmd) {
      vkCmdBuildAccelerationStructuresKHR(Cmd, 1, &Info, &Ranges);
    });
  }

  /// One unit triangle at z = 3 under an identity-transform instance.
  void createScene() {
    constexpr VkBufferUsageFlags Storage =
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR;
    Geometry = createBuffer(
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR);
    BlasStorage = createBuffer(Storage);
    TlasStorage = createBuffer(Storage);
    Blas = createStructure(BlasStorage,
                           VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR);
    Tlas = createStructure(TlasStorage,
                           VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR);
    const float Vertices[9] = {0, 0, 3, 1, 0, 3, 0, 1, 3};
    std::memcpy(Geometry.Data, Vertices, sizeof(Vertices));
    VkAccelerationStructureGeometryKHR G{};
    G.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    G.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
    G.geometry.triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
    G.geometry.triangles.vertexData.deviceAddress = Geometry.Address;
    G.geometry.triangles.vertexStride = 12;
    G.geometry.triangles.maxVertex = 2;
    G.geometry.triangles.indexType = VK_INDEX_TYPE_NONE_KHR;
    build(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, G, Blas);

    VkAccelerationStructureInstanceKHR Instance{};
    Instance.transform.matrix[0][0] = 1.0f;
    Instance.transform.matrix[1][1] = 1.0f;
    Instance.transform.matrix[2][2] = 1.0f;
    Instance.mask = 0xFF;
    Instance.accelerationStructureReference = addressOf(Blas);
    std::memcpy(Geometry.Data + 256, &Instance, sizeof(Instance));
    VkAccelerationStructureGeometryKHR I{};
    I.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    I.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    I.geometry.instances.sType =
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    I.geometry.instances.data.deviceAddress = Geometry.Address + 256;
    build(VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, I, Tlas);
  }

  VkShaderModule createModule(const uint32_t *Code, size_t Size) {
    VkShaderModuleCreateInfo Info{};
    Info.codeSize = Size;
    Info.pCode = Code;
    VkShaderModule M = VK_NULL_HANDLE;
    check(vkCreateShaderModule(Device, &Info, nullptr, &M) == VK_SUCCESS,
          "vkCreateShaderModule");
    return M;
  }

  void createDescriptors() {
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
    check(vkCreateDescriptorSetLayout(Device, &SetLayoutInfo, nullptr,
                                      &SetLayout) == VK_SUCCESS,
          "vkCreateDescriptorSetLayout");
    VkDescriptorPoolSize PoolSizes[2] = {
        {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
    VkDescriptorPoolCreateInfo PoolInfo{};
    PoolInfo.maxSets = 1;
    PoolInfo.poolSizeCount = 2;
    PoolInfo.pPoolSizes = PoolSizes;
    check(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &DescPool) ==
              VK_SUCCESS,
          "vkCreateDescriptorPool");
    VkDescriptorSetAllocateInfo AllocInfo{};
    AllocInfo.descriptorPool = DescPool;
    AllocInfo.descriptorSetCount = 1;
    AllocInfo.pSetLayouts = &SetLayout;
    check(vkAllocateDescriptorSets(Device, &AllocInfo, &Set) == VK_SUCCESS,
          "vkAllocateDescriptorSets");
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

    VkPushConstantRange Push{VK_SHADER_STAGE_RAYGEN_BIT_KHR, 0, 4};
    VkPipelineLayoutCreateInfo LayoutInfo{};
    LayoutInfo.setLayoutCount = 1;
    LayoutInfo.pSetLayouts = &SetLayout;
    LayoutInfo.pushConstantRangeCount = 1;
    LayoutInfo.pPushConstantRanges = &Push;
    check(vkCreatePipelineLayout(Device, &LayoutInfo, nullptr, &Layout) ==
              VK_SUCCESS,
          "vkCreatePipelineLayout");
  }

  void createPipelines() {
    VkShaderModule Modules[GroupCount] = {
        createModule(RayGenSpirv, sizeof(RayGenSpirv)),
        createModule(MissSpirv, sizeof(MissSpirv)),
        createModule(ClosestHitSpirv, sizeof(ClosestHitSpirv))};
    const VkShaderStageFlagBits Bits[GroupCount] = {
        VK_SHADER_STAGE_RAYGEN_BIT_KHR, VK_SHADER_STAGE_MISS_BIT_KHR,
        VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR};
    VkPipelineShaderStageCreateInfo Stages[GroupCount] = {};
    VkRayTracingShaderGroupCreateInfoKHR Groups[GroupCount] = {};
    for (uint32_t I = 0; I != GroupCount; ++I) {
      Stages[I].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      Stages[I].stage = Bits[I];
      Stages[I].module = Modules[I];
      Stages[I].pName = "main";
      Groups[I].sType =
          VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR;
      Groups[I].type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;
      Groups[I].generalShader = I;
      Groups[I].closestHitShader = VK_SHADER_UNUSED_KHR;
      Groups[I].anyHitShader = VK_SHADER_UNUSED_KHR;
      Groups[I].intersectionShader = VK_SHADER_UNUSED_KHR;
    }
    Groups[2].type = VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR;
    Groups[2].generalShader = VK_SHADER_UNUSED_KHR;
    Groups[2].closestHitShader = 2;
    VkRayTracingPipelineCreateInfoKHR Info{};
    Info.sType = VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR;
    Info.stageCount = GroupCount;
    Info.pStages = Stages;
    Info.groupCount = GroupCount;
    Info.pGroups = Groups;
    Info.maxPipelineRayRecursionDepth = 1;
    Info.layout = Layout;
    for (VkPipeline *P : {&Pipeline, &OtherPipeline})
      check(vkCreateRayTracingPipelinesKHR(Device, VK_NULL_HANDLE,
                                           VK_NULL_HANDLE, 1, &Info, nullptr,
                                           P) == VK_SUCCESS,
            "vkCreateRayTracingPipelinesKHR");
    for (VkShaderModule M : Modules)
      vkDestroyShaderModule(Device, M, nullptr);
    check(vkGetRayTracingShaderGroupHandlesKHR(Device, Pipeline, 0, GroupCount,
                                               Handles.size(),
                                               Handles.data()) == VK_SUCCESS,
          "vkGetRayTracingShaderGroupHandlesKHR");
    check(vkGetRayTracingShaderGroupHandlesKHR(Device, OtherPipeline, 2, 1,
                                               OtherHit.size(),
                                               OtherHit.data()) == VK_SUCCESS,
          "vkGetRayTracingShaderGroupHandlesKHR");
  }

  void init() {
#ifdef _WIN32
    _putenv_s("FEME_VULKAN_EXPERIMENTAL_RAY_TRACING", "1");
#else
    setenv("FEME_VULKAN_EXPERIMENTAL_RAY_TRACING", "1", 1);
#endif
    createDevice();
    Table = createBuffer(VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR);
    Indirect = createBuffer(VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT);
    Out = createBuffer(VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    createScene();
    createDescriptors();
    createPipelines();
    InitialRanges = fromHandle<feme::vulkan::Device>(Device)
                        ->getAddressRegistry()
                        .rangeCount();
  }

  /// An input address: inside the table, running past its end, before its
  /// start, null, or a raw value from the input.
  VkDeviceAddress address(Cursor &C) {
    uint8_t Selector = C.read<uint8_t>();
    uint32_t Offset = C.read<uint32_t>();
    switch (Selector % 5) {
    case 0:
      return Table.Address + (Offset % BufferSize);
    case 1:
      return Table.Address + Offset;
    case 2:
      return Table.Address - (Offset % 4096);
    case 3:
      return 0;
    default: {
      uint32_t Low = C.read<uint32_t>();
      return (uint64_t(Offset) << 32) | Low;
    }
    }
  }

  /// Real handles (this pipeline's three groups, another pipeline's hit
  /// group, or null) written over the payload at input-chosen offsets, so
  /// records that name real groups are reachable at all.
  void placeHandles(Cursor &C) {
    for (int I = 0; I != 4; ++I) {
      uint8_t Which = C.read<uint8_t>();
      uint16_t Offset = C.read<uint16_t>();
      if (Which & 0x80)
        continue;
      uint8_t *Dst =
          Table.Data +
          std::min<size_t>(Offset, BufferSize - RayShaderGroupHandleSize);
      switch (Which % 5) {
      case 3:
        std::memcpy(Dst, OtherHit.data(), RayShaderGroupHandleSize);
        break;
      case 4:
        std::memset(Dst, 0, RayShaderGroupHandleSize);
        break;
      default:
        std::memcpy(Dst, &Handles[(Which % 5) * RayShaderGroupHandleSize],
                    RayShaderGroupHandleSize);
        break;
      }
    }
  }

  /// Decoding any 32 bytes either fails or round-trips exactly.
  void checkHandleDecode(llvm::ArrayRef<uint8_t> Bytes) {
    uint8_t Handle[RayShaderGroupHandleSize] = {};
    std::memcpy(Handle, Bytes.data(),
                std::min<size_t>(Bytes.size(), sizeof(Handle)));
    std::optional<uint64_t> Id = decodeRayShaderGroupHandle(Handle);
    if (!Id || *Id == 0)
      return;
    uint8_t Encoded[RayShaderGroupHandleSize];
    encodeRayShaderGroupHandle(*Id, Encoded);
    check(std::memcmp(Encoded, Handle, sizeof(Handle)) == 0,
          "handle decode does not round-trip");
  }

  void run(llvm::ArrayRef<uint8_t> Input) {
    llvm::ArrayRef<uint8_t> Header = Input.take_front(HeaderSize);
    llvm::ArrayRef<uint8_t> Payload = Input.drop_front(Header.size());
    std::memset(Table.Data, 0, BufferSize);
    std::memcpy(Table.Data, Payload.data(),
                std::min<size_t>(Payload.size(), BufferSize));
    checkHandleDecode(Payload);

    Cursor C(Header);
    uint8_t Mode = C.read<uint8_t>() % 3;
    std::array<VkStridedDeviceAddressRegionKHR, 4> Regions;
    for (VkStridedDeviceAddressRegionKHR &R : Regions) {
      R.deviceAddress = address(C);
      R.stride = C.read<uint16_t>();
      R.size = C.read<uint32_t>() % (2 * BufferSize);
    }
    placeHandles(C);
    // Launch sizes stay small so each input runs quickly; the ICD's launch
    // limits are covered by the unit tests.
    uint32_t Width = C.read<uint8_t>() % 9;
    uint32_t Height = C.read<uint8_t>() % 3;
    uint32_t Depth = C.read<uint8_t>() % 2;
    VkTraceRaysIndirectCommand2KHR Args{};
    Args.raygenShaderRecordAddress = Regions[0].deviceAddress;
    Args.raygenShaderRecordSize = Regions[0].size;
    Args.missShaderBindingTableAddress = Regions[1].deviceAddress;
    Args.missShaderBindingTableSize = Regions[1].size;
    Args.missShaderBindingTableStride = Regions[1].stride;
    Args.hitShaderBindingTableAddress = Regions[2].deviceAddress;
    Args.hitShaderBindingTableSize = Regions[2].size;
    Args.hitShaderBindingTableStride = Regions[2].stride;
    Args.callableShaderBindingTableAddress = Regions[3].deviceAddress;
    Args.callableShaderBindingTableSize = Regions[3].size;
    Args.callableShaderBindingTableStride = Regions[3].stride;
    Args.width = Width;
    Args.height = Height;
    Args.depth = Depth;
    std::memset(Indirect.Data, 0, BufferSize);
    std::memcpy(Indirect.Data, &Args, sizeof(Args));
    VkTraceRaysIndirectCommandKHR Launch{Width, Height, Depth};
    std::memcpy(Indirect.Data + 256, &Launch, sizeof(Launch));
    // The indirect address is the argument block, a block straddling the
    // end of the indirect buffer, or a raw value: never fuzzed table bytes,
    // whose launch size could be arbitrarily large.
    uint8_t IndirectSelector = C.read<uint8_t>();
    VkDeviceAddress IndirectAddress = Indirect.Address + (Mode == 1 ? 256 : 0);
    if (IndirectSelector % 3 == 1) {
      IndirectAddress = Indirect.Address + BufferSize - (IndirectSelector >> 2);
    } else if (IndirectSelector % 3 == 2) {
      uint32_t High = C.read<uint32_t>();
      uint32_t Low = C.read<uint32_t>();
      IndirectAddress = (uint64_t(High) << 32) | Low;
    }
    float Z = 0.0f;

    submit([&](VkCommandBuffer Cmd) {
      vkCmdBindPipeline(Cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, Pipeline);
      vkCmdBindDescriptorSets(Cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                              Layout, 0, 1, &Set, 0, nullptr);
      vkCmdPushConstants(Cmd, Layout, VK_SHADER_STAGE_RAYGEN_BIT_KHR, 0, 4, &Z);
      switch (Mode) {
      case 0:
        vkCmdTraceRaysKHR(Cmd, &Regions[0], &Regions[1], &Regions[2],
                          &Regions[3], Width, Height, Depth);
        break;
      case 1:
        vkCmdTraceRaysIndirectKHR(Cmd, &Regions[0], &Regions[1], &Regions[2],
                                  &Regions[3], IndirectAddress);
        break;
      default:
        vkCmdTraceRaysIndirect2KHR(Cmd, IndirectAddress);
        break;
      }
    });
    check(fromHandle<feme::vulkan::Device>(Device)
                  ->getAddressRegistry()
                  .rangeCount() == InitialRanges,
          "registry changed");
  }
};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *Data, size_t Size) {
  static Context *Ctx = [] {
    auto *C = new Context;
    C->init();
    return C;
  }();
  Ctx->run(llvm::ArrayRef<uint8_t>(Data, Size));
  return 0;
}
