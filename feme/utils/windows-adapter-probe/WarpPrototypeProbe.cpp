//===- WarpPrototypeProbe.cpp - Stock-runtime buffer feasibility
//-----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "..\windows-adapter-bootstrap\BootstrapAudit.h"
#include "RecordCounterShader.h"

#include <windows.h>
#include <winternl.h>

#include <d3d12.h>
#include <d3d12umddi.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#ifdef FEME_WARP_COEXIST
#include <dxcapi.h>
#include <vulkan/vulkan.h>
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;

HRESULT measureQuerySlotBytes(ID3D12Device *Device, UINT &SlotBytes);

namespace {
struct TypedFormatInfo {
  const wchar_t *Name;
  DXGI_FORMAT Format;
  UINT ComponentBytes;
  UINT Components;
  bool Floating;
  bool Normalized = false;
};

constexpr TypedFormatInfo TypedImageFormats[] = {
    {L"uint8", DXGI_FORMAT_R8_UINT, 1, 1, false},
    {L"sint8", DXGI_FORMAT_R8_SINT, 1, 1, false},
    {L"uint16", DXGI_FORMAT_R16_UINT, 2, 1, false},
    {L"sint16", DXGI_FORMAT_R16_SINT, 2, 1, false},
    {L"uint8x4", DXGI_FORMAT_R8G8B8A8_UINT, 1, 4, false},
    {L"sint8x4", DXGI_FORMAT_R8G8B8A8_SINT, 1, 4, false},
    {L"uint16x4", DXGI_FORMAT_R16G16B16A16_UINT, 2, 4, false},
    {L"sint16x4", DXGI_FORMAT_R16G16B16A16_SINT, 2, 4, false},
    {L"uint8x2", DXGI_FORMAT_R8G8_UINT, 1, 2, false},
    {L"sint8x2", DXGI_FORMAT_R8G8_SINT, 1, 2, false},
    {L"uint16x2", DXGI_FORMAT_R16G16_UINT, 2, 2, false},
    {L"sint16x2", DXGI_FORMAT_R16G16_SINT, 2, 2, false},
    {L"uint32", DXGI_FORMAT_R32_UINT, 4, 1, false},
    {L"sint32", DXGI_FORMAT_R32_SINT, 4, 1, false},
    {L"uint32x2", DXGI_FORMAT_R32G32_UINT, 4, 2, false},
    {L"uint32x4", DXGI_FORMAT_R32G32B32A32_UINT, 4, 4, false},
    {L"sint32x2", DXGI_FORMAT_R32G32_SINT, 4, 2, false},
    {L"sint32x4", DXGI_FORMAT_R32G32B32A32_SINT, 4, 4, false},
    {L"float32", DXGI_FORMAT_R32_FLOAT, 4, 1, true},
    {L"float32x2", DXGI_FORMAT_R32G32_FLOAT, 4, 2, true},
    {L"float32x4", DXGI_FORMAT_R32G32B32A32_FLOAT, 4, 4, true},
    {L"float16", DXGI_FORMAT_R16_FLOAT, 2, 1, true},
    {L"float16x2", DXGI_FORMAT_R16G16_FLOAT, 2, 2, true},
    {L"float16x4", DXGI_FORMAT_R16G16B16A16_FLOAT, 2, 4, true},
    {L"unorm8", DXGI_FORMAT_R8_UNORM, 1, 1, true, true},
    {L"unorm8x4", DXGI_FORMAT_R8G8B8A8_UNORM, 1, 4, true, true}};

constexpr TypedFormatInfo SampledOnlyImageFormats[] = {
    {L"unorm8x2", DXGI_FORMAT_R8G8_UNORM, 1, 2, true, true},
    {L"unorm16", DXGI_FORMAT_R16_UNORM, 2, 1, true, true},
    {L"unorm16x2", DXGI_FORMAT_R16G16_UNORM, 2, 2, true, true}};

struct SharedFormatInfo {
  const wchar_t *Name = nullptr;
  DXGI_FORMAT Format = DXGI_FORMAT_UNKNOWN;
};

constexpr SharedFormatInfo SharedStorageFormats[] = {
    {L"typeless8", DXGI_FORMAT_R8_TYPELESS},
    {L"typeless8x2", DXGI_FORMAT_R8G8_TYPELESS},
    {L"unorm8x2", DXGI_FORMAT_R8G8_UNORM},
    {L"typeless16", DXGI_FORMAT_R16_TYPELESS},
    {L"unorm16", DXGI_FORMAT_R16_UNORM},
    {L"typeless16x2", DXGI_FORMAT_R16G16_TYPELESS},
    {L"unorm16x2", DXGI_FORMAT_R16G16_UNORM},
    {L"typeless8x4", DXGI_FORMAT_R8G8B8A8_TYPELESS},
    {L"srgb8x4", DXGI_FORMAT_R8G8B8A8_UNORM_SRGB},
    {L"typeless16x4", DXGI_FORMAT_R16G16B16A16_TYPELESS},
    {L"typeless32x2", DXGI_FORMAT_R32G32_TYPELESS},
    {L"typeless32x4", DXGI_FORMAT_R32G32B32A32_TYPELESS},
    {L"bc1", DXGI_FORMAT_BC1_UNORM},
    {L"bc1-srgb", DXGI_FORMAT_BC1_UNORM_SRGB},
    {L"bc1-typeless", DXGI_FORMAT_BC1_TYPELESS},
    {L"bc2", DXGI_FORMAT_BC2_UNORM},
    {L"bc2-srgb", DXGI_FORMAT_BC2_UNORM_SRGB},
    {L"bc2-typeless", DXGI_FORMAT_BC2_TYPELESS},
    {L"bc3", DXGI_FORMAT_BC3_UNORM},
    {L"bc3-srgb", DXGI_FORMAT_BC3_UNORM_SRGB},
    {L"bc3-typeless", DXGI_FORMAT_BC3_TYPELESS},
    {L"bc4", DXGI_FORMAT_BC4_UNORM},
    {L"bc4-snorm", DXGI_FORMAT_BC4_SNORM},
    {L"bc4-typeless", DXGI_FORMAT_BC4_TYPELESS},
    {L"bc5", DXGI_FORMAT_BC5_UNORM},
    {L"bc5-snorm", DXGI_FORMAT_BC5_SNORM},
    {L"bc5-typeless", DXGI_FORMAT_BC5_TYPELESS},
    {L"bc6", DXGI_FORMAT_BC6H_UF16},
    {L"bc6-sfloat", DXGI_FORMAT_BC6H_SF16},
    {L"bc6-typeless", DXGI_FORMAT_BC6H_TYPELESS},
    {L"bc7", DXGI_FORMAT_BC7_UNORM},
    {L"bc7-srgb", DXGI_FORMAT_BC7_UNORM_SRGB},
    {L"bc7-typeless", DXGI_FORMAT_BC7_TYPELESS}};

bool isSharedBCFormat(DXGI_FORMAT Format) {
  return (Format >= DXGI_FORMAT_BC1_TYPELESS &&
          Format <= DXGI_FORMAT_BC5_SNORM) ||
         (Format >= DXGI_FORMAT_BC6H_TYPELESS &&
          Format <= DXGI_FORMAT_BC7_UNORM_SRGB);
}

HRESULT report(const char *Name, HRESULT Result) {
  std::printf("%s: 0x%08lx\n", Name, static_cast<unsigned long>(Result));
  std::fflush(stdout);
  return Result;
}

template <size_t Count>
HRESULT checkExports(HMODULE Module, const char *const (&Names)[Count]) {
  auto *Base = reinterpret_cast<unsigned char *>(Module);
  auto *DOS = reinterpret_cast<IMAGE_DOS_HEADER *>(Base);
  auto *PE = reinterpret_cast<IMAGE_NT_HEADERS *>(Base + DOS->e_lfanew);
  if (DOS->e_magic != IMAGE_DOS_SIGNATURE ||
      PE->Signature != IMAGE_NT_SIGNATURE)
    return report("Invalid owned module image", E_FAIL);
  DWORD Offset = PE->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT]
                     .VirtualAddress;
  if (!Offset)
    return report("Missing owned export directory", E_FAIL);
  auto *Exports = reinterpret_cast<IMAGE_EXPORT_DIRECTORY *>(Base + Offset);
  if (Exports->NumberOfNames != Count || Exports->NumberOfFunctions != Count ||
      GetProcAddress(Module, MAKEINTRESOURCEA(199)))
    return report("Owned export set mismatch", E_FAIL);
  for (auto *Name : Names) {
    FARPROC Address = GetProcAddress(Module, Name);
    MEMORY_BASIC_INFORMATION Memory{};
    if (!Address ||
        !VirtualQuery(reinterpret_cast<const void *>(Address), &Memory,
                      sizeof(Memory)) ||
        Memory.AllocationBase != Module) {
      std::fprintf(stderr, "Missing or forwarded owned export: %s\n", Name);
      return report("Owned export provenance mismatch", E_FAIL);
    }
  }
  return S_OK;
}

constexpr const char *WarpExports[] = {
    "FeMeBootstrapGetAudit",
    "FeMeBootstrapGetAuditCapacity",
    "FeMeBootstrapGetCallbackProbe",
    "FeMeBootstrapGetCalls",
    "FeMeBootstrapGetContractAudit",
    "FeMeBootstrapGetGpuVirtualAddressProbe",
    "FeMeBootstrapGetMonitoredFenceProbe",
    "FeMeBootstrapGetPagingQueueProbe",
    "FeMeBootstrapGetWarpContextProbe",
    "FeMeBootstrapGetWarpDeviceContextProbe",
    "FeMeBootstrapGetWarpPrivateAdapterInfoProbe",
    "FeMeWarpGetApplicationHeapAudit",
    "FeMeWarpGetCommandAudit",
    "FeMeWarpGetLastUnsupportedDDI",
    "FeMeWarpGetTableAudit",
    "OpenAdapter10",
    "OpenAdapter10_2",
    "OpenAdapter12"};

#ifdef FEME_BOOTSTRAP_WARP_COMPILER_SERVICE
constexpr const wchar_t *CompilerModuleName = L"feme_warp_runtime.dll";
#else
constexpr const wchar_t *CompilerModuleName = L"feme_warp_compiler.dll";
#endif

constexpr const char *CompilerExports[] = {
#ifdef FEME_BOOTSTRAP_WARP_COMPILER_SERVICE
    "FeMeWarpCompileShaderWorker",
    "FeMeWarpGetCompilerWorkerPath",
#else
    "?registerImplicitTypeID@FallbackTypeIDResolver@detail@mlir@@KA?AVTypeID@3@"
    "VStringRef@llvm@@@Z",
    "FeMeWarpCompileDXILProgram",
    "FeMeWarpCompileRawDXBC",
#endif
    "FeMeWarpCompilerRevision",
    "FeMeWarpPackUAVClear",
    "FeMeWarpResolveTexels",
    "FeMeWarpCreateComputePipeline",
    "FeMeWarpCreateComputePipelineWithFlags",
    "FeMeWarpCreateComputeDispatchWorkspace",
    "FeMeWarpCreateRayPipeline",
    "FeMeWarpCreateWorkGraph",
    "FeMeWarpGetComputeBindingRequirement",
    "FeMeWarpGetGraphicsBindingRequirement",
    "FeMeWarpGetWorkGraphMemory",
    "FeMeWarpValidateComputeRootBufferAddress",
    "FeMeWarpValidateGraphicsRootBufferAddress",
#ifndef FEME_BOOTSTRAP_WARP_COMPILER_SERVICE
    "FeMeWarpValidateComputeRootSignature",
#endif
    "FeMeWarpValidateNormalizedComputeRoot",
    "FeMeWarpCreateVertexPipeline",
    "FeMeWarpCreateGraphicsPipeline",
    "FeMeWarpDestroyCompiledShader",
    "FeMeWarpDestroyComputePipeline",
    "FeMeWarpDestroyComputeDispatchWorkspace",
    "FeMeWarpDestroyGraphicsPipeline",
    "FeMeWarpDestroyVertexPipeline",
    "FeMeWarpDispatchCompute",
    "FeMeWarpDispatchComputeWithWorkspace",
    "FeMeWarpDrawGraphics",
    "FeMeWarpRetainCompiledShader",
    "FeMeWarpRetainComputePipeline",
    "FeMeWarpRetainGraphicsPipeline",
    "FeMeWarpRTBuild",
    "FeMeWarpRTCopy",
    "FeMeWarpRTDeserialize",
    "FeMeWarpRTGetBlobInfo",
    "FeMeWarpRTGetPrebuildInfo",
    "FeMeWarpRTSerialize",
    "FeMeWarpRTTraceRay",
    "FeMeWarpRTVisualize",
#ifndef FEME_BOOTSTRAP_WARP_COMPILER_SERVICE
    "__jit_debug_descriptor",
    "__jit_debug_register_code",
#endif
};

#ifdef FEME_WARP_COEXIST
struct CoexistState {
  HMODULE DXCModule = nullptr;
  HMODULE VulkanModule = nullptr;
  ComPtr<IDxcCompiler3> Compiler;
  ComPtr<IDxcBlob> Shader;
  VkInstance Instance = VK_NULL_HANDLE;
  VkPhysicalDevice PhysicalDevice = VK_NULL_HANDLE;
  PFN_vkDestroyInstance DestroyInstance = nullptr;
  PFN_vkGetPhysicalDeviceProperties GetProperties = nullptr;

  ~CoexistState() { close(); }

  HRESULT compile() {
    constexpr char Source[] = "[numthreads(1,1,1)] void main() {}";
    DxcBuffer Buffer{Source, sizeof(Source) - 1, DXC_CP_UTF8};
    const wchar_t *Args[] = {L"-T", L"cs_6_0", L"-E", L"main"};
    ComPtr<IDxcResult> Output;
    HRESULT Result = report("Compile coexistence DXIL",
                            Compiler->Compile(&Buffer, Args, ARRAYSIZE(Args),
                                              nullptr, IID_PPV_ARGS(&Output)));
    if (FAILED(Result))
      return Result;
    HRESULT Status = E_FAIL;
    Result = Output->GetStatus(&Status);
    if (FAILED(Result))
      return report("Get DXC compilation status", Result);
    if (FAILED(Status)) {
      ComPtr<IDxcBlobUtf8> Errors;
      if (SUCCEEDED(Output->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&Errors),
                                      nullptr)) &&
          Errors)
        std::fprintf(stderr, "%s\n", Errors->GetStringPointer());
      return report("DXC coexistence compilation failed", Status);
    }
    Shader.Reset();
    Result = report(
        "Get coexistence DXIL",
        Output->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&Shader), nullptr));
    return SUCCEEDED(Result) && (!Shader || !Shader->GetBufferSize())
               ? report("Missing coexistence DXIL", E_FAIL)
               : Result;
  }

  HRESULT query() {
    VkPhysicalDeviceProperties Properties{};
    GetProperties(PhysicalDevice, &Properties);
    if (std::strcmp(Properties.deviceName, "FeMe CPU Vulkan Device"))
      return report("Coexistence Vulkan identity mismatch", E_FAIL);
    std::printf("Coexisting Vulkan device: %s\n", Properties.deviceName);
    return S_OK;
  }

  HRESULT initialize(const wchar_t *DXCPath, const wchar_t *VulkanPath) {
    constexpr DWORD Flags =
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32;
    DXCModule = LoadLibraryExW(DXCPath, nullptr, Flags);
    if (!DXCModule)
      return report("Load coexistence DXC", HRESULT_FROM_WIN32(GetLastError()));
    auto CreateCompiler = reinterpret_cast<DxcCreateInstanceProc>(
        GetProcAddress(DXCModule, "DxcCreateInstance"));
    if (!CreateCompiler)
      return report("Missing DXC factory", E_FAIL);
    HRESULT Result =
        report("Create coexistence DXC",
               CreateCompiler(CLSID_DxcCompiler, IID_PPV_ARGS(&Compiler)));
    if (FAILED(Result))
      return Result;
    Result = compile();
    if (FAILED(Result))
      return Result;
    VulkanModule = LoadLibraryExW(VulkanPath, nullptr, Flags);
    if (!VulkanModule)
      return report("Load coexistence Vulkan ICD",
                    HRESULT_FROM_WIN32(GetLastError()));
    auto GetProc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        GetProcAddress(VulkanModule, "vkGetInstanceProcAddr"));
    if (!GetProc)
      return report("Missing Vulkan ICD entry", E_FAIL);
    auto CreateInstance = reinterpret_cast<PFN_vkCreateInstance>(
        GetProc(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!CreateInstance)
      return report("Missing Vulkan instance entry", E_FAIL);
    VkApplicationInfo Application{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    Application.apiVersion = VK_API_VERSION_1_0;
    VkInstanceCreateInfo Create{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    Create.pApplicationInfo = &Application;
    VkResult VulkanResult = CreateInstance(&Create, nullptr, &Instance);
    if (VulkanResult != VK_SUCCESS) {
      std::fprintf(stderr, "Coexistence Vulkan instance result: %d\n",
                   VulkanResult);
      return report("Create coexistence Vulkan instance", E_FAIL);
    }
    DestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(
        GetProc(Instance, "vkDestroyInstance"));
    GetProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
        GetProc(Instance, "vkGetPhysicalDeviceProperties"));
    auto Enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(
        GetProc(Instance, "vkEnumeratePhysicalDevices"));
    if (!DestroyInstance || !GetProperties || !Enumerate)
      return report("Missing coexistence Vulkan functions", E_FAIL);
    uint32_t Count = 1;
    VulkanResult = Enumerate(Instance, &Count, &PhysicalDevice);
    if (VulkanResult != VK_SUCCESS || Count != 1 || !PhysicalDevice) {
      std::fprintf(stderr,
                   "Coexistence Vulkan enumeration: result=%d count=%u\n",
                   VulkanResult, Count);
      return report("Enumerate coexistence Vulkan device", E_FAIL);
    }
    return query();
  }

  HRESULT close() {
    HRESULT Result = S_OK;
    if (Instance) {
      if (DestroyInstance)
        DestroyInstance(Instance, nullptr);
      else
        Result = report("Missing coexistence Vulkan teardown", E_FAIL);
      Instance = VK_NULL_HANDLE;
    }
    Shader.Reset();
    Compiler.Reset();
    for (auto *Module : {&DXCModule, &VulkanModule}) {
      if (*Module && !FreeLibrary(*Module))
        Result = report("Close coexistence module",
                        HRESULT_FROM_WIN32(GetLastError()));
      *Module = nullptr;
    }
    return Result;
  }
};
#endif

HRESULT queryWavePolicy(ID3D12Device *Device) {
#ifdef FEME_WARP_PROFILE_VERSION
  std::printf("Internal capability inventory: version=%u; product FL=none\n",
              static_cast<unsigned>(FEME_WARP_PROFILE_VERSION));
#endif
  D3D12_FEATURE_DATA_D3D12_OPTIONS1 Options{};
  HRESULT Result =
      report("Query owned wave policy",
             Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &Options,
                                         sizeof(Options)));
  if (FAILED(Result))
    return Result;
  std::printf("Owned wave policy: min=%u max=%u total=%u ops=%u\n",
              Options.WaveLaneCountMin, Options.WaveLaneCountMax,
              Options.TotalLaneCount, Options.WaveOps);
  // Like the installed stock binary: four-lane waves, four lanes per logical
  // processor in total.
  UINT Total = 4 * GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
  return Options.WaveLaneCountMin == 4 && Options.WaveLaneCountMax == 4 &&
                 Options.TotalLaneCount == Total && Options.WaveOps
             ? S_OK
             : report("Owned wave policy mismatch", E_FAIL);
}

HRESULT waitFence(ID3D12Fence *Fence, UINT64 Value);
HRESULT waitQueue(ID3D12CommandQueue *Queue, ID3D12Fence *Fence, UINT64 Value);

HRESULT exerciseBudgetedResidency(ID3D12Device *Device, IDXGIAdapter1 *Adapter,
                                  ID3D12Pageable **Objects) {
  ComPtr<ID3D12Device3> ResidentDevice;
  HRESULT Result =
      report("Query device residency interface",
             Device->QueryInterface(IID_PPV_ARGS(&ResidentDevice)));
  if (FAILED(Result))
    return Result;
  D3D12_RESIDENCY_PRIORITY Priority = D3D12_RESIDENCY_PRIORITY_HIGH;
  Result = report("Set buffer residency priority",
                  ResidentDevice->SetResidencyPriority(1, Objects, &Priority));
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12Fence> Fence;
  Result = report(
      "Create residency fence",
      Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Fence)));
  if (FAILED(Result))
    return Result;
  ComPtr<IDXGIAdapter3> BudgetAdapter;
  Result = report("Query adapter budget interface",
                  Adapter->QueryInterface(IID_PPV_ARGS(&BudgetAdapter)));
  if (FAILED(Result))
    return Result;
  auto QueryBudget = [&](DXGI_QUERY_VIDEO_MEMORY_INFO &Info) {
    return report("Query adapter local memory budget",
                  BudgetAdapter->QueryVideoMemoryInfo(
                      0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &Info));
  };
  DXGI_QUERY_VIDEO_MEMORY_INFO Budget{};
  Result = QueryBudget(Budget);
  if (FAILED(Result))
    return Result;
  const UINT64 Original = Budget.CurrentReservation;
  constexpr UINT64 Step = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
  std::printf(
      "Local memory usage=%llu budget=%llu reservation=%llu available=%llu\n",
      Budget.CurrentUsage, Budget.Budget, Original,
      Budget.AvailableForReservation);
  if (!Budget.Budget || Budget.AvailableForReservation < Original ||
      Budget.AvailableForReservation - Original < Step)
    return report("Insufficient local budget for bounded reservation", E_FAIL);
  auto SetReservation = [&](UINT64 Bytes) {
    return report("Set local memory reservation",
                  BudgetAdapter->SetVideoMemoryReservation(
                      0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, Bytes));
  };
  Result = SetReservation(Original + Step);
  if (FAILED(Result))
    return Result;
  Result = [&]() -> HRESULT {
    HRESULT Status = QueryBudget(Budget);
    if (FAILED(Status))
      return Status;
    if (Budget.CurrentReservation != Original + Step)
      return report("Local memory reservation did not take effect", E_FAIL);
    Status = report(
        "Enqueue budgeted residency",
        ResidentDevice->EnqueueMakeResident(
            D3D12_RESIDENCY_FLAG_DENY_OVERBUDGET, 1, Objects, Fence.Get(), 1));
    if (FAILED(Status))
      return Status;
    Status = waitFence(Fence.Get(), 1);
    if (FAILED(Status))
      return Status;
    return Fence->GetCompletedValue() == 1
               ? S_OK
               : report("Budgeted residency fence value mismatch", E_FAIL);
  }();
  HRESULT Restored = SetReservation(Original);
  if (SUCCEEDED(Restored))
    Restored = QueryBudget(Budget);
  if (SUCCEEDED(Restored) && Budget.CurrentReservation != Original)
    Restored = report("Local memory reservation was not restored", E_FAIL);
  return FAILED(Result) ? Result : Restored;
}

HRESULT exerciseBuffer(ID3D12Device *Device,
                       IDXGIAdapter1 *ResidencyAdapter = nullptr) {
  D3D12_HEAP_PROPERTIES Heap{};
  Heap.Type = D3D12_HEAP_TYPE_UPLOAD;
  Heap.CreationNodeMask = 1;
  Heap.VisibleNodeMask = 1;
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Desc.Width = 4097;
  Desc.Height = 1;
  Desc.DepthOrArraySize = 1;
  Desc.MipLevels = 1;
  Desc.SampleDesc.Count = 1;
  Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ComPtr<ID3D12Resource> Buffer;
  HRESULT Result =
      report("CreateCommittedResource(upload)",
             Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Desc,
                                             D3D12_RESOURCE_STATE_GENERIC_READ,
                                             nullptr, IID_PPV_ARGS(&Buffer)));
  if (FAILED(Result))
    return Result;
  void *Memory = nullptr;
  D3D12_RANGE NoRead{0, 0};
  Result = report("Map(upload)", Buffer->Map(0, &NoRead, &Memory));
  if (FAILED(Result))
    return Result;
  if (!Memory) {
    Buffer->Unmap(0, &NoRead);
    return report("Missing mapped buffer", E_FAIL);
  }
  std::memset(Memory, 0x5a, static_cast<SIZE_T>(Desc.Width));
  D3D12_RANGE Written{0, static_cast<SIZE_T>(Desc.Width)};
  Buffer->Unmap(0, &Written);
  const auto Address = Buffer->GetGPUVirtualAddress();
  auto CheckContents = [&]() -> HRESULT {
    void *Mapped = nullptr;
    HRESULT Status = report("Remap(upload)", Buffer->Map(0, &Written, &Mapped));
    if (FAILED(Status))
      return Status;
    bool Retained = Mapped != nullptr;
    if (Mapped)
      for (SIZE_T I = 0; I < Desc.Width; ++I)
        Retained &= static_cast<const unsigned char *>(Mapped)[I] == 0x5a;
    Buffer->Unmap(0, &NoRead);
    if (!Retained || !Address || Buffer->GetGPUVirtualAddress() != Address)
      return report("Buffer data/VA mismatch", E_FAIL);
    return S_OK;
  };
  if (!ResidencyAdapter) {
    Result = CheckContents();
    if (FAILED(Result))
      return Result;
  }
  ID3D12Pageable *Objects[] = {Buffer.Get()};
  Result = report("Evict(buffer)", Device->Evict(1, Objects));
  if (FAILED(Result))
    return Result;
  Result =
      ResidencyAdapter
          ? exerciseBudgetedResidency(Device, ResidencyAdapter, Objects)
          : report("MakeResident(buffer)", Device->MakeResident(1, Objects));
  if (FAILED(Result))
    return Result;
  if (ResidencyAdapter) {
    Result = CheckContents();
    if (FAILED(Result))
      return Result;
  }
  return report("GetDeviceRemovedReason", Device->GetDeviceRemovedReason());
}

HRESULT exerciseSharedBuffer(
    ID3D12Device *Device, bool Open, bool Placed, bool Quota,
    UINT &QuotaImportCount,
    const std::function<HRESULT(std::vector<ComPtr<ID3D12Resource>> &)> &Probe =
        {}) {
  QuotaImportCount = 0;
  constexpr UINT Bytes = 4097, PayloadBytes = 193, SourceOffset = 19,
                 DestinationOffset = 33;
  constexpr UINT64 Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
  D3D12_HEAP_PROPERTIES Heap{};
  Heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  Heap.CreationNodeMask = Heap.VisibleNodeMask = 1;
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  const UINT64 SharedBytes = Quota ? 4 * 1024 * 1024 : Bytes;
  Desc.Width = SharedBytes;
  Desc.Height = Desc.DepthOrArraySize = Desc.MipLevels = 1;
  Desc.SampleDesc.Count = 1;
  Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ComPtr<ID3D12Heap> SharedHeap, ImportedHeap;
  ComPtr<ID3D12Resource> Buffer, Opened, Upload, Readback;
  auto CreatePlaced = [&](ID3D12Heap *Backing,
                          ComPtr<ID3D12Resource> &Resource) {
    return report("Place buffer at a nonzero shared-heap offset",
                  Device->CreatePlacedResource(
                      Backing, Alignment, &Desc, D3D12_RESOURCE_STATE_COMMON,
                      nullptr, IID_PPV_ARGS(&Resource)));
  };
  HRESULT Result;
  if (Placed) {
    D3D12_HEAP_DESC HeapDesc{};
    HeapDesc.SizeInBytes = 3 * Alignment;
    HeapDesc.Alignment = Alignment;
    HeapDesc.Properties = Heap;
    HeapDesc.Flags =
        D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    Result = report("Create shared heap",
                    Device->CreateHeap(&HeapDesc, IID_PPV_ARGS(&SharedHeap)));
    if (SUCCEEDED(Result))
      Result = CreatePlaced(SharedHeap.Get(), Buffer);
  } else
    Result = report(
        "Create shared buffer",
        Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_SHARED, &Desc,
                                        D3D12_RESOURCE_STATE_COMMON, nullptr,
                                        IID_PPV_ARGS(&Buffer)));
  if (FAILED(Result))
    return Result;
  Result = Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Desc,
                                           D3D12_RESOURCE_STATE_COMMON, nullptr,
                                           IID_PPV_ARGS(&Opened));
  if (FAILED(Result))
    return report("Create unrelated buffer for sharing control", Result);
  HANDLE NonShared = nullptr;
  Result = report("Reject export of unshared buffer",
                  Device->CreateSharedHandle(Opened.Get(), nullptr, GENERIC_ALL,
                                             nullptr, &NonShared));
  if (NonShared && !CloseHandle(NonShared))
    return report("Close unexpected unshared handle",
                  HRESULT_FROM_WIN32(GetLastError()));
  if (SUCCEEDED(Result) || NonShared ||
      Device->GetDeviceRemovedReason() != S_OK)
    return report("Unexpected unshared export result", E_FAIL);
  Opened.Reset();
  Desc.Width = Bytes;
  Heap.Type = D3D12_HEAP_TYPE_UPLOAD;
  Result = Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Desc,
                                           D3D12_RESOURCE_STATE_GENERIC_READ,
                                           nullptr, IID_PPV_ARGS(&Upload));
  Heap.Type = D3D12_HEAP_TYPE_READBACK;
  if (SUCCEEDED(Result))
    Result = Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Desc,
                                             D3D12_RESOURCE_STATE_COPY_DEST,
                                             nullptr, IID_PPV_ARGS(&Readback));
  if (FAILED(Result))
    return report("Create shared-buffer staging resources", Result);
  const D3D12_RANGE None{0, 0}, Full{0, Bytes};
  void *Data = nullptr;
  auto Pattern = [](UINT I) { return static_cast<unsigned char>(31 * I + 5); };
  for (auto *Staging : {Upload.Get(), Readback.Get()}) {
    Result = Staging->Map(0, &None, &Data);
    if (FAILED(Result))
      return report("Map shared-buffer staging resource", Result);
    if (!Data) {
      Staging->Unmap(0, &None);
      return report("Missing shared-buffer staging memory", E_FAIL);
    }
    std::memset(Data, 0xad, Bytes);
    if (Staging == Upload.Get())
      for (UINT I = 0; I < PayloadBytes; ++I)
        static_cast<unsigned char *>(Data)[I] = Pattern(I);
    Staging->Unmap(0, &Full);
  }
  ComPtr<ID3D12CommandQueue> Queue;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  ComPtr<ID3D12Fence> Fence;
  D3D12_COMMAND_QUEUE_DESC QueueDesc{};
  QueueDesc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
  Result = Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandAllocator(QueueDesc.Type,
                                            IID_PPV_ARGS(&Allocator));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandList(0, QueueDesc.Type, Allocator.Get(),
                                       nullptr, IID_PPV_ARGS(&List));
  if (SUCCEEDED(Result))
    Result =
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Fence));
  if (FAILED(Result))
    return report("Create shared-buffer copy objects", Result);
  List->CopyBufferRegion(Buffer.Get(), SourceOffset, Upload.Get(), 0,
                         PayloadBytes);
  auto Submit = [&](UINT64 Value) -> HRESULT {
    HRESULT Status = List->Close();
    if (FAILED(Status))
      return report("Close shared-buffer copy list", Status);
    ID3D12CommandList *Commands[] = {List.Get()};
    Queue->ExecuteCommandLists(1, Commands);
    Status = waitQueue(Queue.Get(), Fence.Get(), Value);
    return FAILED(Status) ? Status : Device->GetDeviceRemovedReason();
  };
  Result = Submit(1);
  if (FAILED(Result))
    return Result;
  HANDLE Shared = nullptr;
  ID3D12DeviceChild *Exported = Buffer.Get();
  if (Placed)
    Exported = SharedHeap.Get();
  Result = report("Export shared allocation",
                  Device->CreateSharedHandle(Exported, nullptr, GENERIC_ALL,
                                             nullptr, &Shared));
  if (FAILED(Result))
    return Result;
  if (!Shared)
    return report("Missing exported shared buffer handle", E_FAIL);
  std::vector<ComPtr<ID3D12Resource>> QuotaImports;
  if (Quota) {
    auto Fill = [&]() -> HRESULT {
      for (UINT I = 0; I < 512; ++I) {
        ComPtr<ID3D12Resource> Candidate;
        HRESULT Created =
            Device->OpenSharedHandle(Shared, IID_PPV_ARGS(&Candidate));
        if (Created == E_OUTOFMEMORY && !Candidate) {
          if (QuotaImports.size() < 2 ||
              Device->GetDeviceRemovedReason() != S_OK)
            return report("Shared quota denial lacked healthy retained imports",
                          E_FAIL);
          auto Count = QuotaImports.size();
          QuotaImportCount = static_cast<UINT>(Count);
          QuotaImports.pop_back();
          Created = Device->OpenSharedHandle(Shared, IID_PPV_ARGS(&Opened));
          if (Created != S_OK || !Opened ||
              Device->GetDeviceRemovedReason() != S_OK)
            return report("Shared quota slot retirement did not recover",
                          FAILED(Created) ? Created : E_FAIL);
          std::printf("Shared quota alias admission imports=%zu "
                      "clean-denial=1 slot-recovery=1\n",
                      Count);
          return S_OK;
        }
        if (Created != S_OK || !Candidate ||
            Candidate->GetDesc().Width != SharedBytes ||
            Candidate.Get() == Buffer.Get() ||
            (!QuotaImports.empty() &&
             Candidate.Get() == QuotaImports.front().Get()))
          return report("Unexpected shared quota import result",
                        FAILED(Created) ? Created : E_UNEXPECTED);
        QuotaImports.push_back(std::move(Candidate));
      }
      return report("Shared quota import bound reached without denial", E_FAIL);
    };
    Result = Fill();
    if (SUCCEEDED(Result) && Probe)
      Result = Probe(QuotaImports);
  } else if (Placed)
    Result =
        report("Open shared heap",
               Device->OpenSharedHandle(Shared, IID_PPV_ARGS(&ImportedHeap)));
  else if (Open)
    Result = report("Open shared buffer",
                    Device->OpenSharedHandle(Shared, IID_PPV_ARGS(&Opened)));
  HRESULT Reason =
      report("Shared buffer device status", Device->GetDeviceRemovedReason());
  if (!CloseHandle(Shared))
    return report("Close shared buffer handle",
                  HRESULT_FROM_WIN32(GetLastError()));
  if (FAILED(Result))
    return Result;
  if (FAILED(Reason))
    return Reason;
  if (Open) {
    Buffer.Reset();
    SharedHeap.Reset();
    if (Placed) {
      if (!ImportedHeap || ImportedHeap->GetDesc().SizeInBytes != 3 * Alignment)
        return report("Invalid opened shared heap", E_FAIL);
      Result = CreatePlaced(ImportedHeap.Get(), Opened);
      if (FAILED(Result))
        return Result;
    }
    if (!Opened || Opened->GetDesc().Width != SharedBytes ||
        !Opened->GetGPUVirtualAddress())
      return report("Invalid opened shared buffer", E_FAIL);
  }
  Result = Allocator->Reset();
  if (SUCCEEDED(Result))
    Result = List->Reset(Allocator.Get(), nullptr);
  if (FAILED(Result))
    return report("Reset shared-buffer copy list", Result);
  List->CopyBufferRegion(Readback.Get(), DestinationOffset,
                         Open ? Opened.Get() : Buffer.Get(), SourceOffset,
                         PayloadBytes);
  Result = Submit(2);
  if (FAILED(Result))
    return Result;
  Result = Readback->Map(0, &Full, &Data);
  if (FAILED(Result))
    return report("Map shared-buffer readback", Result);
  bool Valid = Data != nullptr;
  for (UINT I = 0; Valid && I < Bytes; ++I) {
    unsigned char Expected =
        I >= DestinationOffset && I < DestinationOffset + PayloadBytes
            ? Pattern(I - DestinationOffset)
            : 0xad;
    Valid = static_cast<const unsigned char *>(Data)[I] == Expected;
  }
  Readback->Unmap(0, &None);
  if (!Valid)
    return report("Shared buffer data or guard changed", E_FAIL);
  if (Open && !Quota) {
    // Stock WARP maps imported shares as custom write-back heaps.
    Result = report("Map imported shared buffer", Opened->Map(0, &Full, &Data));
    if (FAILED(Result))
      return Result;
    Valid = Data != nullptr;
    for (UINT I = 0; Valid && I < PayloadBytes; ++I)
      Valid = static_cast<const unsigned char *>(Data)[SourceOffset + I] ==
              Pattern(I);
    Opened->Unmap(0, &None);
    if (!Valid || Device->GetDeviceRemovedReason() != S_OK)
      return report("Mapped imported shared buffer data", E_FAIL);
  }
  if (Quota) {
    QuotaImports.clear();
    Opened.Reset();
    List.Reset();
    Allocator.Reset();
    Queue.Reset();
    Heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    Desc.Width = SharedBytes;
    Result = Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Desc,
                                             D3D12_RESOURCE_STATE_COMMON,
                                             nullptr, IID_PPV_ARGS(&Buffer));
    if (Result != S_OK || !Buffer || Device->GetDeviceRemovedReason() != S_OK)
      return report("Shared quota backing retirement did not recover",
                    FAILED(Result) ? Result : E_FAIL);
    std::printf("Shared quota alias payload=%u guards=%u fence=1 healthy=1 "
                "retirement-recovery=1: PASS\n",
                PayloadBytes, Bytes - PayloadBytes);
  }
  return S_OK;
}

#ifdef FEME_BOOTSTRAP_WARP_COMPILER_SERVICE
HRESULT exerciseServiceCompilerAdmission(ID3D12Device *Device) {
  constexpr char Code[] = "[numthreads(1,1,1)] void main() {}";
  ComPtr<ID3DBlob> Shader, RootBlob, Errors;
  HRESULT Result =
      report("Compile service quota input",
             D3DCompile(Code, sizeof(Code) - 1, "service-quota", nullptr,
                        nullptr, "main", "cs_5_0", 0, 0, &Shader, &Errors));
  if (FAILED(Result))
    return Result;
  D3D12_ROOT_SIGNATURE_DESC RootDesc{};
  Result =
      report("Serialize service quota root",
             D3D12SerializeRootSignature(
                 &RootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &RootBlob, &Errors));
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12RootSignature> Root;
  Result = report("Create service quota root",
                  Device->CreateRootSignature(0, RootBlob->GetBufferPointer(),
                                              RootBlob->GetBufferSize(),
                                              IID_PPV_ARGS(&Root)));
  if (FAILED(Result))
    return Result;
  D3D12_COMPUTE_PIPELINE_STATE_DESC Desc{};
  Desc.pRootSignature = Root.Get();
  Desc.CS = {Shader->GetBufferPointer(), Shader->GetBufferSize()};
  // Coarse shared imports leave less than one coarse import of headroom, which
  // a worker launch can fit. Fine owners then close the remaining headroom.
  D3D12_HEAP_PROPERTIES FineHeap{};
  FineHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
  FineHeap.CreationNodeMask = FineHeap.VisibleNodeMask = 1;
  D3D12_RESOURCE_DESC SmallDesc{};
  SmallDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  SmallDesc.Width = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
  SmallDesc.Height = SmallDesc.DepthOrArraySize = SmallDesc.MipLevels = 1;
  SmallDesc.SampleDesc.Count = 1;
  SmallDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ComPtr<ID3D12Resource> Small;
  Result =
      report("Create fine service quota backing",
             Device->CreateCommittedResource(
                 &FineHeap, D3D12_HEAP_FLAG_SHARED, &SmallDesc,
                 D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&Small)));
  if (FAILED(Result))
    return Result;
  HANDLE Shared = nullptr;
  Result = report("Export fine service quota backing",
                  Device->CreateSharedHandle(Small.Get(), nullptr, GENERIC_ALL,
                                             nullptr, &Shared));
  if (FAILED(Result))
    return Result;
  bool Closed = true;
  auto Close = [&](void *Handle) {
    if (!CloseHandle(Handle)) {
      Closed = false;
      report("Close fine service quota handle",
             HRESULT_FROM_WIN32(GetLastError()));
    }
  };
  std::unique_ptr<void, decltype(Close)> SharedOwner(Shared, Close);
  std::vector<ComPtr<ID3D12Resource>> Fine;
  auto AddFineOwner = [&]() -> HRESULT {
    ComPtr<ID3D12Resource> Imported;
    HRESULT Created =
        report("Import fine service quota owner",
               Device->OpenSharedHandle(Shared, IID_PPV_ARGS(&Imported)));
    if (FAILED(Created))
      return Created;
    Fine.push_back(std::move(Imported));
    return S_OK;
  };
  auto Probe = [&](std::vector<ComPtr<ID3D12Resource>> &Owners) -> HRESULT {
    ComPtr<ID3D12PipelineState> Pipeline;
    auto Attempt = [&](const char *Label) -> HRESULT {
      Pipeline.Reset();
      HRESULT Created = report(Label, Device->CreateComputePipelineState(
                                          &Desc, IID_PPV_ARGS(&Pipeline)));
      if (Device->GetDeviceRemovedReason() != S_OK)
        return report("Service compiler quota removed the device", E_FAIL);
      if ((Created == S_OK && Pipeline) ||
          (Created == E_OUTOFMEMORY && !Pipeline))
        return Created;
      return report("Unexpected service compiler quota result",
                    FAILED(Created) ? Created : E_UNEXPECTED);
    };
    HRESULT Status = S_OK;
    for (unsigned I = 0; I < 256; ++I) {
      Status = Attempt("Probe service compiler quota toward shared limit");
      if (Status != S_OK)
        break;
      Pipeline.Reset();
      Status = AddFineOwner();
      if (Status == E_OUTOFMEMORY)
        Status = Attempt("Probe service compiler quota at import limit");
      if (FAILED(Status))
        break;
    }
    if (Status != E_OUTOFMEMORY ||
        Attempt("Service compiler quota at shared limit") != E_OUTOFMEMORY ||
        Owners.empty())
      return report("Service compiler quota lacked initial denial", E_FAIL);
    auto InitialFine = Fine.size();
    ID3D12Pageable *Pageable = Owners.front().Get();
    Status = report("Evict service quota owner", Device->Evict(1, &Pageable));
    if (FAILED(Status))
      return Status;
    if (Attempt("Service compiler quota after eviction") != E_OUTOFMEMORY)
      return report("Eviction incorrectly credited service compiler quota",
                    E_FAIL);
    Status = report("Remake service quota owner resident",
                    Device->MakeResident(1, &Pageable));
    if (FAILED(Status))
      return Status;
    if (Attempt("Service compiler quota after residency") != E_OUTOFMEMORY)
      return report("Residency incorrectly credited service compiler quota",
                    E_FAIL);
    unsigned Denials = 3;
    auto Before = Owners.size();
    for (;;) {
      if (Owners.size() <= 1)
        return report("Service compiler quota lacked bounded recovery", E_FAIL);
      Owners.pop_back();
      Status = Attempt("Probe service compiler quota after owner retirement");
      if (Status == S_OK)
        break;
      if (Status != E_OUTOFMEMORY)
        return Status;
      ++Denials;
    }
    Pipeline.Reset();
    for (unsigned I = 0; I < 128; ++I) {
      Status = AddFineOwner();
      if (FAILED(Status))
        return Status;
      Status = Attempt("Probe service compiler quota at fine shared limit");
      if (Status == E_OUTOFMEMORY)
        break;
      if (FAILED(Status))
        return Status;
    }
    if (Status != E_OUTOFMEMORY || Fine.empty())
      return report("Service compiler quota lacked fine denial", E_FAIL);
    auto FirstDenied = Fine.size();
    for (unsigned I = 0; I < 8; ++I) {
      Status = AddFineOwner();
      if (FAILED(Status))
        return Status;
      if (Attempt("Probe service compiler with additional fine owner") !=
          E_OUTOFMEMORY)
        return report("Service compiler quota lost clean fine denial", E_FAIL);
    }
    Fine.resize(FirstDenied);
    Fine.pop_back();
    if (Attempt("Recover service compiler after fine owner retirement") != S_OK)
      return report("Service compiler quota lacked fine recovery", E_FAIL);
    Pipeline.Reset();
    std::vector<ComPtr<ID3D12QueryHeap>> Queries;
    auto SetQueries = [&](size_t Count) -> HRESULT {
      while (Queries.size() > Count)
        Queries.pop_back();
      while (Queries.size() < Count) {
        D3D12_QUERY_HEAP_DESC QueryDesc{};
        QueryDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        QueryDesc.Count = QueryDesc.NodeMask = 1;
        ComPtr<ID3D12QueryHeap> Query;
        HRESULT Created =
            report("Create fine service quota metadata owner",
                   Device->CreateQueryHeap(&QueryDesc, IID_PPV_ARGS(&Query)));
        if (FAILED(Created))
          return Created;
        Queries.push_back(std::move(Query));
      }
      return S_OK;
    };
    size_t Low = 0, High = 1024;
    Status = SetQueries(High);
    if (FAILED(Status))
      return Status;
    if (Attempt("Service compiler quota at metadata limit") != E_OUTOFMEMORY)
      return report("Service compiler quota lacked metadata denial", E_FAIL);
    while (High - Low > 1) {
      size_t Middle = Low + (High - Low) / 2;
      Status = SetQueries(Middle);
      if (FAILED(Status))
        return Status;
      Status = Attempt("Probe service compiler metadata quota boundary");
      if (Status == S_OK)
        Low = Middle;
      else if (Status == E_OUTOFMEMORY)
        High = Middle;
      else
        return Status;
    }
    Status = SetQueries(High);
    if (FAILED(Status))
      return Status;
    if (Attempt("Service compiler quota with last metadata owner") !=
        E_OUTOFMEMORY)
      return report("Service compiler quota lacked final metadata denial",
                    E_FAIL);
    Queries.pop_back();
    if (Queries.size() != Low ||
        Attempt("Recover service compiler after one metadata owner retires") !=
            S_OK)
      return report("Service compiler quota lacked metadata recovery", E_FAIL);
    Pipeline.Reset();
    // A whole metadata owner is coarser than the final adoption reservations,
    // so the boundary above lands on whichever one spans it as object layouts
    // change. Replace one owner with a variable-count query heap to find the
    // boundary to one query slot, then walk it down through the adoption tail
    // (shared-ownership control block, shader wrapper and owner) one slot at a
    // time; every step must deny cleanly. The admitted compile's headroom
    // bounds the slot ruler.
    UINT SlotBytes = 0;
    Status = measureQuerySlotBytes(Device, SlotBytes);
    if (FAILED(Status))
      return Status;
    if (Queries.empty())
      return report("Service compiler quota lacked a trim metadata owner",
                    E_FAIL);
    Queries.pop_back();
    ComPtr<ID3D12QueryHeap> Trim;
    auto TrimAttempt = [&](UINT Count, const char *Label) -> HRESULT {
      Trim.Reset();
      D3D12_QUERY_HEAP_DESC QueryDesc{};
      QueryDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
      QueryDesc.Count = Count;
      QueryDesc.NodeMask = 1;
      HRESULT Created =
          report("Create service quota trim owner",
                 Device->CreateQueryHeap(&QueryDesc, IID_PPV_ARGS(&Trim)));
      if (FAILED(Created))
        return Created == E_OUTOFMEMORY ? E_FAIL : Created;
      return Attempt(Label);
    };
    UINT TrimAdmitted = 1, TrimDenied = 2;
    if (TrimAttempt(TrimAdmitted, "Probe service compiler trim quota") != S_OK)
      return report("Service compiler trim owner lacked admission", E_FAIL);
    for (;;) {
      Status = TrimAttempt(TrimDenied, "Probe service compiler trim quota");
      if (Status == E_OUTOFMEMORY)
        break;
      if (Status != S_OK || TrimDenied >= (1u << 16))
        return report("Service compiler trim quota lacked denial",
                      FAILED(Status) ? Status : E_FAIL);
      TrimAdmitted = TrimDenied;
      TrimDenied *= 2;
    }
    while (TrimDenied - TrimAdmitted > 1) {
      UINT Middle = TrimAdmitted + (TrimDenied - TrimAdmitted) / 2;
      Status = TrimAttempt(Middle, "Probe service compiler trim boundary");
      if (Status == S_OK)
        TrimAdmitted = Middle;
      else if (Status == E_OUTOFMEMORY)
        TrimDenied = Middle;
      else
        return Status;
    }
    constexpr UINT AdoptionTailBytes = 512;
    UINT TailSteps = (AdoptionTailBytes + SlotBytes - 1) / SlotBytes;
    for (UINT Step = 0; Step < TailSteps; ++Step)
      if (TrimAttempt(TrimDenied + Step,
                      "Probe service compiler adoption tail") != E_OUTOFMEMORY)
        return report("Service compiler adoption tail lacked clean denial",
                      E_FAIL);
    if (TrimAttempt(TrimAdmitted,
                    "Recover service compiler after adoption tail") != S_OK)
      return report("Service compiler quota lacked adoption tail recovery",
                    E_FAIL);
    Trim.Reset();
    std::printf("Service compiler adoption tail slot-bytes=%u admitted=%u "
                "denied-steps=%u: PASS\n",
                SlotBytes, TrimAdmitted, TailSteps);
    SharedOwner.reset();
    if (!Closed)
      return E_FAIL;
    std::printf("Service compiler fine quota shared=%zu metadata-denied=%zu "
                "metadata-recovered=%zu one-owner-recovery=1: PASS\n",
                Fine.size(), High, Low);
    // Retire the fine calibration owners so the queue worker stack fits.
    Queries.clear();
    Fine.clear();
    D3D12_COMMAND_QUEUE_DESC QueueDesc{};
    ComPtr<ID3D12CommandQueue> Queue;
    ComPtr<ID3D12CommandAllocator> Allocator;
    ComPtr<ID3D12GraphicsCommandList> List;
    ComPtr<ID3D12Fence> Fence;
    Status = Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue));
    if (SUCCEEDED(Status))
      Status = Device->CreateCommandAllocator(QueueDesc.Type,
                                              IID_PPV_ARGS(&Allocator));
    if (SUCCEEDED(Status))
      Status = Device->CreateCommandList(0, QueueDesc.Type, Allocator.Get(),
                                         Pipeline.Get(), IID_PPV_ARGS(&List));
    if (SUCCEEDED(Status))
      Status =
          Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Fence));
    if (FAILED(Status))
      return report("Create recovered service quota dispatch", Status);
    List->SetComputeRootSignature(Root.Get());
    List->Dispatch(1, 1, 1);
    Status = report("Close recovered service quota dispatch", List->Close());
    if (FAILED(Status))
      return Status;
    ID3D12CommandList *Submit = List.Get();
    Queue->ExecuteCommandLists(1, &Submit);
    Status = report("Recovered service quota dispatch fence",
                    waitQueue(Queue.Get(), Fence.Get(), 1));
    if (FAILED(Status))
      return Status;
    if (Device->GetDeviceRemovedReason() != S_OK ||
        GetModuleHandleW(L"feme_warp_compiler.dll"))
      return report("Recovered service quota health or compiler isolation",
                    E_FAIL);
    std::printf("Service compiler quota initial-fine=%zu recovery denials=%u "
                "retired=%zu dispatch=1 fence=1 healthy=1 compiler-free=1: "
                "PASS\n",
                InitialFine, Denials, Before - Owners.size());
    return S_OK;
  };
  UINT Imports = 0;
  return exerciseSharedBuffer(Device, true, false, true, Imports, Probe);
}
#endif

struct SharedTextureHandleCloser {
  void operator()(void *Handle) const {
    if (!CloseHandle(Handle))
      report("Close shared-texture process handle",
             HRESULT_FROM_WIN32(GetLastError()));
  }
};

using SharedTextureHandle = std::unique_ptr<void, SharedTextureHandleCloser>;

HRESULT closeSharedTextureHandle(SharedTextureHandle &Handle) {
  if (!CloseHandle(Handle.get()))
    return report("Close shared texture handle",
                  HRESULT_FROM_WIN32(GetLastError()));
  Handle.release();
  return S_OK;
}

struct SharedTextureProcess {
  bool Child = false;
  bool ReferenceConsumer = false;
  const wchar_t *Shape = nullptr;
  std::wstring Name;
  SharedTextureHandle Imported, Released, Process;
  bool ProcessWaited = false;

  ~SharedTextureProcess() {
    if (Process && !ProcessWaited) {
      if (Released && !SetEvent(Released.get()))
        report("Release shared-texture child during cleanup",
               HRESULT_FROM_WIN32(GetLastError()));
      finish();
    }
  }

  HRESULT initialize() {
    if (Child) {
      Imported.reset(
          OpenEventW(EVENT_MODIFY_STATE, FALSE, (Name + L"-imported").c_str()));
      if (Imported)
        Released.reset(
            OpenEventW(SYNCHRONIZE, FALSE, (Name + L"-released").c_str()));
    } else {
      wchar_t Suffix[80];
      swprintf_s(Suffix, L"Local\\FeMeWarpTexture-%lu-%llu",
                 GetCurrentProcessId(), GetTickCount64());
      Name = Suffix;
      Imported.reset(
          CreateEventW(nullptr, TRUE, FALSE, (Name + L"-imported").c_str()));
      if (Imported)
        Released.reset(
            CreateEventW(nullptr, TRUE, FALSE, (Name + L"-released").c_str()));
    }
    return Imported && Released
               ? S_OK
               : report("Create/open shared-texture process events",
                        HRESULT_FROM_WIN32(GetLastError()));
  }

  HRESULT start() {
    wchar_t Path[32768];
    DWORD Length = GetModuleFileNameW(nullptr, Path, ARRAYSIZE(Path));
    if (!Length || Length >= ARRAYSIZE(Path))
      return report("Locate shared-texture child executable",
                    HRESULT_FROM_WIN32(Length ? ERROR_INSUFFICIENT_BUFFER
                                              : GetLastError()));
    std::wstring Command = L"\"" + std::wstring(Path, Length) + L"\" --" +
                           (ReferenceConsumer ? L"reference-" : L"") +
                           L"shared-texture-process " + Shape + L" \"" + Name +
                           L"\"";
    STARTUPINFOW Startup{};
    Startup.cb = sizeof(Startup);
    PROCESS_INFORMATION Info{};
    if (!CreateProcessW(Path, Command.data(), nullptr, nullptr, FALSE, 0,
                        nullptr, nullptr, &Startup, &Info))
      return report("Launch shared-texture consumer",
                    HRESULT_FROM_WIN32(GetLastError()));
    Process.reset(Info.hProcess);
    SharedTextureHandle Thread(Info.hThread);
    HANDLE Waits[] = {Imported.get(), Process.get()};
    DWORD Wait = WaitForMultipleObjects(ARRAYSIZE(Waits), Waits, FALSE, 30000);
    return Wait == WAIT_OBJECT_0
               ? S_OK
               : report("Wait for shared-texture import",
                        Wait == WAIT_FAILED ? HRESULT_FROM_WIN32(GetLastError())
                        : Wait == WAIT_TIMEOUT
                            ? HRESULT_FROM_WIN32(ERROR_TIMEOUT)
                            : E_FAIL);
  }

  HRESULT waitForExporterRelease() {
    if (!SetEvent(Imported.get()))
      return report("Signal shared-texture import",
                    HRESULT_FROM_WIN32(GetLastError()));
    DWORD Wait = WaitForSingleObject(Released.get(), 30000);
    return Wait == WAIT_OBJECT_0
               ? S_OK
               : report("Wait for shared-texture exporter release",
                        HRESULT_FROM_WIN32(Wait == WAIT_FAILED
                                               ? GetLastError()
                                               : ERROR_TIMEOUT));
  }

  HRESULT finish() {
    DWORD Wait = WaitForSingleObject(Process.get(), 30000);
    if (Wait != WAIT_OBJECT_0)
      return report("Wait for shared-texture consumer exit",
                    HRESULT_FROM_WIN32(Wait == WAIT_FAILED ? GetLastError()
                                                           : ERROR_TIMEOUT));
    ProcessWaited = true;
    DWORD Exit = 0;
    if (!GetExitCodeProcess(Process.get(), &Exit))
      return report("Get shared-texture consumer result",
                    HRESULT_FROM_WIN32(GetLastError()));
    return report("Separate-process texture consumer",
                  Exit == 0 ? S_OK : E_FAIL);
  }
};

SharedFormatInfo sharedTextureFormatInfo(const wchar_t *Shape) {
  SharedFormatInfo Result;
  size_t PrefixLength = 0;
  auto Find = [&](const auto &Formats) {
    for (const auto &Format : Formats) {
      auto Length = std::wcslen(Format.Name);
      if (Length > PrefixLength &&
          std::wcsncmp(Shape, Format.Name, Length) == 0 &&
          Shape[Length] == L'-') {
        Result = {Format.Name, Format.Format};
        PrefixLength = Length;
      }
    }
  };
  Find(TypedImageFormats);
  Find(SharedStorageFormats);
  return Result;
}

const wchar_t *sharedTextureShape(const wchar_t *Shape) {
  if (auto Format = sharedTextureFormatInfo(Shape); Format.Name)
    return Shape + std::wcslen(Format.Name) + 1;
  for (auto *Prefix : {L"float-", L"sint-", L"typeless-"}) {
    auto Length = std::wcslen(Prefix);
    if (std::wcsncmp(Shape, Prefix, Length) == 0)
      return Shape + Length;
  }
  return Shape;
}

DXGI_FORMAT sharedTextureFormat(const wchar_t *Shape) {
  if (auto Format = sharedTextureFormatInfo(Shape); Format.Name)
    return Format.Format;
  if (std::wcsncmp(Shape, L"float-", 6) == 0)
    return DXGI_FORMAT_R32_FLOAT;
  if (std::wcsncmp(Shape, L"sint-", 5) == 0)
    return DXGI_FORMAT_R32_SINT;
  if (std::wcsncmp(Shape, L"typeless-", 9) == 0)
    return DXGI_FORMAT_R32_TYPELESS;
  if (std::wcsncmp(Shape, L"nv12", 4) == 0)
    return DXGI_FORMAT_NV12;
  if (std::wcsncmp(Shape, L"p010", 4) == 0)
    return DXGI_FORMAT_P010;
  if (std::wcsncmp(Shape, L"p016", 4) == 0)
    return DXGI_FORMAT_P016;
  if (std::wcsncmp(Shape, L"rgba8", 5) == 0)
    return DXGI_FORMAT_R8G8B8A8_UNORM;
  if (std::wcsncmp(Shape, L"r8-", 3) == 0)
    return DXGI_FORMAT_R8_UNORM;
  if (std::wcsncmp(Shape, L"d32s8", 5) == 0)
    return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
  if (std::wcsncmp(Shape, L"d24s8", 5) == 0)
    return DXGI_FORMAT_D24_UNORM_S8_UINT;
  if (std::wcsncmp(Shape, L"d32", 3) == 0)
    return DXGI_FORMAT_D32_FLOAT;
  if (std::wcsncmp(Shape, L"d16", 3) == 0)
    return DXGI_FORMAT_D16_UNORM;
  if (std::wcscmp(Shape, L"bc1") == 0)
    return DXGI_FORMAT_BC1_UNORM;
  return DXGI_FORMAT_R32_UINT;
}

// Stock-exported render-target/depth-stencil shares, optionally mipmapped,
// arrayed, or both.
bool isSharedBindShape(const wchar_t *Shape) {
  for (auto *Prefix : {L"rgba8-rt", L"r8-rt", L"d32-ds", L"d16-ds", L"d24s8-ds",
                       L"d32s8-ds"}) {
    auto Length = std::wcslen(Prefix);
    if (std::wcsncmp(Shape, Prefix, Length) == 0)
      return !Shape[Length] || std::wcscmp(Shape + Length, L"-mips") == 0 ||
             std::wcscmp(Shape + Length, L"-array") == 0 ||
             std::wcscmp(Shape + Length, L"-mips-array") == 0;
  }
  return false;
}

// Stock-exported RGBA8 textures with a non-default layout.
D3D12_TEXTURE_LAYOUT sharedLayoutVariant(const wchar_t *Shape) {
  if (!Shape)
    return D3D12_TEXTURE_LAYOUT_UNKNOWN;
  if (std::wcscmp(Shape, L"rgba8-xadapter") == 0)
    return D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  if (std::wcscmp(Shape, L"rgba8-64kb-undefined") == 0)
    return D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
  if (std::wcscmp(Shape, L"rgba8-64kb-standard") == 0)
    return D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE;
  return D3D12_TEXTURE_LAYOUT_UNKNOWN;
}

HRESULT exerciseSharedTexture(ID3D12Device *Device, DXGI_FORMAT Format,
                              bool OneD, const wchar_t *Shape = nullptr,
                              SharedTextureProcess *Process = nullptr,
                              bool ReadExporter = false,
                              bool RenderTarget = false) {
  constexpr UINT Bytes = 16384;
  bool ExtendedTyped = Shape && sharedTextureShape(Shape) != Shape;
  const D3D12_TEXTURE_LAYOUT LayoutVariant = sharedLayoutVariant(Shape);
  if (Shape)
    Shape = sharedTextureShape(Shape);
  bool Planar = Format == DXGI_FORMAT_NV12 || Format == DXGI_FORMAT_P010 ||
                Format == DXGI_FORMAT_P016;
  bool Compressed = isSharedBCFormat(Format);
  // Stock WARP interleaves both depth-stencil planes in one texel.
  bool Interleaved = Format == DXGI_FORMAT_D24_UNORM_S8_UINT ||
                     Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
  D3D12_HEAP_PROPERTIES Heap{};
  Heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  Heap.CreationNodeMask = Heap.VisibleNodeMask = 1;
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = OneD ? D3D12_RESOURCE_DIMENSION_TEXTURE1D
                        : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  Desc.Width = Planar || Compressed ? 8 : 7;
  Desc.Height = OneD ? 1 : Planar ? 6 : Compressed ? 8 : 5;
  Desc.DepthOrArraySize = Desc.MipLevels = 1;
  Desc.Format = Format;
  Desc.SampleDesc.Count = 1;
  // Stock WARP exports render-target and depth-stencil permission in the
  // allocation bind flags.
  if (RenderTarget)
    Desc.Flags = Format == DXGI_FORMAT_D32_FLOAT ||
                         Format == DXGI_FORMAT_D16_UNORM || Interleaved
                     ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL
                     : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  if (Shape) {
    if (std::wcscmp(Shape, L"mips") == 0 ||
        (RenderTarget && std::wcsstr(Shape, L"-mips")))
      Desc.MipLevels = 2;
    if (std::wcscmp(Shape, L"volume") == 0) {
      Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
      Desc.DepthOrArraySize = 4;
    } else if (std::wcsstr(Shape, L"array")) {
      Desc.DepthOrArraySize = 2;
    }
  }
  if (ExtendedTyped) {
    Desc.Width = Compressed ? 12 : 11;
    Desc.Height = OneD ? 1 : Compressed ? 8 : 7;
    Desc.MipLevels = 4;
    Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    if (std::wcscmp(Shape, L"volume") == 0)
      Desc.DepthOrArraySize = 5;
    else if (std::wcsstr(Shape, L"array"))
      Desc.DepthOrArraySize = 3;
  }
  D3D12_HEAP_FLAGS HeapFlags = D3D12_HEAP_FLAG_SHARED;
  Desc.Layout = LayoutVariant;
  if (LayoutVariant == D3D12_TEXTURE_LAYOUT_ROW_MAJOR) {
    Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
    HeapFlags |= D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER;
  }
  const UINT Subresources =
      (Planar || Interleaved ? 2 : 1) * Desc.MipLevels *
      (Desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
           ? 1
           : Desc.DepthOrArraySize);
  ComPtr<ID3D12Resource> Texture, Imported, Upload, Readback;
  HRESULT Result = S_OK;
  if (!Process || !Process->Child)
    Result = report("Create shared texture",
                    Device->CreateCommittedResource(
                        &Heap, HeapFlags, &Desc, D3D12_RESOURCE_STATE_COMMON,
                        nullptr, IID_PPV_ARGS(&Texture)));
  if (FAILED(Result))
    return Result;
  D3D12_RESOURCE_DESC Buffer{};
  Buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Buffer.Width = Bytes;
  Buffer.Height = Buffer.DepthOrArraySize = Buffer.MipLevels = 1;
  Buffer.SampleDesc.Count = 1;
  Buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  Heap.Type = D3D12_HEAP_TYPE_UPLOAD;
  Result = Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Buffer,
                                           D3D12_RESOURCE_STATE_GENERIC_READ,
                                           nullptr, IID_PPV_ARGS(&Upload));
  Heap.Type = D3D12_HEAP_TYPE_READBACK;
  if (SUCCEEDED(Result))
    Result = Device->CreateCommittedResource(
        &Heap, D3D12_HEAP_FLAG_NONE, &Buffer, D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, IID_PPV_ARGS(&Readback));
  if (FAILED(Result))
    return report("Create shared-texture staging resources", Result);
  std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> Footprints(Subresources);
  std::vector<UINT> Rows(Subresources);
  std::vector<UINT64> RowBytes(Subresources);
  UINT64 Total = 0;
  Device->GetCopyableFootprints(&Desc, 0, Subresources, 512, Footprints.data(),
                                Rows.data(), RowBytes.data(), &Total);
  if (Total > Bytes)
    return report("Oversized shared-texture footprints", E_FAIL);
  std::array<unsigned char, Bytes> Expected;
  Expected.fill(0xad);
  for (UINT I = 0; I < Subresources; ++I) {
    const auto &Footprint = Footprints[I];
    const UINT Pitch = Footprint.Footprint.RowPitch;
    std::printf("Shared subresource %u: pitch=%u rows=%u rowBytes=%llu "
                "depth=%u offset=%llu\n",
                I, Pitch, Rows[I], RowBytes[I], Footprint.Footprint.Depth,
                Footprint.Offset);
    if (!Rows[I] || !RowBytes[I] || Pitch < RowBytes[I] ||
        Pitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT ||
        Footprint.Offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT ||
        Footprint.Offset + UINT64(Footprint.Footprint.Depth) * Rows[I] * Pitch >
            Bytes)
      return report("Unexpected shared-texture footprint", E_FAIL);
    for (UINT Z = 0; Z < Footprint.Footprint.Depth; ++Z)
      for (UINT Y = 0; Y < Rows[I]; ++Y)
        for (UINT64 X = 0; X < RowBytes[I]; ++X)
          Expected[Footprint.Offset + (Z * Rows[I] + Y) * Pitch + X] =
              static_cast<unsigned char>(
                  // D24 depth reads back through R32 with X8 cleared, so
                  // upload zero there too.
                  Format == DXGI_FORMAT_D24_UNORM_S8_UINT &&
                          I < Subresources / 2 && X % 4 == 3
                      ? 0
                      : 71 * I + 43 * Z + 17 * Y + 13 * X + 3);
  }
  D3D12_RANGE None{0, 0}, Full{0, Bytes};
  void *Data = nullptr;
  Result = Upload->Map(0, &None, &Data);
  if (FAILED(Result))
    return report("Map shared-texture upload", Result);
  if (Data)
    std::memcpy(Data, Expected.data(), Bytes);
  Upload->Unmap(0, &Full);
  if (!Data)
    return report("Missing shared-texture upload memory", E_FAIL);
  auto CheckUpload = [&] {
    HRESULT Status = Upload->Map(0, &Full, &Data);
    if (FAILED(Status))
      return report("Map shared-texture upload for verification", Status);
    bool Valid = Data && std::memcmp(Data, Expected.data(), Bytes) == 0;
    Upload->Unmap(0, &None);
    return Valid
               ? S_OK
               : report("Shared-texture upload data or guard changed", E_FAIL);
  };
  ComPtr<ID3D12CommandQueue> Queue;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  ComPtr<ID3D12Fence> Fence;
  D3D12_COMMAND_QUEUE_DESC QueueDesc{};
  QueueDesc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
  Result = Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandAllocator(QueueDesc.Type,
                                            IID_PPV_ARGS(&Allocator));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandList(0, QueueDesc.Type, Allocator.Get(),
                                       nullptr, IID_PPV_ARGS(&List));
  if (SUCCEEDED(Result))
    Result =
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Fence));
  if (FAILED(Result))
    return report("Create shared-texture submission objects", Result);
  D3D12_TEXTURE_COPY_LOCATION Source{}, Destination{};
  Source.pResource = Upload.Get();
  Source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  Destination.pResource = Texture.Get();
  Destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  if (!Process || !Process->Child)
    for (UINT I = 0; I < Subresources; ++I) {
      Source.PlacedFootprint = Footprints[I];
      Destination.SubresourceIndex = I;
      List->CopyTextureRegion(&Destination, 0, 0, 0, &Source, nullptr);
    }
  auto Submit = [&](UINT64 Value) {
    HRESULT Status = List->Close();
    if (FAILED(Status))
      return report("Close shared-texture list", Status);
    ID3D12CommandList *Commands[] = {List.Get()};
    Queue->ExecuteCommandLists(1, Commands);
    return waitQueue(Queue.Get(), Fence.Get(), Value);
  };
  Result = Submit(1);
  if (FAILED(Result))
    return Result;
  if (Process) {
    Result = Process->initialize();
    if (FAILED(Result))
      return Result;
  }
  HANDLE SharedHandle = nullptr;
  if (Process && Process->Child)
    Result = report("Open named shared texture",
                    Device->OpenSharedHandleByName(Process->Name.c_str(),
                                                   GENERIC_ALL, &SharedHandle));
  else
    Result =
        report("Export shared texture",
               Device->CreateSharedHandle(
                   Texture.Get(), nullptr, GENERIC_ALL,
                   Process ? Process->Name.c_str() : nullptr, &SharedHandle));
  SharedTextureHandle Shared(SharedHandle);
  if (FAILED(Result))
    return Result;
  if (!Shared)
    return report("Missing shared texture handle", E_FAIL);
  if (Process && !Process->Child) {
    Result = Process->start();
    if (FAILED(Result))
      return Result;
    List.Reset();
    Allocator.Reset();
    Texture.Reset();
    Result = closeSharedTextureHandle(Shared);
    if (FAILED(Result))
      return Result;
    if (!SetEvent(Process->Released.get()))
      return report("Signal shared-texture exporter release",
                    HRESULT_FROM_WIN32(GetLastError()));
    Result = Process->finish();
    if (SUCCEEDED(Result))
      Result = CheckUpload();
    return FAILED(Result) ? Result : Device->GetDeviceRemovedReason();
  }
  Result =
      report("Import shared texture",
             Device->OpenSharedHandle(Shared.get(), IID_PPV_ARGS(&Imported)));
  if (FAILED(Result))
    return Result;
  Result = closeSharedTextureHandle(Shared);
  if (FAILED(Result))
    return Result;
  if (!ReadExporter)
    Texture.Reset();
  if (!Imported || Imported->GetDesc().Dimension != Desc.Dimension ||
      Imported->GetDesc().Width != Desc.Width ||
      Imported->GetDesc().Height != Desc.Height ||
      Imported->GetDesc().DepthOrArraySize != Desc.DepthOrArraySize ||
      Imported->GetDesc().MipLevels != Desc.MipLevels ||
      Imported->GetDesc().Format != Format)
    return report("Incorrect imported texture description", E_FAIL);
  if (!Planar && !Interleaved) {
    // Stock WARP maps imported 2D shares, so CPU subresource reads see the
    // uploaded texels through the driver's reported layout. The runtime
    // refuses some layouts with E_INVALIDARG on both drivers.
    HRESULT MapResult = Imported->Map(0, nullptr, nullptr);
    std::printf("Map imported shared texture: 0x%08lx\n", MapResult);
    if (FAILED(MapResult) && MapResult != E_INVALIDARG)
      return MapResult;
    bool Valid = Device->GetDeviceRemovedReason() == S_OK;
    if (SUCCEEDED(MapResult)) {
      std::vector<unsigned char> CPU(Bytes);
      for (UINT I = 0; Valid && I < Subresources; ++I) {
        const auto &Footprint = Footprints[I];
        const UINT Pitch = Footprint.Footprint.RowPitch;
        Result = Imported->ReadFromSubresource(CPU.data(), Pitch,
                                               Pitch * Rows[I], I, nullptr);
        Valid = SUCCEEDED(Result);
        for (UINT Z = 0; Valid && Z < Footprint.Footprint.Depth; ++Z)
          for (UINT Y = 0; Valid && Y < Rows[I]; ++Y)
            Valid = std::memcmp(CPU.data() + (Z * Rows[I] + Y) * Pitch,
                                Expected.data() + Footprint.Offset +
                                    (Z * Rows[I] + Y) * Pitch,
                                RowBytes[I]) == 0;
      }
      Imported->Unmap(0, nullptr);
      Valid = Valid && Device->GetDeviceRemovedReason() == S_OK;
    }
    if (!Valid)
      return report("Read imported shared texture on CPU",
                    FAILED(Result) ? Result : E_FAIL);
  }
  if (Process) {
    Result = Process->waitForExporterRelease();
    if (FAILED(Result))
      return Result;
  }
  Result = Allocator->Reset();
  if (SUCCEEDED(Result))
    Result = List->Reset(Allocator.Get(), nullptr);
  if (FAILED(Result))
    return report("Reset shared-texture readback list", Result);
  Source = {};
  Source.pResource = ReadExporter ? Texture.Get() : Imported.Get();
  Source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  Destination = {};
  Destination.pResource = Readback.Get();
  Destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  for (UINT I = 0; I < Subresources; ++I) {
    Source.SubresourceIndex = I;
    Destination.PlacedFootprint = Footprints[I];
    List->CopyTextureRegion(&Destination, 0, 0, 0, &Source, nullptr);
  }
  Result = List->Close();
  if (FAILED(Result))
    return report("Close imported texture readback", Result);
  for (UINT64 Value = 2; Value <= 3; ++Value) {
    Result = Readback->Map(0, &None, &Data);
    if (FAILED(Result))
      return report("Map shared-texture readback guards", Result);
    if (Data)
      std::memset(Data, 0xad, Bytes);
    Readback->Unmap(0, &Full);
    if (!Data)
      return report("Missing shared-texture readback memory", E_FAIL);
    ID3D12CommandList *Commands[] = {List.Get()};
    Queue->ExecuteCommandLists(1, Commands);
    Result = waitQueue(Queue.Get(), Fence.Get(), Value);
    if (FAILED(Result))
      return Result;
    Result = Readback->Map(0, &Full, &Data);
    if (FAILED(Result))
      return report("Map imported texture data", Result);
    bool Valid = Data && std::memcmp(Data, Expected.data(), Bytes) == 0;
    if (Data && !Valid) {
      const auto *Actual = static_cast<const unsigned char *>(Data);
      for (UINT Offset = 0; Offset < Bytes; ++Offset) {
        if (Actual[Offset] == Expected[Offset])
          continue;
        std::printf(
            "Imported texture mismatch: replay=%llu offset=%u expected=%02x "
            "actual=%02x\n",
            Value - 1, Offset, unsigned(Expected[Offset]),
            unsigned(Actual[Offset]));
        bool InFootprint = false;
        for (UINT I = 0; I < Subresources; ++I) {
          const auto &Footprint = Footprints[I];
          const UINT64 SliceBytes =
              UINT64(Rows[I]) * Footprint.Footprint.RowPitch;
          if (Offset < Footprint.Offset ||
              Offset - Footprint.Offset >=
                  SliceBytes * Footprint.Footprint.Depth)
            continue;
          const UINT64 Local = Offset - Footprint.Offset;
          const UINT64 X = Local % Footprint.Footprint.RowPitch;
          const UINT Layers =
              Desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
                  ? 1u
                  : Desc.DepthOrArraySize;
          std::printf("Imported texture byte: %s subresource=%u mip=%u "
                      "layer=%u plane=%u "
                      "row=%llu depth=%llu byte-in-row=%llu\n",
                      X < RowBytes[I] ? "payload" : "row-padding", I,
                      I % Desc.MipLevels, (I / Desc.MipLevels) % Layers,
                      I / (Desc.MipLevels * Layers),
                      Local % SliceBytes / Footprint.Footprint.RowPitch,
                      Local / SliceBytes, X);
          InFootprint = true;
          break;
        }
        if (!InFootprint)
          std::printf("Imported texture byte: outside-footprint guard\n");
        break;
      }
    }
    Readback->Unmap(0, &None);
    if (!Valid)
      return report("Imported texture data or guard changed", E_FAIL);
  }
  Result = CheckUpload();
  return FAILED(Result)
             ? Result
             : report(ReadExporter
                          ? "Shared texture source-copy oracle"
                          : "Shared texture lifetime and guarded replay",
                      Device->GetDeviceRemovedReason());
}

HRESULT exerciseSharedTextureLayout(ID3D12Device *Device, const wchar_t *Shape,
                                    bool ReadExporter = false) {
  return exerciseSharedTexture(
      Device, sharedTextureFormat(Shape),
      std::wcscmp(sharedTextureShape(Shape), L"1d-array") == 0, Shape, nullptr,
      ReadExporter);
}

HRESULT readOriginalShader(const wchar_t *Path,
                           std::vector<unsigned char> &Storage,
                           D3D12_SHADER_BYTECODE &Shader) {
  FILE *Input = nullptr;
  if (_wfopen_s(&Input, Path, L"rb") || !Input)
    return report("Open original DXC shader", E_FAIL);
  bool Valid = std::fseek(Input, 0, SEEK_END) == 0;
  long Size = Valid ? std::ftell(Input) : -1;
  Valid = Valid && Size > 0 && Size <= 32 * 1024 * 1024;
  if (Valid)
    Valid = std::fseek(Input, 0, SEEK_SET) == 0;
  if (Valid) {
    Storage.resize(static_cast<SIZE_T>(Size));
    Valid =
        std::fread(Storage.data(), 1, Storage.size(), Input) == Storage.size();
  }
  Valid &= std::fclose(Input) == 0;
  if (!Valid)
    return report("Read original DXC shader", E_FAIL);
  Shader = {Storage.data(), Storage.size()};
  return S_OK;
}

HRESULT createComputePipeline(ID3D12Device *Device, const char *Source,
                              SIZE_T SourceSize,
                              const D3D12_ROOT_SIGNATURE_DESC &RootDesc,
                              ComPtr<ID3D12RootSignature> &Root,
                              ComPtr<ID3D12PipelineState> &Pipeline,
                              const D3D12_SHADER_BYTECODE *DXIL = nullptr,
                              const char *LegacyProfile = "cs_5_0",
                              const D3D_SHADER_MACRO *Defines = nullptr,
                              UINT CompileFlags = 0) {
  ComPtr<ID3DBlob> Shader, Errors, RootBlob;
  HRESULT Result = S_OK;
  if (!DXIL) {
    Result = report("Compile application compute shader",
                    D3DCompile(Source, SourceSize, "FeMe command test", Defines,
                               nullptr, "main", LegacyProfile, CompileFlags, 0,
                               &Shader, &Errors));
    if (FAILED(Result)) {
      if (Errors)
        std::fprintf(stderr, "%.*s\n",
                     static_cast<int>(Errors->GetBufferSize()),
                     static_cast<const char *>(Errors->GetBufferPointer()));
      return Result;
    }
  } else if (!DXIL->pShaderBytecode || !DXIL->BytecodeLength) {
    return report("Missing original DXC shader", E_INVALIDARG);
  }
  Result =
      report("Serialize application root",
             D3D12SerializeRootSignature(
                 &RootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &RootBlob, &Errors));
  if (FAILED(Result))
    return Result;
  Result = report("Create application root",
                  Device->CreateRootSignature(0, RootBlob->GetBufferPointer(),
                                              RootBlob->GetBufferSize(),
                                              IID_PPV_ARGS(&Root)));
  if (FAILED(Result))
    return Result;
  D3D12_COMPUTE_PIPELINE_STATE_DESC PipelineDesc{};
  PipelineDesc.pRootSignature = Root.Get();
  PipelineDesc.CS = DXIL ? *DXIL
                         : D3D12_SHADER_BYTECODE{Shader->GetBufferPointer(),
                                                 Shader->GetBufferSize()};
  Result = report("Create application compute pipeline",
                  Device->CreateComputePipelineState(&PipelineDesc,
                                                     IID_PPV_ARGS(&Pipeline)));
  return Result;
}

HRESULT exerciseMultipleFenceEvents(ID3D12Device *Device,
                                    ID3D12CommandQueue *Queue, HANDLE Any) {
  ComPtr<ID3D12Device1> Device1;
  HRESULT Result = Device->QueryInterface(IID_PPV_ARGS(&Device1));
  if (FAILED(Result))
    return report("Query device for multiple fence completion", Result);
  ComPtr<ID3D12Fence> CPU, GPU;
  Result = Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&CPU));
  if (SUCCEEDED(Result))
    Result = Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&GPU));
  if (FAILED(Result))
    return report("Create multiple completion fences", Result);
  HANDLE All = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!All)
    return report("Create all-fence completion event",
                  HRESULT_FROM_WIN32(GetLastError()));
  const UINT64 Values[] = {3, 5};
  Result = [&]() -> HRESULT {
    ID3D12Fence *Fences[] = {CPU.Get(), GPU.Get()};
    HRESULT Status = Device1->SetEventOnMultipleFenceCompletion(
        Fences, Values, 2, D3D12_MULTIPLE_FENCE_WAIT_FLAG_ALL, All);
    if (SUCCEEDED(Status))
      Status = Device1->SetEventOnMultipleFenceCompletion(
          Fences, Values, 2, D3D12_MULTIPLE_FENCE_WAIT_FLAG_ANY, Any);
    if (FAILED(Status))
      return report("Arm multiple fence completion events", Status);
    if (WaitForSingleObject(Any, 0) != WAIT_TIMEOUT ||
        WaitForSingleObject(All, 0) != WAIT_TIMEOUT)
      return report("Unsignaled multiple fence wait completed", E_FAIL);
    Status = Queue->Signal(GPU.Get(), Values[1]);
    if (FAILED(Status))
      return report("Signal GPU member fence", Status);
    if (WaitForSingleObject(Any, 5000) != WAIT_OBJECT_0 ||
        WaitForSingleObject(All, 0) != WAIT_TIMEOUT ||
        CPU->GetCompletedValue() != 0 || GPU->GetCompletedValue() != Values[1])
      return report("ANY fence completion did not distinguish ALL", E_FAIL);
    Status = CPU->Signal(Values[0]);
    if (FAILED(Status))
      return report("Signal CPU member fence", Status);
    if (WaitForSingleObject(All, 5000) != WAIT_OBJECT_0 ||
        CPU->GetCompletedValue() != Values[0])
      return report("ALL fence completion did not observe both signals",
                    E_FAIL);
    return S_OK;
  }();
  if (FAILED(Result)) {
    report("Release CPU member fence", CPU->Signal(Values[0]));
    report("Release GPU member fence", GPU->Signal(Values[1]));
  }
  if (!CloseHandle(All))
    Result = report("Close all-fence completion event",
                    HRESULT_FROM_WIN32(GetLastError()));
  return Result;
}

HRESULT exerciseSharedFence(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                            HANDLE Event) {
  ComPtr<ID3D12Fence> Exported, Imported, Sibling;
  HRESULT Result =
      Device->CreateFence(7, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&Exported));
  if (FAILED(Result))
    return report("Create shared fence", Result);
  HANDLE Shared = nullptr;
  Result = Device->CreateSharedHandle(Exported.Get(), nullptr, GENERIC_ALL,
                                      nullptr, &Shared);
  if (FAILED(Result))
    return report("Export shared fence", Result);
  Result = Device->OpenSharedHandle(Shared, IID_PPV_ARGS(&Imported));
  if (SUCCEEDED(Result))
    Result = Device->OpenSharedHandle(Shared, IID_PPV_ARGS(&Sibling));
  if (!CloseHandle(Shared))
    return report("Close shared fence handle",
                  HRESULT_FROM_WIN32(GetLastError()));
  if (FAILED(Result))
    return report("Import shared fence", Result);
  Exported.Reset();
  if (Imported->GetCompletedValue() != 7 || Sibling->GetCompletedValue() != 7)
    return report("Shared fence did not retain its initial value", E_FAIL);
  Result = Sibling->SetEventOnCompletion(9, Event);
  if (FAILED(Result))
    return report("Arm shared fence completion", Result);
  Result = Queue->Wait(Imported.Get(), 8);
  if (FAILED(Result))
    return report("Queue wait on imported fence", Result);
  Result = Queue->Signal(Imported.Get(), 9);
  bool Held = WaitForSingleObject(Event, 100) == WAIT_TIMEOUT &&
              Sibling->GetCompletedValue() == 7;
  HRESULT Released = Sibling->Signal(8);
  if (FAILED(Result))
    return report("Signal imported fence from queue", Result);
  if (FAILED(Released))
    return report("Signal sibling import", Released);
  if (!Held || WaitForSingleObject(Event, 5000) != WAIT_OBJECT_0)
    return report("Shared fence queue wait or completion mismatch", E_FAIL);
  if (Imported->GetCompletedValue() != 9 || Sibling->GetCompletedValue() != 9)
    return report("Shared fence imports diverged", E_FAIL);

  ComPtr<ID3D12Fence> Gate, Progress;
  ComPtr<ID3D12CommandQueue> Consumer;
  D3D12_COMMAND_QUEUE_DESC Desc{};
  Desc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
  Result = Device->CreateCommandQueue(&Desc, IID_PPV_ARGS(&Consumer));
  if (SUCCEEDED(Result))
    Result = Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Gate));
  if (SUCCEEDED(Result))
    Result =
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Progress));
  if (FAILED(Result))
    return report("Create shared fence rewind controls", Result);

  Result = [&]() -> HRESULT {
    HRESULT Status = Queue->Wait(Gate.Get(), 1);
    if (SUCCEEDED(Status))
      Status = Queue->Signal(Imported.Get(), 10);
    if (SUCCEEDED(Status))
      Status = Sibling->Signal(0);
    if (FAILED(Status))
      return report("Hold the pending shared signal and rewind", Status);
    if (Imported->GetCompletedValue() != 0 || Sibling->GetCompletedValue() != 0)
      return report("Shared fence rewind was not visible", E_FAIL);
    Status = Progress->SetEventOnCompletion(1, Event);
    if (SUCCEEDED(Status))
      Status = Consumer->Wait(Sibling.Get(), 9);
    if (SUCCEEDED(Status))
      Status = Consumer->Signal(Progress.Get(), 1);
    if (FAILED(Status))
      return report("Enqueue shared fence wait after rewind", Status);
    if (WaitForSingleObject(Event, 100) != WAIT_TIMEOUT ||
        Progress->GetCompletedValue() != 0)
      return report("Rewound fence released a wait before the new signal",
                    E_FAIL);
    Status = Gate->Signal(1);
    if (FAILED(Status))
      return report("Release pending shared fence signal", Status);
    if (WaitForSingleObject(Event, 5000) != WAIT_OBJECT_0 ||
        Progress->GetCompletedValue() != 1 ||
        Imported->GetCompletedValue() != 10 ||
        Sibling->GetCompletedValue() != 10)
      return report("New shared fence signal did not release the consumer",
                    E_FAIL);
    return S_OK;
  }();
  if (FAILED(Result)) {
    report("Release shared fence rewind gate", Gate->Signal(1));
    report("Release shared fence consumer", Sibling->Signal(10));
  }
  return Result;
}

HRESULT exerciseFences(ID3D12Device *Device) {
  ComPtr<ID3D12Fence> Fence;
  ComPtr<ID3D12CommandQueue> Queue, Producer;
  HRESULT Result = report(
      "Create application fence",
      Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Fence)));
  if (FAILED(Result))
    return Result;
  D3D12_COMMAND_QUEUE_DESC QueueDesc{};
  QueueDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
  Result = report("Create fence command queue",
                  Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue)));
  if (FAILED(Result))
    return Result;
  HANDLE Event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!Event)
    return report("Create fence completion event",
                  HRESULT_FROM_WIN32(GetLastError()));
  bool PendingWait = false, PendingProducer = false;
  Result = [&]() -> HRESULT {
    if (Fence->GetCompletedValue() != 0)
      return report("Initial fence value mismatch", E_FAIL);
    HRESULT Status = report("Arm CPU fence completion",
                            Fence->SetEventOnCompletion(1, Event));
    if (FAILED(Status))
      return Status;
    if (WaitForSingleObject(Event, 0) != WAIT_TIMEOUT)
      return report("Unsignaled CPU fence completed", E_FAIL);
    Status = report("Signal CPU fence", Fence->Signal(1));
    if (FAILED(Status))
      return Status;
    if (WaitForSingleObject(Event, 5000) != WAIT_OBJECT_0 ||
        Fence->GetCompletedValue() != 1)
      return report("CPU fence completion mismatch", E_FAIL);
    Status = report("Decrease CPU fence value", Fence->Signal(0));
    if (FAILED(Status))
      return Status;
    if (Fence->GetCompletedValue() != 0)
      return report("Decreasing CPU fence value was lost", E_FAIL);
    Status = report("Queue future fence wait", Queue->Wait(Fence.Get(), 3));
    if (FAILED(Status))
      return Status;
    PendingWait = true;
    Status =
        report("Queue ordered fence signal", Queue->Signal(Fence.Get(), 4));
    if (FAILED(Status))
      return Status;
    Status = report("Arm queue fence completion",
                    Fence->SetEventOnCompletion(4, Event));
    if (FAILED(Status))
      return Status;
    if (WaitForSingleObject(Event, 100) != WAIT_TIMEOUT)
      return report("Queue signal bypassed future wait", E_FAIL);
    Status = report("Decrease pending-wait fence", Fence->Signal(0));
    if (FAILED(Status))
      return Status;
    if (WaitForSingleObject(Event, 100) != WAIT_TIMEOUT ||
        Fence->GetCompletedValue() != 0)
      return report("Decreasing signal bypassed future wait", E_FAIL);
    Status = report("Release future fence wait", Fence->Signal(3));
    if (FAILED(Status))
      return Status;
    PendingWait = false;
    if (WaitForSingleObject(Event, 5000) != WAIT_OBJECT_0 ||
        Fence->GetCompletedValue() != 4)
      return report("Kernel-ordered fence completion mismatch", E_FAIL);
    Status = exerciseMultipleFenceEvents(Device, Queue.Get(), Event);
    if (FAILED(Status))
      return Status;
    ComPtr<ID3D12Fence> Abandoned;
    Status =
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Abandoned));
    if (FAILED(Status))
      return report("Create fence for pending release", Status);
    if (!ResetEvent(Event))
      return report("Reset fence completion event",
                    HRESULT_FROM_WIN32(GetLastError()));
    Status = Abandoned->SetEventOnCompletion(UINT64_MAX, Event);
    if (FAILED(Status))
      return report("Arm released fence completion", Status);
    Status = Queue->Wait(Abandoned.Get(), UINT64_MAX);
    if (FAILED(Status))
      return report("Queue wait on fence to be released", Status);
    Status = Queue->Signal(Fence.Get(), 5);
    bool Held = WaitForSingleObject(Event, 100) == WAIT_TIMEOUT &&
                Fence->GetCompletedValue() == 4;
    Abandoned.Reset();
    if (FAILED(Status))
      return report("Signal after wait on released fence", Status);
    if (!Held || WaitForSingleObject(Event, 5000) != WAIT_OBJECT_0)
      return report("Release did not wake the pending CPU fence event", E_FAIL);
    Status = waitFence(Fence.Get(), 5);
    if (FAILED(Status))
      return Status;
    if (Fence->GetCompletedValue() != 5)
      return report("Release did not unblock the queue fence signal", E_FAIL);

    Status = Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Producer));
    if (SUCCEEDED(Status))
      Status = Device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                   IID_PPV_ARGS(&Abandoned));
    if (FAILED(Status))
      return report("Create pending signal objects", Status);
    Status = Producer->Wait(Fence.Get(), 7);
    if (FAILED(Status))
      return report("Hold the producer signal", Status);
    PendingProducer = true;
    Status = Producer->Signal(Abandoned.Get(), 1);
    if (SUCCEEDED(Status))
      Status = Producer->Signal(Fence.Get(), 8);
    if (SUCCEEDED(Status))
      Status = Abandoned->SetEventOnCompletion(UINT64_MAX, Event);
    if (SUCCEEDED(Status))
      Status = Queue->Wait(Abandoned.Get(), UINT64_MAX);
    if (SUCCEEDED(Status))
      Status = Queue->Signal(Fence.Get(), 6);
    if (FAILED(Status))
      return report("Queue pending signal and abandoned waits", Status);
    if (WaitForSingleObject(Event, 100) != WAIT_TIMEOUT ||
        Abandoned->GetCompletedValue() != 0 || Fence->GetCompletedValue() != 5)
      return report("Pending producer or abandoned wait completed early",
                    E_FAIL);
    Abandoned.Reset();
    if (WaitForSingleObject(Event, 5000) != WAIT_OBJECT_0)
      return report("Release with pending producer did not wake CPU wait",
                    E_FAIL);
    Status = waitFence(Fence.Get(), 6);
    if (FAILED(Status))
      return Status;
    if (Fence->GetCompletedValue() != 6)
      return report("Release changed the held producer's ordering", E_FAIL);
    Status = Fence->Signal(7);
    if (FAILED(Status))
      return report("Release producer after abandoned wait", Status);
    PendingProducer = false;
    Status = waitFence(Fence.Get(), 8);
    if (FAILED(Status))
      return Status;
    Status = exerciseSharedFence(Device, Queue.Get(), Event);
    if (FAILED(Status))
      return Status;
    std::printf(
        "Monitored fence lifecycle, future kernel wait and multiple "
        "completion events, release with pending wait and sharing PASS\n");
    return report("Fence removal status", Device->GetDeviceRemovedReason());
  }();
  if (PendingWait) {
    HRESULT Cleanup =
        report("Release failed fence test wait", Fence->Signal(3));
    if (FAILED(Cleanup))
      Result = Cleanup;
  }
  if (PendingProducer) {
    HRESULT Cleanup =
        report("Release failed producer fence wait", Fence->Signal(7));
    if (FAILED(Cleanup))
      Result = Cleanup;
  }
  if (!CloseHandle(Event))
    Result = report("Close fence completion event",
                    HRESULT_FROM_WIN32(GetLastError()));
  return Result;
}

HRESULT waitFence(ID3D12Fence *Fence, UINT64 Value) {
  HANDLE Event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!Event)
    return report("Create command completion event",
                  HRESULT_FROM_WIN32(GetLastError()));
  HRESULT Result = report("Arm command completion",
                          Fence->SetEventOnCompletion(Value, Event));
  if (SUCCEEDED(Result)) {
    DWORD Wait = WaitForSingleObject(Event, 10000);
    if (Wait != WAIT_OBJECT_0)
      Result = report("Wait command completion",
                      HRESULT_FROM_WIN32(Wait == WAIT_FAILED ? GetLastError()
                                                             : ERROR_TIMEOUT));
  }
  if (!CloseHandle(Event))
    Result = report("Close command completion event",
                    HRESULT_FROM_WIN32(GetLastError()));
  return Result;
}

HRESULT waitQueue(ID3D12CommandQueue *Queue, ID3D12Fence *Fence, UINT64 Value) {
  HRESULT Result =
      report("Signal command completion", Queue->Signal(Fence, Value));
  return FAILED(Result) ? Result : waitFence(Fence, Value);
}

HRESULT exerciseDuplicateSubmissions(ID3D12Device *Device) {
  constexpr UINT Bytes = 256, Guard = 64, ReadbackBytes = Bytes + 2 * Guard;
  constexpr char Source[] = R"(
RWByteAddressBuffer Output : register(u0);
cbuffer Constants : register(b0) { uint Tag; };
[numthreads(1, 1, 1)]
void main() {
  uint Index;
  Output.InterlockedAdd(0, 1, Index);
  Output.Store(16 + 4 * Index, Tag);
}
)";
  D3D12_ROOT_PARAMETER Parameters[2]{};
  Parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  Parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  Parameters[1].Constants.Num32BitValues = 1;
  D3D12_ROOT_SIGNATURE_DESC RootDesc{};
  RootDesc.NumParameters = 2;
  RootDesc.pParameters = Parameters;
  ComPtr<ID3D12RootSignature> Root;
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createComputePipeline(Device, Source, sizeof(Source) - 1,
                                         RootDesc, Root, Pipeline);
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12CommandQueue> Queue;
  D3D12_COMMAND_QUEUE_DESC QueueDesc{};
  Result = report("Create duplicate submission queue",
                  Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue)));
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12Fence> Gate, Completion;
  for (auto **Fence : {Gate.GetAddressOf(), Completion.GetAddressOf()}) {
    Result = report(
        "Create duplicate submission fence",
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(Fence)));
    if (FAILED(Result))
      return Result;
  }
  ComPtr<ID3D12Resource> Output, Upload, Readback;
  D3D12_RESOURCE_DESC Buffer{};
  Buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Buffer.Width = Bytes;
  Buffer.Height = 1;
  Buffer.DepthOrArraySize = Buffer.MipLevels = 1;
  Buffer.SampleDesc.Count = 1;
  Buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  D3D12_HEAP_PROPERTIES Heap{};
  Heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  Buffer.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  Result = report(
      "Create duplicate submission output",
      Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Buffer,
                                      D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                      IID_PPV_ARGS(&Output)));
  if (FAILED(Result))
    return Result;
  Heap.Type = D3D12_HEAP_TYPE_UPLOAD;
  Buffer.Flags = D3D12_RESOURCE_FLAG_NONE;
  Result = report(
      "Create duplicate submission upload",
      Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Buffer,
                                      D3D12_RESOURCE_STATE_GENERIC_READ,
                                      nullptr, IID_PPV_ARGS(&Upload)));
  if (FAILED(Result))
    return Result;
  Heap.Type = D3D12_HEAP_TYPE_READBACK;
  Buffer.Width = ReadbackBytes;
  Result = report(
      "Create duplicate submission readback",
      Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Buffer,
                                      D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                      IID_PPV_ARGS(&Readback)));
  if (FAILED(Result))
    return Result;
  unsigned char Initial[Bytes];
  std::memset(Initial, 0xa5, sizeof(Initial));
  std::memset(Initial, 0, sizeof(UINT));
  D3D12_RANGE None{};
  void *Mapped = nullptr;
  Result =
      report("Map duplicate submission upload", Upload->Map(0, &None, &Mapped));
  if (FAILED(Result))
    return Result;
  std::memcpy(Mapped, Initial, Bytes);
  Upload->Unmap(0, nullptr);
  Result = report("Map duplicate submission readback initialization",
                  Readback->Map(0, &None, &Mapped));
  if (FAILED(Result))
    return Result;
  std::memset(Mapped, 0xcd, ReadbackBytes);
  Readback->Unmap(0, nullptr);
  ComPtr<ID3D12CommandAllocator> Allocators[3];
  ComPtr<ID3D12GraphicsCommandList> Lists[3];
  for (UINT I = 0; I < 3; ++I) {
    Result =
        report("Create duplicate submission allocator",
               Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                              IID_PPV_ARGS(&Allocators[I])));
    if (SUCCEEDED(Result))
      Result =
          report("Create duplicate submission list",
                 Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                           Allocators[I].Get(), Pipeline.Get(),
                                           IID_PPV_ARGS(&Lists[I])));
    if (FAILED(Result))
      return Result;
  }
  D3D12_RESOURCE_BARRIER Transition{};
  Transition.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  Transition.Transition.pResource = Output.Get();
  Transition.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  Transition.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
  Transition.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
  Lists[2]->CopyBufferRegion(Output.Get(), 0, Upload.Get(), 0, Bytes);
  Lists[2]->ResourceBarrier(1, &Transition);
  Result =
      report("Close duplicate submission initialization", Lists[2]->Close());
  if (FAILED(Result))
    return Result;
  ID3D12CommandList *Initialize[] = {Lists[2].Get()};
  Queue->ExecuteCommandLists(1, Initialize);
  Result = waitQueue(Queue.Get(), Completion.Get(), 1);
  if (FAILED(Result))
    return Result;
  auto Record = [&](ID3D12GraphicsCommandList *List, UINT Tag) {
    List->SetComputeRootSignature(Root.Get());
    List->SetComputeRootUnorderedAccessView(0, Output->GetGPUVirtualAddress());
    List->SetComputeRoot32BitConstant(1, Tag, 0);
    List->Dispatch(1, 1, 1);
    D3D12_RESOURCE_BARRIER UAV{};
    UAV.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    UAV.UAV.pResource = Output.Get();
    List->ResourceBarrier(1, &UAV);
  };
  for (UINT I = 0; I < 2; ++I) {
    Record(Lists[I].Get(), I + 1);
    Result = report("Close duplicate submission recording", Lists[I]->Close());
    if (FAILED(Result))
      return Result;
  }
  ID3D12CommandList *Repeated[] = {Lists[0].Get(), Lists[1].Get()};
  Queue->ExecuteCommandLists(2, Repeated);
  Result = waitQueue(Queue.Get(), Completion.Get(), 2);
  if (FAILED(Result))
    return Result;
  Queue->ExecuteCommandLists(1, Repeated);
  Result = waitQueue(Queue.Get(), Completion.Get(), 3);
  if (FAILED(Result))
    return Result;
  Result = report("Hold duplicate submissions", Queue->Wait(Gate.Get(), 1));
  if (FAILED(Result))
    return Result;
  Queue->ExecuteCommandLists(1, Repeated);
  for (UINT Tag : {1u, 3u}) {
    Result = report("Reset pending duplicate recording",
                    Lists[0]->Reset(Allocators[0].Get(), Pipeline.Get()));
    if (SUCCEEDED(Result)) {
      Record(Lists[0].Get(), Tag);
      if (Tag == 3) {
        Transition.Transition.StateBefore =
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        Transition.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        Lists[0]->ResourceBarrier(1, &Transition);
        Lists[0]->CopyBufferRegion(Readback.Get(), Guard, Output.Get(), 0,
                                   Bytes);
      }
      Result =
          report("Close replacement duplicate recording", Lists[0]->Close());
    }
    if (FAILED(Result))
      break;
    Queue->ExecuteCommandLists(1, Repeated);
  }
  if (SUCCEEDED(Result))
    Result = report("Signal held duplicate completion",
                    Queue->Signal(Completion.Get(), 4));
  for (auto &List : Lists)
    List.Reset();
  if (SUCCEEDED(Result) && Completion->GetCompletedValue() != 3)
    Result = report("Duplicate submissions bypassed the gate", E_FAIL);
  if (SUCCEEDED(Result)) {
    Result =
        report("Map held duplicate readback", Readback->Map(0, &None, &Mapped));
    if (SUCCEEDED(Result)) {
      const auto *Data = static_cast<const unsigned char *>(Mapped);
      bool Untouched = true;
      for (UINT I = 0; I < ReadbackBytes; ++I)
        Untouched &= Data[I] == 0xcd;
      Readback->Unmap(0, &None);
      if (!Untouched)
        Result = report("Held duplicate readback changed", E_FAIL);
    }
  }
  HRESULT Cleanup =
      report("Release duplicate submission gate", Gate->Signal(1));
  if (SUCCEEDED(Cleanup))
    Cleanup = waitQueue(Queue.Get(), Completion.Get(), 5);
  if (FAILED(Cleanup))
    Result = Cleanup;
  if (FAILED(Result))
    return Result;
  unsigned char Expected[ReadbackBytes];
  std::memset(Expected, 0xcd, sizeof(Expected));
  std::memcpy(Expected + Guard, Initial, Bytes);
  constexpr UINT Count = 6, Tags[] = {1, 2, 1, 1, 1, 3};
  std::memcpy(Expected + Guard, &Count, sizeof(Count));
  std::memcpy(Expected + Guard + 16, Tags, sizeof(Tags));
  D3D12_RANGE ReadRange{0, ReadbackBytes};
  Result = report("Map completed duplicate readback",
                  Readback->Map(0, &ReadRange, &Mapped));
  if (FAILED(Result))
    return Result;
  bool Valid = std::memcmp(Mapped, Expected, ReadbackBytes) == 0;
  Readback->Unmap(0, &None);
  if (!Valid)
    return report("Duplicate count, order or readback guards changed", E_FAIL);
  Result = report("Map duplicate upload preservation",
                  Upload->Map(0, &None, &Mapped));
  if (FAILED(Result))
    return Result;
  Valid = std::memcmp(Mapped, Initial, Bytes) == 0;
  Upload->Unmap(0, &None);
  if (!Valid)
    return report("Duplicate submission upload changed", E_FAIL);
  Result = report("Duplicate submission removal reason",
                  Device->GetDeviceRemovedReason());
  if (SUCCEEDED(Result))
    std::puts("W2 duplicate submissions: count=6 trace=1,2,1,1,1,3 "
              "reset/list-release/guards PASS");
  return Result;
}

HRESULT exerciseCrossQueueFenceProgress(ID3D12Device *Device) {
  ComPtr<ID3D12Fence> Gate, HeldDone, CopyDone;
  for (auto **Fence : {Gate.GetAddressOf(), HeldDone.GetAddressOf(),
                       CopyDone.GetAddressOf()}) {
    HRESULT Result =
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(Fence));
    if (FAILED(Result))
      return report("Create cross-queue progress fence", Result);
  }
  ComPtr<ID3D12CommandQueue> Compute, Copy;
  D3D12_COMMAND_QUEUE_DESC Desc{};
  Desc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
  HRESULT Result = Device->CreateCommandQueue(&Desc, IID_PPV_ARGS(&Compute));
  Desc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandQueue(&Desc, IID_PPV_ARGS(&Copy));
  if (FAILED(Result))
    return report("Create cross-queue progress queues", Result);
  constexpr UINT Bytes = 256, Payload = 127;
  D3D12_HEAP_PROPERTIES Heap{};
  Heap.CreationNodeMask = Heap.VisibleNodeMask = 1;
  D3D12_RESOURCE_DESC Buffer{};
  Buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Buffer.Width = Bytes;
  Buffer.Height = Buffer.DepthOrArraySize = Buffer.MipLevels = 1;
  Buffer.SampleDesc.Count = 1;
  Buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ComPtr<ID3D12Resource> Upload, Readback[2];
  ComPtr<ID3D12CommandAllocator> Allocators[2];
  ComPtr<ID3D12GraphicsCommandList> Lists[2];
  auto CreateBuffer = [&](D3D12_HEAP_TYPE Type, D3D12_RESOURCE_STATES State,
                          ID3D12Resource **Resource) {
    Heap.Type = Type;
    return Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Buffer,
                                           State, nullptr,
                                           IID_PPV_ARGS(Resource));
  };
  Result =
      CreateBuffer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ,
                   Upload.GetAddressOf());
  for (auto &Output : Readback)
    if (SUCCEEDED(Result))
      Result =
          CreateBuffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
                       Output.GetAddressOf());
  if (FAILED(Result))
    return report("Create cross-queue progress buffers", Result);

  auto Pattern = [](UINT Byte) {
    return static_cast<unsigned char>(Byte * 31);
  };
  D3D12_RANGE None{0, 0}, Full{0, Bytes};
  for (auto *Resource : {Upload.Get(), Readback[0].Get(), Readback[1].Get()}) {
    void *Memory = nullptr;
    Result = Resource->Map(0, &None, &Memory);
    if (FAILED(Result))
      return report("Map cross-queue progress buffer", Result);
    if (Memory)
      for (UINT I = 0; I < Bytes; ++I)
        static_cast<unsigned char *>(Memory)[I] =
            Resource == Upload.Get() ? Pattern(I) : 0xcd;
    Resource->Unmap(0, Memory ? &Full : &None);
    if (!Memory)
      return report("Missing cross-queue progress mapping", E_FAIL);
  }
  auto CheckReadback = [&](UINT Index, bool Copied) {
    void *Memory = nullptr;
    HRESULT Status = Readback[Index]->Map(0, &Full, &Memory);
    if (FAILED(Status))
      return report("Map cross-queue progress readback", Status);
    bool Valid = Memory != nullptr;
    for (UINT I = 0; Memory && I < Bytes; ++I) {
      unsigned char Expected = Copied && I >= 16 && I < 16 + Payload
                                   ? Pattern(I - 16 + Index)
                                   : 0xcd;
      Valid &= static_cast<const unsigned char *>(Memory)[I] == Expected;
    }
    Readback[Index]->Unmap(0, &None);
    return report("Check cross-queue progress payload and guards",
                  Valid ? S_OK : E_FAIL);
  };
  for (UINT I = 0; I < 2; ++I) {
    auto Type =
        I ? D3D12_COMMAND_LIST_TYPE_COPY : D3D12_COMMAND_LIST_TYPE_COMPUTE;
    Result = Device->CreateCommandAllocator(Type, IID_PPV_ARGS(&Allocators[I]));
    if (SUCCEEDED(Result))
      Result = Device->CreateCommandList(0, Type, Allocators[I].Get(), nullptr,
                                         IID_PPV_ARGS(&Lists[I]));
    if (FAILED(Result))
      return report("Create cross-queue progress list", Result);
    Lists[I]->CopyBufferRegion(Readback[I].Get(), 16, Upload.Get(), I, Payload);
    Result = Lists[I]->Close();
    if (FAILED(Result))
      return report("Close cross-queue progress list", Result);
  }
  Result = Compute->Wait(Gate.Get(), 3);
  if (FAILED(Result))
    return report("Hold compute on a future copy signal", Result);
  Result = [&]() -> HRESULT {
    ID3D12CommandList *Held[] = {Lists[0].Get()};
    Compute->ExecuteCommandLists(1, Held);
    HRESULT Status = Compute->Signal(HeldDone.Get(), 5);
    if (FAILED(Status))
      return report("Register held compute completion", Status);
    ID3D12CommandList *Independent[] = {Lists[1].Get()};
    Copy->ExecuteCommandLists(1, Independent);
    Status = Copy->Signal(Gate.Get(), 2);
    if (FAILED(Status))
      return report("Signal below the compute wait value", Status);
    Status = waitQueue(Copy.Get(), CopyDone.Get(), 1);
    if (FAILED(Status))
      return Status;
    if (CopyDone->GetCompletedValue() != 1 || Gate->GetCompletedValue() != 2 ||
        HeldDone->GetCompletedValue() != 0)
      return report("Copy progress changed held compute ordering", E_FAIL);
    Status = CheckReadback(1, true);
    if (SUCCEEDED(Status))
      Status = CheckReadback(0, false);
    if (FAILED(Status))
      return Status;
    Status = Copy->Signal(Gate.Get(), 3);
    if (FAILED(Status))
      return report("Release the compute wait from the copy queue", Status);
    Status = waitFence(HeldDone.Get(), 5);
    if (FAILED(Status))
      return Status;
    if (Gate->GetCompletedValue() != 3 || HeldDone->GetCompletedValue() != 5)
      return report("Cross-queue fence completion mismatch", E_FAIL);
    Status = CheckReadback(0, true);
    if (FAILED(Status))
      return Status;
    return report("Cross-queue fence removal status",
                  Device->GetDeviceRemovedReason());
  }();
  if (FAILED(Result))
    report("Release failed cross-queue fence test wait", Gate->Signal(3));
  Compute.Reset();
  Copy.Reset();
  return Result;
}

constexpr D3D12_COMMAND_LIST_TYPE RemovalQueueTypes[] = {
    D3D12_COMMAND_LIST_TYPE_COMPUTE, D3D12_COMMAND_LIST_TYPE_COPY,
    D3D12_COMMAND_LIST_TYPE_DIRECT};
constexpr UINT RemovalQueueCount = std::size(RemovalQueueTypes);

HRESULT exerciseExplicitDeviceRemoval(ID3D12Device *Device, bool Reference) {
  ComPtr<ID3D12Device5> Removable;
  HRESULT Result = Device->QueryInterface(IID_PPV_ARGS(&Removable));
  if (FAILED(Result))
    return report("Query explicit device removal interface", Result);
  ComPtr<ID3D12Fence> Gate, Idle, Completion[RemovalQueueCount];
  ComPtr<ID3D12CommandQueue> Queues[RemovalQueueCount];
  ComPtr<ID3D12CommandAllocator> Allocators[RemovalQueueCount];
  ComPtr<ID3D12GraphicsCommandList> Lists[RemovalQueueCount];
  ComPtr<ID3D12Resource> Upload, Readback[RemovalQueueCount];
  constexpr UINT Bytes = 256;
  D3D12_HEAP_PROPERTIES Heap{};
  Heap.Type = D3D12_HEAP_TYPE_UPLOAD;
  Heap.CreationNodeMask = Heap.VisibleNodeMask = 1;
  D3D12_RESOURCE_DESC Buffer{};
  Buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Buffer.Width = Bytes;
  Buffer.Height = Buffer.DepthOrArraySize = Buffer.MipLevels = 1;
  Buffer.SampleDesc.Count = 1;
  Buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  Result = Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Buffer,
                                           D3D12_RESOURCE_STATE_GENERIC_READ,
                                           nullptr, IID_PPV_ARGS(&Upload));
  if (FAILED(Result))
    return report("Create explicit removal upload", Result);
  D3D12_RANGE None{0, 0}, Full{0, Bytes};
  void *Source = nullptr;
  Result = Upload->Map(0, &None, &Source);
  if (FAILED(Result))
    return report("Map explicit removal upload", Result);
  if (Source)
    std::memset(Source, 0x5a, Bytes);
  Upload->Unmap(0, Source ? &Full : &None);
  if (!Source)
    return report("Missing explicit removal upload mapping", E_FAIL);
  Heap.Type = D3D12_HEAP_TYPE_READBACK;
  Result = Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Gate));
  if (SUCCEEDED(Result))
    Result = Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Idle));
  for (UINT I = 0; I < RemovalQueueCount && SUCCEEDED(Result); ++I) {
    D3D12_COMMAND_QUEUE_DESC Desc{};
    Desc.Type = RemovalQueueTypes[I];
    Result = Device->CreateCommandQueue(&Desc, IID_PPV_ARGS(&Queues[I]));
    if (SUCCEEDED(Result))
      Result = Device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                   IID_PPV_ARGS(&Completion[I]));
    if (SUCCEEDED(Result))
      Result = Device->CreateCommittedResource(
          &Heap, D3D12_HEAP_FLAG_NONE, &Buffer, D3D12_RESOURCE_STATE_COPY_DEST,
          nullptr, IID_PPV_ARGS(&Readback[I]));
    if (SUCCEEDED(Result))
      Result = Device->CreateCommandAllocator(Desc.Type,
                                              IID_PPV_ARGS(&Allocators[I]));
    if (SUCCEEDED(Result))
      Result = Device->CreateCommandList(0, Desc.Type, Allocators[I].Get(),
                                         nullptr, IID_PPV_ARGS(&Lists[I]));
    if (SUCCEEDED(Result)) {
      Lists[I]->CopyBufferRegion(Readback[I].Get(), 0, Upload.Get(), 0, Bytes);
      Result = Lists[I]->Close();
    }
  }
  if (FAILED(Result))
    return report("Create explicit removal queue objects", Result);
  HANDLE Event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!Event)
    return report("Create removal event", HRESULT_FROM_WIN32(GetLastError()));
  SharedTextureHandle IdleOwner(CreateEventW(nullptr, FALSE, FALSE, nullptr));
  if (!IdleOwner) {
    CloseHandle(Event);
    return report("Create CPU-only removal event",
                  HRESULT_FROM_WIN32(GetLastError()));
  }
  HANDLE IdleEvent = IdleOwner.get();
  bool Removed = false;
  void *Guards[RemovalQueueCount]{};
  bool Mapped[RemovalQueueCount]{};
  Result = [&]() -> HRESULT {
    for (UINT I = 0; I < RemovalQueueCount && !Reference; ++I) {
      HRESULT Status = Readback[I]->Map(0, &Full, &Guards[I]);
      Mapped[I] = SUCCEEDED(Status);
      if (FAILED(Status) || !Guards[I])
        return report("Map explicit removal readback guard",
                      FAILED(Status) ? Status : E_FAIL);
      std::memset(Guards[I], 0xcd, Bytes);
    }
    for (UINT I = 0; I < RemovalQueueCount; ++I) {
      HRESULT Status = Queues[I]->Wait(Gate.Get(), 1);
      if (FAILED(Status))
        return report("Hold explicit removal queue", Status);
      ID3D12CommandList *Commands[] = {Lists[I].Get()};
      Queues[I]->ExecuteCommandLists(1, Commands);
      Status = Queues[I]->Signal(Completion[I].Get(), 1);
      if (FAILED(Status))
        return report("Hold explicit removal queue", Status);
    }
    ID3D12Fence *Fences[RemovalQueueCount];
    UINT64 Values[RemovalQueueCount];
    for (UINT I = 0; I < RemovalQueueCount; ++I) {
      Fences[I] = Completion[I].Get();
      Values[I] = UINT64_MAX;
    }
    HRESULT Status = Removable->SetEventOnMultipleFenceCompletion(
        Fences, Values, RemovalQueueCount, D3D12_MULTIPLE_FENCE_WAIT_FLAG_ALL,
        Event);
    if (FAILED(Status))
      return report("Arm explicit removal event", Status);
    if (WaitForSingleObject(Event, 0) != WAIT_TIMEOUT ||
        std::any_of(
            std::begin(Fences), std::end(Fences),
            [](ID3D12Fence *Fence) { return Fence->GetCompletedValue() != 0; }))
      return report("Explicit removal queues did not remain held", E_FAIL);
    Status = Idle->SetEventOnCompletion(1, IdleEvent);
    if (FAILED(Status))
      return report("Arm CPU-only removal event", Status);
    if (WaitForSingleObject(IdleEvent, 100) != WAIT_TIMEOUT ||
        WaitForSingleObject(Event, 0) != WAIT_TIMEOUT)
      return report("CPU-only removal event completed early", E_FAIL);
    Removable->RemoveDevice();
    Removed = true;
    if (WaitForSingleObject(Event, 5000) != WAIT_OBJECT_0 ||
        std::any_of(std::begin(Fences), std::end(Fences),
                    [](ID3D12Fence *Fence) {
                      return Fence->GetCompletedValue() != UINT64_MAX;
                    }))
      return report("Explicit removal did not wake all held queues", E_FAIL);
    // Removal also completes fences no queue references, ignores later CPU
    // and queue signals, completes new registrations immediately and refuses
    // new fences.
    if (WaitForSingleObject(IdleEvent, 5000) != WAIT_OBJECT_0 ||
        Gate->GetCompletedValue() != UINT64_MAX ||
        Idle->GetCompletedValue() != UINT64_MAX)
      return report("Explicit removal did not wake the CPU-only fence", E_FAIL);
    Status = Idle->Signal(5);
    if (FAILED(Status) || Idle->GetCompletedValue() != UINT64_MAX)
      return report("CPU signal after removal changed the fence",
                    FAILED(Status) ? Status : E_FAIL);
    Status = Idle->SetEventOnCompletion(10, IdleEvent);
    if (FAILED(Status) || WaitForSingleObject(IdleEvent, 5000) != WAIT_OBJECT_0)
      return report("Fence registration after removal did not complete",
                    FAILED(Status) ? Status : E_FAIL);
    Status = Queues[0]->Wait(Idle.Get(), 20);
    if (SUCCEEDED(Status))
      Status = Queues[0]->Signal(Completion[0].Get(), 3);
    if (FAILED(Status) || Completion[0]->GetCompletedValue() != UINT64_MAX)
      return report("Queue fence operations after removal mismatch",
                    FAILED(Status) ? Status : E_FAIL);
    ComPtr<ID3D12Fence> Late;
    Status = Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Late));
    if (Status != DXGI_ERROR_DEVICE_REMOVED || Late)
      return report("Fence creation after removal was not refused", E_FAIL);
    Status = Device->GetDeviceRemovedReason();
    report("Explicit removal reason", Status);
    return Status == DXGI_ERROR_DEVICE_REMOVED
               ? S_OK
               : report("Unexpected explicit removal reason", E_FAIL);
  }();
  if (!Removed)
    report("Release held removal queues", Gate->Signal(1));
  for (auto &Queue : Queues)
    Queue.Reset();
  for (UINT I = 0; I < RemovalQueueCount; ++I)
    if (Mapped[I]) {
      if (SUCCEEDED(Result))
        for (UINT J = 0; J < Bytes; ++J)
          if (static_cast<const unsigned char *>(Guards[I])[J] != 0xcd) {
            Result = report("Removed queue changed readback guard", E_FAIL);
            break;
          }
      Readback[I]->Unmap(0, &Full);
    }
  if (!CloseHandle(Event))
    Result = report("Close removal event", HRESULT_FROM_WIN32(GetLastError()));
  return Result;
}

HRESULT waitSharedFenceEvent(HANDLE Event, HANDLE Peer, const char *What) {
  HANDLE Waits[] = {Event, Peer};
  DWORD Wait = WaitForMultipleObjects(Peer ? 2 : 1, Waits, FALSE, 10000);
  if (Wait == WAIT_OBJECT_0)
    return S_OK;
  return report(What, Wait == WAIT_FAILED ? HRESULT_FROM_WIN32(GetLastError())
                      : Wait == WAIT_TIMEOUT ? HRESULT_FROM_WIN32(ERROR_TIMEOUT)
                                             : E_FAIL);
}

// Long enough to observe a wait that must stay blocked, short enough to keep
// the per-test budget.
constexpr DWORD SharedFenceHoldMs = 100;

// Child half of --[reference-]shared-fence-*: opens the inherited shared fence
// and alternates with the parent through exact fence values 1..7.
HRESULT exerciseSharedFenceChild(ID3D12Device *Device, HANDLE Shared) {
  ComPtr<ID3D12Device1> Device1;
  ComPtr<ID3D12Device5> Removable;
  ComPtr<ID3D12Fence> Fence, Local;
  ComPtr<ID3D12CommandQueue> Queue;
  HRESULT Result = Device->OpenSharedHandle(Shared, IID_PPV_ARGS(&Fence));
  if (!CloseHandle(Shared))
    return report("Close inherited shared fence handle",
                  HRESULT_FROM_WIN32(GetLastError()));
  if (FAILED(Result))
    return report("Open cross-process shared fence", Result);
  Result = Device->QueryInterface(IID_PPV_ARGS(&Device1));
  if (SUCCEEDED(Result))
    Result = Device->QueryInterface(IID_PPV_ARGS(&Removable));
  if (SUCCEEDED(Result))
    Result =
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Local));
  D3D12_COMMAND_QUEUE_DESC Desc{};
  Desc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandQueue(&Desc, IID_PPV_ARGS(&Queue));
  if (FAILED(Result))
    return report("Create shared fence child objects", Result);
  SharedTextureHandle Events[4];
  for (auto &Event : Events) {
    Event.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!Event)
      return report("Create shared fence child events",
                    HRESULT_FROM_WIN32(GetLastError()));
  }
  HANDLE Progress = Events[0].get(), Any = Events[1].get(),
         All = Events[2].get(), Held = Events[3].get();
  if (Fence->GetCompletedValue() != 1)
    return report("Child did not observe the exported fence value", E_FAIL);
  // Removal releases every queued child wait if a later step fails.
  struct RemoveOnFailure {
    ID3D12Device5 *Device;
    bool Armed = true;
    ~RemoveOnFailure() {
      if (Armed)
        Device->RemoveDevice();
    }
  } Cleanup{Removable.Get()};
  Result = Queue->Wait(Fence.Get(), 3);
  if (SUCCEEDED(Result))
    Result = Queue->Signal(Fence.Get(), 4);
  if (SUCCEEDED(Result))
    Result = Fence->SetEventOnCompletion(4, Progress);
  ID3D12Fence *Members[] = {Fence.Get(), Local.Get()};
  const UINT64 Values[] = {6, 1};
  if (SUCCEEDED(Result))
    Result = Device1->SetEventOnMultipleFenceCompletion(
        Members, Values, 2, D3D12_MULTIPLE_FENCE_WAIT_FLAG_ANY, Any);
  if (SUCCEEDED(Result))
    Result = Device1->SetEventOnMultipleFenceCompletion(
        Members, Values, 2, D3D12_MULTIPLE_FENCE_WAIT_FLAG_ALL, All);
  if (SUCCEEDED(Result))
    Result = Fence->Signal(2);
  if (FAILED(Result))
    return report("Queue child wait and CPU-signal the shared fence", Result);
  Result = waitSharedFenceEvent(Progress, nullptr,
                                "Child wait for the parent-released signal");
  if (FAILED(Result))
    return Result;
  if (Fence->GetCompletedValue() != 4)
    return report("Child queue signal value mismatch", E_FAIL);
  if (WaitForSingleObject(Any, SharedFenceHoldMs) != WAIT_TIMEOUT ||
      WaitForSingleObject(All, 0) != WAIT_TIMEOUT)
    return report("Child ANY/ALL wait completed before its timeout", E_FAIL);
  Result = Fence->Signal(5);
  if (FAILED(Result))
    return report("Child CPU signal releasing the parent queue", Result);
  Result = waitSharedFenceEvent(Any, nullptr,
                                "Child ANY wait for the parent CPU signal");
  if (FAILED(Result))
    return Result;
  if (Fence->GetCompletedValue() != 6 || Local->GetCompletedValue() != 0 ||
      WaitForSingleObject(All, SharedFenceHoldMs) != WAIT_TIMEOUT)
    return report("Child ANY completion did not distinguish ALL", E_FAIL);
  Result = Local->Signal(1);
  if (FAILED(Result))
    return report("Child CPU signal of the local ALL member", Result);
  Result = waitSharedFenceEvent(All, nullptr, "Child ALL wait");
  if (FAILED(Result))
    return Result;

  // A queue wait on a value no process will reach keeps later work held until
  // device removal releases it.
  Result = Queue->Wait(Fence.Get(), 8);
  if (SUCCEEDED(Result))
    Result = Queue->Signal(Local.Get(), 2);
  if (SUCCEEDED(Result))
    Result = Local->SetEventOnCompletion(2, Held);
  if (SUCCEEDED(Result))
    Result = Fence->SetEventOnCompletion(8, Progress);
  if (SUCCEEDED(Result))
    Result = Fence->Signal(7);
  if (FAILED(Result))
    return report("Queue the unreachable child shared fence wait", Result);
  if (WaitForSingleObject(Held, SharedFenceHoldMs) != WAIT_TIMEOUT ||
      WaitForSingleObject(Progress, 0) != WAIT_TIMEOUT ||
      Local->GetCompletedValue() != 1)
    return report("Unreachable child shared fence wait did not hold", E_FAIL);
  Cleanup.Armed = false;
  Removable->RemoveDevice();
  if (WaitForSingleObject(Held, 5000) != WAIT_OBJECT_0 ||
      WaitForSingleObject(Progress, 5000) != WAIT_OBJECT_0 ||
      Local->GetCompletedValue() != UINT64_MAX ||
      Fence->GetCompletedValue() != UINT64_MAX)
    return report("Child removal did not release its shared fence waits",
                  E_FAIL);
  Result = Device->GetDeviceRemovedReason();
  return Result == DXGI_ERROR_DEVICE_REMOVED
             ? S_OK
             : report("Unexpected child removal reason", E_FAIL);
}

HRESULT exerciseSharedFenceProcess(ID3D12Device *Device, bool CrossAdapter,
                                   bool ReferenceChild) {
  D3D12_FENCE_FLAGS Flags = D3D12_FENCE_FLAG_SHARED;
  if (CrossAdapter)
    Flags |= D3D12_FENCE_FLAG_SHARED_CROSS_ADAPTER;
  ComPtr<ID3D12Fence> Fence, Local;
  HRESULT Result = Device->CreateFence(1, Flags, IID_PPV_ARGS(&Fence));
  if (FAILED(Result))
    return report("Create cross-process shared fence", Result);
  ComPtr<ID3D12CommandQueue> Queue, Waiter;
  D3D12_COMMAND_QUEUE_DESC Desc{};
  Desc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
  Result = Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Local));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandQueue(&Desc, IID_PPV_ARGS(&Queue));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandQueue(&Desc, IID_PPV_ARGS(&Waiter));
  if (FAILED(Result))
    return report("Create shared fence parent objects", Result);

  // A guarded copy sits behind the wait on the child's CPU signal.
  constexpr UINT Bytes = 256;
  ComPtr<ID3D12Resource> Upload, Readback;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  D3D12_HEAP_PROPERTIES Heap{};
  Heap.Type = D3D12_HEAP_TYPE_UPLOAD;
  Heap.CreationNodeMask = Heap.VisibleNodeMask = 1;
  D3D12_RESOURCE_DESC Buffer{};
  Buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Buffer.Width = Bytes;
  Buffer.Height = Buffer.DepthOrArraySize = Buffer.MipLevels = 1;
  Buffer.SampleDesc.Count = 1;
  Buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  Result = Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Buffer,
                                           D3D12_RESOURCE_STATE_GENERIC_READ,
                                           nullptr, IID_PPV_ARGS(&Upload));
  Heap.Type = D3D12_HEAP_TYPE_READBACK;
  if (SUCCEEDED(Result))
    Result = Device->CreateCommittedResource(
        &Heap, D3D12_HEAP_FLAG_NONE, &Buffer, D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, IID_PPV_ARGS(&Readback));
  if (SUCCEEDED(Result))
    Result =
        Device->CreateCommandAllocator(Desc.Type, IID_PPV_ARGS(&Allocator));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandList(0, Desc.Type, Allocator.Get(), nullptr,
                                       IID_PPV_ARGS(&List));
  if (SUCCEEDED(Result)) {
    List->CopyBufferRegion(Readback.Get(), 0, Upload.Get(), 0, Bytes);
    Result = List->Close();
  }
  if (FAILED(Result))
    return report("Create shared fence parent copy", Result);
  D3D12_RANGE None{0, 0}, Full{0, Bytes};
  void *Source = nullptr, *Target = nullptr;
  Result = Upload->Map(0, &None, &Source);
  if (FAILED(Result) || !Source)
    return report("Map shared fence parent upload",
                  FAILED(Result) ? Result : E_FAIL);
  std::memset(Source, 0x5a, Bytes);
  Upload->Unmap(0, &Full);
  Result = Readback->Map(0, &Full, &Target);
  if (FAILED(Result) || !Target)
    return report("Map shared fence parent readback",
                  FAILED(Result) ? Result : E_FAIL);
  std::memset(Target, 0xcd, Bytes);
  auto Filled = [&](unsigned char Value) {
    const auto *Bytes0 = static_cast<const unsigned char *>(Target);
    return std::all_of(Bytes0, Bytes0 + Bytes,
                       [&](unsigned char Byte) { return Byte == Value; });
  };
  struct Unmapper {
    ID3D12Resource *Resource;
    ~Unmapper() {
      D3D12_RANGE None{0, 0};
      Resource->Unmap(0, &None);
    }
  } ReadbackMapping{Readback.Get()};
  SECURITY_ATTRIBUTES Inherit{sizeof(Inherit), nullptr, TRUE};
  HANDLE Shared = nullptr;
  Result = Device->CreateSharedHandle(Fence.Get(), &Inherit, GENERIC_ALL,
                                      nullptr, &Shared);
  if (FAILED(Result))
    return report("Export cross-process shared fence", Result);
  SharedTextureHandle SharedOwner(Shared);
  SharedTextureHandle Events[2];
  for (auto &Event : Events) {
    Event.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!Event)
      return report("Create shared fence parent events",
                    HRESULT_FROM_WIN32(GetLastError()));
  }
  HANDLE Progress = Events[0].get(), Released = Events[1].get();
  Result = Waiter->Wait(Fence.Get(), 5);
  if (SUCCEEDED(Result)) {
    ID3D12CommandList *Lists[] = {List.Get()};
    Waiter->ExecuteCommandLists(1, Lists);
    Result = Waiter->Signal(Local.Get(), 1);
  }
  if (SUCCEEDED(Result))
    Result = Local->SetEventOnCompletion(1, Released);
  if (SUCCEEDED(Result))
    Result = Fence->SetEventOnCompletion(2, Progress);
  if (FAILED(Result)) {
    report("Release the parent shared fence wait", Fence->Signal(UINT64_MAX));
    return report("Queue the parent wait on the child signal", Result);
  }

  wchar_t Path[32768];
  DWORD Length = GetModuleFileNameW(nullptr, Path, ARRAYSIZE(Path));
  if (!Length || Length >= ARRAYSIZE(Path))
    Result = report("Locate shared fence child executable",
                    HRESULT_FROM_WIN32(Length ? ERROR_INSUFFICIENT_BUFFER
                                              : GetLastError()));
  SharedTextureHandle Process;
  if (SUCCEEDED(Result)) {
    std::wstring Command = L"\"" + std::wstring(Path, Length) + L"\" --" +
                           (ReferenceChild ? L"reference-" : L"") +
                           L"shared-fence-child " +
                           std::to_wstring(reinterpret_cast<UINT_PTR>(Shared));
    STARTUPINFOW Startup{};
    Startup.cb = sizeof(Startup);
    PROCESS_INFORMATION Info{};
    if (CreateProcessW(Path, Command.data(), nullptr, nullptr, TRUE, 0, nullptr,
                       nullptr, &Startup, &Info)) {
      Process.reset(Info.hProcess);
      CloseHandle(Info.hThread);
    } else {
      Result = report("Launch shared fence child",
                      HRESULT_FROM_WIN32(GetLastError()));
    }
  }
  SharedOwner.reset();
  UINT64 Observed = 0;
  auto Advance = [&](UINT64 Value, bool Exact) {
    UINT64 Current = Fence->GetCompletedValue();
    bool Valid =
        Current >= Observed && (Exact ? Current == Value : Current >= Value);
    Observed = Current;
    return Valid;
  };
  if (SUCCEEDED(Result))
    Result = [&]() -> HRESULT {
      HRESULT Status = waitSharedFenceEvent(
          Progress, Process.get(), "Parent wait for the child CPU signal");
      if (FAILED(Status))
        return Status;
      if (!Advance(2, true) || Local->GetCompletedValue() != 0 || !Filled(0xcd))
        return report("Parent child-CPU-signal value mismatch", E_FAIL);
      Status = Fence->SetEventOnCompletion(4, Progress);
      if (FAILED(Status))
        return report("Arm parent wait on the child queue signal", Status);
      if (WaitForSingleObject(Progress, SharedFenceHoldMs) != WAIT_TIMEOUT ||
          WaitForSingleObject(Released, 0) != WAIT_TIMEOUT ||
          !Advance(2, true) || !Filled(0xcd))
        return report("Queued work passed an unreached shared wait", E_FAIL);
      Status = Queue->Signal(Fence.Get(), 3);
      if (FAILED(Status))
        return report("Parent queue signal releasing the child queue", Status);
      Status = waitSharedFenceEvent(Progress, Process.get(),
                                    "Parent wait for the child queue signal");
      if (FAILED(Status))
        return Status;
      if (!Advance(4, false))
        return report("Parent child-queue-signal value mismatch", E_FAIL);
      Status = waitSharedFenceEvent(
          Released, Process.get(), "Parent queue wait on the child CPU signal");
      if (FAILED(Status))
        return Status;
      if (!Advance(5, true) || Local->GetCompletedValue() != 1 || !Filled(0x5a))
        return report("Parent queue released at the wrong value", E_FAIL);
      Status = Fence->SetEventOnCompletion(7, Progress);
      if (SUCCEEDED(Status))
        Status = Fence->Signal(6);
      if (FAILED(Status))
        return report("Parent CPU signal releasing the child ANY wait", Status);
      Status = waitSharedFenceEvent(Progress, Process.get(),
                                    "Parent wait for the child final signal");
      if (FAILED(Status))
        return Status;
      if (!Advance(7, false))
        return report("Parent final shared value mismatch", E_FAIL);
      DWORD Wait = WaitForSingleObject(Process.get(), 20000);
      DWORD Exit = 1;
      if (Wait != WAIT_OBJECT_0 || !GetExitCodeProcess(Process.get(), &Exit) ||
          Exit != 0)
        return report("Shared fence child failed", E_FAIL);
      // Removing the child's device completes the shared fence at UINT64_MAX
      // for every process without removing this device.
      Status = Fence->SetEventOnCompletion(8, Progress);
      if (FAILED(Status))
        return report("Arm parent wait after child removal", Status);
      if (WaitForSingleObject(Progress, 5000) != WAIT_OBJECT_0 ||
          !Advance(UINT64_MAX, true))
        return report("Child removal did not complete the shared fence",
                      E_FAIL);
      Status = Device->GetDeviceRemovedReason();
      if (FAILED(Status))
        return report("Child removal removed the parent device", Status);
      return S_OK;
    }();
  if (FAILED(Result)) {
    report("Release shared fence waits", Fence->Signal(UINT64_MAX));
    if (Process && WaitForSingleObject(Process.get(), 5000) != WAIT_OBJECT_0)
      TerminateProcess(Process.get(), 1);
  }
  if (SUCCEEDED(Result))
    std::printf("Cross-process %s fence: queue/CPU signals and waits both "
                "ways, ANY/ALL, timeouts and child removal PASS\n",
                CrossAdapter ? "cross-adapter shared" : "shared");
  return Result;
}

HRESULT exerciseReservedResourceRejection(ID3D12Device *Device, bool Texture) {
  D3D12_FEATURE_DATA_D3D12_OPTIONS Options{};
  HRESULT Result =
      report("Query tiled resource tier",
             Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &Options,
                                         sizeof(Options)));
  if (FAILED(Result))
    return Result;
  // Tier 4 from DDI 0117; the installed stock driver is at DDI 0110.
  if (Options.TiledResourcesTier != D3D12_TILED_RESOURCES_TIER_3 &&
      Options.TiledResourcesTier != D3D12_TILED_RESOURCES_TIER_4)
    return report("Unexpected tiled resource tier", E_FAIL);
  // Invalid reserved descriptions: a texture whose format lacks TILED
  // support, and a buffer with a swizzled layout.
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = Texture ? D3D12_RESOURCE_DIMENSION_TEXTURE2D
                           : D3D12_RESOURCE_DIMENSION_BUFFER;
  Desc.Width = Texture ? 128 : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
  Desc.Height = Texture ? 128 : 1;
  Desc.DepthOrArraySize = Desc.MipLevels = 1;
  Desc.Format = Texture ? DXGI_FORMAT_R32G32B32_FLOAT : DXGI_FORMAT_UNKNOWN;
  Desc.SampleDesc.Count = 1;
  Desc.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
  ComPtr<ID3D12Resource> Resource;
  Result =
      report(Texture ? "Reject invalid reserved texture"
                     : "Reject invalid reserved buffer",
             Device->CreateReservedResource(&Desc, D3D12_RESOURCE_STATE_COMMON,
                                            nullptr, IID_PPV_ARGS(&Resource)));
  if (Result != E_INVALIDARG || Resource)
    return report("Unexpected reserved resource result", E_FAIL);
  return report("Device status after unsupported resource creation",
                Device->GetDeviceRemovedReason());
}

HRESULT exercisePlanarTexture(ID3D12Device *Device, DXGI_FORMAT PlanarFormat,
                              bool PlacedArray, bool Reference,
                              bool CopyHandoff, bool StateHistory, bool Ordered,
                              bool SplitHistory,
                              D3D12_COMMAND_LIST_TYPE ConsumerType) {
  const UINT16 Layers = PlacedArray ? 3 : 1;
  const UINT Subresources = 2 * Layers;
  const bool Wide = PlanarFormat != DXGI_FORMAT_NV12;
  const UINT LowByte = PlanarFormat == DXGI_FORMAT_P010   ? 64u
                       : PlanarFormat == DXGI_FORMAT_P016 ? 109u
                                                          : 0u;
  const DXGI_FORMAT PlaneStorage[] = {
      Wide ? DXGI_FORMAT_R16_TYPELESS : DXGI_FORMAT_R8_TYPELESS,
      Wide ? DXGI_FORMAT_R16G16_TYPELESS : DXGI_FORMAT_R8G8_TYPELESS};
  const DXGI_FORMAT PlaneView[] = {
      Wide ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM,
      Wide ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM};
  const DXGI_FORMAT IntegerPlaneView[] = {
      Wide ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R8_UINT,
      Wide ? DXGI_FORMAT_R16G16_UINT : DXGI_FORMAT_R8G8_UINT};
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  Desc.Width = 8;
  Desc.Height = 6;
  Desc.DepthOrArraySize = Layers;
  Desc.MipLevels = 1;
  Desc.Format = PlanarFormat;
  Desc.SampleDesc.Count = 1;
  D3D12_FEATURE_DATA_FORMAT_INFO Format{Desc.Format};
  HRESULT Result = Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO,
                                               &Format, sizeof(Format));
  if (FAILED(Result) || Format.PlaneCount != 2)
    return report("Query planar texture plane count",
                  FAILED(Result) ? Result : E_FAIL);
  D3D12_HEAP_PROPERTIES Heap{};
  Heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  Heap.CreationNodeMask = Heap.VisibleNodeMask = 1;
  ComPtr<ID3D12Heap> Backing;
  ComPtr<ID3D12Resource> Texture, CopySource, Upload, Readback, Output;
  const auto SourceState = CopyHandoff ? D3D12_RESOURCE_STATE_COMMON
                                       : D3D12_RESOURCE_STATE_COPY_DEST;
  if (PlacedArray) {
    Desc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    auto Info = Device->GetResourceAllocationInfo(0, 1, &Desc);
    if (Info.Alignment != Desc.Alignment || !Info.SizeInBytes ||
        Info.SizeInBytes > 1024 * 1024 || Info.SizeInBytes % Info.Alignment)
      return report("Planar placed allocation footprint mismatch", E_FAIL);
    D3D12_HEAP_DESC HeapDesc{2 * Info.SizeInBytes, Heap, Info.Alignment,
                             D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES};
    if (CopyHandoff)
      HeapDesc.Flags |= D3D12_HEAP_FLAG_CREATE_NOT_RESIDENT;
    Result = Device->CreateHeap(&HeapDesc, IID_PPV_ARGS(&Backing));
    if (SUCCEEDED(Result))
      Result = Device->CreatePlacedResource(
          Backing.Get(), Info.SizeInBytes, &Desc,
          D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&Texture));
    if (SUCCEEDED(Result))
      Result =
          Device->CreatePlacedResource(Backing.Get(), 0, &Desc, SourceState,
                                       nullptr, IID_PPV_ARGS(&CopySource));
  } else {
    Result = Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Desc,
                                             D3D12_RESOURCE_STATE_COPY_DEST,
                                             nullptr, IID_PPV_ARGS(&Texture));
    if (SUCCEEDED(Result))
      Result = Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE,
                                               &Desc, SourceState, nullptr,
                                               IID_PPV_ARGS(&CopySource));
  }
  if (FAILED(Result))
    return report("Create planar texture", Result);
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT Footprints[6]{};
  UINT Rows[6]{};
  UINT64 RowBytes[6]{}, TotalBytes = 0;
  Device->GetCopyableFootprints(&Desc, 0, Subresources, 0, Footprints, Rows,
                                RowBytes, &TotalBytes);
  constexpr UINT Bytes = 16384;
  constexpr UINT OutputOffset = Bytes - 256;
  UINT64 PreviousEnd = 0;
  for (UINT I = 0; I < Subresources; ++I) {
    UINT Plane = I / Layers;
    const auto &F = Footprints[I].Footprint;
    std::printf(
        "Planar subresource %u: fmt=%u width=%u height=%u depth=%u stride=%u "
        "rows=%u rowBytes=%llu offset=%llu total=%llu\n",
        I, F.Format, F.Width, F.Height, F.Depth, F.RowPitch, Rows[I],
        RowBytes[I], Footprints[I].Offset, TotalBytes);
    if (F.Format != PlaneStorage[Plane] || Rows[I] != (6u >> Plane) ||
        RowBytes[I] != (Wide ? 16u : 8u) || F.Width != (8u >> Plane) ||
        F.Height != Rows[I] || F.Depth != 1 || F.RowPitch < RowBytes[I] ||
        F.RowPitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT ||
        Footprints[I].Offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT ||
        Footprints[I].Offset < PreviousEnd ||
        Footprints[I].Offset > OutputOffset ||
        UINT64(F.RowPitch) * Rows[I] > OutputOffset - Footprints[I].Offset ||
        TotalBytes > OutputOffset)
      return report("Planar copy footprint mismatch", E_FAIL);
    PreviousEnd = Footprints[I].Offset + UINT64(F.RowPitch) * Rows[I];
  }
  D3D12_RESOURCE_DESC Buffer{};
  Buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Buffer.Width = Bytes;
  Buffer.Height = Buffer.DepthOrArraySize = Buffer.MipLevels = 1;
  Buffer.SampleDesc.Count = 1;
  Buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  Heap.Type = D3D12_HEAP_TYPE_UPLOAD;
  Result = Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Buffer,
                                           D3D12_RESOURCE_STATE_GENERIC_READ,
                                           nullptr, IID_PPV_ARGS(&Upload));
  Heap.Type = D3D12_HEAP_TYPE_READBACK;
  if (SUCCEEDED(Result))
    Result = Device->CreateCommittedResource(
        &Heap, D3D12_HEAP_FLAG_NONE, &Buffer, D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, IID_PPV_ARGS(&Readback));
  if (FAILED(Result))
    return report("Create planar staging buffers", Result);
  Heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  Buffer.Width = 256;
  Buffer.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  Result = Device->CreateCommittedResource(
      &Heap, D3D12_HEAP_FLAG_NONE, &Buffer,
      D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&Output));
  if (FAILED(Result))
    return report("Create planar shader output", Result);
  D3D12_RANGE None{0, 0}, Full{0, Bytes};
  void *Memory = nullptr;
  UINT Salt = 0;
  auto WriteTexels = [&](unsigned char *Data) {
    for (UINT I = 0; I < Subresources; ++I)
      for (UINT Row = 0; Row < Rows[I]; ++Row)
        for (UINT X = 0; X < RowBytes[I]; ++X)
          Data[Footprints[I].Offset + Row * Footprints[I].Footprint.RowPitch +
               X] = Wide && !(X % 2)
                        ? static_cast<unsigned char>(LowByte)
                        : static_cast<unsigned char>(I * 41 + Row * 11 +
                                                     (Wide ? X / 2 : X) + Salt);
  };
  auto Seed = [&](ID3D12Resource *Resource, unsigned char Value,
                  bool Pattern) -> HRESULT {
    HRESULT Status = Resource->Map(0, &None, &Memory);
    if (FAILED(Status))
      return Status;
    if (!Memory) {
      Resource->Unmap(0, &None);
      return E_FAIL;
    }
    std::memset(Memory, Value, Bytes);
    if (Pattern)
      WriteTexels(static_cast<unsigned char *>(Memory));
    Resource->Unmap(0, &Full);
    return S_OK;
  };
  Result = Seed(Upload.Get(), 0xab, true);
  if (SUCCEEDED(Result))
    Result = Seed(Readback.Get(), 0xcd, false);
  if (FAILED(Result))
    return report("Seed planar staging buffers", Result);
  constexpr char Shader[] = R"(
#ifdef WIDE_PLANES
#define UNPACK(T, V) T(round((V) * 65535))
#else
#define UNPACK(T, V) T(round((V) * 255))
#endif
#ifdef PLANAR_ARRAY
    Texture2DArray<float> Luma : register(t0);
    Texture2DArray<uint> IntegerLuma : register(t2);
#ifndef LUMA_ONLY
    Texture2DArray<float2> Chroma : register(t1);
    Texture2DArray<uint2> IntegerChroma : register(t3);
#endif
#else
    Texture2D<float> Luma : register(t0);
    Texture2D<float2> Chroma : register(t1);
    Texture2D<uint> IntegerLuma : register(t2);
    Texture2D<uint2> IntegerChroma : register(t3);
#endif
    RWByteAddressBuffer Output : register(u0);
    [numthreads(1,1,1)]
    void main() {
#ifdef LUMA_ONLY
      uint yw, yh, yl;
      Luma.GetDimensions(yw, yh, yl);
      uint y = UNPACK(uint, Luma.Load(int4(5, 3, 0, 0)));
      Output.Store4(0, uint4(yw, yh, yl, y));
      Output.Store(16, IntegerLuma.Load(int4(5, 3, 0, 0)));
#else
      uint yw, yh, cw, ch;
#ifdef PLANAR_ARRAY
      uint yl, cl;
      Luma.GetDimensions(yw, yh, yl);
      Chroma.GetDimensions(cw, ch, cl);
      uint y = UNPACK(uint, Luma.Load(int4(5, 3, 0, 0)));
      uint2 uv = UNPACK(uint2, Chroma.Load(int4(2, 1, 1, 0)));
      uint outside = UNPACK(uint, Chroma.Load(int4(4, 1, 1, 0)).x);
      Output.Store2(32, uint2(yl, cl));
      Output.Store2(40, UNPACK(uint2, Chroma.Load(int4(0, 0, 1, 0))));
      Output.Store4(48, uint4(IntegerLuma.Load(int4(5, 3, 0, 0)),
                             IntegerChroma.Load(int4(2, 1, 1, 0)),
                             IntegerChroma.Load(int4(4, 1, 1, 0)).x));
      Output.Store2(64, IntegerChroma.Load(int4(0, 0, 1, 0)));
#else
      Luma.GetDimensions(yw, yh);
      Chroma.GetDimensions(cw, ch);
      uint y = UNPACK(uint, Luma.Load(int3(5, 3, 0)));
      uint2 uv = UNPACK(uint2, Chroma.Load(int3(2, 1, 0)));
      uint outside = UNPACK(uint, Chroma.Load(int3(4, 1, 0)).x);
      Output.Store4(32, uint4(IntegerLuma.Load(int3(5, 3, 0)),
                             IntegerChroma.Load(int3(2, 1, 0)),
                             IntegerChroma.Load(int3(4, 1, 0)).x));
#endif
      Output.Store4(0, uint4(yw, yh, cw, ch));
      Output.Store4(16, uint4(y, uv, outside));
#endif
    }
  )";
  D3D12_DESCRIPTOR_RANGE Range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0};
  D3D12_ROOT_PARAMETER Parameters[2]{};
  Parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  Parameters[0].DescriptorTable = {1, &Range};
  Parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  D3D12_ROOT_SIGNATURE_DESC RootDesc{2, Parameters, 0, nullptr,
                                     D3D12_ROOT_SIGNATURE_FLAG_NONE};
  ComPtr<ID3D12RootSignature> Root;
  ComPtr<ID3D12PipelineState> Pipeline;
  // Stock WARP reports luma extents for these array chroma SRVs.
  const bool LumaOnly = PlacedArray && Reference;
  std::string Source = PlacedArray ? "#define PLANAR_ARRAY\n" : "";
  if (LumaOnly)
    Source += "#define LUMA_ONLY\n";
  if (Wide)
    Source += "#define WIDE_PLANES\n";
  Source += Shader;
  Result = createComputePipeline(Device, Source.data(), Source.size(), RootDesc,
                                 Root, Pipeline);
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12DescriptorHeap> Views;
  D3D12_DESCRIPTOR_HEAP_DESC ViewHeap{};
  ViewHeap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  ViewHeap.NumDescriptors = 8;
  ViewHeap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  Result = Device->CreateDescriptorHeap(&ViewHeap, IID_PPV_ARGS(&Views));
  if (FAILED(Result))
    return report("Create planar descriptors", Result);
  auto CPU = Views->GetCPUDescriptorHandleForHeapStart();
  UINT Stride = Device->GetDescriptorHandleIncrementSize(ViewHeap.Type);
  if (!Stride)
    return report("Missing planar descriptor stride", E_FAIL);
  for (UINT Plane = 0; Plane < 2; ++Plane) {
    D3D12_SHADER_RESOURCE_VIEW_DESC View{};
    View.Format = PlaneView[Plane];
    View.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (PlacedArray) {
      View.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
      View.Texture2DArray.MipLevels = 1;
      View.Texture2DArray.FirstArraySlice = 1;
      View.Texture2DArray.ArraySize = 2;
      View.Texture2DArray.PlaneSlice = Plane;
    } else {
      View.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      View.Texture2D.MipLevels = 1;
      View.Texture2D.PlaneSlice = Plane;
    }
    Device->CreateShaderResourceView(Texture.Get(), &View,
                                     {CPU.ptr + Plane * Stride});
    View.Format = IntegerPlaneView[Plane];
    Device->CreateShaderResourceView(Texture.Get(), &View,
                                     {CPU.ptr + (Plane + 2) * Stride});
    // Null descriptors use standalone typed formats, not a planar resource.
    if (PlacedArray)
      View.Texture2DArray.PlaneSlice = 0;
    else
      View.Texture2D.PlaneSlice = 0;
    Device->CreateShaderResourceView(nullptr, &View,
                                     {CPU.ptr + (Plane + 6) * Stride});
    View.Format = PlaneView[Plane];
    Device->CreateShaderResourceView(nullptr, &View,
                                     {CPU.ptr + (Plane + 4) * Stride});
  }
  Result = Device->GetDeviceRemovedReason();
  if (FAILED(Result))
    return report("Create planar views", Result);
  ComPtr<ID3D12CommandQueue> Queue;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  ComPtr<ID3D12CommandAllocator> StateAllocator;
  ComPtr<ID3D12GraphicsCommandList> StateList;
  ComPtr<ID3D12Fence> Fence, Gate;
  D3D12_COMMAND_QUEUE_DESC QueueDesc{};
  QueueDesc.Type = ConsumerType;
  Result = Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandAllocator(QueueDesc.Type,
                                            IID_PPV_ARGS(&Allocator));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandList(0, QueueDesc.Type, Allocator.Get(),
                                       nullptr, IID_PPV_ARGS(&List));
  if (SUCCEEDED(Result))
    Result =
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Fence));
  if (SUCCEEDED(Result) && Ordered)
    Result = Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Gate));
  if (FAILED(Result))
    return report("Create planar command objects", Result);
  ComPtr<ID3D12CommandQueue> CopyQueue;
  ComPtr<ID3D12CommandAllocator> CopyAllocator;
  ComPtr<ID3D12GraphicsCommandList> CopyList;
  if (CopyHandoff) {
    QueueDesc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
    Result = Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&CopyQueue));
    if (SUCCEEDED(Result))
      Result = Device->CreateCommandAllocator(QueueDesc.Type,
                                              IID_PPV_ARGS(&CopyAllocator));
    if (SUCCEEDED(Result))
      Result = Device->CreateCommandList(0, QueueDesc.Type, CopyAllocator.Get(),
                                         nullptr, IID_PPV_ARGS(&CopyList));
    if (FAILED(Result))
      return report("Create planar copy-queue producer", Result);
  }
  auto *ProducerList = CopyHandoff ? CopyList.Get() : List.Get();
  if (PlacedArray) {
    D3D12_RESOURCE_BARRIER Alias{};
    Alias.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
    Alias.Aliasing.pResourceAfter = CopySource.Get();
    ProducerList->ResourceBarrier(1, &Alias);
    Alias.Aliasing.pResourceAfter = Texture.Get();
    List->ResourceBarrier(1, &Alias);
  }
  D3D12_TEXTURE_COPY_LOCATION Tex{}, Staging{};
  Tex.pResource = CopySource.Get();
  Tex.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  Staging.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  Staging.pResource = Upload.Get();
  for (UINT I = 0; I < Subresources; ++I) {
    Tex.SubresourceIndex = I;
    Staging.PlacedFootprint = Footprints[I];
    ProducerList->CopyTextureRegion(&Tex, 0, 0, 0, &Staging, nullptr);
  }
  if (PlacedArray) {
    D3D12_BOX ChromaTexel{2, 1, 0, 3, 2, 1};
    Staging.PlacedFootprint = Footprints[Layers];
    Tex.SubresourceIndex = Subresources - 1;
    ProducerList->CopyTextureRegion(&Tex, 0, 0, 0, &Staging, &ChromaTexel);
  }
  if (PlacedArray && !CopyHandoff) {
    D3D12_RESOURCE_BARRIER Split{};
    Split.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Split.Flags = D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY;
    Split.Transition = {CopySource.Get(), Subresources - 1,
                        D3D12_RESOURCE_STATE_COPY_DEST,
                        D3D12_RESOURCE_STATE_COPY_SOURCE};
    List->ResourceBarrier(1, &Split);
    Result = List->Close();
    if (FAILED(Result))
      return report("Close planar producer list", Result);
    ID3D12CommandList *Producer[] = {List.Get()};
    Queue->ExecuteCommandLists(1, Producer);
    Result = waitQueue(Queue.Get(), Fence.Get(), 1);
    if (SUCCEEDED(Result))
      Result = Device->GetDeviceRemovedReason();
    if (SUCCEEDED(Result))
      Result = Allocator->Reset();
    if (SUCCEEDED(Result))
      Result = List->Reset(Allocator.Get(), nullptr);
    if (FAILED(Result))
      return report("Submit and reset planar producer list", Result);
    Split.Flags = D3D12_RESOURCE_BARRIER_FLAG_END_ONLY;
    List->ResourceBarrier(1, &Split);
  }
  // The copy queue decays both source planes to COMMON, so reads can promote.
  if (!CopyHandoff)
    for (UINT I = 0; I < Subresources - (PlacedArray ? 1u : 0u); ++I) {
      D3D12_RESOURCE_BARRIER Barrier{};
      Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      Barrier.Transition = {CopySource.Get(), I, D3D12_RESOURCE_STATE_COPY_DEST,
                            D3D12_RESOURCE_STATE_COPY_SOURCE};
      List->ResourceBarrier(1, &Barrier);
    }
  List->CopyResource(Texture.Get(), CopySource.Get());
  if (StateHistory) {
    for (UINT I = 0; I < Subresources; ++I) {
      D3D12_RESOURCE_BARRIER Barrier{};
      Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      Barrier.Flags = SplitHistory ? D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY
                                   : D3D12_RESOURCE_BARRIER_FLAG_NONE;
      Barrier.Transition = {Texture.Get(), I, D3D12_RESOURCE_STATE_COPY_DEST,
                            D3D12_RESOURCE_STATE_COPY_SOURCE};
      List->ResourceBarrier(1, &Barrier);
    }
    Result = List->Close();
    if (FAILED(Result))
      return report("Close planar state-history preparation", Result);
    StateList = std::move(List);
    StateAllocator = std::move(Allocator);
    Result =
        Device->CreateCommandAllocator(ConsumerType, IID_PPV_ARGS(&Allocator));
    if (SUCCEEDED(Result))
      Result = Device->CreateCommandList(0, ConsumerType, Allocator.Get(),
                                         nullptr, IID_PPV_ARGS(&List));
    if (FAILED(Result))
      return report("Create planar state-history consumer", Result);
  }
  Tex.pResource = Texture.Get();
  Staging.pResource = Readback.Get();
  for (UINT I = Subresources; I-- != 0;) {
    Tex.SubresourceIndex = I;
    Staging.PlacedFootprint = Footprints[I];
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Flags = SplitHistory ? D3D12_RESOURCE_BARRIER_FLAG_END_ONLY
                                 : D3D12_RESOURCE_BARRIER_FLAG_NONE;
    Barrier.Transition = {Texture.Get(), I, D3D12_RESOURCE_STATE_COPY_DEST,
                          D3D12_RESOURCE_STATE_COPY_SOURCE};
    if (!StateHistory || SplitHistory)
      List->ResourceBarrier(1, &Barrier);
    List->CopyTextureRegion(&Staging, 0, 0, 0, &Tex, nullptr);
    Barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    Barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    Barrier.Transition.StateAfter =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    List->ResourceBarrier(1, &Barrier);
  }
  ID3D12DescriptorHeap *Heaps[] = {Views.Get()};
  List->SetDescriptorHeaps(1, Heaps);
  List->SetPipelineState(Pipeline.Get());
  List->SetComputeRootSignature(Root.Get());
  auto GPU = Views->GetGPUDescriptorHandleForHeapStart();
  List->SetComputeRootDescriptorTable(0, GPU);
  List->SetComputeRootUnorderedAccessView(1, Output->GetGPUVirtualAddress());
  List->Dispatch(1, 1, 1);
  constexpr UINT NullOffset = 128;
  List->SetComputeRootDescriptorTable(0, {GPU.ptr + 4 * Stride});
  List->SetComputeRootUnorderedAccessView(1, Output->GetGPUVirtualAddress() +
                                                 NullOffset);
  List->Dispatch(1, 1, 1);
  D3D12_RESOURCE_BARRIER Barrier{};
  Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  Barrier.Transition = {Output.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_COPY_SOURCE};
  List->ResourceBarrier(1, &Barrier);
  const UINT NormalizedBytes = LumaOnly ? 16 : PlacedArray ? 48 : 32;
  const UINT IntegerBytes = LumaOnly ? 4 : PlacedArray ? 24 : 16;
  List->CopyBufferRegion(Readback.Get(), OutputOffset, Output.Get(), 0,
                         NormalizedBytes + IntegerBytes);
  List->CopyBufferRegion(Readback.Get(), OutputOffset + NullOffset,
                         Output.Get(), NullOffset,
                         NormalizedBytes + IntegerBytes);
  if (StateHistory) {
    Barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    Barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    List->ResourceBarrier(1, &Barrier);
    for (UINT I = 0; I < Subresources; ++I) {
      Barrier.Transition = {Texture.Get(), I,
                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                            D3D12_RESOURCE_STATE_COPY_DEST};
      List->ResourceBarrier(1, &Barrier);
    }
  }
  Result = List->Close();
  if (FAILED(Result))
    return report("Close planar copy list", Result);
  ComPtr<ID3D12Fence> ResidencyFence;
  if (CopyHandoff) {
    Result = CopyList->Close();
    if (FAILED(Result))
      return report("Close planar copy-queue producer", Result);
    if (Backing) {
      ComPtr<ID3D12Device3> ResidentDevice;
      Result = Device->QueryInterface(IID_PPV_ARGS(&ResidentDevice));
      if (SUCCEEDED(Result))
        Result = Device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                     IID_PPV_ARGS(&ResidencyFence));
      ID3D12Pageable *Pageable = Backing.Get();
      const auto Priority = D3D12_RESIDENCY_PRIORITY_HIGH;
      if (SUCCEEDED(Result))
        Result = ResidentDevice->SetResidencyPriority(1, &Pageable, &Priority);
      if (SUCCEEDED(Result))
        Result = ResidentDevice->EnqueueMakeResident(
            D3D12_RESIDENCY_FLAG_DENY_OVERBUDGET, 1, &Pageable,
            ResidencyFence.Get(), 1);
      if (SUCCEEDED(Result))
        Result = CopyQueue->Wait(ResidencyFence.Get(), 1);
      if (FAILED(Result))
        return report("Queue planar heap first-use residency", Result);
    }
  }
  for (UINT Repeat = 0; Repeat < (StateHistory && !Ordered ? 3u : 1u);
       ++Repeat) {
    Salt = Repeat * 13;
    if (Repeat) {
      Result = Seed(Upload.Get(), 0xab, true);
      if (SUCCEEDED(Result))
        Result = Seed(Readback.Get(), 0xcd, false);
      if (FAILED(Result))
        return report("Seed planar state-history replay", Result);
    }
    if (Ordered) {
      Result = CopyQueue->Wait(Gate.Get(), 1);
      if (FAILED(Result))
        return report("Hold planar state-history producer", Result);
    }
    const UINT64 CompletionValue = StateHistory  ? 2 * Repeat + 2
                                   : PlacedArray ? 2
                                                 : 1;
    if (CopyHandoff) {
      ID3D12CommandList *Producer[] = {CopyList.Get()};
      CopyQueue->ExecuteCommandLists(1, Producer);
      Result = report("Signal planar copy producer",
                      CopyQueue->Signal(Fence.Get(), CompletionValue - 1));
      if (FAILED(Result)) {
        if (Ordered)
          report("Release failed planar producer gate", Gate->Signal(1));
        return Result;
      }
      Result = report("Wait for planar copy producer",
                      Queue->Wait(Fence.Get(), CompletionValue - 1));
      if (FAILED(Result)) {
        if (Ordered)
          report("Release failed planar producer gate", Gate->Signal(1));
        HRESULT Cleanup = waitFence(Fence.Get(), CompletionValue - 1);
        return FAILED(Cleanup) ? Cleanup : Result;
      }
    }
    if (StateHistory) {
      ID3D12CommandList *Prepare[] = {StateList.Get()};
      Queue->ExecuteCommandLists(1, Prepare);
    }
    ID3D12CommandList *Commands[] = {List.Get()};
    Queue->ExecuteCommandLists(1, Commands);
    Result = Queue->Signal(Fence.Get(), CompletionValue);
    if (Ordered) {
      HRESULT MapResult = Readback->Map(0, &Full, &Memory);
      bool Untouched = SUCCEEDED(MapResult) && Memory;
      if (Untouched)
        for (UINT I = 0; I < Bytes; ++I)
          Untouched &= static_cast<const unsigned char *>(Memory)[I] == 0xcd;
      if (SUCCEEDED(MapResult))
        Readback->Unmap(0, &None);
      List.Reset();
      Allocator.Reset();
      StateList.Reset();
      StateAllocator.Reset();
      CopyList.Reset();
      CopyAllocator.Reset();
      HRESULT Released =
          report("Release planar producer gate", Gate->Signal(1));
      if (FAILED(Released))
        return Released;
      if (FAILED(MapResult))
        return report("Map held planar readback", MapResult);
      if (!Untouched)
        return report("Planar commands ran before their producer gate", E_FAIL);
    }
    if (SUCCEEDED(Result))
      Result = waitFence(Fence.Get(), CompletionValue);
    if (SUCCEEDED(Result) && ResidencyFence &&
        ResidencyFence->GetCompletedValue() != 1)
      return report("Planar heap residency fence value mismatch", E_FAIL);
    if (SUCCEEDED(Result))
      Result = Device->GetDeviceRemovedReason();
    if (FAILED(Result))
      return report("Execute planar commands", Result);
    std::array<unsigned char, Bytes> Expected;
    Expected.fill(0xcd);
    WriteTexels(Expected.data());
    if (PlacedArray) {
      size_t TexelBytes = Wide ? 4 : 2;
      const auto &From = Footprints[Layers];
      std::memcpy(Expected.data() + Footprints[Subresources - 1].Offset,
                  Expected.data() + From.Offset + From.Footprint.RowPitch +
                      2 * TexelBytes,
                  TexelBytes);
    }
    auto Sample = [&](UINT Byte) {
      Byte = (Byte + Salt) & 255;
      return Wide ? (Byte << 8) | LowByte : Byte;
    };
    const UINT Sampled[] = {8,
                            6,
                            4,
                            3,
                            Sample(PlacedArray ? 79u : 38u),
                            Sample(PlacedArray ? 220u : 56u),
                            Sample(PlacedArray ? 221u : 57u),
                            0,
                            2,
                            2,
                            Sample(138),
                            Sample(139)};
    const UINT Luma[] = {8, 6, 2, Sample(79)};
    std::memcpy(Expected.data() + OutputOffset, LumaOnly ? Luma : Sampled,
                NormalizedBytes);
    const UINT IntegerValues[] = {Sampled[4], Sampled[5],  Sampled[6],
                                  Sampled[7], Sampled[10], Sampled[11]};
    std::memcpy(Expected.data() + OutputOffset + NormalizedBytes, IntegerValues,
                IntegerBytes);
    std::memset(Expected.data() + OutputOffset + NullOffset, 0,
                NormalizedBytes + IntegerBytes);
    Result = Readback->Map(0, &Full, &Memory);
    if (FAILED(Result))
      return report("Map planar readback", Result);
    bool Valid = false;
    if (Memory) {
      auto Mismatch = std::mismatch(Expected.begin(), Expected.end(),
                                    static_cast<const unsigned char *>(Memory));
      Valid = Mismatch.first == Expected.end();
      if (!Valid)
        std::fprintf(stderr, "Planar byte %zu: expected %u, got %u\n",
                     static_cast<size_t>(Mismatch.first - Expected.begin()),
                     unsigned(*Mismatch.first), unsigned(*Mismatch.second));
    }
    Readback->Unmap(0, &None);
    if (!Valid)
      return report("Planar storage or padding mismatch", E_FAIL);
    Expected.fill(0xab);
    WriteTexels(Expected.data());
    Result = Upload->Map(0, &Full, &Memory);
    if (FAILED(Result))
      return report("Map planar upload verification", Result);
    Valid = Memory && !std::memcmp(Memory, Expected.data(), Expected.size());
    Upload->Unmap(0, &None);
    if (!Valid)
      return report("Planar commands modified upload storage", E_FAIL);
  }
  std::printf("Planar copies, shader reads, guards and lifetime PASS "
              "(state-history=%u split=%u ordered=%u)\n",
              StateHistory, SplitHistory, Ordered);
  return S_OK;
}

HRESULT exerciseMultisampleTextureRejection(ID3D12Device *Device) {
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  Desc.Width = Desc.Height = 16;
  Desc.DepthOrArraySize = Desc.MipLevels = 1;
  Desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  Desc.SampleDesc.Count = 4;
  D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS Quality{
      Desc.Format, Desc.SampleDesc.Count,
      D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE, 0};
  HRESULT Result = report(
      "Query 4x MSAA support",
      Device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS,
                                  &Quality, sizeof(Quality)));
  if (FAILED(Result))
    return Result;
  // 4x MSAA is supported (W3 slice 5); a multisample texture still needs the
  // render-target or depth-stencil flag and is never buffer-copyable.
  if (Quality.NumQualityLevels != 1)
    return report("Unexpected 4x MSAA capability", E_FAIL);
  D3D12_RESOURCE_DESC RenderTarget = Desc;
  RenderTarget.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT Footprint{};
  UINT Rows = 0;
  UINT64 RowBytes = 0, TotalBytes = 0;
  Device->GetCopyableFootprints(&RenderTarget, 0, 1, 0, &Footprint, &Rows,
                                &RowBytes, &TotalBytes);
  // The runtime describes a supported multisample layout like stock does.
  if (Footprint.Offset != 0 || Rows != 16 || RowBytes != 64 ||
      TotalBytes == UINT64_MAX || Footprint.Footprint.RowPitch < 64)
    return report("Unexpected 4x MSAA copyable footprint", E_FAIL);
  D3D12_HEAP_PROPERTIES Heap{};
  Heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  Heap.CreationNodeMask = Heap.VisibleNodeMask = 1;
  ComPtr<ID3D12Resource> Resource;
  Result =
      report("Reject 4x MSAA texture without render-target flag",
             Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Desc,
                                             D3D12_RESOURCE_STATE_COMMON,
                                             nullptr, IID_PPV_ARGS(&Resource)));
  if (Result != E_INVALIDARG || Resource)
    return report("Unexpected 4x MSAA texture result", E_FAIL);
  return report("Device status after unsupported texture creation",
                Device->GetDeviceRemovedReason());
}

HRESULT exerciseUnsupportedPlanarFormats(ID3D12Device *Device) {
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  Desc.Width = Desc.Height = 16;
  Desc.DepthOrArraySize = Desc.MipLevels = 1;
  Desc.SampleDesc.Count = 1;
  Desc.Flags = D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
  D3D12_HEAP_PROPERTIES Heap{};
  Heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  Heap.CreationNodeMask = Heap.VisibleNodeMask = 1;
  for (auto Format : {DXGI_FORMAT_420_OPAQUE, DXGI_FORMAT_NV11,
                      DXGI_FORMAT_P208, DXGI_FORMAT_V208, DXGI_FORMAT_V408}) {
    Desc.Format = Format;
    std::printf("Check unsupported planar format %u\n", unsigned(Format));
    auto Info = Device->GetResourceAllocationInfo(0, 1, &Desc);
    if (Info.SizeInBytes != UINT64_MAX)
      return report("Unsupported planar allocation footprint", E_FAIL);
    HRESULT Result = Device->GetDeviceRemovedReason();
    if (FAILED(Result))
      return report("Device status after unsupported planar footprint", Result);
    ComPtr<ID3D12Resource> Resource;
    Result = Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Desc,
                                             D3D12_RESOURCE_STATE_COMMON,
                                             nullptr, IID_PPV_ARGS(&Resource));
    if ((Result != E_INVALIDARG && Result != E_NOTIMPL &&
         Result != DXGI_ERROR_UNSUPPORTED) ||
        Resource)
      return report("Unexpected unsupported planar creation result",
                    SUCCEEDED(Result) ? E_FAIL : Result);
    Result = Device->GetDeviceRemovedReason();
    if (FAILED(Result))
      return report("Device status after unsupported planar creation", Result);
  }
  return S_OK;
}

HRESULT exercisePlacedBuffers(ID3D12Device *Device, bool CrossQueue,
                              bool CycleResidency, bool InitiallyNonresident,
                              bool ComputeProducer) {
  constexpr UINT64 Bytes = 4097;
  constexpr unsigned char AliasByte = 0x42;
  auto Pattern = [](UINT Bank, UINT64 Index) -> unsigned char {
    return static_cast<unsigned char>(Index * (Bank ? 5 : 3) + (Bank ? 11 : 7));
  };
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Desc.Width = Bytes;
  Desc.Height = 1;
  Desc.DepthOrArraySize = 1;
  Desc.MipLevels = 1;
  Desc.SampleDesc.Count = 1;
  Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  auto Info = Device->GetResourceAllocationInfo(0, 1, &Desc);
  if (Info.SizeInBytes != 65536 || Info.Alignment != 65536)
    return report("Placed buffer allocation footprint mismatch", E_FAIL);
  D3D12_HEAP_DESC HeapDesc{};
  HeapDesc.SizeInBytes = 3 * Info.SizeInBytes;
  HeapDesc.Alignment = Info.Alignment;
  HeapDesc.Properties.Type =
      CrossQueue ? D3D12_HEAP_TYPE_DEFAULT : D3D12_HEAP_TYPE_UPLOAD;
  HeapDesc.Properties.CreationNodeMask = 1;
  HeapDesc.Properties.VisibleNodeMask = 1;
  HeapDesc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
  if (InitiallyNonresident)
    HeapDesc.Flags |= D3D12_HEAP_FLAG_CREATE_NOT_RESIDENT;
  ComPtr<ID3D12Heap> Heap;
  HRESULT Result = report("Create placed-buffer heap",
                          Device->CreateHeap(&HeapDesc, IID_PPV_ARGS(&Heap)));
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12Resource> Buffers[3];
  for (UINT I = 0; I < 3; ++I) {
    Result = report("CreatePlacedResource",
                    Device->CreatePlacedResource(
                        Heap.Get(), I == 1 ? Info.SizeInBytes : 0, &Desc,
                        CrossQueue ? D3D12_RESOURCE_STATE_COMMON
                                   : D3D12_RESOURCE_STATE_GENERIC_READ,
                        nullptr, IID_PPV_ARGS(&Buffers[I])));
    if (FAILED(Result))
      return Result;
  }
  if (!Buffers[0]->GetGPUVirtualAddress() ||
      Buffers[1]->GetGPUVirtualAddress() !=
          Buffers[0]->GetGPUVirtualAddress() + Info.SizeInBytes ||
      Buffers[2]->GetGPUVirtualAddress() != Buffers[0]->GetGPUVirtualAddress())
    return report("Placed buffer GPUVA mismatch", E_FAIL);
  D3D12_RANGE NoRead{0, 0}, Written{0, static_cast<SIZE_T>(Bytes)};
  if (!CrossQueue) {
    for (UINT I = 0; I < 2; ++I) {
      void *Data = nullptr;
      Result = report("Map placed buffer", Buffers[I]->Map(0, &NoRead, &Data));
      if (FAILED(Result))
        return Result;
      if (!Data) {
        Buffers[I]->Unmap(0, &NoRead);
        return report("Missing placed buffer mapping", E_FAIL);
      }
      for (UINT64 J = 0; J < Bytes; ++J)
        static_cast<unsigned char *>(Data)[J] = Pattern(I, J);
      Buffers[I]->Unmap(0, &Written);
    }
    void *Alias = nullptr;
    Result = report("Map overlapping placement",
                    Buffers[2]->Map(0, &NoRead, &Alias));
    if (FAILED(Result))
      return Result;
    if (!Alias) {
      Buffers[2]->Unmap(0, &NoRead);
      return report("Missing alias mapping", E_FAIL);
    }
    static_cast<unsigned char *>(Alias)[0] = AliasByte;
    Buffers[2]->Unmap(0, &Written);
  }
  D3D12_HEAP_PROPERTIES ReadbackHeap{};
  ReadbackHeap.Type = D3D12_HEAP_TYPE_READBACK;
  ReadbackHeap.CreationNodeMask = 1;
  ReadbackHeap.VisibleNodeMask = 1;
  Desc.Width = 2 * Bytes;
  ComPtr<ID3D12Resource> Readback;
  Result = report(
      "Create placed-buffer readback",
      Device->CreateCommittedResource(&ReadbackHeap, D3D12_HEAP_FLAG_NONE,
                                      &Desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                      nullptr, IID_PPV_ARGS(&Readback)));
  if (FAILED(Result))
    return Result;
  D3D12_COMMAND_QUEUE_DESC QueueDesc{};
  QueueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  ComPtr<ID3D12CommandQueue> Queue;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  ComPtr<ID3D12Fence> Fence;
  Result = Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandAllocator(QueueDesc.Type,
                                            IID_PPV_ARGS(&Allocator));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandList(0, QueueDesc.Type, Allocator.Get(),
                                       nullptr, IID_PPV_ARGS(&List));
  if (SUCCEEDED(Result))
    Result =
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Fence));
  if (FAILED(Result))
    return report("Create placed-buffer copy objects", Result);
  D3D12_RESOURCE_BARRIER AliasBarrier{};
  AliasBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
  AliasBarrier.Aliasing.pResourceBefore = Buffers[2].Get();
  AliasBarrier.Aliasing.pResourceAfter = Buffers[0].Get();
  List->ResourceBarrier(1, &AliasBarrier);
  ComPtr<ID3D12GraphicsCommandList> CopyList;
  auto *Consumer = List.Get();
  if (CrossQueue) {
    D3D12_RESOURCE_BARRIER Split{};
    Split.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Split.Flags = D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY;
    Split.Transition = {
        Buffers[0].Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
    List->ResourceBarrier(1, &Split);
    Result = List->Close();
    if (SUCCEEDED(Result))
      Result = Device->CreateCommandList(0, QueueDesc.Type, Allocator.Get(),
                                         nullptr, IID_PPV_ARGS(&CopyList));
    if (FAILED(Result))
      return report("Create split-transition consumer list", Result);
    Consumer = CopyList.Get();
    Split.Flags = D3D12_RESOURCE_BARRIER_FLAG_END_ONLY;
    Consumer->ResourceBarrier(1, &Split);
  }
  Consumer->CopyBufferRegion(Readback.Get(), 0, Buffers[0].Get(), 0, Bytes);
  AliasBarrier.Aliasing = {};
  Consumer->ResourceBarrier(1, &AliasBarrier);
  Consumer->CopyBufferRegion(Readback.Get(), Bytes, Buffers[1].Get(), 0, Bytes);
  Result = Consumer->Close();
  if (FAILED(Result))
    return report("Close placed-buffer copy list", Result);
  ComPtr<ID3D12Resource> Upload;
  ComPtr<ID3D12CommandQueue> Producer;
  ComPtr<ID3D12CommandAllocator> ProducerAllocator;
  ComPtr<ID3D12GraphicsCommandList> ProducerList;
  ComPtr<ID3D12Fence> ResidentFence;
  if (CrossQueue) {
    D3D12_HEAP_PROPERTIES UploadHeap = ReadbackHeap;
    UploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
    Result = report("Create cross-queue alias source",
                    Device->CreateCommittedResource(
                        &UploadHeap, D3D12_HEAP_FLAG_NONE, &Desc,
                        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                        IID_PPV_ARGS(&Upload)));
    if (FAILED(Result))
      return Result;
    void *Source = nullptr;
    Result = report("Map cross-queue alias source",
                    Upload->Map(0, &NoRead, &Source));
    if (FAILED(Result))
      return Result;
    if (!Source) {
      Upload->Unmap(0, &NoRead);
      return report("Missing cross-queue alias source", E_FAIL);
    }
    auto *Data = static_cast<unsigned char *>(Source);
    for (UINT I = 0; I < 2; ++I)
      for (UINT64 J = 0; J < Bytes; ++J)
        Data[I * Bytes + J] = Pattern(I, J);
    Data[0] = AliasByte;
    D3D12_RANGE AllBytes{0, 2 * Bytes};
    Upload->Unmap(0, &AllBytes);
    QueueDesc.Type = ComputeProducer ? D3D12_COMMAND_LIST_TYPE_COMPUTE
                                     : D3D12_COMMAND_LIST_TYPE_COPY;
    Result = Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Producer));
    if (SUCCEEDED(Result))
      Result = Device->CreateCommandAllocator(QueueDesc.Type,
                                              IID_PPV_ARGS(&ProducerAllocator));
    if (SUCCEEDED(Result))
      Result =
          Device->CreateCommandList(0, QueueDesc.Type, ProducerAllocator.Get(),
                                    nullptr, IID_PPV_ARGS(&ProducerList));
    if (FAILED(Result))
      return report("Create cross-queue producer objects", Result);
    D3D12_RESOURCE_BARRIER Activate[2]{};
    for (UINT I = 0; I < 2; ++I) {
      Activate[I].Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
      Activate[I].Aliasing.pResourceAfter = Buffers[I + 1].Get();
    }
    ProducerList->ResourceBarrier(2, Activate);
    if (ComputeProducer) {
      D3D12_RESOURCE_BARRIER Write{};
      Write.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      Write.Transition = {
          Buffers[1].Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
          D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
      ProducerList->ResourceBarrier(1, &Write);
    }
    ProducerList->CopyBufferRegion(Buffers[2].Get(), 0, Upload.Get(), 0, Bytes);
    ProducerList->CopyBufferRegion(Buffers[1].Get(), 0, Upload.Get(), Bytes,
                                   Bytes);
    Result = report("Close cross-queue producer list", ProducerList->Close());
    if (FAILED(Result))
      return Result;
    if (InitiallyNonresident) {
      ComPtr<ID3D12Device3> ResidentDevice;
      Result = Device->QueryInterface(IID_PPV_ARGS(&ResidentDevice));
      if (FAILED(Result))
        return report("Query initial residency interface", Result);
      Result = report("Create initial residency fence",
                      Device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                          IID_PPV_ARGS(&ResidentFence)));
      if (FAILED(Result))
        return Result;
      ID3D12Pageable *Object = Heap.Get();
      Result = report("Enqueue initial heap residency",
                      ResidentDevice->EnqueueMakeResident(
                          D3D12_RESIDENCY_FLAG_DENY_OVERBUDGET, 1, &Object,
                          ResidentFence.Get(), 1));
      if (FAILED(Result))
        return Result;
      Result = report("Producer wait for initial residency",
                      Producer->Wait(ResidentFence.Get(), 1));
      if (FAILED(Result))
        return Result;
    }
    ID3D12CommandList *Commands[] = {ProducerList.Get()};
    Producer->ExecuteCommandLists(1, Commands);
    Result =
        report("Signal producer handoff", Producer->Signal(Fence.Get(), 1));
    if (FAILED(Result))
      return Result;
    if (CycleResidency) {
      Result = waitFence(Fence.Get(), 1);
      if (FAILED(Result))
        return Result;
      ComPtr<ID3D12Device3> ResidentDevice;
      Result = Device->QueryInterface(IID_PPV_ARGS(&ResidentDevice));
      if (FAILED(Result))
        return report("Query placed-buffer residency interface", Result);
      Result = Device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                   IID_PPV_ARGS(&ResidentFence));
      if (FAILED(Result))
        return report("Create placed-buffer residency completion fence",
                      Result);
      ID3D12Pageable *Objects[] = {Heap.Get(), Readback.Get()};
      D3D12_RESIDENCY_PRIORITY Priorities[] = {D3D12_RESIDENCY_PRIORITY_HIGH,
                                               D3D12_RESIDENCY_PRIORITY_LOW};
      Result =
          report("Set mixed residency priorities",
                 ResidentDevice->SetResidencyPriority(2, Objects, Priorities));
      if (SUCCEEDED(Result))
        Result =
            report("Evict mixed pageable objects", Device->Evict(2, Objects));
      if (FAILED(Result))
        return Result;
      std::swap(Objects[0], Objects[1]);
      Result = report("Enqueue mixed pageable objects",
                      ResidentDevice->EnqueueMakeResident(
                          D3D12_RESIDENCY_FLAG_DENY_OVERBUDGET, 2, Objects,
                          ResidentFence.Get(), 1));
      if (FAILED(Result))
        return Result;
    }
    Result = CycleResidency ? report("Queue wait for mixed residency",
                                     Queue->Wait(ResidentFence.Get(), 1))
                            : report("Wait for producer handoff",
                                     Queue->Wait(Fence.Get(), 1));
    if (FAILED(Result)) {
      waitFence(Fence.Get(), 1);
      return Result;
    }
  }
  ID3D12CommandList *Lists[] = {List.Get(), CopyList.Get()};
  Queue->ExecuteCommandLists(CrossQueue ? 2 : 1, Lists);
  Result = waitQueue(Queue.Get(), Fence.Get(), CrossQueue ? 2 : 1);
  if (SUCCEEDED(Result))
    Result = Device->GetDeviceRemovedReason();
  if (FAILED(Result))
    return Result;
  if (ResidentFence && ResidentFence->GetCompletedValue() != 1)
    return report("Placed-buffer residency fence value mismatch", E_FAIL);
  Buffers[2].Reset();
  void *Data = nullptr;
  D3D12_RANGE Read{0, static_cast<SIZE_T>(Desc.Width)};
  Result = Readback->Map(0, &Read, &Data);
  if (FAILED(Result))
    return report("Map placed-buffer readback", Result);
  bool Valid = Data != nullptr;
  if (Data)
    for (UINT64 J = 0; J < Bytes; ++J) {
      auto *Values = static_cast<const unsigned char *>(Data);
      Valid &= Values[J] == (J ? Pattern(0, J) : AliasByte) &&
               Values[Bytes + J] == Pattern(1, J);
    }
  Readback->Unmap(0, &NoRead);
  if (!Valid)
    return report("Placed-buffer alias/copy readback mismatch", E_FAIL);
  return report("Placed-buffer removal status",
                Device->GetDeviceRemovedReason());
}

struct DelayedFenceSignal {
  ID3D12CommandQueue *Queue;
  ID3D12Fence *Fence;
  UINT64 Value;
  HRESULT Result = E_FAIL;
};

DWORD WINAPI signalDelayedFence(void *Argument) {
  auto *Signal = static_cast<DelayedFenceSignal *>(Argument);
  Sleep(100);
  Signal->Result = Signal->Queue->Signal(Signal->Fence, Signal->Value);
  if (FAILED(Signal->Result))
    report("Release failed delayed queue signal",
           Signal->Fence->Signal(Signal->Value));
  return 0;
}

HRESULT exerciseCommands(ID3D12Device *Device,
                         const D3D12_SHADER_BYTECODE *DXIL = nullptr) {
  constexpr char Source[] = "[numthreads(1,1,1)] void main() {}";
  D3D12_ROOT_SIGNATURE_DESC RootDesc{};
  ComPtr<ID3D12RootSignature> Root;
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createComputePipeline(Device, Source, sizeof(Source) - 1,
                                         RootDesc, Root, Pipeline, DXIL);
  if (FAILED(Result))
    return Result;
  for (auto Type :
       {D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_TYPE_COMPUTE,
        D3D12_COMMAND_LIST_TYPE_COPY}) {
    D3D12_COMMAND_QUEUE_DESC QueueDesc{};
    QueueDesc.Type = Type;
    ComPtr<ID3D12CommandQueue> Queue;
    ComPtr<ID3D12CommandAllocator> Allocator;
    ComPtr<ID3D12GraphicsCommandList> List;
    ComPtr<ID3D12Fence> Completion;
    Result =
        report("Create application queue",
               Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue)));
    if (FAILED(Result))
      return Result;
    Result = report("Create command completion fence",
                    Device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                        IID_PPV_ARGS(&Completion)));
    if (FAILED(Result))
      return Result;
    Result =
        report("Create application allocator",
               Device->CreateCommandAllocator(Type, IID_PPV_ARGS(&Allocator)));
    if (FAILED(Result))
      return Result;
    Result = report("Create application list",
                    Device->CreateCommandList(0, Type, Allocator.Get(), nullptr,
                                              IID_PPV_ARGS(&List)));
    if (FAILED(Result))
      return Result;
    for (unsigned Repeat = 0; Repeat != 3; ++Repeat) {
      if (Type != D3D12_COMMAND_LIST_TYPE_COPY) {
        List->SetPipelineState(Pipeline.Get());
        List->SetComputeRootSignature(Root.Get());
        List->Dispatch(2, 3, 1);
      }
      Result = report("Close application list", List->Close());
      if (FAILED(Result))
        return Result;
      ID3D12CommandList *Commands[] = {List.Get()};
      Queue->ExecuteCommandLists(1, Commands);
      Result = waitQueue(Queue.Get(), Completion.Get(), Repeat + 1);
      if (FAILED(Result))
        return Result;
      Result = report("Command execution removal status",
                      Device->GetDeviceRemovedReason());
      if (FAILED(Result))
        return Result;
      if (Repeat != 2) {
        Result = report("Reset application allocator", Allocator->Reset());
        if (FAILED(Result))
          return Result;
        Result = report("Reset application list",
                        List->Reset(Allocator.Get(), nullptr));
        if (FAILED(Result))
          return Result;
      }
    }
  }
  return S_OK;
}

enum class BufferCounterOperation {
  None,
  Increment,
  Decrement,
  Append,
  Consume
};

enum class TextureCopyStateMode { Baseline, Ordinary, Simultaneous, Split };

HRESULT
exerciseFootprintCopies(
    ID3D12Device *Device, bool Ordered, bool TextureStorage, bool ArrayTexture,
    DXGI_FORMAT Format = DXGI_FORMAT_R8G8B8A8_UINT,
    DXGI_FORMAT StorageFormat = DXGI_FORMAT_UNKNOWN, bool SmallPlaced = false,
    TextureCopyStateMode StateMode = TextureCopyStateMode::Baseline,
    D3D12_COMMAND_LIST_TYPE QueueType = D3D12_COMMAND_LIST_TYPE_DIRECT,
    bool MixedHeap = false, bool PredicatedCopies = false) {
  constexpr UINT Bytes = 20480, SourceOffset = 512, DestinationOffset = 1024;
  constexpr UINT DestinationPitch = 512;
  const bool StateHistory = StateMode != TextureCopyStateMode::Baseline;
  const bool Simultaneous = StateMode == TextureCopyStateMode::Simultaneous;
  const bool Split = StateMode == TextureCopyStateMode::Split;
  bool Compressed = Format != DXGI_FORMAT_R8G8B8A8_UINT;
  const UINT Block = Compressed ? 4 : 1;
  const UINT16 MipCount = Compressed ? 5 : 3;
  const UINT UnitBytes =
      Format == DXGI_FORMAT_BC1_UNORM || Format == DXGI_FORMAT_BC1_UNORM_SRGB ||
              Format == DXGI_FORMAT_BC4_UNORM || Format == DXGI_FORMAT_BC4_SNORM
          ? 8
      : Compressed ? 16
                   : 4;
  const UINT SourceWidth = Compressed ? 20 : 19;
  const UINT SourceHeight = Compressed ? 24 : 13;
  const UINT DestinationWidth = Compressed ? 24 : 23;
  const UINT DestinationHeight = Compressed ? 32 : 17;
  const UINT SourcePitch = ArrayTexture ? 512 : 256;
  const UINT SourceSlicePitch = SourcePitch * (SourceHeight / Block);
  const UINT DestinationSlicePitch =
      DestinationPitch * (DestinationHeight / Block);
  std::vector<unsigned char> SourceData(Bytes, 0xa5), Expected(Bytes, 0xcd),
      Written(Bytes, 0);
  for (UINT Z = 0; Z < 2; ++Z)
    for (UINT Y = 0; Y < SourceHeight / Block; ++Y)
      for (UINT X = 0; X < SourceWidth / Block; ++X)
        for (UINT Channel = 0; Channel < UnitBytes; ++Channel)
          SourceData[SourceOffset + Z * SourceSlicePitch + Y * SourcePitch +
                     X * UnitBytes + Channel] =
              static_cast<unsigned char>(X * 17 + Y * 31 + Z * 113 +
                                         Channel * 53);
  D3D12_HEAP_PROPERTIES Heap{};
  Heap.Type = D3D12_HEAP_TYPE_UPLOAD;
  Heap.CreationNodeMask = Heap.VisibleNodeMask = 1;
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Desc.Width = Bytes;
  Desc.Height = Desc.DepthOrArraySize = Desc.MipLevels = 1;
  Desc.SampleDesc.Count = 1;
  Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ComPtr<ID3D12Resource> Upload, Readback;
  HRESULT Result =
      report("Create footprint source",
             Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Desc,
                                             D3D12_RESOURCE_STATE_GENERIC_READ,
                                             nullptr, IID_PPV_ARGS(&Upload)));
  if (FAILED(Result))
    return Result;
  Heap.Type = D3D12_HEAP_TYPE_READBACK;
  Result =
      report("Create footprint destination",
             Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Desc,
                                             D3D12_RESOURCE_STATE_COPY_DEST,
                                             nullptr, IID_PPV_ARGS(&Readback)));
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12Heap> Backing;
  ComPtr<ID3D12Resource> Texture, TextureCopy, Staging;
  const D3D12_RESOURCE_DESC StagingDesc = Desc;
  if (MixedHeap) {
    D3D12_FEATURE_DATA_D3D12_OPTIONS Options{};
    Result = report("Query resource heap tier",
                    Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS,
                                                &Options, sizeof(Options)));
    if (FAILED(Result))
      return Result;
    if (Options.ResourceHeapTier < D3D12_RESOURCE_HEAP_TIER_2)
      return report("Mixed resource heaps require heap tier 2", E_FAIL);
  }
  if (TextureStorage) {
    Heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    Desc.Dimension = ArrayTexture ? D3D12_RESOURCE_DIMENSION_TEXTURE2D
                                  : D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    Desc.Width = SourceWidth;
    Desc.Height = SourceHeight;
    Desc.DepthOrArraySize = 2;
    Desc.MipLevels = MipCount;
    Desc.Format = StorageFormat == DXGI_FORMAT_UNKNOWN ? Format : StorageFormat;
    Desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    if (Simultaneous)
      Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    const auto InitialState = StateHistory ? D3D12_RESOURCE_STATE_COMMON
                                           : D3D12_RESOURCE_STATE_COPY_DEST;
    if (SmallPlaced) {
      Desc.Alignment = D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT;
      auto Info = Device->GetResourceAllocationInfo(0, 1, &Desc);
      constexpr UINT64 HeapSize = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
      if (Info.Alignment != Desc.Alignment || !Info.SizeInBytes ||
          Info.SizeInBytes % Desc.Alignment || Info.SizeInBytes > HeapSize / 2)
        return report("Invalid small texture allocation footprint", E_FAIL);
      // A tier-2 heap also holds the staging buffer in its second 64 KiB.
      D3D12_HEAP_DESC BackingDesc{
          MixedHeap ? 2 * HeapSize : HeapSize, Heap, HeapSize,
          MixedHeap ? D3D12_HEAP_FLAG_ALLOW_ALL_BUFFERS_AND_TEXTURES
                    : D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES};
      Result = Device->CreateHeap(&BackingDesc, IID_PPV_ARGS(&Backing));
      if (SUCCEEDED(Result) && MixedHeap)
        Result = Device->CreatePlacedResource(
            Backing.Get(), HeapSize, &StagingDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&Staging));
      if (SUCCEEDED(Result))
        Result = Device->CreatePlacedResource(Backing.Get(), 0, &Desc,
                                              D3D12_RESOURCE_STATE_COPY_DEST,
                                              nullptr, IID_PPV_ARGS(&Texture));
      if (SUCCEEDED(Result))
        Result =
            Device->CreatePlacedResource(Backing.Get(), Info.SizeInBytes, &Desc,
                                         D3D12_RESOURCE_STATE_COPY_DEST,
                                         nullptr, IID_PPV_ARGS(&TextureCopy));
      if (FAILED(Result))
        return report("Create small placed texture pair", Result);
      // A committed small texture gets an implicit heap of its 4 KiB size.
      for (bool Custom : {false, true}) {
        D3D12_HEAP_PROPERTIES SmallHeap = Heap;
        if (Custom)
          SmallHeap =
              Device->GetCustomHeapProperties(0, D3D12_HEAP_TYPE_UPLOAD);
        ComPtr<ID3D12Resource> Committed;
        Result = report("Create small committed texture",
                        Device->CreateCommittedResource(
                            &SmallHeap, D3D12_HEAP_FLAG_NONE, &Desc,
                            D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                            IID_PPV_ARGS(&Committed)));
        if (FAILED(Result))
          return Result;
      }
    } else {
      Result = report("Create mipmapped copy texture",
                      Device->CreateCommittedResource(
                          &Heap, D3D12_HEAP_FLAG_NONE, &Desc, InitialState,
                          nullptr, IID_PPV_ARGS(&Texture)));
      if (SUCCEEDED(Result))
        Result = report("Create whole texture copy destination",
                        Device->CreateCommittedResource(
                            &Heap, D3D12_HEAP_FLAG_NONE, &Desc, InitialState,
                            nullptr, IID_PPV_ARGS(&TextureCopy)));
    }
    if (FAILED(Result))
      return Result;
    if (Compressed) {
      std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> Footprints(2 * MipCount);
      std::vector<UINT> Rows(2 * MipCount);
      std::vector<UINT64> RowBytes(2 * MipCount);
      UINT64 Total = 0;
      Device->GetCopyableFootprints(&Desc, 0, 2 * MipCount, SourceOffset,
                                    Footprints.data(), Rows.data(),
                                    RowBytes.data(), &Total);
      bool Valid = Total <= Bytes;
      for (UINT I = 0; I < Footprints.size(); ++I) {
        UINT Width = std::max(1u, SourceWidth >> (I % MipCount));
        UINT Height = std::max(1u, SourceHeight >> (I % MipCount));
        Valid &=
            Rows[I] == (Height + Block - 1) / Block &&
            RowBytes[I] == UINT64((Width + Block - 1) / Block) * UnitBytes &&
            Footprints[I].Footprint.Width ==
                (Width + Block - 1) / Block * Block &&
            Footprints[I].Footprint.Height ==
                (Height + Block - 1) / Block * Block &&
            Footprints[I].Footprint.Depth == 1 &&
            Footprints[I].Footprint.RowPitch == 256 &&
            Footprints[I].Offset % 512 == 0;
      }
      if (!Valid)
        return report("BC copyable footprint block geometry mismatch", E_FAIL);
    }
  }
  D3D12_RANGE NoRead{0, 0}, Full{0, Bytes};
  void *Memory = nullptr;
  for (auto *Resource : {Upload.Get(), Readback.Get()}) {
    Result = report("Map footprint seed", Resource->Map(0, &NoRead, &Memory));
    if (FAILED(Result))
      return Result;
    if (Memory)
      std::memcpy(Memory,
                  Resource == Upload.Get() ? SourceData.data()
                                           : Expected.data(),
                  Bytes);
    Resource->Unmap(0, &Full);
    if (!Memory)
      return report("Missing footprint seed mapping", E_FAIL);
  }
  ComPtr<ID3D12CommandQueue> Queue, Producer;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  std::array<ComPtr<ID3D12CommandAllocator>, 2> StageAllocators;
  std::array<ComPtr<ID3D12GraphicsCommandList>, 2> StageLists;
  D3D12_COMMAND_QUEUE_DESC QueueDesc{};
  QueueDesc.Type = QueueType;
  Result = report("Create footprint queue",
                  Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue)));
  if (StateHistory && SUCCEEDED(Result)) {
    QueueDesc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
    Result =
        report("Create state-history upload queue",
               Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Producer)));
  }
  if (SUCCEEDED(Result))
    Result = report("Create footprint allocator",
                    Device->CreateCommandAllocator(QueueDesc.Type,
                                                   IID_PPV_ARGS(&Allocator)));
  if (SUCCEEDED(Result))
    Result =
        report("Create footprint list",
               Device->CreateCommandList(0, QueueDesc.Type, Allocator.Get(),
                                         nullptr, IID_PPV_ARGS(&List)));
  if (FAILED(Result))
    return Result;
  auto FinishStage = [&](UINT Index) {
    HRESULT Status = List->Close();
    if (FAILED(Status))
      return report("Close state-history stage", Status);
    StageLists[Index] = std::move(List);
    StageAllocators[Index] = std::move(Allocator);
    Status =
        Device->CreateCommandAllocator(QueueType, IID_PPV_ARGS(&Allocator));
    if (SUCCEEDED(Status))
      Status = Device->CreateCommandList(0, QueueType, Allocator.Get(), nullptr,
                                         IID_PPV_ARGS(&List));
    return report("Create next state-history stage", Status);
  };
  auto TransitionCopy = [&](D3D12_RESOURCE_STATES Before,
                            D3D12_RESOURCE_STATES After,
                            D3D12_RESOURCE_BARRIER_FLAGS Flags) {
    const UINT Count = MipCount * (ArrayTexture ? 2 : 1);
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Flags = Flags;
    Barrier.Transition.pResource = TextureCopy.Get();
    Barrier.Transition.StateBefore = Before;
    Barrier.Transition.StateAfter = After;
    for (UINT I = 0; I < Count; ++I) {
      Barrier.Transition.Subresource = I;
      List->ResourceBarrier(1, &Barrier);
    }
  };
  D3D12_TEXTURE_COPY_LOCATION Source{}, Destination{};
  Source.pResource = Upload.Get();
  Destination.pResource = Readback.Get();
  Source.Type = Destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  Source.PlacedFootprint.Offset = SourceOffset;
  Destination.PlacedFootprint.Offset = DestinationOffset;
  Source.PlacedFootprint.Footprint = {Format, SourceWidth, SourceHeight, 2,
                                      SourcePitch};
  Destination.PlacedFootprint.Footprint = {
      Format, DestinationWidth, DestinationHeight, 2, DestinationPitch};
  if (TextureStorage) {
    if (SmallPlaced) {
      D3D12_RESOURCE_BARRIER Alias{};
      Alias.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
      Alias.Aliasing.pResourceAfter = Texture.Get();
      List->ResourceBarrier(1, &Alias);
      Alias.Aliasing.pResourceAfter = TextureCopy.Get();
      List->ResourceBarrier(1, &Alias);
    }
    if (Staging) {
      List->CopyBufferRegion(Staging.Get(), 0, Upload.Get(), 0, Bytes);
      D3D12_RESOURCE_BARRIER Barrier{};
      Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      Barrier.Transition = {
          Staging.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
          D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
      List->ResourceBarrier(1, &Barrier);
      Source.pResource = Staging.Get();
    }
    D3D12_TEXTURE_COPY_LOCATION Target{};
    Target.pResource = Texture.Get();
    Target.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    for (UINT Layer = 0; Layer < (ArrayTexture ? 2u : 1u); ++Layer) {
      auto Input = Source;
      Input.PlacedFootprint.Offset += Layer * SourceSlicePitch;
      if (ArrayTexture)
        Input.PlacedFootprint.Footprint.Depth = 1;
      Target.SubresourceIndex = Layer * MipCount;
      List->CopyTextureRegion(&Target, 0, 0, 0, &Input, nullptr);
      for (UINT Mip = 1; Mip < MipCount; ++Mip) {
        Target.SubresourceIndex = Layer * MipCount + Mip;
        Input = Source;
        UINT SourceRow =
            Compressed ? std::min(Mip * 2, SourceHeight / Block - 1) : Mip * 2;
        Input.PlacedFootprint.Offset +=
            Layer * SourceSlicePitch + SourceRow * SourcePitch;
        Input.PlacedFootprint.Footprint.Width =
            (std::max(1u, SourceWidth >> Mip) + Block - 1) / Block * Block;
        Input.PlacedFootprint.Footprint.Height =
            (std::max(1u, SourceHeight >> Mip) + Block - 1) / Block * Block;
        Input.PlacedFootprint.Footprint.Depth = 1;
        List->CopyTextureRegion(&Target, 0, 0, 0, &Input, nullptr);
      }
      Input = {};
    }
    if (MixedHeap) {
      // Stock WARP preserves discarded contents; the readback verifies it.
      List->DiscardResource(Texture.Get(), nullptr);
      const D3D12_DISCARD_REGION FirstMip{0, nullptr, 0, 1};
      List->DiscardResource(Texture.Get(), &FirstMip);
      List->DiscardResource(Staging.Get(), nullptr);
    }
    if (PredicatedCopies) {
      // The upload prefix is nonzero, so NOT_EQUAL_ZERO suppresses copies
      // that would overwrite the filled texture with the unfilled copy.
      D3D12_RESOURCE_BARRIER Flip{};
      Flip.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      Flip.Transition = {
          TextureCopy.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
          D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
      List->ResourceBarrier(1, &Flip);
      List->SetPredication(Upload.Get(), 0,
                           D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
      List->CopyResource(Texture.Get(), TextureCopy.Get());
      D3D12_TEXTURE_COPY_LOCATION Clobber{}, Unfilled{};
      Clobber.pResource = Texture.Get();
      Clobber.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      Unfilled = Clobber;
      Unfilled.pResource = TextureCopy.Get();
      List->CopyTextureRegion(&Clobber, 0, 0, 0, &Unfilled, nullptr);
      // EQUAL_ZERO is false here, so the whole copy below must still run.
      List->SetPredication(Upload.Get(), 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
      std::swap(Flip.Transition.StateBefore, Flip.Transition.StateAfter);
      List->ResourceBarrier(1, &Flip);
    }
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Transition.pResource = Texture.Get();
    Barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    Barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    Barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    if (StateHistory) {
      Result = FinishStage(0);
      if (FAILED(Result))
        return Result;
    } else
      List->ResourceBarrier(1, &Barrier);
    List->CopyResource(TextureCopy.Get(), Texture.Get());
    if (PredicatedCopies)
      List->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    Barrier.Transition.pResource = TextureCopy.Get();
    if (StateHistory) {
      if (!Simultaneous)
        TransitionCopy(D3D12_RESOURCE_STATE_COPY_DEST,
                       D3D12_RESOURCE_STATE_COPY_SOURCE,
                       Split ? D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY
                             : D3D12_RESOURCE_BARRIER_FLAG_NONE);
      Result = FinishStage(1);
      if (FAILED(Result))
        return Result;
    } else
      List->ResourceBarrier(1, &Barrier);
    Source = {};
    Source.pResource = TextureCopy.Get();
    Source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  }
  std::vector<bool> SplitEnded(MipCount * (ArrayTexture ? 2 : 1), false);
  auto EndSourceSplit = [&] {
    if (!Split || SplitEnded[Source.SubresourceIndex])
      return;
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_END_ONLY;
    Barrier.Transition = {TextureCopy.Get(), Source.SubresourceIndex,
                          D3D12_RESOURCE_STATE_COPY_DEST,
                          D3D12_RESOURCE_STATE_COPY_SOURCE};
    List->ResourceBarrier(1, &Barrier);
    SplitEnded[Source.SubresourceIndex] = true;
  };
  auto UpdateExpected = [&](UINT X, UINT Y, UINT Z, const D3D12_BOX &Box) {
    for (UINT Slice = Box.front; Slice < Box.back; ++Slice)
      for (UINT Row = Box.top / Block; Row < (Box.bottom + Block - 1) / Block;
           ++Row) {
        const UINT Offset =
            DestinationOffset +
            (Z + Slice - Box.front) * DestinationSlicePitch +
            (Y / Block + Row - Box.top / Block) * DestinationPitch +
            X / Block * UnitBytes;
        const UINT Size =
            (Box.right - Box.left + Block - 1) / Block * UnitBytes;
        std::memcpy(Expected.data() + Offset,
                    SourceData.data() + SourceOffset +
                        Slice * SourceSlicePitch + Row * SourcePitch +
                        Box.left / Block * UnitBytes,
                    Size);
        std::fill_n(Written.data() + Offset, Size, 1);
      }
  };
  const UINT FullX = Compressed ? 4 : 2, FullY = Compressed ? 4 : 3;
  if (ArrayTexture)
    for (UINT Layer = 0; Layer < 2; ++Layer) {
      Source.SubresourceIndex = Layer * MipCount;
      EndSourceSplit();
      List->CopyTextureRegion(&Destination, FullX, FullY, Layer, &Source,
                              nullptr);
      UpdateExpected(FullX, FullY, Layer,
                     {0, 0, Layer, SourceWidth, SourceHeight, Layer + 1});
    }
  else {
    EndSourceSplit();
    List->CopyTextureRegion(&Destination, FullX, FullY, 0, &Source, nullptr);
    UpdateExpected(FullX, FullY, 0, {0, 0, 0, SourceWidth, SourceHeight, 2});
  }
  D3D12_BOX Box =
      Compressed ? D3D12_BOX{4, 4, 1, 12, 12, 2} : D3D12_BOX{4, 2, 1, 11, 8, 2};
  D3D12_BOX ExpectedBox = Box;
  if (ArrayTexture) {
    Source.SubresourceIndex = MipCount;
    Box.front = 0;
    Box.back = 1;
  }
  const UINT RegionX = Compressed ? 8 : 3, RegionY = Compressed ? 12 : 5;
  EndSourceSplit();
  List->CopyTextureRegion(&Destination, RegionX, RegionY, 0, &Source, &Box);
  UpdateExpected(RegionX, RegionY, 0, ExpectedBox);
  if (TextureStorage)
    for (UINT Layer = 0; Layer < (ArrayTexture ? 2u : 1u); ++Layer)
      for (UINT Mip = 1; Mip < MipCount; ++Mip) {
        Source.SubresourceIndex = Layer * MipCount + Mip;
        UINT MipX = Compressed ? 8 : 4 + Mip * 2;
        UINT MipY = Compressed ? 12 + Mip * 4 : 2 + Mip * 2;
        UINT SourceRow =
            Compressed ? std::min(Mip * 2, SourceHeight / Block - 1) : Mip * 2;
        EndSourceSplit();
        List->CopyTextureRegion(&Destination, MipX, MipY,
                                ArrayTexture ? Layer : 1, &Source, nullptr);
        UpdateExpected(
            MipX, MipY, ArrayTexture ? Layer : 1,
            {0, SourceRow * Block, Layer,
             (std::max(1u, SourceWidth >> Mip) + Block - 1) / Block * Block,
             SourceRow * Block +
                 (std::max(1u, SourceHeight >> Mip) + Block - 1) / Block *
                     Block,
             Layer + 1});
      }
  if (StateHistory && !Simultaneous)
    TransitionCopy(D3D12_RESOURCE_STATE_COPY_SOURCE,
                   D3D12_RESOURCE_STATE_COMMON,
                   D3D12_RESOURCE_BARRIER_FLAG_NONE);
  Box = {};
  Source.PlacedFootprint.Footprint = {};
  Destination.PlacedFootprint.Footprint = {};
  Result = report("Close footprint list", List->Close());
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12Fence> Completion, Gate;
  Result = report(
      "Create footprint completion",
      Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Completion)));
  if (Ordered && SUCCEEDED(Result))
    Result = report(
        "Create footprint gate",
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Gate)));
  if (FAILED(Result))
    return Result;
  for (UINT Repeat = 0; Repeat < (StateHistory && !Ordered ? 3u : 1u);
       ++Repeat) {
    const unsigned char Salt = static_cast<unsigned char>(Repeat * 0x3d);
    if (Repeat)
      for (auto *Resource : {Upload.Get(), Readback.Get()}) {
        Result = report("Map state-history replay seed",
                        Resource->Map(0, &NoRead, &Memory));
        if (FAILED(Result))
          return Result;
        if (Memory)
          for (UINT I = 0; I < Bytes; ++I)
            static_cast<unsigned char *>(Memory)[I] =
                Resource == Upload.Get() ? SourceData[I] ^ Salt : 0xcd;
        Resource->Unmap(0, &Full);
        if (!Memory)
          return report("Missing state-history replay seed mapping", E_FAIL);
      }
    if (Ordered) {
      auto *Held = StateHistory ? Producer.Get() : Queue.Get();
      Result = report("Hold footprint queue", Held->Wait(Gate.Get(), 1));
      if (FAILED(Result))
        return Result;
    }
    const UINT64 CompletionValue = StateHistory ? 2 * Repeat + 2 : 1;
    if (StateHistory) {
      ID3D12CommandList *UploadLists[] = {StageLists[0].Get()};
      Producer->ExecuteCommandLists(1, UploadLists);
      Result = report("Signal state-history upload",
                      Producer->Signal(Completion.Get(), CompletionValue - 1));
      if (SUCCEEDED(Result))
        Result = report("Wait for state-history upload",
                        Queue->Wait(Completion.Get(), CompletionValue - 1));
      if (FAILED(Result)) {
        if (Ordered)
          report("Release failed state-history gate", Gate->Signal(1));
        return Result;
      }
      ID3D12CommandList *CopyLists[] = {StageLists[1].Get()};
      Queue->ExecuteCommandLists(1, CopyLists);
    }
    ID3D12CommandList *Lists[] = {List.Get()};
    Queue->ExecuteCommandLists(1, Lists);
    Result = report("Signal footprint completion",
                    Queue->Signal(Completion.Get(), CompletionValue));
    if (Ordered) {
      HRESULT MapResult =
          report("Map held footprint output", Readback->Map(0, &Full, &Memory));
      bool Untouched = SUCCEEDED(MapResult) && Memory;
      if (Untouched)
        for (UINT I = 0; I < Bytes; ++I)
          Untouched &= static_cast<const unsigned char *>(Memory)[I] == 0xcd;
      if (SUCCEEDED(MapResult))
        Readback->Unmap(0, &NoRead);
      List.Reset();
      Allocator.Reset();
      for (auto &Stage : StageLists)
        Stage.Reset();
      for (auto &Stage : StageAllocators)
        Stage.Reset();
      HRESULT Released = report("Release footprint gate", Gate->Signal(1));
      if (FAILED(Released))
        return Released;
      if (FAILED(MapResult))
        return MapResult;
      if (!Untouched)
        return report("Footprint copy ran before its queue gate", E_FAIL);
    }
    if (FAILED(Result))
      return Result;
    Result = waitFence(Completion.Get(), CompletionValue);
    if (SUCCEEDED(Result))
      Result =
          report("Footprint removal status", Device->GetDeviceRemovedReason());
    if (SUCCEEDED(Result))
      Result = report("Map footprint output", Readback->Map(0, &Full, &Memory));
    if (FAILED(Result))
      return Result;
    bool Valid = Memory != nullptr;
    if (Memory)
      for (UINT I = 0; I < Bytes; ++I)
        Valid &= static_cast<const unsigned char *>(Memory)[I] ==
                 (Expected[I] ^ (Written[I] ? Salt : 0));
    Readback->Unmap(0, &NoRead);
    if (!Valid)
      return report("Pitched footprint bytes or guards mismatch", E_FAIL);
    Result =
        report("Map footprint source check", Upload->Map(0, &Full, &Memory));
    if (FAILED(Result))
      return Result;
    Valid = Memory != nullptr;
    if (Memory)
      for (UINT I = 0; I < Bytes; ++I)
        Valid &= static_cast<const unsigned char *>(Memory)[I] ==
                 (SourceData[I] ^ Salt);
    Upload->Unmap(0, &NoRead);
    if (!Valid)
      return report("Pitched footprint copy modified source storage", E_FAIL);
  }
  std::printf(
      "Pitched footprint rows/slices, regions, guards and lifetime PASS "
      "(texture=%u array=%u state-history=%u simultaneous=%u split=%u)\n",
      TextureStorage, ArrayTexture, StateHistory, Simultaneous, Split);
  return S_OK;
}

HRESULT exerciseTimestampQueries(ID3D12Device *Device,
                                 D3D12_COMMAND_LIST_TYPE Type, bool Ordered,
                                 bool Reference, bool Snapshot, bool NotEqual,
                                 bool CrossQueue, bool SameType) {
  bool Copy = Type == D3D12_COMMAND_LIST_TYPE_COPY;
  if (Copy) {
    D3D12_FEATURE_DATA_D3D12_OPTIONS3 Options{};
    HRESULT Result =
        report("Check copy-queue timestamps",
               Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3,
                                           &Options, sizeof(Options)));
    if (FAILED(Result))
      return Result;
    if (!Options.CopyQueueTimestampQueriesSupported)
      return report("Missing copy-queue timestamp support", E_FAIL);
  }
  ComPtr<ID3D12CommandQueue> Queue;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  D3D12_COMMAND_QUEUE_DESC QueueDesc{};
  QueueDesc.Type = Type;
  HRESULT Result =
      report("Create timestamp queue",
             Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue)));
  if (FAILED(Result))
    return Result;
  UINT64 Frequency = 0, GpuClock = 0, CpuClock = 0;
  LARGE_INTEGER CpuFrequency{}, CalibrationBefore{}, CalibrationAfter{};
  if (!QueryPerformanceFrequency(&CpuFrequency) ||
      !QueryPerformanceCounter(&CalibrationBefore))
    return report("Read timestamp CPU clock", E_FAIL);
  Result = report("Get timestamp frequency",
                  Queue->GetTimestampFrequency(&Frequency));
  if (SUCCEEDED(Result))
    Result = report("Get timestamp clock calibration",
                    Queue->GetClockCalibration(&GpuClock, &CpuClock));
  if (FAILED(Result))
    return Result;
  if (!QueryPerformanceCounter(&CalibrationAfter))
    return report("Read timestamp calibration bound", E_FAIL);
  if (Frequency != static_cast<UINT64>(CpuFrequency.QuadPart) ||
      GpuClock < static_cast<UINT64>(CalibrationBefore.QuadPart) ||
      GpuClock > static_cast<UINT64>(CalibrationAfter.QuadPart) ||
      CpuClock < static_cast<UINT64>(CalibrationBefore.QuadPart) ||
      CpuClock > static_cast<UINT64>(CalibrationAfter.QuadPart))
    return report("WARP timestamp clock domain mismatch", E_FAIL);
  Result = report(
      "Create timestamp allocator",
      Device->CreateCommandAllocator(QueueDesc.Type, IID_PPV_ARGS(&Allocator)));
  if (SUCCEEDED(Result))
    Result =
        report("Create timestamp list",
               Device->CreateCommandList(0, QueueDesc.Type, Allocator.Get(),
                                         nullptr, IID_PPV_ARGS(&List)));
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12QueryHeap> Queries;
  D3D12_QUERY_HEAP_DESC QueryDesc{};
  QueryDesc.Type = Copy ? D3D12_QUERY_HEAP_TYPE_COPY_QUEUE_TIMESTAMP
                        : D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
  QueryDesc.Count = 6;
  QueryDesc.NodeMask = 1;
  Result = report("Create timestamp query heap",
                  Device->CreateQueryHeap(&QueryDesc, IID_PPV_ARGS(&Queries)));
  if (FAILED(Result))
    return Result;
  constexpr UINT Bytes = 64;
  D3D12_RESOURCE_DESC BufferDesc{};
  BufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  BufferDesc.Width = Bytes;
  BufferDesc.Height = 1;
  BufferDesc.DepthOrArraySize = 1;
  BufferDesc.MipLevels = 1;
  BufferDesc.SampleDesc.Count = 1;
  BufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  D3D12_HEAP_PROPERTIES Heap{};
  Heap.CreationNodeMask = Heap.VisibleNodeMask = 1;
  ComPtr<ID3D12Resource> Upload, Readback, PredicateBuffer;
  Heap.Type = D3D12_HEAP_TYPE_UPLOAD;
  Result = report(
      "Create timestamp source",
      Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &BufferDesc,
                                      D3D12_RESOURCE_STATE_GENERIC_READ,
                                      nullptr, IID_PPV_ARGS(&Upload)));
  Heap.Type = D3D12_HEAP_TYPE_READBACK;
  if (SUCCEEDED(Result))
    Result = report("Create timestamp output",
                    Device->CreateCommittedResource(
                        &Heap, D3D12_HEAP_FLAG_NONE, &BufferDesc,
                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                        IID_PPV_ARGS(&Readback)));
  if (Snapshot && SUCCEEDED(Result)) {
    Heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    Result = report("Create predicate snapshot buffer",
                    Device->CreateCommittedResource(
                        &Heap, D3D12_HEAP_FLAG_NONE, &BufferDesc,
                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                        IID_PPV_ARGS(&PredicateBuffer)));
  }
  if (FAILED(Result))
    return Result;
  std::array<unsigned char, Bytes> Source;
  Source.fill(0xcd);
  std::memset(Source.data(), 0, sizeof(UINT64));
  D3D12_RANGE NoRead{0, 0}, Full{0, Bytes};
  void *Memory = nullptr;
  Result = report("Map timestamp source", Upload->Map(0, &NoRead, &Memory));
  if (FAILED(Result))
    return Result;
  bool Valid = Memory != nullptr;
  if (Memory)
    std::memcpy(Memory, Source.data(), Bytes);
  Upload->Unmap(0, &Full);
  if (!Valid)
    return report("Missing timestamp source mapping", E_FAIL);
  Result =
      report("Map timestamp output seed", Readback->Map(0, &NoRead, &Memory));
  if (FAILED(Result))
    return Result;
  Valid = Memory != nullptr;
  if (Memory)
    std::memset(Memory, 0xcd, Bytes);
  Readback->Unmap(0, &Full);
  if (!Valid)
    return report("Missing timestamp output mapping", E_FAIL);
  List->CopyBufferRegion(Readback.Get(), 0, Upload.Get(), 0, Bytes);
  List->EndQuery(Queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
  auto TransitionPredicate = [&](D3D12_RESOURCE_STATES Before,
                                 D3D12_RESOURCE_STATES After) {
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Transition.pResource = PredicateBuffer.Get();
    Barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    Barrier.Transition.StateBefore = Before;
    Barrier.Transition.StateAfter = After;
    List->ResourceBarrier(1, &Barrier);
  };
  if (Snapshot) {
    List->CopyBufferRegion(PredicateBuffer.Get(), 0, Upload.Get(), 0, Bytes);
    TransitionPredicate(D3D12_RESOURCE_STATE_COPY_DEST,
                        D3D12_RESOURCE_STATE_PREDICATION);
  }
  if (!Copy)
    List->SetPredication(Snapshot ? PredicateBuffer.Get() : Upload.Get(), 0,
                         NotEqual ? D3D12_PREDICATION_OP_NOT_EQUAL_ZERO
                                  : D3D12_PREDICATION_OP_EQUAL_ZERO);
  if (Snapshot) {
    TransitionPredicate(D3D12_RESOURCE_STATE_PREDICATION,
                        D3D12_RESOURCE_STATE_COPY_DEST);
    List->ResolveQueryData(Queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1, 1,
                           PredicateBuffer.Get(), 0);
  }
  List->CopyBufferRegion(Readback.Get(), 48, Upload.Get(), 0, sizeof(UINT64));
  List->EndQuery(Queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2);
  // System WARP predicates resolves contrary to the public query contract.
  if (Reference && !Copy)
    List->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
  if (!CrossQueue)
    List->ResolveQueryData(Queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1, 2,
                           Readback.Get(), 8);
  if (!Copy)
    List->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
  List->EndQuery(Queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 4);
  if (!CrossQueue)
    List->ResolveQueryData(Queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 4, 1,
                           Readback.Get(), 32);
  if (Snapshot) {
    TransitionPredicate(D3D12_RESOURCE_STATE_COPY_DEST,
                        D3D12_RESOURCE_STATE_PREDICATION);
    List->SetPredication(PredicateBuffer.Get(), 0,
                         D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
    TransitionPredicate(D3D12_RESOURCE_STATE_PREDICATION,
                        D3D12_RESOURCE_STATE_COPY_DEST);
  }
  Result = report("Close timestamp list", List->Close());
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12GraphicsCommandList> Followup;
  ComPtr<ID3D12CommandQueue> ResolveQueue;
  ComPtr<ID3D12CommandAllocator> ResolveAllocator;
  if (Snapshot) {
    Result =
        report("Create predicate-boundary list",
               Device->CreateCommandList(0, QueueDesc.Type, Allocator.Get(),
                                         nullptr, IID_PPV_ARGS(&Followup)));
    if (FAILED(Result))
      return Result;
    Followup->CopyBufferRegion(Readback.Get(), 56, Upload.Get(), 0,
                               sizeof(UINT64));
    Result = report("Close predicate-boundary list", Followup->Close());
    if (FAILED(Result))
      return Result;
  }
  if (CrossQueue) {
    D3D12_COMMAND_QUEUE_DESC ResolveDesc{};
    ResolveDesc.Type = SameType ? Type
                       : Type == D3D12_COMMAND_LIST_TYPE_COMPUTE
                           ? D3D12_COMMAND_LIST_TYPE_DIRECT
                           : D3D12_COMMAND_LIST_TYPE_COMPUTE;
    Result = report(
        "Create cross-queue timestamp resolver",
        Device->CreateCommandQueue(&ResolveDesc, IID_PPV_ARGS(&ResolveQueue)));
    if (SUCCEEDED(Result))
      Result = report("Create cross-queue timestamp allocator",
                      Device->CreateCommandAllocator(
                          ResolveDesc.Type, IID_PPV_ARGS(&ResolveAllocator)));
    if (SUCCEEDED(Result))
      Result = report("Create cross-queue timestamp list",
                      Device->CreateCommandList(0, ResolveDesc.Type,
                                                ResolveAllocator.Get(), nullptr,
                                                IID_PPV_ARGS(&Followup)));
    if (FAILED(Result))
      return Result;
    UINT64 ResolveFrequency = 0;
    if (!QueryPerformanceCounter(&CalibrationBefore))
      return report("Read resolver calibration lower bound", E_FAIL);
    Result = report("Get resolver timestamp frequency",
                    ResolveQueue->GetTimestampFrequency(&ResolveFrequency));
    if (SUCCEEDED(Result))
      Result = report("Get resolver timestamp calibration",
                      ResolveQueue->GetClockCalibration(&GpuClock, &CpuClock));
    if (FAILED(Result))
      return Result;
    if (!QueryPerformanceCounter(&CalibrationAfter))
      return report("Read resolver calibration upper bound", E_FAIL);
    if (ResolveFrequency != Frequency ||
        GpuClock < static_cast<UINT64>(CalibrationBefore.QuadPart) ||
        GpuClock > static_cast<UINT64>(CalibrationAfter.QuadPart) ||
        CpuClock < static_cast<UINT64>(CalibrationBefore.QuadPart) ||
        CpuClock > static_cast<UINT64>(CalibrationAfter.QuadPart))
      return report("Cross-queue timestamp clock domains mismatch", E_FAIL);
    if (!Reference && !Copy)
      Followup->SetPredication(Upload.Get(), 0,
                               D3D12_PREDICATION_OP_EQUAL_ZERO);
    Followup->ResolveQueryData(Queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1, 2,
                               Readback.Get(), 8);
    Followup->ResolveQueryData(Queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 4, 1,
                               Readback.Get(), 32);
    Result = report("Close cross-queue timestamp resolver", Followup->Close());
    if (FAILED(Result))
      return Result;
  }
  ComPtr<ID3D12Fence> Completion, Gate, ProducerComplete;
  Result = report(
      "Create timestamp completion",
      Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Completion)));
  if (Ordered && SUCCEEDED(Result))
    Result = report(
        "Create timestamp gate",
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Gate)));
  if (CrossQueue && SUCCEEDED(Result))
    Result = report("Create cross-queue timestamp handoff",
                    Device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                        IID_PPV_ARGS(&ProducerComplete)));
  if (FAILED(Result))
    return Result;
  bool Held = false;
  UINT PendingCompletion = 0;
  UINT PendingProducer = 0;
  Result = [&]() -> HRESULT {
    UINT64 Previous = 0;
    for (UINT Iteration = 1; Iteration <= (Ordered ? 1u : 3u); ++Iteration) {
      LARGE_INTEGER Before{}, After{};
      if (Ordered) {
        HRESULT Status =
            report("Hold timestamp queue", Queue->Wait(Gate.Get(), 1));
        if (FAILED(Status))
          return Status;
        Held = true;
      }
      if (!QueryPerformanceCounter(&Before))
        return report("Read timestamp execution lower bound", E_FAIL);
      if (CrossQueue) {
        HRESULT Status =
            report("Wait for timestamp producer",
                   ResolveQueue->Wait(ProducerComplete.Get(), Iteration));
        if (FAILED(Status))
          return Status;
      }
      ID3D12CommandList *Lists[] = {List.Get(), Followup.Get()};
      Queue->ExecuteCommandLists(Snapshot ? 2 : 1, Lists);
      if (CrossQueue) {
        HRESULT Status =
            report("Signal timestamp producer",
                   Queue->Signal(ProducerComplete.Get(), Iteration));
        if (FAILED(Status))
          return Status;
        PendingProducer = Iteration;
        ID3D12CommandList *ResolveLists[] = {Followup.Get()};
        ResolveQueue->ExecuteCommandLists(1, ResolveLists);
      }
      HRESULT Status = report("Signal timestamp completion",
                              (CrossQueue ? ResolveQueue.Get() : Queue.Get())
                                  ->Signal(Completion.Get(), Iteration));
      if (FAILED(Status))
        return Status;
      PendingCompletion = Iteration;
      if (Ordered) {
        Status = report("Map held timestamp output",
                        Readback->Map(0, &Full, &Memory));
        if (FAILED(Status))
          return Status;
        Valid = Memory != nullptr;
        if (Memory)
          for (UINT I = 0; I < Bytes; ++I)
            Valid &= static_cast<const unsigned char *>(Memory)[I] == 0xcd;
        Readback->Unmap(0, &NoRead);
        if (!Valid || Completion->GetCompletedValue() != 0)
          return report("Timestamp queries ran before their queue gate",
                        E_FAIL);
        if (!Reference)
          Queries.Reset();
        List.Reset();
        Followup.Reset();
        Allocator.Reset();
        ResolveAllocator.Reset();
        if (!QueryPerformanceCounter(&Before))
          return report("Read timestamp gate release bound", E_FAIL);
        Status = report("Release timestamp gate", Gate->Signal(1));
        if (FAILED(Status))
          return Status;
        Held = false;
      }
      Status = waitFence(Completion.Get(), Iteration);
      if (FAILED(Status))
        return Status;
      PendingCompletion = 0;
      PendingProducer = 0;
      if (!QueryPerformanceCounter(&After))
        return report("Read timestamp execution upper bound", E_FAIL);
      Status =
          report("Map timestamp results", Readback->Map(0, &Full, &Memory));
      if (FAILED(Status))
        return Status;
      UINT64 Values[3]{};
      auto Expected = Source;
      if (Snapshot || Copy) {
        if (NotEqual || Copy)
          std::memset(Expected.data() + 48, 0, sizeof(UINT64));
        if (Snapshot)
          std::memset(Expected.data() + 56, 0, sizeof(UINT64));
      }
      if (Memory) {
        const auto *Data = static_cast<const unsigned char *>(Memory);
        std::memcpy(Values, Data + 8, 2 * sizeof(UINT64));
        std::memcpy(Values + 2, Data + 32, sizeof(UINT64));
        std::memcpy(Expected.data() + 8, Values, 2 * sizeof(UINT64));
        std::memcpy(Expected.data() + 32, Values + 2, sizeof(UINT64));
      }
      Valid = Memory && std::memcmp(Memory, Expected.data(), Bytes) == 0 &&
              Values[0] >= static_cast<UINT64>(Before.QuadPart) &&
              Values[0] >= Previous && Values[0] <= Values[1] &&
              Values[1] <= Values[2] &&
              Values[2] <= static_cast<UINT64>(After.QuadPart);
      Readback->Unmap(0, &NoRead);
      if (!Valid) {
        std::fprintf(stderr,
                     "Timestamp bounds=%llu..%llu previous=%llu "
                     "values=%llu,%llu,%llu\n",
                     static_cast<UINT64>(Before.QuadPart),
                     static_cast<UINT64>(After.QuadPart), Previous, Values[0],
                     Values[1], Values[2]);
        return report(
            "Timestamp execution, predication, ranges or guards mismatch",
            E_FAIL);
      }
      Previous = Values[2];
    }
    return report("Timestamp removal status", Device->GetDeviceRemovedReason());
  }();
  if (Held) {
    HRESULT Cleanup = report("Release failed timestamp gate", Gate->Signal(1));
    if (FAILED(Cleanup))
      return Cleanup;
  }
  if (PendingCompletion) {
    HRESULT Cleanup = waitFence(Completion.Get(), PendingCompletion);
    if (FAILED(Cleanup))
      return Cleanup;
  }
  if (PendingProducer) {
    HRESULT Cleanup = waitFence(ProducerComplete.Get(), PendingProducer);
    if (FAILED(Cleanup))
      return Cleanup;
  }
  if (FAILED(Result))
    return Result;
  Result = report("Map timestamp source check", Upload->Map(0, &Full, &Memory));
  if (FAILED(Result))
    return Result;
  Valid = Memory && std::memcmp(Memory, Source.data(), Bytes) == 0;
  Upload->Unmap(0, &NoRead);
  if (!Valid)
    return report("Timestamp queries modified their source", E_FAIL);
  std::printf("Timestamp clocks, execution, predication, partial ranges, "
              "replay and lifetime PASS "
              "(type=%u held=%u predicatedResolve=%u earlyHeapRelease=%u "
              "snapshot=%u notEqual=%u crossQueue=%u sameType=%u)\n",
              Type, Ordered, !Reference && !Copy, Ordered && !Reference,
              Snapshot, NotEqual, CrossQueue, SameType);
  return S_OK;
}

HRESULT exercisePipelineStatistics(ID3D12Device *Device, bool Ordered,
                                   bool Reference, bool CrossQueue,
                                   D3D12_QUERY_TYPE Type, bool QueryPredicate) {
  bool Occlusion = Type == D3D12_QUERY_TYPE_OCCLUSION ||
                   Type == D3D12_QUERY_TYPE_BINARY_OCCLUSION;
  bool StreamOutput = Type >= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0 &&
                      Type <= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3;
  static const char Shader[] =
      "RWByteAddressBuffer Output : register(u0);"
      "[numthreads(5,3,2)] void main() { Output.InterlockedAdd(0,1); }";
  D3D12_ROOT_PARAMETER Parameter{};
  Parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  Parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  D3D12_ROOT_SIGNATURE_DESC RootDesc{};
  RootDesc.NumParameters = 1;
  RootDesc.pParameters = &Parameter;
  ComPtr<ID3D12RootSignature> Root;
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createComputePipeline(Device, Shader, sizeof(Shader) - 1,
                                         RootDesc, Root, Pipeline);
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12CommandQueue> Queue, ResolveQueue;
  ComPtr<ID3D12CommandAllocator> Allocator, ResolveAllocator;
  ComPtr<ID3D12GraphicsCommandList> List, Followup;
  D3D12_COMMAND_QUEUE_DESC QueueDesc{};
  QueueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  Result = report("Create statistics queue",
                  Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue)));
  if (SUCCEEDED(Result))
    Result = report("Create statistics allocator",
                    Device->CreateCommandAllocator(QueueDesc.Type,
                                                   IID_PPV_ARGS(&Allocator)));
  if (CrossQueue && SUCCEEDED(Result))
    Result = report(
        "Create statistics resolve queue",
        Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&ResolveQueue)));
  if (CrossQueue && SUCCEEDED(Result))
    Result = report("Create statistics resolve allocator",
                    Device->CreateCommandAllocator(
                        QueueDesc.Type, IID_PPV_ARGS(&ResolveAllocator)));
  if (SUCCEEDED(Result))
    Result =
        report("Create statistics list",
               Device->CreateCommandList(0, QueueDesc.Type, Allocator.Get(),
                                         Pipeline.Get(), IID_PPV_ARGS(&List)));
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12QueryHeap> Queries;
  D3D12_QUERY_HEAP_DESC QueryDesc{};
  QueryDesc.Type = Occlusion      ? D3D12_QUERY_HEAP_TYPE_OCCLUSION
                   : StreamOutput ? D3D12_QUERY_HEAP_TYPE_SO_STATISTICS
                                  : D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS;
  QueryDesc.Count = 4;
  QueryDesc.NodeMask = 1;
  Result = report("Create statistics heap",
                  Device->CreateQueryHeap(&QueryDesc, IID_PPV_ARGS(&Queries)));
  if (FAILED(Result))
    return Result;
  D3D12_INDIRECT_ARGUMENT_DESC Argument{};
  Argument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
  D3D12_COMMAND_SIGNATURE_DESC SignatureDesc{};
  SignatureDesc.ByteStride = sizeof(D3D12_DISPATCH_ARGUMENTS);
  SignatureDesc.NumArgumentDescs = 1;
  SignatureDesc.pArgumentDescs = &Argument;
  ComPtr<ID3D12CommandSignature> Signature;
  Result = report("Create statistics dispatch signature",
                  Device->CreateCommandSignature(&SignatureDesc, nullptr,
                                                 IID_PPV_ARGS(&Signature)));
  if (FAILED(Result))
    return Result;
  constexpr UINT Bytes = 320;
  D3D12_RESOURCE_DESC BufferDesc{};
  BufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  BufferDesc.Width = Bytes;
  BufferDesc.Height = 1;
  BufferDesc.DepthOrArraySize = 1;
  BufferDesc.MipLevels = 1;
  BufferDesc.SampleDesc.Count = 1;
  BufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  D3D12_HEAP_PROPERTIES Heap{};
  Heap.Type = D3D12_HEAP_TYPE_READBACK;
  ComPtr<ID3D12Resource> Readback, Upload, Counter;
  Result = report(
      "Create statistics output",
      Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &BufferDesc,
                                      D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                      IID_PPV_ARGS(&Readback)));
  Heap.Type = D3D12_HEAP_TYPE_UPLOAD;
  BufferDesc.Width = 64;
  if (SUCCEEDED(Result))
    Result = report("Create statistics arguments",
                    Device->CreateCommittedResource(
                        &Heap, D3D12_HEAP_FLAG_NONE, &BufferDesc,
                        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                        IID_PPV_ARGS(&Upload)));
  if (FAILED(Result))
    return Result;
  Heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  constexpr UINT PredicateOffset = 8;
  using StatisticsData = D3D12_QUERY_DATA_PIPELINE_STATISTICS;
  constexpr UINT IAPredicate =
      PredicateOffset + offsetof(StatisticsData, IAVertices);
  constexpr UINT CSPredicate =
      PredicateOffset + offsetof(StatisticsData, CSInvocations);
  if (QueryPredicate)
    BufferDesc.Width = PredicateOffset + sizeof(StatisticsData);
  BufferDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  Result = report(
      "Create statistics invocation counter",
      Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &BufferDesc,
                                      D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr,
                                      IID_PPV_ARGS(&Counter)));
  if (FAILED(Result))
    return Result;
  std::array<unsigned char, 64> Source{};
  UINT Count = 3;
  D3D12_DISPATCH_ARGUMENTS Dispatches[] = {{1, 2, 1}, {0, 2, 1}, {2, 1, 3}};
  std::memcpy(Source.data() + 8, &Count, sizeof(Count));
  std::memcpy(Source.data() + 16, Dispatches, sizeof(Dispatches));
  constexpr UINT NonzeroOffset = 56;
  Source[NonzeroOffset] = 1;
  D3D12_RANGE NoRead{0, 0}, Full{0, Bytes};
  void *Memory = nullptr;
  Result = report("Map statistics arguments", Upload->Map(0, &NoRead, &Memory));
  if (FAILED(Result))
    return Result;
  bool Valid = Memory != nullptr;
  if (Memory)
    std::memcpy(Memory, Source.data(), Source.size());
  D3D12_RANGE Written{0, Source.size()};
  Upload->Unmap(0, &Written);
  if (!Valid)
    return report("Missing statistics argument memory", E_FAIL);
  D3D12_RESOURCE_BARRIER CounterBarrier{};
  CounterBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  CounterBarrier.Transition.pResource = Counter.Get();
  CounterBarrier.Transition.Subresource =
      D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  CounterBarrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
  CounterBarrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
  List->ResourceBarrier(1, &CounterBarrier);
  List->CopyBufferRegion(Counter.Get(), 0, Upload.Get(), 0, sizeof(UINT));
  if (QueryPredicate) {
    // Overwrite the last replay's predicates with the opposite decisions.
    List->CopyBufferRegion(Counter.Get(), IAPredicate, Upload.Get(),
                           NonzeroOffset, sizeof(UINT64));
    List->CopyBufferRegion(Counter.Get(), CSPredicate, Upload.Get(), 0,
                           sizeof(UINT64));
  }
  CounterBarrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
  CounterBarrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
  List->ResourceBarrier(1, &CounterBarrier);
  List->SetComputeRootSignature(Root.Get());
  List->SetComputeRootUnorderedAccessView(0, Counter->GetGPUVirtualAddress());
  List->BeginQuery(Queries.Get(), Type, 1);
  List->Dispatch(2, 3, 1);
  List->BeginQuery(Queries.Get(), Type, 2);
  List->SetPredication(Upload.Get(), 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
  List->Dispatch(4, 1, 1);
  List->EndQuery(Queries.Get(), Type, 2);
  List->BeginQuery(Queries.Get(), Type, 3);
  List->Dispatch(5, 1, 1);
  List->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
  List->ExecuteIndirect(Signature.Get(), 3, Upload.Get(), 16, Upload.Get(), 8);
  List->Dispatch(0, 4, 1);
  List->EndQuery(Queries.Get(), Type, 3);
  List->EndQuery(Queries.Get(), Type, 1);
  CounterBarrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
  CounterBarrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
  List->ResourceBarrier(1, &CounterBarrier);
  List->SetPredication(Upload.Get(), 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
  Result = report("Close statistics begin list", List->Close());
  if (FAILED(Result))
    return Result;
  Result = report("Create statistics followup",
                  Device->CreateCommandList(
                      0, QueueDesc.Type,
                      CrossQueue ? ResolveAllocator.Get() : Allocator.Get(),
                      Pipeline.Get(), IID_PPV_ARGS(&Followup)));
  if (FAILED(Result))
    return Result;
  // New lists reset predication; completed queries can resolve in another list.
  Followup->CopyBufferRegion(Readback.Get(), 304, Counter.Get(), 0,
                             sizeof(UINT));
  if (!Reference)
    Followup->SetPredication(Upload.Get(), 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
  Followup->ResolveQueryData(Queries.Get(), Type, 1, 2, Readback.Get(), 8);
  Followup->ResolveQueryData(Queries.Get(), Type, 3, 1, Readback.Get(), 192);
  if (QueryPredicate) {
    constexpr auto CopyAndPredicate =
        D3D12_RESOURCE_STATE_COPY_SOURCE | D3D12_RESOURCE_STATE_PREDICATION;
    CounterBarrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    CounterBarrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    Followup->ResourceBarrier(1, &CounterBarrier);
    Followup->ResolveQueryData(Queries.Get(), Type, 1, 1, Counter.Get(),
                               PredicateOffset);
    CounterBarrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    CounterBarrier.Transition.StateAfter = CopyAndPredicate;
    Followup->ResourceBarrier(1, &CounterBarrier);
    Followup->SetPredication(Counter.Get(), IAPredicate,
                             D3D12_PREDICATION_OP_EQUAL_ZERO);
    Followup->CopyBufferRegion(Readback.Get(), 288, Counter.Get(), 0,
                               sizeof(UINT));
    Followup->SetPredication(Counter.Get(), CSPredicate,
                             D3D12_PREDICATION_OP_EQUAL_ZERO);
    Followup->CopyBufferRegion(Readback.Get(), 296, Counter.Get(), 0,
                               sizeof(UINT));
    Followup->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    CounterBarrier.Transition.StateBefore = CopyAndPredicate;
    CounterBarrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    Followup->ResourceBarrier(1, &CounterBarrier);
  }
  Result = report("Close statistics end list", Followup->Close());
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12Fence> Completion, Gate, ProducerComplete;
  Result = report(
      "Create statistics completion",
      Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Completion)));
  if (Ordered && SUCCEEDED(Result))
    Result = report(
        "Create statistics gate",
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Gate)));
  if (CrossQueue && SUCCEEDED(Result))
    Result = report("Create statistics producer completion",
                    Device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                        IID_PPV_ARGS(&ProducerComplete)));
  if (FAILED(Result))
    return Result;
  std::array<unsigned char, Bytes> Expected;
  Expected.fill(0xcd);
  D3D12_QUERY_DATA_PIPELINE_STATISTICS Statistics{};
  // Stock WARP counts suppressed dispatches despite the scalar shader oracle.
  UINT64 ExpectedStatistics[] = {Reference ? 690u : 420u, Reference ? 120u : 0u,
                                 Reference ? 390u : 240u};
  Statistics.CSInvocations = ExpectedStatistics[0];
  std::memcpy(Expected.data() + 8, &Statistics, sizeof(Statistics));
  Statistics.CSInvocations = ExpectedStatistics[1];
  std::memcpy(Expected.data() + 8 + sizeof(Statistics), &Statistics,
              sizeof(Statistics));
  Statistics.CSInvocations = ExpectedStatistics[2];
  std::memcpy(Expected.data() + 192, &Statistics, sizeof(Statistics));
  if (Occlusion || StreamOutput) {
    Expected.fill(0xcd);
    size_t ResultSize =
        StreamOutput ? sizeof(D3D12_QUERY_DATA_SO_STATISTICS) : sizeof(UINT64);
    std::memset(Expected.data() + 8, 0, 2 * ResultSize);
    std::memset(Expected.data() + 192, 0, ResultSize);
  }
  UINT ExpectedInvocations = 420;
  std::memcpy(Expected.data() + 304, &ExpectedInvocations,
              sizeof(ExpectedInvocations));
  if (QueryPredicate)
    std::memcpy(Expected.data() + 296, &ExpectedInvocations,
                sizeof(ExpectedInvocations));
  bool Held = false;
  UINT PendingCompletion = 0;
  UINT PendingProducer = 0;
  Result = [&]() -> HRESULT {
    for (UINT Iteration = 1; Iteration <= (Ordered ? 1u : 3u); ++Iteration) {
      HRESULT Status =
          report("Reset statistics guards", Readback->Map(0, &NoRead, &Memory));
      if (FAILED(Status))
        return Status;
      Valid = Memory != nullptr;
      if (Memory)
        std::memset(Memory, 0xcd, Bytes);
      Readback->Unmap(0, &Full);
      if (!Valid)
        return report("Missing statistics output memory", E_FAIL);
      if (Ordered) {
        Status = report("Hold statistics queue", Queue->Wait(Gate.Get(), 1));
        if (FAILED(Status))
          return Status;
        Held = true;
      }
      ID3D12CommandList *Lists[] = {List.Get(), Followup.Get()};
      Queue->ExecuteCommandLists(CrossQueue ? 1 : 2, Lists);
      if (CrossQueue) {
        Status = report("Signal statistics producer",
                        Queue->Signal(ProducerComplete.Get(), Iteration));
        if (FAILED(Status))
          return Status;
        PendingProducer = Iteration;
        Status = report("Wait for statistics producer",
                        ResolveQueue->Wait(ProducerComplete.Get(), Iteration));
        if (FAILED(Status))
          return Status;
        ID3D12CommandList *ResolveLists[] = {Followup.Get()};
        ResolveQueue->ExecuteCommandLists(1, ResolveLists);
      }
      Status = report("Signal statistics completion",
                      (CrossQueue ? ResolveQueue.Get() : Queue.Get())
                          ->Signal(Completion.Get(), Iteration));
      if (FAILED(Status))
        return Status;
      PendingCompletion = Iteration;
      if (Ordered) {
        Status = report("Map held statistics output",
                        Readback->Map(0, &Full, &Memory));
        if (FAILED(Status))
          return Status;
        Valid = Memory != nullptr;
        if (Memory)
          for (UINT I = 0; I < Bytes; ++I)
            Valid &= static_cast<const unsigned char *>(Memory)[I] == 0xcd;
        Readback->Unmap(0, &NoRead);
        if (!Valid || Completion->GetCompletedValue() != 0 ||
            (CrossQueue && ProducerComplete->GetCompletedValue() != 0))
          return report("Statistics executed before queue gate", E_FAIL);
        if (!Reference) {
          Queries.Reset();
          List.Reset();
          Followup.Reset();
          Allocator.Reset();
          ResolveAllocator.Reset();
          Signature.Reset();
          Pipeline.Reset();
          Root.Reset();
        }
        Status = report("Release statistics gate", Gate->Signal(1));
        if (FAILED(Status))
          return Status;
        Held = false;
      }
      Status = waitFence(Completion.Get(), Iteration);
      if (FAILED(Status))
        return Status;
      PendingCompletion = 0;
      PendingProducer = 0;
      Status =
          report("Map statistics results", Readback->Map(0, &Full, &Memory));
      if (FAILED(Status))
        return Status;
      Valid = Memory && std::memcmp(Memory, Expected.data(), Bytes) == 0;
      if (!Valid && Memory && !Occlusion) {
        D3D12_QUERY_DATA_PIPELINE_STATISTICS Actual[3]{};
        std::memcpy(Actual, static_cast<char *>(Memory) + 8,
                    2 * sizeof(Statistics));
        std::memcpy(Actual + 2, static_cast<char *>(Memory) + 192,
                    sizeof(Statistics));
        std::fprintf(stderr,
                     "Statistics CS invocations=%llu,%llu,%llu "
                     "expected=%llu,%llu,%llu\n",
                     Actual[0].CSInvocations, Actual[1].CSInvocations,
                     Actual[2].CSInvocations, ExpectedStatistics[0],
                     ExpectedStatistics[1], ExpectedStatistics[2]);
        UINT ActualInvocations = 0;
        std::memcpy(&ActualInvocations, static_cast<char *>(Memory) + 304,
                    sizeof(ActualInvocations));
        std::fprintf(stderr, "Shader invocation counter=%u expected=420\n",
                     ActualInvocations);
      }
      Readback->Unmap(0, &NoRead);
      if (!Valid)
        return report("Statistics logical counts, ranges or guards mismatch",
                      E_FAIL);
    }
    return report("Statistics removal status",
                  Device->GetDeviceRemovedReason());
  }();
  if (Held) {
    HRESULT Cleanup = report("Release failed statistics gate", Gate->Signal(1));
    if (FAILED(Cleanup))
      return Cleanup;
  }
  if (PendingCompletion) {
    HRESULT Cleanup = waitFence(Completion.Get(), PendingCompletion);
    if (FAILED(Cleanup))
      return Cleanup;
  }
  if (PendingProducer) {
    HRESULT Cleanup = waitFence(ProducerComplete.Get(), PendingProducer);
    if (FAILED(Cleanup))
      return Cleanup;
  }
  if (FAILED(Result))
    return Result;
  Result =
      report("Map statistics source check", Upload->Map(0, &Written, &Memory));
  if (FAILED(Result))
    return Result;
  Valid = Memory && std::memcmp(Memory, Source.data(), Source.size()) == 0;
  Upload->Unmap(0, &NoRead);
  if (!Valid)
    return report("Statistics modified their arguments", E_FAIL);
  std::printf(
      "Interval query type=%u logical dispatch/indirect counts, scalar atomic "
      "oracle, zero work, "
      "predication, cross-list resolves, partial ranges, guards, replay "
      "and lifetime PASS (held=%u predicatedResolve=%u earlyRelease=%u "
      "referenceCountsSuppressed=%u crossQueue=%u)\n",
      static_cast<UINT>(Type), Ordered, !Reference, Ordered && !Reference,
      !Occlusion && Reference, CrossQueue);
  return S_OK;
}

enum class UAVHistoryKind { BufferAlias, Texture, TextureAlias };

HRESULT exerciseUAVHistory(ID3D12Device *Device,
                           const D3D12_SHADER_BYTECODE &Input, bool Legacy,
                           D3D12_COMMAND_LIST_TYPE ProducerType,
                           D3D12_COMMAND_LIST_TYPE ConsumerType, bool GlobalUAV,
                           bool GlobalAlias, bool Ordered, UAVHistoryKind Kind,
                           bool Reference) {
  const bool Texture = Kind != UAVHistoryKind::BufferAlias;
  const bool TextureAlias = Kind == UAVHistoryKind::TextureAlias;
  const UINT DataBytes = Texture ? 8192u : 256u;
  constexpr UINT OutputBytes = 512;
  const UINT Bytes = DataBytes + OutputBytes;
  constexpr UINT DataOrigin = 16, OutputOrigin = 32;
  D3D12_DESCRIPTOR_RANGE Range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 0};
  D3D12_ROOT_PARAMETER Parameters[2]{};
  Parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  Parameters[0].DescriptorTable = {1, &Range};
  Parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  Parameters[1].Constants = {0, 0, 4};
  D3D12_ROOT_SIGNATURE_DESC RootDesc{2, Parameters, 0, nullptr,
                                     D3D12_ROOT_SIGNATURE_FLAG_NONE};
  ComPtr<ID3D12RootSignature> Root;
  ComPtr<ID3D12PipelineState> Pipeline;
  const D3D_SHADER_MACRO Defines[] = {{"TEXTURE", Texture ? "1" : "0"},
                                      {nullptr, nullptr}};
  HRESULT Result = createComputePipeline(
      Device, static_cast<const char *>(Input.pShaderBytecode),
      Input.BytecodeLength, RootDesc, Root, Pipeline, Legacy ? nullptr : &Input,
      "cs_5_1", Defines);
  if (FAILED(Result))
    return Result;
  D3D12_HEAP_PROPERTIES Properties{};
  Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
  Properties.CreationNodeMask = Properties.VisibleNodeMask = 1;
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Desc.Width = DataBytes;
  Desc.Height = Desc.DepthOrArraySize = Desc.MipLevels = 1;
  Desc.SampleDesc.Count = 1;
  Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT Footprints[4]{};
  if (Texture) {
    Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    Desc.Width = Desc.Height = 8;
    Desc.DepthOrArraySize = Desc.MipLevels = 2;
    Desc.Format = DXGI_FORMAT_R32_UINT;
    Desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    UINT64 Total = 0;
    Device->GetCopyableFootprints(&Desc, 0, 4, 0, Footprints, nullptr, nullptr,
                                  &Total);
    if (!Total || Total > DataBytes)
      return report("Invalid UAV history texture footprints", E_FAIL);
    for (UINT I = 0; I < 4; ++I) {
      const auto &Footprint = Footprints[I].Footprint;
      const UINT Width = I & 1 ? 4u : 8u;
      if (Footprint.Format != DXGI_FORMAT_R32_UINT ||
          Footprint.Width != Width || Footprint.Height != Width ||
          Footprint.Depth != 1 || Footprint.RowPitch < Width * sizeof(UINT) ||
          Footprint.RowPitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT ||
          Footprints[I].Offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT ||
          (I && Footprints[I].Offset <
                    Footprints[I - 1].Offset +
                        UINT64(Footprints[I - 1].Footprint.RowPitch) *
                            Footprints[I - 1].Footprint.Height) ||
          Footprints[I].Offset + UINT64(Footprint.RowPitch) * Width > DataBytes)
        return report("Unexpected UAV history texture footprint", E_FAIL);
    }
  }
  auto Info = Device->GetResourceAllocationInfo(0, 1, &Desc);
  if (!Info.SizeInBytes || Info.SizeInBytes == UINT64_MAX ||
      Info.Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT ||
      Info.SizeInBytes != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)
    return report("Invalid UAV alias allocation footprint", E_FAIL);
  D3D12_HEAP_DESC HeapDesc{Info.SizeInBytes, Properties, Info.Alignment,
                           Texture
                               ? D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES
                               : D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS};
  if (TextureAlias)
    HeapDesc.Flags |= D3D12_HEAP_FLAG_SHARED;
  ComPtr<ID3D12Heap> Backing;
  ComPtr<ID3D12Resource> Data[2], Output, Upload, Readback;
  Result = Device->CreateHeap(&HeapDesc, IID_PPV_ARGS(&Backing));
  for (UINT I = 0; I < (Kind == UAVHistoryKind::Texture ? 1u : 2u); ++I)
    if (SUCCEEDED(Result))
      Result = Device->CreatePlacedResource(Backing.Get(), 0, &Desc,
                                            D3D12_RESOURCE_STATE_COMMON,
                                            nullptr, IID_PPV_ARGS(&Data[I]));
  if (Kind == UAVHistoryKind::Texture)
    Data[1] = Data[0];
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Desc.Height = Desc.DepthOrArraySize = Desc.MipLevels = 1;
  Desc.Format = DXGI_FORMAT_UNKNOWN;
  Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  Desc.Width = OutputBytes;
  if (SUCCEEDED(Result))
    Result = Device->CreateCommittedResource(&Properties, D3D12_HEAP_FLAG_NONE,
                                             &Desc, D3D12_RESOURCE_STATE_COMMON,
                                             nullptr, IID_PPV_ARGS(&Output));
  Desc.Width = Bytes;
  Desc.Flags = D3D12_RESOURCE_FLAG_NONE;
  Properties.Type = D3D12_HEAP_TYPE_UPLOAD;
  if (SUCCEEDED(Result))
    Result = Device->CreateCommittedResource(
        &Properties, D3D12_HEAP_FLAG_NONE, &Desc,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&Upload));
  Properties.Type = D3D12_HEAP_TYPE_READBACK;
  if (SUCCEEDED(Result))
    Result = Device->CreateCommittedResource(
        &Properties, D3D12_HEAP_FLAG_NONE, &Desc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&Readback));
  if (FAILED(Result))
    return report("Create UAV alias storage", Result);
  if (!Texture &&
      (!Data[0]->GetGPUVirtualAddress() ||
       Data[0]->GetGPUVirtualAddress() != Data[1]->GetGPUVirtualAddress()))
    return report("UAV placements do not alias", E_FAIL);
  ComPtr<ID3D12DescriptorHeap> Sources, Views;
  D3D12_DESCRIPTOR_HEAP_DESC ViewDesc{};
  ViewDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  ViewDesc.NumDescriptors = 4;
  Result = Device->CreateDescriptorHeap(&ViewDesc, IID_PPV_ARGS(&Sources));
  ViewDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  if (SUCCEEDED(Result))
    Result = Device->CreateDescriptorHeap(&ViewDesc, IID_PPV_ARGS(&Views));
  if (FAILED(Result))
    return report("Create UAV alias descriptors", Result);
  const UINT Increment =
      Device->GetDescriptorHandleIncrementSize(ViewDesc.Type);
  for (UINT I = 0; I < 4; ++I) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC View{};
    View.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    View.Format = DXGI_FORMAT_R32_TYPELESS;
    View.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    View.Buffer.FirstElement = (I & 1 ? OutputOrigin : DataOrigin) / 4;
    View.Buffer.NumElements =
        (I & 1 ? OutputBytes - OutputOrigin : DataBytes - DataOrigin) / 4;
    if (Texture && !(I & 1)) {
      View = {};
      View.Format = DXGI_FORMAT_R32_UINT;
      View.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
      View.Texture2DArray = {1, 1, 1, 0};
    }
    auto Handle = Sources->GetCPUDescriptorHandleForHeapStart();
    Handle.ptr += I * Increment;
    Device->CreateUnorderedAccessView(I & 1 ? Output.Get() : Data[I / 2].Get(),
                                      nullptr, &View, Handle);
    if (Texture && !(I & 1))
      View.Texture2DArray = {0, 0, 1, 0};
    else
      View.Buffer.FirstElement = 0;
    Handle = Views->GetCPUDescriptorHandleForHeapStart();
    Handle.ptr += I * Increment;
    Device->CreateUnorderedAccessView(nullptr, nullptr, &View, Handle);
  }
  ComPtr<ID3D12CommandQueue> Queues[2];
  ComPtr<ID3D12CommandAllocator> Allocators[2];
  ComPtr<ID3D12GraphicsCommandList> Lists[2];
  ComPtr<ID3D12Fence> Completion, Gate;
  const D3D12_COMMAND_LIST_TYPE Types[] = {ProducerType, ConsumerType};
  for (UINT I = 0; I < 2 && SUCCEEDED(Result); ++I) {
    D3D12_COMMAND_QUEUE_DESC QueueDesc{};
    QueueDesc.Type = Types[I];
    Result = Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queues[I]));
    if (SUCCEEDED(Result))
      Result = Device->CreateCommandAllocator(Types[I],
                                              IID_PPV_ARGS(&Allocators[I]));
    if (SUCCEEDED(Result))
      Result =
          Device->CreateCommandList(0, Types[I], Allocators[I].Get(),
                                    Pipeline.Get(), IID_PPV_ARGS(&Lists[I]));
  }
  if (SUCCEEDED(Result))
    Result = Device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                 IID_PPV_ARGS(&Completion));
  if (SUCCEEDED(Result) && Ordered)
    Result = Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Gate));
  if (FAILED(Result))
    return report("Create UAV alias command objects", Result);
  auto Transition = [](ID3D12GraphicsCommandList *List,
                       ID3D12Resource *Resource, D3D12_RESOURCE_STATES Before,
                       D3D12_RESOURCE_STATES After) {
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Transition = {Resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          Before, After};
    List->ResourceBarrier(1, &Barrier);
  };
  auto AliasBarrier = [&](ID3D12GraphicsCommandList *List,
                          ID3D12Resource *Before, ID3D12Resource *After) {
    if (Kind == UAVHistoryKind::Texture)
      return;
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
    Barrier.Aliasing = {GlobalAlias ? nullptr : Before,
                        GlobalAlias ? nullptr : After};
    List->ResourceBarrier(1, &Barrier);
  };
  auto CopyTexture = [&](ID3D12GraphicsCommandList *List, bool Read) {
    for (UINT I = 0; I < 4; ++I) {
      D3D12_TEXTURE_COPY_LOCATION Image{}, Buffer{};
      Image.pResource = Data[Read ? 1 : 0].Get();
      Image.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      Image.SubresourceIndex = I;
      Buffer.pResource = Read ? Readback.Get() : Upload.Get();
      Buffer.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      Buffer.PlacedFootprint = Footprints[I];
      List->CopyTextureRegion(Read ? &Buffer : &Image, 0, 0, 0,
                              Read ? &Image : &Buffer, nullptr);
    }
  };
  for (UINT I = 0; I < 2; ++I) {
    auto *List = Lists[I].Get();
    const UINT Initial = TextureAlias ? 0u : I;
    AliasBarrier(List, I ? Data[TextureAlias ? 1 : 0].Get() : nullptr,
                 Data[Initial].Get());
    if (!I) {
      if (Texture)
        CopyTexture(List, false);
      else
        List->CopyBufferRegion(Data[0].Get(), 0, Upload.Get(), 0, DataBytes);
      List->CopyBufferRegion(Output.Get(), 0, Upload.Get(), DataBytes,
                             OutputBytes);
    }
    Transition(List, Data[Initial].Get(),
               I ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Transition(List, Output.Get(),
               I ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto *Heap = Views.Get();
    List->SetDescriptorHeaps(1, &Heap);
    List->SetComputeRootSignature(Root.Get());
    auto Handle = Views->GetGPUDescriptorHandleForHeapStart();
    Handle.ptr += Initial * 2 * Increment;
    List->SetComputeRootDescriptorTable(0, Handle);
    for (UINT Phase = 2 * I; Phase < 2 * I + 2; ++Phase) {
      if (TextureAlias && (Phase & 1)) {
        // Identical shared-heap textures inherit in compatible COMMON states.
        Transition(List, Data[0].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_COMMON);
        AliasBarrier(List, Data[0].Get(), Data[1].Get());
        Transition(List, Data[1].Get(), D3D12_RESOURCE_STATE_COMMON,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Handle = Views->GetGPUDescriptorHandleForHeapStart();
        Handle.ptr += 2 * Increment;
        List->SetComputeRootDescriptorTable(0, Handle);
      }
      List->SetComputeRoot32BitConstant(1, Phase, 0);
      List->Dispatch(2, 1, 1);
      D3D12_RESOURCE_BARRIER Barrier{};
      Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
      Barrier.UAV.pResource =
          GlobalUAV ? nullptr : Data[TextureAlias ? Phase & 1 : I].Get();
      List->ResourceBarrier(1, &Barrier);
    }
    if (!I && Texture)
      Transition(List, Data[TextureAlias ? 1 : 0].Get(),
                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                 D3D12_RESOURCE_STATE_COMMON);
    if (I) {
      for (auto *Resource : {Data[1].Get(), Output.Get()})
        Transition(List, Resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
      if (Texture) {
        CopyTexture(List, true);
        Transition(List, Data[1].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                   D3D12_RESOURCE_STATE_COMMON);
      } else
        List->CopyBufferRegion(Readback.Get(), 0, Data[1].Get(), 0, DataBytes);
      List->CopyBufferRegion(Readback.Get(), DataBytes, Output.Get(), 0,
                             OutputBytes);
      AliasBarrier(List, Data[1].Get(), Data[0].Get());
    }
    Result = List->Close();
    if (FAILED(Result))
      return report("Close UAV alias history list", Result);
  }
  Device->CopyDescriptorsSimple(4, Views->GetCPUDescriptorHandleForHeapStart(),
                                Sources->GetCPUDescriptorHandleForHeapStart(),
                                ViewDesc.Type);
  Sources.Reset();
  D3D12_RANGE None{0, 0}, Full{0, Bytes};
  std::vector<UINT> Seed(Bytes / sizeof(UINT)), Expected(Seed.size());
  void *Memory = nullptr;
  bool Held = false;
  UINT64 Pending = 0;
  Result = [&]() -> HRESULT {
    for (UINT Repeat = 0; Repeat < (Ordered ? 1u : 3u); ++Repeat) {
      std::fill(Seed.begin(), Seed.end(), 0xcdcdcdcdu);
      for (UINT I = 0; I < DataBytes / sizeof(UINT); ++I)
        Seed[I] = 0x12340000u + Repeat * 31 + I * 17;
      HRESULT Status = Upload->Map(0, &None, &Memory);
      if (FAILED(Status))
        return report("Map UAV alias upload", Status);
      if (Memory)
        std::memcpy(Memory, Seed.data(), Bytes);
      Upload->Unmap(0, &Full);
      if (!Memory)
        return report("Missing UAV alias upload mapping", E_FAIL);
      Status = Readback->Map(0, &None, &Memory);
      if (FAILED(Status))
        return report("Map UAV alias readback seed", Status);
      if (Memory)
        std::memset(Memory, 0xa5, Bytes);
      Readback->Unmap(0, &Full);
      if (!Memory)
        return report("Missing UAV alias readback mapping", E_FAIL);
      if (Ordered) {
        Status = Queues[0]->Wait(Gate.Get(), 1);
        if (FAILED(Status))
          return report("Hold UAV alias producer", Status);
        Held = true;
      }
      const UINT64 Value = 2 * Repeat + 2;
      ID3D12CommandList *Producer[] = {Lists[0].Get()};
      Queues[0]->ExecuteCommandLists(1, Producer);
      Status = Queues[0]->Signal(Completion.Get(), Value - 1);
      if (SUCCEEDED(Status)) {
        Pending = Value - 1;
        Status = Queues[1]->Wait(Completion.Get(), Value - 1);
      }
      if (FAILED(Status))
        return report("Hand off UAV alias producer", Status);
      ID3D12CommandList *Consumer[] = {Lists[1].Get()};
      Queues[1]->ExecuteCommandLists(1, Consumer);
      Status = Queues[1]->Signal(Completion.Get(), Value);
      if (FAILED(Status))
        return report("Signal UAV alias completion", Status);
      Pending = Value;
      if (Ordered) {
        Status = Readback->Map(0, &Full, &Memory);
        if (FAILED(Status))
          return report("Map held UAV alias readback", Status);
        bool Untouched = Memory && Completion->GetCompletedValue() == 0;
        if (Memory)
          for (UINT I = 0; I < Bytes; ++I)
            Untouched &= static_cast<const unsigned char *>(Memory)[I] == 0xa5;
        Readback->Unmap(0, &None);
        if (!Untouched)
          return report("UAV alias commands ran before their gate", E_FAIL);
        for (auto &List : Lists)
          List.Reset();
        for (auto &Allocator : Allocators)
          Allocator.Reset();
        if (!Reference) {
          Pipeline.Reset();
          Root.Reset();
        }
        Status = Gate->Signal(1);
        if (FAILED(Status))
          return report("Release UAV alias gate", Status);
        Held = false;
      }
      Status = waitFence(Completion.Get(), Value);
      if (FAILED(Status))
        return Status;
      Pending = 0;
      Status = Device->GetDeviceRemovedReason();
      if (FAILED(Status))
        return report("UAV alias device status", Status);
      Expected = Seed;
      if (Texture) {
        std::fill_n(Expected.begin(), DataBytes / sizeof(UINT), 0xa5a5a5a5u);
        for (const auto &Placement : Footprints)
          for (UINT Y = 0; Y < Placement.Footprint.Height; ++Y) {
            const UINT64 Offset =
                (Placement.Offset + UINT64(Y) * Placement.Footprint.RowPitch) /
                sizeof(UINT);
            std::copy_n(Seed.begin() + Offset, Placement.Footprint.Width,
                        Expected.begin() + Offset);
          }
      }
      for (UINT Lane = 0; Lane < 10; ++Lane) {
        const UINT64 Index =
            Texture ? (Footprints[3].Offset +
                       UINT64(Lane / 4) * Footprints[3].Footprint.RowPitch) /
                              sizeof(UINT) +
                          Lane % 4
                    : DataOrigin / 4 + Lane;
        UINT ResultValue = Seed[Index];
        for (UINT Phase = 0; Phase < 4; ++Phase) {
          ResultValue = ResultValue * 3 + Phase + 1;
          Expected[(DataBytes + OutputOrigin) / 4 + Phase * 16 + Lane] =
              ResultValue;
        }
        Expected[Index] = ResultValue;
      }
      Status = Readback->Map(0, &Full, &Memory);
      if (FAILED(Status))
        return report("Map UAV alias results", Status);
      bool Valid = Memory && !std::memcmp(Memory, Expected.data(), Bytes);
      Readback->Unmap(0, &None);
      if (!Valid)
        return report("UAV alias payload or guard mismatch", E_FAIL);
      Status = Upload->Map(0, &Full, &Memory);
      if (FAILED(Status))
        return report("Map UAV alias source verification", Status);
      Valid = Memory && !std::memcmp(Memory, Seed.data(), Bytes);
      Upload->Unmap(0, &None);
      if (!Valid)
        return report("UAV alias commands modified upload storage", E_FAIL);
    }
    return S_OK;
  }();
  if (Held) {
    HRESULT Cleanup = report("Release failed UAV alias gate", Gate->Signal(1));
    if (FAILED(Cleanup))
      return Cleanup;
  }
  if (Pending) {
    HRESULT Cleanup = waitFence(Completion.Get(), Pending);
    if (FAILED(Cleanup))
      return Cleanup;
  }
  if (SUCCEEDED(Result))
    std::printf("Shader UAV history, queue handoff, replay and guards PASS "
                "(texture=%u texture-alias=%u global-uav=%u global-alias=%u "
                "held=%u)\n",
                Texture, TextureAlias, GlobalUAV, GlobalAlias, Ordered);
  return Result;
}

enum class BufferAtomicWorkload { LaneOwned, Contention, Publication };

HRESULT exerciseBufferAtomics(ID3D12Device *Device,
                              const D3D12_SHADER_BYTECODE &Input, bool Legacy,
                              bool Typed, D3D12_COMMAND_LIST_TYPE Type,
                              bool Ordered, bool Reference,
                              BufferAtomicWorkload Workload) {
  bool Contended = Workload == BufferAtomicWorkload::Contention;
  bool Publication = Workload == BufferAtomicWorkload::Publication;
  bool Extended = Workload != BufferAtomicWorkload::LaneOwned;
  constexpr UINT Bytes = 1024, Phases = 3, ResultBytes = Phases * 3 * Bytes;
  D3D12_DESCRIPTOR_RANGE Range{};
  Range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
  Range.NumDescriptors = 3;
  D3D12_ROOT_PARAMETER Parameter{};
  Parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  Parameter.DescriptorTable = {1, &Range};
  D3D12_ROOT_SIGNATURE_DESC RootDesc{};
  RootDesc.NumParameters = 1;
  RootDesc.pParameters = &Parameter;
  ComPtr<ID3D12RootSignature> Root;
  ComPtr<ID3D12PipelineState> Pipeline;
  const D3D_SHADER_MACRO Defines[] = {{"TYPED", Typed ? "1" : "0"},
                                      {"PUBLICATION", Publication ? "1" : "0"},
                                      {nullptr, nullptr}};
  HRESULT Result = createComputePipeline(
      Device, static_cast<const char *>(Input.pShaderBytecode),
      Input.BytecodeLength, RootDesc, Root, Pipeline, Legacy ? nullptr : &Input,
      "cs_5_1", Extended ? Defines : nullptr);
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12Resource> Upload, Readback, State[2], Output;
  D3D12_HEAP_PROPERTIES Heap{};
  Heap.CreationNodeMask = Heap.VisibleNodeMask = 1;
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Desc.Height = Desc.DepthOrArraySize = Desc.MipLevels = 1;
  Desc.SampleDesc.Count = 1;
  Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  auto CreateBuffer = [&](D3D12_HEAP_TYPE Type, UINT Size,
                          D3D12_RESOURCE_STATES Initial,
                          ComPtr<ID3D12Resource> &Buffer) {
    Heap.Type = Type;
    Desc.Width = Size;
    Desc.Flags = Type == D3D12_HEAP_TYPE_DEFAULT
                     ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
                     : D3D12_RESOURCE_FLAG_NONE;
    return Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Desc,
                                           Initial, nullptr,
                                           IID_PPV_ARGS(&Buffer));
  };
  Result = CreateBuffer(D3D12_HEAP_TYPE_UPLOAD, Bytes,
                        D3D12_RESOURCE_STATE_GENERIC_READ, Upload);
  if (SUCCEEDED(Result))
    Result = CreateBuffer(D3D12_HEAP_TYPE_READBACK, ResultBytes,
                          D3D12_RESOURCE_STATE_COPY_DEST, Readback);
  for (UINT Binding = 0; Binding < 3 && SUCCEEDED(Result); ++Binding)
    Result = CreateBuffer(D3D12_HEAP_TYPE_DEFAULT, Bytes,
                          D3D12_RESOURCE_STATE_COPY_SOURCE,
                          Binding == 2 ? Output : State[Binding]);
  if (FAILED(Result))
    return report("Create buffer-atomic storage", Result);
  std::array<UINT, Bytes / sizeof(UINT)> Seed;
  Seed.fill(42);
  D3D12_RANGE None{0, 0}, Full{0, Bytes}, All{0, ResultBytes};
  void *Memory = nullptr;
  Result = Upload->Map(0, &None, &Memory);
  if (FAILED(Result))
    return report("Map buffer-atomic upload", Result);
  if (Memory)
    std::memcpy(Memory, Seed.data(), Bytes);
  Upload->Unmap(0, &Full);
  if (!Memory)
    return report("Missing buffer-atomic upload", E_FAIL);
  ComPtr<ID3D12DescriptorHeap> Sources, Heaps[2];
  D3D12_DESCRIPTOR_HEAP_DESC HeapDesc{};
  HeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  HeapDesc.NumDescriptors = 9;
  Result = Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&Sources));
  HeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  for (UINT I = 0; I < 2 && SUCCEEDED(Result); ++I) {
    HeapDesc.NumDescriptors = I ? 3 : 6;
    Result = Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&Heaps[I]));
  }
  if (FAILED(Result))
    return report("Create buffer-atomic descriptor heaps", Result);
  const UINT Increment =
      Device->GetDescriptorHandleIncrementSize(HeapDesc.Type);
  const UINT Origins[2][2] = {{Typed ? 16u : 48u, Typed ? 16u : 24u},
                              {256, Typed ? 256u : 240u}};
  auto SourceHandle = [&](UINT Index) {
    auto Handle = Sources->GetCPUDescriptorHandleForHeapStart();
    Handle.ptr += SIZE_T(Index) * Increment;
    return Handle;
  };
  auto DestinationHandle = [&](UINT Phase) {
    auto Handle =
        Heaps[Phase == 1 ? 1 : 0]->GetCPUDescriptorHandleForHeapStart();
    if (Phase == 2)
      Handle.ptr += 3 * Increment;
    return Handle;
  };
  for (UINT Phase = 0; Phase < Phases; ++Phase)
    for (UINT Binding = 0; Binding < 3; ++Binding) {
      D3D12_UNORDERED_ACCESS_VIEW_DESC View{};
      View.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
      bool Raw = Binding == 2 || (!Typed && Binding == 0);
      View.Format =
          Raw     ? DXGI_FORMAT_R32_TYPELESS
          : Typed ? (Binding ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R32_SINT)
                  : DXGI_FORMAT_UNKNOWN;
      View.Buffer.Flags =
          Raw ? D3D12_BUFFER_UAV_FLAG_RAW : D3D12_BUFFER_UAV_FLAG_NONE;
      UINT Stride = !Raw && !Typed ? 12 : 4;
      View.Buffer.StructureByteStride = Stride == 12 ? 12 : 0;
      View.Buffer.FirstElement =
          Binding == 2 || Phase == 2 ? 0 : Origins[Phase][Binding] / Stride;
      View.Buffer.NumElements = Binding == 2 ? Bytes / 4
                                : Extended   ? (Stride == 12 ? 16 : 32)
                                : Typed      ? 7
                                : Raw        ? 16
                                             : 5;
      ID3D12Resource *Resource = Binding == 2 ? Output.Get()
                                 : Phase == 2 ? nullptr
                                              : State[Binding].Get();
      Device->CreateUnorderedAccessView(Resource, nullptr, &View,
                                        SourceHandle(Phase * 3 + Binding));
    }
  for (UINT Phase = 0; Phase < Phases; ++Phase)
    Device->CopyDescriptorsSimple(3, DestinationHandle(Phase), SourceHandle(6),
                                  HeapDesc.Type);
  ComPtr<ID3D12CommandQueue> Queue;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  ComPtr<ID3D12Fence> Completion, Gate;
  D3D12_COMMAND_QUEUE_DESC QueueDesc{};
  QueueDesc.Type = Type;
  Result = Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandAllocator(QueueDesc.Type,
                                            IID_PPV_ARGS(&Allocator));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandList(0, QueueDesc.Type, Allocator.Get(),
                                       Pipeline.Get(), IID_PPV_ARGS(&List));
  if (SUCCEEDED(Result))
    Result = Device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                 IID_PPV_ARGS(&Completion));
  if (SUCCEEDED(Result) && Ordered)
    Result = Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Gate));
  if (FAILED(Result))
    return report("Create buffer-atomic submission objects", Result);
  auto Transition = [&](D3D12_RESOURCE_STATES Before,
                        D3D12_RESOURCE_STATES After) {
    D3D12_RESOURCE_BARRIER Barriers[3]{};
    UINT I = 0;
    for (auto *Resource : {State[0].Get(), State[1].Get(), Output.Get()}) {
      auto &Barrier = Barriers[I++];
      Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      Barrier.Transition = {Resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            Before, After};
    }
    List->ResourceBarrier(3, Barriers);
  };
  for (UINT Phase = 0; Phase < Phases; ++Phase) {
    Transition(D3D12_RESOURCE_STATE_COPY_SOURCE,
               D3D12_RESOURCE_STATE_COPY_DEST);
    for (auto *Resource : {State[0].Get(), State[1].Get(), Output.Get()})
      List->CopyBufferRegion(Resource, 0, Upload.Get(), 0, Bytes);
    Transition(D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto *Descriptors = Heaps[Phase == 1 ? 1 : 0].Get();
    List->SetDescriptorHeaps(1, &Descriptors);
    List->SetComputeRootSignature(Root.Get());
    auto Handle = Descriptors->GetGPUDescriptorHandleForHeapStart();
    if (Phase == 2)
      Handle.ptr += 3 * Increment;
    List->SetComputeRootDescriptorTable(0, Handle);
    List->Dispatch(Extended ? 2 : 1, 1, 1);
    Transition(D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
    UINT Binding = 0;
    for (auto *Resource : {State[0].Get(), State[1].Get(), Output.Get()})
      List->CopyBufferRegion(Readback.Get(), (Phase * 3 + Binding++) * Bytes,
                             Resource, 0, Bytes);
  }
  Result = List->Close();
  if (FAILED(Result))
    return report("Close buffer-atomic list", Result);
  for (UINT Phase = 0; Phase < Phases; ++Phase)
    Device->CopyDescriptorsSimple(3, DestinationHandle(Phase),
                                  SourceHandle(Phase * 3), HeapDesc.Type);
  std::array<UINT, ResultBytes / sizeof(UINT)> Expected;
  Expected.fill(42);
  for (UINT Phase = 0; !Extended && Phase < Phases; ++Phase) {
    UINT *OutputWords = Expected.data() + (Phase * 3 + 2) * Bytes / 4;
    for (UINT Lane = 0; Lane < 5; ++Lane) {
      UINT Init = 0x80000005u + Lane;
      UINT Old[] = {Init,
                    Init + 3,
                    8 + Lane,
                    24 + Lane,
                    (24 + Lane) ^ 3u,
                    UINT(-7),
                    UINT(-4),
                    0x80000001u,
                    0x02000001u + Lane,
                    0xfffffff0u + Lane,
                    7,
                    0x80000002u,
                    0x80000001u,
                    Lane % 2 ? 42u : UINT_MAX,
                    0,
                    0,
                    0,
                    0,
                    0,
                    0,
                    0,
                    0};
      if (Phase == 2) {
        std::fill(std::begin(Old), std::end(Old), 0);
        Old[13] = Lane % 2 ? 42 : 0;
      }
      UINT Base = 1 + Lane * (Typed ? 23 : 37);
      for (UINT Binding = 0; Binding < (Typed ? 1u : 2u); ++Binding)
        std::copy_n(Old, Typed ? 22 : 18, OutputWords + Base + Binding * 18);
      if (Phase == 2)
        continue;
      for (UINT Binding = 0; Binding < 2; ++Binding) {
        UINT *Words = Expected.data() + (Phase * 3 + Binding) * Bytes / 4;
        UINT Index =
            Origins[Phase][Binding] / 4 + (Typed ? Lane + 1 : Lane * 3 + 1);
        Words[Index] =
            Binding && Typed ? (Lane % 2 ? UINT_MAX : 0) : 0x01000001u + Lane;
        if (!Typed)
          Words[Index + 1] = Lane % 2 ? UINT_MAX : 0;
      }
    }
  }
  if (Publication)
    for (UINT Phase = 0; Phase < Phases; ++Phase)
      for (UINT Group = 0; Group < 2; ++Group)
        for (UINT Lane = 0; Lane < 5; ++Lane) {
          UINT Global = Group * 5 + Lane;
          UINT Next = Group * 5 + (Lane + 1) % 5;
          UINT NextNext = Group * 5 + (Lane + 2) % 5;
          UINT Values[] = {Phase == 2 ? 0u : 100 + Next,
                           Phase == 2 ? 0u : 200 + Next,
                           300 + Next,
                           Phase == 2 ? 0u : 600 + 3 * NextNext,
                           Phase == 2 ? 0u : 500 + Next,
                           400 + Next};
          std::copy(std::begin(Values), std::end(Values),
                    Expected.data() + (Phase * 3 + 2) * Bytes / 4 + 1 +
                        Global * 19);
          if (Phase == 2)
            continue;
          for (UINT Binding = 0; Binding < 2; ++Binding) {
            UINT Index = (Phase * 3 + Binding) * Bytes / 4 +
                         Origins[Phase][Binding] / 4 +
                         (Typed || Binding == 0 ? 1 + Group * 16 + Lane
                                                : (Group * 8 + Lane) * 3 + 2);
            Expected[Index] = Binding ? 500 + Global : 600 + 3 * Next;
          }
        }
  bool Held = false;
  UINT Pending = 0;
  Result = [&]() -> HRESULT {
    for (UINT Iteration = 1; Iteration <= (Ordered ? 1u : 3u); ++Iteration) {
      HRESULT Status = Readback->Map(0, &None, &Memory);
      if (FAILED(Status))
        return report("Map buffer-atomic readback guards", Status);
      bool Valid = Memory != nullptr;
      if (Memory)
        std::fill_n(static_cast<UINT *>(Memory), Expected.size(), 42);
      Readback->Unmap(0, &All);
      if (!Valid)
        return report("Missing buffer-atomic readback", E_FAIL);
      if (Ordered) {
        Status = Queue->Wait(Gate.Get(), 1);
        if (FAILED(Status))
          return report("Hold buffer-atomic queue", Status);
        Held = true;
      }
      ID3D12CommandList *Commands[] = {List.Get()};
      Queue->ExecuteCommandLists(1, Commands);
      Status = Queue->Signal(Completion.Get(), Iteration);
      if (FAILED(Status))
        return report("Signal buffer-atomic completion", Status);
      Pending = Iteration;
      if (Ordered) {
        Status = Readback->Map(0, &All, &Memory);
        if (FAILED(Status))
          return report("Map held buffer-atomic results", Status);
        Valid = Memory != nullptr;
        if (Memory)
          for (UINT I = 0; I < Expected.size(); ++I)
            Valid &= static_cast<const UINT *>(Memory)[I] == 42;
        Readback->Unmap(0, &None);
        if (!Valid || Completion->GetCompletedValue() != 0)
          return report("Buffer atomics executed before release", E_FAIL);
        if (!Reference) {
          List.Reset();
          Allocator.Reset();
          Root.Reset();
          Pipeline.Reset();
        }
        Status = Gate->Signal(1);
        if (FAILED(Status))
          return report("Release buffer-atomic queue", Status);
        Held = false;
      }
      Status = waitFence(Completion.Get(), Iteration);
      if (FAILED(Status))
        return Status;
      Pending = 0;
      Status = Readback->Map(0, &All, &Memory);
      if (FAILED(Status))
        return report("Map buffer-atomic results", Status);
      if (Contended && Memory) {
        const auto *Words = static_cast<const UINT *>(Memory);
        for (UINT Phase = 0; Phase < Phases; ++Phase)
          for (UINT Binding = 0; Binding < 2; ++Binding)
            for (UINT Op = 0; Op < 9; ++Op) {
              UINT StateIndex = (Phase * 3 + Binding) * Bytes / 4 +
                                (Phase == 2 ? 0 : Origins[Phase][Binding]) / 4 +
                                (Typed || Binding == 0 ? 1 + Op : Op * 3 + 2);
              std::array<UINT, 10> Returned;
              for (UINT Lane = 0; Lane < 10; ++Lane)
                Returned[Lane] = Words[(Phase * 3 + 2) * Bytes / 4 + 1 +
                                       Lane * 19 + Binding * 9 + Op];
              std::array<UINT, 1024> Visited{};
              // Exchange/CAS prefixes with the same lanes can retain
              // different values; other operations depend only on the mask.
              auto Serialize = [&](auto &&Self, UINT Mask, UINT Value) -> bool {
                if (Op == 8) {
                  UINT Final = Words[StateIndex];
                  // Each lane stores before observing; exactly one store wins.
                  return (Phase == 2 ? Final == 42
                                     : Final >= 100 && Final < 110) &&
                         std::all_of(Returned.begin(), Returned.end(),
                                     [&](UINT Old) {
                                       return Old == (Phase == 2 ? 0 : Final);
                                     });
                }
                if (Mask == 1023)
                  return Words[StateIndex] == Value;
                UINT Tag = Op < 6 ? 0 : Value == 42 ? 10 : Value - 100;
                if (Visited[Mask] & (1u << Tag))
                  return false;
                Visited[Mask] |= 1u << Tag;
                for (UINT Lane = 0; Lane < 10; ++Lane) {
                  if (Mask & (1u << Lane))
                    continue;
                  if (Returned[Lane] != (Phase == 2 ? 0 : Value))
                    continue;
                  UINT Next = Value;
                  UINT Operand = Op == 0              ? 0x40000000u + Lane
                                 : Op == 1            ? ~(1u << Lane)
                                 : Op == 2 || Op == 3 ? 1u << Lane
                                 : Op == 4 ? (Binding ? Lane : UINT(-5) + Lane)
                                 : Op == 5 && Binding ? 0x80000000u + Lane
                                                      : 100u + Lane;
                  switch (Op) {
                  case 0:
                    Next += Operand;
                    break;
                  case 1:
                    Next &= Operand;
                    break;
                  case 2:
                    Next |= Operand;
                    break;
                  case 3:
                    Next ^= Operand;
                    break;
                  case 4:
                    if (Binding ||
                        (Value & 0x80000000u) == (Operand & 0x80000000u))
                      Next = (std::min)(Value, Operand);
                    else if (Operand & 0x80000000u)
                      Next = Operand;
                    break;
                  case 5:
                    Next = (std::max)(Value, Operand);
                    break;
                  case 6:
                    Next = Operand;
                    break;
                  case 7:
                    if (Value == 42)
                      Next = Operand;
                    break;
                  }
                  if (Self(Self, Mask | (1u << Lane),
                           Phase == 2 ? Value : Next))
                    return true;
                }
                return false;
              };
              if (!Serialize(Serialize, 0, 42)) {
                Readback->Unmap(0, &None);
                return report("No legal buffer-atomic serialization", E_FAIL);
              }
              Returned.fill(0xdeadbeef);
              Visited.fill(0);
              if (Serialize(Serialize, 0, 42)) {
                Readback->Unmap(0, &None);
                return report("Invalid buffer-atomic serialization accepted",
                              E_FAIL);
              }
              Expected[StateIndex] = Words[StateIndex];
              for (UINT Lane = 0; Lane < 10; ++Lane) {
                UINT Index = (Phase * 3 + 2) * Bytes / 4 + 1 + Lane * 19 +
                             Binding * 9 + Op;
                Expected[Index] = Words[Index];
              }
            }
      }
      Valid = Memory && std::memcmp(Memory, Expected.data(), ResultBytes) == 0;
      if (!Valid && Memory)
        for (UINT I = 0; I < Expected.size(); ++I)
          if (static_cast<const UINT *>(Memory)[I] != Expected[I]) {
            std::printf("Buffer-atomic word %u: expected=%08x actual=%08x\n", I,
                        Expected[I], static_cast<const UINT *>(Memory)[I]);
            break;
          }
      Readback->Unmap(0, &None);
      if (!Valid)
        return report("Buffer-atomic result or guard mismatch", E_FAIL);
    }
    return Device->GetDeviceRemovedReason();
  }();
  if (Held) {
    HRESULT Cleanup = Gate->Signal(1);
    if (FAILED(Cleanup))
      return report("Release failed buffer-atomic queue", Cleanup);
  }
  if (Pending) {
    HRESULT Cleanup = waitFence(Completion.Get(), Pending);
    if (FAILED(Cleanup))
      return Cleanup;
  }
  if (FAILED(Result))
    return Result;
  Result = Upload->Map(0, &Full, &Memory);
  if (FAILED(Result))
    return report("Map buffer-atomic seed verification", Result);
  bool Valid = Memory && std::memcmp(Memory, Seed.data(), Bytes) == 0;
  Upload->Unmap(0, &None);
  return report(
      "Buffer atomic values, views, nulls, guards, replay and lifetime",
      Valid ? S_OK : E_FAIL);
}

enum class RecordCounterWorkload { Single, Indexed, Null, Bounds };

HRESULT exerciseRecordCounters(
    ID3D12Device *Device, bool Ordered, bool Reference, UINT Stride,
    RecordCounterWorkload Workload, bool BranchSelection,
    const D3D12_SHADER_BYTECODE *DXIL = nullptr,
    D3D12_COMMAND_LIST_TYPE Type = D3D12_COMMAND_LIST_TYPE_COMPUTE) {
  bool Indexed = Workload != RecordCounterWorkload::Single;
  bool Null = Workload == RecordCounterWorkload::Null;
  bool Bounds = Workload == RecordCounterWorkload::Bounds;
  D3D12_DESCRIPTOR_RANGE Range{};
  Range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
  Range.NumDescriptors = Indexed ? 2 : 1;
  D3D12_ROOT_PARAMETER Parameters[2]{};
  Parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  Parameters[0].DescriptorTable = {1, &Range};
  Parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  Parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  Parameters[1].Descriptor.ShaderRegister = Indexed ? 2 : 1;
  Parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  D3D12_ROOT_SIGNATURE_DESC RootDesc{};
  RootDesc.NumParameters = 2;
  RootDesc.pParameters = Parameters;
  ComPtr<ID3D12RootSignature> AppendRoot, ConsumeRoot;
  ComPtr<ID3D12PipelineState> Append, Consume;
  std::string Words = std::to_string(Stride / sizeof(UINT));
  D3D_SHADER_MACRO AppendDefines[] = {
      {"RECORD_WORDS", Words.c_str()},
      {"INDEXED_RECORDS", Indexed ? "1" : "0"},
      {"BOUNDED_RECORDS", Bounds ? "1" : "0"},
      {"BRANCH_COUNTER_SELECTION", BranchSelection ? "1" : "0"},
      {nullptr, nullptr}};
  D3D_SHADER_MACRO Defines[] = {
      {"RECORD_WORDS", Words.c_str()},
      {"INDEXED_RECORDS", Indexed ? "1" : "0"},
      {"BOUNDED_RECORDS", Bounds ? "1" : "0"},
      {"BRANCH_COUNTER_SELECTION", BranchSelection ? "1" : "0"},
      {"CONSUME", "1"},
      {nullptr, nullptr}};
  HRESULT Result = createComputePipeline(
      Device, RecordCounterSource, sizeof(RecordCounterSource) - 1, RootDesc,
      AppendRoot, Append, DXIL ? &DXIL[0] : nullptr, "cs_5_1", AppendDefines);
  if (SUCCEEDED(Result))
    Result = createComputePipeline(
        Device, RecordCounterSource, sizeof(RecordCounterSource) - 1, RootDesc,
        ConsumeRoot, Consume, DXIL ? &DXIL[1] : nullptr, "cs_5_1", Defines);
  if (FAILED(Result))
    return Result;
  UINT PayloadBytes = std::max(512u, (Indexed ? 40 : 20) * Stride);
  UINT CounterBytes = Indexed ? 12288 : 8192;
  UINT SeedBytes = std::max(PayloadBytes, CounterBytes);
  constexpr UINT CounterOffset = D3D12_UAV_COUNTER_PLACEMENT_ALIGNMENT;
  UINT SnapshotOffset = 2 * PayloadBytes + CounterBytes;
  UINT Bytes = SnapshotOffset + (Indexed ? 2 * sizeof(UINT) : 0);
  ComPtr<ID3D12Resource> Upload, Readback, Records, Output, Counters;
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Desc.Height = Desc.DepthOrArraySize = Desc.MipLevels = 1;
  Desc.SampleDesc.Count = 1;
  Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  D3D12_HEAP_PROPERTIES Heap{};
  Heap.CreationNodeMask = Heap.VisibleNodeMask = 1;
  auto CreateBuffer = [&](UINT Size, D3D12_HEAP_TYPE Type,
                          D3D12_RESOURCE_STATES State,
                          ComPtr<ID3D12Resource> &Buffer) {
    Heap.Type = Type;
    Desc.Width = Size;
    Desc.Flags = Type == D3D12_HEAP_TYPE_DEFAULT
                     ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
                     : D3D12_RESOURCE_FLAG_NONE;
    return report("Create record-counter buffer",
                  Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE,
                                                  &Desc, State, nullptr,
                                                  IID_PPV_ARGS(&Buffer)));
  };
  Result = CreateBuffer(SeedBytes, D3D12_HEAP_TYPE_UPLOAD,
                        D3D12_RESOURCE_STATE_GENERIC_READ, Upload);
  if (SUCCEEDED(Result))
    Result = CreateBuffer(Bytes, D3D12_HEAP_TYPE_READBACK,
                          D3D12_RESOURCE_STATE_COPY_DEST, Readback);
  for (auto *Buffer : {std::addressof(Records), std::addressof(Output),
                       std::addressof(Counters)})
    if (SUCCEEDED(Result))
      Result = CreateBuffer(
          Buffer == std::addressof(Counters) ? CounterBytes : PayloadBytes,
          D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_SOURCE, *Buffer);
  if (FAILED(Result))
    return Result;
  std::vector<unsigned char> Seed(SeedBytes, 0xcd);
  std::memset(Seed.data() + CounterOffset, Bounds ? 0xff : 0, sizeof(UINT));
  if (Indexed)
    std::memset(Seed.data() + 2 * CounterOffset, Bounds ? 0xff : 0,
                sizeof(UINT));
  void *Memory = nullptr;
  D3D12_RANGE NoRead{0, 0}, Written{0, SeedBytes}, Full{0, Bytes};
  Result = report("Map record-counter seed", Upload->Map(0, &NoRead, &Memory));
  if (FAILED(Result))
    return Result;
  bool Valid = Memory != nullptr;
  if (Memory)
    std::memcpy(Memory, Seed.data(), Seed.size());
  Upload->Unmap(0, &Written);
  if (!Valid)
    return report("Missing record-counter seed", E_FAIL);
  ComPtr<ID3D12DescriptorHeap> Descriptors, ConsumeDescriptors,
      SourceDescriptors;
  D3D12_DESCRIPTOR_HEAP_DESC HeapDesc{};
  HeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  HeapDesc.NumDescriptors = Indexed ? 2 : 1;
  HeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  Result = report(
      "Create record-counter descriptors",
      Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&Descriptors)));
  if (FAILED(Result))
    return Result;
  if (Indexed) {
    Result = report("Create consume record-counter descriptors",
                    Device->CreateDescriptorHeap(
                        &HeapDesc, IID_PPV_ARGS(&ConsumeDescriptors)));
    HeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (SUCCEEDED(Result))
      Result = report("Create source record-counter descriptors",
                      Device->CreateDescriptorHeap(
                          &HeapDesc, IID_PPV_ARGS(&SourceDescriptors)));
    if (FAILED(Result))
      return Result;
  }
  UINT DescriptorIncrement =
      Device->GetDescriptorHandleIncrementSize(HeapDesc.Type);
  D3D12_UNORDERED_ACCESS_VIEW_DESC View{};
  View.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  View.Buffer.NumElements = Bounds ? 2 : 16;
  View.Buffer.StructureByteStride = Stride;
  for (UINT I = 0; I < Range.NumDescriptors; ++I) {
    View.Buffer.FirstElement = 2 + 20 * I;
    View.Buffer.CounterOffsetInBytes =
        Null && I == 1 ? 0 : CounterOffset * (1 + I);
    auto Handle = (Indexed ? SourceDescriptors : Descriptors)
                      ->GetCPUDescriptorHandleForHeapStart();
    Handle.ptr += I * DescriptorIncrement;
    Device->CreateUnorderedAccessView(Null && I == 1 ? nullptr : Records.Get(),
                                      Null && I == 1 ? nullptr : Counters.Get(),
                                      &View, Handle);
    if (Indexed)
      for (auto *DescriptorHeap :
           {Descriptors.Get(), ConsumeDescriptors.Get()}) {
        Handle = DescriptorHeap->GetCPUDescriptorHandleForHeapStart();
        Handle.ptr += I * DescriptorIncrement;
        auto NullView = View;
        NullView.Buffer.FirstElement = NullView.Buffer.CounterOffsetInBytes = 0;
        Device->CreateUnorderedAccessView(nullptr, nullptr, &NullView, Handle);
      }
  }
  ComPtr<ID3D12CommandQueue> Queue;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  D3D12_COMMAND_QUEUE_DESC QueueDesc{};
  QueueDesc.Type = Type;
  Result = report("Create record-counter queue",
                  Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue)));
  if (SUCCEEDED(Result))
    Result = report("Create record-counter allocator",
                    Device->CreateCommandAllocator(QueueDesc.Type,
                                                   IID_PPV_ARGS(&Allocator)));
  if (SUCCEEDED(Result))
    Result =
        report("Create record-counter list",
               Device->CreateCommandList(0, QueueDesc.Type, Allocator.Get(),
                                         Append.Get(), IID_PPV_ARGS(&List)));
  if (FAILED(Result))
    return Result;
  auto Transition = [&](D3D12_RESOURCE_STATES Before,
                        D3D12_RESOURCE_STATES After) {
    D3D12_RESOURCE_BARRIER Barriers[3]{};
    UINT I = 0;
    for (auto *Buffer : {Records.Get(), Output.Get(), Counters.Get()}) {
      auto &Barrier = Barriers[I++];
      Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      Barrier.Transition = {Buffer, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            Before, After};
    }
    List->ResourceBarrier(3, Barriers);
  };
  Transition(D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
  List->CopyBufferRegion(Records.Get(), 0, Upload.Get(), 0, PayloadBytes);
  List->CopyBufferRegion(Output.Get(), 0, Upload.Get(), 0, PayloadBytes);
  List->CopyBufferRegion(Counters.Get(), 0, Upload.Get(), 0, CounterBytes);
  Transition(D3D12_RESOURCE_STATE_COPY_DEST,
             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  ID3D12DescriptorHeap *Heaps[] = {Descriptors.Get()};
  List->SetDescriptorHeaps(1, Heaps);
  auto Bind = [&](ID3D12RootSignature *Root,
                  ID3D12DescriptorHeap *DescriptorHeap) {
    List->SetComputeRootSignature(Root);
    List->SetComputeRootDescriptorTable(
        0, DescriptorHeap->GetGPUDescriptorHandleForHeapStart());
    List->SetComputeRootUnorderedAccessView(1, Output->GetGPUVirtualAddress());
  };
  Bind(AppendRoot.Get(), Descriptors.Get());
  List->Dispatch(4, 1, 1);
  D3D12_RESOURCE_BARRIER Barrier{};
  Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  Barrier.UAV.pResource = Records.Get();
  List->ResourceBarrier(1, &Barrier);
  Barrier.UAV.pResource = Counters.Get();
  List->ResourceBarrier(1, &Barrier);
  if (Indexed) {
    D3D12_RESOURCE_BARRIER CounterBarrier{};
    CounterBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    CounterBarrier.Transition = {Counters.Get(),
                                 D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                 D3D12_RESOURCE_STATE_COPY_SOURCE};
    List->ResourceBarrier(1, &CounterBarrier);
    for (UINT I = 0; I < 2; ++I)
      List->CopyBufferRegion(Readback.Get(), SnapshotOffset + I * sizeof(UINT),
                             Counters.Get(), CounterOffset * (1 + I),
                             sizeof(UINT));
    std::swap(CounterBarrier.Transition.StateBefore,
              CounterBarrier.Transition.StateAfter);
    List->ResourceBarrier(1, &CounterBarrier);
    ID3D12DescriptorHeap *ConsumeHeaps[] = {ConsumeDescriptors.Get()};
    List->SetDescriptorHeaps(1, ConsumeHeaps);
  }
  List->SetPipelineState(Consume.Get());
  Bind(ConsumeRoot.Get(),
       Indexed ? ConsumeDescriptors.Get() : Descriptors.Get());
  List->Dispatch(4, 1, 1);
  Transition(D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
             D3D12_RESOURCE_STATE_COPY_SOURCE);
  List->CopyBufferRegion(Readback.Get(), 0, Records.Get(), 0, PayloadBytes);
  List->CopyBufferRegion(Readback.Get(), PayloadBytes, Output.Get(), 0,
                         PayloadBytes);
  List->CopyBufferRegion(Readback.Get(), 2 * PayloadBytes, Counters.Get(), 0,
                         CounterBytes);
  Result = report("Close record-counter list", List->Close());
  if (FAILED(Result))
    return Result;
  if (Indexed)
    for (UINT Phase = 0; Phase < 2; ++Phase)
      for (UINT I = 0; I < 2; ++I) {
        auto DestinationHandle = (Phase ? ConsumeDescriptors : Descriptors)
                                     ->GetCPUDescriptorHandleForHeapStart();
        DestinationHandle.ptr += I * DescriptorIncrement;
        auto SourceHandle =
            SourceDescriptors->GetCPUDescriptorHandleForHeapStart();
        SourceHandle.ptr += (Phase ? 1 - I : I) * DescriptorIncrement;
        Device->CopyDescriptorsSimple(1, DestinationHandle, SourceHandle,
                                      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
      }
  ComPtr<ID3D12Fence> Completion, Gate;
  Result = report(
      "Create record-counter completion",
      Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Completion)));
  if (Ordered && SUCCEEDED(Result))
    Result = report(
        "Create record-counter gate",
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Gate)));
  if (FAILED(Result))
    return Result;
  bool Held = false;
  UINT PendingCompletion = 0;
  Result = [&]() -> HRESULT {
    for (UINT Iteration = 1; Iteration <= (Ordered ? 1u : 3u); ++Iteration) {
      HRESULT Status = report("Reset record-counter guards",
                              Readback->Map(0, &NoRead, &Memory));
      if (FAILED(Status))
        return Status;
      Valid = Memory != nullptr;
      if (Memory)
        std::memset(Memory, 0xcd, Bytes);
      Readback->Unmap(0, &Full);
      if (!Valid)
        return report("Missing record-counter output", E_FAIL);
      if (Ordered) {
        Status =
            report("Hold record-counter queue", Queue->Wait(Gate.Get(), 1));
        if (FAILED(Status))
          return Status;
        Held = true;
      }
      ID3D12CommandList *Lists[] = {List.Get()};
      Queue->ExecuteCommandLists(1, Lists);
      Status = report("Signal record-counter completion",
                      Queue->Signal(Completion.Get(), Iteration));
      if (FAILED(Status))
        return Status;
      PendingCompletion = Iteration;
      if (Ordered) {
        Status = report("Map held record-counter output",
                        Readback->Map(0, &Full, &Memory));
        if (FAILED(Status))
          return Status;
        Valid = Memory != nullptr;
        if (Memory)
          for (UINT I = 0; I < Bytes; ++I)
            Valid &= static_cast<const unsigned char *>(Memory)[I] == 0xcd;
        Readback->Unmap(0, &NoRead);
        if (!Valid || Completion->GetCompletedValue() != 0)
          return report("Record counters executed before their gate", E_FAIL);
        if (!Reference) {
          List.Reset();
          Allocator.Reset();
          Append.Reset();
          Consume.Reset();
          AppendRoot.Reset();
          ConsumeRoot.Reset();
        }
        Status = report("Release record-counter gate", Gate->Signal(1));
        if (FAILED(Status))
          return Status;
        Held = false;
      }
      Status = waitFence(Completion.Get(), Iteration);
      if (FAILED(Status))
        return Status;
      PendingCompletion = 0;
      Status = report("Map record-counter results",
                      Readback->Map(0, &Full, &Memory));
      if (FAILED(Status))
        return Status;
      Valid = Memory != nullptr;
      if (Memory) {
        const auto *Data = static_cast<const unsigned char *>(Memory);
        std::array<bool, 16> Seen[2]{};
        std::array<UINT, 16> Tickets[2]{};
        if (Bounds) {
          bool TicketSeen[2][2][8]{};
          for (UINT Phase = 0; Phase < 2; ++Phase)
            for (UINT I = 0; I < 16; ++I) {
              std::memcpy(&Tickets[Phase][I],
                          Data + PayloadBytes + 20 * Stride +
                              (Phase * 16 + I) * sizeof(UINT),
                          sizeof(UINT));
              UINT Slot = Tickets[Phase][I] + 1;
              if (Slot >= 8 || TicketSeen[Phase][I % 2][Slot]) {
                Valid = false;
                continue;
              }
              TicketSeen[Phase][I % 2][Slot] = true;
            }
        }
        UINT RecordsPerView = Bounds ? 2 : 8;
        for (UINT Block = 0; Block < 2; ++Block) {
          for (UINT Byte = 0; Byte < PayloadBytes; ++Byte) {
            UINT Index = Byte / Stride;
            bool Active =
                Indexed && Block == 0
                    ? (Index >= 2 && Index < 2 + RecordsPerView) ||
                          (!Null && Index >= 22 && Index < 22 + RecordsPerView)
                    : Index >= 2 && Index < 18;
            Active |= Bounds && Block == 1 && Byte >= 20 * Stride &&
                      Byte < 20 * Stride + 32 * sizeof(UINT);
            if (!Active)
              Valid &= Data[Block * PayloadBytes + Byte] == 0xcd;
          }
          UINT RecordCount =
              Indexed && Block == 0 ? RecordsPerView * (Null ? 1 : 2) : 16;
          for (UINT I = 0; I < RecordCount; ++I) {
            UINT Record[4]{};
            UINT Index =
                2 + (Indexed && Block == 0
                         ? (I / RecordsPerView) * 20 + I % RecordsPerView
                         : I);
            auto *RecordBytes = Data + Block * PayloadBytes + Index * Stride;
            if (Block == 1 &&
                ((Null && I % 2 == 1) || (Bounds && Tickets[1][I] >= 2))) {
              Valid &=
                  std::all_of(RecordBytes, RecordBytes + Stride,
                              [](unsigned char Value) { return Value == 0; });
              continue;
            }
            if (Bounds && Block == 1)
              Valid &= std::memcmp(RecordBytes,
                                   Data + (2 + (I % 2) * 20 + Tickets[1][I]) *
                                              Stride,
                                   Stride) == 0;
            std::memcpy(Record, RecordBytes, sizeof(Record));
            if (Record[0] >= Seen[Block].size() || Seen[Block][Record[0]]) {
              Valid = false;
              continue;
            }
            Seen[Block][Record[0]] = true;
            if (Bounds && Block == 0)
              Valid &= Tickets[0][Record[0]] == I % RecordsPerView;
            if (Indexed)
              Valid &=
                  Record[0] % 2 == (Block == 0 ? I / RecordsPerView : I % 2);
            float Weight = static_cast<float>(Record[0]) + 0.25f;
            UINT WeightBits = 0;
            std::memcpy(&WeightBits, &Weight, sizeof(WeightBits));
            Valid &= Record[1] == (0x80000000u | Record[0]) &&
                     Record[2] == 0xf0000000u + 17 * Record[0] &&
                     Record[3] == WeightBits;
            for (UINT Word = 4; Word < Stride / sizeof(UINT); ++Word) {
              UINT Padding = 0;
              std::memcpy(&Padding, RecordBytes + Word * sizeof(UINT),
                          sizeof(Padding));
              Valid &= Padding == (0xa0000000u | (Record[0] * 257 + Word * 17));
            }
          }
        }
        Valid &=
            Seen[0] == Seen[1] &&
            std::count(Seen[0].begin(), Seen[0].end(), true) == (Bounds ? 4
                                                                 : Null ? 8
                                                                        : 16);
        Valid &= std::memcmp(Data + 2 * PayloadBytes, Seed.data(),
                             CounterBytes) == 0;
        if (Indexed)
          for (UINT I = 0; I < 2; ++I) {
            UINT Count = 0;
            std::memcpy(&Count, Data + SnapshotOffset + I * sizeof(UINT),
                        sizeof(Count));
            UINT ExpectedCount = Bounds ? 7 : Null && I == 1 ? 0 : 8;
            if (Count != ExpectedCount)
              std::printf("Indexed append count mismatch: view=%u got=%u "
                          "expected=%u\n",
                          I, Count, ExpectedCount);
            Valid &= Count == ExpectedCount;
          }
      }
      Readback->Unmap(0, &NoRead);
      if (!Valid)
        return report(
            "Record-counter payload, uniqueness, count or guards mismatch",
            E_FAIL);
    }
    return report("Record-counter removal status",
                  Device->GetDeviceRemovedReason());
  }();
  if (Held) {
    HRESULT Cleanup =
        report("Release failed record-counter gate", Gate->Signal(1));
    if (FAILED(Cleanup))
      return Cleanup;
  }
  if (PendingCompletion) {
    HRESULT Cleanup = waitFence(Completion.Get(), PendingCompletion);
    if (FAILED(Cleanup))
      return Cleanup;
  }
  if (FAILED(Result))
    return Result;
  Result = report("Map record-counter source check",
                  Upload->Map(0, &Written, &Memory));
  if (FAILED(Result))
    return Result;
  Valid = Memory && std::memcmp(Memory, Seed.data(), Seed.size()) == 0;
  Upload->Unmap(0, &NoRead);
  if (!Valid)
    return report("Record counters changed their seed", E_FAIL);
  std::printf(
      "Mixed record counters, selected ranges, exact bits and padding, "
      "unique payloads, counter/byte guards, replay and lifetime PASS "
      "(stride=%u held=%u indexed=%u branchSelection=%u null=%u bounds=%u "
      "dxil=%u queue=%u)\n",
      Stride, Ordered, Indexed, BranchSelection, Null, Bounds, DXIL != nullptr,
      Type);
  return S_OK;
}

HRESULT exerciseImmediateWrites(ID3D12Device *Device,
                                D3D12_COMMAND_LIST_TYPE Type, bool Ordered,
                                bool Reference) {
  D3D12_FEATURE_DATA_D3D12_OPTIONS3 Options{};
  HRESULT Result =
      report("Check immediate-write support",
             Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &Options,
                                         sizeof(Options)));
  if (FAILED(Result))
    return Result;
  constexpr D3D12_COMMAND_LIST_SUPPORT_FLAGS Supported =
      D3D12_COMMAND_LIST_SUPPORT_FLAG_DIRECT |
      D3D12_COMMAND_LIST_SUPPORT_FLAG_BUNDLE |
      D3D12_COMMAND_LIST_SUPPORT_FLAG_COMPUTE |
      D3D12_COMMAND_LIST_SUPPORT_FLAG_COPY;
  if (!(Options.WriteBufferImmediateSupportFlags & (1u << Type)) ||
      (!Reference && Options.WriteBufferImmediateSupportFlags != Supported))
    return report("Immediate-write queue support mismatch", E_FAIL);
  ComPtr<ID3D12CommandQueue> Queue;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList2> List;
  ComPtr<ID3D12CommandAllocator> BundleAllocator;
  ComPtr<ID3D12GraphicsCommandList2> Bundle;
  bool Bundled = Type == D3D12_COMMAND_LIST_TYPE_BUNDLE;
  auto QueueType = Bundled ? D3D12_COMMAND_LIST_TYPE_DIRECT : Type;
  D3D12_COMMAND_QUEUE_DESC QueueDesc{};
  QueueDesc.Type = QueueType;
  Result = report("Create immediate-write queue",
                  Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue)));
  if (SUCCEEDED(Result))
    Result = report(
        "Create immediate-write allocator",
        Device->CreateCommandAllocator(QueueType, IID_PPV_ARGS(&Allocator)));
  if (SUCCEEDED(Result))
    Result = report("Create immediate-write list",
                    Device->CreateCommandList(0, QueueType, Allocator.Get(),
                                              nullptr, IID_PPV_ARGS(&List)));
  if (Bundled && SUCCEEDED(Result))
    Result = report(
        "Create immediate-write bundle allocator",
        Device->CreateCommandAllocator(Type, IID_PPV_ARGS(&BundleAllocator)));
  if (Bundled && SUCCEEDED(Result))
    Result = report("Create immediate-write bundle",
                    Device->CreateCommandList(0, Type, BundleAllocator.Get(),
                                              nullptr, IID_PPV_ARGS(&Bundle)));
  if (FAILED(Result))
    return Result;
  constexpr UINT Bytes = 64;
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Desc.Width = Bytes;
  Desc.Height = 1;
  Desc.DepthOrArraySize = Desc.MipLevels = 1;
  Desc.SampleDesc.Count = 1;
  Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  D3D12_HEAP_PROPERTIES Heap{};
  Heap.CreationNodeMask = Heap.VisibleNodeMask = 1;
  ComPtr<ID3D12Resource> Upload, Buffer, Readback;
  Heap.Type = D3D12_HEAP_TYPE_UPLOAD;
  Result =
      report("Create immediate-write upload",
             Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Desc,
                                             D3D12_RESOURCE_STATE_GENERIC_READ,
                                             nullptr, IID_PPV_ARGS(&Upload)));
  Heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  if (SUCCEEDED(Result))
    Result = report(
        "Create immediate-write target",
        Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Desc,
                                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                        IID_PPV_ARGS(&Buffer)));
  Heap.Type = D3D12_HEAP_TYPE_READBACK;
  UINT OutputBytes = Bundled ? 2 * Bytes : Bytes;
  Desc.Width = OutputBytes;
  if (SUCCEEDED(Result))
    Result = report(
        "Create immediate-write output",
        Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Desc,
                                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                        IID_PPV_ARGS(&Readback)));
  if (FAILED(Result))
    return Result;
  std::array<UINT32, Bytes / sizeof(UINT32)> Source;
  for (UINT I = 0; I < Source.size(); ++I)
    Source[I] = I > 1 ? 0xa5a50000u + I : 0;
  auto Expected = Source;
  Expected[0] = 1;
  Expected[2] = 0x12345678;
  Expected[5] = 0x01020304;
  Expected[7] = 0x31415926;
  Expected[15] = 0xfedcba98;
  const auto BundleExpected = Expected;
  if (Bundled) {
    Expected[2] = 0x11112222;
    Expected[5] = 0x33334444;
    Expected[7] = 0x55556666;
    Expected[15] = 0x77778888;
    Expected[13] = 0x27182818;
  }
  D3D12_RANGE NoRead{0, 0}, Full{0, Bytes}, OutputRange{0, OutputBytes};
  void *Memory = nullptr;
  Result =
      report("Map immediate-write upload", Upload->Map(0, &NoRead, &Memory));
  if (FAILED(Result))
    return Result;
  bool Valid = Memory != nullptr;
  if (Memory)
    std::memcpy(Memory, Source.data(), Bytes);
  Upload->Unmap(0, &Full);
  if (!Valid)
    return report("Missing immediate-write upload mapping", E_FAIL);
  Result =
      report("Map immediate-write seed", Readback->Map(0, &NoRead, &Memory));
  if (FAILED(Result))
    return Result;
  Valid = Memory != nullptr;
  if (Memory)
    std::memset(Memory, 0xcd, OutputBytes);
  Readback->Unmap(0, &OutputRange);
  if (!Valid)
    return report("Missing immediate-write output mapping", E_FAIL);
  auto Transition = [&](D3D12_RESOURCE_STATES Before,
                        D3D12_RESOURCE_STATES After) {
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Transition.pResource = Buffer.Get();
    Barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    Barrier.Transition.StateBefore = Before;
    Barrier.Transition.StateAfter = After;
    List->ResourceBarrier(1, &Barrier);
  };
  UINT64 Address = Buffer->GetGPUVirtualAddress();
  auto *Writer = Bundled ? Bundle.Get() : List.Get();
  List->CopyResource(Buffer.Get(), Upload.Get());
  bool Snapshot = Type != D3D12_COMMAND_LIST_TYPE_COPY;
  if (Snapshot)
    Transition(D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_PREDICATION);
  if (Snapshot)
    List->SetPredication(Buffer.Get(), 0, D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
  if (Snapshot)
    Transition(D3D12_RESOURCE_STATE_PREDICATION,
               D3D12_RESOURCE_STATE_COPY_DEST);
  D3D12_WRITEBUFFERIMMEDIATE_PARAMETER Capture{Address, 1};
  Writer->WriteBufferImmediate(1, &Capture, nullptr);
  Capture = {};
  D3D12_WRITEBUFFERIMMEDIATE_PARAMETER Parameters[] = {
      {Address + 8, 0x12345678},
      {Address + 20, 0x89abcdef},
      {Address + 20, 0x01020304},
      {Address + 60, 0xfedcba98}};
  D3D12_WRITEBUFFERIMMEDIATE_MODE Modes[] = {
      D3D12_WRITEBUFFERIMMEDIATE_MODE_DEFAULT,
      D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_IN,
      D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT,
      D3D12_WRITEBUFFERIMMEDIATE_MODE_DEFAULT};
  Writer->WriteBufferImmediate(4, Parameters, Modes);
  for (auto &Parameter : Parameters)
    Parameter = {};
  for (auto &Mode : Modes)
    Mode = static_cast<D3D12_WRITEBUFFERIMMEDIATE_MODE>(99);
  D3D12_WRITEBUFFERIMMEDIATE_PARAMETER Default{Address + 28, 0x31415926};
  Writer->WriteBufferImmediate(1, &Default, nullptr);
  Default = {};
  Writer->WriteBufferImmediate(0, nullptr, nullptr);
  if (Bundled) {
    Result = report("Close immediate-write bundle", Bundle->Close());
    if (FAILED(Result))
      return Result;
    List->ExecuteBundle(Bundle.Get());
    Transition(D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
    List->CopyBufferRegion(Readback.Get(), Bytes, Buffer.Get(), 0, Bytes);
    Transition(D3D12_RESOURCE_STATE_COPY_SOURCE,
               D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_WRITEBUFFERIMMEDIATE_PARAMETER BeforeSuppressedBundle[] = {
        {Address + 8, Expected[2]},
        {Address + 20, Expected[5]},
        {Address + 28, Expected[7]},
        {Address + 60, Expected[15]}};
    List->WriteBufferImmediate(4, BeforeSuppressedBundle, nullptr);
  }
  D3D12_WRITEBUFFERIMMEDIATE_PARAMETER Suppressed[] = {
      {Address + 36, 0}, {Address + 40, 0}, {Address + 44, 0}};
  D3D12_WRITEBUFFERIMMEDIATE_MODE SuppressedModes[] = {
      D3D12_WRITEBUFFERIMMEDIATE_MODE_DEFAULT,
      D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_IN,
      D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT};
  if (Snapshot) {
    List->SetPredication(Upload.Get(), 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    List->WriteBufferImmediate(3, Suppressed, SuppressedModes);
    if (Bundled) {
      List->ExecuteBundle(Bundle.Get());
      D3D12_WRITEBUFFERIMMEDIATE_PARAMETER AfterBundle{Address + 48, 0};
      List->WriteBufferImmediate(1, &AfterBundle, nullptr);
    }
  }
  if (Snapshot)
    List->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
  if (Bundled) {
    D3D12_WRITEBUFFERIMMEDIATE_PARAMETER AfterDisable{Address + 52, 0x27182818};
    List->WriteBufferImmediate(1, &AfterDisable, nullptr);
  }
  Transition(D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
  List->CopyBufferRegion(Readback.Get(), 0, Buffer.Get(), 0, Bytes);
  Transition(D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
  Result = report("Close immediate-write list", List->Close());
  if (FAILED(Result))
    return Result;
  // Early bundle teardown is owned recording-snapshot hardening, not an
  // application lifetime guarantee. Reference controls retain it to completion.
  if (Bundled && Ordered && !Reference) {
    Bundle.Reset();
    BundleAllocator.Reset();
  }
  ComPtr<ID3D12Fence> Completion, Gate;
  Result = report(
      "Create immediate-write completion",
      Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Completion)));
  if (Ordered && SUCCEEDED(Result))
    Result = report(
        "Create immediate-write gate",
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Gate)));
  if (FAILED(Result))
    return Result;
  bool Held = false;
  UINT PendingCompletion = 0;
  Result = [&]() -> HRESULT {
    for (UINT Iteration = 1; Iteration <= (Ordered ? 1u : 3u); ++Iteration) {
      if (Ordered) {
        HRESULT Status =
            report("Hold immediate-write queue", Queue->Wait(Gate.Get(), 1));
        if (FAILED(Status))
          return Status;
        Held = true;
      }
      ID3D12CommandList *Lists[] = {List.Get()};
      Queue->ExecuteCommandLists(1, Lists);
      HRESULT Status = report("Signal immediate-write completion",
                              Queue->Signal(Completion.Get(), Iteration));
      if (FAILED(Status))
        return Status;
      PendingCompletion = Iteration;
      if (Ordered) {
        Status = report("Map held immediate-write output",
                        Readback->Map(0, &OutputRange, &Memory));
        if (FAILED(Status))
          return Status;
        Valid = Memory != nullptr;
        if (Memory)
          for (UINT I = 0; I < OutputBytes; ++I)
            Valid &= static_cast<const unsigned char *>(Memory)[I] == 0xcd;
        Readback->Unmap(0, &NoRead);
        if (!Valid || Completion->GetCompletedValue() != 0)
          return report("Immediate writes ran before their queue gate", E_FAIL);
        List.Reset();
        Allocator.Reset();
        Status = report("Release immediate-write gate", Gate->Signal(1));
        if (FAILED(Status))
          return Status;
        Held = false;
      }
      Status = waitFence(Completion.Get(), Iteration);
      if (FAILED(Status))
        return Status;
      PendingCompletion = 0;
      Status = report("Map immediate-write results",
                      Readback->Map(0, &OutputRange, &Memory));
      if (FAILED(Status))
        return Status;
      Valid = Memory && std::memcmp(Memory, Expected.data(), Bytes) == 0;
      if (Bundled && Memory)
        Valid &= std::memcmp(static_cast<const char *>(Memory) + Bytes,
                             BundleExpected.data(), Bytes) == 0;
      Readback->Unmap(0, &NoRead);
      if (!Valid)
        return report("Immediate-write modes, predication or guards mismatch",
                      E_FAIL);
    }
    return report("Immediate-write removal status",
                  Device->GetDeviceRemovedReason());
  }();
  if (Held) {
    HRESULT Cleanup =
        report("Release failed immediate-write gate", Gate->Signal(1));
    if (FAILED(Cleanup))
      return Cleanup;
  }
  if (PendingCompletion) {
    HRESULT Cleanup = waitFence(Completion.Get(), PendingCompletion);
    if (FAILED(Cleanup))
      return Cleanup;
  }
  if (FAILED(Result))
    return Result;
  Result = report("Map immediate-write source check",
                  Upload->Map(0, &Full, &Memory));
  if (FAILED(Result))
    return Result;
  Valid = Memory && std::memcmp(Memory, Source.data(), Bytes) == 0;
  Upload->Unmap(0, &NoRead);
  if (!Valid)
    return report("Immediate writes modified upload storage", E_FAIL);
  std::printf("Immediate-write modes, copied arguments, predication, "
              "guards, replay and held lifetime PASS "
              "(type=%u held=%u snapshot=%u bundle=%u)\n",
              Type, Ordered, Snapshot, Bundled);
  return S_OK;
}

enum class RootPromiseFault { None, DescriptorClass, HeldQueue };
enum class RootPromiseViewKind {
  Raw,
  Typed,
  Structured,
  FiniteTyped,
  FiniteStructured,
  ImageUAV,
  ImageUAV1D,
  ImageUAV3D,
  Array1DUAV,
  Array2DUAV,
  FiniteImageUAV,
  FiniteImageUAV1D,
  FiniteImageUAV3D,
  FiniteArray1DUAV,
  FiniteArray2DUAV,
  Comparison,
  FiniteComparison,
  AddressSampling,
  FiniteAddressSampling,
  FilteredComparison,
  FiniteFilteredComparison,
  Array1DSRV,
  Array2DSRV,
  FiniteArray1DSRV,
  FiniteArray2DSRV,
  CubeSRV,
  CubeArraySRV,
  FiniteCubeSRV,
  FiniteCubeArraySRV,
  Image1DSRV,
  Image3DSRV,
  FiniteImage1DSRV,
  FiniteImage3DSRV,
  TableAlias,
};

bool isCubeSRVPromise(RootPromiseViewKind Kind) {
  return Kind == RootPromiseViewKind::CubeSRV ||
         Kind == RootPromiseViewKind::CubeArraySRV ||
         Kind == RootPromiseViewKind::FiniteCubeSRV ||
         Kind == RootPromiseViewKind::FiniteCubeArraySRV;
}

bool isCubeArraySRVPromise(RootPromiseViewKind Kind) {
  return Kind == RootPromiseViewKind::CubeArraySRV ||
         Kind == RootPromiseViewKind::FiniteCubeArraySRV;
}

bool isArraySRVPromise(RootPromiseViewKind Kind) {
  return Kind == RootPromiseViewKind::Array1DSRV ||
         Kind == RootPromiseViewKind::Array2DSRV ||
         Kind == RootPromiseViewKind::FiniteArray1DSRV ||
         Kind == RootPromiseViewKind::FiniteArray2DSRV;
}

UINT sampledPromiseLayers(RootPromiseViewKind Kind) {
  return isCubeArraySRVPromise(Kind) ? 12
         : isCubeSRVPromise(Kind)    ? 6
         : isArraySRVPromise(Kind)   ? 3
                                     : 1;
}

UINT sampledPromiseMips(RootPromiseViewKind Kind) {
  return isCubeSRVPromise(Kind) || Kind == RootPromiseViewKind::Image1DSRV ||
                 Kind == RootPromiseViewKind::Image3DSRV ||
                 Kind == RootPromiseViewKind::FiniteImage1DSRV ||
                 Kind == RootPromiseViewKind::FiniteImage3DSRV
             ? 2
             : 1;
}

bool isFiniteImagePromise(RootPromiseViewKind Kind) {
  return Kind == RootPromiseViewKind::FiniteImageUAV ||
         Kind == RootPromiseViewKind::FiniteImageUAV1D ||
         Kind == RootPromiseViewKind::FiniteImageUAV3D ||
         Kind == RootPromiseViewKind::FiniteArray1DUAV ||
         Kind == RootPromiseViewKind::FiniteArray2DUAV ||
         Kind == RootPromiseViewKind::FiniteComparison ||
         Kind == RootPromiseViewKind::FiniteAddressSampling ||
         Kind == RootPromiseViewKind::FiniteFilteredComparison ||
         Kind == RootPromiseViewKind::FiniteArray1DSRV ||
         Kind == RootPromiseViewKind::FiniteArray2DSRV ||
         Kind == RootPromiseViewKind::FiniteCubeSRV ||
         Kind == RootPromiseViewKind::FiniteCubeArraySRV ||
         Kind == RootPromiseViewKind::FiniteImage1DSRV ||
         Kind == RootPromiseViewKind::FiniteImage3DSRV;
}

bool isFiniteBufferPromise(RootPromiseViewKind Kind) {
  return Kind == RootPromiseViewKind::FiniteTyped ||
         Kind == RootPromiseViewKind::FiniteStructured;
}

bool isArrayUAVPromise(RootPromiseViewKind Kind) {
  return Kind == RootPromiseViewKind::Array1DUAV ||
         Kind == RootPromiseViewKind::Array2DUAV ||
         Kind == RootPromiseViewKind::FiniteArray1DUAV ||
         Kind == RootPromiseViewKind::FiniteArray2DUAV;
}

enum class RawClearCheck { Whole, Rectangles, VectorLoads };

HRESULT exerciseUAVClear(ID3D12Device *Device, bool Compute, DXGI_FORMAT Format,
                         RawClearCheck Check, D3D12_UAV_DIMENSION Dimension,
                         const TypedFormatInfo *Type, bool Uint,
                         UINT StructuredStride, bool Ordered, bool Reference) {
  const bool Raw = Format == DXGI_FORMAT_R32_TYPELESS;
  const bool BufferView = Raw || Dimension == D3D12_UAV_DIMENSION_BUFFER;
  const UINT ComponentBytes = Type ? Type->ComponentBytes : sizeof(UINT32);
  const UINT Components = Type ? Type->Components : 1;
  const UINT TexelBytes =
      StructuredStride ? StructuredStride : ComponentBytes * Components;
  const bool RawRects = Check == RawClearCheck::Rectangles;
  const bool RawLoads = Check == RawClearCheck::VectorLoads;
  const bool OneD = Dimension == D3D12_UAV_DIMENSION_TEXTURE1D ||
                    Dimension == D3D12_UAV_DIMENSION_TEXTURE1DARRAY;
  const bool Volume = Dimension == D3D12_UAV_DIMENSION_TEXTURE3D;
  const bool Array = Dimension == D3D12_UAV_DIMENSION_TEXTURE1DARRAY ||
                     Dimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
  constexpr UINT Words = 32, OverlayFirst = 8, OverlayWords = 13;
  const UINT CounterOffset =
      (Words * TexelBytes + D3D12_UAV_COUNTER_PLACEMENT_ALIGNMENT - 1) &
      ~(D3D12_UAV_COUNTER_PLACEMENT_ALIGNMENT - 1);
  const UINT TargetBytes =
      StructuredStride ? CounterOffset + 256 : Words * TexelBytes;
  constexpr UINT CounterValue = 0x572913ab;
  D3D12_RESOURCE_DESC TargetDesc{};
  TargetDesc.Dimension = OneD     ? D3D12_RESOURCE_DIMENSION_TEXTURE1D
                         : Volume ? D3D12_RESOURCE_DIMENSION_TEXTURE3D
                                  : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  TargetDesc.Width = 8;
  TargetDesc.Height = OneD ? 1 : 8;
  TargetDesc.DepthOrArraySize = Volume ? 8 : Array ? 2 : 1;
  TargetDesc.MipLevels = 2;
  TargetDesc.Format = Format;
  TargetDesc.SampleDesc.Count = 1;
  TargetDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  const UINT Bytes = std::max(5120u, 1024 + TargetBytes);
  D3D12_HEAP_PROPERTIES Heap{};
  Heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  ComPtr<ID3D12Resource> Target, Readback, Predicate;
  D3D12_RESOURCE_DESC Buffer{};
  Buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Buffer.Width = Bytes;
  Buffer.Height = Buffer.DepthOrArraySize = Buffer.MipLevels = 1;
  Buffer.SampleDesc.Count = 1;
  Buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  if (BufferView) {
    TargetDesc = Buffer;
    TargetDesc.Width = TargetBytes;
    TargetDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  }
  HRESULT Result = Device->CreateCommittedResource(
      &Heap, D3D12_HEAP_FLAG_NONE, &TargetDesc,
      StructuredStride ? D3D12_RESOURCE_STATE_COPY_DEST
                       : D3D12_RESOURCE_STATE_COPY_SOURCE,
      nullptr, IID_PPV_ARGS(&Target));
  Heap.Type = D3D12_HEAP_TYPE_READBACK;
  if (SUCCEEDED(Result))
    Result = Device->CreateCommittedResource(
        &Heap, D3D12_HEAP_FLAG_NONE, &Buffer, D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, IID_PPV_ARGS(&Readback));
  Heap.Type = D3D12_HEAP_TYPE_UPLOAD;
  Buffer.Width = sizeof(UINT64) + (StructuredStride ? TargetBytes : 0);
  if (SUCCEEDED(Result))
    Result = Device->CreateCommittedResource(
        &Heap, D3D12_HEAP_FLAG_NONE, &Buffer, D3D12_RESOURCE_STATE_GENERIC_READ,
        nullptr, IID_PPV_ARGS(&Predicate));
  if (FAILED(Result))
    return report("Create UAV clear resources", Result);

  D3D12_RANGE NoRead{}, PredicateWritten{0, static_cast<SIZE_T>(Buffer.Width)},
      Full{0, Bytes};
  void *Data = nullptr;
  Result = Predicate->Map(0, &NoRead, &Data);
  if (FAILED(Result))
    return report("Map clear predicate", Result);
  if (!Data) {
    Predicate->Unmap(0, &NoRead);
    return report("Missing clear predicate memory", E_FAIL);
  }
  std::memset(Data, 0, sizeof(UINT64));
  if (StructuredStride) {
    auto *Initial = static_cast<unsigned char *>(Data) + sizeof(UINT64);
    std::memset(Initial, 0xc7, TargetBytes);
    std::memcpy(Initial + CounterOffset, &CounterValue, sizeof(CounterValue));
  }
  Predicate->Unmap(0, &PredicateWritten);

  D3D12_DESCRIPTOR_HEAP_DESC HeapDesc{};
  HeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  HeapDesc.NumDescriptors = 2;
  ComPtr<ID3D12DescriptorHeap> CPU, GPU;
  Result = Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&CPU));
  HeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  if (SUCCEEDED(Result))
    Result = Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&GPU));
  if (FAILED(Result))
    return report("Create UAV clear descriptors", Result);
  auto CPUStart = CPU->GetCPUDescriptorHandleForHeapStart();
  auto GPUStart = GPU->GetGPUDescriptorHandleForHeapStart();
  auto GPUCPUStart = GPU->GetCPUDescriptorHandleForHeapStart();
  UINT Step = Device->GetDescriptorHandleIncrementSize(HeapDesc.Type);
  D3D12_UNORDERED_ACCESS_VIEW_DESC View{};
  View.Format = Format;
  View.ViewDimension = Raw ? D3D12_UAV_DIMENSION_BUFFER : Dimension;
  for (UINT I = 0; I < 2; ++I) {
    if (BufferView) {
      View.Buffer.FirstElement = I ? OverlayFirst : 0;
      View.Buffer.NumElements = I ? OverlayWords : Words;
      View.Buffer.StructureByteStride = StructuredStride;
      View.Buffer.CounterOffsetInBytes = StructuredStride ? CounterOffset : 0;
      View.Buffer.Flags =
          Raw ? D3D12_BUFFER_UAV_FLAG_RAW : D3D12_BUFFER_UAV_FLAG_NONE;
    } else if (Volume) {
      View.Texture3D.MipSlice = 1;
      View.Texture3D.FirstWSlice = I;
      View.Texture3D.WSize = I ? 2 : UINT_MAX;
    } else if (OneD) {
      if (Array) {
        View.Texture1DArray.MipSlice = 1;
        View.Texture1DArray.FirstArraySlice = I;
        View.Texture1DArray.ArraySize = 2 - I;
      } else
        View.Texture1D.MipSlice = 1;
    } else if (Array) {
      View.Texture2DArray.MipSlice = 1;
      View.Texture2DArray.FirstArraySlice = I;
      View.Texture2DArray.ArraySize = 2 - I;
    } else
      View.Texture2D.MipSlice = 1;
    auto *Counter = StructuredStride ? Target.Get() : nullptr;
    Device->CreateUnorderedAccessView(Target.Get(), Counter, &View,
                                      {CPUStart.ptr + I * Step});
    Device->CreateUnorderedAccessView(Target.Get(), Counter, &View,
                                      {GPUCPUStart.ptr + I * Step});
  }
  D3D12_COMMAND_QUEUE_DESC QueueDesc{};
  QueueDesc.Type = Compute ? D3D12_COMMAND_LIST_TYPE_COMPUTE
                           : D3D12_COMMAND_LIST_TYPE_DIRECT;
  ComPtr<ID3D12CommandQueue> Queue;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  ComPtr<ID3D12Fence> Fence, Gate;
  Result = Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandAllocator(QueueDesc.Type,
                                            IID_PPV_ARGS(&Allocator));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandList(0, QueueDesc.Type, Allocator.Get(),
                                       nullptr, IID_PPV_ARGS(&List));
  if (SUCCEEDED(Result))
    Result =
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Fence));
  if (SUCCEEDED(Result) && Ordered)
    Result = Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Gate));
  if (FAILED(Result))
    return report("Create UAV clear command objects", Result);

  ComPtr<ID3D12RootSignature> Root;
  ComPtr<ID3D12PipelineState> Pipeline;
  if (RawLoads) {
    D3D12_DESCRIPTOR_RANGE Range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER Parameters[2]{};
    Parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    Parameters[0].DescriptorTable = {1, &Range};
    Parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    Parameters[1].Descriptor.ShaderRegister = 1;
    D3D12_ROOT_SIGNATURE_DESC RootDesc{};
    RootDesc.NumParameters = std::size(Parameters);
    RootDesc.pParameters = Parameters;
    constexpr char Source[] = R"(
      RWByteAddressBuffer input : register(u0);
      RWByteAddressBuffer output : register(u1);
      [numthreads(1, 1, 1)]
      void main() {
        uint bytes;
        input.GetDimensions(bytes);
        output.Store4(0, input.Load4(bytes - 8));
        output.Store4(16, input.Load4(bytes));
      }
    )";
    Result = createComputePipeline(Device, Source, sizeof(Source) - 1, RootDesc,
                                   Root, Pipeline, nullptr, "cs_5_1");
    if (FAILED(Result))
      return Result;
  }

  ID3D12DescriptorHeap *Heaps[] = {GPU.Get()};
  List->SetDescriptorHeaps(1, Heaps);
  if (StructuredStride)
    List->CopyBufferRegion(Target.Get(), 0, Predicate.Get(), sizeof(UINT64),
                           TargetBytes);
  D3D12_RESOURCE_BARRIER Barrier{};
  Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  Barrier.Transition = {Target.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        StructuredStride ? D3D12_RESOURCE_STATE_COPY_DEST
                                         : D3D12_RESOURCE_STATE_COPY_SOURCE,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
  List->ResourceBarrier(1, &Barrier);
  Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  Barrier.UAV.pResource = Target.Get();
  const FLOAT FloatValues[][4] = {{-0.5f, 0.25f, 1.5f, 0.5f},
                                  {1.5f, -0.25f, 0.0f, 1.0f}};
  const UINT UintValues[][4] = {
      {0xf1234567, 0x7654abcd, 0x2345fedc, 0x89abcdef},
      {0x89abcdef, 0xfedcba98, 0x87654321, 0x456789ab}};
  auto Encode = [&](unsigned char *Destination, bool Overlay) {
    constexpr UINT16 HalfValues[][4] = {{0xb800, 0x3400, 0x3e00, 0x3800},
                                        {0x3e00, 0xb400, 0, 0x3c00}};
    constexpr unsigned char NormalizedValues[][4] = {{0, 64, 255, 128},
                                                     {255, 0, 0, 255}};
    for (UINT C = 0; C < (StructuredStride ? StructuredStride / 4 : Components);
         ++C) {
      const void *Value;
      if (Uint)
        Value = &UintValues[Overlay][StructuredStride ? 0 : C];
      else if (Type && Type->Normalized)
        Value = &NormalizedValues[Overlay][C];
      else if (ComponentBytes == 2)
        Value = &HalfValues[Overlay][C];
      else
        Value = &FloatValues[Overlay][C];
      std::memcpy(Destination + C * ComponentBytes, Value, ComponentBytes);
    }
  };
  auto Clear = [&](UINT Slot, bool Overlay, UINT Count,
                   const D3D12_RECT *Rects) {
    D3D12_GPU_DESCRIPTOR_HANDLE GPUView{GPUStart.ptr + Slot * Step};
    D3D12_CPU_DESCRIPTOR_HANDLE CPUView{CPUStart.ptr + Slot * Step};
    if (Uint)
      List->ClearUnorderedAccessViewUint(GPUView, CPUView, Target.Get(),
                                         UintValues[Overlay], Count, Rects);
    else
      List->ClearUnorderedAccessViewFloat(GPUView, CPUView, Target.Get(),
                                          FloatValues[Overlay], Count, Rects);
  };
  Clear(0, false, 0, nullptr);
  List->ResourceBarrier(1, &Barrier);
  D3D12_RECT Rects[] = {{1, 0, 3, 2}, {2, 1, 4, 3}};
  D3D12_RECT BufferRects[] = {{1, 0, 4, 1}, {3, 0, 6, 1}, {9, 0, 11, 1}};
  if (RawRects || (BufferView && !Raw))
    Clear(1, true, std::size(BufferRects), BufferRects);
  else
    Clear(1, true, Raw ? 0 : std::size(Rects), Raw ? nullptr : Rects);
  List->ResourceBarrier(1, &Barrier);
  List->SetPredication(Predicate.Get(), 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
  Clear(0, true, 0, nullptr);
  List->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
  if (RawLoads) {
    List->ResourceBarrier(1, &Barrier);
    List->SetComputeRootSignature(Root.Get());
    List->SetPipelineState(Pipeline.Get());
    List->SetComputeRootDescriptorTable(0, {GPUStart.ptr + Step});
    List->SetComputeRootUnorderedAccessView(1, Target->GetGPUVirtualAddress());
    List->Dispatch(1, 1, 1);
  }
  Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  Barrier.Transition = {Target.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_COPY_SOURCE};
  List->ResourceBarrier(1, &Barrier);
  std::vector<unsigned char> Expected(Bytes, 0xcd);
  if (BufferView) {
    List->CopyBufferRegion(Readback.Get(), 512, Target.Get(), 0, TargetBytes);
    if (StructuredStride) {
      std::memset(Expected.data() + 512, 0xc7, TargetBytes);
      std::memcpy(Expected.data() + 512 + CounterOffset, &CounterValue,
                  sizeof(CounterValue));
    }
    for (UINT I = 0; I < Words; ++I) {
      bool InOverlay = !StructuredStride && I >= OverlayFirst &&
                       I < OverlayFirst + OverlayWords;
      if (InOverlay && (RawRects || !Raw)) {
        UINT X = I - OverlayFirst;
        InOverlay = (X >= 1 && X < 6) || (X >= 9 && X < 11);
      }
      Encode(Expected.data() + 512 + I * TexelBytes, InOverlay);
    }
    if (StructuredStride)
      for (const auto &Rect : BufferRects)
        for (LONG X = Rect.left; X < Rect.right; ++X)
          std::memcpy(Expected.data() + 512 + OverlayFirst * TexelBytes +
                          X * sizeof(UINT),
                      &UintValues[1][0], sizeof(UINT));
    if (RawLoads) {
      UINT32 Loads[8] = {UintValues[1][0], UintValues[1][0]};
      std::memcpy(Expected.data() + 512, Loads, sizeof(Loads));
    }
  }
  for (UINT I = 0; !BufferView && I < (Array ? 2u : 1u); ++I) {
    D3D12_TEXTURE_COPY_LOCATION Source{};
    Source.pResource = Target.Get();
    Source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    Source.SubresourceIndex = 1 + I * TargetDesc.MipLevels;
    D3D12_TEXTURE_COPY_LOCATION Dest{};
    Dest.pResource = Readback.Get();
    Dest.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    Device->GetCopyableFootprints(&TargetDesc, Source.SubresourceIndex, 1,
                                  512 + I * 1024, &Dest.PlacedFootprint,
                                  nullptr, nullptr, nullptr);
    if (Dest.PlacedFootprint.Offset != 512 + I * 1024 ||
        Dest.PlacedFootprint.Footprint.RowPitch != 256)
      return report("Unexpected clear readback footprint", E_FAIL);
    List->CopyTextureRegion(&Dest, 0, 0, 0, &Source, nullptr);
    for (UINT Z = 0; Z < (Volume ? 4u : 1u); ++Z)
      for (UINT Y = 0; Y < (OneD ? 1u : 4u); ++Y)
        for (UINT X = 0; X < 4; ++X) {
          bool InOverlay =
              (!Array || I) && (!Volume || (Z >= 1 && Z < 3)) &&
              ((X >= 1 && X < 3 && Y < 2) || (X >= 2 && Y >= 1 && Y < 3));
          auto Offset = Dest.PlacedFootprint.Offset +
                        Z * 4 * Dest.PlacedFootprint.Footprint.RowPitch +
                        Y * Dest.PlacedFootprint.Footprint.RowPitch +
                        X * TexelBytes;
          Encode(Expected.data() + Offset, InOverlay);
        }
  }
  Result = List->Close();
  if (FAILED(Result))
    return report("Close UAV clear list", Result);
  CPU.Reset();
  ID3D12CommandList *Lists[] = {List.Get()};
  bool Held = false;
  UINT PendingCompletion = 0;
  Result = [&]() -> HRESULT {
    for (UINT Iteration = 1; Iteration <= 2; ++Iteration) {
      Data = nullptr;
      Result = Readback->Map(0, &NoRead, &Data);
      if (FAILED(Result))
        return report("Map clear readback guards", Result);
      if (!Data) {
        Readback->Unmap(0, &NoRead);
        return report("Missing clear readback memory", E_FAIL);
      }
      std::memset(Data, 0xcd, Bytes);
      Readback->Unmap(0, &Full);
      if (Ordered && Iteration == 2) {
        Result = report("Hold UAV clear queue", Queue->Wait(Gate.Get(), 1));
        if (FAILED(Result))
          return Result;
        Held = true;
      }
      Queue->ExecuteCommandLists(1, Lists);
      Result = report("Signal UAV clear completion",
                      Queue->Signal(Fence.Get(), Iteration));
      if (FAILED(Result))
        return Result;
      PendingCompletion = Iteration;
      if (Held) {
        Result = Readback->Map(0, &Full, &Data);
        if (FAILED(Result))
          return report("Map held UAV clear guards", Result);
        bool Untouched = Data != nullptr;
        if (Data)
          for (UINT I = 0; I < Bytes; ++I)
            Untouched &= static_cast<const unsigned char *>(Data)[I] == 0xcd;
        Readback->Unmap(0, &NoRead);
        if (!Untouched || Fence->GetCompletedValue() != Iteration - 1)
          return report("UAV clear executed before its gate", E_FAIL);
        if (!Reference) {
          List.Reset();
          Allocator.Reset();
        }
        Result = report("Release UAV clear gate", Gate->Signal(1));
        if (FAILED(Result))
          return Result;
        Held = false;
      }
      Result = waitFence(Fence.Get(), Iteration);
      if (FAILED(Result))
        return Result;
      PendingCompletion = 0;
      Data = nullptr;
      Result = Readback->Map(0, &Full, &Data);
      if (FAILED(Result))
        return report("Map UAV clear result", Result);
      bool Exact = Data && std::memcmp(Data, Expected.data(), Bytes) == 0;
      if (Data && !Exact) {
        const auto *Actual = static_cast<const unsigned char *>(Data);
        for (UINT I = 0; I < Bytes; ++I)
          if (Actual[I] != Expected[I]) {
            std::fprintf(stderr,
                         "UAV clear byte %u: expected 0x%02x, actual 0x%02x\n",
                         I, Expected[I], Actual[I]);
            break;
          }
      }
      Readback->Unmap(0, &NoRead);
      if (!Exact)
        return report("UAV clear view or guard mismatch", E_FAIL);
    }
    return S_OK;
  }();
  if (Held) {
    HRESULT Cleanup = report("Release failed UAV clear gate", Gate->Signal(1));
    if (FAILED(Cleanup))
      return Cleanup;
  }
  if (PendingCompletion) {
    HRESULT Cleanup = waitFence(Fence.Get(), PendingCompletion);
    if (FAILED(Cleanup))
      return Cleanup;
  }
  if (FAILED(Result))
    return Result;
  return report("UAV clear exact view and guards",
                Device->GetDeviceRemovedReason());
}

HRESULT exerciseComputeRootValidation(ID3D12Device *Device, bool Reference,
                                      UINT SamplerMismatch, bool Legacy) {
  auto CheckPipeline = [&](const D3D12_VERSIONED_ROOT_SIGNATURE_DESC &Desc,
                           ID3DBlob *Shader, const char *Label,
                           bool Valid) -> HRESULT {
    ComPtr<ID3DBlob> Blob;
    HRESULT Result =
        D3D12SerializeVersionedRootSignature(&Desc, &Blob, nullptr);
    if (FAILED(Result))
      return report("Serialize compute root validation case", Result);
    ComPtr<ID3D12RootSignature> Root;
    Result =
        Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                    Blob->GetBufferSize(), IID_PPV_ARGS(&Root));
    if (FAILED(Result))
      return report("Create compute root validation case", Result);
    D3D12_COMPUTE_PIPELINE_STATE_DESC PipelineDesc{};
    PipelineDesc.pRootSignature = Root.Get();
    PipelineDesc.CS = {Shader->GetBufferPointer(), Shader->GetBufferSize()};
    ComPtr<ID3D12PipelineState> Pipeline;
    Result = Device->CreateComputePipelineState(&PipelineDesc,
                                                IID_PPV_ARGS(&Pipeline));
    report(Label, Result);
    if (SamplerMismatch) {
      HRESULT Expected = Reference ? S_OK : DXGI_ERROR_DEVICE_REMOVED;
      HRESULT Removed = Reference ? S_OK : DXGI_ERROR_DRIVER_INTERNAL_ERROR;
      if (Result != Expected || static_cast<bool>(Pipeline) != Reference ||
          Device->GetDeviceRemovedReason() != Removed)
        return report("Unexpected static sampler mismatch behavior", E_FAIL);
      return report(Reference
                        ? "Stock mismatch accepted without execution"
                        : "Owned mismatch removes device, not clean refusal",
                    S_OK);
    }
    if (Result != (Valid ? S_OK : E_INVALIDARG) ||
        static_cast<bool>(Pipeline) != Valid ||
        Device->GetDeviceRemovedReason() != S_OK)
      return report("Unexpected compute root validation result", E_FAIL);
    return S_OK;
  };
  constexpr char Source[] = R"(
    INPUT_DECL;
    OUTPUT_TYPE Output : register(u1, space3);
    [numthreads(1,1,1)]
    void main() {
      uint value = READ_INPUT;
      WRITE_OUTPUT;
    }
  )";
  enum ViewKind { Raw, Typed, Image, ConstantBuffer };
  constexpr const char *Types[] = {"RWByteAddressBuffer", "RWBuffer<uint>",
                                   "RWTexture2D<uint>"};
  constexpr const char *Writes[] = {"Output.Store(0, value)",
                                    "Output[0] = value",
                                    "Output[uint2(0, 0)] = value"};
  constexpr const char *InputDecls[] = {
      "ByteAddressBuffer Inputs[2] : register(t5, space7)",
      "Buffer<uint> Input : register(t5, space7)",
      "Texture2D<uint> Input : register(t5, space7)",
      "cbuffer Input : register(b5, space7) { uint4 InputValue; }"};
  constexpr const char *Reads[] = {"Inputs[0].Load(0) + Inputs[1].Load(4)",
                                   "Input.Load(0)", "Input.Load(int3(0,0,0))",
                                   "InputValue.w"};
  ComPtr<ID3DBlob> OutputShaders[3], InputShaders[4];
  auto Compile = [&](ViewKind Input, ViewKind Output,
                     ComPtr<ID3DBlob> &Shader) {
    D3D_SHADER_MACRO Macros[] = {{"INPUT_DECL", InputDecls[Input]},
                                 {"READ_INPUT", Reads[Input]},
                                 {"OUTPUT_TYPE", Types[Output]},
                                 {"WRITE_OUTPUT", Writes[Output]},
                                 {nullptr, nullptr}};
    ComPtr<ID3DBlob> Errors;
    HRESULT Result =
        D3DCompile(Source, sizeof(Source) - 1, "compute root checks", Macros,
                   nullptr, "main", "cs_5_1", 0, 0, &Shader, &Errors);
    if (FAILED(Result)) {
      if (Errors)
        std::fprintf(stderr, "%s\n",
                     static_cast<const char *>(Errors->GetBufferPointer()));
      return report("Compile compute root validation shader", Result);
    }
    return S_OK;
  };
  for (auto Kind : {Raw, Typed, Image}) {
    HRESULT Result = Compile(Raw, Kind, OutputShaders[Kind]);
    if (SUCCEEDED(Result) && Kind != Raw)
      Result = Compile(Kind, Raw, InputShaders[Kind]);
    if (FAILED(Result))
      return Result;
  }
  if (HRESULT Result =
          Compile(ConstantBuffer, Raw, InputShaders[ConstantBuffer]);
      FAILED(Result))
    return Result;
  constexpr char UAVSource[] = R"(
    ByteAddressBuffer Inputs[2] : register(t5, space7);
    RWByteAddressBuffer Outputs[2] : register(u1, space3);
    [numthreads(1,1,1)]
    void main() {
      uint value = Inputs[0].Load(0) + Inputs[1].Load(4);
      Outputs[0].Store(0, value);
      Outputs[1].Store(0, value + 1);
    }
  )";
  ComPtr<ID3DBlob> UAVShader;
  if (!SamplerMismatch) {
    ComPtr<ID3DBlob> Errors;
    HRESULT Result =
        D3DCompile(UAVSource, sizeof(UAVSource) - 1, "UAV root checks", nullptr,
                   nullptr, "main", "cs_5_1", 0, 0, &UAVShader, &Errors);
    if (FAILED(Result)) {
      if (Errors)
        std::fprintf(stderr, "%s\n",
                     static_cast<const char *>(Errors->GetBufferPointer()));
      return report("Compile UAV root validation shader", Result);
    }
  }
  constexpr D3D12_SHADER_VISIBILITY All = D3D12_SHADER_VISIBILITY_ALL;
  struct Case {
    const char *Label;
    D3D12_DESCRIPTOR_RANGE_TYPE Type;
    UINT Count, Register, Space;
    D3D12_SHADER_VISIBILITY Visibility;
    bool Valid = false;
    ViewKind Output = Raw;
    bool OutputTable = false;
    ViewKind Input = Raw;
    bool InputTable = true;
    bool InputConstants = false;
  };
  constexpr D3D12_DESCRIPTOR_RANGE_TYPE SRV = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
  constexpr D3D12_DESCRIPTOR_RANGE_TYPE CBV = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
  const Case Cases[] = {
      {"Wrong register range", SRV, 2, 6, 7, All},
      {"Short descriptor range", SRV, 1, 5, 7, All},
      {"Wrong register space", SRV, 2, 5, 8, All},
      {"Wrong descriptor class", D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 5, 7, All},
      {"Graphics-only visibility", SRV, 2, 5, 7, D3D12_SHADER_VISIBILITY_PIXEL},
      {"Compatible compute root", SRV, 2, 5, 7, All, true},
      {"Typed buffer as a root UAV", SRV, 2, 5, 7, All, false, Typed},
      {"Typed buffer in a UAV table", SRV, 2, 5, 7, All, true, Typed, true},
      {"Texture as a root UAV", SRV, 2, 5, 7, All, false, Image},
      {"Texture in a UAV table", SRV, 2, 5, 7, All, true, Image, true},
      {"Typed buffer as a root SRV", SRV, 1, 5, 7, All, false, Raw, false,
       Typed, false},
      {"Typed buffer in an SRV table", SRV, 1, 5, 7, All, true, Raw, false,
       Typed},
      {"Texture as a root SRV", SRV, 1, 5, 7, All, false, Raw, false, Image,
       false},
      {"Texture in an SRV table", SRV, 1, 5, 7, All, true, Raw, false, Image},
      {"Wrong CBV register", CBV, 1, 6, 7, All, false, Raw, false,
       ConstantBuffer},
      {"Wrong CBV register space", CBV, 1, 5, 8, All, false, Raw, false,
       ConstantBuffer},
      {"Wrong CBV descriptor class", SRV, 1, 5, 7, All, false, Raw, false,
       ConstantBuffer},
      {"Graphics-only CBV visibility", CBV, 1, 5, 7,
       D3D12_SHADER_VISIBILITY_PIXEL, false, Raw, false, ConstantBuffer},
      {"Constant buffer in a CBV table", CBV, 1, 5, 7, All, true, Raw, false,
       ConstantBuffer},
      {"Constant buffer as a root CBV", CBV, 1, 5, 7, All, true, Raw, false,
       ConstantBuffer, false},
      {"Constant buffer as inline constants", CBV, 4, 5, 7, All, true, Raw,
       false, ConstantBuffer, false, true},
  };
  for (auto Version :
       {D3D_ROOT_SIGNATURE_VERSION_1_0, D3D_ROOT_SIGNATURE_VERSION_1_1}) {
    if (SamplerMismatch)
      break;
    for (const Case &Test : Cases) {
      D3D12_DESCRIPTOR_RANGE Range{Test.Type, Test.Count, Test.Register,
                                   Test.Space, 0};
      D3D12_DESCRIPTOR_RANGE1 Range1{Test.Type,
                                     Test.Count,
                                     Test.Register,
                                     Test.Space,
                                     D3D12_DESCRIPTOR_RANGE_FLAG_NONE,
                                     0};
      D3D12_DESCRIPTOR_RANGE OutputRange{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1,
                                         3, 0};
      D3D12_DESCRIPTOR_RANGE1 OutputRange1{
          D3D12_DESCRIPTOR_RANGE_TYPE_UAV,           1, 1, 3,
          D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE, 0};
      D3D12_ROOT_PARAMETER Params[2]{};
      Params[0].ShaderVisibility = Test.Visibility;
      D3D12_ROOT_PARAMETER1 Params1[2]{};
      Params1[0].ShaderVisibility = Test.Visibility;
      if (Test.InputTable) {
        Params[0].ParameterType = Params1[0].ParameterType =
            D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        Params[0].DescriptorTable = {1, &Range};
        Params1[0].DescriptorTable = {1, &Range1};
      } else if (Test.InputConstants) {
        Params[0].ParameterType = Params1[0].ParameterType =
            D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        Params[0].Constants =
            Params1[0].Constants = {Test.Register, Test.Space, Test.Count};
      } else {
        Params[0].ParameterType = Params1[0].ParameterType =
            Test.Input == ConstantBuffer ? D3D12_ROOT_PARAMETER_TYPE_CBV
                                         : D3D12_ROOT_PARAMETER_TYPE_SRV;
        Params[0].Descriptor = {Test.Register, Test.Space};
        Params1[0].Descriptor = {Test.Register, Test.Space,
                                 D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
      }
      if (Test.OutputTable) {
        Params[1].ParameterType = Params1[1].ParameterType =
            D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        Params[1].DescriptorTable = {1, &OutputRange};
        Params1[1].DescriptorTable = {1, &OutputRange1};
      } else {
        Params[1].ParameterType = Params1[1].ParameterType =
            D3D12_ROOT_PARAMETER_TYPE_UAV;
        Params[1].Descriptor = {1, 3};
        Params1[1].Descriptor = {1, 3,
                                 D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
      }
      D3D12_VERSIONED_ROOT_SIGNATURE_DESC Desc{};
      Desc.Version = Version;
      if (Version == D3D_ROOT_SIGNATURE_VERSION_1_0)
        Desc.Desc_1_0 = {2, Params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
      else
        Desc.Desc_1_1 = {2, Params1, 0, nullptr,
                         D3D12_ROOT_SIGNATURE_FLAG_NONE};
      ID3DBlob *Shader = Test.Input == Raw ? OutputShaders[Test.Output].Get()
                                           : InputShaders[Test.Input].Get();
      HRESULT Result = CheckPipeline(Desc, Shader, Test.Label, Test.Valid);
      if (FAILED(Result))
        return Result;
    }
    struct UAVCase {
      const char *Label;
      D3D12_DESCRIPTOR_RANGE_TYPE Type;
      UINT Count, Register, Space;
      D3D12_SHADER_VISIBILITY Visibility;
      bool Valid = false;
    };
    const UAVCase UAVCases[] = {
        {"Wrong UAV register", D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 2, 3, All},
        {"Short UAV descriptor range", D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 3,
         All},
        {"Wrong UAV register space", D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 1, 4,
         All},
        {"Wrong UAV descriptor class", SRV, 2, 1, 3, All},
        {"Graphics-only UAV visibility", D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 1,
         3, D3D12_SHADER_VISIBILITY_PIXEL},
        {"Compatible UAV array", D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 1, 3, All,
         true},
    };
    for (const auto &Test : UAVCases) {
      D3D12_DESCRIPTOR_RANGE Ranges[] = {
          {SRV, 2, 5, 7, 0},
          {Test.Type, Test.Count, Test.Register, Test.Space, 0}};
      D3D12_DESCRIPTOR_RANGE1 Ranges1[] = {
          {SRV, 2, 5, 7, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0},
          {Test.Type, Test.Count, Test.Register, Test.Space,
           D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE, 0}};
      D3D12_ROOT_PARAMETER Params[2]{};
      D3D12_ROOT_PARAMETER1 Params1[2]{};
      for (UINT I = 0; I < 2; ++I) {
        Params[I].ParameterType = Params1[I].ParameterType =
            D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        Params[I].DescriptorTable = {1, &Ranges[I]};
        Params1[I].DescriptorTable = {1, &Ranges1[I]};
      }
      Params[1].ShaderVisibility = Params1[1].ShaderVisibility =
          Test.Visibility;
      D3D12_VERSIONED_ROOT_SIGNATURE_DESC Desc{};
      Desc.Version = Version;
      if (Version == D3D_ROOT_SIGNATURE_VERSION_1_0)
        Desc.Desc_1_0 = {2, Params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
      else
        Desc.Desc_1_1 = {2, Params1, 0, nullptr,
                         D3D12_ROOT_SIGNATURE_FLAG_NONE};
      HRESULT Result =
          CheckPipeline(Desc, UAVShader.Get(), Test.Label, Test.Valid);
      if (FAILED(Result))
        return Result;
    }
  }
  constexpr char SamplerSource[] = R"(
    Texture2D<float> Input : register(t0);
    SAMPLER_TYPE Sampler : register(s5, space7);
    RWByteAddressBuffer Output : register(u0);
    [numthreads(1,1,1)]
    void main() { Output.Store(0, asuint(SAMPLE)); }
  )";
  for (bool Comparison : {false, true}) {
    if (SamplerMismatch && Comparison != (SamplerMismatch == 2))
      continue;
    D3D_SHADER_MACRO Macros[] = {
        {"SAMPLER_TYPE",
         Comparison ? "SamplerComparisonState" : "SamplerState"},
        {"SAMPLE", Comparison ? "Input.SampleCmpLevelZero(Sampler, 0.5, 0.25)"
                              : "Input.SampleLevel(Sampler, 0.5, 0)"},
        {nullptr, nullptr}};
    ComPtr<ID3DBlob> Shader, Errors;
    HRESULT Result = D3DCompile(SamplerSource, sizeof(SamplerSource) - 1,
                                "sampler compatibility", Macros, nullptr,
                                "main", "cs_5_1", 0, 0, &Shader, &Errors);
    if (FAILED(Result)) {
      if (Errors)
        std::fprintf(stderr, "%s\n",
                     static_cast<const char *>(Errors->GetBufferPointer()));
      return report("Compile sampler validation shader", Result);
    }
    D3D12_DESCRIPTOR_RANGE Range{SRV, 1, 0, 0, 0};
    D3D12_DESCRIPTOR_RANGE1 Range1{
        SRV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0};
    D3D12_ROOT_PARAMETER Params[3]{};
    Params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    Params[0].DescriptorTable = {1, &Range};
    Params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    D3D12_ROOT_PARAMETER1 Params1[3]{};
    Params1[0].ParameterType = Params[0].ParameterType;
    Params1[0].DescriptorTable = {1, &Range1};
    Params1[1].ParameterType = Params[1].ParameterType;
    D3D12_STATIC_SAMPLER_DESC Sampler{};
    Sampler.AddressU = Sampler.AddressV = Sampler.AddressW =
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    Sampler.MaxAnisotropy = 1;
    Sampler.MaxLOD = D3D12_FLOAT32_MAX;
    struct SamplerCase {
      const char *Label;
      UINT Register, Space;
      D3D12_SHADER_VISIBILITY Visibility;
      bool Valid;
      bool WrongMode = false;
      bool Table = false;
      D3D12_DESCRIPTOR_RANGE_TYPE Type = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    };
    const SamplerCase SamplerCases[] = {
        {"Wrong static sampler register", 6, 7, All, false},
        {"Wrong static sampler space", 5, 8, All, false},
        {"Graphics-only static sampler", 5, 7, D3D12_SHADER_VISIBILITY_PIXEL,
         false},
        {"Matching static sampler declaration", 5, 7, All, true},
        {"Wrong static sampler filter mode", 5, 7, All, false, true},
        {"Wrong sampler-table register", 6, 7, All, false, false, true},
        {"Wrong sampler-table space", 5, 8, All, false, false, true},
        {"Graphics-only sampler table", 5, 7, D3D12_SHADER_VISIBILITY_PIXEL,
         false, false, true},
        {"Matching sampler-table declaration", 5, 7, All, true, false, true},
        {"Wrong sampler-table descriptor class", 5, 7, All, false, false, true,
         SRV},
    };
    for (auto Version :
         {D3D_ROOT_SIGNATURE_VERSION_1_0, D3D_ROOT_SIGNATURE_VERSION_1_1}) {
      if (SamplerMismatch &&
          (Version == D3D_ROOT_SIGNATURE_VERSION_1_0) != Legacy)
        continue;
      for (const auto &Test : SamplerCases) {
        if (Test.WrongMode != (SamplerMismatch != 0))
          continue;
        Sampler.ShaderRegister = Test.Register;
        Sampler.RegisterSpace = Test.Space;
        Sampler.ShaderVisibility = Test.Visibility;
        Sampler.Filter = Comparison != Test.WrongMode
                             ? D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT
                             : D3D12_FILTER_MIN_MAG_MIP_POINT;
        Sampler.ComparisonFunc = Comparison ? D3D12_COMPARISON_FUNC_LESS
                                            : D3D12_COMPARISON_FUNC_NEVER;
        D3D12_DESCRIPTOR_RANGE SamplerRange{Test.Type, 1, Test.Register,
                                            Test.Space, 0};
        D3D12_DESCRIPTOR_RANGE1 SamplerRange1{Test.Type,
                                              1,
                                              Test.Register,
                                              Test.Space,
                                              D3D12_DESCRIPTOR_RANGE_FLAG_NONE,
                                              0};
        Params[2].ParameterType = Params1[2].ParameterType =
            D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        Params[2].ShaderVisibility = Params1[2].ShaderVisibility =
            Test.Visibility;
        Params[2].DescriptorTable = {1, &SamplerRange};
        Params1[2].DescriptorTable = {1, &SamplerRange1};
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC Desc{};
        Desc.Version = Version;
        if (Version == D3D_ROOT_SIGNATURE_VERSION_1_0)
          Desc.Desc_1_0 = {Test.Table ? 3u : 2u, Params, Test.Table ? 0u : 1u,
                           Test.Table ? nullptr : &Sampler,
                           D3D12_ROOT_SIGNATURE_FLAG_NONE};
        else
          Desc.Desc_1_1 = {Test.Table ? 3u : 2u, Params1, Test.Table ? 0u : 1u,
                           Test.Table ? nullptr : &Sampler,
                           D3D12_ROOT_SIGNATURE_FLAG_NONE};
        Result = CheckPipeline(Desc, Shader.Get(), Test.Label, Test.Valid);
        if (FAILED(Result))
          return Result;
      }
    }
  }
  return S_OK;
}

HRESULT exerciseStaticSamplerBudget(ID3D12Device *Device, bool Legacy,
                                    bool Reference) {
  constexpr UINT Limit = D3D12_MAX_LIVE_STATIC_SAMPLERS;
  constexpr UINT Half = Limit / 2;
  auto Create = [&](UINT First, UINT Count, UINT Space,
                    ComPtr<ID3D12RootSignature> &Root, bool Fits,
                    const char *Label) -> HRESULT {
    std::vector<D3D12_STATIC_SAMPLER_DESC> Samplers(Count);
    for (UINT I = 0; I < Count; ++I) {
      auto &Sampler = Samplers[I];
      Sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
      Sampler.AddressU = Sampler.AddressV = Sampler.AddressW =
          D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
      Sampler.MaxAnisotropy = 1;
      Sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
      Sampler.MipLODBias = static_cast<float>(First + I) / 128.0f;
      Sampler.MaxLOD = D3D12_FLOAT32_MAX;
      Sampler.ShaderRegister = I;
      Sampler.RegisterSpace = Space;
    }
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC Desc{};
    if (Legacy) {
      Desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
      Desc.Desc_1_0.NumStaticSamplers = Count;
      Desc.Desc_1_0.pStaticSamplers = Samplers.data();
    } else {
      Desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
      Desc.Desc_1_1.NumStaticSamplers = Count;
      Desc.Desc_1_1.pStaticSamplers = Samplers.data();
    }
    ComPtr<ID3DBlob> Blob;
    HRESULT Result =
        report("Serialize static sampler budget root",
               D3D12SerializeVersionedRootSignature(&Desc, &Blob, nullptr));
    if (FAILED(Result))
      return Result;
    Result =
        report(Label, Device->CreateRootSignature(
                          0, Blob->GetBufferPointer(), Blob->GetBufferSize(),
                          IID_PPV_ARGS(Root.ReleaseAndGetAddressOf())));
    if ((Fits ? Result != S_OK || !Root : Result != E_OUTOFMEMORY || Root) ||
        Device->GetDeviceRemovedReason() != S_OK)
      return report("Unexpected static sampler budget result", E_FAIL);
    return S_OK;
  };
  ComPtr<ID3D12RootSignature> A, B, Duplicate, Refill, Excess;
  HRESULT Result = Create(0, Half, 0, A, true, "Create first sampler set");
  if (SUCCEEDED(Result))
    Result = Create(Half, Limit - Half, 0, B, true, "Fill sampler budget");
  if (SUCCEEDED(Result))
    Result = Create(0, 1, 1, Duplicate, true, "Share sampler at budget");
  if (SUCCEEDED(Result) && !Reference)
    Result = Create(Limit - 1, 2, 0, Excess, false, "Reject excess sampler");
  if (FAILED(Result))
    return Result;
  A.Reset();
  Result =
      Create(1, Half - 1, 0, Refill, true, "Refill released sampler slots");
  if (SUCCEEDED(Result) && !Reference)
    Result =
        Create(Limit, 1, 0, Excess, false, "Reject while duplicate is live");
  if (FAILED(Result))
    return Result;
  Duplicate.Reset();
  if (!Reference)
    Result =
        Create(Limit, 2, 0, Excess, false, "Roll back partial reservation");
  if (FAILED(Result))
    return Result;
  return Create(Limit + 1, 1, 0, Excess, true,
                "Reuse last released sampler slot");
}

HRESULT exerciseRootPromises(ID3D12Device *Device, D3D12_SHADER_BYTECODE Shader,
                             bool Ordered, bool Reference, bool Tables,
                             UINT Flags, bool Legacy, bool Unbounded,
                             bool FiniteRanges, RootPromiseFault Fault,
                             RootPromiseViewKind ViewKind) {
  const bool InvalidAccess = Fault != RootPromiseFault::None;
  const bool HeldFailureQueue = Fault == RootPromiseFault::HeldQueue;
  const bool ImageUAV1D = ViewKind == RootPromiseViewKind::ImageUAV1D ||
                          ViewKind == RootPromiseViewKind::FiniteImageUAV1D;
  const bool ImageUAV3D = ViewKind == RootPromiseViewKind::ImageUAV3D ||
                          ViewKind == RootPromiseViewKind::FiniteImageUAV3D;
  const bool Array1DUAV = ViewKind == RootPromiseViewKind::Array1DUAV ||
                          ViewKind == RootPromiseViewKind::FiniteArray1DUAV;
  const bool ArrayUAV = isArrayUAVPromise(ViewKind);
  const bool FiniteImage = isFiniteImagePromise(ViewKind);
  const bool FiniteBuffers = isFiniteBufferPromise(ViewKind);
  const bool Finite = FiniteImage || FiniteBuffers;
  const bool ImageUAV = ImageUAV1D || ImageUAV3D || ArrayUAV || FiniteImage ||
                        ViewKind == RootPromiseViewKind::ImageUAV;
  const bool AllClasses = Unbounded || Finite;
  const bool StaticImage =
      Finite && (Flags & D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC);
  const bool FilteredComparison =
      ViewKind == RootPromiseViewKind::FilteredComparison ||
      ViewKind == RootPromiseViewKind::FiniteFilteredComparison;
  const bool Comparison = FilteredComparison ||
                          ViewKind == RootPromiseViewKind::Comparison ||
                          ViewKind == RootPromiseViewKind::FiniteComparison;
  const bool AddressSampling =
      ViewKind == RootPromiseViewKind::AddressSampling ||
      ViewKind == RootPromiseViewKind::FiniteAddressSampling;
  const bool CubeSRV = isCubeSRVPromise(ViewKind);
  const bool CubeArraySRV = isCubeArraySRVPromise(ViewKind);
  const bool Image1DSRV = ViewKind == RootPromiseViewKind::Image1DSRV ||
                          ViewKind == RootPromiseViewKind::FiniteImage1DSRV;
  const bool Image3DSRV = ViewKind == RootPromiseViewKind::Image3DSRV ||
                          ViewKind == RootPromiseViewKind::FiniteImage3DSRV;
  const UINT SampledMips = sampledPromiseMips(ViewKind);
  const UINT SampledWidth =
      AddressSampling || FilteredComparison || SampledMips > 1 ? 2 : 1;
  const UINT SampledHeight = CubeSRV || Image3DSRV ? 2 : 1;
  const UINT SampledDepth = Image3DSRV ? 2 : 1;
  const UINT ComparisonSamplerCount = FilteredComparison ? 4 : 2;
  const bool Array1DSRV = ViewKind == RootPromiseViewKind::Array1DSRV ||
                          ViewKind == RootPromiseViewKind::FiniteArray1DSRV;
  const bool ArraySRV = isArraySRVPromise(ViewKind);
  const UINT SampledLayers = sampledPromiseLayers(ViewKind);
  const bool TableAlias = ViewKind == RootPromiseViewKind::TableAlias;
  const bool Structured = ViewKind == RootPromiseViewKind::Structured ||
                          ViewKind == RootPromiseViewKind::FiniteStructured;
  const bool Raw = ViewKind != RootPromiseViewKind::Typed &&
                   ViewKind != RootPromiseViewKind::FiniteTyped && !Structured;
  const UINT Components = Structured ? 3 : 1;
  const UINT InputFirstWord = Structured ? 6 : 4;
  // The fifth dispatch writes through word 56; keep buffer inputs beyond it.
  const UINT ExtraFirstWord =
      FiniteBuffers ? (Structured ? 57 : 58) : (Structured ? 54 : 56);
  const UINT Classes = AllClasses ? 4 : 2;
  const UINT Count = AllClasses ? 300 : 1;
  const UINT ConstantsIndex = Classes + (AllClasses ? 2 : 1);
  const UINT DispatchCount = ImageUAV || FiniteBuffers ? 5 : Unbounded ? 4 : 3;
  const bool UnboundedRanges = Unbounded && !FiniteRanges;
  constexpr UINT SamplerCount = 2048;
  constexpr UINT LastOddLaneSampler = 3 * 521;
  auto SamplerSlot = [&](UINT HeapIndex, UINT Index) {
    UINT Slot = HeapIndex ^ (Index & 1);
    if ((AddressSampling || FilteredComparison) &&
        (Index == LastOddLaneSampler || Index == SamplerCount - 1))
      Slot += 2;
    return Slot;
  };
  if (AllClasses) {
    D3D12_FEATURE_DATA_D3D12_OPTIONS Options{};
    HRESULT Status =
        report("Query unbounded binding tier",
               Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS,
                                           &Options, sizeof(Options)));
    if (FAILED(Status))
      return Status;
    if (Options.ResourceBindingTier < D3D12_RESOURCE_BINDING_TIER_3)
      return report("All-class promise controls require binding tier 3",
                    E_FAIL);
  }
  D3D12_FEATURE_DATA_ROOT_SIGNATURE Support{D3D_ROOT_SIGNATURE_VERSION_1_1};
  HRESULT Result =
      report("Query root-signature version",
             Device->CheckFeatureSupport(D3D12_FEATURE_ROOT_SIGNATURE, &Support,
                                         sizeof(Support)));
  if (FAILED(Result))
    return Result;
  if (Support.HighestVersion < (Legacy ? D3D_ROOT_SIGNATURE_VERSION_1_0
                                       : D3D_ROOT_SIGNATURE_VERSION_1_1))
    return report("Missing root-signature version", E_FAIL);
  D3D12_DESCRIPTOR_RANGE1 Ranges[5]{};
  D3D12_DESCRIPTOR_RANGE1 AliasedSRVs[2]{};
  D3D12_ROOT_PARAMETER1 Parameters[7]{};
  Parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  Parameters[0].Descriptor = {3, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
  for (UINT I = 0; I < Classes; ++I) {
    auto &Parameter = Parameters[I + 1];
    if (Tables) {
      Ranges[I] = {I == 2   ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV
                   : I == 1 ? D3D12_DESCRIPTOR_RANGE_TYPE_CBV
                            : D3D12_DESCRIPTOR_RANGE_TYPE_SRV,
                   UnboundedRanges ? UINT_MAX : Count,
                   3,
                   I == 3 ? 8u : 7u,
                   Finite && I == 2
                       ? D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE
                       : static_cast<D3D12_DESCRIPTOR_RANGE_FLAGS>(Flags),
                   0};
      Parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      Parameter.DescriptorTable = {1, &Ranges[I]};
    } else {
      Parameter.ParameterType =
          I ? D3D12_ROOT_PARAMETER_TYPE_CBV : D3D12_ROOT_PARAMETER_TYPE_SRV;
      Parameter.Descriptor = {3, 7,
                              static_cast<D3D12_ROOT_DESCRIPTOR_FLAGS>(Flags)};
    }
  }
  if (AllClasses) {
    Ranges[Classes] = {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER,
                       UnboundedRanges ? UINT_MAX : SamplerCount,
                       3,
                       8,
                       Finite
                           ? D3D12_DESCRIPTOR_RANGE_FLAG_NONE
                           : D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE,
                       0};
    Parameters[Classes + 1].ParameterType =
        D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    Parameters[Classes + 1].DescriptorTable = {1, &Ranges[Classes]};
  }
  if (TableAlias) {
    AliasedSRVs[0] = AliasedSRVs[1] = Ranges[0];
    AliasedSRVs[1].BaseShaderRegister = 7;
    AliasedSRVs[1].RegisterSpace = 8;
    Parameters[1].DescriptorTable = {2, AliasedSRVs};
  }
  Parameters[ConstantsIndex].ParameterType =
      D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  Parameters[ConstantsIndex].Constants = {0, 0, 2};
  ComPtr<ID3DBlob> Blob, Errors;
  if (Legacy) {
    D3D12_ROOT_PARAMETER LegacyParameters[7]{};
    D3D12_DESCRIPTOR_RANGE LegacyRanges[6]{};
    UINT RangeCursor = 0;
    for (UINT I = 0; I <= ConstantsIndex; ++I) {
      const auto &Input = Parameters[I];
      auto &Output = LegacyParameters[I];
      Output.ParameterType = Input.ParameterType;
      if (Input.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
        const auto &Table = Input.DescriptorTable;
        Output.DescriptorTable = {Table.NumDescriptorRanges,
                                  &LegacyRanges[RangeCursor]};
        for (UINT J = 0; J < Table.NumDescriptorRanges; ++J) {
          const auto &Range = Table.pDescriptorRanges[J];
          LegacyRanges[RangeCursor++] = {
              Range.RangeType, Range.NumDescriptors, Range.BaseShaderRegister,
              Range.RegisterSpace, Range.OffsetInDescriptorsFromTableStart};
        }
      } else if (Input.ParameterType ==
                 D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)
        Output.Constants = Input.Constants;
      else
        Output.Descriptor = {Input.Descriptor.ShaderRegister,
                             Input.Descriptor.RegisterSpace};
    }
    D3D12_ROOT_SIGNATURE_DESC Desc{};
    Desc.NumParameters = ConstantsIndex + 1;
    Desc.pParameters = LegacyParameters;
    Result = report("Serialize 1.0 root promises",
                    D3D12SerializeRootSignature(
                        &Desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &Blob, &Errors));
  } else {
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC Desc{};
    Desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    Desc.Desc_1_1.NumParameters = ConstantsIndex + 1;
    Desc.Desc_1_1.pParameters = Parameters;
    Result =
        report("Serialize 1.1 root promises",
               D3D12SerializeVersionedRootSignature(&Desc, &Blob, &Errors));
  }
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12RootSignature> Root;
  Result = report("Create root promises",
                  Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                              Blob->GetBufferSize(),
                                              IID_PPV_ARGS(&Root)));
  if (FAILED(Result))
    return Result;
  D3D12_COMPUTE_PIPELINE_STATE_DESC PipelineDesc{};
  PipelineDesc.pRootSignature = Root.Get();
  PipelineDesc.CS = Shader;
  ComPtr<ID3D12PipelineState> Pipeline;
  Result = report("Create root-promise pipeline",
                  Device->CreateComputePipelineState(&PipelineDesc,
                                                     IID_PPV_ARGS(&Pipeline)));
  if (FAILED(Result))
    return Result;
  constexpr UINT Bytes = 256, SeedOffset = 1024;
  static constexpr UINT UAVMipCount = 2;
  constexpr UINT UAVArrayLayers = 3;
  constexpr UINT UAVUploadStart = 2048, UAVReadbackStart = 512;
  constexpr UINT FootprintAlignment = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
  constexpr UINT ArrayUAVUploadBytes =
      UAVUploadStart + UAVArrayLayers * UAVMipCount * FootprintAlignment;
  constexpr UINT MaxUploadBytes = 3072 + 24 * FootprintAlignment;
  constexpr UINT MaxReadbackBytes =
      UAVReadbackStart + UAVArrayLayers * UAVMipCount * FootprintAlignment;
  auto SampledLayerOffset = [&](UINT Subresource) {
    const UINT ImageOffset =
        FiniteImage && (ArraySRV || SampledMips > 1) ? 3072 : 1536;
    return ImageOffset +
           Subresource * FootprintAlignment * (Image3DSRV ? 2 : 1);
  };
  const UINT SampledSubresources = SampledLayers * SampledMips;
  const UINT UAVSubresources = UAVMipCount * (ArrayUAV ? UAVArrayLayers : 1);
  const UINT UploadBytes = SampledMips > 1
                               ? SampledLayerOffset(SampledSubresources)
                           : FiniteImage && ArraySRV ? 4608
                           : ArrayUAV                ? ArrayUAVUploadBytes
                           : ImageUAV3D              ? 3584
                                                     : 3072;
  const UINT ReadbackBytes = ArrayUAV     ? MaxReadbackBytes
                             : ImageUAV3D ? 2048
                             : ImageUAV   ? 1536
                                          : Bytes;
  auto Depth = [&](UINT Mip) { return ImageUAV3D ? 4u >> Mip : 1u; };
  auto FirstW = [&](UINT Mip) { return ImageUAV3D ? 2u >> Mip : 0u; };
  auto FirstLayer = [](UINT Mip) { return Mip + 1; };
  auto SelectedSubresource = [&](UINT Mip) {
    return ArrayUAV ? Mip + UAVMipCount * FirstLayer(Mip) : Mip;
  };
  auto UAVOffset = [&](UINT Start, UINT Subresource) {
    return Start + Subresource * FootprintAlignment * (ImageUAV3D ? 2 : 1);
  };
  auto ImageFootprint = [&](UINT Offset, UINT Mip) {
    return D3D12_PLACED_SUBRESOURCE_FOOTPRINT{
        Offset, {DXGI_FORMAT_R32_UINT, 10u >> Mip, 1, Depth(Mip), 256}};
  };
  D3D12_HEAP_PROPERTIES Heap{};
  Heap.Type = D3D12_HEAP_TYPE_UPLOAD;
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Desc.Width = UploadBytes;
  Desc.Height = 1;
  Desc.DepthOrArraySize = Desc.MipLevels = 1;
  Desc.SampleDesc.Count = 1;
  Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ComPtr<ID3D12Resource> Upload, Output, Readback;
  Result =
      report("Create root-promise input",
             Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Desc,
                                             D3D12_RESOURCE_STATE_GENERIC_READ,
                                             nullptr, IID_PPV_ARGS(&Upload)));
  if (FAILED(Result))
    return Result;
  Heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  Desc.Width = Bytes;
  Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  Result =
      report("Create root-promise output",
             Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Desc,
                                             D3D12_RESOURCE_STATE_COPY_DEST,
                                             nullptr, IID_PPV_ARGS(&Output)));
  if (FAILED(Result))
    return Result;
  Heap.Type = D3D12_HEAP_TYPE_READBACK;
  Desc.Width = ReadbackBytes;
  Desc.Flags = D3D12_RESOURCE_FLAG_NONE;
  Result =
      report("Create root-promise readback",
             Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Desc,
                                             D3D12_RESOURCE_STATE_COPY_DEST,
                                             nullptr, IID_PPV_ARGS(&Readback)));
  if (FAILED(Result))
    return Result;
  D3D12_RANGE NoRead{0, 0}, Full{0, ReadbackBytes}, FullUpload{0, UploadBytes};
  std::array<UINT, MaxUploadBytes / sizeof(UINT)> Source;
  Source.fill(0xabababab);
  auto WriteSource = [&](UINT Iteration) {
    for (UINT I = 0; I < 5; ++I) {
      for (UINT C = 0; C < Components; ++C) {
        Source[InputFirstWord + I * Components + C] =
            100 + Iteration * 10000 + I * 13 + C * 37;
        Source[132 + I * Components + C] =
            1000 + Iteration * 10000 + I * 17 + C * 41;
      }
    }
    Source[64] = 17 + Iteration * 100;
    Source[192] = 29 + Iteration * 100;
    if (AllClasses) {
      for (UINT C = 0; C < Components; ++C) {
        Source[SeedOffset / sizeof(UINT) + ExtraFirstWord + C] =
            401 + Iteration * 700 + C * 103;
        Source[SeedOffset / sizeof(UINT) + 60 + C] =
            503 + Iteration * 700 + C * 109;
      }
      float Texel = Comparison ? (Iteration & 1 ? 0.75f : 0.25f)
                               : static_cast<float>(11 + Iteration * 10);
      for (UINT Layer = 0; Layer < SampledLayers; ++Layer)
        for (UINT Mip = 0; Mip < SampledMips; ++Mip) {
          float LayerTexel = Texel + Layer * 64 + Mip * 1024;
          for (UINT Z = 0; Z < std::max(1u, SampledDepth >> Mip); ++Z)
            for (UINT Y = 0; Y < std::max(1u, SampledHeight >> Mip); ++Y)
              for (UINT X = 0; X < (SampledWidth >> Mip); ++X) {
                float Pixel = LayerTexel +
                              (SampledMips > 1 ? X * 8 + Y * 16 + Z * 32 : 0);
                std::memcpy(
                    &Source[(SampledLayerOffset(Layer * SampledMips + Mip) +
                             (Z * std::max(1u, SampledHeight >> Mip) + Y) *
                                 256) /
                                sizeof(UINT) +
                            X],
                    &Pixel, sizeof(Pixel));
              }
        }
      if (SampledWidth == 2 && SampledMips == 1) {
        float SecondTexel = FilteredComparison ? 1 - Texel : Texel + 16;
        std::memcpy(&Source[SampledLayerOffset(0) / sizeof(UINT) + 1],
                    &SecondTexel, sizeof(SecondTexel));
      }
    }
    if (ImageUAV)
      for (UINT Subresource = 0; Subresource < UAVSubresources; ++Subresource) {
        UINT Mip = Subresource % UAVMipCount;
        UINT Layer = Subresource / UAVMipCount;
        for (UINT Z = 0; Z < Depth(Mip); ++Z)
          for (UINT I = 0; I < 5; ++I)
            Source[(UAVOffset(UAVUploadStart, Subresource) + Z * 256) /
                       sizeof(UINT) +
                   I] = (Mip ? 503 : 401) + Iteration * 700 +
                        (Layer + Z) * 311 + I * (Mip ? 23 : 17);
      }
    void *Memory = nullptr;
    HRESULT Status =
        report("Map root-promise input", Upload->Map(0, &NoRead, &Memory));
    if (FAILED(Status))
      return Status;
    if (Memory)
      std::memcpy(Memory, Source.data(), UploadBytes);
    Upload->Unmap(0, &FullUpload);
    return Memory ? S_OK : report("Missing root-promise input", E_FAIL);
  };
  Result = WriteSource(0);
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12Resource> Image;
  ComPtr<ID3D12Resource> WritableImage;
  ComPtr<ID3D12DescriptorHeap> CPUHeap, GPUHeaps[2];
  ComPtr<ID3D12DescriptorHeap> CPUSamplers, GPUSamplers[2];
  UINT Stride = 0, SamplerStride = 0;
  if (ImageUAV) {
    D3D12_RESOURCE_DESC ImageDesc{};
    ImageDesc.Dimension = ImageUAV1D || Array1DUAV
                              ? D3D12_RESOURCE_DIMENSION_TEXTURE1D
                          : ImageUAV3D ? D3D12_RESOURCE_DIMENSION_TEXTURE3D
                                       : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    ImageDesc.Width = 10;
    ImageDesc.Height = 1;
    ImageDesc.DepthOrArraySize =
        static_cast<UINT16>(ArrayUAV ? UAVArrayLayers : Depth(0));
    ImageDesc.MipLevels = UAVMipCount;
    ImageDesc.Format = DXGI_FORMAT_R32_UINT;
    ImageDesc.SampleDesc.Count = 1;
    ImageDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    Heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    Result = report(
        "Create unbounded UAV image",
        Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &ImageDesc,
                                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                        IID_PPV_ARGS(&WritableImage)));
    if (FAILED(Result))
      return Result;
  }
  if (AllClasses) {
    D3D12_RESOURCE_DESC ImageDesc{};
    ImageDesc.Dimension = Array1DSRV || Image1DSRV
                              ? D3D12_RESOURCE_DIMENSION_TEXTURE1D
                          : Image3DSRV ? D3D12_RESOURCE_DIMENSION_TEXTURE3D
                                       : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    ImageDesc.Width = SampledWidth;
    ImageDesc.Height = SampledHeight;
    ImageDesc.DepthOrArraySize =
        static_cast<UINT16>(Image3DSRV ? SampledDepth : SampledLayers);
    ImageDesc.MipLevels = static_cast<UINT16>(SampledMips);
    ImageDesc.Format = DXGI_FORMAT_R32_FLOAT;
    ImageDesc.SampleDesc.Count = 1;
    Heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    Result = report(
        "Create unbounded image",
        Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &ImageDesc,
                                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                        IID_PPV_ARGS(&Image)));
    if (FAILED(Result))
      return Result;
    D3D12_DESCRIPTOR_HEAP_DESC SamplerHeapDesc{};
    SamplerHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    SamplerHeapDesc.NumDescriptors = FilteredComparison ? (Unbounded ? 5 : 4)
                                     : AddressSampling  ? 4
                                     : Comparison && Unbounded ? 3
                                                               : 2;
    Result = report("Create unbounded CPU samplers",
                    Device->CreateDescriptorHeap(&SamplerHeapDesc,
                                                 IID_PPV_ARGS(&CPUSamplers)));
    if (FAILED(Result))
      return Result;
    SamplerStride =
        Device->GetDescriptorHandleIncrementSize(SamplerHeapDesc.Type);
    if (!SamplerStride)
      return report("Missing unbounded sampler stride", E_FAIL);
    auto CPU = CPUSamplers->GetCPUDescriptorHandleForHeapStart();
    for (UINT I = 0; I < SamplerHeapDesc.NumDescriptors; ++I) {
      D3D12_SAMPLER_DESC Sampler{};
      bool ComparisonFilter = Comparison && I < ComparisonSamplerCount;
      Sampler.Filter = ComparisonFilter
                           ? D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT
                       : AddressSampling || (SampledMips > 1 && (I & 1))
                           ? D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT
                           : D3D12_FILTER_MIN_MAG_MIP_POINT;
      if (FilteredComparison && ComparisonFilter && I >= 2)
        Sampler.Filter = D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
      Sampler.AddressU = Sampler.AddressV = Sampler.AddressW =
          D3D12_TEXTURE_ADDRESS_MODE_BORDER;
      if (AddressSampling) {
        constexpr D3D12_TEXTURE_ADDRESS_MODE Modes[] = {
            D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_TEXTURE_ADDRESS_MODE_MIRROR,
            D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
            D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE};
        Sampler.AddressU = Modes[I];
      }
      Sampler.MaxAnisotropy = 1;
      Sampler.ComparisonFunc = !ComparisonFilter ? D3D12_COMPARISON_FUNC_NEVER
                               : I & 1           ? D3D12_COMPARISON_FUNC_GREATER
                                                 : D3D12_COMPARISON_FUNC_LESS;
      Sampler.MaxLOD = D3D12_FLOAT32_MAX;
      Sampler.BorderColor[0] =
          Comparison ? (I ? 0.625f : 0.875f) : (I ? 47.0f : 31.0f);
      Sampler.BorderColor[3] = 1.0f;
      Device->CreateSampler(&Sampler, {CPU.ptr + I * SamplerStride});
    }
    Result = report("Create unbounded sampler status",
                    Device->GetDeviceRemovedReason());
    if (FAILED(Result))
      return Result;
    SamplerHeapDesc.NumDescriptors = SamplerCount;
    SamplerHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    for (UINT I = 0; I < 2; ++I) {
      Result = report("Create unbounded GPU samplers",
                      Device->CreateDescriptorHeap(
                          &SamplerHeapDesc, IID_PPV_ARGS(&GPUSamplers[I])));
      if (FAILED(Result))
        return Result;
      auto GPU = GPUSamplers[I]->GetCPUDescriptorHandleForHeapStart();
      for (UINT Index = 0; Index < SamplerCount; ++Index)
        Device->CopyDescriptorsSimple(
            1, {GPU.ptr + Index * SamplerStride},
            {CPU.ptr + SamplerSlot(I, Index) * SamplerStride},
            SamplerHeapDesc.Type);
    }
  }
  if (Tables) {
    D3D12_DESCRIPTOR_HEAP_DESC HeapDesc{};
    HeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    HeapDesc.NumDescriptors = 3 * Classes;
    Result =
        report("Create root-promise CPU descriptors",
               Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&CPUHeap)));
    if (FAILED(Result))
      return Result;
    Stride = Device->GetDescriptorHandleIncrementSize(HeapDesc.Type);
    if (!Stride)
      return report("Missing root-promise descriptor stride", E_FAIL);
    auto CPU = CPUHeap->GetCPUDescriptorHandleForHeapStart();
    for (UINT I = 0; I < 3; ++I) {
      D3D12_SHADER_RESOURCE_VIEW_DESC SRV{};
      SRV.Format = Raw          ? DXGI_FORMAT_R32_TYPELESS
                   : Structured ? DXGI_FORMAT_UNKNOWN
                                : DXGI_FORMAT_R32_UINT;
      SRV.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
      SRV.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      SRV.Buffer.FirstElement = (I == 1 ? 132 : InputFirstWord) / Components;
      SRV.Buffer.NumElements = 5;
      SRV.Buffer.StructureByteStride = Structured ? 12 : 0;
      SRV.Buffer.Flags =
          Raw ? D3D12_BUFFER_SRV_FLAG_RAW : D3D12_BUFFER_SRV_FLAG_NONE;
      Device->CreateShaderResourceView(I == 2 ? nullptr : Upload.Get(), &SRV,
                                       {CPU.ptr + I * Classes * Stride});
      Result = report("Create root-promise SRV status",
                      Device->GetDeviceRemovedReason());
      if (FAILED(Result))
        return Result;
      D3D12_CONSTANT_BUFFER_VIEW_DESC CBV;
      // The public structure's tail padding is not a driver input.
      std::memset(&CBV, 0xcc, sizeof(CBV));
      CBV.BufferLocation =
          I == 2 ? 0 : Upload->GetGPUVirtualAddress() + (I ? 768 : 256);
      CBV.SizeInBytes = 256;
      Device->CreateConstantBufferView(&CBV,
                                       {CPU.ptr + (I * Classes + 1) * Stride});
      Result = report("Create root-promise CBV status",
                      Device->GetDeviceRemovedReason());
      if (FAILED(Result))
        return Result;
      if (AllClasses) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC UAV{};
        UAV.Format = SRV.Format;
        UAV.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        UAV.Buffer.FirstElement = (I == 1 ? 60 : ExtraFirstWord) / Components;
        UAV.Buffer.NumElements = 1;
        UAV.Buffer.StructureByteStride = Structured ? 12 : 0;
        UAV.Buffer.Flags =
            Raw ? D3D12_BUFFER_UAV_FLAG_RAW : D3D12_BUFFER_UAV_FLAG_NONE;
        if (ImageUAV) {
          UAV = {};
          UAV.Format = DXGI_FORMAT_R32_UINT;
          if (ImageUAV1D) {
            UAV.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1D;
            UAV.Texture1D.MipSlice = I == 1 ? 1 : 0;
          } else if (ImageUAV3D) {
            UINT Mip = I == 1 ? 1 : 0;
            UAV.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
            UAV.Texture3D = {Mip, FirstW(Mip), 1};
          } else if (Array1DUAV) {
            UINT Mip = I == 1 ? 1 : 0;
            UAV.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1DARRAY;
            UAV.Texture1DArray = {Mip, FirstLayer(Mip), 1};
          } else if (ArrayUAV) {
            UINT Mip = I == 1 ? 1 : 0;
            UAV.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
            UAV.Texture2DArray = {Mip, FirstLayer(Mip), 1, 0};
          } else {
            UAV.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            UAV.Texture2D.MipSlice = I == 1 ? 1 : 0;
          }
        }
        Device->CreateUnorderedAccessView(
            I == 2     ? nullptr
            : ImageUAV ? WritableImage.Get()
                       : Output.Get(),
            nullptr, &UAV, {CPU.ptr + (I * Classes + 2) * Stride});
        Result = report("Create unbounded UAV status",
                        Device->GetDeviceRemovedReason());
        if (FAILED(Result))
          return Result;
        D3D12_SHADER_RESOURCE_VIEW_DESC ImageView{};
        ImageView.Format = DXGI_FORMAT_R32_FLOAT;
        ImageView.Shader4ComponentMapping =
            D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (Image1DSRV) {
          ImageView.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
          ImageView.Texture1D.MostDetailedMip = I == 1 ? 1 : 0;
          ImageView.Texture1D.MipLevels = 1;
        } else if (Image3DSRV) {
          ImageView.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
          ImageView.Texture3D.MostDetailedMip = I == 1 ? 1 : 0;
          ImageView.Texture3D.MipLevels = 1;
        } else if (CubeArraySRV) {
          ImageView.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
          ImageView.TextureCubeArray.MostDetailedMip = I == 1 ? 1 : 0;
          ImageView.TextureCubeArray.MipLevels = 1;
          ImageView.TextureCubeArray.First2DArrayFace = I == 1 ? 6 : 0;
          ImageView.TextureCubeArray.NumCubes = 1;
        } else if (CubeSRV) {
          ImageView.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
          ImageView.TextureCube.MostDetailedMip = I == 1 ? 1 : 0;
          ImageView.TextureCube.MipLevels = 1;
        } else if (Array1DSRV) {
          ImageView.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
          ImageView.Texture1DArray.MipLevels = 1;
          ImageView.Texture1DArray.FirstArraySlice = I == 1 ? 2 : 1;
          ImageView.Texture1DArray.ArraySize = 1;
        } else if (ArraySRV) {
          ImageView.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
          ImageView.Texture2DArray.MipLevels = 1;
          ImageView.Texture2DArray.FirstArraySlice = I == 1 ? 2 : 1;
          ImageView.Texture2DArray.ArraySize = 1;
        } else {
          ImageView.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
          ImageView.Texture2D.MipLevels = 1;
        }
        Device->CreateShaderResourceView(
            I == 2 ? nullptr : Image.Get(), &ImageView,
            {CPU.ptr + (I * Classes + 3) * Stride});
        Result = report("Create sampled image SRV status",
                        Device->GetDeviceRemovedReason());
        if (FAILED(Result))
          return Result;
      }
    }
    HeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    HeapDesc.NumDescriptors = 2 * Classes * Count;
    for (UINT I = 0; I < 2; ++I) {
      Result = report(
          "Create root-promise GPU descriptors",
          Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&GPUHeaps[I])));
      if (FAILED(Result))
        return Result;
      auto GPU = GPUHeaps[I]->GetCPUDescriptorHandleForHeapStart();
      for (UINT Index = 0; Index < Count; ++Index)
        for (UINT Class = 0; Class < Classes; ++Class) {
          Device->CopyDescriptorsSimple(
              1, {GPU.ptr + (Class * Count + Index) * Stride},
              {CPU.ptr + ((I ^ (Index & 1)) * Classes + Class) * Stride},
              HeapDesc.Type);
          Device->CopyDescriptorsSimple(
              1, {GPU.ptr + ((Classes + Class) * Count + Index) * Stride},
              {CPU.ptr + (2 * Classes + Class) * Stride}, HeapDesc.Type);
        }
    }
  }
  D3D12_COMMAND_QUEUE_DESC QueueDesc{};
  QueueDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
  ComPtr<ID3D12CommandQueue> Queue;
  ComPtr<ID3D12CommandQueue> OtherQueue;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  ComPtr<ID3D12Fence> Completion, Gate;
  ComPtr<ID3D12Fence> OtherCompletion, OtherGate;
  Result = report("Create root-promise queue",
                  Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue)));
  if (SUCCEEDED(Result))
    Result = report("Create root-promise allocator",
                    Device->CreateCommandAllocator(QueueDesc.Type,
                                                   IID_PPV_ARGS(&Allocator)));
  if (SUCCEEDED(Result))
    Result =
        report("Create root-promise list",
               Device->CreateCommandList(0, QueueDesc.Type, Allocator.Get(),
                                         Pipeline.Get(), IID_PPV_ARGS(&List)));
  if (SUCCEEDED(Result))
    Result = report("Create root-promise completion",
                    Device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                        IID_PPV_ARGS(&Completion)));
  if (SUCCEEDED(Result) && Ordered)
    Result = report(
        "Create root-promise gate",
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Gate)));
  if (SUCCEEDED(Result) && HeldFailureQueue)
    Result = report(
        "Create held failure queue",
        Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&OtherQueue)));
  if (SUCCEEDED(Result) && HeldFailureQueue)
    Result = report("Create held failure completion",
                    Device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                        IID_PPV_ARGS(&OtherCompletion)));
  if (SUCCEEDED(Result) && HeldFailureQueue)
    Result = report("Create held failure gate",
                    Device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                        IID_PPV_ARGS(&OtherGate)));
  if (FAILED(Result))
    return Result;
  auto Transition = [&](ID3D12Resource *Resource, D3D12_RESOURCE_STATES Before,
                        D3D12_RESOURCE_STATES After) {
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Transition = {Resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          Before, After};
    List->ResourceBarrier(1, &Barrier);
  };
  auto InitializeSampledImage = [&]() {
    D3D12_TEXTURE_COPY_LOCATION Destination{}, Input{};
    Destination.pResource = Image.Get();
    Destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    Input.pResource = Upload.Get();
    Input.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    for (UINT Subresource = 0; Subresource < SampledSubresources;
         ++Subresource) {
      UINT Mip = Subresource % SampledMips;
      Destination.SubresourceIndex = Subresource;
      Input.PlacedFootprint = {SampledLayerOffset(Subresource),
                               {DXGI_FORMAT_R32_FLOAT, SampledWidth >> Mip,
                                std::max(1u, SampledHeight >> Mip),
                                std::max(1u, SampledDepth >> Mip), 256}};
      List->CopyTextureRegion(&Destination, 0, 0, 0, &Input, nullptr);
    }
    Transition(Image.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  };
  if (StaticImage) {
    ComPtr<ID3D12Fence> Initialized;
    Result = Device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                 IID_PPV_ARGS(&Initialized));
    if (FAILED(Result))
      return report("Create static image initialization fence", Result);
    InitializeSampledImage();
    Result = List->Close();
    if (FAILED(Result))
      return report("Close static image initialization list", Result);
    ID3D12CommandList *Lists[] = {List.Get()};
    Queue->ExecuteCommandLists(1, Lists);
    Result = waitQueue(Queue.Get(), Initialized.Get(), 1);
    if (SUCCEEDED(Result))
      Result = Allocator->Reset();
    if (SUCCEEDED(Result))
      Result = List->Reset(Allocator.Get(), Pipeline.Get());
    if (FAILED(Result))
      return report("Prepare static image dispatch list", Result);
  }
  if (ImageUAV) {
    for (UINT Subresource = 0; Subresource < UAVSubresources; ++Subresource) {
      D3D12_TEXTURE_COPY_LOCATION Destination{}, Input{};
      Destination.pResource = WritableImage.Get();
      Destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      Destination.SubresourceIndex = Subresource;
      Input.pResource = Upload.Get();
      Input.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      Input.PlacedFootprint = ImageFootprint(
          UAVOffset(UAVUploadStart, Subresource), Subresource % UAVMipCount);
      List->CopyTextureRegion(&Destination, 0, 0, 0, &Input, nullptr);
    }
    Transition(WritableImage.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  }
  if (AllClasses && !StaticImage)
    InitializeSampledImage();
  List->CopyBufferRegion(Output.Get(), 0, Upload.Get(), SeedOffset, Bytes);
  Transition(Output.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  List->SetComputeRootSignature(Root.Get());
  List->SetComputeRootUnorderedAccessView(0, Output->GetGPUVirtualAddress());
  bool Bounds =
      Tables &&
      (Legacy ||
       (Flags &
        (D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE |
         D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_STATIC_KEEPING_BUFFER_BOUNDS_CHECKS)));
  List->SetComputeRoot32BitConstant(ConstantsIndex, Bounds, 1);
  for (UINT I = 0; I < DispatchCount; ++I) {
    if (Tables) {
      const UINT HeapIndex = I & 1;
      ID3D12DescriptorHeap *Heaps[] = {GPUHeaps[HeapIndex].Get(),
                                       GPUSamplers[I >= 2 ? 1 : 0].Get()};
      List->SetDescriptorHeaps(AllClasses ? 2 : 1, Heaps);
      auto GPU = Heaps[0]->GetGPUDescriptorHandleForHeapStart();
      if (I + 1 == DispatchCount)
        GPU.ptr += Classes * Count * Stride;
      for (UINT Class = 0; Class < Classes; ++Class)
        List->SetComputeRootDescriptorTable(Class + 1,
                                            {GPU.ptr + Class * Count * Stride});
      if (AllClasses)
        List->SetComputeRootDescriptorTable(
            Classes + 1, Heaps[1]->GetGPUDescriptorHandleForHeapStart());
    } else {
      List->SetComputeRootShaderResourceView(1, Upload->GetGPUVirtualAddress() +
                                                    (I == 1 ? 528 : 16));
      List->SetComputeRootConstantBufferView(2, Upload->GetGPUVirtualAddress() +
                                                    (I == 1 ? 768 : 256));
    }
    List->SetComputeRoot32BitConstant(ConstantsIndex, 4 + I * 12, 0);
    List->Dispatch(1, 1, 1);
    if (ImageUAV) {
      D3D12_RESOURCE_BARRIER Barrier{};
      Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
      Barrier.UAV.pResource = WritableImage.Get();
      List->ResourceBarrier(1, &Barrier);
    }
  }
  Transition(Output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
             D3D12_RESOURCE_STATE_COPY_SOURCE);
  List->CopyBufferRegion(Readback.Get(), 0, Output.Get(), 0, Bytes);
  Transition(Output.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
             D3D12_RESOURCE_STATE_COPY_DEST);
  if (AllClasses && !StaticImage)
    Transition(Image.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
               D3D12_RESOURCE_STATE_COPY_DEST);
  if (ImageUAV) {
    Transition(WritableImage.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
    for (UINT Subresource = 0; Subresource < UAVSubresources; ++Subresource) {
      D3D12_TEXTURE_COPY_LOCATION Destination{}, Input{};
      Destination.pResource = Readback.Get();
      Destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      Destination.PlacedFootprint = ImageFootprint(
          UAVOffset(UAVReadbackStart, Subresource), Subresource % UAVMipCount);
      Input.pResource = WritableImage.Get();
      Input.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      Input.SubresourceIndex = Subresource;
      List->CopyTextureRegion(&Destination, 0, 0, 0, &Input, nullptr);
    }
    Transition(WritableImage.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
               D3D12_RESOURCE_STATE_COPY_DEST);
  }
  Result = report("Close root-promise list", List->Close());
  if (FAILED(Result))
    return Result;
  bool Held = false;
  bool OtherHeld = false;
  UINT Pending = 0;
  void *FaultReadback = nullptr, *FaultSource = nullptr;
  bool FaultReadbackMapped = false, FaultSourceMapped = false;
  std::array<UINT, MaxReadbackBytes / sizeof(UINT)> Expected;
  Result = [&]() -> HRESULT {
    for (UINT Repeat = 1; Repeat <= (Ordered ? 1u : 3u); ++Repeat) {
      if (Legacy || !(Flags & D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC)) {
        HRESULT Status = WriteSource(Repeat);
        if (FAILED(Status))
          return Status;
      }
      bool Swap =
          Tables &&
          (Legacy ||
           (Flags & D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE)) &&
          Repeat % 2;
      if (Tables &&
          (Legacy ||
           (Flags & D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE))) {
        auto CPU = CPUHeap->GetCPUDescriptorHandleForHeapStart();
        for (UINT I = 0; I < 2; ++I) {
          auto GPU = GPUHeaps[I]->GetCPUDescriptorHandleForHeapStart();
          for (UINT Index = 0; Index < Count; ++Index)
            for (UINT Class = 0; Class < Classes; ++Class)
              Device->CopyDescriptorsSimple(
                  1, {GPU.ptr + (Class * Count + Index) * Stride},
                  {CPU.ptr +
                   (((Swap ? 1 - I : I) ^ (Index & 1)) * Classes + Class) *
                       Stride},
                  D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
          if (Unbounded) {
            auto SamplerCPU = CPUSamplers->GetCPUDescriptorHandleForHeapStart();
            auto SamplerGPU =
                GPUSamplers[I]->GetCPUDescriptorHandleForHeapStart();
            for (UINT Index = 0; Index < SamplerCount; ++Index)
              Device->CopyDescriptorsSimple(
                  1, {SamplerGPU.ptr + Index * SamplerStride},
                  {SamplerCPU.ptr +
                   SamplerSlot(Swap ? 1 - I : I, Index) * SamplerStride},
                  D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
          }
        }
      }
      if (Comparison && Unbounded && !Reference) {
        auto CPU = CPUSamplers->GetCPUDescriptorHandleForHeapStart();
        auto GPU = GPUSamplers[InvalidAccess ? 1 : 0]
                       ->GetCPUDescriptorHandleForHeapStart();
        // The failure is reached on the third dispatch. Positive runs leave an
        // unused wrong-mode descriptor in the bound heap instead.
        const UINT Slot = InvalidAccess ? SamplerCount - 1 : SamplerCount - 2;
        Device->CopyDescriptorsSimple(
            1, {GPU.ptr + Slot * SamplerStride},
            {CPU.ptr + ComparisonSamplerCount * SamplerStride},
            D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
      }
      void *Memory = nullptr;
      HRESULT Status = report("Seed root-promise readback",
                              Readback->Map(0, &NoRead, &Memory));
      if (FAILED(Status))
        return Status;
      if (Memory)
        std::memset(Memory, 0xcd, ReadbackBytes);
      Readback->Unmap(0, &Full);
      if (!Memory)
        return report("Missing root-promise readback", E_FAIL);
      if (InvalidAccess) {
        if (!Comparison) {
          auto GPU = GPUHeaps[1]->GetCPUDescriptorHandleForHeapStart();
          auto CPU = CPUHeap->GetCPUDescriptorHandleForHeapStart();
          Device->CopyDescriptorsSimple(1, {GPU.ptr + (Count + 299) * Stride},
                                        {CPU.ptr + 2 * Stride},
                                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
        Status = report("Map invalid-access readback guards",
                        Readback->Map(0, &Full, &FaultReadback));
        FaultReadbackMapped = SUCCEEDED(Status);
        if (FAILED(Status))
          return Status;
        Status = report("Map invalid-access source guards",
                        Upload->Map(0, &FullUpload, &FaultSource));
        FaultSourceMapped = SUCCEEDED(Status);
        if (FAILED(Status))
          return Status;
        if (!FaultReadback || !FaultSource)
          return report("Missing invalid-access guard mappings", E_FAIL);
      }
      if (HeldFailureQueue) {
        Status = report("Hold secondary failure queue",
                        OtherQueue->Wait(OtherGate.Get(), 1));
        if (FAILED(Status))
          return Status;
        OtherHeld = true;
        ID3D12CommandList *Lists[] = {List.Get()};
        OtherQueue->ExecuteCommandLists(1, Lists);
        Status = report("Signal secondary failure completion",
                        OtherQueue->Signal(OtherCompletion.Get(), 1));
        if (FAILED(Status))
          return Status;
        if (OtherCompletion->GetCompletedValue() != 0)
          return report("Secondary failure work bypassed its gate", E_FAIL);
      }
      if (Ordered) {
        Status = report("Hold root-promise queue", Queue->Wait(Gate.Get(), 1));
        if (FAILED(Status))
          return Status;
        Held = true;
      }
      ID3D12CommandList *Lists[] = {List.Get()};
      Queue->ExecuteCommandLists(1, Lists);
      Status = report("Signal root-promise completion",
                      Queue->Signal(Completion.Get(), Repeat));
      if (FAILED(Status) &&
          (!InvalidAccess || Ordered || Status != DXGI_ERROR_DEVICE_REMOVED))
        return Status;
      Pending = SUCCEEDED(Status) ? Repeat : 0;
      if (Ordered) {
        Status = report("Check held root-promise readback",
                        Readback->Map(0, &Full, &Memory));
        if (FAILED(Status))
          return Status;
        bool Valid = Memory && Completion->GetCompletedValue() == 0;
        if (Memory)
          for (UINT I = 0; I < ReadbackBytes; ++I)
            Valid &= static_cast<const unsigned char *>(Memory)[I] == 0xcd;
        Readback->Unmap(0, &NoRead);
        if (!Valid)
          return report("Root promises bypassed queue gate", E_FAIL);
        if (!Reference) {
          List.Reset();
          Allocator.Reset();
          Pipeline.Reset();
          Root.Reset();
          CPUHeap.Reset();
          CPUSamplers.Reset();
        }
        Status = report("Release root-promise gate", Gate->Signal(1));
        if (FAILED(Status))
          return Status;
        Held = false;
      }
      if (Pending) {
        // Removal can reach the fence after normal queued completion.
        Status =
            waitFence(Completion.Get(), InvalidAccess ? UINT64_MAX : Repeat);
        if (FAILED(Status) &&
            (!InvalidAccess || Status != DXGI_ERROR_DEVICE_REMOVED))
          return Status;
      }
      Pending = 0;
      if (InvalidAccess) {
        HRESULT Reason = Device->GetDeviceRemovedReason();
        report("Invalid-access device removal reason", Reason);
        if (Reason != DXGI_ERROR_DRIVER_INTERNAL_ERROR ||
            Completion->GetCompletedValue() != UINT64_MAX)
          return report("Invalid access did not remove the device", E_FAIL);
        if (HeldFailureQueue) {
          Status = waitFence(OtherCompletion.Get(), UINT64_MAX);
          if (FAILED(Status) && Status != DXGI_ERROR_DEVICE_REMOVED)
            return Status;
          if (OtherCompletion->GetCompletedValue() != UINT64_MAX)
            return report("Held queue did not observe device removal", E_FAIL);
        }
        bool Valid = std::memcmp(FaultSource, Source.data(), UploadBytes) == 0;
        for (UINT I = 0; I < ReadbackBytes; ++I)
          Valid &= static_cast<const unsigned char *>(FaultReadback)[I] == 0xcd;
        return report("Invalid-access source and skipped-copy guards",
                      Valid ? S_OK : E_FAIL);
      }
      Expected.fill(0xcdcdcdcd);
      std::copy_n(Source.data() + SeedOffset / sizeof(UINT),
                  Bytes / sizeof(UINT), Expected.data());
      UINT ImageValues[UAVMipCount][5]{};
      if (ImageUAV)
        for (UINT Mip = 0; Mip < UAVMipCount; ++Mip)
          std::copy_n(Source.data() +
                          (UAVOffset(UAVUploadStart, SelectedSubresource(Mip)) +
                           FirstW(Mip) * 256) /
                              sizeof(UINT),
                      5, ImageValues[Mip]);
      for (UINT Dispatch = 0; Dispatch < DispatchCount; ++Dispatch)
        for (UINT I = 0; I < 5; ++I) {
          UINT Index = AllClasses ? (I == 4 ? 299 : I * 67) : 0;
          bool Second = (((Dispatch & 1) != 0) != Swap) != ((Index & 1) != 0);
          UINT Sample = 0;
          if (AllClasses) {
            float Texel;
            UINT Layer = ArraySRV ? (Second ? 2 : 1) : 0;
            std::memcpy(&Texel,
                        &Source[SampledLayerOffset(Layer) / sizeof(UINT)],
                        sizeof(Texel));
            UINT SamplerIndex = I == 4 ? SamplerCount - 1 : I * 521;
            bool SamplerSecond =
                ((Dispatch >= 2) != Swap) != ((SamplerIndex & 1) != 0);
            if (CubeSRV) {
              const UINT Face = I;
              const UINT FirstFace = CubeArraySRV && Second ? 6 : 0;
              const UINT Mip = Second ? 1 : 0;
              float Primary, Opposite;
              std::memcpy(
                  &Primary,
                  &Source[SampledLayerOffset((FirstFace + Face) * 2 + Mip) /
                          sizeof(UINT)],
                  sizeof(Primary));
              std::memcpy(&Opposite,
                          &Source[SampledLayerOffset(
                                      (FirstFace + (Face ^ 1)) * 2 + Mip) /
                                  sizeof(UINT)],
                          sizeof(Opposite));
              Sample = static_cast<UINT>(Primary) +
                       3 * static_cast<UINT>(Opposite) + 4 * (2u >> Mip) + 7 +
                       (CubeArraySRV ? 11 : 0) +
                       (Mip == 0 ? 4 * (SamplerSecond ? 12 : 24) : 0);
              UINT Extent = 2u >> Mip;
              Expected[9 + Dispatch * 12 + I] =
                  Dispatch + 1 == DispatchCount
                      ? 0
                      : Extent | (Extent << 8) | (1u << 16) |
                            (CubeArraySRV ? 1u << 24 : 0);
            } else if (Image1DSRV || Image3DSRV) {
              const UINT Mip = Second ? 1 : 0;
              float Value;
              std::memcpy(&Value,
                          &Source[SampledLayerOffset(Mip) / sizeof(UINT)],
                          sizeof(Value));
              const UINT Corner = Image3DSRV ? 56 : 8;
              Sample = static_cast<UINT>(Value) +
                       (Mip == 0 ? (SamplerSecond ? Corner / 2 : Corner) : 0);
            } else if (FilteredComparison) {
              const UINT First = Texel > 0.5f ? 1 : 0;
              if (I == 4)
                Sample = SamplerSecond ? 3 - 2 * First : 1 + 2 * First;
              else if (I == 3)
                Sample = SamplerSecond ? First : 4 - First;
              else if (I & 1)
                Sample = SamplerSecond ? 0 : 4;
              else
                Sample = 4 * (SamplerSecond ? 1 - First : First);
            } else if (Comparison) {
              float Value = I & 1 ? (SamplerSecond ? 0.625f : 0.875f) : Texel;
              Sample = SamplerSecond ? 0.5f > Value : 0.5f < Value;
            } else if (AddressSampling) {
              // At 11/8 both clamped modes hit the last texel. At -3/8,
              // clamp hits the first texel and mirror-once blends at 3/8.
              const UINT Delta = I == 3 ? 16
                                 : I == 4
                                     ? (SamplerSecond ? 4 : 0)
                                     : (SamplerSecond == bool(I & 1) ? 12 : 4);
              Sample = static_cast<UINT>(Texel) + Delta;
            } else {
              Sample =
                  I & 1 ? (SamplerSecond ? 47 : 31) : static_cast<UINT>(Texel);
            }
            if (ArraySRV)
              Sample += 2 * static_cast<UINT>(Texel);
          }
          UINT BufferValue = 0, ExtraValue = 0;
          if (!Bounds || I != 4) {
            const UINT *Input = Source.data() +
                                (Second ? 132 : InputFirstWord) +
                                I * Components;
            BufferValue = Input[0];
            if (Structured)
              BufferValue += Input[1] * 3 + Input[2] * 7;
          }
          if (AllClasses) {
            const UINT *Extra = Source.data() + SeedOffset / sizeof(UINT) +
                                (Second ? 60 : ExtraFirstWord);
            ExtraValue = Extra[0];
            if (Structured)
              ExtraValue += Extra[1] * 5 + Extra[2] * 11;
          }
          if (ImageUAV) {
            ExtraValue = ImageValues[Second][I];
            if (Dispatch + 1 != DispatchCount)
              ImageValues[Second][I] += 100 + I;
          }
          Expected[4 + Dispatch * 12 + I] =
              (Tables && Dispatch + 1 == DispatchCount
                   ? 0
                   : BufferValue + Source[Second ? 192 : 64] + ExtraValue +
                         Sample) +
              I;
        }
      if (ImageUAV)
        for (UINT Subresource = 0; Subresource < UAVSubresources;
             ++Subresource) {
          UINT Mip = Subresource % UAVMipCount;
          for (UINT Z = 0; Z < Depth(Mip); ++Z)
            for (UINT I = 0; I < (10u >> Mip); ++I)
              Expected[(UAVOffset(UAVReadbackStart, Subresource) + Z * 256) /
                           sizeof(UINT) +
                       I] =
                  I < 5 && Z == FirstW(Mip) &&
                          Subresource == SelectedSubresource(Mip)
                      ? ImageValues[Mip][I]
                      : Source[(UAVOffset(UAVUploadStart, Subresource) +
                                Z * 256) /
                                   sizeof(UINT) +
                               I];
        }
      Status =
          report("Map root-promise results", Readback->Map(0, &Full, &Memory));
      if (FAILED(Status))
        return Status;
      bool Valid = Memory != nullptr;
      if (Memory)
        for (UINT I = 0; I < ReadbackBytes / sizeof(UINT); ++I)
          if (static_cast<const UINT *>(Memory)[I] != Expected[I]) {
            std::fprintf(stderr,
                         "Root-promise word %u: actual=%u expected=%u\n", I,
                         static_cast<const UINT *>(Memory)[I], Expected[I]);
            Valid = false;
          }
      Readback->Unmap(0, &NoRead);
      if (!Valid)
        return report("Root-promise values or guards mismatch", E_FAIL);
      Status = report("Check root-promise source guards",
                      Upload->Map(0, &FullUpload, &Memory));
      if (FAILED(Status))
        return Status;
      Valid = Memory && std::memcmp(Memory, Source.data(), UploadBytes) == 0;
      Upload->Unmap(0, &NoRead);
      if (!Valid)
        return report("Root promises modified source storage", E_FAIL);
    }
    return report("Root-promise removal status",
                  Device->GetDeviceRemovedReason());
  }();
  if (FaultReadbackMapped)
    Readback->Unmap(0, &NoRead);
  if (FaultSourceMapped)
    Upload->Unmap(0, &NoRead);
  // Successful removal controls must retire the other queue without opening
  // its gate from the CPU.
  if (OtherHeld && FAILED(Result)) {
    HRESULT Cleanup =
        report("Release secondary failure gate", OtherGate->Signal(1));
    if (FAILED(Cleanup) && Cleanup != DXGI_ERROR_DEVICE_REMOVED)
      return Cleanup;
  }
  if (Held) {
    HRESULT Cleanup =
        report("Release failed root-promise gate", Gate->Signal(1));
    if (FAILED(Cleanup))
      return Cleanup;
  }
  if (Pending) {
    HRESULT Cleanup = waitFence(Completion.Get(), Pending);
    if (FAILED(Cleanup))
      return Cleanup;
  }
  if (SUCCEEDED(Result)) {
    if (InvalidAccess)
      std::printf("Accessed invalid descriptor, removal event and "
                  "source/readback guards PASS (ordered=%u held-queue=%u)\n",
                  Ordered, HeldFailureQueue);
    else
      std::printf("Root-signature promises, heap rebinding, nulls, guards, "
                  "replay and held lifetime PASS (tables=%u flags=%u legacy=%u "
                  "unbounded=%u)\n",
                  Tables, Flags, Legacy, Unbounded);
  }
  return Result;
}

enum class IndirectRootMode { Constants, CBV, SRV, UAV };

HRESULT exerciseIndirectConstants(ID3D12Device *Device,
                                  D3D12_SHADER_BYTECODE Shader, bool Ordered,
                                  bool Reference, IndirectRootMode Mode,
                                  UINT StructuredStride) {
  bool RootBuffers = Mode != IndirectRootMode::Constants;
  D3D12_ROOT_PARAMETER1 Parameters[3]{};
  Parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  Parameters[0].Descriptor.ShaderRegister = 3;
  Parameters[1].ParameterType = Parameters[2].ParameterType =
      D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  Parameters[1].Constants = {3, 0, 4};
  Parameters[2].Constants = {3, 7, 2};
  if (RootBuffers) {
    std::swap(Parameters[1], Parameters[2]);
    Parameters[2].ParameterType =
        Mode == IndirectRootMode::CBV   ? D3D12_ROOT_PARAMETER_TYPE_CBV
        : Mode == IndirectRootMode::SRV ? D3D12_ROOT_PARAMETER_TYPE_SRV
                                        : D3D12_ROOT_PARAMETER_TYPE_UAV;
    Parameters[2].Descriptor = {Mode == IndirectRootMode::UAV ? 7u : 3u, 0,
                                D3D12_ROOT_DESCRIPTOR_FLAG_NONE};
  }
  D3D12_VERSIONED_ROOT_SIGNATURE_DESC RootDesc{};
  RootDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
  RootDesc.Desc_1_1.NumParameters = ARRAYSIZE(Parameters);
  RootDesc.Desc_1_1.pParameters = Parameters;
  ComPtr<ID3DBlob> Blob, Errors;
  HRESULT Result =
      report("Serialize indirect constant root",
             D3D12SerializeVersionedRootSignature(&RootDesc, &Blob, &Errors));
  if (FAILED(Result)) {
    if (Errors)
      std::fprintf(stderr, "%s\n",
                   static_cast<const char *>(Errors->GetBufferPointer()));
    return Result;
  }
  ComPtr<ID3D12RootSignature> Root;
  Result = report("Create indirect constant root",
                  Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                              Blob->GetBufferSize(),
                                              IID_PPV_ARGS(&Root)));
  if (FAILED(Result))
    return Result;
  D3D12_COMPUTE_PIPELINE_STATE_DESC PipelineDesc{};
  PipelineDesc.pRootSignature = Root.Get();
  PipelineDesc.CS = Shader;
  ComPtr<ID3D12PipelineState> Pipeline;
  Result = report("Create indirect constant pipeline",
                  Device->CreateComputePipelineState(&PipelineDesc,
                                                     IID_PPV_ARGS(&Pipeline)));
  if (FAILED(Result))
    return Result;
  constexpr UINT Bytes = 256, ArgumentBytes = 128, MaxUploadBytes = 16384,
                 ArgumentUploadOffset = 256, ArgumentOffset = 16,
                 ArgumentStride = 32, WordBytes = sizeof(UINT32);
  UINT UploadBytes = StructuredStride ? MaxUploadBytes
                     : RootBuffers    ? 1280
                                      : 512;
  UINT ReadbackBytes = Bytes + (RootBuffers ? UploadBytes : 0);
  UINT RawOffset = Mode == IndirectRootMode::CBV ? 0 : 4;
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Desc.Height = Desc.DepthOrArraySize = Desc.MipLevels = 1;
  Desc.SampleDesc.Count = 1;
  Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  D3D12_HEAP_PROPERTIES Heap{};
  Heap.CreationNodeMask = Heap.VisibleNodeMask = 1;
  auto CreateBuffer =
      [&](D3D12_HEAP_TYPE Type, UINT Size, D3D12_RESOURCE_STATES State,
          D3D12_RESOURCE_FLAGS Flags, ComPtr<ID3D12Resource> &Resource) {
        Heap.Type = Type;
        Desc.Width = Size;
        Desc.Flags = Flags;
        return Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE,
                                               &Desc, State, nullptr,
                                               IID_PPV_ARGS(&Resource));
      };
  ComPtr<ID3D12Resource> Upload, Arguments, Output, Readback, RootData;
  Result = report("Create indirect constant upload",
                  CreateBuffer(D3D12_HEAP_TYPE_UPLOAD, UploadBytes,
                               D3D12_RESOURCE_STATE_GENERIC_READ,
                               D3D12_RESOURCE_FLAG_NONE, Upload));
  if (SUCCEEDED(Result))
    Result = report("Create indirect constant arguments",
                    CreateBuffer(D3D12_HEAP_TYPE_DEFAULT, ArgumentBytes,
                                 D3D12_RESOURCE_STATE_COPY_DEST,
                                 D3D12_RESOURCE_FLAG_NONE, Arguments));
  if (SUCCEEDED(Result))
    Result = report("Create indirect constant output",
                    CreateBuffer(D3D12_HEAP_TYPE_DEFAULT, Bytes,
                                 D3D12_RESOURCE_STATE_COPY_DEST,
                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                 Output));
  if (SUCCEEDED(Result))
    Result = report("Create indirect constant readback",
                    CreateBuffer(D3D12_HEAP_TYPE_READBACK, ReadbackBytes,
                                 D3D12_RESOURCE_STATE_COPY_DEST,
                                 D3D12_RESOURCE_FLAG_NONE, Readback));
  if (RootBuffers && SUCCEEDED(Result))
    Result =
        report("Create indirect root data",
               CreateBuffer(D3D12_HEAP_TYPE_DEFAULT, UploadBytes,
                            D3D12_RESOURCE_STATE_COPY_DEST,
                            Mode == IndirectRootMode::UAV
                                ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
                                : D3D12_RESOURCE_FLAG_NONE,
                            RootData));
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12CommandQueue> Queue;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  D3D12_COMMAND_QUEUE_DESC QueueDesc{};
  QueueDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
  Result = report("Create indirect constant queue",
                  Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue)));
  if (SUCCEEDED(Result))
    Result = report("Create indirect constant allocator",
                    Device->CreateCommandAllocator(QueueDesc.Type,
                                                   IID_PPV_ARGS(&Allocator)));
  if (SUCCEEDED(Result))
    Result =
        report("Create indirect constant list",
               Device->CreateCommandList(0, QueueDesc.Type, Allocator.Get(),
                                         Pipeline.Get(), IID_PPV_ARGS(&List)));
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12Fence> Completion, Gate;
  Result = report(
      "Create indirect constant completion",
      Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Completion)));
  if (Ordered && SUCCEEDED(Result))
    Result = report(
        "Create indirect constant gate",
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Gate)));
  if (FAILED(Result))
    return Result;
  auto Transition = [&](ID3D12Resource *Resource, D3D12_RESOURCE_STATES Before,
                        D3D12_RESOURCE_STATES After) {
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Transition = {Resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          Before, After};
    List->ResourceBarrier(1, &Barrier);
  };
  auto SetDataRoot = [&](UINT64 Address) {
    if (Mode == IndirectRootMode::CBV)
      List->SetComputeRootConstantBufferView(2, Address);
    else if (Mode == IndirectRootMode::SRV)
      List->SetComputeRootShaderResourceView(2, Address);
    else
      List->SetComputeRootUnorderedAccessView(2, Address);
  };
  UINT FirstDataOffset = 512 + RawOffset;
  UINT DirectDataOffset = 1024 + RawOffset;
  if (StructuredStride) {
    // Root descriptors are raw GPUVAs; keep every structured base four bytes
    // past a stride multiple so element addressing never relies on it.
    UINT64 Base = RootData->GetGPUVirtualAddress();
    FirstDataOffset = static_cast<UINT>(
        ((Base + 1024 + StructuredStride - 1) / StructuredStride) *
            StructuredStride -
        Base + RawOffset);
    DirectDataOffset = FirstDataOffset + 3 * StructuredStride;
  }
  D3D12_RESOURCE_STATES RootState =
      Mode == IndirectRootMode::CBV
          ? D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER
      : Mode == IndirectRootMode::SRV
          ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
          : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
  D3D12_RANGE NoRead{}, Full{0, ReadbackBytes}, UploadRange{0, UploadBytes};
  std::array<UINT32, MaxUploadBytes / sizeof(UINT32)> Seed{};
  std::array<UINT32, Bytes / sizeof(UINT32)> Expected{};
  bool Held = false;
  UINT PendingCompletion = 0;
  Result = [&]() -> HRESULT {
    for (UINT Iteration = 1; Iteration <= (Ordered ? 1u : 3u); ++Iteration) {
      if (Iteration > 1) {
        HRESULT Status =
            report("Reset indirect constant allocator", Allocator->Reset());
        if (SUCCEEDED(Status))
          Status = report("Reset indirect constant list",
                          List->Reset(Allocator.Get(), Pipeline.Get()));
        if (FAILED(Status))
          return Status;
        Transition(Output.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        Transition(Arguments.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        if (RootBuffers)
          Transition(RootData.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                     D3D12_RESOURCE_STATE_COPY_DEST);
      }
      D3D12_INDIRECT_ARGUMENT_DESC Descriptors[3]{};
      Descriptors[0].Type = Descriptors[1].Type =
          D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
      Descriptors[0].Constant = {1, 1, 2};
      Descriptors[1].Constant = {2, 1, 1};
      if (RootBuffers) {
        Descriptors[0] = Descriptors[1];
        Descriptors[0].Constant.RootParameterIndex = 1;
        Descriptors[1].Type =
            Mode == IndirectRootMode::CBV
                ? D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW
            : Mode == IndirectRootMode::SRV
                ? D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW
                : D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW;
        if (Mode == IndirectRootMode::CBV)
          Descriptors[1].ConstantBufferView.RootParameterIndex = 2;
        else if (Mode == IndirectRootMode::SRV)
          Descriptors[1].ShaderResourceView.RootParameterIndex = 2;
        else
          Descriptors[1].UnorderedAccessView.RootParameterIndex = 2;
      }
      Descriptors[2].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
      D3D12_COMMAND_SIGNATURE_DESC SignatureDesc{};
      SignatureDesc.ByteStride = ArgumentStride;
      SignatureDesc.NumArgumentDescs = ARRAYSIZE(Descriptors);
      SignatureDesc.pArgumentDescs = Descriptors;
      if (Iteration == 1) {
        auto CheckInvalidSignature =
            [&](const D3D12_COMMAND_SIGNATURE_DESC &Desc,
                ID3D12RootSignature *SignatureRoot,
                const char *Label) -> HRESULT {
          ComPtr<ID3D12CommandSignature> Invalid;
          HRESULT Status = Device->CreateCommandSignature(
              &Desc, SignatureRoot, IID_PPV_ARGS(&Invalid));
          report(Label, Status);
          if (Status != E_INVALIDARG || Invalid ||
              Device->GetDeviceRemovedReason() != S_OK)
            return report("Indirect signature did not reject cleanly", E_FAIL);
          return S_OK;
        };
        auto InvalidDesc = SignatureDesc;
        InvalidDesc.ByteStride = 5 * WordBytes;
        HRESULT Status = CheckInvalidSignature(
            InvalidDesc, Root.Get(), "Reject undersized indirect stride");
        if (FAILED(Status))
          return Status;
        Status = CheckInvalidSignature(SignatureDesc, nullptr,
                                       "Reject missing indirect root");
        if (FAILED(Status))
          return Status;
        auto Descending =
            std::array{Descriptors[1], Descriptors[0], Descriptors[2]};
        InvalidDesc = SignatureDesc;
        InvalidDesc.pArgumentDescs = Descending.data();
        Status = CheckInvalidSignature(InvalidDesc, Root.Get(),
                                       "Reject descending indirect roots");
        if (FAILED(Status))
          return Status;
      }
      ComPtr<ID3D12CommandSignature> Signature;
      HRESULT Status =
          report("Create indirect constant signature",
                 Device->CreateCommandSignature(&SignatureDesc, Root.Get(),
                                                IID_PPV_ARGS(&Signature)));
      if (FAILED(Status))
        return Status;
      for (auto &Descriptor : Descriptors)
        Descriptor = {};
      List->CopyBufferRegion(Output.Get(), 0, Upload.Get(), 0, Bytes);
      List->CopyBufferRegion(Arguments.Get(), 0, Upload.Get(),
                             ArgumentUploadOffset, ArgumentBytes);
      if (RootBuffers) {
        List->CopyBufferRegion(RootData.Get(), 0, Upload.Get(), 0, UploadBytes);
        Transition(RootData.Get(), D3D12_RESOURCE_STATE_COPY_DEST, RootState);
      }
      Transition(Output.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      Transition(Arguments.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                 D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
      List->SetComputeRootSignature(Root.Get());
      List->SetComputeRootUnorderedAccessView(0,
                                              Output->GetGPUVirtualAddress());
      UINT ValuesA[] = {7 + Iteration, 999, 888, 11};
      UINT ValuesB[] = {13, 777};
      if (!RootBuffers)
        List->SetComputeRoot32BitConstants(1, ARRAYSIZE(ValuesA), ValuesA, 0);
      List->SetComputeRoot32BitConstants(RootBuffers ? 1 : 2,
                                         ARRAYSIZE(ValuesB), ValuesB, 0);
      ValuesA[0] = ValuesB[0] = 0xefefefef;
      List->ExecuteIndirect(Signature.Get(), 3, Arguments.Get(), ArgumentOffset,
                            Arguments.Get(), 4);
      if (RootBuffers)
        SetDataRoot(RootData->GetGPUVirtualAddress() + DirectDataOffset);
      List->Dispatch(1, 1, 1);
      Transition(Output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                 D3D12_RESOURCE_STATE_COPY_SOURCE);
      List->CopyBufferRegion(Readback.Get(), 0, Output.Get(), 0, Bytes);
      if (RootBuffers) {
        Transition(RootData.Get(), RootState, D3D12_RESOURCE_STATE_COPY_SOURCE);
        List->CopyBufferRegion(Readback.Get(), Bytes, RootData.Get(), 0,
                               UploadBytes);
      }
      Status = report("Close indirect constant list", List->Close());
      if (FAILED(Status))
        return Status;
      Seed.fill(0xcdcdcdcd);
      UINT Count = Iteration == 1 ? 3 : Iteration == 2 ? 1 : 0;
      Seed[ArgumentUploadOffset / sizeof(UINT32) + 1] = Count;
      for (UINT I = 0; I < 3; ++I) {
        UINT Base =
            (ArgumentUploadOffset + ArgumentOffset + I * ArgumentStride) /
            WordBytes;
        Seed[Base] = I == 0 ? 8 : I == 1 ? 16 : 40;
        Seed[Base + 1] = 101 + I * 100 + Iteration * 10;
        Seed[Base + 2] = 151 + I * 100 + Iteration * 20;
        Seed[Base + 3] = I == 0 ? 1 : I == 1 ? 2 : 0;
        Seed[Base + 4] = Seed[Base + 5] = 1;
        if (RootBuffers) {
          UINT DataOffset = StructuredStride
                                ? FirstDataOffset + I * StructuredStride
                                : 512 + I * 256 + RawOffset;
          UINT64 Address = RootData->GetGPUVirtualAddress() + DataOffset;
          Seed[Base] = Seed[Base + 2];
          std::memcpy(Seed.data() + Base + 1, &Address, sizeof(Address));
          UINT DataWord = DataOffset / WordBytes;
          Seed[DataWord] = 7 + Iteration;
          Seed[DataWord + 1] = I == 0 ? 8 : I == 1 ? 16 : 40;
          Seed[DataWord + 2] = 101 + I * 100 + Iteration * 10;
          Seed[DataWord + 3] = 11;
        }
      }
      if (RootBuffers) {
        UINT DirectWord = DirectDataOffset / WordBytes;
        Seed[DirectWord] = 7 + Iteration;
        Seed[DirectWord + 1] = Seed[DirectWord + 2] = 0;
        Seed[DirectWord + 3] = 11;
      }
      Expected.fill(0xcdcdcdcd);
      UINT Inherited = (7 + Iteration) * 13 + 11 * 23 + 13 * 29;
      for (UINT I = 0; I < 4; ++I)
        Expected[I] = Inherited + I;
      for (UINT Command = 0; Command < std::min(Count, 2u); ++Command) {
        UINT Base = Command == 0 ? 8 : 16;
        UINT Value = Inherited + (101 + Command * 100 + Iteration * 10) * 19 +
                     (151 + Command * 100 + Iteration * 20) * 31;
        for (UINT I = 0; I < 4 * (Command + 1); ++I)
          Expected[Base + I] = Value + I;
      }
      void *Memory = nullptr;
      Status = report("Map fresh indirect constant source",
                      Upload->Map(0, &NoRead, &Memory));
      if (FAILED(Status))
        return Status;
      bool Valid = Memory != nullptr;
      if (Memory)
        std::memcpy(Memory, Seed.data(), UploadBytes);
      Upload->Unmap(0, &UploadRange);
      if (!Valid)
        return report("Missing indirect constant source mapping", E_FAIL);
      Status = report("Seed indirect constant guards",
                      Readback->Map(0, &NoRead, &Memory));
      if (FAILED(Status))
        return Status;
      Valid = Memory != nullptr;
      if (Memory)
        std::memset(Memory, 0xcd, ReadbackBytes);
      Readback->Unmap(0, &Full);
      if (!Valid)
        return report("Missing indirect constant guard mapping", E_FAIL);
      if (Ordered) {
        Status =
            report("Hold indirect constant queue", Queue->Wait(Gate.Get(), 1));
        if (FAILED(Status))
          return Status;
        Held = true;
      }
      ID3D12CommandList *Lists[] = {List.Get()};
      Queue->ExecuteCommandLists(1, Lists);
      Status = report("Signal indirect constant completion",
                      Queue->Signal(Completion.Get(), Iteration));
      if (FAILED(Status))
        return Status;
      PendingCompletion = Iteration;
      if (Ordered) {
        Status = report("Map held indirect constant output",
                        Readback->Map(0, &Full, &Memory));
        if (FAILED(Status))
          return Status;
        Valid = Memory != nullptr;
        if (Memory)
          for (UINT I = 0; I < ReadbackBytes / WordBytes; ++I)
            Valid &= static_cast<const UINT32 *>(Memory)[I] == 0xcdcdcdcd;
        Readback->Unmap(0, &NoRead);
        if (!Valid || Completion->GetCompletedValue() != 0)
          return report("Indirect constants ran before their gate", E_FAIL);
        List.Reset();
        Allocator.Reset();
        if (!Reference) {
          Signature.Reset();
          Pipeline.Reset();
          Root.Reset();
        }
        Status = report("Release indirect constant gate", Gate->Signal(1));
        if (FAILED(Status))
          return Status;
        Held = false;
      }
      Status = waitFence(Completion.Get(), Iteration);
      if (FAILED(Status))
        return Status;
      PendingCompletion = 0;
      Status = report("Map indirect constant results",
                      Readback->Map(0, &Full, &Memory));
      if (FAILED(Status))
        return Status;
      Valid = Memory && std::memcmp(Memory, Expected.data(), Bytes) == 0;
      if (RootBuffers && Memory)
        Valid &= std::memcmp(static_cast<const char *>(Memory) + Bytes,
                             Seed.data(), UploadBytes) == 0;
      Readback->Unmap(0, &NoRead);
      if (!Valid)
        return report("Indirect constants, root reset or byte guards mismatch",
                      E_FAIL);
      Status = report("Check unchanged indirect constant source",
                      Upload->Map(0, &UploadRange, &Memory));
      if (FAILED(Status))
        return Status;
      Valid = Memory && std::memcmp(Memory, Seed.data(), UploadBytes) == 0;
      Upload->Unmap(0, &NoRead);
      if (!Valid)
        return report("Indirect constants changed source storage", E_FAIL);
    }
    return report("Indirect constant removal status",
                  Device->GetDeviceRemovedReason());
  }();
  if (Held) {
    HRESULT Cleanup =
        report("Release failed indirect constant gate", Gate->Signal(1));
    if (FAILED(Cleanup))
      return Cleanup;
  }
  if (PendingCompletion) {
    HRESULT Cleanup = waitFence(Completion.Get(), PendingCompletion);
    if (FAILED(Cleanup))
      return Cleanup;
  }
  if (FAILED(Result))
    return Result;
  std::printf("Indirect constant ranges, signature snapshots, live arguments, "
              "zero/count limits, inherited values, root reset, byte guards "
              "and held lifetime PASS (held=%u)\n",
              Ordered);
  if (RootBuffers)
    std::printf("Indirect root buffer descriptor PASS (mode=%u stride=%u)\n",
                static_cast<UINT>(Mode), StructuredStride);
  return S_OK;
}

HRESULT exerciseAtomicCopies(ID3D12Device *Device, D3D12_COMMAND_LIST_TYPE Type,
                             bool Ordered) {
  ComPtr<ID3D12CommandQueue> Queue;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList1> List;
  D3D12_COMMAND_QUEUE_DESC QueueDesc{};
  QueueDesc.Type = Type;
  HRESULT Result =
      report("Create atomic-copy queue",
             Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue)));
  if (SUCCEEDED(Result))
    Result =
        report("Create atomic-copy allocator",
               Device->CreateCommandAllocator(Type, IID_PPV_ARGS(&Allocator)));
  if (SUCCEEDED(Result))
    Result = report("Create atomic-copy list",
                    Device->CreateCommandList(0, Type, Allocator.Get(), nullptr,
                                              IID_PPV_ARGS(&List)));
  if (FAILED(Result))
    return Result;
  constexpr UINT Bytes = 128, PayloadBytes = 32,
                 SnapshotOffset = Bytes + PayloadBytes,
                 OutputBytes = SnapshotOffset + sizeof(UINT32) + PayloadBytes;
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Desc.Height = Desc.DepthOrArraySize = Desc.MipLevels = 1;
  Desc.SampleDesc.Count = 1;
  Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  D3D12_HEAP_PROPERTIES Heap{};
  Heap.CreationNodeMask = Heap.VisibleNodeMask = 1;
  auto CreateBuffer = [&](D3D12_HEAP_TYPE HeapType, UINT Size,
                          D3D12_RESOURCE_STATES State,
                          ComPtr<ID3D12Resource> &Resource) {
    Heap.Type = HeapType;
    Desc.Width = Size;
    return Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Desc,
                                           State, nullptr,
                                           IID_PPV_ARGS(&Resource));
  };
  ComPtr<ID3D12Resource> Upload, Buffer, Payload, Readback;
  Result = report("Create atomic-copy upload",
                  CreateBuffer(D3D12_HEAP_TYPE_UPLOAD, Bytes,
                               D3D12_RESOURCE_STATE_GENERIC_READ, Upload));
  if (SUCCEEDED(Result))
    Result = report("Create atomic-copy target",
                    CreateBuffer(D3D12_HEAP_TYPE_DEFAULT, Bytes,
                                 D3D12_RESOURCE_STATE_COPY_DEST, Buffer));
  if (SUCCEEDED(Result))
    Result = report("Create atomic-copy payload",
                    CreateBuffer(D3D12_HEAP_TYPE_DEFAULT, PayloadBytes,
                                 D3D12_RESOURCE_STATE_COPY_DEST, Payload));
  if (SUCCEEDED(Result))
    Result = report("Create atomic-copy readback",
                    CreateBuffer(D3D12_HEAP_TYPE_READBACK, OutputBytes,
                                 D3D12_RESOURCE_STATE_COPY_DEST, Readback));
  if (FAILED(Result))
    return Result;
  auto Transition = [&](ID3D12Resource *Resource, D3D12_RESOURCE_STATES Before,
                        D3D12_RESOURCE_STATES After) {
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Transition = {Resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          Before, After};
    List->ResourceBarrier(1, &Barrier);
  };
  List->CopyBufferRegion(Buffer.Get(), 0, Upload.Get(), 0, Bytes);
  List->CopyBufferRegion(Payload.Get(), 0, Upload.Get(), 64, PayloadBytes);
  ID3D12Resource *Dependencies[] = {Payload.Get(), Buffer.Get()};
  D3D12_SUBRESOURCE_RANGE_UINT64 Ranges[] = {{0, {0, PayloadBytes}},
                                             {0, {64, 80}}};
  List->AtomicCopyBufferUINT(Buffer.Get(), 32, Upload.Get(), 96, 2,
                             Dependencies, Ranges);
  Transition(Buffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
             D3D12_RESOURCE_STATE_COPY_SOURCE);
  Transition(Payload.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
             D3D12_RESOURCE_STATE_COPY_SOURCE);
  List->CopyBufferRegion(Readback.Get(), SnapshotOffset, Buffer.Get(), 32,
                         sizeof(UINT32));
  List->CopyBufferRegion(Readback.Get(), SnapshotOffset + sizeof(UINT32),
                         Payload.Get(), 0, PayloadBytes);
  Transition(Buffer.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
             D3D12_RESOURCE_STATE_COPY_DEST);
  Transition(Payload.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
             D3D12_RESOURCE_STATE_COPY_DEST);
  List->AtomicCopyBufferUINT64(Buffer.Get(), 40, Upload.Get(), 104, 2,
                               Dependencies, Ranges);
  for (auto &Dependency : Dependencies)
    Dependency = nullptr;
  for (auto &Range : Ranges)
    Range = {};
  List->AtomicCopyBufferUINT(Buffer.Get(), 60, Upload.Get(), 100, 0, nullptr,
                             nullptr);
  List->AtomicCopyBufferUINT64(Buffer.Get(), 120, Upload.Get(), 112, 0, nullptr,
                               nullptr);
  List->AtomicCopyBufferUINT(Buffer.Get(), 32, Upload.Get(), 100, 0, nullptr,
                             nullptr);
  bool Predication = Type != D3D12_COMMAND_LIST_TYPE_COPY;
  if (Predication) {
    List->SetPredication(Upload.Get(), 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    List->AtomicCopyBufferUINT(Buffer.Get(), 88, Upload.Get(), 96, 0, nullptr,
                               nullptr);
    List->AtomicCopyBufferUINT64(Buffer.Get(), 80, Upload.Get(), 104, 0,
                                 nullptr, nullptr);
    List->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
  }
  Transition(Buffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
             D3D12_RESOURCE_STATE_COPY_SOURCE);
  Transition(Payload.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
             D3D12_RESOURCE_STATE_COPY_SOURCE);
  List->CopyBufferRegion(Readback.Get(), 0, Buffer.Get(), 0, Bytes);
  List->CopyBufferRegion(Readback.Get(), Bytes, Payload.Get(), 0, PayloadBytes);
  Transition(Buffer.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
             D3D12_RESOURCE_STATE_COPY_DEST);
  Transition(Payload.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
             D3D12_RESOURCE_STATE_COPY_DEST);
  Result = report("Close atomic-copy list", List->Close());
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12Fence> Completion, Gate;
  Result = report(
      "Create atomic-copy completion",
      Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Completion)));
  if (Ordered && SUCCEEDED(Result))
    Result = report(
        "Create atomic-copy gate",
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Gate)));
  if (FAILED(Result))
    return Result;
  std::array<UINT32, Bytes / sizeof(UINT32)> Seed{}, Expected{};
  D3D12_RANGE NoRead{}, Full{0, Bytes}, Output{0, OutputBytes};
  bool Held = false;
  UINT PendingCompletion = 0;
  Result = [&]() -> HRESULT {
    for (UINT Iteration = 1; Iteration <= (Ordered ? 1u : 3u); ++Iteration) {
      for (UINT I = 0; I < Seed.size(); ++I)
        Seed[I] = 0x93579bdfu + I * 0x01020304u + Iteration * 0x01234567u;
      Seed[0] = Seed[1] = 0;
      Expected = Seed;
      Expected[8] = Expected[15] = Seed[25];
      Expected[10] = Seed[26];
      Expected[11] = Seed[27];
      Expected[30] = Seed[28];
      Expected[31] = Seed[29];
      void *Memory = nullptr;
      HRESULT Status = report("Map fresh atomic-copy source",
                              Upload->Map(0, &NoRead, &Memory));
      if (FAILED(Status))
        return Status;
      bool Valid = Memory != nullptr;
      if (Memory)
        std::memcpy(Memory, Seed.data(), Bytes);
      Upload->Unmap(0, &Full);
      if (!Valid)
        return report("Missing atomic-copy source mapping", E_FAIL);
      Status = report("Map fresh atomic-copy guards",
                      Readback->Map(0, &NoRead, &Memory));
      if (FAILED(Status))
        return Status;
      Valid = Memory != nullptr;
      if (Memory)
        std::memset(Memory, 0xcd, OutputBytes);
      Readback->Unmap(0, &Output);
      if (!Valid)
        return report("Missing atomic-copy guard mapping", E_FAIL);
      if (Ordered) {
        Status = report("Hold atomic-copy queue", Queue->Wait(Gate.Get(), 1));
        if (FAILED(Status))
          return Status;
        Held = true;
      }
      ID3D12CommandList *Lists[] = {List.Get()};
      Queue->ExecuteCommandLists(1, Lists);
      Status = report("Signal atomic-copy completion",
                      Queue->Signal(Completion.Get(), Iteration));
      if (FAILED(Status))
        return Status;
      PendingCompletion = Iteration;
      if (Ordered) {
        Status = report("Map held atomic-copy output",
                        Readback->Map(0, &Output, &Memory));
        if (FAILED(Status))
          return Status;
        Valid = Memory != nullptr;
        if (Memory)
          for (UINT I = 0; I < OutputBytes; ++I)
            Valid &= static_cast<const unsigned char *>(Memory)[I] == 0xcd;
        Readback->Unmap(0, &NoRead);
        if (!Valid || Completion->GetCompletedValue() != 0)
          return report("Atomic copy ran before its queue gate", E_FAIL);
        List.Reset();
        Allocator.Reset();
        Status = report("Release atomic-copy gate", Gate->Signal(1));
        if (FAILED(Status))
          return Status;
        Held = false;
      }
      Status = waitFence(Completion.Get(), Iteration);
      if (FAILED(Status))
        return Status;
      PendingCompletion = 0;
      Status =
          report("Map atomic-copy results", Readback->Map(0, &Output, &Memory));
      if (FAILED(Status))
        return Status;
      Valid = Memory && std::memcmp(Memory, Expected.data(), Bytes) == 0 &&
              std::memcmp(static_cast<const char *>(Memory) + Bytes,
                          Seed.data() + 16, PayloadBytes) == 0 &&
              std::memcmp(static_cast<const char *>(Memory) + SnapshotOffset,
                          Seed.data() + 24, sizeof(UINT32)) == 0 &&
              std::memcmp(static_cast<const char *>(Memory) + SnapshotOffset +
                              sizeof(UINT32),
                          Seed.data() + 16, PayloadBytes) == 0;
      Readback->Unmap(0, &NoRead);
      if (!Valid)
        return report("Atomic primary, payload, predication or guards mismatch",
                      E_FAIL);
      Status = report("Check unchanged atomic-copy source",
                      Upload->Map(0, &Full, &Memory));
      if (FAILED(Status))
        return Status;
      Valid = Memory && std::memcmp(Memory, Seed.data(), Bytes) == 0;
      Upload->Unmap(0, &NoRead);
      if (!Valid)
        return report("Atomic copy changed source storage", E_FAIL);
    }
    return report("Atomic-copy removal status",
                  Device->GetDeviceRemovedReason());
  }();
  if (Held) {
    HRESULT Cleanup =
        report("Release failed atomic-copy gate", Gate->Signal(1));
    if (FAILED(Cleanup))
      return Cleanup;
  }
  if (PendingCompletion) {
    HRESULT Cleanup = waitFence(Completion.Get(), PendingCompletion);
    if (FAILED(Cleanup))
      return Cleanup;
  }
  if (FAILED(Result))
    return Result;
  std::printf("Atomic UINT/UINT64 primaries, dependent payload, copied ranges, "
              "predication, guards, fresh replay and held lifetime PASS "
              "(type=%u held=%u)\n",
              Type, Ordered);
  return S_OK;
}

enum class TextureViewDimension {
  Texture1D,
  Texture1DArray,
  Texture2D,
  Texture2DArray,
  Texture3D,
  TextureCube,
  TextureCubeArray
};

enum class MipFilterPattern { None, Uniform, Mixed, Swapped, MixedSwapped };

D3D12_FILTER mipSamplerFilter(MipFilterPattern Pattern, UINT Index) {
  constexpr D3D12_FILTER Filters[][2] = {
      {D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_FILTER_MIN_MAG_MIP_LINEAR},
      {D3D12_FILTER_MIN_LINEAR_MAG_MIP_POINT,
       D3D12_FILTER_MIN_POINT_MAG_MIP_LINEAR},
      {D3D12_FILTER_MIN_MAG_POINT_MIP_LINEAR,
       D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT},
      {D3D12_FILTER_MIN_LINEAR_MAG_POINT_MIP_LINEAR,
       D3D12_FILTER_MIN_POINT_MAG_LINEAR_MIP_POINT}};
  return Filters[static_cast<UINT>(Pattern) - 1][Index];
}

// Independent block/two-row oracles: BC6 half bits and BC7 UNORM bytes.
struct BCSamplerFixture {
  unsigned char Block[16];
  UINT16 FirstRow[4][4];
  UINT16 SecondRow[4][4];
};

constexpr BCSamplerFixture BC6SamplerFixtures[2][3] = {
    {{{0x22, 0xc7, 0x50, 0xe2, 0xbd, 0xb5, 0x04, 0x3e, 0x02, 0x12, 0x27, 0x4e,
       0x83, 0xb4, 0xb9, 0xaf},
      {{0x6067, 0x09d2, 0x6b96, 0x3c00},
       {0x6054, 0x09dd, 0x6b8d, 0x3c00},
       {0x608a, 0x096a, 0x6bae, 0x3c00},
       {0x60b9, 0x09c7, 0x6b51, 0x3c00}},
      {{0x602a, 0x09f4, 0x6b7b, 0x3c00},
       {0x6003, 0x0a0a, 0x6b69, 0x3c00},
       {0x607b, 0x09c7, 0x6b9f, 0x3c00},
       {0x60a5, 0x09a0, 0x6b78, 0x3c00}}},
     {{0x83, 0x82, 0xd3, 0xdf, 0x0a, 0x81, 0x80, 0xa7, 0xf4, 0xdb, 0xf9, 0xf4,
       0x5c, 0x82, 0x5e, 0xd7},
      {{0x02b4, 0x616d, 0x2bf5, 0x3c00},
       {0x040e, 0x008b, 0x28a0, 0x3c00},
       {0x03a3, 0x1e7d, 0x29a8, 0x3c00},
       {0x03d5, 0x1066, 0x292c, 0x3c00}},
      {{0x036a, 0x2e58, 0x2a33, 0x3c00},
       {0x040e, 0x008b, 0x28a0, 0x3c00},
       {0x02e6, 0x5356, 0x2b79, 0x3c00},
       {0x040e, 0x008b, 0x28a0, 0x3c00}}},
     {{0x8b, 0xe0, 0x56, 0xa7, 0xc6, 0xd1, 0xc8, 0xea, 0x37, 0x7b, 0x0d, 0x1d,
       0x3e, 0xda, 0x5d, 0x46},
      {{0x36bb, 0x342f, 0x7683, 0x3c00},
       {0x36bb, 0x342f, 0x7683, 0x3c00},
       {0x37a1, 0x354f, 0x75d2, 0x3c00},
       {0x372e, 0x34be, 0x762b, 0x3c00}},
      {{0x37d7, 0x3593, 0x75a8, 0x3c00},
       {0x3662, 0x33c0, 0x76c7, 0x3c00},
       {0x37d7, 0x3593, 0x75a8, 0x3c00},
       {0x367e, 0x33e2, 0x76b2, 0x3c00}}}},
    {{{0xbe, 0x5d, 0xc8, 0xd7, 0xe1, 0x67, 0xe6, 0xb2, 0xc7, 0xbc, 0x51, 0x7c,
       0xd5, 0x31, 0x23, 0x11},
      {{0xcb90, 0x3ff0, 0xd350, 0x3c00},
       {0xa1c9, 0x939e, 0xe406, 0x3c00},
       {0xcb90, 0x3ff0, 0xd350, 0x3c00},
       {0x9170, 0xb450, 0xea90, 0x3c00}},
      {{0xb30a, 0x0ee5, 0xdd1f, 0x3c00},
       {0xa1c9, 0x939e, 0xe406, 0x3c00},
       {0xbb37, 0x1f3e, 0xd9da, 0x3c00},
       {0x9170, 0xb450, 0xea90, 0x3c00}}},
     {{0xa7, 0x78, 0xdc, 0x4b, 0x5d, 0x41, 0x1e, 0x51, 0x90, 0xee, 0x96, 0x75,
       0xfa, 0xf2, 0xdf, 0x9a},
      {{0x74ea, 0x7357, 0x520a, 0x3c00},
       {0x7801, 0x8e94, 0x5db0, 0x3c00},
       {0x79cc, 0xd9cc, 0x646e, 0x3c00},
       {0x79cc, 0xd9cc, 0x646e, 0x3c00}},
      {{0x7708, 0x1a72, 0x5a02, 0x3c00},
       {0x7801, 0x8e94, 0x5db0, 0x3c00},
       {0x76a0, 0x2b8b, 0x587a, 0x3c00},
       {0x775b, 0x0cc5, 0x5b3c, 0x3c00}}},
     {{0xcf, 0x83, 0x81, 0x81, 0x4d, 0x22, 0xf9, 0x92, 0xca, 0xdd, 0x1e, 0x4b,
       0x53, 0x1a, 0xdf, 0xe4},
      {{0x1f1b, 0x3d08, 0x486b, 0x3c00},
       {0x1f17, 0x3d05, 0x486d, 0x3c00},
       {0x1f17, 0x3d05, 0x486d, 0x3c00},
       {0x1f17, 0x3d05, 0x486d, 0x3c00}},
      {{0x1f16, 0x3d04, 0x486e, 0x3c00},
       {0x1f1d, 0x3d0a, 0x486a, 0x3c00},
       {0x1f18, 0x3d06, 0x486d, 0x3c00},
       {0x1f1b, 0x3d08, 0x486a, 0x3c00}}}}};

constexpr BCSamplerFixture BC7SamplerFixtures[4] = {
    {{0x40, 0x19, 0x99, 0x02, 0x55, 0xf0, 0x90, 0xa8, 0x10, 0x32, 0x54, 0x76,
      0x98, 0xba, 0xdc, 0xfe},
     {{101, 41, 21, 145},
      {107, 48, 27, 141},
      {115, 58, 35, 136},
      {121, 65, 41, 132}},
     {{127, 73, 47, 128},
      {133, 80, 53, 124},
      {141, 89, 61, 119},
      {147, 97, 67, 115}}},
    {{0x02, 0x0a, 0xfa, 0xb4, 0x94, 0x9c, 0xdd, 0x1e, 0x3f, 0x06, 0x13, 0x8d,
      0xf5, 0x11, 0x8d, 0xf5},
     {{42, 82, 122, 255},
      {59, 99, 139, 255},
      {96, 136, 104, 255},
      {113, 153, 85, 255}},
     {{112, 152, 192, 255},
      {129, 169, 209, 255},
      {166, 206, 25, 255},
      {183, 223, 6, 255}}},
    {{0x2b, 0x94, 0xfa, 0x5c, 0xb6, 0x1c, 0x7b, 0xd8, 0x3e, 0x39, 0x23, 0x9a,
      0xf5, 0x11, 0x8d, 0xf5},
     {{24, 41, 57, 255},
      {44, 61, 77, 255},
      {110, 126, 143, 255},
      {132, 148, 165, 255}},
     {{106, 122, 139, 255},
      {125, 142, 158, 255},
      {200, 217, 233, 255},
      {222, 239, 255, 255}}},
    {{0xb0, 0x25, 0x1b, 0x7d, 0x36, 0x25, 0xcb, 0xc9, 0xc9, 0xc9, 0x89, 0xc6,
      0xfa, 0x88, 0xc6, 0xfa},
     {{81, 49, 57, 41},
      {121, 72, 80, 64},
      {163, 95, 103, 87},
      {203, 119, 127, 111}},
     {{81, 144, 152, 136},
      {121, 168, 176, 160},
      {163, 191, 199, 183},
      {203, 214, 222, 206}}}};

BCSamplerFixture uniformBCSeamFixture(bool BC6, bool Signed, UINT Case) {
  // BC6 mode11 endpoints and literal decoded half bits; all indices are zero.
  constexpr UINT16 UnsignedEndpoints[] = {0, 1, 128, 256, 384, 512, 768, 1023};
  constexpr UINT16 UnsignedHalves[] = {0,      0x002e, 0x0f8f, 0x1f0f,
                                       0x2e8f, 0x3e0f, 0x5d0f, 0x7bff};
  constexpr UINT16 SignedEndpoints[] = {513, 768, 896, 0, 1, 128, 256, 511};
  constexpr UINT16 SignedHalves[] = {0xfbff, 0xbe1f, 0x9f1f, 0,
                                     0x005d, 0x1f1f, 0x3e1f, 0x7bff};
  constexpr UINT16 BC7Endpoints[] = {0, 18, 36, 54, 72, 90, 108, 127};
  Case %= 8;
  BCSamplerFixture Fixture{};
  UINT Position = 0;
  auto Write = [&](UINT Value, UINT Bits) {
    for (UINT I = 0; I < Bits; ++I, ++Position)
      Fixture.Block[Position / 8] |=
          static_cast<unsigned char>(((Value >> I) & 1) << (Position % 8));
  };
  UINT16 Value;
  if (BC6) {
    Write(3, 5);
    for (UINT I = 0; I < 6; ++I)
      Write((Signed ? SignedEndpoints : UnsignedEndpoints)[Case], 10);
    Value = (Signed ? SignedHalves : UnsignedHalves)[Case];
  } else {
    // BC7 mode6, identical RGBA endpoints, zero p-bits and zero indices.
    Write(1 << 6, 7);
    for (UINT I = 0; I < 8; ++I)
      Write(BC7Endpoints[Case], 7);
    Value = 2 * BC7Endpoints[Case];
  }
  for (UINT X = 0; X < 4; ++X)
    for (UINT C = 0; C < 4; ++C)
      Fixture.FirstRow[X][C] = Fixture.SecondRow[X][C] =
          BC6 && C == 3 ? 0x3c00 : Value;
  return Fixture;
}

template <typename DecodeTexel>
double cubeSeamValue(UINT Thread, bool CubeArray, DecodeTexel Decode) {
  struct Tap {
    UINT Face;
    double X, Y;
  };
  // Literal mip1 face/texel coordinates, independent of the runtime remapper.
  constexpr Tap Taps[20][3] = {
      {{0, 0.5, 0}, {2, 3, 2.5}},        {{1, 2.5, 0}, {2, 0, 2.5}},
      {{0, 0.5, 3}, {3, 3, 0.5}},        {{1, 2.5, 3}, {3, 0, 0.5}},
      {{0, 0, 0.5}, {4, 3, 0.5}},        {{1, 3, 0.5}, {4, 0, 0.5}},
      {{0, 3, 0.5}, {5, 0, 0.5}},        {{1, 0, 0.5}, {5, 3, 0.5}},
      {{2, 2.5, 3}, {4, 2.5, 0}},        {{3, 2.5, 0}, {4, 2.5, 3}},
      {{2, 2.5, 0}, {5, 0.5, 0}},        {{3, 2.5, 3}, {5, 0.5, 3}},
      {{0, 0, 0}, {2, 3, 3}, {4, 3, 0}}, {{1, 3, 0}, {2, 0, 3}, {4, 0, 0}},
      {{0, 0, 3}, {3, 3, 0}, {4, 3, 3}}, {{1, 3, 3}, {3, 0, 0}, {4, 0, 3}},
      {{0, 3, 0}, {2, 3, 0}, {5, 0, 0}}, {{1, 0, 0}, {2, 0, 0}, {5, 3, 0}},
      {{0, 3, 3}, {3, 3, 3}, {5, 0, 3}}, {{1, 0, 3}, {3, 0, 3}, {5, 3, 3}}};
  UINT Case = Thread / 4, Index = Thread & 1;
  UINT FirstFace = CubeArray ? 6 + 6 * ((Thread / 2) & 1) : 0;
  auto Value = [&](Tap T) {
    UINT X = static_cast<UINT>(T.X), Y = static_cast<UINT>(T.Y);
    double FX = T.X - X, FY = T.Y - Y;
    UINT X1 = std::min(X + 1, 3u), Y1 = std::min(Y + 1, 3u);
    UINT Face = FirstFace + T.Face;
    return (1 - FY) *
               ((1 - FX) * Decode(Face, X, Y) + FX * Decode(Face, X1, Y)) +
           FY * ((1 - FX) * Decode(Face, X, Y1) + FX * Decode(Face, X1, Y1));
  };
  if (!Index) {
    Tap Point = Taps[Case][0];
    auto Nearest = [](double Coordinate) {
      return Coordinate == 0.5 ? 1.0 : Coordinate == 2.5 ? 2.0 : Coordinate;
    };
    Point.X = Nearest(Point.X);
    Point.Y = Nearest(Point.Y);
    return Value(Point);
  }
  UINT Count = Case < 12 ? 2 : 3;
  double Result = 0;
  for (UINT I = 0; I < Count; ++I)
    Result += Value(Taps[Case][I]);
  return Result / Count;
}

HRESULT exerciseTextureViews(
    ID3D12Device *Device, const D3D12_SHADER_BYTECODE &Shader, bool Ordered,
    bool SingleLayer, bool Sampling, bool StaticSampling, bool TextureUAV,
    TextureViewDimension Dimension, DXGI_FORMAT Narrow = DXGI_FORMAT_UNKNOWN,
    bool Wide = false, bool Atomics = false, bool Split = false,
    bool FullWide = false, bool Comparison = false,
    D3D12_COMPARISON_FUNC ComparisonFunc =
        static_cast<D3D12_COMPARISON_FUNC>(0),
    bool Typeless = false, bool CrossListSplit = false,
    bool MirrorSampling = false, bool LargeStaticSampling = false,
    bool BatchSplit = false,
    D3D12_COMMAND_LIST_TYPE QueueType = D3D12_COMMAND_LIST_TYPE_DIRECT,
    bool AnisotropicSampling = false, bool CubeSeams = false,
    bool ReferenceRuntime = false,
    MipFilterPattern MipPattern = MipFilterPattern::None,
    bool ClampedMipSampling = false) {
  bool MipSampling = MipPattern != MipFilterPattern::None;
  bool Volume = Dimension == TextureViewDimension::Texture3D;
  bool CubeArray = Dimension == TextureViewDimension::TextureCubeArray;
  bool Cube = CubeArray || Dimension == TextureViewDimension::TextureCube;
  bool OneDimension = Dimension == TextureViewDimension::Texture1D ||
                      Dimension == TextureViewDimension::Texture1DArray;
  bool ScalarView = Dimension == TextureViewDimension::Texture1D ||
                    Dimension == TextureViewDimension::Texture2D;
  bool BC1 =
      Narrow == DXGI_FORMAT_BC1_UNORM || Narrow == DXGI_FORMAT_BC1_UNORM_SRGB;
  bool BC2 =
      Narrow == DXGI_FORMAT_BC2_UNORM || Narrow == DXGI_FORMAT_BC2_UNORM_SRGB;
  bool BC3 =
      Narrow == DXGI_FORMAT_BC3_UNORM || Narrow == DXGI_FORMAT_BC3_UNORM_SRGB;
  bool BC4 = Narrow == DXGI_FORMAT_BC4_UNORM || Narrow == DXGI_FORMAT_BC4_SNORM;
  bool BC5 = Narrow == DXGI_FORMAT_BC5_UNORM || Narrow == DXGI_FORMAT_BC5_SNORM;
  bool BC6 = Narrow == DXGI_FORMAT_BC6H_UF16 || Narrow == DXGI_FORMAT_BC6H_SF16;
  bool BC7 =
      Narrow == DXGI_FORMAT_BC7_UNORM || Narrow == DXGI_FORMAT_BC7_UNORM_SRGB;
  bool BC6Signed = Narrow == DXGI_FORMAT_BC6H_SF16;
  bool BC45Signed =
      Narrow == DXGI_FORMAT_BC4_SNORM || Narrow == DXGI_FORMAT_BC5_SNORM;
  bool Compressed = BC1 || BC2 || BC3 || BC4 || BC5 || BC6 || BC7;
  auto BC67Fixture = [BC6, BC6Signed, CubeSeams](UINT Case) {
    if (CubeSeams)
      return uniformBCSeamFixture(BC6, BC6Signed, Case);
    return BC6 ? BC6SamplerFixtures[BC6Signed ? 1 : 0][Case % 3]
               : BC7SamplerFixtures[Case % 4];
  };
  if (Compressed &&
      (TextureUAV || Volume || OneDimension || (Cube && !Sampling)))
    return report("Unsupported compressed sampler fixture dimension",
                  E_INVALIDARG);
  bool SRGB = Narrow == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
              Narrow == DXGI_FORMAT_BC1_UNORM_SRGB ||
              Narrow == DXGI_FORMAT_BC2_UNORM_SRGB ||
              Narrow == DXGI_FORMAT_BC3_UNORM_SRGB ||
              Narrow == DXGI_FORMAT_BC7_UNORM_SRGB;
  const TypedFormatInfo *FormatInfo = nullptr;
  for (const auto &Format : TypedImageFormats)
    if (Format.Format == Narrow)
      FormatInfo = &Format;
  for (const auto &Format : SampledOnlyImageFormats)
    if (Format.Format == Narrow)
      FormatInfo = &Format;
  bool Normalized = SRGB || (FormatInfo && FormatInfo->Normalized);
  bool Half = Narrow == DXGI_FORMAT_R16_FLOAT ||
              Narrow == DXGI_FORMAT_R16G16_FLOAT ||
              Narrow == DXGI_FORMAT_R16G16B16A16_FLOAT;
  bool Floating = Normalized || Half || Narrow == DXGI_FORMAT_R32_FLOAT ||
                  Narrow == DXGI_FORMAT_R32G32_FLOAT ||
                  Narrow == DXGI_FORMAT_R32G32B32A32_FLOAT;
  bool FloatSamples = (Sampling || Compressed || Floating) && !Comparison &&
                      !TextureUAV && Narrow != DXGI_FORMAT_UNKNOWN;
  bool Signed =
      Narrow == DXGI_FORMAT_R8_SINT || Narrow == DXGI_FORMAT_R8G8_SINT ||
      Narrow == DXGI_FORMAT_R16G16_SINT || Narrow == DXGI_FORMAT_R16_SINT ||
      Narrow == DXGI_FORMAT_R8G8B8A8_SINT ||
      Narrow == DXGI_FORMAT_R16G16B16A16_SINT ||
      Narrow == DXGI_FORMAT_R32_SINT || Narrow == DXGI_FORMAT_R32G32_SINT ||
      Narrow == DXGI_FORMAT_R32G32B32A32_SINT;
  UINT ComponentBytes = FormatInfo   ? FormatInfo->ComponentBytes
                        : Normalized ? 1
                                     : 4;
  UINT Components = FormatInfo ? FormatInfo->Components : 4;
  UINT NormalizedMaximum = ComponentBytes == 2 ? 65535 : 255;
  if (BC4 || BC5)
    Components = BC4 ? 1 : 2;
  if (BC6)
    Components = 3;
  UINT TexelBytes = Components * ComponentBytes;
  auto PackTexel = [&](unsigned char *Destination,
                       const std::array<UINT, 4> &Texel) {
    for (UINT C = 0; C < Components; ++C)
      std::memcpy(Destination + C * ComponentBytes, &Texel[C], ComponentBytes);
  };
  auto StoredTexel = [&](UINT Thread) {
    std::array<UINT, 4> Texel{256 + Thread, 65536 + Thread, UINT_MAX - Thread,
                              17 + Thread};
    if (Floating) {
      std::array<INT, 4> Ticks{2 + INT(Thread), -2 - INT(Thread),
                               12 + INT(Thread), 6 - INT(Thread)};
      constexpr UINT HalfBits[4][4] = {{0x3400, 0xb400, 0x3e00, 0x3a00},
                                       {0x3600, 0xb600, 0x3e80, 0x3900},
                                       {0x3800, 0xb800, 0x3f00, 0x3800},
                                       {0x3900, 0xb900, 0x3f80, 0x3600}};
      for (UINT C = 0; C < 4; ++C)
        if (Normalized) {
          UINT Numerator = std::clamp(Ticks[C], 0, 8) * NormalizedMaximum;
          Texel[C] = (Numerator + 4) / 8;
          if (Numerator % 8 == 4 && Texel[C] % 2)
            --Texel[C];
        } else if (Half)
          Texel[C] = HalfBits[Thread][C];
        else {
          float Value = Ticks[C] / 8.0f;
          std::memcpy(&Texel[C], &Value, sizeof(Value));
        }
      return Texel;
    }
    if (Signed) {
      std::array<INT, 4> Values{-70000 + INT(Thread), 70000 + INT(Thread),
                                -129 - INT(Thread), 129 + INT(Thread)};
      INT Maximum =
          ComponentBytes == 4 ? INT_MAX : (1 << (ComponentBytes * 8 - 1)) - 1;
      for (UINT C = 0; C < 4; ++C)
        Texel[C] =
            static_cast<UINT>(std::clamp(Values[C], -Maximum - 1, Maximum));
    } else if (ComponentBytes < 4) {
      UINT Maximum = (1u << (ComponentBytes * 8)) - 1;
      for (auto &Value : Texel)
        Value = std::min(Value, Maximum);
    }
    return Texel;
  };
  std::array<UINT, 4> ExtraTexel{};
  UINT ExtraValue = Normalized            ? 1
                    : ComponentBytes == 1 ? (Signed ? 127 : 255)
                                          : 777;
  if (Normalized)
    ExtraTexel.fill(NormalizedMaximum);
  else if (Half)
    ExtraTexel.fill(0x6212);
  else if (Floating) {
    float Value = 777;
    UINT Bits;
    std::memcpy(&Bits, &Value, sizeof(Bits));
    ExtraTexel.fill(Bits);
  } else
    ExtraTexel.fill(ExtraValue);
  UINT TextureStride = Cube ? 65536 : 16384, UploadBytes = 2 * TextureStride;
  UINT SubresourceCount = CubeArray              ? 36
                          : Cube                 ? 12
                          : Volume || ScalarView ? 2
                                                 : 6;
  UINT Threads = CubeSeams                     ? 80
                 : MipSampling                 ? 12
                 : Cube || AnisotropicSampling ? 8
                                               : 4;
  UINT Words = 2 + Threads * (Atomics ? 16 : 8), Bytes = Words * sizeof(UINT);
  UINT SeedOffset = UploadBytes - ((Bytes + 511) & ~511u);
  bool CheckTextureStorage = TextureUAV || Compressed || MipSampling;
  UINT OutputOffset = CheckTextureStorage ? UploadBytes : 0;
  UINT ReadbackBytes = OutputOffset + Bytes;
  std::vector<UINT> Seed(Words, 42);
  auto CreateBuffer = [&](D3D12_HEAP_TYPE Type, UINT Size,
                          D3D12_RESOURCE_FLAGS Flags,
                          D3D12_RESOURCE_STATES State,
                          ComPtr<ID3D12Resource> &Resource) {
    D3D12_HEAP_PROPERTIES Heap{};
    Heap.Type = Type;
    Heap.CreationNodeMask = Heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC Desc{};
    Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    Desc.Width = Size;
    Desc.Height = Desc.DepthOrArraySize = Desc.MipLevels = 1;
    Desc.SampleDesc.Count = 1;
    Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    Desc.Flags = Flags;
    return report("Create texture-view buffer",
                  Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE,
                                                  &Desc, State, nullptr,
                                                  IID_PPV_ARGS(&Resource)));
  };
  ComPtr<ID3D12Resource> Upload, Output, Readback;
  HRESULT Result = CreateBuffer(D3D12_HEAP_TYPE_UPLOAD, UploadBytes,
                                D3D12_RESOURCE_FLAG_NONE,
                                D3D12_RESOURCE_STATE_GENERIC_READ, Upload);
  if (SUCCEEDED(Result))
    Result = CreateBuffer(D3D12_HEAP_TYPE_DEFAULT, Bytes,
                          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                          D3D12_RESOURCE_STATE_COPY_DEST, Output);
  if (SUCCEEDED(Result))
    Result = CreateBuffer(D3D12_HEAP_TYPE_READBACK, ReadbackBytes,
                          D3D12_RESOURCE_FLAG_NONE,
                          D3D12_RESOURCE_STATE_COPY_DEST, Readback);
  if (FAILED(Result))
    return Result;
  std::array<ComPtr<ID3D12Resource>, 2> Textures;
  std::array<std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT>, 2> Footprints;
  for (auto &Layouts : Footprints)
    Layouts.resize(SubresourceCount);
  std::vector<unsigned char> Data(UploadBytes, 0xa5);
  std::memcpy(Data.data() + SeedOffset, Seed.data(), Bytes);
  D3D12_RESOURCE_DESC TextureDesc{};
  TextureDesc.Dimension = OneDimension ? D3D12_RESOURCE_DIMENSION_TEXTURE1D
                          : Volume     ? D3D12_RESOURCE_DIMENSION_TEXTURE3D
                                       : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  TextureDesc.Width = 8;
  TextureDesc.Height = OneDimension ? 1 : Cube ? 8 : 4;
  TextureDesc.DepthOrArraySize = CubeArray    ? 18
                                 : Cube       ? 6
                                 : Volume     ? 8
                                 : ScalarView ? 1
                                              : 3;
  TextureDesc.MipLevels = 2;
  TextureDesc.Format = Narrow != DXGI_FORMAT_UNKNOWN ? Narrow
                       : Sampling ? DXGI_FORMAT_R32G32B32A32_FLOAT
                                  : DXGI_FORMAT_R32G32B32A32_UINT;
  if (Typeless) {
    switch (Narrow) {
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SINT:
    case DXGI_FORMAT_R8_UNORM:
      TextureDesc.Format = DXGI_FORMAT_R8_TYPELESS;
      break;
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R8G8_UNORM:
      TextureDesc.Format = DXGI_FORMAT_R8G8_TYPELESS;
      break;
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R16_UNORM:
      TextureDesc.Format = DXGI_FORMAT_R16_TYPELESS;
      break;
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
      TextureDesc.Format = DXGI_FORMAT_R16G16_TYPELESS;
      break;
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
      TextureDesc.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
      break;
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R32_FLOAT:
      TextureDesc.Format = DXGI_FORMAT_R32_TYPELESS;
      break;
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R32G32_FLOAT:
      TextureDesc.Format = DXGI_FORMAT_R32G32_TYPELESS;
      break;
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
      TextureDesc.Format = DXGI_FORMAT_R16G16B16A16_TYPELESS;
      break;
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
      TextureDesc.Format = DXGI_FORMAT_R32G32B32A32_TYPELESS;
      break;
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB:
      TextureDesc.Format = DXGI_FORMAT_BC1_TYPELESS;
      break;
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
      TextureDesc.Format = DXGI_FORMAT_BC2_TYPELESS;
      break;
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
      TextureDesc.Format = DXGI_FORMAT_BC3_TYPELESS;
      break;
    case DXGI_FORMAT_BC4_UNORM:
    case DXGI_FORMAT_BC4_SNORM:
      TextureDesc.Format = DXGI_FORMAT_BC4_TYPELESS;
      break;
    case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM:
      TextureDesc.Format = DXGI_FORMAT_BC5_TYPELESS;
      break;
    case DXGI_FORMAT_BC6H_UF16:
    case DXGI_FORMAT_BC6H_SF16:
      TextureDesc.Format = DXGI_FORMAT_BC6H_TYPELESS;
      break;
    case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
      TextureDesc.Format = DXGI_FORMAT_BC7_TYPELESS;
      break;
    default:
      return report("Unsupported typeless texture format", E_INVALIDARG);
    }
  }
  TextureDesc.SampleDesc.Count = 1;
  if (TextureUAV)
    TextureDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  D3D12_HEAP_PROPERTIES Heap{};
  Heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  Heap.CreationNodeMask = Heap.VisibleNodeMask = 1;
  for (UINT I = 0; I < Textures.size(); ++I) {
    Result = report("Create shader-readable mip/array texture",
                    Device->CreateCommittedResource(
                        &Heap, D3D12_HEAP_FLAG_NONE, &TextureDesc,
                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                        IID_PPV_ARGS(&Textures[I])));
    if (FAILED(Result))
      return Result;
    UINT64 Total = 0;
    Device->GetCopyableFootprints(&TextureDesc, 0, SubresourceCount,
                                  I * TextureStride, Footprints[I].data(),
                                  nullptr, nullptr, &Total);
    if (Total > TextureStride)
      return report("Unexpected texture-view upload footprint extent", E_FAIL);
    for (UINT Subresource = 0; Subresource < SubresourceCount; ++Subresource) {
      auto &Layout = Footprints[I][Subresource];
      if (Typeless)
        Layout.Footprint.Format = Narrow;
      UINT Mip = Subresource % 2, Layer = Subresource / 2;
      if (Compressed) {
        const unsigned char Low[] = {0x81, 0x00}, High[] = {0xef, 0x7b};
        const auto *Endpoint = (I + Mip + Layer) & 1 ? High : Low;
        const unsigned char White[] = {0xff, 0xff};
        bool Equal = BC1 && (I + Mip + Layer) % 3 == 0;
        bool Four = BC1 && !Equal && ((I + Mip + Layer) & 1) == 0;
        const auto *First = Four ? White : Endpoint;
        const auto *Second = Four || Equal ? Endpoint : White;
        const unsigned BlockBytes = BC1 || BC4 ? 8 : 16;
        for (UINT Y = 0; Y < Layout.Footprint.Height / 4; ++Y)
          for (UINT X = 0; X < Layout.Footprint.Width / 4; ++X) {
            UINT64 Offset = Layout.Offset +
                            UINT64(Y) * Layout.Footprint.RowPitch +
                            X * BlockBytes;
            if (Offset > SeedOffset || BlockBytes > SeedOffset - Offset)
              return report("BC sampler block overlaps output seed", E_FAIL);
            unsigned char Block[16]{};
            if (BC6 || BC7) {
              const auto &Fixture = BC67Fixture(I + Mip + Layer);
              std::memcpy(Block, Fixture.Block, sizeof(Block));
            } else if (BC1 || BC2 || BC3) {
              unsigned ColorOffset = BC1 ? 0 : 8;
              const unsigned char Color[] = {First[0],  First[1], Second[0],
                                             Second[1], 0x4e,     0xee,
                                             0x4e,      0xee};
              std::memcpy(Block + ColorOffset, Color, sizeof(Color));
            }
            if (BC2) {
              const unsigned char Alpha[] = {0x51, 0x51, 0xfa, 0xfa,
                                             0x51, 0x51, 0xfa, 0xfa};
              std::memcpy(Block, Alpha, sizeof(Alpha));
            } else if (BC3 || BC4 || BC5) {
              for (UINT C = 0; C < (BC5 ? 2u : 1u); ++C) {
                UINT Case = I + Mip + Layer + C;
                bool Seven = (Case & 1) == 0;
                bool Clamp = BC45Signed && Case % 3 == 0;
                UINT ChannelLow = BC45Signed ? 156 : 50;
                UINT ChannelHigh = BC45Signed ? 100 : 200;
                Block[C * 8] =
                    static_cast<unsigned char>(BC3     ? (Seven ? 255 : 1)
                                               : Clamp ? 129
                                               : Seven ? ChannelHigh
                                                       : ChannelLow);
                Block[C * 8 + 1] =
                    static_cast<unsigned char>(BC3     ? (Seven ? 0 : 3)
                                               : Clamp ? 128
                                               : Seven ? ChannelLow
                                                       : ChannelHigh);
                for (UINT Pixel = 0; Pixel < 16; ++Pixel) {
                  const UINT Codes[] = {Clamp ? 0u : 2u, Clamp ? 1u : 3u, 6, 7};
                  UINT Code =
                      BC3 ? (Seven ? (Pixel & 1 ? 7 : 6) : (Pixel & 1 ? 5 : 3))
                          : Codes[(Pixel + (MirrorSampling ? Pixel / 4 : 0)) &
                                  3];
                  for (UINT Bit = 0; Bit < 3; ++Bit) {
                    UINT BitOffset = C * 64 + 16 + Pixel * 3 + Bit;
                    Block[BitOffset / 8] |= static_cast<unsigned char>(
                        ((Code >> Bit) & 1) << (BitOffset % 8));
                  }
                }
              }
            }
            std::memcpy(Data.data() + Offset, Block, BlockBytes);
          }
        continue;
      }
      for (UINT Z = 0; Z < Layout.Footprint.Depth; ++Z)
        for (UINT Y = 0; Y < Layout.Footprint.Height; ++Y)
          for (UINT X = 0; X < Layout.Footprint.Width; ++X) {
            std::array<UINT, 4> Texel{};
            for (UINT C = 0; C < Texel.size(); ++C)
              Texel[C] = I * 1000 + Mip * 100 + (Layer + Z) * 40 + Y * 10 + X +
                         C * 10000;
            // Exercise negative signed 16/32-bit values before narrowing.
            if (Signed && !TextureUAV)
              for (auto &Value : Texel)
                Value += 0xffff8000u;
            if (Atomics)
              Texel[0] = 0x80000010u + X;
            if (Floating && !Normalized)
              for (UINT C = 0; C < Texel.size(); ++C)
                if (Half)
                  Texel[C] = 0x3000 + I * 0x400 + Mip * 0x40 +
                             (Layer + Z) * 0x10 + Y * 8 + X + C * 0x100;
                else {
                  float Value = static_cast<float>(Texel[C]);
                  std::memcpy(&Texel[C], &Value, sizeof(Value));
                }
            auto Offset = Layout.Offset +
                          (UINT64(Z) * Layout.Footprint.Height + Y) *
                              Layout.Footprint.RowPitch +
                          X * TexelBytes;
            if (Offset > SeedOffset || TexelBytes > SeedOffset - Offset)
              return report("Texture-view upload span overlaps output seed",
                            E_FAIL);
            if (Comparison)
              PackTexel(Data.data() + Offset, Texel);
            else if (Sampling && Narrow == DXGI_FORMAT_UNKNOWN) {
              std::array<float, 4> FloatingTexel{};
              for (UINT C = 0; C < FloatingTexel.size(); ++C)
                FloatingTexel[C] = static_cast<float>(Texel[C]);
              std::memcpy(Data.data() + Offset, FloatingTexel.data(),
                          sizeof(FloatingTexel));
            } else
              PackTexel(Data.data() + Offset, Texel);
          }
    }
  }
  std::vector<unsigned char> ReadbackSeed(ReadbackBytes, 0xa5);
  if (CheckTextureStorage)
    std::copy(Data.begin(), Data.end(), ReadbackSeed.begin());
  std::memcpy(ReadbackSeed.data() + OutputOffset, Seed.data(), Bytes);
  auto ExpectedReadback = ReadbackSeed;
  if (TextureUAV && !Atomics)
    for (UINT Thread = 0; Thread < 4; ++Thread) {
      if (SingleLayer && !ScalarView && Thread >= 2)
        continue;
      UINT Index = Thread & 1;
      UINT Subresource = Volume || ScalarView ? 1 : 1 + (1 + Thread / 2) * 2;
      const auto &Layout = Footprints[Index][Subresource];
      auto Texel = StoredTexel(Thread);
      UINT64 DepthOffset = Volume ? UINT64(1 + Thread / 2) *
                                        Layout.Footprint.RowPitch *
                                        Layout.Footprint.Height
                                  : 0;
      PackTexel(ExpectedReadback.data() + Layout.Offset + DepthOffset +
                    Thread * TexelBytes,
                Texel);
      if (Volume) {
        PackTexel(ExpectedReadback.data() + Layout.Offset +
                      3 * Layout.Footprint.RowPitch * Layout.Footprint.Height +
                      Thread * TexelBytes,
                  ExtraTexel);
      }
    }
  D3D12_RANGE NoRead{0, 0}, Full{0, ReadbackBytes}, UploadRange{0, UploadBytes};
  void *Memory = nullptr;
  Result = report("Map texture-view upload", Upload->Map(0, &NoRead, &Memory));
  if (FAILED(Result))
    return Result;
  if (!Memory)
    return report("Missing texture-view upload mapping", E_FAIL);
  std::memcpy(Memory, Data.data(), UploadBytes);
  Upload->Unmap(0, &UploadRange);
  Result =
      report("Seed texture-view readback", Readback->Map(0, &NoRead, &Memory));
  if (FAILED(Result))
    return Result;
  if (!Memory)
    return report("Missing texture-view readback mapping", E_FAIL);
  std::memcpy(Memory, ReadbackSeed.data(), ReadbackBytes);
  Readback->Unmap(0, &Full);

  D3D12_DESCRIPTOR_RANGE Range{};
  Range.RangeType = TextureUAV ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV
                               : D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
  Range.NumDescriptors = Wide ? 128 : 2;
  Range.BaseShaderRegister = 3;
  Range.RegisterSpace = 7;
  auto SamplerRange = Range;
  SamplerRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
  std::array<D3D12_ROOT_PARAMETER, 3> Parameters{};
  Parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  Parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  Parameters[1].DescriptorTable = {1, &Range};
  Parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  Parameters[2].DescriptorTable = {1, &SamplerRange};
  D3D12_ROOT_SIGNATURE_DESC RootDesc{};
  RootDesc.NumParameters = Sampling && !StaticSampling ? 3 : 2;
  RootDesc.pParameters = Parameters.data();
  // The 2032 limit counts unique states, not per-root declarations.
  const UINT StaticSamplerCount = LargeStaticSampling ? 2033 : 2;
  std::vector<D3D12_STATIC_SAMPLER_DESC> StaticSamplers(
      StaticSampling ? StaticSamplerCount : 0);
  auto ConfigureMipSampler = [&](auto &Sampler, UINT Index) {
    Sampler.Filter = mipSamplerFilter(MipPattern, Index);
    Sampler.AddressU = Sampler.AddressV = Sampler.AddressW =
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    Sampler.MipLODBias = 0.25f;
    Sampler.MinLOD = ClampedMipSampling ? 0.25f : 0.0f;
    Sampler.MaxLOD = ClampedMipSampling ? 0.75f : 1.0f;
  };
  if (StaticSampling) {
    for (UINT I = 0; I < StaticSamplerCount; ++I) {
      bool Used = I + 2 >= StaticSamplerCount;
      UINT Kind =
          LargeStaticSampling ? (Used ? I + 2 - StaticSamplerCount : 0) : I;
      auto &Sampler = StaticSamplers[I];
      Sampler.Filter = Kind ? D3D12_FILTER_MIN_MAG_MIP_LINEAR
                            : D3D12_FILTER_MIN_MAG_MIP_POINT;
      if (Comparison)
        Sampler.Filter = Kind ? D3D12_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR
                              : D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT;
      Sampler.AddressU = Sampler.AddressV = Sampler.AddressW =
          MirrorSampling ? (Kind ? D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE
                                 : D3D12_TEXTURE_ADDRESS_MODE_MIRROR)
          : Kind         ? D3D12_TEXTURE_ADDRESS_MODE_CLAMP
                         : D3D12_TEXTURE_ADDRESS_MODE_BORDER;
      Sampler.MaxAnisotropy = 1;
      if (AnisotropicSampling) {
        Sampler.Filter = D3D12_FILTER_ANISOTROPIC;
        Sampler.MaxAnisotropy = 4;
        Sampler.AddressU = Sampler.AddressV = Sampler.AddressW =
            D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
      }
      Sampler.ComparisonFunc = !Comparison ? D3D12_COMPARISON_FUNC_NEVER
                               : Kind      ? D3D12_COMPARISON_FUNC_GREATER
                                           : D3D12_COMPARISON_FUNC_LESS_EQUAL;
      if (ComparisonFunc)
        Sampler.ComparisonFunc = ComparisonFunc;
      Sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
      Sampler.MaxLOD = D3D12_FLOAT32_MAX;
      if (MipSampling)
        ConfigureMipSampler(Sampler, Kind);
      Sampler.ShaderRegister =
          LargeStaticSampling && !Used ? (I < 3 ? I : I + 2) : 3 + Kind;
      Sampler.RegisterSpace = 7;
    }
    RootDesc.NumStaticSamplers = static_cast<UINT>(StaticSamplers.size());
    RootDesc.pStaticSamplers = StaticSamplers.data();
  }
  ComPtr<ID3D12RootSignature> Root;
  ComPtr<ID3D12PipelineState> Pipeline;
  Result = createComputePipeline(Device, nullptr, 0, RootDesc, Root, Pipeline,
                                 &Shader);
  if (FAILED(Result))
    return Result;
  D3D12_DESCRIPTOR_HEAP_DESC HeapDesc{};
  HeapDesc.NumDescriptors = FullWide ? 128 : 2;
  HeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  ComPtr<ID3D12DescriptorHeap> CPUHeap, GPUHeap;
  Result =
      report("Create texture-view CPU heap",
             Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&CPUHeap)));
  HeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  if (SUCCEEDED(Result))
    Result =
        report("Create texture-view GPU heap",
               Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&GPUHeap)));
  if (FAILED(Result))
    return Result;
  UINT Step = Device->GetDescriptorHandleIncrementSize(HeapDesc.Type);
  ComPtr<ID3D12DescriptorHeap> CPUSamplers, GPUSamplers;
  if (Sampling && !StaticSampling) {
    auto SamplerHeapDesc = HeapDesc;
    SamplerHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    SamplerHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    Result = report("Create CPU sampler heap",
                    Device->CreateDescriptorHeap(&SamplerHeapDesc,
                                                 IID_PPV_ARGS(&CPUSamplers)));
    SamplerHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (SUCCEEDED(Result))
      Result = report("Create GPU sampler heap",
                      Device->CreateDescriptorHeap(&SamplerHeapDesc,
                                                   IID_PPV_ARGS(&GPUSamplers)));
    if (FAILED(Result))
      return Result;
  }
  auto CPU = CPUHeap->GetCPUDescriptorHandleForHeapStart();
  auto GPUCPU = GPUHeap->GetCPUDescriptorHandleForHeapStart();
  D3D12_SHADER_RESOURCE_VIEW_DESC View{};
  View.Format = Typeless ? Narrow : TextureDesc.Format;
  auto WriteViews = [&](bool Selected, bool Null) {
    UINT FirstMip = Selected && !AnisotropicSampling && !MipSampling ? 1 : 0;
    UINT Mips = Selected && !AnisotropicSampling && !MipSampling ? 1 : 2;
    UINT FirstLayer = Selected && !ScalarView ? 1 : 0;
    UINT Layers = Selected ? (SingleLayer ? 1 : 2) : 3;
    if (CubeArray) {
      View.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
      View.TextureCubeArray.MostDetailedMip = FirstMip;
      View.TextureCubeArray.MipLevels = Mips;
      View.TextureCubeArray.First2DArrayFace = Selected ? 6 : 0;
      View.TextureCubeArray.NumCubes = Selected ? 2 : 3;
    } else if (Cube) {
      View.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
      View.TextureCube.MostDetailedMip = FirstMip;
      View.TextureCube.MipLevels = Mips;
    } else if (Volume) {
      View.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
      View.Texture3D.MostDetailedMip = FirstMip;
      View.Texture3D.MipLevels = Mips;
    } else if (OneDimension) {
      if (ScalarView) {
        View.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
        View.Texture1D.MostDetailedMip = FirstMip;
        View.Texture1D.MipLevels = Mips;
      } else {
        View.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
        View.Texture1DArray.MostDetailedMip = FirstMip;
        View.Texture1DArray.MipLevels = Mips;
        View.Texture1DArray.FirstArraySlice = FirstLayer;
        View.Texture1DArray.ArraySize = Layers;
      }
    } else if (ScalarView) {
      View.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      View.Texture2D.MostDetailedMip = FirstMip;
      View.Texture2D.MipLevels = Mips;
    } else {
      View.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
      View.Texture2DArray.MostDetailedMip = FirstMip;
      View.Texture2DArray.FirstArraySlice = FirstLayer;
      View.Texture2DArray.ArraySize = Layers;
      View.Texture2DArray.MipLevels = Mips;
    }
    for (UINT I = 0; I < HeapDesc.NumDescriptors; ++I) {
      if (TextureUAV) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC UAV{};
        UAV.Format = Typeless ? Narrow : TextureDesc.Format;
        if (OneDimension) {
          if (ScalarView) {
            UAV.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1D;
            UAV.Texture1D.MipSlice = FirstMip;
          } else {
            UAV.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1DARRAY;
            UAV.Texture1DArray.MipSlice = FirstMip;
            UAV.Texture1DArray.FirstArraySlice = FirstLayer;
            UAV.Texture1DArray.ArraySize = Layers;
          }
        } else if (Volume) {
          UAV.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
          UAV.Texture3D.MipSlice = Selected ? 1 : 0;
          UAV.Texture3D.FirstWSlice = Selected ? 1 : 0;
          UAV.Texture3D.WSize = Selected ? 2 : 8;
        } else if (ScalarView) {
          UAV.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
          UAV.Texture2D.MipSlice = FirstMip;
        } else {
          UAV.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
          UAV.Texture2DArray.MipSlice = Selected ? 1 : 0;
          UAV.Texture2DArray.FirstArraySlice = Selected ? 1 : 0;
          UAV.Texture2DArray.ArraySize = Layers;
        }
        Device->CreateUnorderedAccessView(Null && !I ? nullptr
                                                     : Textures[I].Get(),
                                          nullptr, &UAV, {CPU.ptr + I * Step});
        continue;
      }
      View.Shader4ComponentMapping =
          (I & 1) || Sampling
              ? D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING
              : D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(2, 0, 5, 4);
      Device->CreateShaderResourceView(Null && !(I & 1) ? nullptr
                                                        : Textures[I & 1].Get(),
                                       &View, {CPU.ptr + I * Step});
    }
    Device->CopyDescriptorsSimple(HeapDesc.NumDescriptors, GPUCPU, CPU,
                                  HeapDesc.Type);
    if (Sampling && !StaticSampling) {
      auto Source = CPUSamplers->GetCPUDescriptorHandleForHeapStart();
      UINT SamplerStep = Device->GetDescriptorHandleIncrementSize(
          D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
      D3D12_SAMPLER_DESC Sampler{};
      Sampler.MaxAnisotropy = 1;
      Sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
      Sampler.MaxLOD = D3D12_FLOAT32_MAX;
      for (UINT I = 0; I < 2; ++I) {
        Sampler.Filter = Selected && I ? D3D12_FILTER_MIN_MAG_MIP_LINEAR
                                       : D3D12_FILTER_MIN_MAG_MIP_POINT;
        if (Comparison) {
          Sampler.Filter = Selected && I
                               ? D3D12_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR
                               : D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT;
          Sampler.ComparisonFunc = I ? D3D12_COMPARISON_FUNC_GREATER
                                     : D3D12_COMPARISON_FUNC_LESS_EQUAL;
          if (ComparisonFunc)
            Sampler.ComparisonFunc = ComparisonFunc;
        }
        Sampler.AddressU = Sampler.AddressV = Sampler.AddressW =
            MirrorSampling   ? (I ? D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE
                                  : D3D12_TEXTURE_ADDRESS_MODE_MIRROR)
            : Selected && !I ? D3D12_TEXTURE_ADDRESS_MODE_BORDER
                             : D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        if (AnisotropicSampling && Selected) {
          Sampler.Filter = D3D12_FILTER_ANISOTROPIC;
          Sampler.MaxAnisotropy = 4;
          Sampler.AddressU = Sampler.AddressV = Sampler.AddressW =
              D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        }
        constexpr std::array<float, 4> Border{2, 3, 5, 7};
        std::copy(Border.begin(), Border.end(), Sampler.BorderColor);
        if (FloatSamples)
          for (auto &Color : Sampler.BorderColor)
            Color /= 8;
        if (FloatSamples && (Half || Compressed)) {
          constexpr std::array<float, 4> HalfBorder{0.1f, 0.3f, 0.7f, 0.9f};
          std::copy(HalfBorder.begin(), HalfBorder.end(), Sampler.BorderColor);
        }
        if (MipSampling && Selected)
          ConfigureMipSampler(Sampler, I);
        Device->CreateSampler(&Sampler, {Source.ptr + I * SamplerStep});
      }
      Device->CopyDescriptorsSimple(
          2, GPUSamplers->GetCPUDescriptorHandleForHeapStart(), Source,
          D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    }
  };
  WriteViews(false, false);
  Result = Device->GetDeviceRemovedReason();
  if (FAILED(Result))
    return report("Initial texture/sampler descriptors", Result);
  ComPtr<ID3D12CommandQueue> Queue;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  ComPtr<ID3D12Fence> Completion, Gate;
  D3D12_COMMAND_QUEUE_DESC QueueDesc{};
  QueueDesc.Type = QueueType;
  Result = report("Create texture-view queue",
                  Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue)));
  if (SUCCEEDED(Result))
    Result =
        Device->CreateCommandAllocator(QueueType, IID_PPV_ARGS(&Allocator));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandList(0, QueueType, Allocator.Get(), nullptr,
                                       IID_PPV_ARGS(&List));
  if (SUCCEEDED(Result))
    Result = Device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                 IID_PPV_ARGS(&Completion));
  if (Ordered && SUCCEEDED(Result))
    Result = Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Gate));
  if (FAILED(Result))
    return report("Create texture-view command objects", Result);
  D3D12_RESOURCE_BARRIER Barrier{};
  Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  Barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  Barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
  Barrier.Transition.StateAfter =
      TextureUAV ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
                 : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
  Barrier.Flags = Split ? D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY
                        : D3D12_RESOURCE_BARRIER_FLAG_NONE;
  for (UINT I = 0; I < 2; ++I) {
    for (UINT Subresource = 0; Subresource < SubresourceCount; ++Subresource) {
      D3D12_TEXTURE_COPY_LOCATION Source{}, Destination{};
      Source.pResource = Upload.Get();
      Source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      Source.PlacedFootprint = Footprints[I][Subresource];
      Destination.pResource = Textures[I].Get();
      Destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      Destination.SubresourceIndex = Subresource;
      List->CopyTextureRegion(&Destination, 0, 0, 0, &Source, nullptr);
    }
    Barrier.Transition.pResource = Textures[I].Get();
    List->ResourceBarrier(1, &Barrier);
  }
  if (Split && !CrossListSplit) {
    Barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_END_ONLY;
    for (const auto &Texture : Textures) {
      Barrier.Transition.pResource = Texture.Get();
      List->ResourceBarrier(1, &Barrier);
    }
  }
  Barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
  List->CopyBufferRegion(Output.Get(), 0, Upload.Get(), SeedOffset, Bytes);
  Barrier.Transition.pResource = Output.Get();
  Barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
  List->ResourceBarrier(1, &Barrier);
  Result = List->Close();
  if (FAILED(Result))
    return report("Close texture-view upload list", Result);
  ID3D12CommandList *Lists[] = {List.Get()};
  ComPtr<ID3D12CommandAllocator> UploadAllocator;
  ComPtr<ID3D12GraphicsCommandList> UploadList;
  if (BatchSplit) {
    UploadAllocator = std::move(Allocator);
    UploadList = std::move(List);
    Result =
        Device->CreateCommandAllocator(QueueType, IID_PPV_ARGS(&Allocator));
    if (SUCCEEDED(Result))
      Result = Device->CreateCommandList(0, QueueType, Allocator.Get(),
                                         Pipeline.Get(), IID_PPV_ARGS(&List));
  } else {
    Queue->ExecuteCommandLists(1, Lists);
    Result = Queue->Signal(Completion.Get(), 1);
    if (SUCCEEDED(Result))
      Result = waitFence(Completion.Get(), 1);
    if (SUCCEEDED(Result))
      Result = Allocator->Reset();
    if (SUCCEEDED(Result))
      Result = List->Reset(Allocator.Get(), Pipeline.Get());
  }
  if (FAILED(Result))
    return report("Prepare texture-view dispatch recording", Result);
  if (CrossListSplit) {
    Barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_END_ONLY;
    Barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    Barrier.Transition.StateAfter =
        TextureUAV ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
                   : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    for (const auto &Texture : Textures) {
      Barrier.Transition.pResource = Texture.Get();
      List->ResourceBarrier(1, &Barrier);
    }
    Barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
  }
  ID3D12DescriptorHeap *Heaps[] = {GPUHeap.Get(), GPUSamplers.Get()};
  List->SetDescriptorHeaps(Sampling && !StaticSampling ? 2 : 1, Heaps);
  List->SetComputeRootSignature(Root.Get());
  List->SetComputeRootUnorderedAccessView(0, Output->GetGPUVirtualAddress());
  List->SetComputeRootDescriptorTable(
      1, GPUHeap->GetGPUDescriptorHandleForHeapStart());
  if (Atomics) {
    for (UINT I = 0; I < 2; ++I) {
      Barrier.Transition.pResource = Textures[I].Get();
      Barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
      Barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
      List->ResourceBarrier(1, &Barrier);
      for (UINT Subresource = 0; Subresource < SubresourceCount;
           ++Subresource) {
        D3D12_TEXTURE_COPY_LOCATION Source{}, Destination{};
        Source.pResource = Upload.Get();
        Source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        Source.PlacedFootprint = Footprints[I][Subresource];
        Destination.pResource = Textures[I].Get();
        Destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        Destination.SubresourceIndex = Subresource;
        List->CopyTextureRegion(&Destination, 0, 0, 0, &Source, nullptr);
      }
      std::swap(Barrier.Transition.StateBefore, Barrier.Transition.StateAfter);
      List->ResourceBarrier(1, &Barrier);
    }
    Barrier.Transition.pResource = Output.Get();
    Barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    Barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    List->ResourceBarrier(1, &Barrier);
    List->CopyBufferRegion(Output.Get(), 0, Upload.Get(), SeedOffset, Bytes);
    std::swap(Barrier.Transition.StateBefore, Barrier.Transition.StateAfter);
    List->ResourceBarrier(1, &Barrier);
  }
  if (Sampling && !StaticSampling)
    List->SetComputeRootDescriptorTable(
        2, GPUSamplers->GetGPUDescriptorHandleForHeapStart());
  if (Sampling && !StaticSampling) {
    std::swap(Heaps[0], Heaps[1]);
    List->SetDescriptorHeaps(2, Heaps);
  }
  List->Dispatch(1, 1, 1);
  if (CheckTextureStorage) {
    for (UINT I = 0; I < 2; ++I) {
      Barrier.Transition.pResource = Textures[I].Get();
      Barrier.Transition.StateBefore =
          TextureUAV ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
                     : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
      Barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
      List->ResourceBarrier(1, &Barrier);
      for (UINT Subresource = 0; Subresource < SubresourceCount;
           ++Subresource) {
        D3D12_TEXTURE_COPY_LOCATION Source{}, Destination{};
        Source.pResource = Textures[I].Get();
        Source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        Source.SubresourceIndex = Subresource;
        Destination.pResource = Readback.Get();
        Destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        Destination.PlacedFootprint = Footprints[I][Subresource];
        List->CopyTextureRegion(&Destination, 0, 0, 0, &Source, nullptr);
      }
      std::swap(Barrier.Transition.StateBefore, Barrier.Transition.StateAfter);
      List->ResourceBarrier(1, &Barrier);
    }
  }
  Barrier.Transition.pResource = Output.Get();
  Barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
  Barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
  List->ResourceBarrier(1, &Barrier);
  List->CopyBufferRegion(Readback.Get(), OutputOffset, Output.Get(), 0, Bytes);
  Barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
  Barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
  List->ResourceBarrier(1, &Barrier);
  Result = List->Close();
  if (FAILED(Result))
    return report("Close texture-view dispatch list", Result);
  WriteViews(true, false);
  for (UINT Repeat = 0; Repeat < (Ordered ? 1u : 3u); ++Repeat) {
    bool Null = Repeat == 2;
    if (Null)
      WriteViews(true, true);
    ComPtr<ID3D12CommandAllocator> SplitAllocator;
    ComPtr<ID3D12GraphicsCommandList> SplitBeginList;
    if (CrossListSplit && Repeat) {
      Result = Device->CreateCommandAllocator(QueueType,
                                              IID_PPV_ARGS(&SplitAllocator));
      if (SUCCEEDED(Result))
        Result =
            Device->CreateCommandList(0, QueueType, SplitAllocator.Get(),
                                      nullptr, IID_PPV_ARGS(&SplitBeginList));
      if (FAILED(Result))
        return report("Create split replay command objects", Result);
      D3D12_RESOURCE_BARRIER ReplayBarrier{};
      ReplayBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      ReplayBarrier.Transition.Subresource =
          D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
      ReplayBarrier.Transition.StateBefore =
          TextureUAV ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
                     : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
      ReplayBarrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
      for (const auto &Texture : Textures) {
        ReplayBarrier.Transition.pResource = Texture.Get();
        ReplayBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        SplitBeginList->ResourceBarrier(1, &ReplayBarrier);
        std::swap(ReplayBarrier.Transition.StateBefore,
                  ReplayBarrier.Transition.StateAfter);
        ReplayBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY;
        SplitBeginList->ResourceBarrier(1, &ReplayBarrier);
        std::swap(ReplayBarrier.Transition.StateBefore,
                  ReplayBarrier.Transition.StateAfter);
      }
      Result = SplitBeginList->Close();
      if (FAILED(Result))
        return report("Close split replay begin list", Result);
      if (!BatchSplit) {
        ID3D12CommandList *BeginLists[] = {SplitBeginList.Get()};
        Queue->ExecuteCommandLists(1, BeginLists);
      }
    }
    if (Ordered) {
      Result = Queue->Wait(Gate.Get(), 1);
      if (FAILED(Result))
        return report("Hold texture-view queue", Result);
    }
    Lists[0] = List.Get();
    if (BatchSplit) {
      ID3D12CommandList *BatchLists[] = {
          Repeat ? SplitBeginList.Get() : UploadList.Get(), List.Get()};
      Queue->ExecuteCommandLists(2, BatchLists);
    } else
      Queue->ExecuteCommandLists(1, Lists);
    Result = Queue->Signal(Completion.Get(), Repeat + 2);
    if (Ordered) {
      HRESULT Status = Readback->Map(0, &Full, &Memory);
      bool Untouched =
          SUCCEEDED(Status) && Memory &&
          std::memcmp(Memory, ReadbackSeed.data(), ReadbackBytes) == 0;
      if (SUCCEEDED(Status))
        Readback->Unmap(0, &NoRead);
      List.Reset();
      Allocator.Reset();
      UploadList.Reset();
      UploadAllocator.Reset();
      CPUHeap.Reset();
      CPUSamplers.Reset();
      HRESULT Released = Gate->Signal(1);
      if (FAILED(Released))
        return report("Release texture-view queue", Released);
      if (FAILED(Status))
        return report("Map held texture-view output", Status);
      if (!Untouched)
        return report("Texture shader ran before its queue gate", E_FAIL);
    }
    if (SUCCEEDED(Result))
      Result = waitFence(Completion.Get(), Repeat + 2);
    if (SUCCEEDED(Result))
      Result = Device->GetDeviceRemovedReason();
    if (SUCCEEDED(Result))
      Result = Readback->Map(0, &Full, &Memory);
    if (FAILED(Result))
      return report("Read texture-view results", Result);
    auto Expected = Seed;
    if (Atomics)
      ExpectedReadback = ReadbackSeed;
    for (UINT Thread = 0; Thread < Threads; ++Thread) {
      UINT Index = Thread & 1;
      if (Atomics) {
        UINT Or = (Signed ? 0x80000113u : 0x113u) + Thread;
        UINT Xor = Or ^ 0x80u;
        std::array<UINT, 12> Values{0x80000010u + Thread,
                                    0x80000013u + Thread,
                                    0x13u + Thread,
                                    Or,
                                    Xor,
                                    Signed ? Xor : 8u,
                                    20,
                                    33,
                                    33,
                                    66,
                                    0,
                                    0};
        for (UINT C = 0; C < Values.size(); ++C)
          Expected[1 + Thread * 16 + C] = Null && !Index ? 0 : Values[C];
        if (!Null || Index) {
          UINT Subresource =
              Volume || ScalarView ? 1 : 1 + (1 + Thread / 2) * 2;
          const auto &Layout = Footprints[Index][Subresource];
          UINT64 DepthOffset = Volume ? UINT64(1 + Thread / 2) *
                                            Layout.Footprint.RowPitch *
                                            Layout.Footprint.Height
                                      : 0;
          UINT Value = 66;
          std::memcpy(ExpectedReadback.data() + Layout.Offset + DepthOffset +
                          Thread * sizeof(UINT),
                      &Value, sizeof(Value));
        }
        continue;
      }
      UINT Slice = ScalarView              ? 0
                   : AnisotropicSampling   ? 1 + (Thread / 2) % 2
                   : Volume && !TextureUAV ? Thread / 2
                                           : 1 + Thread / 2;
      UINT Base = Index * 1000 + 100 + Slice * 40 + Thread;
      if (Cube) {
        Slice = (CubeArray ? 6 + (Thread / 4) * 6 : 0) + 2 * (Thread % 3);
        Base = Index * 1000 + 100 + Slice * 40 + (Thread & 3);
      }
      if (TextureUAV) {
        auto Texel = StoredTexel(Thread);
        if (Floating) {
          std::array<INT, 4> Ticks{2 + INT(Thread), -2 - INT(Thread),
                                   12 + INT(Thread), 6 - INT(Thread)};
          for (UINT C = 0; C < Components; ++C)
            Texel[C] = Normalized ? (Texel[C] == 255 ? 256 : Texel[C])
                                  : static_cast<UINT>(Ticks[C] * 32);
        }
        for (UINT C = Components; C < 4; ++C)
          Texel[C] = C == 3 ? (Floating ? 256 : 1) : 0;
        for (UINT C = 0; C < 4; ++C)
          Expected[1 + Thread * 8 + C] =
              (Null && !Index) || (SingleLayer && !ScalarView && Thread >= 2)
                  ? 0
                  : Texel[C] + (Volume ? (C < Components ? ExtraValue
                                          : C == 3       ? 1
                                                         : 0)
                                       : 0);
        if (Components < 4)
          Expected[1 + Thread * 8 + 3] =
              Null && !Index ? 0 : (Floating ? 512 : 2) + (Volume ? 1 : 0);
      } else if (Cube && !FloatSamples) {
        UINT FirstFace =
            (CubeArray ? 6 + (Thread / 4) * 6 : 0) + 2 * (Thread % 3);
        UINT CubeBase = Index * 1000 + 100 + FirstFace * 40 + (Thread & 3);
        for (UINT C = 0; C < 4; ++C)
          Expected[1 + Thread * 8 + C] =
              Null && !Index ? 0 : 2 * CubeBase + 40 + C * 20000;
      } else if (Comparison) {
        auto Function = ComparisonFunc ? ComparisonFunc
                        : Index        ? D3D12_COMPARISON_FUNC_GREATER
                                       : D3D12_COMPARISON_FUNC_LESS_EQUAL;
        auto Compare = [&](float Reference, float Depth) -> UINT {
          switch (Function) {
          case D3D12_COMPARISON_FUNC_NEVER:
            return 0;
          case D3D12_COMPARISON_FUNC_LESS:
            return Reference < Depth;
          case D3D12_COMPARISON_FUNC_EQUAL:
            return Reference == Depth;
          case D3D12_COMPARISON_FUNC_LESS_EQUAL:
            return Reference <= Depth;
          case D3D12_COMPARISON_FUNC_GREATER:
            return Reference > Depth;
          case D3D12_COMPARISON_FUNC_NOT_EQUAL:
            return Reference != Depth;
          case D3D12_COMPARISON_FUNC_GREATER_EQUAL:
            return Reference >= Depth;
          case D3D12_COMPARISON_FUNC_ALWAYS:
            return 1;
          }
          report("Invalid comparison oracle function", E_INVALIDARG);
          std::abort();
        };
        float Depth = static_cast<float>(Base);
        float Reference = static_cast<float>(Base - Thread) + 0.5f;
        // Linear coordinates straddle two texels with exact quarter weights.
        auto Sample = [&](float Ref) {
          return Index
                     ? 64 * Compare(Ref, Depth - 1) + 192 * Compare(Ref, Depth)
                     : 256 * Compare(Ref, Depth);
        };
        UINT First = Sample(Reference);
        UINT Second =
            256 * Compare(Reference, Index ? static_cast<float>(Base - Thread)
                                     : StaticSampling ? 0.0f
                                                      : 2.0f);
        std::array<UINT, 4> Values{First, Second, Sample(Depth),
                                   First + Second};
        for (UINT C = 0; C < 4; ++C)
          Expected[1 + Thread * 8 + C] = Null && !Index ? 0 : Values[C];
      } else if (FloatSamples) {
        constexpr std::array<double, 4> Border{2, 3, 5, 7};
        UINT MirrorBase = Base - Thread, MirrorRow = 0;
        if (MirrorSampling && Volume) {
          // Negative W selects depth2 for MIRROR and depth3 for MIRROR_ONCE.
          MirrorBase += ((Index ? 3 : 2) - Slice) * 40;
        }
        if (MirrorSampling && !OneDimension && !Cube) {
          MirrorRow = !Index && Thread == 2 ? 0 : 1;
        }
        for (UINT C = 0; C < 4; ++C) {
          UINT Channel = !Sampling && !Index ? (C == 0 ? 2u : 0u) : C;
          auto DecodeColor = [SRGB, Channel](double Encoded) {
            if (!SRGB || Channel == 3)
              return Encoded;
            return Encoded <= 0.04045
                       ? Encoded / 12.92
                       : std::pow((Encoded + 0.055) / 1.055, 2.4);
          };
          auto Decode = [&](UINT Texel, UINT Row = 0) {
            if (Compressed) {
              UINT Offset = Texel - (Index * 1000 + 100);
              UINT PhysicalSlice = Offset / 40, X = Offset % 40;
              UINT Case = Index + 1 + PhysicalSlice;
              if (BC6 || BC7) {
                if (Channel >= Components)
                  return Channel == 3 ? 1.0 : 0.0;
                const auto &Fixture = BC67Fixture(Case);
                UINT Bits = (Row ? Fixture.SecondRow
                                 : Fixture.FirstRow)[X & 3][Channel];
                if (BC6) {
                  UINT Exponent = (Bits >> 10) & 31;
                  double Value = std::ldexp(
                      Exponent ? 1024.0 + (Bits & 1023) : double(Bits & 1023),
                      Exponent ? INT(Exponent) - 25 : -24);
                  return Bits & 0x8000 ? -Value : Value;
                }
                return DecodeColor(Bits / 255.0);
              }
              if (BC4 || BC5) {
                if (Channel >= Components)
                  return Channel == 3 ? 1.0 : 0.0;
                Case += Channel;
                bool Clamp = BC45Signed && Case % 3 == 0;
                if (Clamp)
                  return -1.0;
                bool Seven = (Case & 1) == 0;
                const UINT Codes[] = {2, 3, 6, 7};
                UINT Code = Codes[(X + (MirrorSampling ? Row : 0)) & 3];
                if (!Seven && Code >= 6)
                  return Code == 7 ? 1.0 : (BC45Signed ? -1.0 : 0.0);
                double Low = BC45Signed ? -100 : 50;
                double High = BC45Signed ? 100 : 200;
                double First = Seven ? High : Low;
                double Second = Seven ? Low : High;
                UINT Steps = Seven ? 7 : 5;
                double Value =
                    ((Steps + 1 - Code) * First + (Code - 1) * Second) / Steps;
                double Scaled = Value * (BC45Signed ? 32767.0 / 127.0 : 257.0);
                return std::trunc(Scaled) / (BC45Signed ? 32767.0 : 65535.0);
              }
              bool High = Case & 1;
              bool Equal = BC1 && Case % 3 == 0;
              bool Four = BC1 && !Equal && !High;
              UINT Code = Row & 1 ? (X & 1 ? 3 : 2) : (X + 2) & 3;
              if (Channel == 3)
                return BC1   ? (Code == 3 && !Four ? 0.0 : 1.0)
                       : BC2 ? (Row & 1 ? (X & 1 ? 15.0 : 10.0)
                                        : (X & 1 ? 5.0 : 1.0)) /
                                   15
                             : (High ? (X & 1 ? 3.0 : 2.0)
                                     : (X & 1 ? 36.0 : 73.0)) /
                                   255;
              const UINT LowEndpoint[] = {0, 16, 8};
              const UINT HighEndpoint[] = {123, 125, 123};
              UINT Low = High ? HighEndpoint[Channel] : LowEndpoint[Channel];
              UINT First = Four ? 255 : Low;
              UINT Second = Four || Equal ? Low : 255;
              UINT Value =
                  Code == 0      ? First
                  : Code == 1    ? Second
                  : BC1 && !Four ? (Code == 2 ? (First + Second) / 2 : 0)
                  : Code == 2
                      ? static_cast<UINT>(
                            First +
                            std::floor((static_cast<double>(Second) - First) *
                                       85 / 256))
                      : static_cast<UINT>(
                            Second +
                            std::floor((static_cast<double>(First) - Second) *
                                       85 / 256));
              return DecodeColor(Value / 255.0);
            }
            if (Channel >= Components)
              return Channel == 3 ? 1.0 : 0.0;
            if (Normalized) {
              double Encoded =
                  ((Texel + Row * 10 + Channel * 10000) & NormalizedMaximum) /
                  double(NormalizedMaximum);
              return DecodeColor(Encoded);
            }
            if (Half) {
              UINT Offset = Texel - (Index * 1000 + 100);
              UINT PhysicalSlice = Offset / 40, X = Offset % 40;
              UINT Bits = 0x3000 + Index * 0x400 + 0x40 + PhysicalSlice * 0x10 +
                          Row * 8 + X + Channel * 0x100;
              return std::ldexp(1024.0 + (Bits & 1023),
                                INT((Bits >> 10) & 31) - 25);
            }
            return double(Texel + Row * 10 + Channel * 10000);
          };
          if (CubeSeams) {
            double Sample = cubeSeamValue(
                Thread, CubeArray, [&](UINT Face, UINT X, UINT Y) {
                  return Decode(Index * 1000 + 100 + Face * 40 + X, Y);
                });
            float Value = static_cast<float>(Null && !Index ? 0 : Sample);
            std::memcpy(&Expected[1 + Thread * 8 + C], &Value, sizeof(Value));
            continue;
          }
          if (MipSampling) {
            constexpr double Lods[] = {-1, -0.25, 0, 0.5, 0.75, 2};
            double Lod = std::clamp(Lods[Thread / 2] + 0.25,
                                    ClampedMipSampling ? 0.25 : 0.0,
                                    ClampedMipSampling ? 0.75 : 1.0);
            UINT Filter = mipSamplerFilter(MipPattern, Index);
            bool Linear = (Filter >> (Lod <= 0 ? 2 : 4)) & 1;
            double Fine = Linear ? 18.5 : 24;
            double Coarse = 100 + (Linear ? 6.5 : 12);
            UINT Layer = ScalarView ? 0 : 1 + ((Thread / 2) & 1);
            double Common = Index * 1000 + Layer * 40 + C * 10000;
            double Sample = (Filter & 1) ? Fine + (Coarse - Fine) * Lod
                            : Lod < 0.5  ? Fine
                                         : Coarse;
            float Value =
                static_cast<float>(Null && !Index ? 0 : 2 * (Common + Sample));
            std::memcpy(&Expected[1 + Thread * 8 + C], &Value, sizeof(Value));
            continue;
          }
          double LinearBorder =
              StaticSampling ? (C == 3 ? 1.0 : 0.0) : Border[C] / 8;
          if (C >= Components)
            LinearBorder = C == 3 ? 1.0 : 0.0;
          else if (Narrow == DXGI_FORMAT_R8G8B8A8_UNORM)
            LinearBorder = std::nearbyint(LinearBorder * 255) / 255;
          else if ((Half || Compressed) && !StaticSampling) {
            constexpr std::array<float, 4> HalfBorder{0.1f, 0.3f, 0.7f, 0.9f};
            LinearBorder = HalfBorder[C];
          }
          // Mip0 averages X=3.5 in rows0/1, or Y=1.5 in columns0/1.
          float Value = static_cast<float>(
              Null && !Index ? 0
              : !Sampling
                  ? (!Index && C >= 2 ? (C == 2 ? 1.0 : 0.0) : Decode(Base))
              : AnisotropicSampling
                  ? 2 * Decode(Base - Thread - 100) + (Thread < 4 ? 17 : 31)
              : Cube ? Decode(Base) + Decode(Base + 40)
              : MirrorSampling
                  ? Index ? 0.25 * Decode(Base - 1) + 0.75 * Decode(Base) +
                                Decode(MirrorBase + 3, MirrorRow)
                          : Decode(Base) + Decode(MirrorBase + 2, MirrorRow)
              : Index ? 0.25 * Decode(Base - 1) + 0.75 * Decode(Base) +
                            Decode(Base - Thread)
                      : Decode(Base) + LinearBorder);
          if (!Sampling && !(Null && !Index) && C == 3 && Components < 4)
            Value += 1;
          std::memcpy(&Expected[1 + Thread * 8 + C], &Value, sizeof(Value));
        }
      } else if (Sampling) {
        constexpr std::array<UINT, 4> Border{2, 3, 5, 7};
        for (UINT C = 0; C < 4; ++C)
          Expected[1 + Thread * 8 + C] =
              Null && !Index ? 0
              : Index ? 2 * (Base - Thread) + Thread - 1 + C * 20000
                      : Base + C * 10000 +
                            (StaticSampling ? (C == 3 ? 1 : 0) : Border[C]);
      } else
        for (UINT C = 0; C < 4; ++C) {
          UINT Channel = !Index ? (C == 0 ? 2u : 0u) : C;
          UINT Value = Channel >= Components ? (Channel == 3 ? 1u : 0u)
                                             : Base + Channel * 10000;
          if (Channel < Components) {
            if (Signed)
              Value += 0xffff8000u;
            if (ComponentBytes < 4) {
              UINT Bits = ComponentBytes * 8;
              UINT Mask = (1u << Bits) - 1;
              Value &= Mask;
              if (Signed && (Value & (1u << (Bits - 1))))
                Value |= ~Mask;
            }
          }
          if (!Index && C >= 2)
            Value = C == 2 ? 1 : 0;
          if (C == 3 && Components < 4)
            ++Value;
          Expected[1 + Thread * 8 + C] =
              (Null && !Index) || (SingleLayer && !ScalarView && Thread >= 2)
                  ? 0
                  : Value;
        }
      for (UINT C = 0; C < 4; ++C)
        Expected[5 + Thread * 8 + C] =
            C == 0   ? (AnisotropicSampling || MipSampling ? 8 : 4)
            : C == 1 ? (AnisotropicSampling ? 4
                        : MipSampling       ? 4
                        : Cube              ? 4
                        : OneDimension      ? 1
                                            : 2)
            : C == 2 ? (Volume                              ? 4
                        : CubeArray                         ? 2
                        : Cube || SingleLayer || ScalarView ? 1
                                                            : 2)
                     : (AnisotropicSampling || MipSampling ? 2 : 1);
    }
    // Check float tolerances separately; byte comparison still covers guards.
    bool SamplesValid = true;
    if (FloatSamples && Memory)
      for (UINT Thread = 0; Thread < Threads; ++Thread)
        for (UINT C = 0; C < 4; ++C) {
          UINT Word = 1 + Thread * 8 + C;
          float Actual, Wanted;
          const auto *ActualBytes = static_cast<const unsigned char *>(Memory) +
                                    OutputOffset + Word * sizeof(UINT);
          std::memcpy(&Actual, ActualBytes, sizeof(Actual));
          std::memcpy(&Wanted, &Expected[Word], sizeof(Wanted));
          double Tolerance = 0.000001;
          if (AnisotropicSampling && !(Null && (Thread & 1) == 0)) {
            // Two affine samples, with slopes1/10 and 8-bit subtexel precision.
            Tolerance = 2.0 * (1.0 + 10.0) / 256.0;
          }
          bool Corner = CubeSeams && (Thread & 1) && Thread / 4 >= 12;
          // D3D11.3 7.18.16.2 permits format-precision fixed-point filtering.
          // Keep the owned implementation on the stricter float oracle.
          if (ReferenceRuntime && Corner && Normalized && !SRGB &&
              C < Components)
            Tolerance = 1.0 / NormalizedMaximum;
          // Three-face corner averages can round at intermediate float steps.
          if (BC6 || Corner) {
            float Magnitude = std::abs(Wanted);
            float ULP = std::nextafter(Magnitude,
                                       std::numeric_limits<float>::infinity()) -
                        Magnitude;
            Tolerance = std::max(Tolerance, 2.0 * ULP);
          }
          if (!std::isfinite(Actual) || std::abs(Actual - Wanted) > Tolerance) {
            std::printf("Floating sampler replay %u word %u: actual=%.9g "
                        "expected=%.9g\n",
                        Repeat, Word, Actual, Wanted);
            SamplesValid = false;
          }
          std::memcpy(&Expected[Word], ActualBytes, sizeof(UINT));
        }
    std::memcpy(ExpectedReadback.data() + OutputOffset, Expected.data(), Bytes);
    bool Valid =
        SamplesValid && Memory &&
        std::memcmp(Memory, ExpectedReadback.data(), ReadbackBytes) == 0;
    if (!Valid && Memory) {
      const auto *Actual = reinterpret_cast<const UINT *>(
          static_cast<const unsigned char *>(Memory) + OutputOffset);
      for (UINT I = 0; I < Words; ++I)
        if (Actual[I] != Expected[I])
          std::printf("Texture-view replay %u word %u: actual=%u expected=%u\n",
                      Repeat, I, Actual[I], Expected[I]);
      if (CheckTextureStorage) {
        const auto *ActualBytes = static_cast<const unsigned char *>(Memory);
        for (UINT I = 0; I < UploadBytes; ++I)
          if (ActualBytes[I] != ExpectedReadback[I]) {
            std::printf(
                "Texture UAV replay %u byte %u: actual=%u expected=%u\n",
                Repeat, I, ActualBytes[I], ExpectedReadback[I]);
            break;
          }
      }
    }
    Readback->Unmap(0, &NoRead);
    if (!Valid)
      return report("Texture-view data/dimensions/nulls or guards mismatch",
                    E_FAIL);
  }
  Result = Upload->Map(0, &UploadRange, &Memory);
  if (FAILED(Result))
    return report("Map texture-view source check", Result);
  bool Valid = Memory && std::memcmp(Memory, Data.data(), UploadBytes) == 0;
  Upload->Unmap(0, &NoRead);
  if (!Valid)
    return report("Texture-view execution changed upload storage", E_FAIL);
  std::printf("Live texture views, dimensions, guards and "
              "lifetime PASS (ordered=%u single-layer=%u sampling=%u static=%u "
              "uav=%u atomics=%u)\n",
              Ordered, SingleLayer, Sampling, StaticSampling, TextureUAV,
              Atomics);
  return S_OK;
}

constexpr UINT FarCounterIndex = 299;

HRESULT exerciseBufferCommands(
    ID3D12Device *Device, const D3D12_SHADER_BYTECODE *DXIL = nullptr,
    bool Ordered = false, bool Indirect = false, bool CBV = false,
    bool Inline = false, bool Tables = false, bool Views = false,
    bool Structured = false, bool Arrays = false,
    DXGI_FORMAT Typed = DXGI_FORMAT_UNKNOWN, bool Predication = false,
    BufferCounterOperation CounterOperation = BufferCounterOperation::None,
    bool MappedTyped = false, bool TypedUAV = false, bool Visibility = false,
    bool UnboundedCounters = false, bool Reference = false) {
  bool Append = CounterOperation == BufferCounterOperation::Append;
  bool Consume = CounterOperation == BufferCounterOperation::Consume;
  int CounterDelta =
      CounterOperation == BufferCounterOperation::None                   ? 0
      : CounterOperation == BufferCounterOperation::Decrement || Consume ? -1
                                                                         : 1;
  bool ConstantBindings = CBV || Inline;
  UINT Components = 1;
  bool Normalized =
      Typed == DXGI_FORMAT_R8_UNORM || Typed == DXGI_FORMAT_R8G8B8A8_UNORM;
  bool Floating =
      Typed == DXGI_FORMAT_R32_FLOAT || Typed == DXGI_FORMAT_R32G32_FLOAT ||
      Typed == DXGI_FORMAT_R32G32B32A32_FLOAT ||
      Typed == DXGI_FORMAT_R16_FLOAT || Typed == DXGI_FORMAT_R16G16_FLOAT ||
      Typed == DXGI_FORMAT_R16G16B16A16_FLOAT || Normalized;
  bool Signed =
      Typed == DXGI_FORMAT_R8G8_SINT || Typed == DXGI_FORMAT_R16G16_SINT ||
      Typed == DXGI_FORMAT_R32_SINT || Typed == DXGI_FORMAT_R32G32_SINT ||
      Typed == DXGI_FORMAT_R32G32B32A32_SINT || Typed == DXGI_FORMAT_R8_SINT ||
      Typed == DXGI_FORMAT_R16_SINT || Typed == DXGI_FORMAT_R8G8B8A8_SINT ||
      Typed == DXGI_FORMAT_R16G16B16A16_SINT;
  if (Typed == DXGI_FORMAT_R32G32_FLOAT || Typed == DXGI_FORMAT_R32G32_UINT ||
      Typed == DXGI_FORMAT_R32G32_SINT || Typed == DXGI_FORMAT_R8G8_UINT ||
      Typed == DXGI_FORMAT_R8G8_SINT || Typed == DXGI_FORMAT_R16G16_UINT ||
      Typed == DXGI_FORMAT_R16G16_SINT || Typed == DXGI_FORMAT_R16G16_FLOAT)
    Components = 2;
  if (Typed == DXGI_FORMAT_R32G32B32A32_FLOAT ||
      Typed == DXGI_FORMAT_R32G32B32A32_UINT ||
      Typed == DXGI_FORMAT_R32G32B32A32_SINT ||
      Typed == DXGI_FORMAT_R8G8B8A8_UNORM ||
      Typed == DXGI_FORMAT_R8G8B8A8_UINT ||
      Typed == DXGI_FORMAT_R8G8B8A8_SINT ||
      Typed == DXGI_FORMAT_R16G16B16A16_FLOAT ||
      Typed == DXGI_FORMAT_R16G16B16A16_UINT ||
      Typed == DXGI_FORMAT_R16G16B16A16_SINT)
    Components = 4;
  UINT ComponentBytes = 4;
  if (Typed == DXGI_FORMAT_R8_UNORM || Typed == DXGI_FORMAT_R8_UINT ||
      Typed == DXGI_FORMAT_R8G8_UINT || Typed == DXGI_FORMAT_R8G8_SINT ||
      Typed == DXGI_FORMAT_R8_SINT || Typed == DXGI_FORMAT_R8G8B8A8_UNORM ||
      Typed == DXGI_FORMAT_R8G8B8A8_UINT || Typed == DXGI_FORMAT_R8G8B8A8_SINT)
    ComponentBytes = 1;
  if (Typed == DXGI_FORMAT_R16_FLOAT || Typed == DXGI_FORMAT_R16_UINT ||
      Typed == DXGI_FORMAT_R16G16_UINT || Typed == DXGI_FORMAT_R16G16_SINT ||
      Typed == DXGI_FORMAT_R16G16_FLOAT || Typed == DXGI_FORMAT_R16_SINT ||
      Typed == DXGI_FORMAT_R16G16B16A16_FLOAT ||
      Typed == DXGI_FORMAT_R16G16B16A16_UINT ||
      Typed == DXGI_FORMAT_R16G16B16A16_SINT)
    ComponentBytes = 2;
  bool Packed = ComponentBytes != 4;
  bool SeparateInput = Packed || TypedUAV;
  if (TypedUAV) {
    D3D12_FEATURE_DATA_D3D12_OPTIONS Options{};
    HRESULT Status =
        report("Check additional typed UAV formats",
               Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS,
                                           &Options, sizeof(Options)));
    if (FAILED(Status))
      return Status;
    if (!Options.TypedUAVLoadAdditionalFormats)
      return report("Missing complete additional typed UAV format set", E_FAIL);
  }
  constexpr char Source[] =
      "RWByteAddressBuffer output : register(u3);\n"
      "groupshared uint sharedValues[30];\n"
      "[numthreads(5,3,2)] void main(uint3 id : SV_DispatchThreadID,\n"
      "uint3 local : SV_GroupThreadID) {\n"
      "uint index = id.x + 15 * (id.y + 6 * id.z);\n"
      "uint slot = local.x + 5 * (local.y + 3 * local.z);\n"
      "sharedValues[slot] = index;\n"
      "GroupMemoryBarrierWithGroupSync();\n"
      "uint peer = sharedValues[slot == 29 ? 0 : slot + 1];\n"
      "output.Store(index * 4, output.Load(index * 4) + peer + 23);\n"
      "}\n";
  constexpr char CBVSource[] =
      "#ifdef TYPED_VIEWS\n"
      "#ifdef TYPED_UNORM\n"
      "#define TYPED_INPUT(v) uint((v) * 255.0f + 0.5f)\n"
      "#elif defined(TYPED_HALF)\n"
      "#define TYPED_INPUT(v) uint((v) * 2.0f)\n"
      "#else\n"
      "#define TYPED_INPUT(v) uint(v)\n"
      "#endif\n"
      "#ifdef DESCRIPTOR_ARRAYS\n"
      "RWBuffer<TYPED_OUTPUT_SCALAR> output[2] : register(u3);\n"
      "Buffer<TYPED_SCALAR> input[2] : register(t3);\n"
      "#else\n"
      "RWBuffer<TYPED_OUTPUT_SCALAR> output : register(u3);\n"
      "Buffer<TYPED_SCALAR> input : register(t3);\n"
      "#endif\n"
      "#elif defined(STRUCTURED_VIEWS)\n"
      "#ifdef DESCRIPTOR_ARRAYS\n"
      "#ifdef FAR_COUNTER_INDEX\n"
      "#define COUNTER_INDEX NonUniformResourceIndex(index % 2 ? "
      "FAR_COUNTER_INDEX : 0)\n"
      "#define SECOND_COUNTER FAR_COUNTER_INDEX\n"
      "#else\n"
      "#define SECOND_COUNTER 1\n"
      "#endif\n"
      "#ifdef APPEND_VIEWS\n"
      "#ifdef FAR_COUNTER_INDEX\n"
      "AppendStructuredBuffer<uint> output[] : register(u3);\n"
      "#else\n"
      "AppendStructuredBuffer<uint> output[2] : register(u3);\n"
      "#endif\n"
      "#elif defined(FAR_COUNTER_INDEX) && !defined(CONSUME_VIEWS)\n"
      "RWStructuredBuffer<uint> output[] : register(u3);\n"
      "#else\n"
      "RWStructuredBuffer<uint> output[2] : register(u3);\n"
      "#endif\n"
      "#ifdef CONSUME_VIEWS\n"
      "#ifdef FAR_COUNTER_INDEX\n"
      "ConsumeStructuredBuffer<uint> counterInput[] : register(u7);\n"
      "#else\n"
      "ConsumeStructuredBuffer<uint> counterInput[2] : register(u7);\n"
      "#endif\n"
      "#endif\n"
      "#else\n"
      "RWStructuredBuffer<uint> output : register(u3);\n"
      "#endif\n"
      "#ifdef DESCRIPTOR_ARRAYS\n"
      "StructuredBuffer<uint2> input[2] : register(t3);\n"
      "#else\n"
      "StructuredBuffer<uint2> input : register(t3);\n"
      "#endif\n"
      "#else\n"
      "#ifdef DESCRIPTOR_ARRAYS\n"
      "RWByteAddressBuffer output[2] : register(u3);\n"
      "#else\n"
      "RWByteAddressBuffer output : register(u3);\n"
      "#endif\n"
      "#ifdef BUFFER_VIEWS\n"
      "#ifdef DESCRIPTOR_ARRAYS\n"
      "ByteAddressBuffer input[2] : register(t3);\n"
      "#else\n"
      "ByteAddressBuffer input : register(t3);\n"
      "#endif\n"
      "#endif\n"
      "#endif\n"
      "#ifdef DESCRIPTOR_ARRAYS\n"
      "struct ConstantsType { uint values[2]; };\n"
      "ConstantBuffer<ConstantsType> A[2] : register(b3);\n"
      "ConstantBuffer<ConstantsType> B[2] : register(b3, space7);\n"
      "#if defined(FAR_COUNTER_INDEX) && !defined(CONSUME_VIEWS)\n"
      "#define OUTPUT output[COUNTER_INDEX]\n"
      "#else\n"
      "#define OUTPUT output[NonUniformResourceIndex(index % 2)]\n"
      "#endif\n"
      "#else\n"
      "#define OUTPUT output\n"
      "#ifdef INLINE_CONSTANTS\n"
      "cbuffer A : register(b3) { uint4 firstA; uint lastA; };\n"
      "cbuffer B : register(b3, space7) { uint4 firstB; uint lastB; };\n"
      "#else\n"
      "cbuffer A : register(b3) { uint valuesA[2]; };\n"
      "cbuffer B : register(b3, space7) { uint valuesB[2]; };\n"
      "#endif\n"
      "#endif\n"
      "groupshared uint sharedValues[30];\n"
      "[numthreads(5,3,2)] void main(uint3 id : SV_DispatchThreadID,\n"
      "uint3 local : SV_GroupThreadID) {\n"
      "uint index = id.x + 15 * (id.y + 6 * id.z);\n"
      "uint slot = local.x + 5 * (local.y + 3 * local.z);\n"
      "sharedValues[slot] = index;\n"
      "GroupMemoryBarrierWithGroupSync();\n"
      "uint peer = sharedValues[slot == 29 ? 0 : slot + 1];\n"
      "#ifdef DESCRIPTOR_ARRAYS\n"
      "uint bias = A[NonUniformResourceIndex(index % 2)].values[id.x % 2] + "
      "B[NonUniformResourceIndex(index % 2)].values[id.x % 2];\n"
      "#else\n"
      "#ifdef INLINE_CONSTANTS\n"
      "uint bias = id.x % 2 ? lastA + lastB : firstA.x + firstB.x;\n"
      "#else\n"
      "uint bias = valuesA[id.x % 2] + valuesB[id.x % 2];\n"
      "#endif\n"
      "#endif\n"
      "#ifdef PACKED_VIEWS\n"
      "if (A[NonUniformResourceIndex(index % 2)].values[0] < "
      "17 + (index % 2) * 11) {\n"
      "uint viewElements;\n"
      "input[NonUniformResourceIndex(index % 2)].GetDimensions(viewElements);\n"
      "bias += viewElements;\n"
      "}\n"
      "#endif\n"
      "#ifdef COUNTER_VIEWS\n"
      "#if defined(FAR_COUNTER_INDEX) && !defined(REFERENCE_COUNTER)\n"
      "#ifdef APPEND_VIEWS\n"
      "output[COUNTER_INDEX].Append(index);\n"
      "#elif defined(CONSUME_VIEWS)\n"
      "OUTPUT[index] = counterInput[COUNTER_INDEX].Consume();\n"
      "#else\n"
      "output[COUNTER_INDEX][index] = "
      "output[COUNTER_INDEX].COUNTER_OPERATION();\n"
      "#endif\n"
      "#else\n"
      "#ifdef APPEND_VIEWS\n"
      "if (index % 2) output[SECOND_COUNTER].Append(index);\n"
      "else output[0].Append(index);\n"
      "#elif defined(CONSUME_VIEWS)\n"
      "if (index % 2) OUTPUT[index] = counterInput[SECOND_COUNTER].Consume();\n"
      "else OUTPUT[index] = counterInput[0].Consume();\n"
      "#else\n"
      "if (index % 2)\n"
      "  OUTPUT[index] = output[SECOND_COUNTER].COUNTER_OPERATION();\n"
      "else\n"
      "  OUTPUT[index] = output[0].COUNTER_OPERATION();\n"
      "#endif\n"
      "#endif\n"
      "#elif defined(TYPED_UAV_VIEWS)\n"
      "OUTPUT[index] = OUTPUT[index] + "
      "input[NonUniformResourceIndex(index % 2)][index] + "
      "output[NonUniformResourceIndex(1 - index % 2)][index];\n"
      "#elif defined(TYPED_VIEWS)\n"
      "#ifdef TYPED_VECTOR\n"
      "uint value = uint(OUTPUT[index]) + peer + bias + "
      "TYPED_INPUT(input[NonUniformResourceIndex(index % 2)][index].y);\n"
      "OUTPUT[index] = value;\n"
      "#else\n"
      "#ifdef DESCRIPTOR_ARRAYS\n"
      "OUTPUT[index] = uint(OUTPUT[index]) + peer + bias + "
      "TYPED_INPUT(input[NonUniformResourceIndex(index % 2)][index]);\n"
      "#else\n"
      "OUTPUT[index] = uint(OUTPUT[index]) + peer + bias + "
      "TYPED_INPUT(input[index]);\n"
      "#endif\n"
      "#endif\n"
      "#elif defined(STRUCTURED_VIEWS)\n"
      "#ifdef DESCRIPTOR_ARRAYS\n"
      "OUTPUT[index] = OUTPUT[index] + peer + bias + "
      "input[NonUniformResourceIndex(index % 2)][index].y;\n"
      "#else\n"
      "OUTPUT[index] = OUTPUT[index] + peer + bias + input[index].y;\n"
      "#endif\n"
      "#else\n"
      "#ifdef BUFFER_VIEWS\n"
      "#ifdef DESCRIPTOR_ARRAYS\n"
      "bias += input[NonUniformResourceIndex(index % 2)].Load(index * 4);\n"
      "#else\n"
      "bias += input.Load(index * 4);\n"
      "#endif\n"
      "#endif\n"
      "OUTPUT.Store(index * 4, OUTPUT.Load(index * 4) + peer + bias);\n"
      "#endif\n"
      "}\n";
  std::array<D3D12_ROOT_PARAMETER, 6> Parameters{};
  for (UINT I = 0; I < Parameters.size(); ++I) {
    Parameters[I].ParameterType =
        !I       ? D3D12_ROOT_PARAMETER_TYPE_UAV
        : Inline ? D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS
                 : D3D12_ROOT_PARAMETER_TYPE_CBV;
    if (I && Inline) {
      Parameters[I].Constants.ShaderRegister = I == 3 ? 9 : 3;
      Parameters[I].Constants.RegisterSpace = I == 2 ? 7 : 0;
      Parameters[I].Constants.Num32BitValues = I == 3 ? 1 : 5;
    } else {
      Parameters[I].Descriptor.ShaderRegister = I == 3 ? 9 : 3;
      Parameters[I].Descriptor.RegisterSpace = I == 2 ? 7 : 0;
    }
    Parameters[I].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }
  if (Visibility)
    for (UINT I = 4; I < 6; ++I) {
      Parameters[I].Constants.ShaderRegister = 99;
      Parameters[I].Constants.RegisterSpace = 999;
      Parameters[I].Constants.Num32BitValues = 1;
      Parameters[I].ShaderVisibility = I == 4 ? D3D12_SHADER_VISIBILITY_VERTEX
                                              : D3D12_SHADER_VISIBILITY_PIXEL;
    }
  D3D12_DESCRIPTOR_RANGE Ranges[2]{};
  D3D12_DESCRIPTOR_RANGE ViewRanges[3]{};
  if (Views) {
    ViewRanges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ViewRanges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ViewRanges[2].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    for (auto &Range : ViewRanges) {
      Range.NumDescriptors = 1;
      Range.BaseShaderRegister = 3;
      Range.OffsetInDescriptorsFromTableStart =
          D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    }
    if (Arrays)
      for (auto &Range : ViewRanges)
        Range.NumDescriptors = 2;
    ViewRanges[2].BaseShaderRegister = 7;
    if (UnboundedCounters)
      ViewRanges[Consume ? 2 : 1].NumDescriptors = UINT_MAX;
    Parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    Parameters[0].DescriptorTable.NumDescriptorRanges = Consume ? 3 : 2;
    Parameters[0].DescriptorTable.pDescriptorRanges = ViewRanges;
  }
  if (Tables) {
    for (UINT I = 0; I < 2; ++I) {
      Ranges[I].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
      Ranges[I].NumDescriptors = Arrays ? 2 : 1;
      Ranges[I].BaseShaderRegister = 3;
      Ranges[I].RegisterSpace = I ? 7 : 0;
      Ranges[I].OffsetInDescriptorsFromTableStart = I ? 3 : 1;
    }
    Parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    Parameters[1].DescriptorTable.NumDescriptorRanges = 2;
    Parameters[1].DescriptorTable.pDescriptorRanges = Ranges;
    Parameters[2].Descriptor.ShaderRegister = 10;
  }
  D3D12_ROOT_SIGNATURE_DESC RootDesc{};
  RootDesc.NumParameters = Visibility ? 6 : ConstantBindings ? 4 : 1;
  RootDesc.pParameters = Parameters.data();
  ComPtr<ID3D12RootSignature> Root;
  ComPtr<ID3D12PipelineState> Pipeline;
  std::vector<D3D_SHADER_MACRO> Defines;
  std::string FarCounter = std::to_string(FarCounterIndex);
  if (UnboundedCounters) {
    Defines.push_back({"FAR_COUNTER_INDEX", FarCounter.c_str()});
    if (Reference)
      Defines.push_back({"REFERENCE_COUNTER", "1"});
  }
  if (Inline)
    Defines.push_back({"INLINE_CONSTANTS", "1"});
  if (Views)
    Defines.push_back({"BUFFER_VIEWS", "1"});
  if (Structured)
    Defines.push_back({"STRUCTURED_VIEWS", "1"});
  if (Arrays)
    Defines.push_back({"DESCRIPTOR_ARRAYS", "1"});
  if (CounterDelta) {
    Defines.push_back({"COUNTER_VIEWS", "1"});
    Defines.push_back({"COUNTER_OPERATION", CounterDelta > 0
                                                ? "IncrementCounter"
                                                : "DecrementCounter"});
    if (Append)
      Defines.push_back({"APPEND_VIEWS", "1"});
    if (Consume)
      Defines.push_back({"CONSUME_VIEWS", "1"});
  }
  const char *OutputType = Floating ? "float" : Signed ? "int" : "uint";
  std::string TypedName = OutputType;
  if (Components > 1)
    TypedName += std::to_string(Components);
  if (Typed != DXGI_FORMAT_UNKNOWN) {
    Defines.push_back({"TYPED_VIEWS", "1"});
    Defines.push_back({"TYPED_SCALAR", TypedName.c_str()});
    Defines.push_back(
        {"TYPED_OUTPUT_SCALAR", TypedUAV ? TypedName.c_str() : OutputType});
    if (TypedUAV)
      Defines.push_back({"TYPED_UAV_VIEWS", "1"});
    if (Components > 1)
      Defines.push_back({"TYPED_VECTOR", "1"});
    if (Normalized)
      Defines.push_back({"TYPED_UNORM", "1"});
    if (Packed && Floating && !Normalized)
      Defines.push_back({"TYPED_HALF", "1"});
    if (Packed)
      Defines.push_back({"PACKED_VIEWS", "1"});
    D3D12_FEATURE_DATA_FORMAT_SUPPORT Support{Typed};
    HRESULT Status =
        report("Check typed buffer format",
               Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,
                                           &Support, sizeof(Support)));
    if (FAILED(Status))
      return Status;
    if (!(Support.Support1 & D3D12_FORMAT_SUPPORT1_BUFFER))
      return report("Missing typed SRV buffer format support", E_FAIL);
    Support = {TypedUAV   ? Typed
               : Floating ? DXGI_FORMAT_R32_FLOAT
               : Signed   ? DXGI_FORMAT_R32_SINT
                          : DXGI_FORMAT_R32_UINT};
    Status = report("Check scalar output buffer format",
                    Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,
                                                &Support, sizeof(Support)));
    if (FAILED(Status))
      return Status;
    if (!(Support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) ||
        !(Support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE))
      return report("Missing typed buffer load/store support", E_FAIL);
  }
  Defines.push_back({nullptr, nullptr});
  HRESULT Result = createComputePipeline(
      Device, ConstantBindings ? CBVSource : Source,
      ConstantBindings ? sizeof(CBVSource) - 1 : sizeof(Source) - 1, RootDesc,
      Root, Pipeline, DXIL, ConstantBindings ? "cs_5_1" : "cs_5_0",
      Inline || Views ? Defines.data() : nullptr,
      UnboundedCounters ? D3DCOMPILE_ENABLE_UNBOUNDED_DESCRIPTOR_TABLES : 0);
  if (FAILED(Result))
    return Result;
  constexpr UINT Threads = 180, Words = Threads + 16;
  const UINT Bytes =
      Words * (TypedUAV ? Components * ComponentBytes : sizeof(UINT));
  auto InitialCounter = [Append, Consume, Threads](UINT Repeat, UINT Element) {
    return Append    ? 0u
           : Consume ? Threads / 2
                     : 500 + Repeat * 100 + Element * 200;
  };
  D3D12_HEAP_PROPERTIES Heap{};
  Heap.CreationNodeMask = Heap.VisibleNodeMask = 1;
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  UINT UploadBytes = SeparateInput ? Bytes + Words * Components * ComponentBytes
                     : Structured  ? 2 * Bytes
                                   : Components * Bytes;
  Desc.Width = UploadBytes;
  Desc.Height = Desc.DepthOrArraySize = Desc.MipLevels = 1;
  Desc.SampleDesc.Count = 1;
  Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ComPtr<ID3D12Resource> Upload, Output, Readback;
  Heap.Type = D3D12_HEAP_TYPE_UPLOAD;
  Result =
      report("Create command upload",
             Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Desc,
                                             D3D12_RESOURCE_STATE_GENERIC_READ,
                                             nullptr, IID_PPV_ARGS(&Upload)));
  if (FAILED(Result))
    return Result;
  Desc.Width = Bytes;
  Heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  Result =
      report("Create command UAV",
             Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Desc,
                                             D3D12_RESOURCE_STATE_COPY_DEST,
                                             nullptr, IID_PPV_ARGS(&Output)));
  if (FAILED(Result))
    return Result;
  Heap.Type = D3D12_HEAP_TYPE_READBACK;
  Desc.Flags = D3D12_RESOURCE_FLAG_NONE;
  Result =
      report("Create command readback",
             Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Desc,
                                             D3D12_RESOURCE_STATE_COPY_DEST,
                                             nullptr, IID_PPV_ARGS(&Readback)));
  if (FAILED(Result))
    return Result;
  constexpr UINT CounterStride = D3D12_UAV_COUNTER_PLACEMENT_ALIGNMENT;
  constexpr UINT CounterDataOffset = 2 * CounterStride;
  UINT CounterBytes = CounterDataOffset + (Consume ? Bytes : 0);
  ComPtr<ID3D12Resource> CounterUpload, Counters, CounterReadback;
  if (CounterDelta) {
    D3D12_RESOURCE_DESC CounterDesc = Desc;
    CounterDesc.Width = CounterBytes;
    Heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    Result = report("Create counter upload",
                    Device->CreateCommittedResource(
                        &Heap, D3D12_HEAP_FLAG_NONE, &CounterDesc,
                        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                        IID_PPV_ARGS(&CounterUpload)));
    if (FAILED(Result))
      return Result;
    Heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    CounterDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    Result = report("Create UAV counters",
                    Device->CreateCommittedResource(
                        &Heap, D3D12_HEAP_FLAG_NONE, &CounterDesc,
                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                        IID_PPV_ARGS(&Counters)));
    if (FAILED(Result))
      return Result;
    Heap.Type = D3D12_HEAP_TYPE_READBACK;
    CounterDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
    Result = report("Create counter readback",
                    Device->CreateCommittedResource(
                        &Heap, D3D12_HEAP_FLAG_NONE, &CounterDesc,
                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                        IID_PPV_ARGS(&CounterReadback)));
    if (FAILED(Result))
      return Result;
  }
  std::array<ComPtr<ID3D12Resource>, 2> Constants;
  if (CBV) {
    D3D12_RESOURCE_DESC ConstantDesc = Desc;
    ConstantDesc.Width = 512;
    Heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    for (auto &Constant : Constants) {
      Result = report("Create root constant buffer",
                      Device->CreateCommittedResource(
                          &Heap, D3D12_HEAP_FLAG_NONE, &ConstantDesc,
                          D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                          IID_PPV_ARGS(&Constant)));
      if (FAILED(Result))
        return Result;
    }
  }
  ComPtr<ID3D12DescriptorHeap> CPUDescriptors, GPUDescriptors;
  UINT DescriptorStride = 0;
  D3D12_CPU_DESCRIPTOR_HANDLE CPUStart{}, GPUCPUStart{};
  D3D12_GPU_DESCRIPTOR_HANDLE GPUStart{};
  const UINT CounterHeapBase = Consume ? 10 : 8;
  if (Tables) {
    D3D12_DESCRIPTOR_HEAP_DESC DescriptorDesc{};
    DescriptorDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    DescriptorDesc.NumDescriptors = Consume ? 10 : Views ? (Arrays ? 8 : 4) : 3;
    Result = report("Create CPU descriptor heap",
                    Device->CreateDescriptorHeap(
                        &DescriptorDesc, IID_PPV_ARGS(&CPUDescriptors)));
    if (FAILED(Result))
      return Result;
    DescriptorDesc.NumDescriptors = Consume ? 12
                                    : Views ? (Arrays ? 10 : 8)
                                            : 6;
    if (UnboundedCounters)
      DescriptorDesc.NumDescriptors = CounterHeapBase + FarCounterIndex + 1;
    DescriptorDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    Result = report("Create shader-visible descriptor heap",
                    Device->CreateDescriptorHeap(
                        &DescriptorDesc, IID_PPV_ARGS(&GPUDescriptors)));
    if (FAILED(Result))
      return Result;
    DescriptorStride = Device->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    CPUStart = CPUDescriptors->GetCPUDescriptorHandleForHeapStart();
    GPUCPUStart = GPUDescriptors->GetCPUDescriptorHandleForHeapStart();
    GPUStart = GPUDescriptors->GetGPUDescriptorHandleForHeapStart();
    if (!DescriptorStride || !CPUStart.ptr || !GPUCPUStart.ptr || !GPUStart.ptr)
      return report("Missing owned descriptor handles", E_FAIL);
    ID3D12Pageable *Pageables[] = {CPUDescriptors.Get(), GPUDescriptors.Get()};
    Result = report("Evict descriptor metadata", Device->Evict(2, Pageables));
    if (FAILED(Result))
      return Result;
    Result = report("Make descriptor metadata resident",
                    Device->MakeResident(2, Pageables));
    if (FAILED(Result))
      return Result;
  }
  ComPtr<ID3D12Resource> ArgumentUpload, Arguments;
  constexpr UINT ArgumentBytes = 64;
  if (Indirect || Predication) {
    D3D12_RESOURCE_DESC ArgumentDesc = Desc;
    ArgumentDesc.Width = ArgumentBytes;
    Heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    Result = report("Create indirect argument upload",
                    Device->CreateCommittedResource(
                        &Heap, D3D12_HEAP_FLAG_NONE, &ArgumentDesc,
                        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                        IID_PPV_ARGS(&ArgumentUpload)));
    if (FAILED(Result))
      return Result;
    Heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    Result = report("Create indirect arguments",
                    Device->CreateCommittedResource(
                        &Heap, D3D12_HEAP_FLAG_NONE, &ArgumentDesc,
                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                        IID_PPV_ARGS(&Arguments)));
    if (FAILED(Result))
      return Result;
  }
  void *Memory = nullptr;
  D3D12_RANGE NoRead{0, 0}, Full{0, Bytes};
  Result = report("Map command upload", Upload->Map(0, &NoRead, &Memory));
  if (FAILED(Result))
    return Result;
  if (!Memory) {
    Upload->Unmap(0, &NoRead);
    return report("Missing command upload memory", E_FAIL);
  }
  auto InitialValue = [Signed](UINT I) {
    UINT Value = I * 7 + 5;
    return Signed ? 0u - Value : Value;
  };
  auto PackedSample = [Signed, Floating, Normalized,
                       ComponentBytes](UINT Element, UINT Channel) {
    UINT Hash = Element * 997 + Channel * 331 + 17;
    if (Floating && !Normalized)
      return Hash % 8;
    if (Signed)
      return 0u - (Hash % (ComponentBytes == 1 ? 127 : 32767) + 1);
    return Hash % (ComponentBytes == 1 ? 256 : 65536);
  };
  auto EncodeSample = [Floating, ComponentBytes](unsigned char *Destination,
                                                 UINT Sample) {
    if (Floating && ComponentBytes > 1) {
      float Value = static_cast<float>(Sample) * 0.5f;
      if (ComponentBytes == 4)
        std::memcpy(Destination, &Value, sizeof(Value));
      else {
        UINT Bits;
        std::memcpy(&Bits, &Value, sizeof(Bits));
        // All generated values are zero or exactly representable normal halves.
        UINT16 Half =
            !Sample ? 0 : ((Bits >> 13) & 0x3ff) | (((Bits >> 23) - 112) << 10);
        std::memcpy(Destination, &Half, sizeof(Half));
      }
    } else
      std::memcpy(Destination, &Sample, ComponentBytes);
  };
  if (TypedUAV)
    for (UINT Element = 0; Element < Words; ++Element)
      for (UINT Channel = 0; Channel < Components; ++Channel)
        EncodeSample(static_cast<unsigned char *>(Memory) +
                         (Element * Components + Channel) * ComponentBytes,
                     PackedSample(Element, Channel));
  else
    for (UINT I = 0;
         I < Words * (Packed ? 1 : Components * (Structured ? 2 : 1)); ++I) {
      if (Floating)
        static_cast<float *>(Memory)[I] = static_cast<float>(InitialValue(I));
      else
        static_cast<UINT *>(Memory)[I] = InitialValue(I);
    }
  if (SeparateInput)
    for (UINT Element = 0; Element < Words; ++Element)
      for (UINT Channel = 0; Channel < Components; ++Channel) {
        auto *Destination = static_cast<unsigned char *>(Memory) + Bytes +
                            (Element * Components + Channel) * ComponentBytes;
        EncodeSample(Destination, PackedSample(Element, Channel));
      }
  D3D12_RANGE UploadWritten{0, UploadBytes};
  Upload->Unmap(0, &UploadWritten);
  D3D12_COMMAND_QUEUE_DESC QueueDesc{};
  QueueDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
  ComPtr<ID3D12CommandQueue> Queue;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  ComPtr<ID3D12Fence> Completion;
  Result = report("Create buffer command queue",
                  Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue)));
  if (FAILED(Result))
    return Result;
  Result = report(
      "Create buffer command allocator",
      Device->CreateCommandAllocator(QueueDesc.Type, IID_PPV_ARGS(&Allocator)));
  if (FAILED(Result))
    return Result;
  Result =
      report("Create buffer command list",
             Device->CreateCommandList(0, QueueDesc.Type, Allocator.Get(),
                                       Pipeline.Get(), IID_PPV_ARGS(&List)));
  if (FAILED(Result))
    return Result;
  Result = report(
      "Create buffer completion fence",
      Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Completion)));
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12CommandQueue> GateQueue;
  ComPtr<ID3D12Fence> Gate;
  std::vector<UINT> Previous(Bytes / sizeof(UINT), 0xcdcdcdcd);
  if (Ordered) {
    D3D12_COMMAND_QUEUE_DESC GateDesc{};
    GateDesc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
    Result =
        report("Create cross-queue signal producer",
               Device->CreateCommandQueue(&GateDesc, IID_PPV_ARGS(&GateQueue)));
    if (FAILED(Result))
      return Result;
    Result = report(
        "Create cross-queue gate",
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Gate)));
    if (FAILED(Result))
      return Result;
    Result =
        report("Initialize held readback", Readback->Map(0, &NoRead, &Memory));
    if (FAILED(Result))
      return Result;
    if (Memory)
      std::memcpy(Memory, Previous.data(), Bytes);
    Readback->Unmap(0, &Full);
    if (!Memory)
      return report("Missing held readback memory", E_FAIL);
  }
  for (UINT Repeat = 0; Repeat < 3; ++Repeat) {
    if (CounterDelta) {
      D3D12_RESOURCE_BARRIER CounterBarrier{};
      CounterBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      CounterBarrier.Transition.pResource = Counters.Get();
      CounterBarrier.Transition.Subresource =
          D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
      if (Repeat) {
        CounterBarrier.Transition.StateBefore =
            D3D12_RESOURCE_STATE_COPY_SOURCE;
        CounterBarrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        List->ResourceBarrier(1, &CounterBarrier);
      }
      List->CopyBufferRegion(Counters.Get(), 0, CounterUpload.Get(), 0,
                             CounterBytes);
      CounterBarrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
      CounterBarrier.Transition.StateAfter =
          D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
      List->ResourceBarrier(1, &CounterBarrier);
    }
    ComPtr<ID3D12CommandSignature> Signature;
    if (Indirect) {
      D3D12_INDIRECT_ARGUMENT_DESC Argument{};
      Argument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
      D3D12_COMMAND_SIGNATURE_DESC SignatureDesc{};
      SignatureDesc.ByteStride = 16;
      SignatureDesc.NumArgumentDescs = 1;
      SignatureDesc.pArgumentDescs = &Argument;
      Result = report("Create indirect dispatch signature",
                      Device->CreateCommandSignature(&SignatureDesc, nullptr,
                                                     IID_PPV_ARGS(&Signature)));
      if (FAILED(Result))
        return Result;
    }
    if (Indirect || Predication) {
      if (Repeat) {
        D3D12_RESOURCE_BARRIER ToCopy{};
        ToCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        ToCopy.Transition.pResource = Arguments.Get();
        ToCopy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        ToCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
        ToCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        List->ResourceBarrier(1, &ToCopy);
      }
      List->CopyBufferRegion(Arguments.Get(), 0, ArgumentUpload.Get(), 0,
                             ArgumentBytes);
      D3D12_RESOURCE_BARRIER ToIndirect{};
      ToIndirect.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      ToIndirect.Transition.pResource = Arguments.Get();
      ToIndirect.Transition.Subresource =
          D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
      ToIndirect.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
      ToIndirect.Transition.StateAfter = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
      List->ResourceBarrier(1, &ToIndirect);
    }
    if (!Repeat)
      List->CopyBufferRegion(Output.Get(), 0, Upload.Get(), 0, Bytes);
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Transition.pResource = Output.Get();
    Barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    Barrier.Transition.StateBefore = Repeat ? D3D12_RESOURCE_STATE_COPY_SOURCE
                                            : D3D12_RESOURCE_STATE_COPY_DEST;
    Barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    List->ResourceBarrier(1, &Barrier);
    List->SetComputeRootSignature(Root.Get());
    if (!Views)
      List->SetComputeRootUnorderedAccessView(0,
                                              Output->GetGPUVirtualAddress());
    if (CBV && !Tables) {
      for (UINT I = 0; I < Constants.size(); ++I)
        List->SetComputeRootConstantBufferView(
            I + 1, Constants[I]->GetGPUVirtualAddress() + 256);
      if (Repeat == 1)
        List->SetComputeRootConstantBufferView(
            3, Constants[0]->GetGPUVirtualAddress());
    }
    if (Tables) {
      ID3D12DescriptorHeap *Heaps[] = {GPUDescriptors.Get()};
      List->SetDescriptorHeaps(1, Heaps);
      D3D12_GPU_DESCRIPTOR_HANDLE Base{GPUStart.ptr + DescriptorStride};
      List->SetComputeRootDescriptorTable(1, Base);
      if (Views)
        List->SetComputeRootDescriptorTable(
            0, {GPUStart.ptr + (Arrays ? 6 : 5) * DescriptorStride});
    }
    if (Inline) {
      UINT ValuesA[] = {7 + Repeat * 5, 0xab, 0xab, 0xab, 0xab};
      UINT ValuesB[] = {16, 0xcd, 0xcd, 0xcd, 10};
      List->SetComputeRoot32BitConstants(1, 5, ValuesA, 0);
      List->SetComputeRoot32BitConstant(1, 13 + Repeat * 5, 4);
      List->SetComputeRoot32BitConstants(2, 5, ValuesB, 0);
      if (Repeat == 1)
        List->SetComputeRoot32BitConstant(3, 0xabababab, 0);
      ValuesA[0] = ValuesB[0] = 0xefefefef;
    }
    if (Visibility) {
      List->SetComputeRoot32BitConstant(4, 0x11111111 + Repeat, 0);
      List->SetComputeRoot32BitConstant(5, 0xeeeeeeee - Repeat, 0);
    }
    List->SetComputeRootSignature(Root.Get());
    if (Predication) {
      auto DispatchPredicated = [&]() {
        if (Indirect)
          List->ExecuteIndirect(Signature.Get(), 1, Arguments.Get(), 32,
                                nullptr, 0);
        else
          List->Dispatch(3, 2, 1);
      };
      List->SetPredication(Arguments.Get(), 8, D3D12_PREDICATION_OP_EQUAL_ZERO);
      DispatchPredicated();
      List->SetPredication(Arguments.Get(), 16,
                           D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
      DispatchPredicated();
      List->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
      DispatchPredicated();
      Barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
      Barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
      List->ResourceBarrier(1, &Barrier);
      List->SetPredication(Arguments.Get(), 24,
                           D3D12_PREDICATION_OP_EQUAL_ZERO);
      List->CopyBufferRegion(Output.Get(), 0, Upload.Get(), 0, Bytes);
      Barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
      Barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
      List->ResourceBarrier(1, &Barrier);
      List->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    } else if (Indirect) {
      List->ExecuteIndirect(Signature.Get(), 2, Arguments.Get(), 16,
                            Arguments.Get(), 4);
      if (!Repeat)
        List->ExecuteIndirect(Signature.Get(), 1, Arguments.Get(), 16, nullptr,
                              0);
    } else
      List->Dispatch(3, 2, 1);
    if (Views)
      List->SetComputeRootDescriptorTable(0, GPUStart);
    else
      List->SetComputeRootUnorderedAccessView(
          0, Output->GetGPUVirtualAddress() + 16);
    if (CBV && !Tables)
      List->SetComputeRootConstantBufferView(
          1, Constants[0]->GetGPUVirtualAddress());
    if (Inline)
      List->SetComputeRoot32BitConstant(1, 0xeeeeeeee, 0);
    if (Tables)
      List->SetComputeRootDescriptorTable(1, GPUStart);
    Barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    Barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    List->ResourceBarrier(1, &Barrier);
    List->CopyBufferRegion(Readback.Get(), 0, Output.Get(), 0, Bytes);
    if (CounterDelta) {
      D3D12_RESOURCE_BARRIER CounterBarrier{};
      CounterBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      CounterBarrier.Transition.pResource = Counters.Get();
      CounterBarrier.Transition.Subresource =
          D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
      CounterBarrier.Transition.StateBefore =
          D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
      CounterBarrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
      List->ResourceBarrier(1, &CounterBarrier);
      List->CopyBufferRegion(CounterReadback.Get(), 0, Counters.Get(), 0,
                             CounterBytes);
    }
    if (Predication)
      List->SetPredication(Arguments.Get(), 16,
                           D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
    Result = report("Close buffer command list", List->Close());
    if (FAILED(Result))
      return Result;
    if (CBV) {
      for (UINT I = 0; I < Constants.size(); ++I) {
        Result = report("Map execution-time constants",
                        Constants[I]->Map(0, &NoRead, &Memory));
        if (FAILED(Result))
          return Result;
        if (!Memory) {
          Constants[I]->Unmap(0, &NoRead);
          return report("Missing constant buffer memory", E_FAIL);
        }
        std::memset(Memory, 0xab, 512);
        for (UINT Element = 0; Element < (Arrays ? 2u : 1u); ++Element) {
          auto *Values =
              static_cast<UINT *>(Memory) + (Arrays ? Element : 1) * 64;
          Values[0] = (I ? 16 : 7 + Repeat * 5) + Element * (I ? 19 : 11);
          Values[4] = (I ? 10 : 13 + Repeat * 5) + Element * (I ? 19 : 11);
        }
        D3D12_RANGE Written{0, 512};
        Constants[I]->Unmap(0, &Written);
      }
    }
    if (Tables) {
      for (UINT I = 0; I < 2; ++I) {
        for (UINT Element = 0; Element < (Arrays ? 2u : 1u); ++Element) {
          D3D12_CONSTANT_BUFFER_VIEW_DESC View{};
          bool Null = I == 1 && Repeat == 2 && Element == 0;
          View.BufferLocation = Null ? 0
                                     : Constants[I]->GetGPUVirtualAddress() +
                                           (Arrays ? Element : 1) * 256;
          View.SizeInBytes = 256;
          D3D12_CPU_DESCRIPTOR_HANDLE Destination{
              CPUStart.ptr + (Arrays ? I * 2 + Element : I) * DescriptorStride};
          Device->CreateConstantBufferView(&View, Destination);
        }
      }
      if (Views) {
        D3D12_SHADER_RESOURCE_VIEW_DESC Input{};
        Input.Format = Typed != DXGI_FORMAT_UNKNOWN ? Typed
                       : Structured                 ? DXGI_FORMAT_UNKNOWN
                                                    : DXGI_FORMAT_R32_TYPELESS;
        Input.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        Input.Shader4ComponentMapping =
            D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        Input.Buffer.FirstElement = Structured ? 2 : 4;
        Input.Buffer.NumElements = Threads;
        Input.Buffer.StructureByteStride = Structured ? 8 : 0;
        Input.Buffer.Flags = Structured || Typed != DXGI_FORMAT_UNKNOWN
                                 ? D3D12_BUFFER_SRV_FLAG_NONE
                                 : D3D12_BUFFER_SRV_FLAG_RAW;
        UINT InputCount = Arrays ? 2 : 1;
        for (UINT I = 0; I < InputCount; ++I) {
          if (MappedTyped) {
            UINT MappingSource = Repeat == 0   ? (Components == 1 ? 3 : 0)
                                 : Repeat == 1 ? (I ? 5 : 4)
                                               : 5;
            Input.Shader4ComponentMapping =
                D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
                    Components == 1 ? MappingSource : 0,
                    Components > 1 ? MappingSource : 1, 2, 3);
          }
          Input.Buffer.FirstElement =
              SeparateInput ? Bytes / (Components * ComponentBytes) + 4 + I * 4
                            : (Structured ? 2 : 4) + I * (Structured ? 2 : 4);
          bool Null = Repeat == 2 && I == 0;
          Device->CreateShaderResourceView(
              Null ? nullptr : Upload.Get(), &Input,
              {CPUStart.ptr + ((Arrays ? 4 : 2) + I) * DescriptorStride});
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC OutputView{};
        OutputView.Format = Input.Format;
        if (Typed != DXGI_FORMAT_UNKNOWN && !TypedUAV)
          OutputView.Format = Floating ? DXGI_FORMAT_R32_FLOAT
                              : Signed ? DXGI_FORMAT_R32_SINT
                                       : DXGI_FORMAT_R32_UINT;
        OutputView.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        OutputView.Buffer.NumElements = Threads;
        OutputView.Buffer.StructureByteStride = Structured ? 4 : 0;
        OutputView.Buffer.Flags = Structured || Typed != DXGI_FORMAT_UNKNOWN
                                      ? D3D12_BUFFER_UAV_FLAG_NONE
                                      : D3D12_BUFFER_UAV_FLAG_RAW;
        UINT OutputCount = Arrays ? 2 : 1;
        for (UINT I = 0; I < OutputCount; ++I) {
          bool Null = Arrays && Repeat == 2 && I == 1;
          OutputView.Buffer.FirstElement = Append ? I * Threads / 2 : 0;
          OutputView.Buffer.NumElements = Append ? Threads / 2 : Threads;
          OutputView.Buffer.CounterOffsetInBytes =
              CounterDelta && !Consume && !Null ? I * CounterStride : 0;
          Device->CreateUnorderedAccessView(
              Null ? nullptr : Output.Get(),
              CounterDelta && !Consume && !Null ? Counters.Get() : nullptr,
              &OutputView,
              {CPUStart.ptr +
               ((Arrays ? 4 : 2) + InputCount + I) * DescriptorStride});
        }
        if (Consume)
          for (UINT I = 0; I < 2; ++I) {
            bool Null = Repeat == 2 && I == 1;
            D3D12_UNORDERED_ACCESS_VIEW_DESC SourceView{};
            SourceView.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            SourceView.Buffer.FirstElement =
                CounterDataOffset / sizeof(UINT) + I * Threads / 2;
            SourceView.Buffer.NumElements = Threads / 2;
            SourceView.Buffer.StructureByteStride = sizeof(UINT);
            SourceView.Buffer.CounterOffsetInBytes =
                Null ? 0 : I * CounterStride;
            Device->CreateUnorderedAccessView(
                Null ? nullptr : Counters.Get(),
                Null ? nullptr : Counters.Get(), &SourceView,
                {CPUStart.ptr + (8 + I) * DescriptorStride});
          }
        UINT ViewCount = InputCount + OutputCount + (Consume ? 2 : 0);
        Device->CopyDescriptorsSimple(
            ViewCount - UnboundedCounters,
            {GPUCPUStart.ptr + (Arrays ? 6 : 5) * DescriptorStride},
            {CPUStart.ptr + (Arrays ? 4 : 2) * DescriptorStride},
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        if (UnboundedCounters)
          Device->CopyDescriptorsSimple(
              1,
              {GPUCPUStart.ptr +
               (CounterHeapBase + FarCounterIndex) * DescriptorStride},
              {CPUStart.ptr + (CounterHeapBase - 1) * DescriptorStride},
              D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
      }
      D3D12_CPU_DESCRIPTOR_HANDLE Destinations[] = {
          {GPUCPUStart.ptr + 2 * DescriptorStride},
          {GPUCPUStart.ptr + 4 * DescriptorStride}};
      if (Arrays) {
        D3D12_CPU_DESCRIPTOR_HANDLE Destination{GPUCPUStart.ptr +
                                                2 * DescriptorStride};
        UINT Count = 4;
        Device->CopyDescriptors(1, &Destination, &Count, 1, &CPUStart, &Count,
                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
      } else if (!Repeat) {
        for (UINT I = 0; I < 2; ++I) {
          D3D12_CPU_DESCRIPTOR_HANDLE SourceDescriptor{CPUStart.ptr +
                                                       I * DescriptorStride};
          Device->CopyDescriptorsSimple(1, Destinations[I], SourceDescriptor,
                                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
      } else {
        UINT Count = 2;
        Device->CopyDescriptors(2, Destinations, nullptr, 1, &CPUStart, &Count,
                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
      }
    }
    if (CounterDelta) {
      Result = report("Map execution-time counter values",
                      CounterUpload->Map(0, &NoRead, &Memory));
      if (FAILED(Result))
        return Result;
      if (!Memory) {
        CounterUpload->Unmap(0, &NoRead);
        return report("Missing counter upload memory", E_FAIL);
      }
      std::memset(Memory, 0xcd, CounterBytes);
      for (UINT I = 0; I < 2; ++I)
        static_cast<UINT *>(Memory)[I * CounterStride / sizeof(UINT)] =
            InitialCounter(Repeat, I);
      if (Consume)
        for (UINT I = 0; I < Words; ++I)
          static_cast<UINT *>(Memory)[CounterDataOffset / sizeof(UINT) + I] =
              InitialValue(I);
      D3D12_RANGE Written{0, CounterBytes};
      CounterUpload->Unmap(0, &Written);
    }
    if (Indirect || Predication) {
      Result = report("Map execution-time arguments",
                      ArgumentUpload->Map(0, &NoRead, &Memory));
      if (FAILED(Result))
        return Result;
      if (!Memory) {
        ArgumentUpload->Unmap(0, &NoRead);
        return report("Missing indirect argument upload memory", E_FAIL);
      }
      if (Predication) {
        const UINT64 HighBit = UINT64(1) << 40;
        const UINT64 Values[8] = {0xabababab,
                                  Repeat == 1 ? HighBit : 0,
                                  Repeat ? HighBit : 0,
                                  0,
                                  UINT64(3) | (UINT64(2) << 32),
                                  1,
                                  0,
                                  0};
        std::memcpy(Memory, Values, sizeof(Values));
      } else {
        const UINT Values[16] = {0xabababab,
                                 Repeat == 0   ? 1u
                                 : Repeat == 1 ? 99u
                                               : 0u,
                                 0,
                                 0,
                                 3,
                                 2,
                                 1,
                                 0xcdcdcdcd,
                                 Repeat == 0 ? 65536u : 3u,
                                 2,
                                 1,
                                 0xefefefef,
                                 0,
                                 0,
                                 0,
                                 0};
        std::memcpy(Memory, Values, sizeof(Values));
      }
      D3D12_RANGE Written{0, ArgumentBytes};
      ArgumentUpload->Unmap(0, &Written);
    }
    ID3D12CommandList *Commands[] = {List.Get()};
    bool GatePending = false;
    Result = [&]() -> HRESULT {
      if (Ordered) {
        HRESULT Status = report("Queue future cross-queue wait",
                                Queue->Wait(Gate.Get(), Repeat + 1));
        if (FAILED(Status))
          return Status;
        GatePending = true;
      }
      Queue->ExecuteCommandLists(1, Commands);
      if (!Ordered)
        return waitQueue(Queue.Get(), Completion.Get(), Repeat + 1);
      Sleep(100);
      HRESULT Status =
          report("Map held readback", Readback->Map(0, &Full, &Memory));
      if (FAILED(Status))
        return Status;
      bool Unchanged =
          Memory && std::memcmp(Memory, Previous.data(), Bytes) == 0;
      Readback->Unmap(0, &NoRead);
      if (!Unchanged)
        return report("CPU commands bypassed future kernel wait", E_FAIL);
      if (Repeat != 2) {
        Status = report("Release cross-queue gate",
                        GateQueue->Signal(Gate.Get(), Repeat + 1));
        if (FAILED(Status))
          return Status;
        GatePending = false;
        return waitQueue(Queue.Get(), Completion.Get(), Repeat + 1);
      }
      Status = report("Signal pending teardown completion",
                      Queue->Signal(Completion.Get(), Repeat + 1));
      if (FAILED(Status))
        return Status;
      DelayedFenceSignal Signal{GateQueue.Get(), Gate.Get(), Repeat + 1};
      HANDLE Thread =
          CreateThread(nullptr, 0, signalDelayedFence, &Signal, 0, nullptr);
      if (!Thread)
        return report("Create delayed signal thread",
                      HRESULT_FROM_WIN32(GetLastError()));
      List.Reset();
      Allocator.Reset();
      Pipeline.Reset();
      Root.Reset();
      Queue.Reset();
      DWORD Wait = WaitForSingleObject(Thread, INFINITE);
      DWORD WaitError = Wait == WAIT_FAILED ? GetLastError() : ERROR_TIMEOUT;
      if (!CloseHandle(Thread))
        return report("Close delayed signal thread",
                      HRESULT_FROM_WIN32(GetLastError()));
      if (Wait != WAIT_OBJECT_0)
        return report("Join delayed signal thread",
                      HRESULT_FROM_WIN32(WaitError));
      if (FAILED(Signal.Result))
        return report("Delayed cross-queue signal", Signal.Result);
      GatePending = false;
      std::printf("Pending queue teardown and recorded code lifetime PASS\n");
      return waitFence(Completion.Get(), Repeat + 1);
    }();
    if (GatePending) {
      HRESULT Cleanup =
          report("Release failed cross-queue gate", Gate->Signal(Repeat + 1));
      if (FAILED(Cleanup))
        Result = Cleanup;
    }
    if (FAILED(Result))
      return Result;
    Result = report("Buffer execution removal status",
                    Device->GetDeviceRemovedReason());
    if (FAILED(Result))
      return Result;
    Result = report("Map command readback", Readback->Map(0, &Full, &Memory));
    if (FAILED(Result))
      return Result;
    bool Valid = Memory != nullptr;
    std::array<std::array<bool, Threads / 2>, 2> Seen{};
    for (UINT I = 0; Valid && I < Words; ++I) {
      if (TypedUAV) {
        for (UINT Channel = 0; Valid && Channel < Components; ++Channel) {
          UINT Expected = PackedSample(I, Channel);
          if (I < Threads)
            for (UINT Step = 0; Step <= Repeat && Step < 2; ++Step) {
              Expected =
                  2 * Expected + PackedSample(I + 4 + (I % 2) * 4, Channel);
              if (Normalized)
                Expected = Expected > 255 ? 255 : Expected;
              else if (!Floating && ComponentBytes < 4) {
                if (Signed) {
                  INT32 Value;
                  std::memcpy(&Value, &Expected, sizeof(Value));
                  INT32 Min = -(1 << (ComponentBytes * 8 - 1));
                  INT32 Max = (1 << (ComponentBytes * 8 - 1)) - 1;
                  Value = Value < Min ? Min : Value > Max ? Max : Value;
                  std::memcpy(&Expected, &Value, sizeof(Expected));
                } else {
                  UINT Max = (1u << (ComponentBytes * 8)) - 1;
                  Expected = Expected > Max ? Max : Expected;
                }
              }
            }
          std::array<unsigned char, sizeof(UINT)> Encoded{};
          EncodeSample(Encoded.data(), Expected);
          const auto *Actual = static_cast<const unsigned char *>(Memory) +
                               (I * Components + Channel) * ComponentBytes;
          Valid = std::memcmp(Actual, Encoded.data(), ComponentBytes) == 0;
          if (!Valid)
            std::fprintf(stderr, "Typed UAV element %u channel %u mismatch\n",
                         I, Channel);
        }
        continue;
      }
      if (CounterDelta && I < Threads) {
        UINT Element = Append ? I / (Threads / 2) : I % 2;
        UINT Step = Repeat == 2 && Element == 1 ? 1 : Repeat;
        UINT Start = InitialCounter(Step, Element);
        UINT Lower = CounterDelta > 0 ? Start : Start - Threads / 2;
        UINT Value = static_cast<const UINT *>(Memory)[I];
        UINT Slot = Value - Lower;
        if (Append) {
          Valid = Value < Threads && Value % 2 == Element;
          Slot = Value / 2;
        } else if (Consume) {
          UINT SourceIndex = (Value - 5) / 7;
          Valid = Value >= 5 && (Value - 5) % 7 == 0 &&
                  SourceIndex >= Element * Threads / 2 &&
                  SourceIndex < (Element + 1) * Threads / 2;
          Slot = SourceIndex - Element * Threads / 2;
        } else
          Valid = Value >= Lower && Slot < Threads / 2;
        Valid = Valid && !Seen[Element][Slot];
        if (Repeat == 2 && Element == 1)
          Valid = Valid && Value == Previous[I];
        if (Valid)
          Seen[Element][Slot] = true;
        else
          std::fprintf(stderr,
                       "Counter result %u: got %u outside unique [%u,%u)\n", I,
                       Value, Lower, Lower + Threads / 2);
        continue;
      }
      UINT Expected = InitialValue(I);
      if (I < Threads) {
        UINT X = I % 15, Y = I / 15 % 6, Z = I / 90;
        UINT Peer = (X % 5 + 5 * (Y % 3 + 3 * Z) + 1) % 30;
        UINT PeerGlobal = X / 5 * 5 + Peer % 5 +
                          15 * (Y / 3 * 3 + Peer / 5 % 3 + 6 * (Peer / 15));
        UINT Executions = Predication ? (Repeat == 2 ? 5u : (Repeat + 1) * 2)
                          : Indirect  ? (Repeat ? 4u : 2u)
                                      : Repeat + 1;
        if (Arrays) {
          UINT Element = I % 2;
          UINT InputWord = Packed       ? I + 4 + 4 * Element
                           : Structured ? 2 * I + 5 + 4 * Element
                           : Components > 1
                               ? Components * (I + 4 + 4 * Element) + 1
                               : I + 4 + 4 * Element;
          UINT InputValue =
              Packed ? PackedSample(InputWord, Components > 1 ? 1 : 0)
                     : InitialValue(InputWord);
          UINT MappedOne = Normalized ? 255 : Packed && Floating ? 2 : 1;
          for (UINT Step = 0; Step <= Repeat; ++Step) {
            if (Step == 2 && Element == 1)
              continue;
            UINT Bias = 23 + Step * 5 + Element * 30;
            if (Packed && Step != 2)
              Bias += Threads;
            if (Step == 2)
              Bias -= X % 2 ? 10 : 16;
            UINT Value = Step == 2 ? 0 : InputValue;
            if (MappedTyped && Step != 2)
              Value = Step == 0 ? (Components == 1 ? MappedOne
                                   : Packed ? PackedSample(InputWord, 0)
                                            : InitialValue(InputWord - 1))
                                : (Element ? MappedOne : 0);
            Expected += PeerGlobal + Bias + Value;
          }
        } else {
          Expected += Executions * (PeerGlobal + 23);
          if (ConstantBindings)
            Expected += 5 * Repeat * (Repeat + 1) / 2;
          if (Tables && Repeat == 2)
            Expected -= X % 2 ? 10 : 16;
          if (Views)
            Expected += (Repeat == 2 ? Executions - 1 : Executions) *
                        InitialValue(Structured ? 2 * I + 5 : I + 4);
        }
      }
      if (Floating) {
        float Value = static_cast<float>(Expected);
        std::memcpy(&Expected, &Value, sizeof(Expected));
      }
      Valid = static_cast<const UINT *>(Memory)[I] == Expected;
      if (!Valid)
        std::fprintf(stderr, "Buffer result %u: got %u expected %u\n", I,
                     static_cast<const UINT *>(Memory)[I], Expected);
    }
    if (Valid)
      std::memcpy(Previous.data(), Memory, Bytes);
    Readback->Unmap(0, &NoRead);
    if (!Valid)
      return report("Owned grouped compute/readback mismatch", E_FAIL);
    if (CounterDelta) {
      D3D12_RANGE CounterRange{0, CounterBytes};
      Result = report("Map counter readback",
                      CounterReadback->Map(0, &CounterRange, &Memory));
      if (FAILED(Result))
        return Result;
      Valid = Memory != nullptr;
      for (UINT I = 0; Valid && I < CounterBytes / sizeof(UINT); ++I) {
        UINT Expected = 0xcdcdcdcd;
        if (I == 0 || I == CounterStride / sizeof(UINT)) {
          UINT Element = I ? 1 : 0;
          UINT Start = InitialCounter(Repeat, Element);
          UINT Count = Repeat == 2 && Element == 1 ? 0 : Threads / 2;
          Expected = CounterDelta > 0 ? Start + Count : Start - Count;
        } else if (Consume && I >= CounterDataOffset / sizeof(UINT))
          Expected = InitialValue(I - CounterDataOffset / sizeof(UINT));
        Valid = static_cast<const UINT *>(Memory)[I] == Expected;
      }
      CounterReadback->Unmap(0, &NoRead);
      if (!Valid)
        return report("Counter values or guards mismatch", E_FAIL);
      std::printf("Structured UAV counters and guards PASS\n");
    }
    std::printf("Grouped buffer oracle: repeat=%u values=%u guards=%u\n",
                Repeat + 1, Threads, Words - Threads);
    if (Repeat != 2) {
      Result = report("Reset buffer command allocator", Allocator->Reset());
      if (FAILED(Result))
        return Result;
      Result = report("Reset buffer command list",
                      List->Reset(Allocator.Get(), Pipeline.Get()));
      if (FAILED(Result))
        return Result;
    }
  }
  return S_OK;
}

bool printCaps(HMODULE Module, bool OwnedDevice) {
  using CapacityFn = UINT32(APIENTRY *)();
  using AuditFn =
      void(APIENTRY *)(LONG *, LONG *, UINT32 *, LONG *, UINT *, UINT *, LONG *,
                       LONG *, LONG *, LONG *, LONG *);
  auto Capacity = reinterpret_cast<CapacityFn>(
      GetProcAddress(Module, "FeMeBootstrapGetAuditCapacity"));
  auto Audit = reinterpret_cast<AuditFn>(
      GetProcAddress(Module, "FeMeBootstrapGetAudit"));
  if (!Capacity || !Audit)
    return false;
  UINT32 Size = Capacity();
  std::vector<LONG> Types(Size), Results(Size);
  std::vector<UINT32> Sizes(Size);
  LONG Count = 0, KT = 0, UM = 0, Allocate = 0, Deallocate = 0, SetError = 0;
  UINT Interface = 0, Version = 0;
  Audit(&Count, Types.data(), Sizes.data(), Results.data(), &Interface,
        &Version, &KT, &UM, &Allocate, &Deallocate, &SetError);
  std::printf("Negotiated interface=0x%08x version=0x%08x\n", Interface,
              Version);
  for (UINT32 I = 0; Count > 0 && I < static_cast<UINT32>(Count) && I < Size;
       ++I)
    std::printf("Cap %ld size=%u result=0x%08lx\n", Types[I], Sizes[I],
                static_cast<unsigned long>(Results[I]));
  constexpr D3D12DDICAPS_TYPE Required[] = {
      D3D12DDICAPS_TYPE_0081_3DPIPELINESUPPORT1,
      D3D12DDICAPS_TYPE_D3D12_OPTIONS, D3D12DDICAPS_TYPE_SHADER,
      D3D12DDICAPS_TYPE_0011_SHADER_MODELS, D3D12DDICAPS_TYPE_ARCHITECTURE_INFO,
      D3D12DDICAPS_TYPE_0023_UMD_BASED_COMMAND_QUEUE_PRIORITY,
      D3D12DDICAPS_TYPE_0050_HARDWARE_SCHEDULING_CAPS,
      D3D12DDICAPS_TYPE_0022_TEXTURE_LAYOUT,
      D3D12DDICAPS_TYPE_MEMORY_ARCHITECTURE,
      D3D12DDICAPS_TYPE_TEXTURE_LAYOUT_SETS,
      D3D12DDICAPS_TYPE_0022_CPU_PAGE_TABLE_FALSE_POSITIVES,
      // Queried only once the runtime negotiates DDI 0110.
      D3D12DDICAPS_TYPE_OPTIONS_0090, D3D12DDICAPS_TYPE_OPTIONS_0091,
      D3D12DDICAPS_TYPE_OPTIONS_0093, D3D12DDICAPS_TYPE_OPTIONS_0102,
      D3D12DDICAPS_TYPE_OPTIONS_0109, D3D12DDICAPS_TYPE_OPTIONS_0110};
  // A driver built with the preview DDI headers negotiates up to DDI 0122.
#ifdef FEME_WARP_PREVIEW_DDI_DRIVER
  constexpr bool SM610 = true;
#else
  constexpr bool SM610 = false;
#endif
  UINT Build = (Version >> 16) & 0xffff;
  bool Negotiated =
      ((static_cast<UINT64>(Interface) << 32) | Version) ==
          D3D12DDI_SUPPORTED_0110 ||
      (SM610 && Interface == UINT(D3D12DDI_SUPPORTED_0110 >> 32) &&
       Build > 110 && Build <= 122);
  bool Valid = Negotiated && KT && UM && SetError && Count > 0 &&
               static_cast<UINT32>(Count) <= Size;
  for (auto Type : Required) {
    bool Found = false;
    for (UINT32 I = 0; Count > 0 && I < static_cast<UINT32>(Count) && I < Size;
         ++I)
      if (Types[I] == Type) {
        Found = true;
        Valid &= Results[I] == S_OK;
      }
    Valid &= Found;
  }
  if (OwnedDevice)
    for (auto Type : {D3D12DDICAPS_TYPE_GPUVA_CAPS,
                      D3D12DDICAPS_TYPE_0073_SUPPORT_BATCHED_MARKERS}) {
      bool Found = false;
      for (UINT32 I = 0; I < static_cast<UINT32>(Count) && I < Size; ++I)
        if (Types[I] == Type) {
          Found = true;
          Valid &= Results[I] == S_OK;
        }
      Valid &= Found;
    }
  return Valid;
}
} // namespace

HRESULT queryAdmissionCapacity(ID3D12Device *Device, UINT &Count,
                               UINT Limit = 262144) {
  D3D12_QUERY_HEAP_DESC Desc{};
  Desc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
  UINT Low = 0, High = Limit;
  while (Low < High) {
    Desc.Count = Low + (High - Low + 1) / 2;
    ComPtr<ID3D12QueryHeap> Candidate;
    HRESULT Created = Device->CreateQueryHeap(&Desc, IID_PPV_ARGS(&Candidate));
    if (Device->GetDeviceRemovedReason() != S_OK)
      return report("Query quota calibration removed device", E_FAIL);
    if (Created == S_OK && Candidate)
      Low = Desc.Count;
    else if (Created == E_OUTOFMEMORY && !Candidate)
      High = Desc.Count - 1;
    else
      return report("Unexpected query quota result", E_UNEXPECTED);
  }
  if (!Low || Low == Limit)
    return report("Query quota calibration did not bound the budget", E_FAIL);
  Count = Low;
  return S_OK;
}

/// Measures the admission charge of one timestamp-query slot. Query storage
/// layouts change as query types gain state, so quota fixtures derive slot
/// counts from this rather than a fixed slot size. A 64 KiB-aligned upload
/// buffer is the ruler: replacing a 64 KiB holder with a 128 KiB one changes
/// only its 65536-byte backing charge.
HRESULT measureQuerySlotBytes(ID3D12Device *Device, UINT &SlotBytes) {
  D3D12_HEAP_PROPERTIES Heap{};
  Heap.Type = D3D12_HEAP_TYPE_UPLOAD;
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Desc.Height = Desc.DepthOrArraySize = Desc.MipLevels = 1;
  Desc.SampleDesc.Count = 1;
  Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  UINT Counts[2] = {};
  for (UINT I = 0; I < 2; ++I) {
    Desc.Width = UINT64(I + 1) * 65536;
    ComPtr<ID3D12Resource> Ruler;
    HRESULT Result = report(
        "Admit query slot ruler",
        Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Desc,
                                        D3D12_RESOURCE_STATE_GENERIC_READ,
                                        nullptr, IID_PPV_ARGS(&Ruler)));
    if (SUCCEEDED(Result))
      Result = queryAdmissionCapacity(Device, Counts[I], 1u << 22);
    if (FAILED(Result))
      return Result;
  }
  UINT Delta = Counts[0] - Counts[1];
  if (Counts[0] <= Counts[1] || Delta > 65536 / 8)
    return report("Query slot ruler did not measure a slot size", E_FAIL);
  SlotBytes = (65536 + Delta / 2) / Delta;
  std::printf("Query slot calibration: bytes=%u ruler-slots=%u\n", SlotBytes,
              Delta);
  return S_OK;
}

HRESULT exerciseSubmissionAdmission(ID3D12Device *Device,
                                    UINT QueryLimit = 262144) {
  constexpr UINT Bytes = 256, Guard = 64, ReadbackBytes = Bytes + 2 * Guard;
  ComPtr<ID3D12CommandQueue> Queue, OtherQueue;
  D3D12_COMMAND_QUEUE_DESC QueueDesc{};
  auto CreateQueue = [&](ComPtr<ID3D12CommandQueue> &Output) {
    return Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Output));
  };
  HRESULT Result =
      report("Create ownership admission queue", CreateQueue(Queue));
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  Result = report("Create ownership admission allocator",
                  Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                 IID_PPV_ARGS(&Allocator)));
  if (FAILED(Result))
    return Result;
  auto CreateList = [&] {
    return Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                     Allocator.Get(), nullptr,
                                     IID_PPV_ARGS(&List));
  };
  Result = report("Create ownership admission recording", CreateList());
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12Resource> Upload, Readback;
  D3D12_HEAP_PROPERTIES Heap{};
  Heap.Type = D3D12_HEAP_TYPE_UPLOAD;
  D3D12_RESOURCE_DESC Buffer{};
  Buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Buffer.Width = Bytes;
  Buffer.Height = Buffer.DepthOrArraySize = Buffer.MipLevels = 1;
  Buffer.SampleDesc.Count = 1;
  Buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  Result = report(
      "Create ownership admission upload",
      Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Buffer,
                                      D3D12_RESOURCE_STATE_GENERIC_READ,
                                      nullptr, IID_PPV_ARGS(&Upload)));
  if (FAILED(Result))
    return Result;
  Heap.Type = D3D12_HEAP_TYPE_READBACK;
  Buffer.Width = ReadbackBytes;
  Result = report(
      "Create ownership admission readback",
      Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Buffer,
                                      D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                      IID_PPV_ARGS(&Readback)));
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12Fence> Completion;
  Result = report(
      "Create ownership admission completion",
      Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Completion)));
  if (FAILED(Result))
    return Result;
  auto Record = [&] {
    List->CopyBufferRegion(Readback.Get(), Guard, Upload.Get(), 0, Bytes);
  };
  Record();
  UINT OneQueueCount = 0, TwoQueueCount = 0;
  Result = queryAdmissionCapacity(Device, OneQueueCount, QueryLimit);
  if (SUCCEEDED(Result))
    Result = report("Measure fixed ownership queue admission",
                    CreateQueue(OtherQueue));
  if (SUCCEEDED(Result))
    Result = queryAdmissionCapacity(Device, TwoQueueCount, QueryLimit);
  if (FAILED(Result))
    return Result;
  OtherQueue.Reset();
  if (OneQueueCount <= TwoQueueCount)
    return report("Ownership queue quota measurement did not decrease", E_FAIL);
  UINT QueueQueries = OneQueueCount - TwoQueueCount;
  std::printf("Ownership quota calibration: one-queue=%u two-queue=%u "
              "fixed-queue-slots=%u\n",
              OneQueueCount, TwoQueueCount, QueueQueries);
  D3D12_QUERY_HEAP_DESC Queries{};
  Queries.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
  Queries.Count = OneQueueCount;
  ComPtr<ID3D12QueryHeap> Window;
  Result = report("Fill immutable ownership quota",
                  Device->CreateQueryHeap(&Queries, IID_PPV_ARGS(&Window)));
  if (FAILED(Result))
    return Result;
  Result = report("Over-cap immutable ownership Close", List->Close());
  if (Result != E_OUTOFMEMORY || Device->GetDeviceRemovedReason() != S_OK)
    return report("Immutable ownership Close was not clean out-of-memory",
                  E_FAIL);
  List.Reset();
  Window.Reset();
  Result = report("Recover ownership allocator after failed list destruction",
                  Allocator->Reset());
  if (SUCCEEDED(Result))
    Result = report("Recover ownership recording", CreateList());
  if (FAILED(Result))
    return Result;
  Record();
  Result = report("Recover immutable ownership Close", List->Close());
  if (FAILED(Result))
    return Result;
  UINT ClosedCount = 0;
  Result = queryAdmissionCapacity(Device, ClosedCount, QueryLimit);
  if (FAILED(Result))
    return Result;
  if (ClosedCount <= QueueQueries + 1)
    return report("Insufficient bounded ownership cell window", E_FAIL);
  // Leave the measured fixed queue cost plus one query slot, not its cell.
  Queries.Count = ClosedCount - QueueQueries - 1;
  Result = report("Align queue recording cell quota",
                  Device->CreateQueryHeap(&Queries, IID_PPV_ARGS(&Window)));
  if (FAILED(Result))
    return Result;
  for (UINT Attempt = 0; Attempt < 2; ++Attempt) {
    Result = report("Over-cap queue recording cell", CreateQueue(OtherQueue));
    if (Result != E_OUTOFMEMORY || OtherQueue ||
        Device->GetDeviceRemovedReason() != S_OK)
      return report("Queue cell denial was not clean out-of-memory", E_FAIL);
  }
  Window.Reset();
  Result = report("Recover queue recording cell", CreateQueue(OtherQueue));
  if (FAILED(Result))
    return Result;
  for (UINT Pass = 1; Pass <= 2; ++Pass) {
    unsigned char Expected[ReadbackBytes];
    std::memset(Expected, 0xcd, sizeof(Expected));
    for (UINT I = 0; I < Bytes; ++I)
      Expected[Guard + I] = static_cast<unsigned char>(I * 13 + Pass * 7);
    D3D12_RANGE None{};
    void *Mapped = nullptr;
    Result = report("Map recovered ownership upload",
                    Upload->Map(0, &None, &Mapped));
    if (FAILED(Result))
      return Result;
    std::memcpy(Mapped, Expected + Guard, Bytes);
    Upload->Unmap(0, nullptr);
    Result = report("Initialize recovered ownership readback",
                    Readback->Map(0, &None, &Mapped));
    if (FAILED(Result))
      return Result;
    std::memset(Mapped, 0xcd, ReadbackBytes);
    Readback->Unmap(0, nullptr);
    ID3D12CommandList *Submit[] = {List.Get()};
    auto *CurrentQueue = Pass == 1 ? OtherQueue.Get() : Queue.Get();
    CurrentQueue->ExecuteCommandLists(1, Submit);
    Result = waitQueue(CurrentQueue, Completion.Get(), Pass);
    if (FAILED(Result))
      return Result;
    D3D12_RANGE Read{0, ReadbackBytes};
    Result = report("Map recovered ownership readback",
                    Readback->Map(0, &Read, &Mapped));
    if (FAILED(Result))
      return Result;
    bool Valid = std::memcmp(Mapped, Expected, ReadbackBytes) == 0;
    Readback->Unmap(0, &None);
    if (!Valid)
      return report("Ownership recovery payload or guards changed", E_FAIL);
    Result = report("Map preserved ownership upload",
                    Upload->Map(0, &None, &Mapped));
    if (FAILED(Result))
      return Result;
    Valid = std::memcmp(Mapped, Expected + Guard, Bytes) == 0;
    Upload->Unmap(0, &None);
    if (!Valid)
      return report("Ownership recovery changed upload", E_FAIL);
  }
  Result = report("Ownership admission recovery removal reason",
                  Device->GetDeviceRemovedReason());
  if (SUCCEEDED(Result))
    std::puts("Submission admission: owner Close denial and "
              "queue-cell denial/recovery PASS");
  return Result;
}

// Close-time reservations for the dispatch workspace shader, in Close order.
// Denials are placed in the middle of each target, so these may drift by up
// to half the target size (less one query slot) without moving the case.
constexpr UINT RecordingCellCloseBytes = 40 + 56;
constexpr UINT CpuDispatchHeapCloseBytes = 120;
constexpr UINT CompilerArrayCloseBytes = 512;
constexpr UINT CompilerWorkspaceCloseBytes = 616;
constexpr UINT RuntimeWorkspaceCloseBytes = 856;
constexpr UINT CpuDispatchHeapTailBytes = RecordingCellCloseBytes;
constexpr UINT CompilerWorkspaceTailBytes = CpuDispatchHeapTailBytes +
                                            CpuDispatchHeapCloseBytes +
                                            CompilerArrayCloseBytes;
constexpr UINT RuntimeWorkspaceTailBytes =
    CompilerWorkspaceTailBytes + CompilerWorkspaceCloseBytes;

HRESULT exerciseDispatchWorkspaceAdmission(ID3D12Device *Device,
                                           ID3D12RootSignature *Root,
                                           UINT TailBytes, UINT TargetBytes,
                                           const char *DenialLabel,
                                           bool SharedPressure = false) {
  constexpr char Shader[] = R"(
ByteAddressBuffer input : register(t0);
RWByteAddressBuffer output : register(u0);
[numthreads(1,1,1)] void main() { output.Store(0, input.Load(0)); }
)";
  ComPtr<ID3DBlob> Bytecode, Errors;
  HRESULT Result = report(
      "Compile dispatch workspace shader",
      D3DCompile(Shader, sizeof(Shader) - 1, "dispatch-workspace", nullptr,
                 nullptr, "main", "cs_5_1", 0, 0, &Bytecode, &Errors));
  if (FAILED(Result))
    return Result;
  D3D12_COMPUTE_PIPELINE_STATE_DESC PipelineDesc{};
  PipelineDesc.pRootSignature = Root;
  PipelineDesc.CS = {Bytecode->GetBufferPointer(), Bytecode->GetBufferSize()};
  ComPtr<ID3D12PipelineState> Pipeline;
  Result = report("Create dispatch workspace pipeline",
                  Device->CreateComputePipelineState(&PipelineDesc,
                                                     IID_PPV_ARGS(&Pipeline)));
  if (FAILED(Result))
    return Result;
  auto CreateBuffer =
      [&](D3D12_HEAP_TYPE Type, UINT64 Width, D3D12_RESOURCE_FLAGS Flags,
          D3D12_RESOURCE_STATES State, ComPtr<ID3D12Resource> &Buffer) {
        D3D12_HEAP_PROPERTIES Heap{};
        Heap.Type = Type;
        D3D12_RESOURCE_DESC Desc{};
        Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        Desc.Width = Width;
        Desc.Height = Desc.DepthOrArraySize = Desc.MipLevels = 1;
        Desc.SampleDesc.Count = 1;
        Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        Desc.Flags = Flags;
        return Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE,
                                               &Desc, State, nullptr,
                                               IID_PPV_ARGS(&Buffer));
      };
  ComPtr<ID3D12Resource> Input, Output, Readback;
  Result = report("Create workspace input",
                  CreateBuffer(D3D12_HEAP_TYPE_UPLOAD, 65536,
                               D3D12_RESOURCE_FLAG_NONE,
                               D3D12_RESOURCE_STATE_GENERIC_READ, Input));
  if (FAILED(Result))
    return Result;
  Result = report("Create workspace output",
                  CreateBuffer(D3D12_HEAP_TYPE_DEFAULT, 65536,
                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS, Output));
  if (FAILED(Result))
    return Result;
  Result = report("Create workspace readback",
                  CreateBuffer(D3D12_HEAP_TYPE_READBACK, 65536,
                               D3D12_RESOURCE_FLAG_NONE,
                               D3D12_RESOURCE_STATE_COPY_DEST, Readback));
  if (FAILED(Result))
    return Result;
  D3D12_DESCRIPTOR_HEAP_DESC HeapDesc{};
  HeapDesc.NumDescriptors = 133;
  HeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  ComPtr<ID3D12DescriptorHeap> Heap;
  Result = report("Create workspace descriptor table",
                  Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&Heap)));
  if (FAILED(Result))
    return Result;
  auto Handle = Heap->GetCPUDescriptorHandleForHeapStart();
  UINT Step = Device->GetDescriptorHandleIncrementSize(HeapDesc.Type);
  D3D12_SHADER_RESOURCE_VIEW_DESC SRV{};
  SRV.Format = DXGI_FORMAT_R32_TYPELESS;
  SRV.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
  SRV.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  SRV.Buffer.NumElements = 1;
  SRV.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
  D3D12_UNORDERED_ACCESS_VIEW_DESC UAV{};
  UAV.Format = DXGI_FORMAT_R32_TYPELESS;
  UAV.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  UAV.Buffer.NumElements = 1;
  UAV.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
  for (UINT I = 0; I < HeapDesc.NumDescriptors; ++I, Handle.ptr += Step)
    if (I == 128)
      Device->CreateUnorderedAccessView(Output.Get(), nullptr, &UAV, Handle);
    else
      Device->CreateShaderResourceView(I == 0 ? Input.Get() : nullptr, &SRV,
                                       Handle);
  D3D12_COMMAND_QUEUE_DESC QueueDesc{};
  ComPtr<ID3D12CommandQueue> Queue;
  Result = report("Create workspace queue",
                  Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue)));
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12Fence> Completion, Gate;
  for (auto **Fence : {Completion.GetAddressOf(), Gate.GetAddressOf()}) {
    Result = report(
        "Create workspace completion fence",
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(Fence)));
    if (FAILED(Result))
      return Result;
  }
  ComPtr<ID3D12CommandAllocator> Allocator;
  Result = report("Create workspace allocator",
                  Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                 IID_PPV_ARGS(&Allocator)));
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12GraphicsCommandList> List;
  auto CreateList = [&] {
    HRESULT Created = Device->CreateCommandList(
        0, D3D12_COMMAND_LIST_TYPE_DIRECT, Allocator.Get(), Pipeline.Get(),
        IID_PPV_ARGS(&List));
    if (SUCCEEDED(Created)) {
      List->SetComputeRootSignature(PipelineDesc.pRootSignature);
      ID3D12DescriptorHeap *Heaps[] = {Heap.Get()};
      List->SetDescriptorHeaps(1, Heaps);
      List->SetComputeRootDescriptorTable(
          0, Heap->GetGPUDescriptorHandleForHeapStart());
    }
    return Created;
  };
  Result = report("Create workspace denial list", CreateList());
  if (FAILED(Result))
    return Result;
  auto Deny = [&](UINT64 High) -> HRESULT {
    UINT SlotBytes = 0;
    HRESULT Status = measureQuerySlotBytes(Device, SlotBytes);
    if (FAILED(Status))
      return Status;
    UINT64 Low = 0;
    while (Low < High) {
      UINT64 Width = Low + (High - Low + 1) / 2;
      ComPtr<ID3D12Resource> Candidate;
      HRESULT Created =
          CreateBuffer(D3D12_HEAP_TYPE_UPLOAD, Width, D3D12_RESOURCE_FLAG_NONE,
                       D3D12_RESOURCE_STATE_GENERIC_READ, Candidate);
      if (Device->GetDeviceRemovedReason() != S_OK)
        return report("Workspace holder calibration removed device", E_FAIL);
      if (Created == S_OK && Candidate)
        Low = Width;
      else if (Created == E_OUTOFMEMORY && !Candidate)
        High = Width - 1;
      else
        return report("Unexpected workspace holder result", E_UNEXPECTED);
    }
    if (Low <= 65536)
      return report("Insufficient bounded workspace holder allowance", E_FAIL);
    ComPtr<ID3D12Resource> Holder;
    Status = report("Admit dispatch workspace holder",
                    CreateBuffer(D3D12_HEAP_TYPE_UPLOAD, Low - 65536,
                                 D3D12_RESOURCE_FLAG_NONE,
                                 D3D12_RESOURCE_STATE_GENERIC_READ, Holder));
    if (FAILED(Status))
      return Status;
    D3D12_QUERY_HEAP_DESC QueryDesc{};
    QueryDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    UINT QueryLow = 0;
    Status = queryAdmissionCapacity(Device, QueryLow, 1u << 22);
    if (FAILED(Status))
      return Status;
    ComPtr<ID3D12QueryHeap> Window;
    // Records a dispatch and closes it with Slack query slots left free.
    auto TryClose = [&](UINT Slack) -> HRESULT {
      QueryDesc.Count = QueryLow - Slack;
      HRESULT Created =
          Device->CreateQueryHeap(&QueryDesc, IID_PPV_ARGS(&Window));
      if (FAILED(Created))
        return report("Locate dispatch workspace boundary", Created);
      List->Dispatch(1, 1, 1);
      HRESULT Closed = List->Close();
      Window.Reset();
      List.Reset();
      if (Device->GetDeviceRemovedReason() != S_OK ||
          (Closed != S_OK && Closed != E_OUTOFMEMORY))
        return report("Dispatch workspace boundary was not clean", E_FAIL);
      HRESULT Recreated = Allocator->Reset();
      if (SUCCEEDED(Recreated))
        Recreated = CreateList();
      if (FAILED(Recreated))
        return report("Recreate dispatch workspace boundary list", Recreated);
      return Closed;
    };
    // Close reserves, in order, the runtime workspace, the compiler workspace,
    // the compiler dispatch arrays, the CPU dispatch heap and two immutable
    // recording cells. Earlier charges and the slot size drift as recording
    // state grows, so find the smallest admitted slack and place the denial
    // in the middle of the target reservation, TailBytes before the end.
    if (QueryLow < 2 || 2 * SlotBytes > TargetBytes)
      return report("Insufficient bounded workspace query allowance", E_FAIL);
    UINT Denied = 0, Admitted = QueryLow - 1;
    Status = TryClose(Admitted);
    if (Status != S_OK)
      return report("No bounded dispatch workspace success boundary",
                    FAILED(Status) && Status != E_OUTOFMEMORY ? Status
                                                              : E_FAIL);
    while (Admitted - Denied > 1) {
      UINT Slack = Denied + (Admitted - Denied) / 2;
      Status = TryClose(Slack);
      if (Status == S_OK)
        Admitted = Slack;
      else if (Status == E_OUTOFMEMORY)
        Denied = Slack;
      else
        return Status;
    }
    UINT Back = (TailBytes + TargetBytes / 2) / SlotBytes + 1;
    if (Admitted <= Back)
      return report("Dispatch workspace boundary outside bounded scan", E_FAIL);
    std::printf("Dispatch workspace boundary: slot-bytes=%u admitted-slack=%u "
                "denial-slack=%u\n",
                SlotBytes, Admitted, Admitted - Back);
    QueryDesc.Count = QueryLow - (Admitted - Back);
    Status = report("Align dispatch workspace quota",
                    Device->CreateQueryHeap(&QueryDesc, IID_PPV_ARGS(&Window)));
    if (FAILED(Status))
      return Status;
    List->Dispatch(1, 1, 1);
    Status = report(DenialLabel, List->Close());
    if (Status != E_OUTOFMEMORY || Device->GetDeviceRemovedReason() != S_OK)
      return report("Dispatch workspace denial was not clean out-of-memory",
                    E_FAIL);
    List.Reset();
    return S_OK;
  };
  if (SharedPressure) {
    UINT ImportCount;
    Result = exerciseSharedBuffer(
        Device, true, false, true, ImportCount,
        [&](std::vector<ComPtr<ID3D12Resource>> &Owners) -> HRESULT {
          // Leave enough space for the fine-grained upload and query holders.
          Owners.pop_back();
          return Deny(8 * 1024 * 1024);
        });
  } else {
    Result = Deny(4 * 1024 * 1024);
  }
  if (FAILED(Result))
    return Result;
  Result = report("Recover workspace allocator after failed list destruction",
                  Allocator->Reset());
  if (FAILED(Result))
    return Result;
  Result = report("Recover workspace recording list", CreateList());
  if (FAILED(Result))
    return Result;
  List->Dispatch(1, 1, 1);
  D3D12_RESOURCE_BARRIER Barrier{};
  Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  Barrier.Transition.pResource = Output.Get();
  Barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
  Barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
  List->ResourceBarrier(1, &Barrier);
  List->CopyBufferRegion(Readback.Get(), 0, Output.Get(), 0, sizeof(UINT));
  std::swap(Barrier.Transition.StateBefore, Barrier.Transition.StateAfter);
  List->ResourceBarrier(1, &Barrier);
  Result = report("Recover dispatch workspace recording Close", List->Close());
  if (FAILED(Result))
    return Result;
  for (UINT Replay = 1; Replay <= 4; ++Replay) {
    void *Data = nullptr;
    D3D12_RANGE NoRead{0, 0};
    Result = Input->Map(0, &NoRead, &Data);
    if (FAILED(Result))
      return report("Map workspace replay input", Result);
    UINT Expected = 0x1a2b3c00 + Replay;
    std::memcpy(Data, &Expected, sizeof(Expected));
    Input->Unmap(0, nullptr);
    if (Replay == 4) {
      Result =
          report("Hold final workspace replay", Queue->Wait(Gate.Get(), 1));
      if (FAILED(Result))
        return Result;
    }
    ID3D12CommandList *Lists[] = {List.Get()};
    Queue->ExecuteCommandLists(1, Lists);
    if (Replay == 4) {
      List.Reset();
      Allocator.Reset();
      Pipeline.Reset();
      Result = report("Release held workspace replay", Gate->Signal(1));
      if (FAILED(Result))
        return Result;
    }
    Result = waitQueue(Queue.Get(), Completion.Get(), Replay);
    if (FAILED(Result))
      return Result;
    D3D12_RANGE ReadRange{0, sizeof(UINT)};
    Result = Readback->Map(0, &ReadRange, &Data);
    if (FAILED(Result))
      return report("Map workspace replay readback", Result);
    UINT Actual = 0;
    std::memcpy(&Actual, Data, sizeof(Actual));
    Readback->Unmap(0, &NoRead);
    if (Actual != Expected)
      return report("Workspace replay scalar mismatch", E_FAIL);
  }
  return report("Dispatch workspace recovery and held replay",
                Device->GetDeviceRemovedReason());
}

HRESULT createAdmissionRoot(ID3D12Device *Device,
                            ComPtr<ID3D12RootSignature> &Root) {
  D3D12_DESCRIPTOR_RANGE Ranges[6]{};
  Ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
  Ranges[0].NumDescriptors = 128;
  Ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
  Ranges[1].NumDescriptors = 1;
  Ranges[1].OffsetInDescriptorsFromTableStart = 128;
  for (UINT I = 0; I < 4; ++I) {
    Ranges[I + 2].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    Ranges[I + 2].NumDescriptors = 1;
    Ranges[I + 2].RegisterSpace = I + 1;
    Ranges[I + 2].OffsetInDescriptorsFromTableStart = 129 + I;
  }
  D3D12_ROOT_PARAMETER Table{};
  Table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  Table.DescriptorTable = {6, Ranges};
  D3D12_ROOT_SIGNATURE_DESC Desc{};
  Desc.NumParameters = 1;
  Desc.pParameters = &Table;
  ComPtr<ID3DBlob> Blob, Errors;
  HRESULT Result =
      report("Serialize admission shader root",
             D3D12SerializeRootSignature(&Desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                         &Blob, &Errors));
  if (FAILED(Result))
    return Result;
  return report("Create admission shader root",
                Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                            Blob->GetBufferSize(),
                                            IID_PPV_ARGS(&Root)));
}

#ifdef FEME_BOOTSTRAP_WARP_COMPILER_SERVICE
HRESULT exerciseServiceDispatchAdmission(ID3D12Device *Device) {
  ComPtr<ID3D12RootSignature> Root;
  HRESULT Result = createAdmissionRoot(Device, Root);
  if (FAILED(Result))
    return Result;
  for (const auto &[Tail, Target, Label] :
       {std::tuple{RuntimeWorkspaceTailBytes, RuntimeWorkspaceCloseBytes,
                   "Over-cap service dispatch workspace Close"},
        std::tuple{CompilerWorkspaceTailBytes, CompilerWorkspaceCloseBytes,
                   "Over-cap service compiler workspace Close"},
        std::tuple{CpuDispatchHeapTailBytes, CpuDispatchHeapCloseBytes,
                   "Over-cap service CPU dispatch heap Close"}}) {
    Result = exerciseDispatchWorkspaceAdmission(
        Device, Root.Get(), Tail, Target, Label, /*SharedPressure=*/true);
    if (FAILED(Result))
      return Result;
  }
  if (GetModuleHandleW(L"feme_warp_compiler.dll"))
    return report("Unexpected in-process compiler after dispatch recovery",
                  E_FAIL);
  std::puts("Service dispatch admission: three denials and held replays PASS");
  return S_OK;
}
#endif

HRESULT exerciseResidencyAtLimit(ID3D12Device *Device, ID3D12Resource *Resource,
                                 HANDLE Event) {
  const auto Bytes = static_cast<SIZE_T>(Resource->GetDesc().Width);
  const auto Address = Resource->GetGPUVirtualAddress();
  D3D12_RANGE None{0, 0}, Full{0, Bytes};
  void *Data = nullptr;
  HRESULT Result = Resource->Map(0, &None, &Data);
  if (FAILED(Result))
    return report("Map metadata-limit residency payload", Result);
  if (Data)
    std::memset(Data, 0x6b, Bytes);
  Resource->Unmap(0, &Full);
  if (!Data)
    return report("Missing metadata-limit residency payload", E_FAIL);
  std::array<ID3D12Pageable *, 1024> Objects;
  Objects.fill(Resource);
  Result = Device->MakeResident(UINT(Objects.size()), Objects.data());
  if (SUCCEEDED(Result))
    Result = Device->Evict(UINT(Objects.size()), Objects.data());
  if (FAILED(Result))
    return report("Synchronous metadata-limit residency", Result);
  ComPtr<ID3D12Device3> Extended;
  ComPtr<ID3D12Fence> Fence;
  Result = Device->QueryInterface(IID_PPV_ARGS(&Extended));
  if (SUCCEEDED(Result))
    Result =
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Fence));
  if (FAILED(Result))
    return report("Create metadata-limit paging fence", Result);
  if (!ResetEvent(Event))
    return report("Reset metadata-limit paging event",
                  HRESULT_FROM_WIN32(GetLastError()));
  Result = Extended->EnqueueMakeResident(D3D12_RESIDENCY_FLAG_DENY_OVERBUDGET,
                                         UINT(Objects.size()), Objects.data(),
                                         Fence.Get(), 1);
  if (SUCCEEDED(Result))
    Result = Fence->SetEventOnCompletion(1, Event);
  if (FAILED(Result))
    return report("Enqueue metadata-limit residency", Result);
  if (WaitForSingleObject(Event, 30000) != WAIT_OBJECT_0 ||
      Fence->GetCompletedValue() != 1)
    return report("Metadata-limit paging fence did not complete", E_FAIL);
  Result = Device->Evict(UINT(Objects.size()), Objects.data());
  if (FAILED(Result))
    return report("Balance metadata-limit queued residency", Result);
  Result = Resource->Map(0, &Full, &Data);
  if (FAILED(Result))
    return report("Map metadata-limit resident payload", Result);
  const auto *Payload = static_cast<const unsigned char *>(Data);
  bool Valid = Payload && Resource->GetGPUVirtualAddress() == Address;
  for (SIZE_T I = 0; Valid && I < Bytes; ++I)
    Valid = Payload[I] == 0x6b;
  Resource->Unmap(0, &None);
  if (!Valid)
    return report("Metadata-limit residency changed payload or GPUVA", E_FAIL);
  return report("Residency operations at metadata limit",
                Device->GetDeviceRemovedReason());
}

HRESULT exerciseMemoryAdmission(ID3D12Device *Device, IDXGIAdapter *Adapter) {
  if (!SetEnvironmentVariableW(L"FEME_WARP_MEMORY_BUDGET_BYTES", L"1"))
    return report("Change environment after budget initialization",
                  HRESULT_FROM_WIN32(GetLastError()));
  ComPtr<ID3D12Device> Other;
  HRESULT Result = report(
      "Create second admission device interface",
      D3D12CreateDevice(Adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&Other)));
  if (FAILED(Result))
    return Result;
  D3D12_HEAP_PROPERTIES Heap{};
  Heap.Type = D3D12_HEAP_TYPE_UPLOAD;
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Desc.Width = 2 * 1024 * 1024;
  Desc.Height = Desc.DepthOrArraySize = Desc.MipLevels = 1;
  Desc.SampleDesc.Count = 1;
  Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ComPtr<ID3D12Resource> First, Second;
  auto Create = [&](ID3D12Device *Owner, ComPtr<ID3D12Resource> &Resource) {
    return Owner->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Desc,
                                          D3D12_RESOURCE_STATE_GENERIC_READ,
                                          nullptr, IID_PPV_ARGS(&Resource));
  };
  // Accounted startup JIT pages change the baseline; use bounded public
  // allocations to size holders without reading the driver's ledger.
  auto CalibrateHolder = [&](UINT64 Slack) -> HRESULT {
    UINT64 Low = 0, High = 4 * 1024 * 1024;
    for (unsigned I = 0; I < 23 && Low < High; ++I) {
      Desc.Width = Low + (High - Low + 1) / 2;
      ComPtr<ID3D12Resource> Candidate;
      HRESULT Created = Create(Device, Candidate);
      if (Device->GetDeviceRemovedReason() != S_OK)
        return report("Holder calibration removed the device", E_FAIL);
      if (Created == S_OK && Candidate)
        Low = Desc.Width;
      else if (Created == E_OUTOFMEMORY && !Candidate)
        High = Desc.Width - 1;
      else
        return report("Unexpected holder calibration result",
                      FAILED(Created) ? Created : E_UNEXPECTED);
    }
    if (Low != High || Low <= Slack)
      return report("Holder calibration did not converge", E_FAIL);
    Desc.Width = Low - Slack;
    std::printf("Calibrated admission holder: bytes=%llu slack=%llu\n",
                static_cast<unsigned long long>(Desc.Width),
                static_cast<unsigned long long>(Slack));
    return S_OK;
  };
  Result = report("Admit first half-budget resource", Create(Device, First));
  if (FAILED(Result))
    return Result;
  void *Mapped = nullptr;
  D3D12_RANGE NoRead{0, 0};
  Result = First->Map(0, &NoRead, &Mapped);
  if (FAILED(Result))
    return report("Map admission resource", Result);
  auto *Words = static_cast<UINT *>(Mapped);
  Words[0] = 0x12345678;
  Words[Desc.Width / sizeof(UINT) - 1] = 0xabcdef01;
  auto Denied = [&] {
    HRESULT Rejected = report("Over-cap allocation through second interface",
                              Create(Other.Get(), Second));
    HRESULT FirstReason = report("First admission device removal reason",
                                 Device->GetDeviceRemovedReason());
    HRESULT SecondReason = report("Second admission device removal reason",
                                  Other->GetDeviceRemovedReason());
    if (Rejected != E_OUTOFMEMORY || Second || FirstReason != S_OK ||
        SecondReason != S_OK)
      return report("Budget denial was not clean public out-of-memory", E_FAIL);
    if (Words[0] != 0x12345678 ||
        Words[Desc.Width / sizeof(UINT) - 1] != 0xabcdef01)
      return report("Budget denial corrupted retained storage", E_FAIL);
    return S_OK;
  };
  Result = Denied();
  if (FAILED(Result))
    return Result;
  ID3D12Pageable *Pageable = First.Get();
  Result = report("Evict admission resource", Device->Evict(1, &Pageable));
  if (FAILED(Result) || FAILED(Result = Denied()))
    return Result;
  Result = report("Remake admission resource resident",
                  Device->MakeResident(1, &Pageable));
  if (FAILED(Result))
    return Result;
  First->Unmap(0, nullptr);
  First.Reset();
  Result = report("Recover admission after backing retirement",
                  Create(Other.Get(), Second));
  if (FAILED(Result))
    return Result;
  Second.Reset();
  Heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  Result =
      report("Create shared admission resource",
             Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_SHARED,
                                             &Desc, D3D12_RESOURCE_STATE_COMMON,
                                             nullptr, IID_PPV_ARGS(&First)));
  if (FAILED(Result))
    return Result;
  HANDLE Shared = nullptr;
  Result = report("Export admission resource",
                  Device->CreateSharedHandle(First.Get(), nullptr, GENERIC_ALL,
                                             nullptr, &Shared));
  if (FAILED(Result))
    return Result;
  HRESULT Opened =
      report("Over-cap shared import",
             Other->OpenSharedHandle(Shared, IID_PPV_ARGS(&Second)));
  HRESULT Reason = report("Shared admission removal reason",
                          Other->GetDeviceRemovedReason());
  if (Opened != E_OUTOFMEMORY || Second || Reason != S_OK) {
    if (!CloseHandle(Shared))
      report("Close admission shared handle",
             HRESULT_FROM_WIN32(GetLastError()));
    return report("Shared budget denial was not clean out-of-memory", E_FAIL);
  }
  First.Reset();
  Result = report("Recover import after source retirement",
                  Other->OpenSharedHandle(Shared, IID_PPV_ARGS(&Second)));
  if (!CloseHandle(Shared))
    return report("Close admission shared handle",
                  HRESULT_FROM_WIN32(GetLastError()));
  if (FAILED(Result))
    return Result;
  Second.Reset();
  D3D12_DESCRIPTOR_HEAP_DESC Descriptors{};
  Descriptors.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  Descriptors.NumDescriptors = 100000;
  ComPtr<ID3D12DescriptorHeap> DescriptorHeap;
  Result = report("Over-cap descriptor storage",
                  Device->CreateDescriptorHeap(&Descriptors,
                                               IID_PPV_ARGS(&DescriptorHeap)));
  if (Result != E_OUTOFMEMORY || DescriptorHeap ||
      Device->GetDeviceRemovedReason() != S_OK)
    return report("Descriptor denial was not clean out-of-memory", E_FAIL);
  Descriptors.NumDescriptors = 2;
  Result = report("Recover descriptor admission",
                  Device->CreateDescriptorHeap(&Descriptors,
                                               IID_PPV_ARGS(&DescriptorHeap)));
  if (FAILED(Result))
    return Result;
  DescriptorHeap.Reset();
  D3D12_QUERY_HEAP_DESC Queries{};
  Queries.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
  Queries.Count = 1000000;
  ComPtr<ID3D12QueryHeap> QueryHeap;
  Result = report("Over-cap query storage",
                  Device->CreateQueryHeap(&Queries, IID_PPV_ARGS(&QueryHeap)));
  if (Result != E_OUTOFMEMORY || QueryHeap ||
      Device->GetDeviceRemovedReason() != S_OK)
    return report("Query denial was not clean out-of-memory", E_FAIL);
  Queries.Count = 4;
  Result = report("Recover query admission",
                  Device->CreateQueryHeap(&Queries, IID_PPV_ARGS(&QueryHeap)));
  if (FAILED(Result))
    return Result;
  QueryHeap.Reset();
  // Keep one heap above half of the remaining budget so a second cannot fit
  // while the first heap's storage stays retained by a closed recording.
  UINT QueryCapacity = 0, QuerySlotBytes = 0;
  Result = measureQuerySlotBytes(Device, QuerySlotBytes);
  if (SUCCEEDED(Result))
    Result = queryAdmissionCapacity(Device, QueryCapacity, 1u << 22);
  if (FAILED(Result))
    return Result;
  // Fixed query windows below were sized in 16-byte slots; keep their bytes.
  auto QueryWindow = [&](UINT SixteenByteSlots) {
    return UINT((UINT64(SixteenByteSlots) * 16 + QuerySlotBytes / 2) /
                QuerySlotBytes);
  };
  Queries.Count = QueryCapacity / 4 * 3;
  Result = report("Admit retained query storage",
                  Device->CreateQueryHeap(&Queries, IID_PPV_ARGS(&QueryHeap)));
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12CommandAllocator> QueryAllocator;
  ComPtr<ID3D12GraphicsCommandList> QueryList;
  Result = Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                          IID_PPV_ARGS(&QueryAllocator));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                       QueryAllocator.Get(), nullptr,
                                       IID_PPV_ARGS(&QueryList));
  if (FAILED(Result))
    return report("Create query retention recording", Result);
  QueryList->EndQuery(QueryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
  Result = QueryList->Close();
  if (FAILED(Result))
    return report("Close query retention recording", Result);
  QueryHeap.Reset();
  Result = report("Retained query storage remains charged",
                  Device->CreateQueryHeap(&Queries, IID_PPV_ARGS(&QueryHeap)));
  if (Result != E_OUTOFMEMORY || QueryHeap ||
      Device->GetDeviceRemovedReason() != S_OK)
    return report("Recorded query storage escaped admission accounting",
                  E_FAIL);
  QueryList.Reset();
  QueryAllocator.Reset();
  Result = report("Recover query admission after recording retirement",
                  Device->CreateQueryHeap(&Queries, IID_PPV_ARGS(&QueryHeap)));
  if (FAILED(Result))
    return Result;
  QueryHeap.Reset();
  Heap.Type = D3D12_HEAP_TYPE_UPLOAD;
  Result = CalibrateHolder(65536);
  if (FAILED(Result))
    return Result;
  UINT64 RootHolderBase = Desc.Width + 65536;
  if (RootHolderBase <= 4 * 65536)
    return report("Insufficient bounded root admission allowance", E_FAIL);
  Result = report("Admit root budget holder", Create(Device, First));
  if (FAILED(Result))
    return Result;
  D3D12_STATIC_SAMPLER_DESC StaticSampler{};
  StaticSampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
  StaticSampler.AddressU = StaticSampler.AddressV = StaticSampler.AddressW =
      D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  StaticSampler.MaxAnisotropy = 1;
  StaticSampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
  StaticSampler.MaxLOD = D3D12_FLOAT32_MAX;
  D3D12_ROOT_SIGNATURE_DESC RootDesc{};
  RootDesc.NumStaticSamplers = 1;
  RootDesc.pStaticSamplers = &StaticSampler;
  ComPtr<ID3DBlob> RootBytes;
  auto SerializeRoot = [&] {
    return D3D12SerializeRootSignature(&RootDesc, D3D_ROOT_SIGNATURE_VERSION_1,
                                       RootBytes.ReleaseAndGetAddressOf(),
                                       nullptr);
  };
  Result = report("Serialize admission root signature", SerializeRoot());
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12RootSignature> Root, OtherRoot;
  auto CreateRoot = [&](ComPtr<ID3D12RootSignature> &Output) {
    return Device->CreateRootSignature(0, RootBytes->GetBufferPointer(),
                                       RootBytes->GetBufferSize(),
                                       IID_PPV_ARGS(&Output));
  };
  Result = report("Over-cap root and static sampler storage", CreateRoot(Root));
  if (Result != E_OUTOFMEMORY || Root ||
      Device->GetDeviceRemovedReason() != S_OK)
    return report("Root denial was not clean out-of-memory", E_FAIL);
  First.Reset();
  Result =
      report("Recover root and static sampler admission", CreateRoot(Root));
  if (FAILED(Result))
    return Result;
  Desc.Width = RootHolderBase - 3 * 65536;
  Result = report("Admit shared static sampler budget holder",
                  Create(Device, First));
  if (FAILED(Result))
    return Result;
  StaticSampler.ShaderRegister = 1;
  Result = report("Serialize second admission root", SerializeRoot());
  if (FAILED(Result))
    return Result;
  Result =
      report("Share charged static sampler registry", CreateRoot(OtherRoot));
  if (FAILED(Result))
    return Result;
  Root.Reset();
  Desc.Width = 2 * 65536;
  Result = report("Retained static sampler registry remains charged",
                  Create(Device, Second));
  if (Result != E_OUTOFMEMORY || Second ||
      Device->GetDeviceRemovedReason() != S_OK)
    return report("Shared static sampler storage escaped accounting", E_FAIL);
  OtherRoot.Reset();
  Result = report("Recover after last static sampler root retirement",
                  Create(Device, Second));
  if (FAILED(Result))
    return Result;
  First.Reset();
  Second.Reset();
  constexpr char AdmissionShader[] = R"(
ByteAddressBuffer input[128] : register(t0);
ByteAddressBuffer extra1 : register(t0, space1);
ByteAddressBuffer extra2 : register(t0, space2);
ByteAddressBuffer extra3 : register(t0, space3);
ByteAddressBuffer extra4 : register(t0, space4);
RWByteAddressBuffer output : register(u0);
[numthreads(1,1,1)] void main() {
  uint value = extra1.Load(0) + extra2.Load(0) +
               extra3.Load(0) + extra4.Load(0);
  [unroll] for (uint i = 0; i < 128; ++i)
    value += input[i].Load(0);
  output.Store(0, value);
}
)";
  ComPtr<ID3DBlob> AdmissionBytecode, AdmissionErrors;
  Result = report("Compile admission shader",
                  D3DCompile(AdmissionShader, sizeof(AdmissionShader) - 1,
                             "admission", nullptr, nullptr, "main", "cs_5_1", 0,
                             0, &AdmissionBytecode, &AdmissionErrors));
  if (FAILED(Result))
    return Result;
  constexpr char GroupSharedAdmissionShader[] = R"(
groupshared uint sharedValues[8192];
RWByteAddressBuffer output : register(u0);
[numthreads(2,1,1)] void main(uint local : SV_GroupIndex) {
  uint base = output.Load(0) & 8191;
  sharedValues[(base + local) & 8191] = base + local;
  GroupMemoryBarrierWithGroupSync();
  output.Store(4 + local * 4, sharedValues[(base + 1 - local) & 8191]);
}
)";
  ComPtr<ID3DBlob> GroupSharedAdmissionBytecode;
  Result = report("Compile groupshared admission shader",
                  D3DCompile(GroupSharedAdmissionShader,
                             sizeof(GroupSharedAdmissionShader) - 1,
                             "groupshared-admission", nullptr, nullptr, "main",
                             "cs_5_1", 0, 0, &GroupSharedAdmissionBytecode,
                             &AdmissionErrors));
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12RootSignature> AdmissionRoot;
  Result = createAdmissionRoot(Device, AdmissionRoot);
  if (FAILED(Result))
    return Result;
  D3D12_DESCRIPTOR_HEAP_DESC ShaderWindowDesc{};
  // Admit compiler/manager metadata while denying the first mapped JIT block.
  ShaderWindowDesc.NumDescriptors = 128;
  ComPtr<ID3D12DescriptorHeap> ShaderWindow;
  Result = report("Admit shader metadata window",
                  Device->CreateDescriptorHeap(&ShaderWindowDesc,
                                               IID_PPV_ARGS(&ShaderWindow)));
  if (FAILED(Result))
    return Result;
  D3D12_COMPUTE_PIPELINE_STATE_DESC AdmissionPipelineDesc{};
  AdmissionPipelineDesc.pRootSignature = AdmissionRoot.Get();
  AdmissionPipelineDesc.CS = {AdmissionBytecode->GetBufferPointer(),
                              AdmissionBytecode->GetBufferSize()};
  Queries.Count = QueryWindow(9);
  Result = report("Admit compiler quota alignment query storage",
                  Device->CreateQueryHeap(&Queries, IID_PPV_ARGS(&QueryHeap)));
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12Resource> CodeWindow;
  Desc.Width = 4 * 65536;
  Result = report("Admit JIT mapping window", Create(Device, CodeWindow));
  if (FAILED(Result))
    return Result;
  D3D12_COMMAND_QUEUE_DESC QueueDesc{};
  ComPtr<ID3D12CommandQueue> StackWindow;
  Result = report(
      "Admit queue worker stack window",
      Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&StackWindow)));
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12CommandAllocator> RecordingAllocator;
  Result =
      report("Admit query recording allocator",
             Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                            IID_PPV_ARGS(&RecordingAllocator)));
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12GraphicsCommandList> RecordingList;
  auto CreateRecordingList = [&] {
    return Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                     RecordingAllocator.Get(), nullptr,
                                     IID_PPV_ARGS(&RecordingList));
  };
  Result = report("Admit query recording list", CreateRecordingList());
  if (FAILED(Result))
    return Result;
  D3D12_DESCRIPTOR_RANGE PayloadRanges[128]{};
  for (UINT I = 0; I < 128; ++I) {
    PayloadRanges[I].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    PayloadRanges[I].NumDescriptors = 1;
    PayloadRanges[I].BaseShaderRegister = I;
    PayloadRanges[I].OffsetInDescriptorsFromTableStart =
        D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
  }
  D3D12_ROOT_PARAMETER PayloadParameter{};
  PayloadParameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  PayloadParameter.DescriptorTable = {128, PayloadRanges};
  D3D12_ROOT_SIGNATURE_DESC PayloadDesc{};
  PayloadDesc.NumParameters = 1;
  PayloadDesc.pParameters = &PayloadParameter;
  ComPtr<ID3DBlob> PayloadBlob, PayloadErrors;
  Result = report("Serialize root snapshot admission signature",
                  D3D12SerializeRootSignature(&PayloadDesc,
                                              D3D_ROOT_SIGNATURE_VERSION_1,
                                              &PayloadBlob, &PayloadErrors));
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12RootSignature> PayloadRoot;
  Result =
      report("Admit root snapshot signature",
             Device->CreateRootSignature(0, PayloadBlob->GetBufferPointer(),
                                         PayloadBlob->GetBufferSize(),
                                         IID_PPV_ARGS(&PayloadRoot)));
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12CommandAllocator> PayloadAllocator;
  Result =
      report("Admit root snapshot allocator",
             Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                            IID_PPV_ARGS(&PayloadAllocator)));
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12GraphicsCommandList> PayloadList;
  auto CreatePayloadList = [&] {
    return Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                     PayloadAllocator.Get(), nullptr,
                                     IID_PPV_ARGS(&PayloadList));
  };
  Result = report("Admit root snapshot list", CreatePayloadList());
  if (FAILED(Result))
    return Result;
  Result = CalibrateHolder(65536);
  if (FAILED(Result))
    return Result;
  Result =
      report("Admit command metadata budget holder", Create(Device, First));
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12Device4> ListDevice;
  Result = Device->QueryInterface(IID_PPV_ARGS(&ListDevice));
  if (FAILED(Result))
    return report("Query closed-list admission interface", Result);
  std::vector<ComPtr<ID3D12GraphicsCommandList>> AdmittedLists;
  ComPtr<ID3D12GraphicsCommandList> ClosedList;
  for (UINT I = 0; I < 32; ++I) {
    Result = ListDevice->CreateCommandList1(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                            D3D12_COMMAND_LIST_FLAG_NONE,
                                            IID_PPV_ARGS(&ClosedList));
    if (FAILED(Result))
      break;
    if (!ClosedList)
      return report("Closed-list admission returned an empty object",
                    E_UNEXPECTED);
    AdmittedLists.push_back(std::move(ClosedList));
  }
  report("Over-cap closed command-list metadata", Result);
  if (Result != E_OUTOFMEMORY || ClosedList || AdmittedLists.empty() ||
      Device->GetDeviceRemovedReason() != S_OK)
    return report("Command-list denial was not clean out-of-memory", E_FAIL);
  D3D12_INDIRECT_ARGUMENT_DESC Argument{};
  Argument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
  D3D12_COMMAND_SIGNATURE_DESC SignatureDesc{};
  SignatureDesc.ByteStride = 3 * sizeof(UINT);
  SignatureDesc.NumArgumentDescs = 1;
  SignatureDesc.pArgumentDescs = &Argument;
  std::vector<ComPtr<ID3D12CommandSignature>> AdmittedSignatures;
  ComPtr<ID3D12CommandSignature> Signature;
  for (UINT I = 0; I < 16; ++I) {
    Result = Device->CreateCommandSignature(&SignatureDesc, nullptr,
                                            IID_PPV_ARGS(&Signature));
    if (FAILED(Result))
      break;
    if (!Signature)
      return report("Signature admission returned an empty object",
                    E_UNEXPECTED);
    AdmittedSignatures.push_back(std::move(Signature));
  }
  report("Over-cap command-signature metadata", Result);
  if (Result != E_OUTOFMEMORY || Signature ||
      Device->GetDeviceRemovedReason() != S_OK)
    return report("Signature denial was not clean out-of-memory", E_FAIL);
  HANDLE FenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!FenceEvent)
    return report("Create metadata-limit fence event",
                  HRESULT_FROM_WIN32(GetLastError()));
  Result = exerciseMultipleFenceEvents(Device, StackWindow.Get(), FenceEvent);
  if (SUCCEEDED(Result))
    Result = exerciseResidencyAtLimit(Device, First.Get(), FenceEvent);
  if (!CloseHandle(FenceEvent))
    Result = report("Close metadata-limit fence event",
                    HRESULT_FROM_WIN32(GetLastError()));
  if (FAILED(Result))
    return Result;
  Result = report("Runtime-owned fence operations at metadata limit",
                  Device->GetDeviceRemovedReason());
  if (FAILED(Result))
    return Result;
  std::vector<ComPtr<ID3D12CommandQueue>> AdmittedQueues;
  ComPtr<ID3D12CommandQueue> Queue;
  for (UINT I = 0; I < 8; ++I) {
    Result = Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue));
    if (FAILED(Result))
      break;
    if (!Queue)
      return report("Queue admission returned an empty object", E_UNEXPECTED);
    AdmittedQueues.push_back(std::move(Queue));
  }
  report("Over-cap command-queue metadata", Result);
  if (Result != E_OUTOFMEMORY || Queue ||
      Device->GetDeviceRemovedReason() != S_OK)
    return report("Queue denial was not clean out-of-memory", E_FAIL);
  std::printf(
      "Admitted metadata controls: lists=%zu signatures=%zu queues=%zu\n",
      AdmittedLists.size(), AdmittedSignatures.size(), AdmittedQueues.size());
  ShaderWindow.Reset();
  Result = report("Over-cap queue worker stack reservation",
                  Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue)));
  if (Result != E_OUTOFMEMORY || Queue ||
      Device->GetDeviceRemovedReason() != S_OK)
    return report("Worker stack denial was not clean out-of-memory", E_FAIL);
  ComPtr<ID3D12PipelineState> AdmissionPipeline;
  Result =
      report("Over-cap JIT mapped storage",
             Device->CreateComputePipelineState(
                 &AdmissionPipelineDesc, IID_PPV_ARGS(&AdmissionPipeline)));
  if (Result != E_OUTOFMEMORY || AdmissionPipeline ||
      Device->GetDeviceRemovedReason() != S_OK)
    return report("JIT mapping denial was not clean out-of-memory", E_FAIL);
  CodeWindow.Reset();
  QueryHeap.Reset();
  Queries.Count = QueryWindow(8419);
  Result = report("Admit recording quota alignment query storage",
                  Device->CreateQueryHeap(&Queries, IID_PPV_ARGS(&QueryHeap)));
  if (FAILED(Result))
    return Result;
  for (UINT I = 0; I < 256; ++I)
    RecordingList->EndQuery(QueryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
  Result =
      report("Over-cap query command recording Close", RecordingList->Close());
  if (Result != E_OUTOFMEMORY || Device->GetDeviceRemovedReason() != S_OK)
    return report("Recording denial was not clean out-of-memory", E_FAIL);
  PayloadList->SetComputeRootSignature(PayloadRoot.Get());
  Result =
      report("Over-cap root snapshot recording Close", PayloadList->Close());
  if (Result != E_OUTOFMEMORY || Device->GetDeviceRemovedReason() != S_OK)
    return report("Root snapshot denial was not clean out-of-memory", E_FAIL);
  PayloadList.Reset();
  RecordingList.Reset();
  Result = report("Recover allocator after failed recording destruction",
                  RecordingAllocator->Reset());
  if (FAILED(Result))
    return Result;
  Result = report("Recover new list after failed recording destruction",
                  CreateRecordingList());
  if (FAILED(Result))
    return Result;
  RecordingList->EndQuery(QueryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
  Result = report("Recover query recording Close", RecordingList->Close());
  if (FAILED(Result))
    return Result;
  RecordingList.Reset();
  Result = report("Recover allocator after failed root snapshot destruction",
                  PayloadAllocator->Reset());
  if (FAILED(Result))
    return Result;
  Result = report("Recover new list after failed root snapshot destruction",
                  CreatePayloadList());
  if (FAILED(Result))
    return Result;
  PayloadList->SetComputeRootSignature(PayloadRoot.Get());
  PayloadList->SetComputeRootSignature(nullptr);
  Result =
      report("Recover root snapshot recording Close", PayloadList->Close());
  if (FAILED(Result))
    return Result;
  Result = report("Reset allocator before barrier admission",
                  RecordingAllocator->Reset());
  if (FAILED(Result))
    return Result;
  Result = report("Admit barrier recording list", CreateRecordingList());
  if (FAILED(Result))
    return Result;
  D3D12_RESOURCE_BARRIER RecordingBarrier{};
  RecordingBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  for (UINT I = 0; I < 256; ++I)
    RecordingList->ResourceBarrier(1, &RecordingBarrier);
  Result = report("Over-cap barrier command recording Close",
                  RecordingList->Close());
  if (Result != E_OUTOFMEMORY || Device->GetDeviceRemovedReason() != S_OK)
    return report("Barrier denial was not clean out-of-memory", E_FAIL);
  RecordingList.Reset();
  Result = report("Recover allocator after failed barrier destruction",
                  RecordingAllocator->Reset());
  if (FAILED(Result))
    return Result;
  Result = report("Recover new list after failed barrier destruction",
                  CreateRecordingList());
  if (FAILED(Result))
    return Result;
  RecordingList->ResourceBarrier(1, &RecordingBarrier);
  Result = report("Recover barrier recording Close", RecordingList->Close());
  if (FAILED(Result))
    return Result;
  RecordingList.Reset();
  QueryHeap.Reset();
  D3D12_COMPUTE_PIPELINE_STATE_DESC GroupSharedPipelineDesc{};
  GroupSharedPipelineDesc.pRootSignature = AdmissionRoot.Get();
  GroupSharedPipelineDesc.CS = {
      GroupSharedAdmissionBytecode->GetBufferPointer(),
      GroupSharedAdmissionBytecode->GetBufferSize()};
  ComPtr<ID3D12PipelineState> GroupSharedPipeline;
  // Creation reserves the 32 KiB groupshared owner after its code and
  // reflection charges, which drift with code generation. Locate the last
  // admitted creation and deny in the middle of the groupshared reservation.
  constexpr UINT GroupSharedBytes = 8192 * sizeof(UINT);
  UINT GroupSharedCapacity = 0;
  Result = queryAdmissionCapacity(Device, GroupSharedCapacity, 1u << 22);
  if (FAILED(Result))
    return Result;
  auto TryGroupShared = [&](UINT Count) -> HRESULT {
    QueryHeap.Reset();
    Queries.Count = Count;
    HRESULT Created =
        Device->CreateQueryHeap(&Queries, IID_PPV_ARGS(&QueryHeap));
    if (FAILED(Created))
      return report("Locate groupshared workspace boundary", Created);
    Created = Device->CreateComputePipelineState(
        &GroupSharedPipelineDesc, IID_PPV_ARGS(&GroupSharedPipeline));
    bool Empty = !GroupSharedPipeline;
    GroupSharedPipeline.Reset();
    if (Device->GetDeviceRemovedReason() != S_OK ||
        !(Created == S_OK && !Empty) && !(Created == E_OUTOFMEMORY && Empty))
      return report("Groupshared workspace boundary was not clean", E_FAIL);
    return Created;
  };
  UINT GroupSharedAdmitted = 1, GroupSharedDenied = GroupSharedCapacity;
  Result = TryGroupShared(GroupSharedAdmitted);
  if (FAILED(Result) && Result != E_OUTOFMEMORY)
    return Result;
  // The worker route's parent-side charges can exceed the remaining budget
  // on their own; any window then yields the required clean denial.
  if (Result == E_OUTOFMEMORY)
    GroupSharedAdmitted = GroupSharedDenied = 0;
  while (GroupSharedDenied - GroupSharedAdmitted > 1) {
    UINT Count =
        GroupSharedAdmitted + (GroupSharedDenied - GroupSharedAdmitted) / 2;
    Result = TryGroupShared(Count);
    if (Result == S_OK)
      GroupSharedAdmitted = Count;
    else if (Result == E_OUTOFMEMORY)
      GroupSharedDenied = Count;
    else
      return Result;
  }
  QueryHeap.Reset();
  UINT GroupSharedBack = GroupSharedBytes / 2 / QuerySlotBytes + 1;
  if (GroupSharedAdmitted + GroupSharedBack >= GroupSharedCapacity)
    return report("Groupshared workspace boundary outside bounded scan",
                  E_FAIL);
  std::printf("Groupshared workspace boundary: admitted=%u denial=%u\n",
              GroupSharedAdmitted, GroupSharedAdmitted + GroupSharedBack);
  Queries.Count = GroupSharedAdmitted + GroupSharedBack;
  Result = report("Align groupshared workspace quota storage",
                  Device->CreateQueryHeap(&Queries, IID_PPV_ARGS(&QueryHeap)));
  if (FAILED(Result))
    return Result;
  Result =
      report("Over-cap pipeline groupshared workspace",
             Device->CreateComputePipelineState(
                 &GroupSharedPipelineDesc, IID_PPV_ARGS(&GroupSharedPipeline)));
  if (Result != E_OUTOFMEMORY || GroupSharedPipeline ||
      Device->GetDeviceRemovedReason() != S_OK)
    return report("Groupshared denial was not clean out-of-memory", E_FAIL);
  RecordingAllocator.Reset();
  PayloadList.Reset();
  PayloadAllocator.Reset();
  PayloadRoot.Reset();
  AdmittedQueues.clear();
  StackWindow.Reset();
  AdmittedSignatures.clear();
  AdmittedLists.clear();
  QueryHeap.Reset();
  Result = report("Recover command-list admission after metadata retirement",
                  ListDevice->CreateCommandList1(
                      0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                      D3D12_COMMAND_LIST_FLAG_NONE, IID_PPV_ARGS(&ClosedList)));
  if (FAILED(Result))
    return Result;
  ClosedList.Reset();
  Result = report("Recover signature admission after metadata retirement",
                  Device->CreateCommandSignature(&SignatureDesc, nullptr,
                                                 IID_PPV_ARGS(&Signature)));
  if (FAILED(Result))
    return Result;
  Signature.Reset();
  Result = report("Recover queue admission after metadata retirement",
                  Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue)));
  if (FAILED(Result))
    return Result;
  Queue.Reset();
  Result =
      report("Recover compiler admission after metadata retirement",
             Device->CreateComputePipelineState(
                 &AdmissionPipelineDesc, IID_PPV_ARGS(&AdmissionPipeline)));
  if (FAILED(Result))
    return Result;
  AdmissionPipeline.Reset();
  Result =
      report("Recover groupshared pipeline after metadata retirement",
             Device->CreateComputePipelineState(
                 &GroupSharedPipelineDesc, IID_PPV_ARGS(&GroupSharedPipeline)));
  if (FAILED(Result))
    return Result;
  if (!GroupSharedPipeline)
    return report("Groupshared recovery returned an empty pipeline",
                  E_UNEXPECTED);
  GroupSharedPipeline.Reset();
  Result = report("Metadata recovery removal reason",
                  Device->GetDeviceRemovedReason());
  if (FAILED(Result))
    return Result;
  First.Reset();
  Result = exerciseDispatchWorkspaceAdmission(
      Device, AdmissionRoot.Get(), RuntimeWorkspaceTailBytes,
      RuntimeWorkspaceCloseBytes,
      "Over-cap dispatch workspace recording Close");
  if (FAILED(Result))
    return Result;
  Result = exerciseDispatchWorkspaceAdmission(
      Device, AdmissionRoot.Get(), CompilerWorkspaceTailBytes,
      CompilerWorkspaceCloseBytes,
      "Over-cap compiler dispatch workspace recording Close");
  if (FAILED(Result))
    return Result;
  Result = exerciseDispatchWorkspaceAdmission(
      Device, AdmissionRoot.Get(), CpuDispatchHeapTailBytes,
      CpuDispatchHeapCloseBytes, "Over-cap CPU dispatch heap recording Close");
  if (FAILED(Result))
    return Result;
  // Calibrate compiler phases separately: generated mappings vary by target,
  // and changing earlier holders would invalidate the workspace quota cases.
  auto ProbeCompilerQuota = [&](UINT Count) -> HRESULT {
    AdmissionPipeline.Reset();
    QueryHeap.Reset();
    Queries.Count = Count;
    HRESULT Created =
        report("Calibrate compiler quota query storage",
               Device->CreateQueryHeap(&Queries, IID_PPV_ARGS(&QueryHeap)));
    bool QueryCreated = Created == S_OK && QueryHeap;
    if (QueryCreated)
      Created =
          report("Calibrate compiler quota pipeline storage",
                 Device->CreateComputePipelineState(
                     &AdmissionPipelineDesc, IID_PPV_ARGS(&AdmissionPipeline)));
    if (Device->GetDeviceRemovedReason() != S_OK)
      return report("Compiler quota calibration removed the device", E_FAIL);
    if (Created == S_OK && QueryCreated && AdmissionPipeline)
      return S_OK;
    if (Created == E_OUTOFMEMORY && !AdmissionPipeline &&
        (QueryCreated || !QueryHeap))
      return E_OUTOFMEMORY;
    return report("Unexpected compiler quota calibration result",
                  FAILED(Created) && Created != E_OUTOFMEMORY ? Created
                                                              : E_UNEXPECTED);
  };
  Result = ProbeCompilerQuota(1);
  if (Result != S_OK)
    return report("Insufficient bounded compiler calibration allowance",
                  Result == E_OUTOFMEMORY ? E_FAIL : Result);
  constexpr UINT DenialWindow = 64;
  UINT Low = 1, High = 4 * 1024 * 1024 / sizeof(UINT64) - DenialWindow;
  while (Low < High) {
    UINT Middle = Low + (High - Low + 1) / 2;
    Result = ProbeCompilerQuota(Middle);
    if (Result == S_OK)
      Low = Middle;
    else if (Result == E_OUTOFMEMORY)
      High = Middle - 1;
    else
      return Result;
  }
  std::printf("Compiler quota calibration: last-success=%u denial-window=%u\n",
              Low, DenialWindow);
  for (UINT I = 1; I <= DenialWindow; I += 4) {
    Result = ProbeCompilerQuota(Low + I);
    if (Result != E_OUTOFMEMORY || !QueryHeap)
      return report("Compiler denial window was not clean out-of-memory",
                    E_FAIL);
  }
  QueryHeap.Reset();
  Result =
      report("Recover compiler admission after phase calibration",
             Device->CreateComputePipelineState(
                 &AdmissionPipelineDesc, IID_PPV_ARGS(&AdmissionPipeline)));
  if (FAILED(Result))
    return Result;
  if (!AdmissionPipeline)
    return report("Compiler calibration recovery returned an empty pipeline",
                  E_UNEXPECTED);
  AdmissionPipeline.Reset();
  Result = report("Admission recovery removal reason",
                  Other->GetDeviceRemovedReason());
  if (SUCCEEDED(Result))
    std::puts("W2 bounded memory admission PASS");
  return Result;
}

enum class FormatKind : UINT8 { Unorm, Snorm, Uint, Sint, Float, Srgb, Rgb9e5 };

struct FormatChannel {
  UINT8 Offset = 0, Width = 0;
};

// An independent bit-level description of each format the format-support
// probe round-trips; channels are R, G, B, A and width zero means absent.
struct FormatCase {
  const char *Name;
  DXGI_FORMAT Format;
  FormatKind Kind;
  UINT Bytes;
  FormatChannel Channels[4];
  bool Texture, Buffer, UAV;
};

constexpr FormatChannel C8x4[] = {{0, 8}, {8, 8}, {16, 8}, {24, 8}};

constexpr FormatCase FormatCases[] = {
    {"R32G32B32A32_FLOAT",
     DXGI_FORMAT_R32G32B32A32_FLOAT,
     FormatKind::Float,
     16,
     {{0, 32}, {32, 32}, {64, 32}, {96, 32}},
     true,
     true,
     true},
    {"R32G32B32A32_UINT",
     DXGI_FORMAT_R32G32B32A32_UINT,
     FormatKind::Uint,
     16,
     {{0, 32}, {32, 32}, {64, 32}, {96, 32}},
     true,
     true,
     true},
    {"R32G32B32A32_SINT",
     DXGI_FORMAT_R32G32B32A32_SINT,
     FormatKind::Sint,
     16,
     {{0, 32}, {32, 32}, {64, 32}, {96, 32}},
     true,
     true,
     true},
    {"R32G32B32_FLOAT",
     DXGI_FORMAT_R32G32B32_FLOAT,
     FormatKind::Float,
     12,
     {{0, 32}, {32, 32}, {64, 32}},
     true,
     true,
     false},
    {"R32G32B32_UINT",
     DXGI_FORMAT_R32G32B32_UINT,
     FormatKind::Uint,
     12,
     {{0, 32}, {32, 32}, {64, 32}},
     true,
     true,
     false},
    {"R32G32B32_SINT",
     DXGI_FORMAT_R32G32B32_SINT,
     FormatKind::Sint,
     12,
     {{0, 32}, {32, 32}, {64, 32}},
     true,
     true,
     false},
    {"R16G16B16A16_FLOAT",
     DXGI_FORMAT_R16G16B16A16_FLOAT,
     FormatKind::Float,
     8,
     {{0, 16}, {16, 16}, {32, 16}, {48, 16}},
     true,
     true,
     true},
    {"R16G16B16A16_UNORM",
     DXGI_FORMAT_R16G16B16A16_UNORM,
     FormatKind::Unorm,
     8,
     {{0, 16}, {16, 16}, {32, 16}, {48, 16}},
     true,
     true,
     true},
    {"R16G16B16A16_UINT",
     DXGI_FORMAT_R16G16B16A16_UINT,
     FormatKind::Uint,
     8,
     {{0, 16}, {16, 16}, {32, 16}, {48, 16}},
     true,
     true,
     true},
    {"R16G16B16A16_SNORM",
     DXGI_FORMAT_R16G16B16A16_SNORM,
     FormatKind::Snorm,
     8,
     {{0, 16}, {16, 16}, {32, 16}, {48, 16}},
     true,
     true,
     true},
    {"R16G16B16A16_SINT",
     DXGI_FORMAT_R16G16B16A16_SINT,
     FormatKind::Sint,
     8,
     {{0, 16}, {16, 16}, {32, 16}, {48, 16}},
     true,
     true,
     true},
    {"R32G32_FLOAT",
     DXGI_FORMAT_R32G32_FLOAT,
     FormatKind::Float,
     8,
     {{0, 32}, {32, 32}},
     true,
     true,
     true},
    {"R32G32_UINT",
     DXGI_FORMAT_R32G32_UINT,
     FormatKind::Uint,
     8,
     {{0, 32}, {32, 32}},
     true,
     true,
     true},
    {"R32G32_SINT",
     DXGI_FORMAT_R32G32_SINT,
     FormatKind::Sint,
     8,
     {{0, 32}, {32, 32}},
     true,
     true,
     true},
    {"R10G10B10A2_UNORM",
     DXGI_FORMAT_R10G10B10A2_UNORM,
     FormatKind::Unorm,
     4,
     {{0, 10}, {10, 10}, {20, 10}, {30, 2}},
     true,
     true,
     true},
    {"R10G10B10A2_UINT",
     DXGI_FORMAT_R10G10B10A2_UINT,
     FormatKind::Uint,
     4,
     {{0, 10}, {10, 10}, {20, 10}, {30, 2}},
     true,
     true,
     true},
    {"R11G11B10_FLOAT",
     DXGI_FORMAT_R11G11B10_FLOAT,
     FormatKind::Float,
     4,
     {{0, 11}, {11, 11}, {22, 10}},
     true,
     true,
     true},
    {"R8G8B8A8_UNORM",
     DXGI_FORMAT_R8G8B8A8_UNORM,
     FormatKind::Unorm,
     4,
     {C8x4[0], C8x4[1], C8x4[2], C8x4[3]},
     true,
     true,
     true},
    {"R8G8B8A8_UNORM_SRGB",
     DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
     FormatKind::Srgb,
     4,
     {C8x4[0], C8x4[1], C8x4[2], C8x4[3]},
     true,
     false,
     false},
    {"R8G8B8A8_UINT",
     DXGI_FORMAT_R8G8B8A8_UINT,
     FormatKind::Uint,
     4,
     {C8x4[0], C8x4[1], C8x4[2], C8x4[3]},
     true,
     true,
     true},
    {"R8G8B8A8_SNORM",
     DXGI_FORMAT_R8G8B8A8_SNORM,
     FormatKind::Snorm,
     4,
     {C8x4[0], C8x4[1], C8x4[2], C8x4[3]},
     true,
     true,
     true},
    {"R8G8B8A8_SINT",
     DXGI_FORMAT_R8G8B8A8_SINT,
     FormatKind::Sint,
     4,
     {C8x4[0], C8x4[1], C8x4[2], C8x4[3]},
     true,
     true,
     true},
    {"R16G16_FLOAT",
     DXGI_FORMAT_R16G16_FLOAT,
     FormatKind::Float,
     4,
     {{0, 16}, {16, 16}},
     true,
     true,
     true},
    {"R16G16_UNORM",
     DXGI_FORMAT_R16G16_UNORM,
     FormatKind::Unorm,
     4,
     {{0, 16}, {16, 16}},
     true,
     true,
     true},
    {"R16G16_UINT",
     DXGI_FORMAT_R16G16_UINT,
     FormatKind::Uint,
     4,
     {{0, 16}, {16, 16}},
     true,
     true,
     true},
    {"R16G16_SNORM",
     DXGI_FORMAT_R16G16_SNORM,
     FormatKind::Snorm,
     4,
     {{0, 16}, {16, 16}},
     true,
     true,
     true},
    {"R16G16_SINT",
     DXGI_FORMAT_R16G16_SINT,
     FormatKind::Sint,
     4,
     {{0, 16}, {16, 16}},
     true,
     true,
     true},
    {"R32_FLOAT",
     DXGI_FORMAT_R32_FLOAT,
     FormatKind::Float,
     4,
     {{0, 32}},
     true,
     true,
     true},
    {"R32_UINT",
     DXGI_FORMAT_R32_UINT,
     FormatKind::Uint,
     4,
     {{0, 32}},
     true,
     true,
     true},
    {"R32_SINT",
     DXGI_FORMAT_R32_SINT,
     FormatKind::Sint,
     4,
     {{0, 32}},
     true,
     true,
     true},
    {"R8G8_UNORM",
     DXGI_FORMAT_R8G8_UNORM,
     FormatKind::Unorm,
     2,
     {{0, 8}, {8, 8}},
     true,
     true,
     true},
    {"R8G8_UINT",
     DXGI_FORMAT_R8G8_UINT,
     FormatKind::Uint,
     2,
     {{0, 8}, {8, 8}},
     true,
     true,
     true},
    {"R8G8_SNORM",
     DXGI_FORMAT_R8G8_SNORM,
     FormatKind::Snorm,
     2,
     {{0, 8}, {8, 8}},
     true,
     true,
     true},
    {"R8G8_SINT",
     DXGI_FORMAT_R8G8_SINT,
     FormatKind::Sint,
     2,
     {{0, 8}, {8, 8}},
     true,
     true,
     true},
    {"R16_FLOAT",
     DXGI_FORMAT_R16_FLOAT,
     FormatKind::Float,
     2,
     {{0, 16}},
     true,
     true,
     true},
    {"R16_UNORM",
     DXGI_FORMAT_R16_UNORM,
     FormatKind::Unorm,
     2,
     {{0, 16}},
     true,
     true,
     true},
    {"R16_UINT",
     DXGI_FORMAT_R16_UINT,
     FormatKind::Uint,
     2,
     {{0, 16}},
     true,
     true,
     true},
    {"R16_SNORM",
     DXGI_FORMAT_R16_SNORM,
     FormatKind::Snorm,
     2,
     {{0, 16}},
     true,
     true,
     true},
    {"R16_SINT",
     DXGI_FORMAT_R16_SINT,
     FormatKind::Sint,
     2,
     {{0, 16}},
     true,
     true,
     true},
    {"R8_UNORM",
     DXGI_FORMAT_R8_UNORM,
     FormatKind::Unorm,
     1,
     {{0, 8}},
     true,
     true,
     true},
    {"R8_UINT",
     DXGI_FORMAT_R8_UINT,
     FormatKind::Uint,
     1,
     {{0, 8}},
     true,
     true,
     true},
    {"R8_SNORM",
     DXGI_FORMAT_R8_SNORM,
     FormatKind::Snorm,
     1,
     {{0, 8}},
     true,
     true,
     true},
    {"R8_SINT",
     DXGI_FORMAT_R8_SINT,
     FormatKind::Sint,
     1,
     {{0, 8}},
     true,
     true,
     true},
    {"A8_UNORM",
     DXGI_FORMAT_A8_UNORM,
     FormatKind::Unorm,
     1,
     {{}, {}, {}, {0, 8}},
     true,
     false,
     true},
    {"R9G9B9E5_SHAREDEXP",
     DXGI_FORMAT_R9G9B9E5_SHAREDEXP,
     FormatKind::Rgb9e5,
     4,
     {{0, 9}, {9, 9}, {18, 9}},
     true,
     true,
     true},
    {"B5G6R5_UNORM",
     DXGI_FORMAT_B5G6R5_UNORM,
     FormatKind::Unorm,
     2,
     {{11, 5}, {5, 6}, {0, 5}},
     true,
     true,
     true},
    {"B5G5R5A1_UNORM",
     DXGI_FORMAT_B5G5R5A1_UNORM,
     FormatKind::Unorm,
     2,
     {{10, 5}, {5, 5}, {0, 5}, {15, 1}},
     true,
     true,
     true},
    {"B8G8R8A8_UNORM",
     DXGI_FORMAT_B8G8R8A8_UNORM,
     FormatKind::Unorm,
     4,
     {C8x4[2], C8x4[1], C8x4[0], C8x4[3]},
     true,
     true,
     true},
    {"B8G8R8A8_UNORM_SRGB",
     DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,
     FormatKind::Srgb,
     4,
     {C8x4[2], C8x4[1], C8x4[0], C8x4[3]},
     true,
     false,
     false},
    // X8 alpha bytes stay zero, so sampling must substitute one.
    {"B8G8R8X8_UNORM",
     DXGI_FORMAT_B8G8R8X8_UNORM,
     FormatKind::Unorm,
     4,
     {C8x4[2], C8x4[1], C8x4[0]},
     true,
     true,
     false},
    {"B8G8R8X8_UNORM_SRGB",
     DXGI_FORMAT_B8G8R8X8_UNORM_SRGB,
     FormatKind::Srgb,
     4,
     {C8x4[2], C8x4[1], C8x4[0]},
     true,
     false,
     false},
    {"B4G4R4A4_UNORM",
     DXGI_FORMAT_B4G4R4A4_UNORM,
     FormatKind::Unorm,
     2,
     {{8, 4}, {4, 4}, {0, 4}, {12, 4}},
     true,
     true,
     true},
    {"A4B4G4R4_UNORM",
     DXGI_FORMAT_A4B4G4R4_UNORM,
     FormatKind::Unorm,
     2,
     {{12, 4}, {8, 4}, {4, 4}, {0, 4}},
     true,
     true,
     true}};

bool isIntegerFormatKind(FormatKind Kind) {
  return Kind == FormatKind::Uint || Kind == FormatKind::Sint;
}

bool isSampledBCFormat(DXGI_FORMAT Format) {
  switch (Format) {
  case DXGI_FORMAT_BC1_UNORM:
  case DXGI_FORMAT_BC1_UNORM_SRGB:
  case DXGI_FORMAT_BC2_UNORM:
  case DXGI_FORMAT_BC2_UNORM_SRGB:
  case DXGI_FORMAT_BC3_UNORM:
  case DXGI_FORMAT_BC3_UNORM_SRGB:
  case DXGI_FORMAT_BC4_UNORM:
  case DXGI_FORMAT_BC4_SNORM:
  case DXGI_FORMAT_BC5_UNORM:
  case DXGI_FORMAT_BC5_SNORM:
  case DXGI_FORMAT_BC6H_UF16:
  case DXGI_FORMAT_BC6H_SF16:
  case DXGI_FORMAT_BC7_UNORM:
  case DXGI_FORMAT_BC7_UNORM_SRGB:
    return true;
  default:
    return false;
  }
}

UINT32 readTexelBits(const unsigned char *Texel, UINT Offset, UINT Width) {
  UINT64 Bits = 0;
  for (UINT Byte = Offset / 8; Byte <= (Offset + Width - 1) / 8; ++Byte)
    Bits |= UINT64(Texel[Byte]) << (8 * (Byte - Offset / 8));
  Bits >>= Offset % 8;
  return static_cast<UINT32>(Width == 32 ? Bits : Bits & ((1ull << Width) - 1));
}

void writeTexelBits(unsigned char *Texel, UINT Offset, UINT Width,
                    UINT32 Code) {
  for (UINT Bit = 0; Bit < Width; ++Bit)
    if ((Code >> Bit) & 1)
      Texel[(Offset + Bit) / 8] |=
          static_cast<unsigned char>(1u << ((Offset + Bit) % 8));
}

// Decodes an unsigned or signed float with a five-bit biased exponent.
double decodeMiniFloat(UINT32 Code, UINT MantissaBits, bool Signed) {
  UINT32 Exponent = (Code >> MantissaBits) & 31;
  double Mantissa = Code & ((1u << MantissaBits) - 1);
  double Value =
      Exponent ? std::ldexp(1.0 + std::ldexp(Mantissa, -int(MantissaBits)),
                            int(Exponent) - 15)
               : std::ldexp(Mantissa, -14 - int(MantissaBits));
  return Signed && ((Code >> (MantissaBits + 5)) & 1) ? -Value : Value;
}

double decodeFormatChannel(FormatKind Kind, UINT Width, UINT Channel,
                           UINT32 Code) {
  double Max = std::ldexp(1.0, int(Width)) - 1;
  INT32 Signed = Width == 32
                     ? static_cast<INT32>(Code)
                     : static_cast<INT32>(Code << (32 - Width)) >> (32 - Width);
  switch (Kind) {
  case FormatKind::Unorm:
    return Code / Max;
  case FormatKind::Srgb: {
    double Value = Code / Max;
    if (Channel == 3)
      return Value;
    return Value <= 0.04045 ? Value / 12.92
                            : std::pow((Value + 0.055) / 1.055, 2.4);
  }
  case FormatKind::Snorm:
    return std::max(Signed / (std::ldexp(1.0, int(Width) - 1) - 1), -1.0);
  case FormatKind::Uint:
    return Code;
  case FormatKind::Sint:
    return Signed;
  case FormatKind::Float:
    if (Width == 32) {
      float Value;
      std::memcpy(&Value, &Code, sizeof(Value));
      return Value;
    }
    return decodeMiniFloat(Code, Width == 16 ? 10 : Width - 5, Width == 16);
  case FormatKind::Rgb9e5:
    break;
  }
  return 0;
}

std::array<double, 4> decodeFormatTexel(const FormatCase &Case,
                                        const unsigned char *Texel) {
  std::array<double, 4> Value{0, 0, 0, 1};
  if (Case.Kind == FormatKind::Rgb9e5) {
    int Exponent = int(readTexelBits(Texel, 27, 5)) - 15 - 9;
    for (UINT C = 0; C < 3; ++C)
      Value[C] = std::ldexp(double(readTexelBits(Texel, 9 * C, 9)), Exponent);
    return Value;
  }
  for (UINT C = 0; C < 4; ++C)
    if (Case.Channels[C].Width)
      Value[C] =
          decodeFormatChannel(Case.Kind, Case.Channels[C].Width, C,
                              readTexelBits(Texel, Case.Channels[C].Offset,
                                            Case.Channels[C].Width));
  return Value;
}

// Fills a texel with pseudo-random channel codes that decode to finite,
// exactly representable values.
void generateFormatTexel(const FormatCase &Case, UINT32 &Seed,
                         unsigned char *Texel) {
  auto Next = [&Seed] {
    Seed = Seed * 1664525u + 1013904223u;
    return Seed ^ (Seed >> 15);
  };
  std::memset(Texel, 0, Case.Bytes);
  if (Case.Kind == FormatKind::Rgb9e5) {
    UINT32 Code = Next();
    std::memcpy(Texel, &Code, sizeof(Code));
    return;
  }
  for (UINT C = 0; C < 4; ++C) {
    UINT Width = Case.Channels[C].Width;
    if (!Width)
      continue;
    UINT32 Code = Next();
    if (Case.Kind == FormatKind::Float) {
      if (Width == 32)
        Code = (Code & 0x807fffffu) | ((100u + Next() % 55) << 23);
      else {
        UINT Mantissa = Width == 16 ? 10 : Width - 5;
        Code = (Code & ((1u << Mantissa) - 1)) |
               ((1u + Next() % 30) << Mantissa) |
               (Width == 16 ? Code & 0x8000u : 0);
      }
    }
    if (Width < 32)
      Code &= (1u << Width) - 1;
    writeTexelBits(Texel, Case.Channels[C].Offset, Width, Code);
  }
}

// The value an out-of-range store should leave in a channel.
double storedChannelValue(const FormatCase &Case, UINT Width, double Value) {
  switch (Case.Kind) {
  case FormatKind::Unorm:
  case FormatKind::Srgb:
    return std::clamp(Value, 0.0, 1.0);
  case FormatKind::Snorm:
    return std::clamp(Value, -1.0, 1.0);
  case FormatKind::Uint:
    return std::min(Value, std::ldexp(1.0, int(Width)) - 1);
  case FormatKind::Sint:
    return std::clamp(Value, -std::ldexp(1.0, int(Width) - 1),
                      std::ldexp(1.0, int(Width) - 1) - 1);
  case FormatKind::Float:
    return Width < 16 ? std::max(Value, 0.0) : Value;
  case FormatKind::Rgb9e5:
    return std::max(Value, 0.0);
  }
  return Value;
}

bool formatValuesMatch(const FormatCase &Case, const std::array<double, 4> &Got,
                       const std::array<double, 4> &Expected) {
  double Tolerance = Case.Kind == FormatKind::Srgb ? 4e-3 : 0;
  for (UINT C = 0; C < 4; ++C) {
    double Limit = std::max(Tolerance, std::abs(Expected[C]) * 2e-6);
    if (!(std::abs(Got[C] - Expected[C]) <= Limit))
      return false;
  }
  return true;
}

using FormatPipelineCache =
    std::map<std::string, std::pair<ComPtr<ID3D12RootSignature>,
                                    ComPtr<ID3D12PipelineState>>>;

HRESULT exerciseFormatRoundTrip(ID3D12Device *Device, const FormatCase &Case,
                                FormatPipelineCache &Pipelines,
                                ID3D12CommandQueue *Queue,
                                ID3D12CommandAllocator *Allocator,
                                ID3D12GraphicsCommandList *List,
                                ID3D12Fence *Fence, UINT64 &FenceValue) {
  constexpr UINT Texels = 4, BufferInOffset = 768, StoresOffset = 1024,
                 OutBytes = 24 * 16, BufferOutOffset = 512,
                 TextureOutOffset = 1024, StagingBytes = 2048;
  const bool Integer = isIntegerFormatKind(Case.Kind);
  const bool Sample = Case.Texture && !Integer;
  const bool TextureUAV = Case.Texture && Case.UAV;
  const bool BufferUAV = Case.Buffer && Case.UAV;
  const char *Type = Case.Kind == FormatKind::Uint   ? "uint4"
                     : Case.Kind == FormatKind::Sint ? "int4"
                                                     : "float4";
  const D3D_SHADER_MACRO Defines[] = {
      {"T", Type},
      {"HAS_TEXTURE", Case.Texture ? "1" : "0"},
      {"HAS_BUFFER", Case.Buffer ? "1" : "0"},
      {"HAS_TEXTURE_UAV", TextureUAV ? "1" : "0"},
      {"HAS_BUFFER_UAV", BufferUAV ? "1" : "0"},
      {"HAS_SAMPLE", Sample ? "1" : "0"},
      {nullptr, nullptr}};
  constexpr char ShaderSource[] = R"(
Texture2D<T> TexIn : register(t0);
Buffer<T> BufIn : register(t1);
StructuredBuffer<T> Stores : register(t2);
RWTexture2D<T> TexRW : register(u0);
RWBuffer<T> BufRW : register(u1);
RWStructuredBuffer<T> Out : register(u2);
SamplerState Point : register(s0);
[numthreads(4, 1, 1)]
void main(uint I : SV_GroupIndex) {
#if HAS_TEXTURE
  Out[I] = TexIn.Load(int3(I, 0, 0));
#endif
#if HAS_BUFFER
  Out[4 + I] = BufIn[I];
#endif
#if HAS_TEXTURE_UAV
  Out[8 + I] = TexRW[uint2(I, 0)];
  TexRW[uint2(I, 0)] = Stores[I];
#endif
#if HAS_BUFFER_UAV
  Out[12 + I] = BufRW[I];
  BufRW[I] = Stores[I];
#endif
#if HAS_SAMPLE
  Out[16 + I] = TexIn.SampleLevel(Point, float2((I + 0.5) / 4.0, 0.5), 0);
  // Lane I gathers channel I from the footprint of texels I and I + 1.
  float2 Corner = float2((I + 1) / 4.0, 0.5);
  float4 Red = TexIn.GatherRed(Point, Corner);
  float4 Green = TexIn.GatherGreen(Point, Corner);
  float4 Blue = TexIn.GatherBlue(Point, Corner);
  float4 Alpha = TexIn.GatherAlpha(Point, Corner);
  Out[20 + I] = I == 0 ? Red : I == 1 ? Green : I == 2 ? Blue : Alpha;
#endif
}
)";
  D3D12_DESCRIPTOR_RANGE Ranges[] = {
      {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0},
      {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 3}};
  D3D12_ROOT_PARAMETER Parameters[2]{};
  Parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  Parameters[0].DescriptorTable = {UINT(std::size(Ranges)), Ranges};
  Parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  Parameters[1].Descriptor.ShaderRegister = 2;
  D3D12_STATIC_SAMPLER_DESC Sampler{};
  Sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
  Sampler.AddressU = Sampler.AddressV = Sampler.AddressW =
      D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  Sampler.MaxLOD = D3D12_FLOAT32_MAX;
  D3D12_ROOT_SIGNATURE_DESC RootDesc{};
  RootDesc.NumParameters = UINT(std::size(Parameters));
  RootDesc.pParameters = Parameters;
  RootDesc.NumStaticSamplers = 1;
  RootDesc.pStaticSamplers = &Sampler;
  std::string Key;
  for (const auto &Define : Defines)
    if (Define.Name)
      Key += std::string(Define.Definition) + ",";
  auto &Entry = Pipelines[Key];
  auto &Root = Entry.first;
  auto &Pipeline = Entry.second;
  HRESULT Result = S_OK;
  if (!Pipeline)
    Result = createComputePipeline(Device, ShaderSource,
                                   sizeof(ShaderSource) - 1, RootDesc, Root,
                                   Pipeline, nullptr, "cs_5_0", Defines);
  if (FAILED(Result))
    return Result;

  D3D12_HEAP_PROPERTIES Heap{};
  D3D12_RESOURCE_DESC BufferDesc{};
  BufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  BufferDesc.Width = StagingBytes;
  BufferDesc.Height = BufferDesc.DepthOrArraySize = BufferDesc.MipLevels = 1;
  BufferDesc.SampleDesc.Count = 1;
  BufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  D3D12_RESOURCE_DESC TextureDesc{};
  TextureDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  TextureDesc.Width = Texels;
  TextureDesc.Height = TextureDesc.DepthOrArraySize = TextureDesc.MipLevels = 1;
  TextureDesc.Format = Case.Format;
  TextureDesc.SampleDesc.Count = 1;
  ComPtr<ID3D12Resource> Upload, Readback, TexIn, TexRW, BufRW, Out;
  Heap.Type = D3D12_HEAP_TYPE_UPLOAD;
  Result = Device->CreateCommittedResource(
      &Heap, D3D12_HEAP_FLAG_NONE, &BufferDesc,
      D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&Upload));
  Heap.Type = D3D12_HEAP_TYPE_READBACK;
  if (SUCCEEDED(Result))
    Result = Device->CreateCommittedResource(
        &Heap, D3D12_HEAP_FLAG_NONE, &BufferDesc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&Readback));
  Heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  BufferDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  BufferDesc.Width = 256;
  if (SUCCEEDED(Result) && BufferUAV)
    Result = Device->CreateCommittedResource(
        &Heap, D3D12_HEAP_FLAG_NONE, &BufferDesc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&BufRW));
  BufferDesc.Width = OutBytes;
  if (SUCCEEDED(Result))
    Result = Device->CreateCommittedResource(
        &Heap, D3D12_HEAP_FLAG_NONE, &BufferDesc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&Out));
  if (SUCCEEDED(Result) && Case.Texture)
    Result = Device->CreateCommittedResource(
        &Heap, D3D12_HEAP_FLAG_NONE, &TextureDesc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&TexIn));
  TextureDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  if (SUCCEEDED(Result) && TextureUAV)
    Result = Device->CreateCommittedResource(
        &Heap, D3D12_HEAP_FLAG_NONE, &TextureDesc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&TexRW));
  if (FAILED(Result))
    return report("Create format round-trip resources", Result);

  std::array<unsigned char, Texels * 16> Initial{};
  UINT32 Seed = static_cast<UINT32>(Case.Format) * 2654435761u;
  for (UINT I = 0; I < Texels; ++I)
    generateFormatTexel(Case, Seed, Initial.data() + I * Case.Bytes);
  // Three exactly representable stores and one that clamps or saturates.
  std::array<std::array<double, 4>, Texels> StoreValues;
  for (UINT I = 0; I + 1 < Texels; ++I) {
    std::array<unsigned char, 16> Texel;
    generateFormatTexel(Case, Seed, Texel.data());
    StoreValues[I] = decodeFormatTexel(Case, Texel.data());
  }
  for (UINT C = 0; C < 4; ++C) {
    double Width = Case.Channels[C].Width;
    switch (Case.Kind) {
    case FormatKind::Unorm:
    case FormatKind::Srgb:
      StoreValues[3][C] = std::array<double, 4>{2.0, -0.5, 1.0, 0.0}[C];
      break;
    case FormatKind::Snorm:
      StoreValues[3][C] = std::array<double, 4>{-2.0, 2.0, -1.0, 0.0}[C];
      break;
    case FormatKind::Uint:
      StoreValues[3][C] = std::array<double, 4>{
          Width < 32 ? std::ldexp(1.0, int(Width)) + 5 : 4294967280.0, 3.0, 0.0,
          4294967295.0}[C];
      break;
    case FormatKind::Sint:
      StoreValues[3][C] = std::array<double, 4>{
          Width < 32 ? std::ldexp(1.0, int(Width) - 1) + 5 : 2147483632.0,
          Width < 32 ? -std::ldexp(1.0, int(Width) - 1) - 5 : -2147483632.0,
          -3.0, 7.0}[C];
      break;
    case FormatKind::Float:
      StoreValues[3][C] = std::array<double, 4>{-2.0, 0.5, 1024.0, 0.0}[C];
      break;
    case FormatKind::Rgb9e5:
      StoreValues[3][C] = std::array<double, 4>{-2.0, 0.5, 1.0, 0.0}[C];
      break;
    }
  }
  void *Mapped = nullptr;
  D3D12_RANGE NoRead{};
  Result =
      report("Map format round-trip upload", Upload->Map(0, &NoRead, &Mapped));
  if (FAILED(Result))
    return Result;
  auto *Staging = static_cast<unsigned char *>(Mapped);
  std::memset(Staging, 0, StagingBytes);
  std::memcpy(Staging, Initial.data(), Texels * Case.Bytes);
  std::memcpy(Staging + BufferInOffset, Initial.data(), Texels * Case.Bytes);
  for (UINT I = 0; I < Texels; ++I)
    for (UINT C = 0; C < 4; ++C) {
      UINT32 Bits;
      if (Case.Kind == FormatKind::Uint)
        Bits = static_cast<UINT32>(StoreValues[I][C]);
      else if (Case.Kind == FormatKind::Sint)
        Bits = static_cast<UINT32>(static_cast<INT32>(StoreValues[I][C]));
      else {
        float Value = static_cast<float>(StoreValues[I][C]);
        std::memcpy(&Bits, &Value, sizeof(Bits));
      }
      std::memcpy(Staging + StoresOffset + I * 16 + C * 4, &Bits, 4);
    }
  Upload->Unmap(0, nullptr);

  D3D12_DESCRIPTOR_HEAP_DESC HeapDesc{};
  HeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  HeapDesc.NumDescriptors = 5;
  HeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  ComPtr<ID3D12DescriptorHeap> Descriptors;
  Result = report(
      "Create format round-trip descriptors",
      Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&Descriptors)));
  if (FAILED(Result))
    return Result;
  auto CPU = Descriptors->GetCPUDescriptorHandleForHeapStart();
  UINT Step = Device->GetDescriptorHandleIncrementSize(HeapDesc.Type);
  auto Slot = [&](UINT Index) {
    return D3D12_CPU_DESCRIPTOR_HANDLE{CPU.ptr + Index * Step};
  };
  // Unused slots hold null views whose format matches the shader type.
  DXGI_FORMAT NullFormat = Case.Kind == FormatKind::Uint ? DXGI_FORMAT_R32_UINT
                           : Case.Kind == FormatKind::Sint
                               ? DXGI_FORMAT_R32_SINT
                               : DXGI_FORMAT_R32_FLOAT;
  D3D12_SHADER_RESOURCE_VIEW_DESC SRV{};
  SRV.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  SRV.Format = Case.Texture ? Case.Format : NullFormat;
  SRV.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  SRV.Texture2D.MipLevels = 1;
  Device->CreateShaderResourceView(TexIn.Get(), &SRV, Slot(0));
  SRV = {};
  SRV.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  SRV.Format = Case.Buffer ? Case.Format : NullFormat;
  SRV.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
  SRV.Buffer.FirstElement =
      Case.Buffer ? BufferInOffset / Case.Bytes : BufferInOffset / 4;
  SRV.Buffer.NumElements = Texels;
  Device->CreateShaderResourceView(Case.Buffer ? Upload.Get() : nullptr, &SRV,
                                   Slot(1));
  SRV.Format = DXGI_FORMAT_UNKNOWN;
  SRV.Buffer.FirstElement = StoresOffset / 16;
  SRV.Buffer.StructureByteStride = 16;
  Device->CreateShaderResourceView(Upload.Get(), &SRV, Slot(2));
  D3D12_UNORDERED_ACCESS_VIEW_DESC UAV{};
  UAV.Format = TextureUAV ? Case.Format : NullFormat;
  UAV.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
  Device->CreateUnorderedAccessView(TexRW.Get(), nullptr, &UAV, Slot(3));
  UAV = {};
  UAV.Format = BufferUAV ? Case.Format : NullFormat;
  UAV.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  UAV.Buffer.NumElements = Texels;
  Device->CreateUnorderedAccessView(BufRW.Get(), nullptr, &UAV, Slot(4));

  D3D12_PLACED_SUBRESOURCE_FOOTPRINT Footprint{};
  Footprint.Footprint = {Case.Format, Texels, 1, 1,
                         D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
  D3D12_TEXTURE_COPY_LOCATION Source{}, Destination{};
  Source.pResource = Upload.Get();
  Source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  Source.PlacedFootprint = Footprint;
  Destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  for (auto *Texture : {TexIn.Get(), TexRW.Get()})
    if (Texture) {
      Destination.pResource = Texture;
      List->CopyTextureRegion(&Destination, 0, 0, 0, &Source, nullptr);
    }
  if (BufRW)
    List->CopyBufferRegion(BufRW.Get(), 0, Upload.Get(), BufferInOffset,
                           Texels * Case.Bytes);
  std::vector<D3D12_RESOURCE_BARRIER> Barriers;
  auto Transition = [&](ID3D12Resource *Resource, D3D12_RESOURCE_STATES Before,
                        D3D12_RESOURCE_STATES After) {
    if (!Resource)
      return;
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Transition = {Resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          Before, After};
    Barriers.push_back(Barrier);
  };
  Transition(TexIn.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  for (auto *Resource : {TexRW.Get(), BufRW.Get(), Out.Get()})
    Transition(Resource, D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  List->ResourceBarrier(UINT(Barriers.size()), Barriers.data());
  ID3D12DescriptorHeap *Heaps[] = {Descriptors.Get()};
  List->SetDescriptorHeaps(1, Heaps);
  List->SetComputeRootSignature(Root.Get());
  List->SetPipelineState(Pipeline.Get());
  List->SetComputeRootDescriptorTable(
      0, Descriptors->GetGPUDescriptorHandleForHeapStart());
  List->SetComputeRootUnorderedAccessView(1, Out->GetGPUVirtualAddress());
  List->Dispatch(1, 1, 1);
  Barriers.clear();
  for (auto *Resource : {TexRW.Get(), BufRW.Get(), Out.Get()})
    Transition(Resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
  List->ResourceBarrier(UINT(Barriers.size()), Barriers.data());
  List->CopyBufferRegion(Readback.Get(), 0, Out.Get(), 0, OutBytes);
  if (BufRW)
    List->CopyBufferRegion(Readback.Get(), BufferOutOffset, BufRW.Get(), 0,
                           Texels * Case.Bytes);
  if (TexRW) {
    Source.pResource = TexRW.Get();
    Source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    Source.SubresourceIndex = 0;
    Destination.pResource = Readback.Get();
    Destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    Destination.PlacedFootprint = Footprint;
    Destination.PlacedFootprint.Offset = TextureOutOffset;
    List->CopyTextureRegion(&Destination, 0, 0, 0, &Source, nullptr);
  }
  Result = report("Close format round-trip list", List->Close());
  if (FAILED(Result))
    return Result;
  ID3D12CommandList *Lists[] = {List};
  Queue->ExecuteCommandLists(1, Lists);
  Result = waitQueue(Queue, Fence, ++FenceValue);
  if (SUCCEEDED(Result))
    Result = report("Reset format round-trip allocator", Allocator->Reset());
  if (SUCCEEDED(Result))
    Result =
        report("Reset format round-trip list", List->Reset(Allocator, nullptr));
  if (FAILED(Result))
    return Result;

  D3D12_RANGE Read{0, StagingBytes};
  Result = report("Map format round-trip readback",
                  Readback->Map(0, &Read, &Mapped));
  if (FAILED(Result))
    return Result;
  const auto *Results = static_cast<const unsigned char *>(Mapped);
  bool Good = true;
  auto Check = [&](const char *What, UINT Index,
                   const std::array<double, 4> &Got,
                   const std::array<double, 4> &Expected) {
    if (formatValuesMatch(Case, Got, Expected))
      return;
    Good = false;
    std::fprintf(stderr,
                 "Format %s %s[%u]: got (%.9g, %.9g, %.9g, %.9g), expected "
                 "(%.9g, %.9g, %.9g, %.9g)\n",
                 Case.Name, What, Index, Got[0], Got[1], Got[2], Got[3],
                 Expected[0], Expected[1], Expected[2], Expected[3]);
  };
  auto OutValue = [&](UINT Index) {
    std::array<double, 4> Value;
    for (UINT C = 0; C < 4; ++C) {
      UINT32 Bits;
      std::memcpy(&Bits, Results + Index * 16 + C * 4, sizeof(Bits));
      float Float;
      std::memcpy(&Float, &Bits, sizeof(Float));
      Value[C] = Case.Kind == FormatKind::Uint   ? double(Bits)
                 : Case.Kind == FormatKind::Sint ? double(INT32(Bits))
                                                 : double(Float);
    }
    return Value;
  };
  for (UINT I = 0; I < Texels; ++I) {
    auto Loaded = decodeFormatTexel(Case, Initial.data() + I * Case.Bytes);
    std::array<double, 4> Stored{0, 0, 0, 1};
    for (UINT C = 0; C < 4; ++C)
      if (Case.Channels[C].Width || (Case.Kind == FormatKind::Rgb9e5 && C < 3))
        Stored[C] =
            storedChannelValue(Case, Case.Channels[C].Width, StoreValues[I][C]);
    if (Case.Texture)
      Check("texture load", I, OutValue(I), Loaded);
    if (Case.Buffer)
      Check("buffer load", I, OutValue(4 + I), Loaded);
    if (TextureUAV) {
      Check("texture UAV load", I, OutValue(8 + I), Loaded);
      Check(
          "texture UAV store", I,
          decodeFormatTexel(Case, Results + TextureOutOffset + I * Case.Bytes),
          Stored);
    }
    if (BufferUAV) {
      Check("buffer UAV load", I, OutValue(12 + I), Loaded);
      Check("buffer UAV store", I,
            decodeFormatTexel(Case, Results + BufferOutOffset + I * Case.Bytes),
            Stored);
    }
    if (Sample) {
      Check("sample", I, OutValue(16 + I), Loaded);
      double Left = Loaded[I];
      double Right = decodeFormatTexel(
          Case, Initial.data() + std::min(I + 1, Texels - 1) * Case.Bytes)[I];
      Check("gather", I, OutValue(20 + I), {Left, Right, Right, Left});
    }
  }
  D3D12_RANGE NoWrite{};
  Readback->Unmap(0, &NoWrite);
  return Good ? S_OK : report("Format round trip mismatch", E_FAIL);
}

void videoDepthCoverage(DXGI_FORMAT Format, bool &Sample, bool &UAV);

// Queries format support for every DXGI format, then round-trips each format
// FeMe reports through texture, buffer, typed UAV and sampler paths. Both
// owned and stock WARP must report at least this table; the runtime adds the
// feature-level-required bits regardless of the driver, so extra bits are
// listed rather than rejected (WarpCompilerDDITests pins the driver bits).
HRESULT exerciseFormatSupport(ID3D12Device *Device) {
  constexpr auto UAVBits = D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD |
                           D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE;
  HRESULT Result = S_OK;
  UINT Reported = 0;
  for (UINT Value = 1; Value <= DXGI_FORMAT_A4B4G4R4_UNORM; ++Value) {
    auto Format = static_cast<DXGI_FORMAT>(Value);
    const FormatCase *Case = nullptr;
    for (const auto &Candidate : FormatCases)
      if (Candidate.Format == Format)
        Case = &Candidate;
    bool Sample = isSampledBCFormat(Format) ||
                  (Case && Case->Texture && !isIntegerFormatKind(Case->Kind));
    bool Buffer = Case && Case->Buffer;
    bool UAV = Case && Case->UAV;
    // Video formats report only typed stores; their alias views carry loads.
    bool VideoUAV = false;
    videoDepthCoverage(Format, Sample, VideoUAV);
    UAV |= VideoUAV;
    const auto ExpectedUAVBits =
        VideoUAV ? D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE : UAVBits;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT Support{Format};
    if (FAILED(Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,
                                           &Support, sizeof(Support))))
      Support.Support1 = D3D12_FORMAT_SUPPORT1_NONE,
      Support.Support2 = D3D12_FORMAT_SUPPORT2_NONE;
    bool HasSample = Support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE;
    bool HasBuffer = Support.Support1 & D3D12_FORMAT_SUPPORT1_BUFFER;
    bool HasUAV = (Support.Support2 & ExpectedUAVBits) == ExpectedUAVBits;
    if ((Sample && !HasSample) || (Buffer && !HasBuffer) || (UAV && !HasUAV)) {
      std::fprintf(stderr,
                   "Format %u support 0x%08x/0x%08x, expected sample %d "
                   "buffer %d typed UAV %d\n",
                   Value, unsigned(Support.Support1),
                   unsigned(Support.Support2), Sample, Buffer, UAV);
      Result = E_FAIL;
    }
    if ((HasSample && !Sample) || (HasBuffer && !Buffer) ||
        ((Support.Support2 & UAVBits) && !UAV))
      std::printf("Unexercised format support: %u%s%s%s\n", Value,
                  HasSample && !Sample ? " sample" : "",
                  HasBuffer && !Buffer ? " buffer" : "",
                  (Support.Support2 & UAVBits) && !UAV ? " typed-uav" : "");
    Reported += Sample || Buffer || UAV;
  }
  Result = report("Format support table", Result);
  if (FAILED(Result))
    return Result;

  D3D12_COMMAND_QUEUE_DESC QueueDesc{};
  QueueDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
  ComPtr<ID3D12CommandQueue> Queue;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  ComPtr<ID3D12Fence> Fence;
  Result = Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandAllocator(QueueDesc.Type,
                                            IID_PPV_ARGS(&Allocator));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandList(0, QueueDesc.Type, Allocator.Get(),
                                       nullptr, IID_PPV_ARGS(&List));
  if (SUCCEEDED(Result))
    Result =
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Fence));
  if (FAILED(Result))
    return report("Create format round-trip command objects", Result);
  UINT64 FenceValue = 0;
  bool Good = true;
  FormatPipelineCache Pipelines;
  for (const auto &Case : FormatCases)
    Good &= SUCCEEDED(exerciseFormatRoundTrip(
        Device, Case, Pipelines, Queue.Get(), Allocator.Get(), List.Get(),
        Fence.Get(), FenceValue));
  Result = report("Format round trips", Good ? S_OK : E_FAIL);
  if (SUCCEEDED(Result))
    std::printf("Format support: %u formats, %zu round trips PASS\n", Reported,
                std::size(FormatCases));
  return Result;
}

// Gather and GatherCmp through every view shape the compute path admits,
// checked against a CPU footprint model: mip zero, the D3D
// (X0,Y1)/(X1,Y1)/(X1,Y0)/(X0,Y0) order, the sampler's address mode and
// border color, immediate and programmable offsets (the latter keep only
// their low six bits), absent format channels and seam-free cube faces.
enum class GatherView {
  F2D,
  FArray,
  FCube,
  FCubeArray,
  U2D,
  D2D,
  DArray,
  DCube,
  DCubeArray
};
enum class GatherAddress {
  Wrap,
  Clamp,
  Border,
  Mirror,
  Compare,
  CompareBorder
};

struct GatherCase {
  GatherView View;
  GatherAddress Address;
  std::array<float, 4> Coord;
  int Component;
  // 0 = none, 1 = immediate, 2 = programmable (root constants).
  int OffsetKind;
  int OffsetX, OffsetY;
  float Reference;
};

constexpr int GatherProgrammableX = 33, GatherProgrammableY = -2;
constexpr float GatherBorder[4] = {0.25f, 0.5f, 0.75f, 1.0f};
constexpr float GatherCompareBorder[4] = {0.6f, 0.1f, 0.1f, 0.1f};

// Texel (x, y) of layer L, channel C. Absent R32_FLOAT channels read 0 and
// alpha reads 1.
double gatherTexel(GatherView View, UINT Layer, int X, int Y, int C) {
  switch (View) {
  case GatherView::F2D:
    return 0.5 + Y * 100 + X * 10 + C;
  case GatherView::FArray:
  case GatherView::FCube:
  case GatherView::FCubeArray:
    return Layer * 1000 + Y * 100 + X * 10 + C + 1;
  case GatherView::U2D:
    return Y * 100 + X * 10 + C + 7;
  case GatherView::D2D:
    return C == 0 ? (Y * 4 + X) / 16.0 + 1 / 32.0 : C == 3 ? 1.0 : 0.0;
  default:
    return C == 0 ? (Layer * 16 + Y * 4 + X) / 256.0 : C == 3 ? 1.0 : 0.0;
  }
}

std::array<double, 4> expectedGather(const GatherCase &Case) {
  constexpr int Size = 4;
  bool Cube =
      Case.View == GatherView::FCube || Case.View == GatherView::FCubeArray ||
      Case.View == GatherView::DCube || Case.View == GatherView::DCubeArray;
  bool Array =
      Case.View == GatherView::FArray || Case.View == GatherView::DArray;
  bool CubeArray = Case.View == GatherView::FCubeArray ||
                   Case.View == GatherView::DCubeArray;
  bool Compare = Case.Address == GatherAddress::Compare ||
                 Case.Address == GatherAddress::CompareBorder;
  double U = Case.Coord[0], V = Case.Coord[1];
  UINT Layer = 0;
  if (Array)
    Layer = UINT(std::clamp(std::floor(Case.Coord[2] + 0.5), 0.0, 11.0));
  if (Cube) {
    double X = Case.Coord[0], Y = Case.Coord[1], Z = Case.Coord[2];
    double AX = std::fabs(X), AY = std::fabs(Y), AZ = std::fabs(Z);
    double SC, TC, MA;
    UINT Face;
    if (AX >= AY && AX >= AZ) {
      Face = X >= 0 ? 0 : 1, SC = X >= 0 ? -Z : Z, TC = -Y, MA = AX;
    } else if (AY >= AZ) {
      Face = Y >= 0 ? 2 : 3, SC = X, TC = Y >= 0 ? Z : -Z, MA = AY;
    } else {
      Face = Z >= 0 ? 4 : 5, SC = Z >= 0 ? X : -X, TC = -Y, MA = AZ;
    }
    U = (SC / MA + 1) / 2, V = (TC / MA + 1) / 2;
    UINT Element =
        CubeArray ? UINT(std::clamp(std::floor(Case.Coord[3] + 0.5), 0.0, 1.0))
                  : 0;
    Layer = Element * 6 + Face;
  }
  int Offset[2] = {0, 0};
  if (Case.OffsetKind) {
    Offset[0] = Case.OffsetX, Offset[1] = Case.OffsetY;
    for (int &Value : Offset)
      Value = int(unsigned(Value) << 26) >> 26;
  }
  int X0 = int(std::floor(U * Size - 0.5)) + Offset[0];
  int Y0 = int(std::floor(V * Size - 0.5)) + Offset[1];
  int Component = Compare ? 0 : Case.Component;
  const float *Border = Case.Address == GatherAddress::CompareBorder
                            ? GatherCompareBorder
                            : GatherBorder;
  bool UseBorder = Case.Address == GatherAddress::Border ||
                   Case.Address == GatherAddress::CompareBorder;
  auto Tap = [&](int X, int Y) {
    int Coords[2] = {X, Y};
    for (int &Value : Coords) {
      bool Outside = Value < 0 || Value >= Size;
      if (Cube || Case.Address == GatherAddress::Clamp ||
          Case.Address == GatherAddress::Compare)
        Value = std::clamp(Value, 0, Size - 1);
      else if (Case.Address == GatherAddress::Wrap)
        Value = ((Value % Size) + Size) % Size;
      else if (Case.Address == GatherAddress::Mirror) {
        int M = ((Value % (2 * Size)) + 2 * Size) % (2 * Size);
        Value = M < Size ? M : 2 * Size - 1 - M;
      } else if (UseBorder && Outside)
        return double(Border[Component]);
    }
    double Texel =
        gatherTexel(Case.View, Layer, Coords[0], Coords[1], Component);
    return Texel;
  };
  std::array<double, 4> Result = {Tap(X0, Y0 + 1), Tap(X0 + 1, Y0 + 1),
                                  Tap(X0 + 1, Y0), Tap(X0, Y0)};
  if (Compare)
    for (double &Value : Result)
      Value = Case.Reference <= float(Value) ? 1.0 : 0.0;
  return Result;
}

// clang-format off
const GatherCase GatherCases[] = {
    {GatherView::F2D, GatherAddress::Wrap, {0.33f, 0.58f}, 0, 0, 0, 0, 0},
    {GatherView::F2D, GatherAddress::Wrap, {0.33f, 0.58f}, 1, 0, 0, 0, 0},
    {GatherView::F2D, GatherAddress::Wrap, {0.33f, 0.58f}, 2, 0, 0, 0, 0},
    {GatherView::F2D, GatherAddress::Wrap, {0.33f, 0.58f}, 3, 0, 0, 0, 0},
    {GatherView::F2D, GatherAddress::Wrap, {0.95f, 0.05f}, 1, 0, 0, 0, 0},
    {GatherView::F2D, GatherAddress::Clamp, {0.95f, 0.05f}, 2, 0, 0, 0, 0},
    {GatherView::F2D, GatherAddress::Border, {0.05f, 0.95f}, 1, 0, 0, 0, 0},
    {GatherView::F2D, GatherAddress::Mirror, {1.08f, -0.2f}, 3, 0, 0, 0, 0},
    {GatherView::F2D, GatherAddress::Wrap, {0.33f, 0.58f}, 1, 1, -8, 7, 0},
    {GatherView::F2D, GatherAddress::Clamp, {0.33f, 0.58f}, 0, 1, 2, -1, 0},
    {GatherView::F2D, GatherAddress::Clamp, {0.33f, 0.58f}, 2, 2,
     GatherProgrammableX, GatherProgrammableY, 0},
    {GatherView::F2D, GatherAddress::Border, {0.33f, 0.58f}, 1, 2,
     GatherProgrammableX, GatherProgrammableY, 0},
    {GatherView::FArray, GatherAddress::Wrap, {0.58f, 0.33f, 2.2f}, 1, 0, 0, 0,
     0},
    {GatherView::FArray, GatherAddress::Clamp, {0.58f, 0.33f, 20.0f}, 3, 1, 3,
     -2, 0},
    {GatherView::FArray, GatherAddress::Clamp, {0.58f, 0.33f, -1.0f}, 0, 2,
     GatherProgrammableX, GatherProgrammableY, 0},
    {GatherView::FCube, GatherAddress::Wrap, {1.0f, 0.1f, -0.2f}, 0, 0, 0, 0,
     0},
    {GatherView::FCube, GatherAddress::Wrap, {0.15f, -1.0f, 0.2f}, 2, 0, 0, 0,
     0},
    {GatherView::FCube, GatherAddress::Wrap, {-0.2f, 0.15f, -1.0f}, 3, 0, 0, 0,
     0},
    {GatherView::FCubeArray, GatherAddress::Wrap, {-1.0f, 0.1f, 0.2f, 1.2f}, 1,
     0, 0, 0, 0},
    {GatherView::FCubeArray, GatherAddress::Wrap, {0.1f, 1.0f, -0.2f, 0.0f}, 0,
     0, 0, 0, 0},
    {GatherView::U2D, GatherAddress::Wrap, {0.33f, 0.58f}, 1, 0, 0, 0, 0},
    {GatherView::U2D, GatherAddress::Wrap, {0.95f, 0.95f}, 3, 1, 1, 0, 0},
    {GatherView::D2D, GatherAddress::Wrap, {0.33f, 0.58f}, 1, 0, 0, 0, 0},
    {GatherView::D2D, GatherAddress::Wrap, {0.33f, 0.58f}, 3, 0, 0, 0, 0},
    {GatherView::D2D, GatherAddress::Compare, {0.33f, 0.58f}, 0, 0, 0, 0,
     0.5f},
    {GatherView::D2D, GatherAddress::Compare, {0.33f, 0.58f}, 0, 1, 1, -1,
     0.4f},
    {GatherView::D2D, GatherAddress::CompareBorder, {0.05f, 0.58f}, 0, 0, 0, 0,
     0.5f},
    {GatherView::D2D, GatherAddress::Compare, {0.33f, 0.58f}, 0, 2,
     GatherProgrammableX, GatherProgrammableY, 0.3f},
    {GatherView::DArray, GatherAddress::Compare, {0.58f, 0.33f, 3.0f}, 0, 1,
     -1, 1, 0.24f},
    {GatherView::DCube, GatherAddress::Compare, {0.1f, -0.2f, 1.0f}, 0, 0, 0, 0,
     0.3f},
    {GatherView::DCubeArray, GatherAddress::Compare, {0.2f, -1.0f, 0.1f, 0.6f},
     0, 0, 0, 0, 0.36f},
};
// clang-format on

std::string gatherShaderSource() {
  static const char *const Views[] = {"F2D",        "FArray", "FCube",
                                      "FCubeArray", "U2D",    "D2D",
                                      "DArray",     "DCube",  "DCubeArray"};
  static const char *const Samplers[] = {"Wrap",   "Clamp",   "Border",
                                         "Mirror", "Compare", "CompareBorder"};
  static const char *const Methods[] = {"GatherRed", "GatherGreen",
                                        "GatherBlue", "GatherAlpha"};
  std::string Source = R"(
Texture2D<float4> F2D : register(t0);
Texture2DArray<float4> FArray : register(t1);
TextureCube<float4> FCube : register(t2);
TextureCubeArray<float4> FCubeArray : register(t3);
Texture2D<uint4> U2D : register(t4);
Texture2D<float> D2D : register(t5);
Texture2DArray<float> DArray : register(t6);
TextureCube<float> DCube : register(t7);
TextureCubeArray<float> DCubeArray : register(t8);
SamplerState Wrap : register(s0);
SamplerState Clamp : register(s1);
SamplerState Border : register(s2);
SamplerState Mirror : register(s3);
SamplerComparisonState Compare : register(s4);
SamplerComparisonState CompareBorder : register(s5);
cbuffer Offsets : register(b0) { int2 Programmable; };
RWStructuredBuffer<uint4> Out : register(u0);
[numthreads(1, 1, 1)]
void main() {
)";
  char Line[512];
  UINT Index = 0;
  for (const GatherCase &Case : GatherCases) {
    bool Compare = Case.Address == GatherAddress::Compare ||
                   Case.Address == GatherAddress::CompareBorder;
    UINT Dimensions =
        Case.View == GatherView::FArray || Case.View == GatherView::DArray ||
                Case.View == GatherView::FCube || Case.View == GatherView::DCube
            ? 3
        : Case.View == GatherView::FCubeArray ||
                Case.View == GatherView::DCubeArray
            ? 4
            : 2;
    std::string Coord = "float" + std::to_string(Dimensions) + "(";
    for (UINT I = 0; I < Dimensions; ++I) {
      std::snprintf(Line, sizeof(Line), "%s%.9g", I ? ", " : "", Case.Coord[I]);
      Coord += Line;
    }
    Coord += ")";
    std::string Args = std::string(Samplers[int(Case.Address)]) + ", " + Coord;
    if (Compare) {
      std::snprintf(Line, sizeof(Line), ", %.9g", Case.Reference);
      Args += Line;
    }
    if (Case.OffsetKind == 1) {
      std::snprintf(Line, sizeof(Line), ", int2(%d, %d)", Case.OffsetX,
                    Case.OffsetY);
      Args += Line;
    } else if (Case.OffsetKind == 2) {
      Args += ", Programmable";
    }
    // Alternate the red spellings so both encodings are exercised.
    const char *Method = Compare ? (Index & 1 ? "GatherCmpRed" : "GatherCmp")
                         : Case.Component == 0 && (Index & 1)
                             ? "Gather"
                             : Methods[Case.Component];
    std::snprintf(Line, sizeof(Line), "  Out[%u] = asuint(%s.%s(%s));\n",
                  Index++, Views[int(Case.View)], Method, Args.c_str());
    Source += Line;
  }
  return Source + "}\n";
}

HRESULT exerciseGather(ID3D12Device *Device) {
  constexpr UINT Size = 4, Pitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT,
                 SubresourceBytes = Size * Pitch;
  constexpr UINT CaseCount = UINT(std::size(GatherCases));
  constexpr UINT OutBytes = CaseCount * 16;
  D3D12_DESCRIPTOR_RANGE Ranges[] = {
      {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 9, 0, 0, 0}};
  D3D12_DESCRIPTOR_RANGE SamplerRanges[] = {
      {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 6, 0, 0, 0}};
  D3D12_ROOT_PARAMETER Parameters[4]{};
  Parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  Parameters[0].DescriptorTable = {1, Ranges};
  Parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  Parameters[1].DescriptorTable = {1, SamplerRanges};
  Parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  Parameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  Parameters[3].Constants.Num32BitValues = 2;
  D3D12_ROOT_SIGNATURE_DESC RootDesc{};
  RootDesc.NumParameters = UINT(std::size(Parameters));
  RootDesc.pParameters = Parameters;
  std::string Source = gatherShaderSource();
  ComPtr<ID3D12RootSignature> Root;
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createComputePipeline(Device, Source.data(), Source.size(),
                                         RootDesc, Root, Pipeline);
  if (FAILED(Result))
    return Result;

  struct TextureSpec {
    DXGI_FORMAT Format;
    UINT Layers;
    GatherView Values;
  };
  const TextureSpec Specs[] = {
      {DXGI_FORMAT_R32G32B32A32_FLOAT, 1, GatherView::F2D},
      {DXGI_FORMAT_R32G32B32A32_FLOAT, 12, GatherView::FArray},
      {DXGI_FORMAT_R32G32B32A32_UINT, 1, GatherView::U2D},
      {DXGI_FORMAT_R32_FLOAT, 1, GatherView::D2D},
      {DXGI_FORMAT_R32_FLOAT, 12, GatherView::DArray}};
  UINT Subresources = 0;
  for (const TextureSpec &Spec : Specs)
    Subresources += Spec.Layers;
  const UINT UploadBytes = Subresources * SubresourceBytes;

  D3D12_HEAP_PROPERTIES Heap{};
  D3D12_RESOURCE_DESC BufferDesc{};
  BufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  BufferDesc.Width = UploadBytes;
  BufferDesc.Height = BufferDesc.DepthOrArraySize = BufferDesc.MipLevels = 1;
  BufferDesc.SampleDesc.Count = 1;
  BufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ComPtr<ID3D12Resource> Upload, Readback, Out, Textures[std::size(Specs)];
  Heap.Type = D3D12_HEAP_TYPE_UPLOAD;
  Result = Device->CreateCommittedResource(
      &Heap, D3D12_HEAP_FLAG_NONE, &BufferDesc,
      D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&Upload));
  BufferDesc.Width = OutBytes;
  Heap.Type = D3D12_HEAP_TYPE_READBACK;
  if (SUCCEEDED(Result))
    Result = Device->CreateCommittedResource(
        &Heap, D3D12_HEAP_FLAG_NONE, &BufferDesc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&Readback));
  Heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  BufferDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  if (SUCCEEDED(Result))
    Result = Device->CreateCommittedResource(
        &Heap, D3D12_HEAP_FLAG_NONE, &BufferDesc,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&Out));
  for (UINT I = 0; I < std::size(Specs) && SUCCEEDED(Result); ++I) {
    D3D12_RESOURCE_DESC TextureDesc{};
    TextureDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    TextureDesc.Width = TextureDesc.Height = Size;
    TextureDesc.DepthOrArraySize = UINT16(Specs[I].Layers);
    TextureDesc.MipLevels = 1;
    TextureDesc.Format = Specs[I].Format;
    TextureDesc.SampleDesc.Count = 1;
    Result = Device->CreateCommittedResource(
        &Heap, D3D12_HEAP_FLAG_NONE, &TextureDesc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&Textures[I]));
  }
  if (FAILED(Result))
    return report("Create gather resources", Result);

  void *Mapped = nullptr;
  D3D12_RANGE NoRead{};
  Result = report("Map gather upload", Upload->Map(0, &NoRead, &Mapped));
  if (FAILED(Result))
    return Result;
  auto *Staging = static_cast<unsigned char *>(Mapped);
  std::memset(Staging, 0, UploadBytes);
  UINT Subresource = 0;
  for (const TextureSpec &Spec : Specs)
    for (UINT Layer = 0; Layer < Spec.Layers; ++Layer, ++Subresource)
      for (int Y = 0; Y < int(Size); ++Y)
        for (int X = 0; X < int(Size); ++X) {
          unsigned char *Texel =
              Staging + Subresource * SubresourceBytes + Y * Pitch +
              X * (Spec.Format == DXGI_FORMAT_R32_FLOAT ? 4 : 16);
          UINT Channels = Spec.Format == DXGI_FORMAT_R32_FLOAT ? 1 : 4;
          for (UINT C = 0; C < Channels; ++C) {
            double Value = gatherTexel(Spec.Values, Layer, X, Y, int(C));
            UINT32 Bits;
            if (Spec.Format == DXGI_FORMAT_R32G32B32A32_UINT) {
              Bits = UINT32(Value);
            } else {
              float Float = float(Value);
              std::memcpy(&Bits, &Float, sizeof(Bits));
            }
            std::memcpy(Texel + C * 4, &Bits, sizeof(Bits));
          }
        }
  Upload->Unmap(0, nullptr);

  D3D12_DESCRIPTOR_HEAP_DESC HeapDesc{};
  HeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  HeapDesc.NumDescriptors = 9;
  HeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  ComPtr<ID3D12DescriptorHeap> Views, SamplerHeap;
  Result =
      report("Create gather view heap",
             Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&Views)));
  HeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
  HeapDesc.NumDescriptors = 6;
  if (SUCCEEDED(Result))
    Result = report(
        "Create gather sampler heap",
        Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&SamplerHeap)));
  if (FAILED(Result))
    return Result;
  auto ViewSlot = [&](UINT Index) {
    return D3D12_CPU_DESCRIPTOR_HANDLE{
        Views->GetCPUDescriptorHandleForHeapStart().ptr +
        Index * Device->GetDescriptorHandleIncrementSize(
                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)};
  };
  auto CreateView = [&](UINT Slot, ID3D12Resource *Texture, DXGI_FORMAT Format,
                        D3D12_SRV_DIMENSION Dimension, UINT Elements) {
    D3D12_SHADER_RESOURCE_VIEW_DESC SRV{};
    SRV.Format = Format;
    SRV.ViewDimension = Dimension;
    SRV.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    switch (Dimension) {
    case D3D12_SRV_DIMENSION_TEXTURE2D:
      SRV.Texture2D.MipLevels = 1;
      break;
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
      SRV.Texture2DArray.MipLevels = 1;
      SRV.Texture2DArray.ArraySize = Elements;
      break;
    case D3D12_SRV_DIMENSION_TEXTURECUBE:
      SRV.TextureCube.MipLevels = 1;
      break;
    default:
      SRV.TextureCubeArray.MipLevels = 1;
      SRV.TextureCubeArray.NumCubes = Elements;
      break;
    }
    Device->CreateShaderResourceView(Texture, &SRV, ViewSlot(Slot));
  };
  constexpr auto Float4 = DXGI_FORMAT_R32G32B32A32_FLOAT;
  constexpr auto Float1 = DXGI_FORMAT_R32_FLOAT;
  CreateView(0, Textures[0].Get(), Float4, D3D12_SRV_DIMENSION_TEXTURE2D, 1);
  CreateView(1, Textures[1].Get(), Float4, D3D12_SRV_DIMENSION_TEXTURE2DARRAY,
             12);
  CreateView(2, Textures[1].Get(), Float4, D3D12_SRV_DIMENSION_TEXTURECUBE, 1);
  CreateView(3, Textures[1].Get(), Float4, D3D12_SRV_DIMENSION_TEXTURECUBEARRAY,
             2);
  CreateView(4, Textures[2].Get(), DXGI_FORMAT_R32G32B32A32_UINT,
             D3D12_SRV_DIMENSION_TEXTURE2D, 1);
  CreateView(5, Textures[3].Get(), Float1, D3D12_SRV_DIMENSION_TEXTURE2D, 1);
  CreateView(6, Textures[4].Get(), Float1, D3D12_SRV_DIMENSION_TEXTURE2DARRAY,
             12);
  CreateView(7, Textures[4].Get(), Float1, D3D12_SRV_DIMENSION_TEXTURECUBE, 1);
  CreateView(8, Textures[4].Get(), Float1, D3D12_SRV_DIMENSION_TEXTURECUBEARRAY,
             2);
  const D3D12_TEXTURE_ADDRESS_MODE Modes[] = {
      D3D12_TEXTURE_ADDRESS_MODE_WRAP,   D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
      D3D12_TEXTURE_ADDRESS_MODE_BORDER, D3D12_TEXTURE_ADDRESS_MODE_MIRROR,
      D3D12_TEXTURE_ADDRESS_MODE_CLAMP,  D3D12_TEXTURE_ADDRESS_MODE_BORDER};
  for (UINT I = 0; I < std::size(Modes); ++I) {
    D3D12_SAMPLER_DESC Sampler{};
    bool Compare = I >= 4;
    Sampler.Filter = Compare ? D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT
                             : D3D12_FILTER_MIN_MAG_MIP_POINT;
    Sampler.AddressU = Sampler.AddressV = Sampler.AddressW = Modes[I];
    Sampler.ComparisonFunc = Compare ? D3D12_COMPARISON_FUNC_LESS_EQUAL
                                     : D3D12_COMPARISON_FUNC_NEVER;
    Sampler.MaxLOD = D3D12_FLOAT32_MAX;
    std::memcpy(Sampler.BorderColor,
                I == 5 ? GatherCompareBorder : GatherBorder,
                sizeof(Sampler.BorderColor));
    Device->CreateSampler(
        &Sampler, D3D12_CPU_DESCRIPTOR_HANDLE{
                      SamplerHeap->GetCPUDescriptorHandleForHeapStart().ptr +
                      I * Device->GetDescriptorHandleIncrementSize(
                              D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)});
  }

  D3D12_COMMAND_QUEUE_DESC QueueDesc{};
  QueueDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
  ComPtr<ID3D12CommandQueue> Queue;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  ComPtr<ID3D12Fence> Fence;
  Result = Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandAllocator(QueueDesc.Type,
                                            IID_PPV_ARGS(&Allocator));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandList(0, QueueDesc.Type, Allocator.Get(),
                                       nullptr, IID_PPV_ARGS(&List));
  if (SUCCEEDED(Result))
    Result =
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Fence));
  if (FAILED(Result))
    return report("Create gather command objects", Result);

  D3D12_TEXTURE_COPY_LOCATION From{}, To{};
  From.pResource = Upload.Get();
  From.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  To.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  std::vector<D3D12_RESOURCE_BARRIER> Barriers;
  Subresource = 0;
  for (UINT I = 0; I < std::size(Specs); ++I) {
    for (UINT Layer = 0; Layer < Specs[I].Layers; ++Layer, ++Subresource) {
      From.PlacedFootprint.Offset = UINT64(Subresource) * SubresourceBytes;
      From.PlacedFootprint.Footprint = {Specs[I].Format, Size, Size, 1, Pitch};
      To.pResource = Textures[I].Get();
      To.SubresourceIndex = Layer;
      List->CopyTextureRegion(&To, 0, 0, 0, &From, nullptr);
    }
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Transition = {Textures[I].Get(),
                          D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          D3D12_RESOURCE_STATE_COPY_DEST,
                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    Barriers.push_back(Barrier);
  }
  List->ResourceBarrier(UINT(Barriers.size()), Barriers.data());
  ID3D12DescriptorHeap *Heaps[] = {Views.Get(), SamplerHeap.Get()};
  List->SetDescriptorHeaps(2, Heaps);
  List->SetComputeRootSignature(Root.Get());
  List->SetPipelineState(Pipeline.Get());
  List->SetComputeRootDescriptorTable(
      0, Views->GetGPUDescriptorHandleForHeapStart());
  List->SetComputeRootDescriptorTable(
      1, SamplerHeap->GetGPUDescriptorHandleForHeapStart());
  List->SetComputeRootUnorderedAccessView(2, Out->GetGPUVirtualAddress());
  const INT32 Programmable[] = {GatherProgrammableX, GatherProgrammableY};
  List->SetComputeRoot32BitConstants(3, 2, Programmable, 0);
  List->Dispatch(1, 1, 1);
  D3D12_RESOURCE_BARRIER Barrier{};
  Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  Barrier.Transition = {Out.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_COPY_SOURCE};
  List->ResourceBarrier(1, &Barrier);
  List->CopyBufferRegion(Readback.Get(), 0, Out.Get(), 0, OutBytes);
  Result = report("Close gather list", List->Close());
  if (FAILED(Result))
    return Result;
  ID3D12CommandList *Lists[] = {List.Get()};
  Queue->ExecuteCommandLists(1, Lists);
  Result = waitQueue(Queue.Get(), Fence.Get(), 1);
  if (FAILED(Result))
    return Result;

  D3D12_RANGE Read{0, OutBytes};
  Result = report("Map gather readback", Readback->Map(0, &Read, &Mapped));
  if (FAILED(Result))
    return Result;
  const auto *Results = static_cast<const UINT32 *>(Mapped);
  bool Good = true;
  for (UINT Index = 0; Index < CaseCount; ++Index) {
    const GatherCase &Case = GatherCases[Index];
    std::array<double, 4> Expected = expectedGather(Case), Got;
    for (UINT C = 0; C < 4; ++C) {
      UINT32 Bits = Results[Index * 4 + C];
      float Float;
      std::memcpy(&Float, &Bits, sizeof(Float));
      Got[C] = Case.View == GatherView::U2D ? double(Bits) : double(Float);
    }
    if (Got == Expected)
      continue;
    Good = false;
    std::fprintf(stderr,
                 "Gather case %u: got (%.9g, %.9g, %.9g, %.9g), expected "
                 "(%.9g, %.9g, %.9g, %.9g)\n",
                 Index, Got[0], Got[1], Got[2], Got[3], Expected[0],
                 Expected[1], Expected[2], Expected[3]);
  }
  D3D12_RANGE NoWrite{};
  Readback->Unmap(0, &NoWrite);
  Result = report("Gather results", Good ? S_OK : E_FAIL);
  if (SUCCEEDED(Result))
    std::printf("Gather: %u cases PASS\n", CaseCount);
  return Result;
}

// Stock WARP's shader views of video and depth formats: the RGBA alias views
// of packed video texels (YUY2/Y210/Y216 address one view texel per pixel
// pair), typed UAVs of video formats and NV12/P010/P016 planes, depth and
// stencil plane SRVs of combined depth formats populated by plane copies, and
// the packed 4:2:2 R8G8_B8G8/G8R8_G8B8 formats sampled natively.
// FloatLoad cases skip sampling: stock WARP normalizes sample coordinates of
// Y210/Y216 alias views by the resource's pixel width rather than the view's.
enum class VideoDepthKind { Float, Uint, UAV, FloatLoad };

struct VideoDepthCase {
  const char *Name;
  DXGI_FORMAT Resource;
  DXGI_FORMAT View;
  UINT Width, Height, MipLevels, Mip, Plane;
  VideoDepthKind Kind;
};

const VideoDepthCase VideoDepthCases[] = {
    {"AYUV unorm", DXGI_FORMAT_AYUV, DXGI_FORMAT_R8G8B8A8_UNORM, 4, 2, 1, 0, 0,
     VideoDepthKind::Float},
    {"AYUV uint", DXGI_FORMAT_AYUV, DXGI_FORMAT_R8G8B8A8_UINT, 4, 2, 1, 0, 0,
     VideoDepthKind::Uint},
    {"Y410 unorm", DXGI_FORMAT_Y410, DXGI_FORMAT_R10G10B10A2_UNORM, 4, 2, 1, 0,
     0, VideoDepthKind::Float},
    {"Y416 unorm", DXGI_FORMAT_Y416, DXGI_FORMAT_R16G16B16A16_UNORM, 4, 2, 1, 0,
     0, VideoDepthKind::Float},
    {"YUY2 unorm", DXGI_FORMAT_YUY2, DXGI_FORMAT_R8G8B8A8_UNORM, 8, 2, 1, 0, 0,
     VideoDepthKind::Float},
    {"Y210 unorm", DXGI_FORMAT_Y210, DXGI_FORMAT_R16G16B16A16_UNORM, 8, 2, 1, 0,
     0, VideoDepthKind::FloatLoad},
    {"Y216 uint", DXGI_FORMAT_Y216, DXGI_FORMAT_R16G16B16A16_UINT, 8, 2, 1, 0,
     0, VideoDepthKind::Uint},
    {"AYUV UAV", DXGI_FORMAT_AYUV, DXGI_FORMAT_R8G8B8A8_UINT, 4, 2, 1, 0, 0,
     VideoDepthKind::UAV},
    {"Y410 UAV", DXGI_FORMAT_Y410, DXGI_FORMAT_R10G10B10A2_UINT, 4, 2, 1, 0, 0,
     VideoDepthKind::UAV},
    {"Y416 UAV", DXGI_FORMAT_Y416, DXGI_FORMAT_R16G16B16A16_UINT, 4, 2, 1, 0, 0,
     VideoDepthKind::UAV},
    {"YUY2 UAV", DXGI_FORMAT_YUY2, DXGI_FORMAT_R8G8B8A8_UINT, 8, 2, 1, 0, 0,
     VideoDepthKind::UAV},
    {"Y210 UAV", DXGI_FORMAT_Y210, DXGI_FORMAT_R16G16B16A16_UINT, 8, 2, 1, 0, 0,
     VideoDepthKind::UAV},
    {"Y216 UAV", DXGI_FORMAT_Y216, DXGI_FORMAT_R16G16B16A16_UINT, 8, 2, 1, 0, 0,
     VideoDepthKind::UAV},
    {"NV12 luma", DXGI_FORMAT_NV12, DXGI_FORMAT_R8_UNORM, 4, 4, 1, 0, 0,
     VideoDepthKind::Float},
    {"NV12 chroma", DXGI_FORMAT_NV12, DXGI_FORMAT_R8G8_UNORM, 4, 4, 1, 0, 1,
     VideoDepthKind::Float},
    {"P010 luma", DXGI_FORMAT_P010, DXGI_FORMAT_R16_UNORM, 4, 4, 1, 0, 0,
     VideoDepthKind::Float},
    {"P016 chroma", DXGI_FORMAT_P016, DXGI_FORMAT_R16G16_UNORM, 4, 4, 1, 0, 1,
     VideoDepthKind::Float},
    {"NV12 luma UAV", DXGI_FORMAT_NV12, DXGI_FORMAT_R8_UINT, 4, 4, 1, 0, 0,
     VideoDepthKind::UAV},
    {"NV12 chroma UAV", DXGI_FORMAT_NV12, DXGI_FORMAT_R8G8_UINT, 4, 4, 1, 0, 1,
     VideoDepthKind::UAV},
    {"P010 chroma UAV", DXGI_FORMAT_P010, DXGI_FORMAT_R16G16_UINT, 4, 4, 1, 0,
     1, VideoDepthKind::UAV},
    {"P016 luma UAV", DXGI_FORMAT_P016, DXGI_FORMAT_R16_UINT, 4, 4, 1, 0, 0,
     VideoDepthKind::UAV},
    {"D24S8 depth", DXGI_FORMAT_D24_UNORM_S8_UINT,
     DXGI_FORMAT_R24_UNORM_X8_TYPELESS, 4, 2, 1, 0, 0, VideoDepthKind::Float},
    {"D24S8 stencil", DXGI_FORMAT_D24_UNORM_S8_UINT,
     DXGI_FORMAT_X24_TYPELESS_G8_UINT, 4, 2, 1, 0, 1, VideoDepthKind::Uint},
    {"R24G8 depth", DXGI_FORMAT_R24G8_TYPELESS,
     DXGI_FORMAT_R24_UNORM_X8_TYPELESS, 4, 2, 1, 0, 0, VideoDepthKind::Float},
    {"R24G8 stencil", DXGI_FORMAT_R24G8_TYPELESS,
     DXGI_FORMAT_X24_TYPELESS_G8_UINT, 4, 2, 1, 0, 1, VideoDepthKind::Uint},
    {"D32S8 depth", DXGI_FORMAT_D32_FLOAT_S8X24_UINT,
     DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, 4, 2, 1, 0, 0,
     VideoDepthKind::Float},
    {"D32S8 stencil", DXGI_FORMAT_D32_FLOAT_S8X24_UINT,
     DXGI_FORMAT_X32_TYPELESS_G8X24_UINT, 4, 2, 1, 0, 1, VideoDepthKind::Uint},
    {"R32G8X24 depth", DXGI_FORMAT_R32G8X24_TYPELESS,
     DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, 4, 2, 1, 0, 0,
     VideoDepthKind::Float},
    {"D32 depth", DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_R32_FLOAT, 4, 2, 1, 0, 0,
     VideoDepthKind::Float},
    {"D16 depth", DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_R16_UNORM, 4, 2, 1, 0, 0,
     VideoDepthKind::Float},
    {"R8G8_B8G8 mip 0", DXGI_FORMAT_R8G8_B8G8_UNORM,
     DXGI_FORMAT_R8G8_B8G8_UNORM, 6, 2, 2, 0, 0, VideoDepthKind::Float},
    {"R8G8_B8G8 mip 1", DXGI_FORMAT_R8G8_B8G8_UNORM,
     DXGI_FORMAT_R8G8_B8G8_UNORM, 6, 2, 2, 1, 0, VideoDepthKind::Float},
    {"G8R8_G8B8 mip 0", DXGI_FORMAT_G8R8_G8B8_UNORM,
     DXGI_FORMAT_G8R8_G8B8_UNORM, 6, 2, 2, 0, 0, VideoDepthKind::Float},
    {"G8R8_G8B8 mip 1", DXGI_FORMAT_G8R8_G8B8_UNORM,
     DXGI_FORMAT_G8R8_G8B8_UNORM, 6, 2, 2, 1, 0, VideoDepthKind::Float},
};

bool isPixelPairVideoFormat(DXGI_FORMAT Format) {
  return Format == DXGI_FORMAT_YUY2 || Format == DXGI_FORMAT_Y210 ||
         Format == DXGI_FORMAT_Y216;
}

bool isStencilViewFormat(DXGI_FORMAT Format) {
  return Format == DXGI_FORMAT_X24_TYPELESS_G8_UINT ||
         Format == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
}

// Planes whose copy footprint holds 32-bit float depth.
bool isFloatDepthPlane(DXGI_FORMAT Format, UINT Plane) {
  return Plane == 0 && (Format == DXGI_FORMAT_D32_FLOAT ||
                        Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
                        Format == DXGI_FORMAT_R32G8X24_TYPELESS);
}

// Byte offset of view texel X within a row of the viewed plane.
UINT videoDepthTexelOffset(DXGI_FORMAT View, UINT X) {
  switch (View) {
  case DXGI_FORMAT_R8_UNORM:
  case DXGI_FORMAT_R8_UINT:
  case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
  case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    return X;
  case DXGI_FORMAT_R8G8_UNORM:
  case DXGI_FORMAT_R8G8_UINT:
  case DXGI_FORMAT_R16_UINT:
  case DXGI_FORMAT_R16_UNORM:
    return X * 2;
  case DXGI_FORMAT_R16G16B16A16_UNORM:
  case DXGI_FORMAT_R16G16B16A16_UINT:
    return X * 8;
  case DXGI_FORMAT_R8G8_B8G8_UNORM:
  case DXGI_FORMAT_G8R8_G8B8_UNORM:
    return X / 2 * 4;
  default:
    return X * 4;
  }
}

// Decodes view texel X from Texel, the bytes videoDepthTexelOffset selects.
// Stencil views read the stencil plane's byte in green.
std::array<double, 4>
decodeVideoDepthTexel(DXGI_FORMAT View, const unsigned char *Texel, UINT X) {
  auto U16 = [&](UINT I) {
    UINT16 Value;
    std::memcpy(&Value, Texel + I * 2, sizeof(Value));
    return double(Value);
  };
  UINT32 Word;
  std::memcpy(&Word, Texel, sizeof(Word));
  float Float;
  std::memcpy(&Float, Texel, sizeof(Float));
  switch (View) {
  case DXGI_FORMAT_R8G8B8A8_UNORM:
    return {Texel[0] / 255.0, Texel[1] / 255.0, Texel[2] / 255.0,
            Texel[3] / 255.0};
  case DXGI_FORMAT_R8G8B8A8_UINT:
    return {double(Texel[0]), double(Texel[1]), double(Texel[2]),
            double(Texel[3])};
  case DXGI_FORMAT_R10G10B10A2_UNORM:
    return {(Word & 1023) / 1023.0, ((Word >> 10) & 1023) / 1023.0,
            ((Word >> 20) & 1023) / 1023.0, (Word >> 30) / 3.0};
  case DXGI_FORMAT_R10G10B10A2_UINT:
    return {double(Word & 1023), double((Word >> 10) & 1023),
            double((Word >> 20) & 1023), double(Word >> 30)};
  case DXGI_FORMAT_R16G16B16A16_UNORM:
    return {U16(0) / 65535.0, U16(1) / 65535.0, U16(2) / 65535.0,
            U16(3) / 65535.0};
  case DXGI_FORMAT_R16G16B16A16_UINT:
    return {U16(0), U16(1), U16(2), U16(3)};
  case DXGI_FORMAT_R8_UNORM:
    return {Texel[0] / 255.0, 0, 0, 1};
  case DXGI_FORMAT_R8G8_UNORM:
    return {Texel[0] / 255.0, Texel[1] / 255.0, 0, 1};
  case DXGI_FORMAT_R16G16_UNORM:
    return {U16(0) / 65535.0, U16(1) / 65535.0, 0, 1};
  case DXGI_FORMAT_R8_UINT:
    return {double(Texel[0]), 0, 0, 1};
  case DXGI_FORMAT_R8G8_UINT:
    return {double(Texel[0]), double(Texel[1]), 0, 1};
  case DXGI_FORMAT_R16_UINT:
    return {U16(0), 0, 0, 1};
  case DXGI_FORMAT_R16G16_UINT:
    return {U16(0), U16(1), 0, 1};
  case DXGI_FORMAT_R16_UNORM:
    return {U16(0) / 65535.0, 0, 0, 1};
  case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    return {(Word & 0xffffff) / 16777215.0, 0, 0, 1};
  case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
  case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    return {0, double(Texel[0]), 0, 1};
  case DXGI_FORMAT_R32_FLOAT:
  case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    return {double(Float), 0, 0, 1};
  case DXGI_FORMAT_R8G8_B8G8_UNORM:
    return {Texel[0] / 255.0, Texel[X & 1 ? 3 : 1] / 255.0, Texel[2] / 255.0,
            1};
  case DXGI_FORMAT_G8R8_G8B8_UNORM:
    return {Texel[1] / 255.0, Texel[X & 1 ? 2 : 0] / 255.0, Texel[3] / 255.0,
            1};
  default:
    return {};
  }
}

UINT videoDepthChannels(DXGI_FORMAT View) {
  switch (View) {
  case DXGI_FORMAT_R8_UINT:
  case DXGI_FORMAT_R16_UINT:
    return 1;
  case DXGI_FORMAT_R8G8_UINT:
  case DXGI_FORMAT_R16G16_UINT:
    return 2;
  default:
    return 4;
  }
}

// Marks the format-support bits the video/depth view probe exercises: sampled
// view formats, and video formats sampled through alias views or written
// through typed UAVs.
void videoDepthCoverage(DXGI_FORMAT Format, bool &Sample, bool &UAV) {
  for (const VideoDepthCase &Case : VideoDepthCases) {
    bool Video = Case.Resource >= DXGI_FORMAT_AYUV &&
                 Case.Resource <= DXGI_FORMAT_Y216 && Case.Resource == Format;
    if (Case.Kind == VideoDepthKind::Float && (Case.View == Format || Video))
      Sample = true;
    if (Case.Kind == VideoDepthKind::UAV && Video)
      UAV = true;
  }
}

HRESULT exerciseVideoDepthViews(ID3D12Device *Device) {
  constexpr char ShaderSource[] = R"(
cbuffer Dims : register(b0) { uint W; uint H; uint Mip; uint W0; uint H0; };
#if MODE_UAV
RWTexture2D<uint4> Tex : register(u1);
#elif MODE_UINT
Texture2D<uint4> Tex : register(t0);
#else
Texture2D<float4> Tex : register(t0);
SamplerState Point : register(s0);
#endif
#if MODE_FLOAT
RWStructuredBuffer<float4> Out : register(u0);
#else
RWStructuredBuffer<uint4> Out : register(u0);
#endif
[numthreads(1, 1, 1)]
void main(uint3 Id : SV_DispatchThreadID) {
  uint I = (Id.y * W + Id.x) * 3;
#if MODE_UAV
  Out[I] = Tex[Id.xy];
  Tex[Id.xy] = uint4(Id.x * 16 + Id.y + 1, Id.x + 2, Id.y + 3, 1);
#else
  Out[I] = Tex.Load(int3(Id.xy, Mip));
#endif
#if MODE_FLOAT
  Out[I + 1] =
      Tex.SampleLevel(Point, (float2(Id.xy) + 0.5) / float2(W, H), Mip);
  Out[I + 2] = Tex.GatherRed(Point, (float2(Id.xy) + 1.0) / float2(W0, H0));
#endif
}
)";
  D3D12_DESCRIPTOR_RANGE SRVRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
  D3D12_DESCRIPTOR_RANGE UAVRange{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 0, 0};
  D3D12_STATIC_SAMPLER_DESC Sampler{};
  Sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
  Sampler.AddressU = Sampler.AddressV = Sampler.AddressW =
      D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  Sampler.MaxLOD = D3D12_FLOAT32_MAX;
  ComPtr<ID3D12RootSignature> Roots[3];
  ComPtr<ID3D12PipelineState> Pipelines[3];
  HRESULT Result = S_OK;
  for (UINT Mode = 0; Mode < 3 && SUCCEEDED(Result); ++Mode) {
    D3D12_ROOT_PARAMETER Parameters[3]{};
    Parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    Parameters[0].Constants.Num32BitValues = 5;
    Parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    Parameters[1].DescriptorTable = {1, Mode == 2 ? &UAVRange : &SRVRange};
    Parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    D3D12_ROOT_SIGNATURE_DESC RootDesc{};
    RootDesc.NumParameters = UINT(std::size(Parameters));
    RootDesc.pParameters = Parameters;
    RootDesc.NumStaticSamplers = Mode == 0;
    RootDesc.pStaticSamplers = &Sampler;
    const D3D_SHADER_MACRO Defines[] = {{"MODE_FLOAT", Mode == 0 ? "1" : "0"},
                                        {"MODE_UINT", Mode == 1 ? "1" : "0"},
                                        {"MODE_UAV", Mode == 2 ? "1" : "0"},
                                        {nullptr, nullptr}};
    Result = createComputePipeline(
        Device, ShaderSource, sizeof(ShaderSource) - 1, RootDesc, Roots[Mode],
        Pipelines[Mode], nullptr, "cs_5_0", Defines);
  }
  if (FAILED(Result))
    return Result;

  D3D12_COMMAND_QUEUE_DESC QueueDesc{};
  QueueDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
  ComPtr<ID3D12CommandQueue> Queue;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  ComPtr<ID3D12Fence> Fence;
  D3D12_DESCRIPTOR_HEAP_DESC HeapDesc{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,
      D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  ComPtr<ID3D12DescriptorHeap> Views;
  Result = Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandAllocator(QueueDesc.Type,
                                            IID_PPV_ARGS(&Allocator));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandList(0, QueueDesc.Type, Allocator.Get(),
                                       nullptr, IID_PPV_ARGS(&List));
  if (SUCCEEDED(Result))
    Result =
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Fence));
  if (SUCCEEDED(Result))
    Result = Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&Views));
  if (FAILED(Result))
    return report("Create video/depth view command objects", Result);

  UINT64 FenceValue = 0;
  bool Good = true;
  for (const VideoDepthCase &Case : VideoDepthCases) {
    const bool UAV = Case.Kind == VideoDepthKind::UAV;
    D3D12_FEATURE_DATA_FORMAT_INFO Info{Case.Resource};
    if (FAILED(Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &Info,
                                           sizeof(Info))))
      Info.PlaneCount = 1;
    D3D12_RESOURCE_DESC TextureDesc{};
    TextureDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    TextureDesc.Width = Case.Width;
    TextureDesc.Height = Case.Height;
    TextureDesc.DepthOrArraySize = 1;
    TextureDesc.MipLevels = UINT16(Case.MipLevels);
    TextureDesc.Format = Case.Resource;
    TextureDesc.SampleDesc.Count = 1;
    TextureDesc.Flags = UAV ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
                            : D3D12_RESOURCE_FLAG_NONE;
    const UINT Subresources = Case.MipLevels * Info.PlaneCount;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT Footprints[4]{};
    UINT Rows[4]{};
    UINT64 RowBytes[4]{}, UploadBytes = 0;
    Device->GetCopyableFootprints(&TextureDesc, 0, Subresources, 0, Footprints,
                                  Rows, RowBytes, &UploadBytes);
    const UINT Viewed = Case.Mip + Case.Plane * Case.MipLevels;
    // Pixel-pair alias views hold one texel per pair; NV12-style chroma
    // planes are subsampled in both directions.
    UINT BaseWidth = Case.Width, BaseHeight = Case.Height;
    if (isPixelPairVideoFormat(Case.Resource))
      BaseWidth /= 2;
    if (Case.Plane && Info.PlaneCount == 2 && !isStencilViewFormat(Case.View)) {
      BaseWidth /= 2;
      BaseHeight /= 2;
    }
    const UINT ViewWidth = std::max(1u, BaseWidth >> Case.Mip);
    const UINT ViewHeight = std::max(1u, BaseHeight >> Case.Mip);
    const UINT OutCount = ViewWidth * ViewHeight * 3;
    const UINT OutBytes = OutCount * 16;
    const UINT64 TextureOut =
        (OutBytes + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) /
        D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT *
        D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;

    D3D12_HEAP_PROPERTIES Heap{};
    D3D12_RESOURCE_DESC BufferDesc{};
    BufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    BufferDesc.Width = UploadBytes;
    BufferDesc.Height = BufferDesc.DepthOrArraySize = BufferDesc.MipLevels = 1;
    BufferDesc.SampleDesc.Count = 1;
    BufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> Upload, Readback, Out, Texture;
    Heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    Result = Device->CreateCommittedResource(
        &Heap, D3D12_HEAP_FLAG_NONE, &BufferDesc,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&Upload));
    BufferDesc.Width = TextureOut + UploadBytes;
    Heap.Type = D3D12_HEAP_TYPE_READBACK;
    if (SUCCEEDED(Result))
      Result = Device->CreateCommittedResource(
          &Heap, D3D12_HEAP_FLAG_NONE, &BufferDesc,
          D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&Readback));
    BufferDesc.Width = OutBytes;
    BufferDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    Heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    if (SUCCEEDED(Result))
      Result = Device->CreateCommittedResource(
          &Heap, D3D12_HEAP_FLAG_NONE, &BufferDesc,
          D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&Out));
    if (SUCCEEDED(Result))
      Result = Device->CreateCommittedResource(
          &Heap, D3D12_HEAP_FLAG_NONE, &TextureDesc,
          D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&Texture));
    if (FAILED(Result)) {
      std::fprintf(stderr, "Video/depth case %s: create 0x%08lx\n", Case.Name,
                   static_cast<unsigned long>(Result));
      return report("Create video/depth view resources", Result);
    }

    // Deterministic bytes per subresource; float depth planes hold depths in
    // [0, 1] so the copy stores them unchanged.
    std::vector<unsigned char> Data(static_cast<size_t>(UploadBytes));
    for (UINT S = 0; S < Subresources; ++S) {
      const auto &Footprint = Footprints[S];
      for (UINT Y = 0; Y < Rows[S]; ++Y) {
        unsigned char *Row = Data.data() + Footprint.Offset +
                             UINT64(Y) * Footprint.Footprint.RowPitch;
        for (UINT64 B = 0; B < RowBytes[S]; ++B)
          Row[B] = static_cast<unsigned char>(B * 37 + Y * 101 + S * 59 + 11 +
                                              UINT(Case.Resource) * 7);
        if (isFloatDepthPlane(Case.Resource, S / Case.MipLevels))
          for (UINT X = 0; X < Footprint.Footprint.Width; ++X) {
            float Depth = float(X + Y * 8 + S * 3 + 1) / 64.0f;
            std::memcpy(Row + X * 4, &Depth, sizeof(Depth));
          }
      }
    }
    void *Mapped = nullptr;
    D3D12_RANGE NoRead{};
    Result = report("Map video/depth upload", Upload->Map(0, &NoRead, &Mapped));
    if (FAILED(Result))
      return Result;
    std::memcpy(Mapped, Data.data(), Data.size());
    Upload->Unmap(0, nullptr);

    D3D12_CPU_DESCRIPTOR_HANDLE Slot =
        Views->GetCPUDescriptorHandleForHeapStart();
    if (UAV) {
      D3D12_UNORDERED_ACCESS_VIEW_DESC UAVDesc{};
      UAVDesc.Format = Case.View;
      UAVDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
      UAVDesc.Texture2D.PlaneSlice = Case.Plane;
      Device->CreateUnorderedAccessView(Texture.Get(), nullptr, &UAVDesc, Slot);
    } else {
      D3D12_SHADER_RESOURCE_VIEW_DESC SRV{};
      SRV.Format = Case.View;
      SRV.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      SRV.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      SRV.Texture2D.MipLevels = Case.MipLevels;
      SRV.Texture2D.PlaneSlice = Case.Plane;
      Device->CreateShaderResourceView(Texture.Get(), &SRV, Slot);
    }

    D3D12_TEXTURE_COPY_LOCATION From{}, To{};
    From.pResource = Upload.Get();
    From.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    To.pResource = Texture.Get();
    To.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    for (UINT S = 0; S < Subresources; ++S) {
      From.PlacedFootprint = Footprints[S];
      To.SubresourceIndex = S;
      List->CopyTextureRegion(&To, 0, 0, 0, &From, nullptr);
    }
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Transition = {Texture.Get(),
                          D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          D3D12_RESOURCE_STATE_COPY_DEST,
                          UAV ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
                              : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    List->ResourceBarrier(1, &Barrier);
    const UINT Mode =
        Case.Kind == VideoDepthKind::FloatLoad ? 0 : UINT(Case.Kind);
    ID3D12DescriptorHeap *Heaps[] = {Views.Get()};
    List->SetDescriptorHeaps(1, Heaps);
    List->SetComputeRootSignature(Roots[Mode].Get());
    List->SetPipelineState(Pipelines[Mode].Get());
    const UINT Constants[] = {ViewWidth, ViewHeight, Case.Mip, BaseWidth,
                              BaseHeight};
    List->SetComputeRoot32BitConstants(0, 5, Constants, 0);
    List->SetComputeRootDescriptorTable(
        1, Views->GetGPUDescriptorHandleForHeapStart());
    List->SetComputeRootUnorderedAccessView(2, Out->GetGPUVirtualAddress());
    List->Dispatch(ViewWidth, ViewHeight, 1);
    D3D12_RESOURCE_BARRIER After[2]{};
    After[0].Type = After[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    After[0].Transition = {Out.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                           D3D12_RESOURCE_STATE_COPY_SOURCE};
    After[1].Transition = {Texture.Get(),
                           D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                           D3D12_RESOURCE_STATE_COPY_SOURCE};
    List->ResourceBarrier(UAV ? 2 : 1, After);
    List->CopyBufferRegion(Readback.Get(), 0, Out.Get(), 0, OutBytes);
    if (UAV) {
      From.pResource = Texture.Get();
      From.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      From.SubresourceIndex = Viewed;
      To.pResource = Readback.Get();
      To.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      To.PlacedFootprint = Footprints[Viewed];
      To.PlacedFootprint.Offset = TextureOut;
      List->CopyTextureRegion(&To, 0, 0, 0, &From, nullptr);
    }
    Result = report("Close video/depth list", List->Close());
    if (FAILED(Result))
      return Result;
    ID3D12CommandList *Lists[] = {List.Get()};
    Queue->ExecuteCommandLists(1, Lists);
    Result = waitQueue(Queue.Get(), Fence.Get(), ++FenceValue);
    if (SUCCEEDED(Result))
      Result = report("Reset video/depth allocator", Allocator->Reset());
    if (SUCCEEDED(Result))
      Result = report("Reset video/depth list",
                      List->Reset(Allocator.Get(), nullptr));
    if (FAILED(Result))
      return Result;

    D3D12_RANGE Read{0, SIZE_T(TextureOut + UploadBytes)};
    Result =
        report("Map video/depth readback", Readback->Map(0, &Read, &Mapped));
    if (FAILED(Result))
      return Result;
    const auto *Results = static_cast<const unsigned char *>(Mapped);
    // The expected value of view texel (X, Y), clamped like the sampler.
    auto Expected = [&](UINT Mip, UINT X, UINT Y) {
      X = std::min(X, std::max(1u, BaseWidth >> Mip) - 1);
      Y = std::min(Y, std::max(1u, BaseHeight >> Mip) - 1);
      const auto &Footprint = Footprints[Mip + Case.Plane * Case.MipLevels];
      return decodeVideoDepthTexel(Case.View,
                                   Data.data() + Footprint.Offset +
                                       UINT64(Y) *
                                           Footprint.Footprint.RowPitch +
                                       videoDepthTexelOffset(Case.View, X),
                                   X);
    };
    auto Got = [&](UINT Index) {
      std::array<double, 4> Value;
      for (UINT C = 0; C < 4; ++C) {
        UINT32 Bits;
        std::memcpy(&Bits, Results + Index * 16 + C * 4, sizeof(Bits));
        float Float;
        std::memcpy(&Float, &Bits, sizeof(Float));
        Value[C] = Case.Kind == VideoDepthKind::Float ||
                           Case.Kind == VideoDepthKind::FloatLoad
                       ? double(Float)
                       : double(Bits);
      }
      return Value;
    };
    auto Check = [&](const char *What, UINT X, UINT Y,
                     const std::array<double, 4> &Value,
                     const std::array<double, 4> &Want, UINT Channels) {
      bool Match = true;
      for (UINT C = 0; C < Channels; ++C)
        Match &= std::fabs(Value[C] - Want[C]) <= 1e-6;
      if (Match)
        return;
      Good = false;
      std::fprintf(stderr,
                   "Video/depth %s %s (%u, %u): got (%.9g, %.9g, %.9g, "
                   "%.9g), expected (%.9g, %.9g, %.9g, %.9g)\n",
                   Case.Name, What, X, Y, Value[0], Value[1], Value[2],
                   Value[3], Want[0], Want[1], Want[2], Want[3]);
    };
    const UINT Channels = UAV ? videoDepthChannels(Case.View) : 4;
    for (UINT Y = 0; Y < ViewHeight; ++Y)
      for (UINT X = 0; X < ViewWidth; ++X) {
        UINT Index = (Y * ViewWidth + X) * 3;
        Check("load", X, Y, Got(Index), Expected(Case.Mip, X, Y), Channels);
        if (Case.Kind == VideoDepthKind::Float) {
          Check("sample", X, Y, Got(Index + 1), Expected(Case.Mip, X, Y), 4);
          Check("gather", X, Y, Got(Index + 2),
                {Expected(0, X, Y + 1)[0], Expected(0, X + 1, Y + 1)[0],
                 Expected(0, X + 1, Y)[0], Expected(0, X, Y)[0]},
                4);
        }
        if (UAV) {
          std::array<double, 4> Stored{double(X * 16 + Y + 1), double(X + 2),
                                       double(Y + 3), 1};
          Check("store", X, Y,
                decodeVideoDepthTexel(
                    Case.View,
                    Results + TextureOut +
                        UINT64(Y) * Footprints[Viewed].Footprint.RowPitch +
                        videoDepthTexelOffset(Case.View, X),
                    X),
                Stored, Channels);
        }
      }
    D3D12_RANGE NoWrite{};
    Readback->Unmap(0, &NoWrite);
  }
  Result = report("Video and depth view results", Good ? S_OK : E_FAIL);
  if (SUCCEEDED(Result))
    std::printf("Video and depth views: %zu cases PASS\n",
                std::size(VideoDepthCases));
  return Result;
}

// The binding under test in the range-flag matrix. Table kinds come first;
// the last three are root descriptors.
enum class RangeFlagKind : UINT {
  CBV,
  BufferSRV,
  TextureSRV,
  BufferUAV,
  TextureUAV,
  Sampler,
  RootCBV,
  RootSRV,
  RootUAV,
};

const char *rangeFlagKindName(RangeFlagKind Kind) {
  static const char *const Names[] = {
      "CBV table",        "buffer SRV table",  "texture SRV table",
      "buffer UAV table", "texture UAV table", "sampler table",
      "root CBV",         "root SRV",          "root UAV"};
  return Names[UINT(Kind)];
}

bool isRootRangeFlagKind(RangeFlagKind Kind) {
  return Kind >= RangeFlagKind::RootCBV;
}

bool isUAVRangeFlagKind(RangeFlagKind Kind) {
  return Kind == RangeFlagKind::BufferUAV ||
         Kind == RangeFlagKind::TextureUAV || Kind == RangeFlagKind::RootUAV;
}

bool isTextureRangeFlagKind(RangeFlagKind Kind) {
  return Kind == RangeFlagKind::TextureSRV || Kind == RangeFlagKind::TextureUAV;
}

// Upload-heap kinds take late CPU data writes directly; the others copy from
// a late-written staging region inside the dispatch list.
bool isUploadRangeFlagKind(RangeFlagKind Kind) {
  return Kind == RangeFlagKind::CBV || Kind == RangeFlagKind::BufferSRV ||
         Kind == RangeFlagKind::RootCBV || Kind == RangeFlagKind::RootSRV;
}

HRESULT createRangeFlagRoot(ID3D12Device *Device, RangeFlagKind Kind,
                            bool Legacy, UINT Flags,
                            ComPtr<ID3D12RootSignature> &Root) {
  const bool Sampler = Kind == RangeFlagKind::Sampler;
  const D3D12_DESCRIPTOR_RANGE_TYPE Type =
      Kind == RangeFlagKind::CBV ? D3D12_DESCRIPTOR_RANGE_TYPE_CBV
      : Kind == RangeFlagKind::BufferSRV || Kind == RangeFlagKind::TextureSRV
          ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV
      : Sampler ? D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER
                : D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
  const UINT Register = isUAVRangeFlagKind(Kind) ? 1 : 0;
  D3D12_DESCRIPTOR_RANGE Ranges[2] = {
      {Type, 1, Register, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0}};
  D3D12_DESCRIPTOR_RANGE1 Ranges1[2] = {
      {Type, 1, Register, 0, static_cast<D3D12_DESCRIPTOR_RANGE_FLAGS>(Flags),
       0},
      {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0,
       D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0}};
  D3D12_ROOT_PARAMETER Parameters[4]{};
  D3D12_ROOT_PARAMETER1 Parameters1[4]{};
  Parameters[0].ParameterType = Parameters1[0].ParameterType =
      D3D12_ROOT_PARAMETER_TYPE_UAV;
  Parameters[0].Descriptor = {0, 0};
  Parameters1[0].Descriptor = {0, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
  Parameters[1].ParameterType = Parameters1[1].ParameterType =
      D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  Parameters[1].Constants = Parameters1[1].Constants = {7, 0, 3};
  if (isRootRangeFlagKind(Kind)) {
    Parameters[2].ParameterType = Parameters1[2].ParameterType =
        Kind == RangeFlagKind::RootCBV   ? D3D12_ROOT_PARAMETER_TYPE_CBV
        : Kind == RangeFlagKind::RootSRV ? D3D12_ROOT_PARAMETER_TYPE_SRV
                                         : D3D12_ROOT_PARAMETER_TYPE_UAV;
    Parameters[2].Descriptor = {Register, 0};
    Parameters1[2].Descriptor = {
        Register, 0, static_cast<D3D12_ROOT_DESCRIPTOR_FLAGS>(Flags)};
  } else {
    Parameters[2].ParameterType = Parameters1[2].ParameterType =
        D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    Parameters[2].DescriptorTable = {1, &Ranges[0]};
    Parameters1[2].DescriptorTable = {1, &Ranges1[0]};
  }
  Parameters[3].ParameterType = Parameters1[3].ParameterType =
      D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  Parameters[3].DescriptorTable = {1, &Ranges[1]};
  Parameters1[3].DescriptorTable = {1, &Ranges1[1]};
  const UINT Count = Sampler ? 4 : 3;
  D3D12_VERSIONED_ROOT_SIGNATURE_DESC Desc{};
  if (Legacy) {
    Desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    Desc.Desc_1_0 = {Count, Parameters, 0, nullptr,
                     D3D12_ROOT_SIGNATURE_FLAG_NONE};
  } else {
    Desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    Desc.Desc_1_1 = {Count, Parameters1, 0, nullptr,
                     D3D12_ROOT_SIGNATURE_FLAG_NONE};
  }
  ComPtr<ID3DBlob> Blob, Errors;
  HRESULT Result = D3D12SerializeVersionedRootSignature(&Desc, &Blob, &Errors);
  if (FAILED(Result))
    return Result;
  return Device->CreateRootSignature(
      0, Blob->GetBufferPointer(), Blob->GetBufferSize(),
      IID_PPV_ARGS(Root.ReleaseAndGetAddressOf()));
}

// Executes every legal descriptor-range and root-descriptor flag set against
// each view kind and checks that the runtime rejects the illegal ones.
// Volatile descriptors are written after recording, non-DATA_STATIC data is
// written after recording, and buffer views keep bounds checks for every
// flag set, as stock WARP always does.
HRESULT exerciseRangeFlags(ID3D12Device *Device) {
  constexpr char ShaderSource[] = R"(
RWByteAddressBuffer Out : register(u0);
cbuffer Args : register(b7) { uint Slot; uint Phase; uint ReadOnly; };
#if KIND == 0 || KIND == 6
cbuffer Input : register(b0) { uint4 Value; };
#define READ0 Value.z
#define READ1 Value.w
#elif KIND == 1
Buffer<uint> Input : register(t0);
#define READ0 Input[1]
#define READ1 Input[4]
#elif KIND == 2
Texture2D<uint> Input : register(t0);
#define READ0 Input.Load(int3(1, 0, 0))
#define READ1 Input.Load(int3(2, 0, 0))
#elif KIND == 3
RWStructuredBuffer<uint> Input : register(u1);
#define READ0 Input[1]
#define READ1 Input[4]
#define WRITE(V) Input[1] = V; Input[4] = 0x5157
#elif KIND == 4
RWTexture2D<uint> Input : register(u1);
#define READ0 Input[uint2(1, 0)]
#define READ1 Input[uint2(2, 0)]
#define WRITE(V) Input[uint2(1, 0)] = V; Input[uint2(2, 1)] = 0x5157
#elif KIND == 5
Texture2D<float> Image : register(t0);
SamplerState Input : register(s0);
#define READ0 asuint(Image.SampleLevel(Input, float2(1.25, 0.5), 0))
#define READ1 asuint(Image.SampleLevel(Input, float2(0.25, 0.5), 0))
#elif KIND == 7
ByteAddressBuffer Input : register(t0);
#define READ0 Input.Load(8)
#define READ1 Input.Load(12)
#else
RWByteAddressBuffer Input : register(u1);
#define READ0 Input.Load(8)
#define READ1 Input.Load(12)
#define WRITE(V) Input.Store(8, V)
#endif
[numthreads(1, 1, 1)] void main() {
  uint V = READ0;
  Out.Store2(Slot * 16 + Phase * 8, uint2(V, READ1));
#ifdef WRITE
  if (!ReadOnly) {
    WRITE(V + 0x100);
  }
#endif
}
)";
  D3D12_FEATURE_DATA_ROOT_SIGNATURE Support{D3D_ROOT_SIGNATURE_VERSION_1_1};
  HRESULT Result =
      report("Query range-flag root-signature version",
             Device->CheckFeatureSupport(D3D12_FEATURE_ROOT_SIGNATURE, &Support,
                                         sizeof(Support)));
  if (FAILED(Result))
    return Result;
  if (Support.HighestVersion < D3D_ROOT_SIGNATURE_VERSION_1_1)
    return report("Range flags require Root Signature 1.1", E_FAIL);

  constexpr UINT DV = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
  constexpr UINT Data = D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
  constexpr UINT WhileSet =
      D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE;
  constexpr UINT Static = D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC;
  constexpr UINT Bounds =
      D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_STATIC_KEEPING_BUFFER_BOUNDS_CHECKS;
  struct Config {
    bool Legacy;
    UINT Flags;
  };
  const Config TableConfigs[] = {{true, 0},
                                 {false, 0},
                                 {false, DV},
                                 {false, Data},
                                 {false, WhileSet},
                                 {false, Static},
                                 {false, DV | Data},
                                 {false, DV | WhileSet},
                                 {false, Bounds},
                                 {false, Bounds | Data},
                                 {false, Bounds | WhileSet},
                                 {false, Bounds | Static}};
  const Config SamplerConfigs[] = {{true, 0}, {false, 0}, {false, DV}};
  const Config RootConfigs[] = {
      {true, 0}, {false, 0}, {false, Data}, {false, WhileSet}, {false, Static}};
  struct Case {
    RangeFlagKind Kind;
    bool Legacy;
    UINT Flags;
  };
  std::vector<Case> Cases, Invalid;
  for (UINT K = 0; K <= UINT(RangeFlagKind::RootUAV); ++K) {
    auto Kind = static_cast<RangeFlagKind>(K);
    if (Kind == RangeFlagKind::Sampler) {
      for (const Config &C : SamplerConfigs)
        Cases.push_back({Kind, C.Legacy, C.Flags});
      for (UINT Flags : {Data, WhileSet, Static, Bounds, DV | Data})
        Invalid.push_back({Kind, false, Flags});
    } else if (isRootRangeFlagKind(Kind)) {
      for (const Config &C : RootConfigs)
        Cases.push_back({Kind, C.Legacy, C.Flags});
      for (UINT Flags : {Data | Static, WhileSet | Static})
        Invalid.push_back({Kind, false, Flags});
    } else {
      for (const Config &C : TableConfigs)
        Cases.push_back({Kind, C.Legacy, C.Flags});
      for (UINT Flags : {DV | Static, DV | Bounds, Data | Static})
        Invalid.push_back({Kind, false, Flags});
    }
  }

  // Runtime and driver validation must refuse illegal flag sets without
  // removing the device.
  for (const Case &C : Invalid) {
    ComPtr<ID3D12RootSignature> Root;
    if (SUCCEEDED(
            createRangeFlagRoot(Device, C.Kind, C.Legacy, C.Flags, Root)) ||
        Root) {
      std::fprintf(stderr, "Range flags: %s flags 0x%x were accepted\n",
                   rangeFlagKindName(C.Kind), C.Flags);
      return report("Illegal range flags accepted", E_FAIL);
    }
  }
  Result = report("Device state after illegal range flags",
                  Device->GetDeviceRemovedReason());
  if (FAILED(Result))
    return Result;

  const UINT CaseCount = UINT(Cases.size());
  ComPtr<ID3DBlob> Shaders[9];
  for (UINT K = 0; K < 9; ++K) {
    std::string Kind = std::to_string(K);
    const D3D_SHADER_MACRO Defines[] = {{"KIND", Kind.c_str()},
                                        {nullptr, nullptr}};
    ComPtr<ID3DBlob> Errors;
    Result = D3DCompile(ShaderSource, sizeof(ShaderSource) - 1, "range flags",
                        Defines, nullptr, "main", "cs_5_1", 0, 0, &Shaders[K],
                        &Errors);
    if (FAILED(Result)) {
      if (Errors)
        std::fprintf(stderr, "%.*s\n", int(Errors->GetBufferSize()),
                     static_cast<const char *>(Errors->GetBufferPointer()));
      return report("Compile range-flag shader", Result);
    }
  }
  std::vector<ComPtr<ID3D12RootSignature>> Roots(CaseCount);
  std::vector<ComPtr<ID3D12PipelineState>> Pipelines(CaseCount);
  for (UINT I = 0; I < CaseCount; ++I) {
    const Case &C = Cases[I];
    Result = createRangeFlagRoot(Device, C.Kind, C.Legacy, C.Flags, Roots[I]);
    if (FAILED(Result)) {
      std::fprintf(stderr, "Range flags: %s %s flags 0x%x rejected\n",
                   rangeFlagKindName(C.Kind), C.Legacy ? "1.0" : "1.1",
                   C.Flags);
      return report("Create range-flag root", Result);
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC PipelineDesc{};
    PipelineDesc.pRootSignature = Roots[I].Get();
    ID3DBlob *Shader = Shaders[UINT(C.Kind)].Get();
    PipelineDesc.CS = {Shader->GetBufferPointer(), Shader->GetBufferSize()};
    Result = report("Create range-flag pipeline",
                    Device->CreateComputePipelineState(
                        &PipelineDesc, IID_PPV_ARGS(&Pipelines[I])));
    if (FAILED(Result))
      return Result;
  }

  constexpr UINT RegionBytes = 256, StagingBytes = 512, Words = 64;
  const UINT DecoyStaging = CaseCount * StagingBytes;
  const UINT ImageStaging = DecoyStaging + StagingBytes;
  const UINT OutBytes = CaseCount * 16;
  const UINT BufferReadback = OutBytes;
  const UINT TextureReadback =
      (BufferReadback + CaseCount * RegionBytes + StagingBytes - 1) /
      StagingBytes * StagingBytes;
  const UINT ReadbackBytes = TextureReadback + CaseCount * StagingBytes;
  D3D12_HEAP_PROPERTIES Heap{};
  D3D12_RESOURCE_DESC BufferDesc{};
  BufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  BufferDesc.Height = BufferDesc.DepthOrArraySize = BufferDesc.MipLevels = 1;
  BufferDesc.SampleDesc.Count = 1;
  BufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  auto CreateBuffer = [&](D3D12_HEAP_TYPE Type, UINT Bytes,
                          D3D12_RESOURCE_STATES State,
                          ComPtr<ID3D12Resource> &Buffer) {
    Heap.Type = Type;
    BufferDesc.Width = Bytes;
    BufferDesc.Flags = Type == D3D12_HEAP_TYPE_DEFAULT
                           ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
                           : D3D12_RESOURCE_FLAG_NONE;
    return Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE,
                                           &BufferDesc, State, nullptr,
                                           IID_PPV_ARGS(&Buffer));
  };
  auto CreateTexture = [&](DXGI_FORMAT Format, UINT Width, UINT Height,
                           bool UAV, ComPtr<ID3D12Resource> &Texture) {
    D3D12_RESOURCE_DESC Desc{};
    Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    Desc.Width = Width;
    Desc.Height = Height;
    Desc.DepthOrArraySize = Desc.MipLevels = 1;
    Desc.Format = Format;
    Desc.SampleDesc.Count = 1;
    Desc.Flags = UAV ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
                     : D3D12_RESOURCE_FLAG_NONE;
    Heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    return Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE, &Desc,
                                           D3D12_RESOURCE_STATE_COPY_DEST,
                                           nullptr, IID_PPV_ARGS(&Texture));
  };
  ComPtr<ID3D12Resource> Inputs, DecoyInputs, Staging, UAVBuffer, DecoyUAV, Out,
      Readback, DecoySRVTexture, DecoyUAVTexture, Image;
  std::vector<ComPtr<ID3D12Resource>> Textures(CaseCount);
  Result = CreateBuffer(D3D12_HEAP_TYPE_UPLOAD, CaseCount * RegionBytes,
                        D3D12_RESOURCE_STATE_GENERIC_READ, Inputs);
  if (SUCCEEDED(Result))
    Result = CreateBuffer(D3D12_HEAP_TYPE_UPLOAD, RegionBytes,
                          D3D12_RESOURCE_STATE_GENERIC_READ, DecoyInputs);
  if (SUCCEEDED(Result))
    Result = CreateBuffer(D3D12_HEAP_TYPE_UPLOAD, ImageStaging + StagingBytes,
                          D3D12_RESOURCE_STATE_GENERIC_READ, Staging);
  if (SUCCEEDED(Result))
    Result = CreateBuffer(D3D12_HEAP_TYPE_DEFAULT, CaseCount * RegionBytes,
                          D3D12_RESOURCE_STATE_COPY_DEST, UAVBuffer);
  if (SUCCEEDED(Result))
    Result = CreateBuffer(D3D12_HEAP_TYPE_DEFAULT, RegionBytes,
                          D3D12_RESOURCE_STATE_COPY_DEST, DecoyUAV);
  if (SUCCEEDED(Result))
    Result = CreateBuffer(D3D12_HEAP_TYPE_DEFAULT, OutBytes,
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS, Out);
  if (SUCCEEDED(Result))
    Result = CreateBuffer(D3D12_HEAP_TYPE_READBACK, ReadbackBytes,
                          D3D12_RESOURCE_STATE_COPY_DEST, Readback);
  if (SUCCEEDED(Result))
    Result = CreateTexture(DXGI_FORMAT_R32_UINT, 2, 2, false, DecoySRVTexture);
  if (SUCCEEDED(Result))
    Result = CreateTexture(DXGI_FORMAT_R32_UINT, 2, 2, true, DecoyUAVTexture);
  if (SUCCEEDED(Result))
    Result = CreateTexture(DXGI_FORMAT_R32_FLOAT, 2, 1, false, Image);
  for (UINT I = 0; I < CaseCount && SUCCEEDED(Result); ++I)
    if (isTextureRangeFlagKind(Cases[I].Kind))
      Result = CreateTexture(DXGI_FORMAT_R32_UINT, 2, 2,
                             Cases[I].Kind == RangeFlagKind::TextureUAV,
                             Textures[I]);
  if (FAILED(Result))
    return report("Create range-flag resources", Result);

  UINT *InputWords = nullptr, *DecoyWords = nullptr;
  unsigned char *StagingBytesPtr = nullptr;
  D3D12_RANGE NoRead{};
  Result = Inputs->Map(0, &NoRead, reinterpret_cast<void **>(&InputWords));
  if (SUCCEEDED(Result))
    Result =
        DecoyInputs->Map(0, &NoRead, reinterpret_cast<void **>(&DecoyWords));
  if (SUCCEEDED(Result))
    Result =
        Staging->Map(0, &NoRead, reinterpret_cast<void **>(&StagingBytesPtr));
  if (FAILED(Result) || !InputWords || !DecoyWords || !StagingBytesPtr)
    return report("Map range-flag uploads", FAILED(Result) ? Result : E_FAIL);

  auto RealValue = [](UINT I) { return 0x10000u * (I + 1) + 0x1234u; };
  auto StaleValue = [](UINT I) { return 0x5000000u | (I << 8); };
  auto GuardWord = [](UINT I, UINT W) { return 0xBAD00000u | (I << 8) | W; };
  auto BufferWord = [&](UINT I, UINT W, UINT V) {
    return W == 2 ? V : W == 3 ? V ^ 0xFFFFu : GuardWord(I, W);
  };
  // Texel (1, 0) holds the value; the rest are guards.
  auto TexelWord = [&](UINT I, UINT X, UINT Y, UINT V) {
    return X == 1 && Y == 0 ? V : GuardWord(I, 0x80 | (Y << 4) | X);
  };
  auto WriteData = [&](UINT I, bool Real) {
    const UINT V = Real ? RealValue(I) : StaleValue(I);
    const RangeFlagKind Kind = Cases[I].Kind;
    if (isUploadRangeFlagKind(Kind)) {
      for (UINT W = 0; W < Words; ++W)
        InputWords[I * Words + W] = BufferWord(I, W, V);
    } else if (isTextureRangeFlagKind(Kind)) {
      for (UINT Y = 0; Y < 2; ++Y)
        for (UINT X = 0; X < 2; ++X) {
          UINT Word = TexelWord(I, X, Y, V);
          std::memcpy(StagingBytesPtr + I * StagingBytes + Y * 256 + X * 4,
                      &Word, sizeof(Word));
        }
    } else if (Kind != RangeFlagKind::Sampler) {
      for (UINT W = 0; W < Words; ++W) {
        UINT Word = BufferWord(I, W, V);
        std::memcpy(StagingBytesPtr + I * StagingBytes + W * 4, &Word,
                    sizeof(Word));
      }
    }
  };
  auto DataStatic = [&](const Case &C) {
    return !C.Legacy && (C.Flags & Static);
  };
  auto DescriptorsVolatile = [&](const Case &C) {
    return C.Legacy || (C.Flags & DV);
  };
  auto ReadOnly = [&](const Case &C) {
    return isUAVRangeFlagKind(C.Kind) && !C.Legacy &&
           (C.Flags & (WhileSet | Static));
  };
  for (UINT W = 0; W < Words; ++W) {
    UINT Word = 0xDEC00000u | W;
    DecoyWords[W] = Word;
    std::memcpy(StagingBytesPtr + DecoyStaging + W * 4, &Word, sizeof(Word));
    std::memcpy(StagingBytesPtr + DecoyStaging + 256 + W * 4, &Word,
                sizeof(Word));
  }
  const float ImageTexels[] = {1.0f, 2.0f};
  std::memcpy(StagingBytesPtr + ImageStaging, ImageTexels, sizeof(ImageTexels));
  for (UINT I = 0; I < CaseCount; ++I)
    WriteData(I, DataStatic(Cases[I]));

  D3D12_COMMAND_QUEUE_DESC QueueDesc{};
  QueueDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
  ComPtr<ID3D12CommandQueue> Queue;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  ComPtr<ID3D12Fence> Fence;
  ComPtr<ID3D12DescriptorHeap> Views, CPUViews, Samplers, CPUSamplers;
  Result = Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandAllocator(QueueDesc.Type,
                                            IID_PPV_ARGS(&Allocator));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandList(0, QueueDesc.Type, Allocator.Get(),
                                       nullptr, IID_PPV_ARGS(&List));
  if (SUCCEEDED(Result))
    Result =
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Fence));
  D3D12_DESCRIPTOR_HEAP_DESC HeapDesc{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, CaseCount + 1,
      D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  if (SUCCEEDED(Result))
    Result = Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&Views));
  HeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
  if (SUCCEEDED(Result))
    Result = Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&CPUViews));
  HeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
  HeapDesc.NumDescriptors = CaseCount;
  if (SUCCEEDED(Result))
    Result =
        Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&CPUSamplers));
  HeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  if (SUCCEEDED(Result))
    Result = Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&Samplers));
  if (FAILED(Result))
    return report("Create range-flag command objects", Result);
  const UINT ViewStride = Device->GetDescriptorHandleIncrementSize(
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  const UINT SamplerStride = Device->GetDescriptorHandleIncrementSize(
      D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
  auto ViewSlot = [&](ID3D12DescriptorHeap *Heap, UINT I) {
    auto Handle = Heap->GetCPUDescriptorHandleForHeapStart();
    Handle.ptr += SIZE_T(I) * ViewStride;
    return Handle;
  };
  auto SamplerSlot = [&](ID3D12DescriptorHeap *Heap, UINT I) {
    auto Handle = Heap->GetCPUDescriptorHandleForHeapStart();
    Handle.ptr += SIZE_T(I) * SamplerStride;
    return Handle;
  };
  // Writes the descriptor of case I, or its decoy, into Slot.
  auto CreateDescriptor = [&](UINT I, bool Decoy,
                              D3D12_CPU_DESCRIPTOR_HANDLE Slot) {
    switch (Cases[I].Kind) {
    case RangeFlagKind::CBV: {
      D3D12_CONSTANT_BUFFER_VIEW_DESC Desc{
          Decoy ? DecoyInputs->GetGPUVirtualAddress()
                : Inputs->GetGPUVirtualAddress() + I * RegionBytes,
          RegionBytes};
      Device->CreateConstantBufferView(&Desc, Slot);
      break;
    }
    case RangeFlagKind::BufferSRV: {
      D3D12_SHADER_RESOURCE_VIEW_DESC Desc{};
      Desc.Format = DXGI_FORMAT_R32_UINT;
      Desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
      Desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      Desc.Buffer.FirstElement = Decoy ? 1 : I * Words + 1;
      Desc.Buffer.NumElements = 4;
      Device->CreateShaderResourceView(Decoy ? DecoyInputs.Get() : Inputs.Get(),
                                       &Desc, Slot);
      break;
    }
    case RangeFlagKind::TextureSRV: {
      D3D12_SHADER_RESOURCE_VIEW_DESC Desc{};
      Desc.Format = DXGI_FORMAT_R32_UINT;
      Desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      Desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      Desc.Texture2D.MipLevels = 1;
      Device->CreateShaderResourceView(
          Decoy ? DecoySRVTexture.Get() : Textures[I].Get(), &Desc, Slot);
      break;
    }
    case RangeFlagKind::BufferUAV: {
      D3D12_UNORDERED_ACCESS_VIEW_DESC Desc{};
      Desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
      Desc.Buffer.FirstElement = Decoy ? 1 : I * Words + 1;
      Desc.Buffer.NumElements = 4;
      Desc.Buffer.StructureByteStride = 4;
      Device->CreateUnorderedAccessView(
          Decoy ? DecoyUAV.Get() : UAVBuffer.Get(), nullptr, &Desc, Slot);
      break;
    }
    case RangeFlagKind::TextureUAV: {
      D3D12_UNORDERED_ACCESS_VIEW_DESC Desc{};
      Desc.Format = DXGI_FORMAT_R32_UINT;
      Desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
      Device->CreateUnorderedAccessView(Decoy ? DecoyUAVTexture.Get()
                                              : Textures[I].Get(),
                                        nullptr, &Desc, Slot);
      break;
    }
    case RangeFlagKind::Sampler: {
      D3D12_SAMPLER_DESC Desc{};
      Desc.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
      Desc.AddressU = Decoy ? D3D12_TEXTURE_ADDRESS_MODE_BORDER
                            : D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
      Desc.AddressV = Desc.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
      Desc.MaxAnisotropy = 1;
      Desc.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
      Desc.MaxLOD = D3D12_FLOAT32_MAX;
      Device->CreateSampler(&Desc, Slot);
      break;
    }
    default:
      break;
    }
  };
  for (UINT I = 0; I < CaseCount; ++I) {
    const Case &C = Cases[I];
    if (isRootRangeFlagKind(C.Kind))
      continue;
    const bool Sampler = C.Kind == RangeFlagKind::Sampler;
    auto Real = Sampler ? SamplerSlot(CPUSamplers.Get(), I)
                        : ViewSlot(CPUViews.Get(), I);
    auto Bound =
        Sampler ? SamplerSlot(Samplers.Get(), I) : ViewSlot(Views.Get(), I);
    CreateDescriptor(I, false, Real);
    if (DescriptorsVolatile(C))
      CreateDescriptor(I, true, Bound);
    else
      Device->CopyDescriptorsSimple(
          1, Bound, Real,
          Sampler ? D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER
                  : D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  }
  {
    D3D12_SHADER_RESOURCE_VIEW_DESC Desc{};
    Desc.Format = DXGI_FORMAT_R32_FLOAT;
    Desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    Desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    Desc.Texture2D.MipLevels = 1;
    Device->CreateShaderResourceView(Image.Get(), &Desc,
                                     ViewSlot(Views.Get(), CaseCount));
  }

  auto Transition = [&](ID3D12Resource *Resource, D3D12_RESOURCE_STATES Before,
                        D3D12_RESOURCE_STATES After) {
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Transition = {Resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          Before, After};
    List->ResourceBarrier(1, &Barrier);
  };
  auto Footprint = [&](UINT Offset, DXGI_FORMAT Format, UINT Width,
                       UINT Height) {
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT Placed{};
    Placed.Offset = Offset;
    Placed.Footprint = {Format, Width, Height, 1, 256};
    return Placed;
  };
  auto CopyToTexture = [&](ID3D12Resource *Texture, UINT Offset,
                           DXGI_FORMAT Format, UINT Width, UINT Height) {
    D3D12_TEXTURE_COPY_LOCATION To{}, From{};
    To.pResource = Texture;
    To.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    From.pResource = Staging.Get();
    From.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    From.PlacedFootprint = Footprint(Offset, Format, Width, Height);
    List->CopyTextureRegion(&To, 0, 0, 0, &From, nullptr);
  };
  auto TextureState = [](RangeFlagKind Kind) {
    return Kind == RangeFlagKind::TextureUAV
               ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
               : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
  };
  // Initialization list: decoys, the sampled image and DATA_STATIC data.
  auto InitializeCase = [&](UINT I) {
    const Case &C = Cases[I];
    if (isTextureRangeFlagKind(C.Kind)) {
      CopyToTexture(Textures[I].Get(), I * StagingBytes, DXGI_FORMAT_R32_UINT,
                    2, 2);
      Transition(Textures[I].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                 TextureState(C.Kind));
    } else if (C.Kind == RangeFlagKind::BufferUAV ||
               C.Kind == RangeFlagKind::RootUAV) {
      List->CopyBufferRegion(UAVBuffer.Get(), I * RegionBytes, Staging.Get(),
                             I * StagingBytes, RegionBytes);
    }
  };
  List->CopyBufferRegion(DecoyUAV.Get(), 0, Staging.Get(), DecoyStaging,
                         RegionBytes);
  Transition(DecoyUAV.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  CopyToTexture(DecoySRVTexture.Get(), DecoyStaging, DXGI_FORMAT_R32_UINT, 2,
                2);
  CopyToTexture(DecoyUAVTexture.Get(), DecoyStaging, DXGI_FORMAT_R32_UINT, 2,
                2);
  CopyToTexture(Image.Get(), ImageStaging, DXGI_FORMAT_R32_FLOAT, 2, 1);
  Transition(DecoySRVTexture.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  Transition(DecoyUAVTexture.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  Transition(Image.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  for (UINT I = 0; I < CaseCount; ++I)
    if (DataStatic(Cases[I]))
      InitializeCase(I);
  UINT64 FenceValue = 0;
  Result = report("Close range-flag initialization", List->Close());
  if (FAILED(Result))
    return Result;
  ID3D12CommandList *Lists[] = {List.Get()};
  Queue->ExecuteCommandLists(1, Lists);
  Result = waitQueue(Queue.Get(), Fence.Get(), ++FenceValue);
  if (SUCCEEDED(Result))
    Result = Allocator->Reset();
  if (SUCCEEDED(Result))
    Result = List->Reset(Allocator.Get(), nullptr);
  if (FAILED(Result))
    return report("Reset range-flag list", Result);

  // Main list: non-static data arrives through copies recorded ahead of the
  // bindings, from staging written only after Close.
  for (UINT I = 0; I < CaseCount; ++I)
    if (!DataStatic(Cases[I]))
      InitializeCase(I);
  Transition(UAVBuffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  ID3D12DescriptorHeap *Heaps[] = {Views.Get(), Samplers.Get()};
  List->SetDescriptorHeaps(2, Heaps);
  D3D12_RESOURCE_BARRIER UAVBarrier{};
  UAVBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  for (UINT I = 0; I < CaseCount; ++I) {
    const Case &C = Cases[I];
    List->SetComputeRootSignature(Roots[I].Get());
    List->SetPipelineState(Pipelines[I].Get());
    List->SetComputeRootUnorderedAccessView(0, Out->GetGPUVirtualAddress());
    const UINT Constants[] = {I, 0, ReadOnly(C) ? 1u : 0u};
    List->SetComputeRoot32BitConstants(1, 3, Constants, 0);
    switch (C.Kind) {
    case RangeFlagKind::RootCBV:
      List->SetComputeRootConstantBufferView(2, Inputs->GetGPUVirtualAddress() +
                                                    I * RegionBytes);
      break;
    case RangeFlagKind::RootSRV:
      List->SetComputeRootShaderResourceView(2, Inputs->GetGPUVirtualAddress() +
                                                    I * RegionBytes);
      break;
    case RangeFlagKind::RootUAV:
      List->SetComputeRootUnorderedAccessView(
          2, UAVBuffer->GetGPUVirtualAddress() + I * RegionBytes);
      break;
    case RangeFlagKind::Sampler: {
      auto Table = Samplers->GetGPUDescriptorHandleForHeapStart();
      Table.ptr += UINT64(I) * SamplerStride;
      List->SetComputeRootDescriptorTable(2, Table);
      Table = Views->GetGPUDescriptorHandleForHeapStart();
      Table.ptr += UINT64(CaseCount) * ViewStride;
      List->SetComputeRootDescriptorTable(3, Table);
      break;
    }
    default: {
      auto Table = Views->GetGPUDescriptorHandleForHeapStart();
      Table.ptr += UINT64(I) * ViewStride;
      List->SetComputeRootDescriptorTable(2, Table);
      break;
    }
    }
    List->Dispatch(1, 1, 1);
    List->ResourceBarrier(1, &UAVBarrier);
    List->SetComputeRoot32BitConstant(1, 1, 1);
    List->Dispatch(1, 1, 1);
    List->ResourceBarrier(1, &UAVBarrier);
  }
  Transition(Out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
             D3D12_RESOURCE_STATE_COPY_SOURCE);
  Transition(UAVBuffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
             D3D12_RESOURCE_STATE_COPY_SOURCE);
  List->CopyBufferRegion(Readback.Get(), 0, Out.Get(), 0, OutBytes);
  List->CopyBufferRegion(Readback.Get(), BufferReadback, UAVBuffer.Get(), 0,
                         CaseCount * RegionBytes);
  for (UINT I = 0; I < CaseCount; ++I) {
    if (Cases[I].Kind != RangeFlagKind::TextureUAV)
      continue;
    Transition(Textures[I].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION To{}, From{};
    From.pResource = Textures[I].Get();
    From.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    To.pResource = Readback.Get();
    To.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    To.PlacedFootprint = Footprint(TextureReadback + I * StagingBytes,
                                   DXGI_FORMAT_R32_UINT, 2, 2);
    List->CopyTextureRegion(&To, 0, 0, 0, &From, nullptr);
  }
  Result = report("Close range-flag list", List->Close());
  if (FAILED(Result))
    return Result;

  // Legal post-record updates: volatile descriptors and non-static data.
  for (UINT I = 0; I < CaseCount; ++I) {
    const Case &C = Cases[I];
    if (!DataStatic(C))
      WriteData(I, true);
    if (isRootRangeFlagKind(C.Kind) || !DescriptorsVolatile(C))
      continue;
    if (C.Kind == RangeFlagKind::Sampler)
      Device->CopyDescriptorsSimple(1, SamplerSlot(Samplers.Get(), I),
                                    SamplerSlot(CPUSamplers.Get(), I),
                                    D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    else
      Device->CopyDescriptorsSimple(1, ViewSlot(Views.Get(), I),
                                    ViewSlot(CPUViews.Get(), I),
                                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  }
  Queue->ExecuteCommandLists(1, Lists);
  Result = waitQueue(Queue.Get(), Fence.Get(), ++FenceValue);
  if (FAILED(Result))
    return report("Execute range-flag list", Result);

  const UINT *Results = nullptr;
  D3D12_RANGE Read{0, ReadbackBytes};
  Result = report("Map range-flag readback",
                  Readback->Map(0, &Read, (void **)&Results));
  if (FAILED(Result) || !Results)
    return FAILED(Result) ? Result : E_FAIL;
  auto ReadWord = [&](UINT Offset) {
    UINT Word;
    std::memcpy(&Word,
                reinterpret_cast<const unsigned char *>(Results) + Offset,
                sizeof(Word));
    return Word;
  };
  bool Good = true;
  auto Check = [&](UINT I, const char *What, UINT Got, UINT Want) {
    if (Got == Want)
      return;
    Good = false;
    const Case &C = Cases[I];
    std::fprintf(stderr,
                 "Range flags: %s %s flags 0x%x %s: got 0x%08x expected "
                 "0x%08x\n",
                 rangeFlagKindName(C.Kind), C.Legacy ? "1.0" : "1.1", C.Flags,
                 What, Got, Want);
  };
  float Two = 2.0f, One = 1.0f;
  UINT TwoBits, OneBits;
  std::memcpy(&TwoBits, &Two, sizeof(TwoBits));
  std::memcpy(&OneBits, &One, sizeof(OneBits));
  for (UINT I = 0; I < CaseCount; ++I) {
    const Case &C = Cases[I];
    const UINT Real = RealValue(I);
    const bool Writes = isUAVRangeFlagKind(C.Kind) && !ReadOnly(C);
    UINT First = Real, Second = Real ^ 0xFFFFu;
    if (C.Kind == RangeFlagKind::BufferSRV ||
        C.Kind == RangeFlagKind::TextureSRV ||
        C.Kind == RangeFlagKind::BufferUAV ||
        C.Kind == RangeFlagKind::TextureUAV)
      Second = 0;
    if (C.Kind == RangeFlagKind::Sampler) {
      First = TwoBits;
      Second = OneBits;
    }
    Check(I, "first read", ReadWord(I * 16), First);
    Check(I, "first bounded read", ReadWord(I * 16 + 4), Second);
    Check(I, "second read", ReadWord(I * 16 + 8),
          Writes ? First + 0x100 : First);
    Check(I, "second bounded read", ReadWord(I * 16 + 12), Second);
    const UINT Final = Writes ? Real + 0x200 : Real;
    if (C.Kind == RangeFlagKind::BufferUAV || C.Kind == RangeFlagKind::RootUAV)
      for (UINT W = 0; W < Words; ++W)
        Check(I, "buffer word",
              ReadWord(BufferReadback + I * RegionBytes + W * 4),
              W == 2 ? Final : BufferWord(I, W, Real));
    if (C.Kind == RangeFlagKind::TextureUAV)
      for (UINT Y = 0; Y < 2; ++Y)
        for (UINT X = 0; X < 2; ++X)
          Check(I, "texel",
                ReadWord(TextureReadback + I * StagingBytes + Y * 256 + X * 4),
                X == 1 && Y == 0 ? Final : TexelWord(I, X, Y, Real));
  }
  D3D12_RANGE NoWrite{};
  Readback->Unmap(0, &NoWrite);
  Result = report("Range-flag results", Good ? S_OK : E_FAIL);
  if (SUCCEEDED(Result))
    std::printf("Range flags: %u cases, %zu rejections PASS\n", CaseCount,
                Invalid.size());
  return Result;
}

// Append/consume and IncrementCounter/DecrementCounter on structured records
// of 12 to 64 bytes with float, int and uint scalar/vector members. Lanes
// append zero to three records each, and the counter lives either in a
// separate resource or in the payload resource, at a nonzero offset.
HRESULT exerciseStructuredAppendConsume(ID3D12Device *Device) {
  constexpr char ShaderSource[] = R"(
float F(uint T, uint K, uint I) { return float(T * 8 + K) * 0.25 + float(I); }
int S(uint T, uint K, uint I) { return -int(T * 100 + K * 10 + I); }
uint U(uint T, uint K, uint I) { return 0xC0000000u | (T << 12) | (K << 8) | I; }
#if STRIDE == 12
struct Record { int A; float B; uint C; };
Record Make(uint T, uint K) {
  Record R;
  R.A = S(T, K, 0);
  R.B = F(T, K, 1);
  R.C = U(T, K, 2);
  return R;
}
#elif STRIDE == 24
struct Record { float3 P; int2 I; float W; };
Record Make(uint T, uint K) {
  Record R;
  R.P = float3(F(T, K, 0), F(T, K, 1), F(T, K, 2));
  R.I = int2(S(T, K, 3), S(T, K, 4));
  R.W = F(T, K, 5);
  return R;
}
#elif STRIDE == 36
struct Record { float3 A; int3 B; uint3 C; };
Record Make(uint T, uint K) {
  Record R;
  R.A = float3(F(T, K, 0), F(T, K, 1), F(T, K, 2));
  R.B = int3(S(T, K, 3), S(T, K, 4), S(T, K, 5));
  R.C = uint3(U(T, K, 6), U(T, K, 7), U(T, K, 8));
  return R;
}
#elif STRIDE == 48
struct Record { float4 Color; int4 Index; float2 UV; uint2 Tag; };
Record Make(uint T, uint K) {
  Record R;
  R.Color = float4(F(T, K, 0), F(T, K, 1), F(T, K, 2), F(T, K, 3));
  R.Index = int4(S(T, K, 4), S(T, K, 5), S(T, K, 6), S(T, K, 7));
  R.UV = float2(F(T, K, 8), F(T, K, 9));
  R.Tag = uint2(U(T, K, 10), U(T, K, 11));
  return R;
}
#else
struct Record { float4 A; int4 B; uint4 C; float4 D; };
Record Make(uint T, uint K) {
  Record R;
  R.A = float4(F(T, K, 0), F(T, K, 1), F(T, K, 2), F(T, K, 3));
  R.B = int4(S(T, K, 4), S(T, K, 5), S(T, K, 6), S(T, K, 7));
  R.C = uint4(U(T, K, 8), U(T, K, 9), U(T, K, 10), U(T, K, 11));
  R.D = float4(F(T, K, 12), F(T, K, 13), F(T, K, 14), F(T, K, 15));
  return R;
}
#endif
#if COUNTER_INDEX
RWStructuredBuffer<Record> Records : register(u0);
#elif CONSUME
ConsumeStructuredBuffer<Record> Records : register(u0);
#else
AppendStructuredBuffer<Record> Records : register(u0);
#endif
RWStructuredBuffer<Record> Out : register(u1);
[numthreads(8, 1, 1)] void main(uint3 Id : SV_DispatchThreadID) {
#if CONSUME
  [unroll] for (uint K = 0; K < 2; ++K) {
#if COUNTER_INDEX
    Out[Id.x * 2 + K] = Records[Records.DecrementCounter()];
#else
    Out[Id.x * 2 + K] = Records.Consume();
#endif
  }
#else
  [loop] for (uint K = 0; K < Id.x % 4; ++K) {
#if COUNTER_INDEX
    Records[Records.IncrementCounter()] = Make(Id.x, K);
#else
    Records.Append(Make(Id.x, K));
#endif
  }
#endif
}
)";
  struct Layout {
    UINT Stride;
    const char *Words;
  };
  const Layout Layouts[] = {{12, "sfu"},
                            {24, "fffssf"},
                            {36, "fffsssuuu"},
                            {48, "ffffssssffuu"},
                            {64, "ffffssssuuuuffff"}};
  constexpr UINT AppendThreads = 16, ConsumeThreads = 8, Consumed = 16;
  constexpr UINT FirstElement = 2, NumElements = 40, Seeded = 3;
  constexpr UINT PayloadBytes = 8192, CounterBytes = 12288;
  constexpr UINT SharedCounterOffset = 4096, CounterOffset = 8192;
  constexpr UINT OutBytes = 1024 + 64;
  constexpr unsigned char PayloadGuard = 0xee, CounterGuard = 0xa5;
  UINT Appended = 0;
  for (UINT T = 0; T < AppendThreads; ++T)
    Appended += T % 4;
  const UINT AfterAppend = Seeded + Appended;
  const UINT AfterConsume = AfterAppend - Consumed;

  D3D12_DESCRIPTOR_RANGE Range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
  D3D12_ROOT_PARAMETER Parameters[2]{};
  Parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  Parameters[0].DescriptorTable = {1, &Range};
  Parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  Parameters[1].Descriptor.ShaderRegister = 1;
  D3D12_ROOT_SIGNATURE_DESC RootDesc{};
  RootDesc.NumParameters = 2;
  RootDesc.pParameters = Parameters;

  D3D12_COMMAND_QUEUE_DESC QueueDesc{};
  QueueDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
  ComPtr<ID3D12CommandQueue> Queue;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  ComPtr<ID3D12Fence> Fence;
  ComPtr<ID3D12DescriptorHeap> Views;
  D3D12_DESCRIPTOR_HEAP_DESC HeapDesc{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,
      D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  HRESULT Result = Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandAllocator(QueueDesc.Type,
                                            IID_PPV_ARGS(&Allocator));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandList(0, QueueDesc.Type, Allocator.Get(),
                                       nullptr, IID_PPV_ARGS(&List));
  if (SUCCEEDED(Result))
    Result =
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Fence));
  if (SUCCEEDED(Result))
    Result = Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&Views));
  if (FAILED(Result))
    return report("Create append/consume command objects", Result);

  UINT64 FenceValue = 0;
  UINT CaseCount = 0;
  bool Good = true;
  for (const Layout &L : Layouts) {
    const UINT Stride = L.Stride;
    const UINT RecordWords = Stride / 4;
    // Word W of the record appended by lane T as its K-th record.
    auto Expected = [&](UINT T, UINT K, UINT W) {
      UINT Bits = 0;
      if (L.Words[W] == 'f') {
        float Value = float(T * 8 + K) * 0.25f + float(W);
        std::memcpy(&Bits, &Value, sizeof(Bits));
      } else if (L.Words[W] == 's') {
        Bits = UINT(-INT(T * 100 + K * 10 + W));
      } else {
        Bits = 0xC0000000u | (T << 12) | (K << 8) | W;
      }
      return Bits;
    };
    std::vector<std::vector<UINT>> ExpectedRecords;
    for (UINT T = 0; T < AppendThreads; ++T)
      for (UINT K = 0; K < T % 4; ++K) {
        std::vector<UINT> Record(RecordWords);
        for (UINT W = 0; W < RecordWords; ++W)
          Record[W] = Expected(T, K, W);
        ExpectedRecords.push_back(std::move(Record));
      }
    std::sort(ExpectedRecords.begin(), ExpectedRecords.end());

    ComPtr<ID3D12RootSignature> Roots[4];
    ComPtr<ID3D12PipelineState> Pipelines[4];
    std::string StrideText = std::to_string(Stride);
    for (UINT P = 0; P < 4 && SUCCEEDED(Result); ++P) {
      const D3D_SHADER_MACRO Defines[] = {{"STRIDE", StrideText.c_str()},
                                          {"COUNTER_INDEX", P & 1 ? "1" : "0"},
                                          {"CONSUME", P & 2 ? "1" : "0"},
                                          {nullptr, nullptr}};
      Result = createComputePipeline(
          Device, ShaderSource, sizeof(ShaderSource) - 1, RootDesc, Roots[P],
          Pipelines[P], nullptr, "cs_5_0", Defines);
    }
    if (FAILED(Result))
      return Result;

    for (bool CounterIndex : {false, true})
      for (bool SharedCounter : {false, true}) {
        ++CaseCount;
        const char *Name =
            CounterIndex ? "increment/decrement" : "append/consume";
        const char *Storage = SharedCounter ? "shared" : "separate";
        auto Fail = [&](const char *What) {
          Good = false;
          std::fprintf(stderr, "Structured %s stride %u (%s counter): %s\n",
                       Name, Stride, Storage, What);
        };
        D3D12_HEAP_PROPERTIES Heap{};
        D3D12_RESOURCE_DESC Desc{};
        Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        Desc.Height = Desc.DepthOrArraySize = Desc.MipLevels = 1;
        Desc.SampleDesc.Count = 1;
        Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        auto CreateBuffer = [&](D3D12_HEAP_TYPE Type, UINT Bytes,
                                D3D12_RESOURCE_STATES State,
                                ComPtr<ID3D12Resource> &Buffer) {
          Heap.Type = Type;
          Desc.Width = Bytes;
          Desc.Flags = Type == D3D12_HEAP_TYPE_DEFAULT
                           ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
                           : D3D12_RESOURCE_FLAG_NONE;
          return Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE,
                                                 &Desc, State, nullptr,
                                                 IID_PPV_ARGS(&Buffer));
        };
        const UINT CounterSnapshot = PayloadBytes;
        const UINT CounterReadback = PayloadBytes + 256;
        const UINT OutReadback = CounterReadback + CounterBytes;
        const UINT ReadbackBytes = OutReadback + OutBytes;
        ComPtr<ID3D12Resource> Upload, Payload, Counter, Out, Readback;
        Result =
            CreateBuffer(D3D12_HEAP_TYPE_UPLOAD, PayloadBytes + CounterBytes,
                         D3D12_RESOURCE_STATE_GENERIC_READ, Upload);
        if (SUCCEEDED(Result))
          Result = CreateBuffer(D3D12_HEAP_TYPE_DEFAULT, PayloadBytes,
                                D3D12_RESOURCE_STATE_COPY_DEST, Payload);
        if (SUCCEEDED(Result) && !SharedCounter)
          Result = CreateBuffer(D3D12_HEAP_TYPE_DEFAULT, CounterBytes,
                                D3D12_RESOURCE_STATE_COPY_DEST, Counter);
        if (SUCCEEDED(Result))
          Result = CreateBuffer(D3D12_HEAP_TYPE_DEFAULT, OutBytes,
                                D3D12_RESOURCE_STATE_COPY_DEST, Out);
        if (SUCCEEDED(Result))
          Result = CreateBuffer(D3D12_HEAP_TYPE_READBACK, ReadbackBytes,
                                D3D12_RESOURCE_STATE_COPY_DEST, Readback);
        if (FAILED(Result))
          return report("Create append/consume resources", Result);
        ID3D12Resource *CounterResource =
            SharedCounter ? Payload.Get() : Counter.Get();
        const UINT Offset = SharedCounter ? SharedCounterOffset : CounterOffset;
        // Root UAVs are raw GPUVAs: start the output four or eight bytes off
        // a record-stride multiple, as stock WARP allows.
        UINT OutShift = SharedCounter ? 8 : 4;
        if ((Out->GetGPUVirtualAddress() + OutShift) % Stride == 0)
          OutShift += 4;
        const D3D12_GPU_VIRTUAL_ADDRESS OutAddress =
            Out->GetGPUVirtualAddress() + OutShift;

        std::vector<unsigned char> Seed(PayloadBytes + CounterBytes);
        std::memset(Seed.data(), PayloadGuard, PayloadBytes);
        std::memset(Seed.data() + PayloadBytes, CounterGuard, CounterBytes);
        std::memcpy(Seed.data() + (SharedCounter ? 0 : PayloadBytes) + Offset,
                    &Seeded, sizeof(Seeded));
        void *Mapped = nullptr;
        D3D12_RANGE NoRead{};
        Result =
            report("Map append/consume seed", Upload->Map(0, &NoRead, &Mapped));
        if (FAILED(Result) || !Mapped)
          return FAILED(Result) ? Result : E_FAIL;
        std::memcpy(Mapped, Seed.data(), Seed.size());
        Upload->Unmap(0, nullptr);

        D3D12_UNORDERED_ACCESS_VIEW_DESC View{};
        View.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        View.Buffer.FirstElement = FirstElement;
        View.Buffer.NumElements = NumElements;
        View.Buffer.StructureByteStride = Stride;
        View.Buffer.CounterOffsetInBytes = Offset;
        Device->CreateUnorderedAccessView(
            Payload.Get(), CounterResource, &View,
            Views->GetCPUDescriptorHandleForHeapStart());

        auto Transition = [&](ID3D12Resource *Resource,
                              D3D12_RESOURCE_STATES Before,
                              D3D12_RESOURCE_STATES After) {
          D3D12_RESOURCE_BARRIER Barrier{};
          Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
          Barrier.Transition = {
              Resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, Before, After};
          List->ResourceBarrier(1, &Barrier);
        };
        std::vector<ID3D12Resource *> Buffers = {Payload.Get(), Out.Get()};
        if (!SharedCounter)
          Buffers.push_back(Counter.Get());
        List->CopyBufferRegion(Payload.Get(), 0, Upload.Get(), 0, PayloadBytes);
        List->CopyBufferRegion(Out.Get(), 0, Upload.Get(), 0, OutBytes);
        if (!SharedCounter)
          List->CopyBufferRegion(Counter.Get(), 0, Upload.Get(), PayloadBytes,
                                 CounterBytes);
        for (ID3D12Resource *Buffer : Buffers)
          Transition(Buffer, D3D12_RESOURCE_STATE_COPY_DEST,
                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ID3D12DescriptorHeap *Heaps[] = {Views.Get()};
        List->SetDescriptorHeaps(1, Heaps);
        const UINT Append = CounterIndex ? 1 : 0;
        List->SetComputeRootSignature(Roots[Append].Get());
        List->SetPipelineState(Pipelines[Append].Get());
        List->SetComputeRootDescriptorTable(
            0, Views->GetGPUDescriptorHandleForHeapStart());
        List->SetComputeRootUnorderedAccessView(1, OutAddress);
        List->Dispatch(AppendThreads / 8, 1, 1);
        Transition(CounterResource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
        List->CopyBufferRegion(Readback.Get(), CounterSnapshot, CounterResource,
                               Offset, sizeof(UINT));
        Transition(CounterResource, D3D12_RESOURCE_STATE_COPY_SOURCE,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        List->SetComputeRootSignature(Roots[Append + 2].Get());
        List->SetPipelineState(Pipelines[Append + 2].Get());
        List->SetComputeRootDescriptorTable(
            0, Views->GetGPUDescriptorHandleForHeapStart());
        List->SetComputeRootUnorderedAccessView(1, OutAddress);
        List->Dispatch(ConsumeThreads / 8, 1, 1);
        for (ID3D12Resource *Buffer : Buffers)
          Transition(Buffer, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_COPY_SOURCE);
        List->CopyBufferRegion(Readback.Get(), 0, Payload.Get(), 0,
                               PayloadBytes);
        if (!SharedCounter)
          List->CopyBufferRegion(Readback.Get(), CounterReadback, Counter.Get(),
                                 0, CounterBytes);
        List->CopyBufferRegion(Readback.Get(), OutReadback, Out.Get(), 0,
                               OutBytes);
        Result = report("Close append/consume list", List->Close());
        if (FAILED(Result))
          return Result;
        ID3D12CommandList *Lists[] = {List.Get()};
        Queue->ExecuteCommandLists(1, Lists);
        Result = waitQueue(Queue.Get(), Fence.Get(), ++FenceValue);
        if (SUCCEEDED(Result))
          Result = Allocator->Reset();
        if (SUCCEEDED(Result))
          Result = List->Reset(Allocator.Get(), nullptr);
        if (FAILED(Result))
          return report("Execute append/consume list", Result);

        D3D12_RANGE Read{0, ReadbackBytes};
        Result = report("Map append/consume readback",
                        Readback->Map(0, &Read, &Mapped));
        if (FAILED(Result) || !Mapped)
          return FAILED(Result) ? Result : E_FAIL;
        const auto *Bytes = static_cast<const unsigned char *>(Mapped);
        auto Word = [&](UINT ByteOffset) {
          UINT Value;
          std::memcpy(&Value, Bytes + ByteOffset, sizeof(Value));
          return Value;
        };
        auto RecordAt = [&](UINT ByteOffset) {
          std::vector<UINT> Record(RecordWords);
          for (UINT W = 0; W < RecordWords; ++W)
            Record[W] = Word(ByteOffset + W * 4);
          return Record;
        };
        if (Word(CounterSnapshot) != AfterAppend)
          Fail("counter after append");
        const UINT FinalCounter =
            SharedCounter ? Word(Offset) : Word(CounterReadback + Offset);
        if (FinalCounter != AfterConsume)
          Fail("counter after consume");
        // Everything outside the appended records keeps its guard bytes.
        const UINT ViewStart = FirstElement * Stride;
        const UINT AppendStart = ViewStart + Seeded * Stride;
        const UINT AppendEnd = ViewStart + AfterAppend * Stride;
        for (UINT B = 0; B < PayloadBytes; ++B) {
          if (B >= AppendStart && B < AppendEnd)
            continue;
          if (SharedCounter && B >= Offset && B < Offset + 4)
            continue;
          if (Bytes[B] != PayloadGuard) {
            Fail("payload guard byte changed");
            break;
          }
        }
        if (!SharedCounter)
          for (UINT B = 0; B < CounterBytes; ++B) {
            if (B >= Offset && B < Offset + 4)
              continue;
            if (Bytes[CounterReadback + B] != CounterGuard) {
              Fail("counter guard byte changed");
              break;
            }
          }
        std::vector<std::vector<UINT>> Stored, Remaining, Taken;
        for (UINT E = Seeded; E < AfterAppend; ++E)
          Stored.push_back(RecordAt(ViewStart + E * Stride));
        for (UINT E = AfterConsume; E < AfterAppend; ++E)
          Remaining.push_back(RecordAt(ViewStart + E * Stride));
        for (UINT E = 0; E < Consumed; ++E)
          Taken.push_back(RecordAt(OutReadback + OutShift + E * Stride));
        std::sort(Stored.begin(), Stored.end());
        std::sort(Remaining.begin(), Remaining.end());
        std::sort(Taken.begin(), Taken.end());
        if (Stored != ExpectedRecords)
          Fail("appended records differ");
        if (Taken != Remaining)
          Fail("consumed records are not the top of the stack");
        for (UINT B = 0; B < OutBytes; ++B) {
          if (B >= OutShift && B < OutShift + Consumed * Stride)
            continue;
          if (Bytes[OutReadback + B] != PayloadGuard) {
            Fail("output guard byte changed");
            break;
          }
        }
        D3D12_RANGE NoWrite{};
        Readback->Unmap(0, &NoWrite);
      }
  }
  Result = report("Structured append/consume results", Good ? S_OK : E_FAIL);
  if (SUCCEEDED(Result))
    std::printf("Structured append/consume: %u cases PASS\n", CaseCount);
  return Result;
}

// Root SRV/UAV descriptors are raw GPUVAs. Structured views read and write
// record I at Base + I * Stride even when Base is not a stride multiple.
HRESULT exerciseUnalignedStructuredRoots(ID3D12Device *Device) {
  constexpr char ShaderSource[] = R"(
struct Record { uint W[STRIDE / 4]; };
StructuredBuffer<Record> In : register(t0);
RWStructuredBuffer<Record> Out : register(u0);
[numthreads(8, 1, 1)] void main(uint3 Id : SV_DispatchThreadID) {
  Record A = In[Id.x];
  Record B = Out[Id.x];
  [unroll] for (uint W = 0; W < STRIDE / 4; ++W)
    B.W[W] = A.W[W] * 3u + B.W[W];
  Out[Id.x] = B;
}
)";
  constexpr UINT Strides[] = {12, 20, 36, 64};
  constexpr UINT Records = 16, Slack = 64;
  constexpr unsigned char Guard = 0xee;
  D3D12_ROOT_PARAMETER Parameters[2]{};
  Parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
  Parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  D3D12_ROOT_SIGNATURE_DESC RootDesc{};
  RootDesc.NumParameters = 2;
  RootDesc.pParameters = Parameters;

  D3D12_COMMAND_QUEUE_DESC QueueDesc{};
  QueueDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
  ComPtr<ID3D12CommandQueue> Queue;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  ComPtr<ID3D12Fence> Fence;
  HRESULT Result = Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandAllocator(QueueDesc.Type,
                                            IID_PPV_ARGS(&Allocator));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandList(0, QueueDesc.Type, Allocator.Get(),
                                       nullptr, IID_PPV_ARGS(&List));
  if (SUCCEEDED(Result))
    Result =
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Fence));
  if (FAILED(Result))
    return report("Create unaligned root command objects", Result);

  UINT64 FenceValue = 0;
  UINT CaseCount = 0;
  bool Good = true;
  for (UINT Stride : Strides) {
    ComPtr<ID3D12RootSignature> Root;
    ComPtr<ID3D12PipelineState> Pipeline;
    std::string StrideText = std::to_string(Stride);
    const D3D_SHADER_MACRO Defines[] = {{"STRIDE", StrideText.c_str()},
                                        {nullptr, nullptr}};
    Result = createComputePipeline(Device, ShaderSource,
                                   sizeof(ShaderSource) - 1, RootDesc, Root,
                                   Pipeline, nullptr, "cs_5_0", Defines);
    if (FAILED(Result))
      return Result;
    const UINT Words = Stride / 4, Bytes = Records * Stride + Slack;
    auto InWord = [&](UINT E, UINT W) { return (E << 16) + W * 7 + Stride; };
    auto OutWord = [&](UINT E, UINT W) { return 0xA0000000u | (E << 8) | W; };
    for (UINT FirstShift : {4u, 8u}) {
      ++CaseCount;
      D3D12_HEAP_PROPERTIES Heap{};
      D3D12_RESOURCE_DESC Desc{};
      Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
      Desc.Height = Desc.DepthOrArraySize = Desc.MipLevels = 1;
      Desc.SampleDesc.Count = 1;
      Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
      auto CreateBuffer = [&](D3D12_HEAP_TYPE Type, UINT Size,
                              D3D12_RESOURCE_STATES State,
                              ComPtr<ID3D12Resource> &Buffer) {
        Heap.Type = Type;
        Desc.Width = Size;
        Desc.Flags = Type == D3D12_HEAP_TYPE_DEFAULT
                         ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
                         : D3D12_RESOURCE_FLAG_NONE;
        return Device->CreateCommittedResource(&Heap, D3D12_HEAP_FLAG_NONE,
                                               &Desc, State, nullptr,
                                               IID_PPV_ARGS(&Buffer));
      };
      ComPtr<ID3D12Resource> Upload, Source, Out, Readback;
      Result = CreateBuffer(D3D12_HEAP_TYPE_UPLOAD, 2 * Bytes,
                            D3D12_RESOURCE_STATE_GENERIC_READ, Upload);
      if (SUCCEEDED(Result))
        Result = CreateBuffer(D3D12_HEAP_TYPE_DEFAULT, Bytes,
                              D3D12_RESOURCE_STATE_COPY_DEST, Source);
      if (SUCCEEDED(Result))
        Result = CreateBuffer(D3D12_HEAP_TYPE_DEFAULT, Bytes,
                              D3D12_RESOURCE_STATE_COPY_DEST, Out);
      if (SUCCEEDED(Result))
        Result = CreateBuffer(D3D12_HEAP_TYPE_READBACK, Bytes,
                              D3D12_RESOURCE_STATE_COPY_DEST, Readback);
      if (FAILED(Result))
        return report("Create unaligned root resources", Result);
      // Four or eight bytes past the base, and never a stride multiple.
      auto Misalign = [&](ID3D12Resource *Buffer, UINT Shift) {
        return (Buffer->GetGPUVirtualAddress() + Shift) % Stride ? Shift
                                                                 : Shift + 4;
      };
      const UINT InShift = Misalign(Source.Get(), FirstShift);
      const UINT OutShift = Misalign(Out.Get(), 12 - FirstShift);
      auto Fail = [&](const char *What) {
        Good = false;
        std::fprintf(stderr,
                     "Unaligned structured roots stride %u (SRV +%u, UAV "
                     "+%u): %s\n",
                     Stride, InShift, OutShift, What);
      };

      std::vector<unsigned char> Seed(2 * Bytes, Guard);
      for (UINT E = 0; E < Records; ++E)
        for (UINT W = 0; W < Words; ++W) {
          UINT In = InWord(E, W), Init = OutWord(E, W);
          std::memcpy(Seed.data() + InShift + E * Stride + W * 4, &In, 4);
          std::memcpy(Seed.data() + Bytes + OutShift + E * Stride + W * 4,
                      &Init, 4);
        }
      void *Mapped = nullptr;
      D3D12_RANGE NoRead{};
      Result =
          report("Map unaligned root seed", Upload->Map(0, &NoRead, &Mapped));
      if (FAILED(Result) || !Mapped)
        return FAILED(Result) ? Result : E_FAIL;
      std::memcpy(Mapped, Seed.data(), Seed.size());
      Upload->Unmap(0, nullptr);

      auto Transition = [&](ID3D12Resource *Resource,
                            D3D12_RESOURCE_STATES Before,
                            D3D12_RESOURCE_STATES After) {
        D3D12_RESOURCE_BARRIER Barrier{};
        Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        Barrier.Transition = {Resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                              Before, After};
        List->ResourceBarrier(1, &Barrier);
      };
      List->CopyBufferRegion(Source.Get(), 0, Upload.Get(), 0, Bytes);
      List->CopyBufferRegion(Out.Get(), 0, Upload.Get(), Bytes, Bytes);
      Transition(Source.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                 D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      Transition(Out.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      List->SetComputeRootSignature(Root.Get());
      List->SetPipelineState(Pipeline.Get());
      List->SetComputeRootShaderResourceView(0, Source->GetGPUVirtualAddress() +
                                                    InShift);
      List->SetComputeRootUnorderedAccessView(1, Out->GetGPUVirtualAddress() +
                                                     OutShift);
      List->Dispatch(Records / 8, 1, 1);
      Transition(Out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                 D3D12_RESOURCE_STATE_COPY_SOURCE);
      List->CopyBufferRegion(Readback.Get(), 0, Out.Get(), 0, Bytes);
      Result = report("Close unaligned root list", List->Close());
      if (FAILED(Result))
        return Result;
      ID3D12CommandList *Lists[] = {List.Get()};
      Queue->ExecuteCommandLists(1, Lists);
      Result = waitQueue(Queue.Get(), Fence.Get(), ++FenceValue);
      if (SUCCEEDED(Result))
        Result = Allocator->Reset();
      if (SUCCEEDED(Result))
        Result = List->Reset(Allocator.Get(), nullptr);
      if (FAILED(Result))
        return report("Execute unaligned root list", Result);

      D3D12_RANGE Read{0, Bytes};
      Result = report("Map unaligned root readback",
                      Readback->Map(0, &Read, &Mapped));
      if (FAILED(Result) || !Mapped)
        return FAILED(Result) ? Result : E_FAIL;
      const auto *Output = static_cast<const unsigned char *>(Mapped);
      bool Match = true;
      for (UINT E = 0; E < Records && Match; ++E)
        for (UINT W = 0; W < Words && Match; ++W) {
          UINT Got;
          std::memcpy(&Got, Output + OutShift + E * Stride + W * 4, 4);
          Match = Got == InWord(E, W) * 3u + OutWord(E, W);
        }
      if (!Match)
        Fail("record word differs");
      for (UINT B = 0; B < Bytes; ++B) {
        if (B >= OutShift && B < OutShift + Records * Stride)
          continue;
        if (Output[B] != Guard) {
          Fail("output guard byte changed");
          break;
        }
      }
      D3D12_RANGE NoWrite{};
      Readback->Unmap(0, &NoWrite);
    }
  }
  Result = report("Unaligned structured root results", Good ? S_OK : E_FAIL);
  if (SUCCEEDED(Result))
    std::printf("Unaligned structured roots: %u cases PASS\n", CaseCount);
  return Result;
}

// Like stock WARP, a typed UAV declaration over a structured view (with a
// counter) in a descriptor table accesses the view's bytes as 32-bit
// elements of the declared type instead of removing the device.
HRESULT exerciseTypedOverStructuredView(ID3D12Device *Device) {
  constexpr char ShaderSource[] = R"(
RWBuffer<uint> Out : register(u0);
[numthreads(1, 1, 1)] void main() {
  InterlockedMax(Out[0], 9u);
  InterlockedAdd(Out[1], 5u);
}
)";
  D3D12_DESCRIPTOR_RANGE Range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
  D3D12_ROOT_PARAMETER Parameter{};
  Parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  Parameter.DescriptorTable = {1, &Range};
  D3D12_ROOT_SIGNATURE_DESC RootDesc{};
  RootDesc.NumParameters = 1;
  RootDesc.pParameters = &Parameter;
  ComPtr<ID3D12RootSignature> Root;
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createComputePipeline(
      Device, ShaderSource, sizeof(ShaderSource) - 1, RootDesc, Root, Pipeline);
  if (FAILED(Result))
    return Result;

  D3D12_COMMAND_QUEUE_DESC QueueDesc{};
  QueueDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
  ComPtr<ID3D12CommandQueue> Queue;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  ComPtr<ID3D12Fence> Fence;
  ComPtr<ID3D12DescriptorHeap> Heap;
  D3D12_DESCRIPTOR_HEAP_DESC HeapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,
                                      D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,
                                      0};
  Result = Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandAllocator(QueueDesc.Type,
                                            IID_PPV_ARGS(&Allocator));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandList(0, QueueDesc.Type, Allocator.Get(),
                                       nullptr, IID_PPV_ARGS(&List));
  if (SUCCEEDED(Result))
    Result =
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Fence));
  if (SUCCEEDED(Result))
    Result = Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&Heap));
  if (FAILED(Result))
    return report("Create typed-over-structured command objects", Result);

  constexpr UINT Bytes = 16;
  D3D12_HEAP_PROPERTIES HeapProps{};
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Desc.Width = Bytes;
  Desc.Height = Desc.DepthOrArraySize = Desc.MipLevels = 1;
  Desc.SampleDesc.Count = 1;
  Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  auto CreateBuffer = [&](D3D12_HEAP_TYPE Type, D3D12_RESOURCE_STATES State,
                          ComPtr<ID3D12Resource> &Buffer) {
    HeapProps.Type = Type;
    Desc.Flags = Type == D3D12_HEAP_TYPE_DEFAULT
                     ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
                     : D3D12_RESOURCE_FLAG_NONE;
    return Device->CreateCommittedResource(&HeapProps, D3D12_HEAP_FLAG_NONE,
                                           &Desc, State, nullptr,
                                           IID_PPV_ARGS(&Buffer));
  };
  ComPtr<ID3D12Resource> Upload, Out, Counter, Readback;
  Result = CreateBuffer(D3D12_HEAP_TYPE_UPLOAD,
                        D3D12_RESOURCE_STATE_GENERIC_READ, Upload);
  if (SUCCEEDED(Result))
    Result = CreateBuffer(D3D12_HEAP_TYPE_DEFAULT,
                          D3D12_RESOURCE_STATE_COPY_DEST, Out);
  if (SUCCEEDED(Result))
    Result = CreateBuffer(D3D12_HEAP_TYPE_DEFAULT,
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS, Counter);
  if (SUCCEEDED(Result))
    Result = CreateBuffer(D3D12_HEAP_TYPE_READBACK,
                          D3D12_RESOURCE_STATE_COPY_DEST, Readback);
  if (FAILED(Result))
    return report("Create typed-over-structured resources", Result);
  const UINT Seed[4] = {3, 10, 0xabababab, 0xcdcdcdcd};
  void *Mapped = nullptr;
  D3D12_RANGE NoRead{};
  Result = report("Map typed-over-structured seed",
                  Upload->Map(0, &NoRead, &Mapped));
  if (FAILED(Result) || !Mapped)
    return FAILED(Result) ? Result : E_FAIL;
  std::memcpy(Mapped, Seed, sizeof(Seed));
  Upload->Unmap(0, nullptr);

  D3D12_UNORDERED_ACCESS_VIEW_DESC View{};
  View.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  View.Buffer.NumElements = 2;
  View.Buffer.StructureByteStride = 8;
  Device->CreateUnorderedAccessView(Out.Get(), Counter.Get(), &View,
                                    Heap->GetCPUDescriptorHandleForHeapStart());

  auto Transition = [&](D3D12_RESOURCE_STATES Before,
                        D3D12_RESOURCE_STATES After) {
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Transition = {Out.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          Before, After};
    List->ResourceBarrier(1, &Barrier);
  };
  List->CopyBufferRegion(Out.Get(), 0, Upload.Get(), 0, Bytes);
  Transition(D3D12_RESOURCE_STATE_COPY_DEST,
             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  ID3D12DescriptorHeap *Heaps[] = {Heap.Get()};
  List->SetDescriptorHeaps(1, Heaps);
  List->SetComputeRootSignature(Root.Get());
  List->SetPipelineState(Pipeline.Get());
  List->SetComputeRootDescriptorTable(
      0, Heap->GetGPUDescriptorHandleForHeapStart());
  List->Dispatch(1, 1, 1);
  Transition(D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
             D3D12_RESOURCE_STATE_COPY_SOURCE);
  List->CopyBufferRegion(Readback.Get(), 0, Out.Get(), 0, Bytes);
  Result = report("Close typed-over-structured list", List->Close());
  if (FAILED(Result))
    return Result;
  ID3D12CommandList *Lists[] = {List.Get()};
  Queue->ExecuteCommandLists(1, Lists);
  Result = report("Execute typed-over-structured list",
                  waitQueue(Queue.Get(), Fence.Get(), 1));
  if (FAILED(Result))
    return Result;

  D3D12_RANGE Read{0, Bytes};
  Result = report("Map typed-over-structured readback",
                  Readback->Map(0, &Read, &Mapped));
  if (FAILED(Result) || !Mapped)
    return FAILED(Result) ? Result : E_FAIL;
  UINT Got[4];
  std::memcpy(Got, Mapped, sizeof(Got));
  D3D12_RANGE NoWrite{};
  Readback->Unmap(0, &NoWrite);
  const UINT Expected[4] = {9, 15, Seed[2], Seed[3]};
  if (std::memcmp(Got, Expected, sizeof(Got)) ||
      Device->GetDeviceRemovedReason() != S_OK) {
    std::fprintf(stderr,
                 "Typed over structured view: got %08x %08x %08x %08x\n",
                 Got[0], Got[1], Got[2], Got[3]);
    return report("Typed over structured view results", E_FAIL);
  }
  std::printf("Typed over structured view: PASS\n");
  return S_OK;
}

// Like stock WARP, typed UAV stores pass the shader's raw 32-bit values
// through the view format, so float declarations over R32_UINT buffer and
// texture views store the float bits instead of removing the device.
HRESULT exerciseTypedUAVComponentMismatch(ID3D12Device *Device) {
  constexpr char ShaderSource[] = R"(
RWBuffer<float> OutBuffer : register(u0);
RWTexture2D<float> OutTexture : register(u1);
[numthreads(1, 1, 1)] void main() {
  OutBuffer[0] = 0.75f;
  OutTexture[uint2(0, 0)] = -2.5f;
}
)";
  D3D12_DESCRIPTOR_RANGE Range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 0};
  D3D12_ROOT_PARAMETER Parameter{};
  Parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  Parameter.DescriptorTable = {1, &Range};
  D3D12_ROOT_SIGNATURE_DESC RootDesc{};
  RootDesc.NumParameters = 1;
  RootDesc.pParameters = &Parameter;
  ComPtr<ID3D12RootSignature> Root;
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createComputePipeline(
      Device, ShaderSource, sizeof(ShaderSource) - 1, RootDesc, Root, Pipeline);
  if (FAILED(Result))
    return Result;

  D3D12_COMMAND_QUEUE_DESC QueueDesc{};
  QueueDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
  ComPtr<ID3D12CommandQueue> Queue;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  ComPtr<ID3D12Fence> Fence;
  ComPtr<ID3D12DescriptorHeap> Heap;
  D3D12_DESCRIPTOR_HEAP_DESC HeapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2,
                                      D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,
                                      0};
  Result = Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandAllocator(QueueDesc.Type,
                                            IID_PPV_ARGS(&Allocator));
  if (SUCCEEDED(Result))
    Result = Device->CreateCommandList(0, QueueDesc.Type, Allocator.Get(),
                                       nullptr, IID_PPV_ARGS(&List));
  if (SUCCEEDED(Result))
    Result =
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Fence));
  if (SUCCEEDED(Result))
    Result = Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&Heap));
  if (FAILED(Result))
    return report("Create typed UAV mismatch command objects", Result);

  D3D12_HEAP_PROPERTIES HeapProps{};
  HeapProps.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Desc.Width = 4;
  Desc.Height = Desc.DepthOrArraySize = Desc.MipLevels = 1;
  Desc.SampleDesc.Count = 1;
  Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  ComPtr<ID3D12Resource> Buffer, Texture, Readback;
  Result = Device->CreateCommittedResource(
      &HeapProps, D3D12_HEAP_FLAG_NONE, &Desc,
      D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&Buffer));
  D3D12_RESOURCE_DESC TextureDesc = Desc;
  TextureDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  TextureDesc.Width = 1;
  TextureDesc.Format = DXGI_FORMAT_R32_UINT;
  TextureDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  if (SUCCEEDED(Result))
    Result = Device->CreateCommittedResource(
        &HeapProps, D3D12_HEAP_FLAG_NONE, &TextureDesc,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&Texture));
  // The texture's copy footprint places its row at offset 256.
  constexpr UINT TextureOffset = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
  HeapProps.Type = D3D12_HEAP_TYPE_READBACK;
  Desc.Width = TextureOffset + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
  Desc.Flags = D3D12_RESOURCE_FLAG_NONE;
  if (SUCCEEDED(Result))
    Result = Device->CreateCommittedResource(
        &HeapProps, D3D12_HEAP_FLAG_NONE, &Desc, D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, IID_PPV_ARGS(&Readback));
  if (FAILED(Result))
    return report("Create typed UAV mismatch resources", Result);

  auto Slot = Heap->GetCPUDescriptorHandleForHeapStart();
  D3D12_UNORDERED_ACCESS_VIEW_DESC View{};
  View.Format = DXGI_FORMAT_R32_UINT;
  View.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  View.Buffer.NumElements = 1;
  Device->CreateUnorderedAccessView(Buffer.Get(), nullptr, &View, Slot);
  Slot.ptr += Device->GetDescriptorHandleIncrementSize(
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  View = {};
  View.Format = DXGI_FORMAT_R32_UINT;
  View.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
  Device->CreateUnorderedAccessView(Texture.Get(), nullptr, &View, Slot);

  ID3D12DescriptorHeap *Heaps[] = {Heap.Get()};
  List->SetDescriptorHeaps(1, Heaps);
  List->SetComputeRootSignature(Root.Get());
  List->SetPipelineState(Pipeline.Get());
  List->SetComputeRootDescriptorTable(
      0, Heap->GetGPUDescriptorHandleForHeapStart());
  List->Dispatch(1, 1, 1);
  D3D12_RESOURCE_BARRIER Barriers[2]{};
  ID3D12Resource *Outputs[] = {Buffer.Get(), Texture.Get()};
  for (UINT I = 0; I < 2; ++I) {
    Barriers[I].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barriers[I].Transition = {Outputs[I],
                              D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                              D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                              D3D12_RESOURCE_STATE_COPY_SOURCE};
  }
  List->ResourceBarrier(2, Barriers);
  List->CopyBufferRegion(Readback.Get(), 0, Buffer.Get(), 0, 4);
  D3D12_TEXTURE_COPY_LOCATION Source{};
  Source.pResource = Texture.Get();
  Source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  D3D12_TEXTURE_COPY_LOCATION Destination{};
  Destination.pResource = Readback.Get();
  Destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  Destination.PlacedFootprint.Offset = TextureOffset;
  Destination.PlacedFootprint.Footprint = {DXGI_FORMAT_R32_UINT, 1, 1, 1,
                                           D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
  List->CopyTextureRegion(&Destination, 0, 0, 0, &Source, nullptr);
  Result = report("Close typed UAV mismatch list", List->Close());
  if (FAILED(Result))
    return Result;
  ID3D12CommandList *Lists[] = {List.Get()};
  Queue->ExecuteCommandLists(1, Lists);
  Result = report("Execute typed UAV mismatch list",
                  waitQueue(Queue.Get(), Fence.Get(), 1));
  if (FAILED(Result))
    return Result;

  void *Mapped = nullptr;
  D3D12_RANGE Read{0, static_cast<SIZE_T>(Desc.Width)};
  Result = report("Map typed UAV mismatch readback",
                  Readback->Map(0, &Read, &Mapped));
  if (FAILED(Result) || !Mapped)
    return FAILED(Result) ? Result : E_FAIL;
  UINT Got[2];
  std::memcpy(&Got[0], Mapped, 4);
  std::memcpy(&Got[1], static_cast<const char *>(Mapped) + TextureOffset, 4);
  D3D12_RANGE NoWrite{};
  Readback->Unmap(0, &NoWrite);
  // The bit patterns of 0.75f and -2.5f.
  if (Got[0] != 0x3f400000u || Got[1] != 0xc0200000u ||
      Device->GetDeviceRemovedReason() != S_OK) {
    std::fprintf(stderr, "Typed UAV component mismatch: got %08x %08x\n",
                 Got[0], Got[1]);
    return report("Typed UAV component mismatch results", E_FAIL);
  }
  std::printf("Typed UAV component mismatch: PASS\n");
  return S_OK;
}

HRESULT
exerciseGraphicsFirstTriangle(ID3D12Device *Device,
                              const D3D12_SHADER_BYTECODE (&Shaders)[4]);
HRESULT exerciseGraphicsFormatSupport(ID3D12Device *Device);
HRESULT
compileGraphicsFirstTriangleDXBC(const wchar_t *Path,
                                 std::vector<unsigned char> (&Storage)[4],
                                 D3D12_SHADER_BYTECODE (&Shaders)[4]);
HRESULT exerciseGraphicsPipeline(ID3D12Device *Device, const wchar_t *Mode,
                                 const wchar_t *Prefix);

// W8 F3: FEME_D3D12_SDK_PATH (a directory holding an Agility SDK
// D3D12Core.dll) with FEME_D3D12_SDK_VERSION selects that runtime for the
// process before any device exists. Preview runtimes need Developer Mode;
// without it the selection fails and the harness stops. Returns false only
// when a requested selection fails.
bool selectAgilityRuntime() {
  wchar_t Path[MAX_PATH], Version[16];
  DWORD PathLength =
      GetEnvironmentVariableW(L"FEME_D3D12_SDK_PATH", Path, ARRAYSIZE(Path));
  if (!PathLength)
    return true;
  DWORD VersionLength = GetEnvironmentVariableW(L"FEME_D3D12_SDK_VERSION",
                                                Version, ARRAYSIZE(Version));
  wchar_t *End = nullptr;
  unsigned long SDKVersion = VersionLength && VersionLength < ARRAYSIZE(Version)
                                 ? std::wcstoul(Version, &End, 10)
                                 : 0;
  if (PathLength >= ARRAYSIZE(Path) || !SDKVersion || !End || *End) {
    std::printf("Agility runtime selection needs FEME_D3D12_SDK_PATH and a "
                "decimal FEME_D3D12_SDK_VERSION\n");
    return false;
  }
  char NarrowPath[MAX_PATH * 3];
  if (!WideCharToMultiByte(CP_UTF8, 0, Path, -1, NarrowPath,
                           int(sizeof(NarrowPath)), nullptr, nullptr)) {
    report("Agility runtime path", HRESULT_FROM_WIN32(GetLastError()));
    return false;
  }
  ComPtr<ID3D12SDKConfiguration> Configuration;
  // CLSID_D3D12SDKConfiguration, which the harness does not link from dxguid.
  constexpr GUID SDKConfiguration = {
      0x7cda6aca,
      0xa03e,
      0x49c8,
      {0x94, 0x58, 0x03, 0x34, 0xd2, 0x0e, 0x07, 0xce}};
  HRESULT Result =
      D3D12GetInterface(SDKConfiguration, IID_PPV_ARGS(&Configuration));
  if (SUCCEEDED(Result))
    Result = Configuration->SetSDKVersion(UINT(SDKVersion), NarrowPath);
  std::printf("Agility runtime %lu at %s: 0x%08lx%s\n", SDKVersion, NarrowPath,
              static_cast<unsigned long>(Result),
              FAILED(Result) ? " (preview runtimes need Developer Mode)" : "");
  return SUCCEEDED(Result);
}

int wmain(int Argc, wchar_t **Argv) {
  if (!selectAgilityRuntime())
    return 1;
  bool SubmissionAdmission =
      Argc == 2 && std::wcscmp(Argv[1], L"--submission-admission") == 0;
  bool ReferenceFormatSupport =
      Argc == 2 && std::wcscmp(Argv[1], L"--reference-format-support") == 0;
  bool FormatSupport =
      ReferenceFormatSupport ||
      (Argc == 2 && std::wcscmp(Argv[1], L"--format-support") == 0);
  bool ReferenceGraphicsFormats =
      Argc == 2 &&
      std::wcscmp(Argv[1], L"--reference-graphics-format-support") == 0;
  bool GraphicsFormats =
      ReferenceGraphicsFormats ||
      (Argc == 2 && std::wcscmp(Argv[1], L"--graphics-format-support") == 0);
  // --[reference-]graphics-first-triangle VS PS IDSVS IDSPS, or
  // --[reference-]graphics-first-triangle SOURCE.hlsl legacy.
  bool ReferenceFirstTriangle =
      (Argc == 6 || Argc == 4) &&
      std::wcscmp(Argv[1], L"--reference-graphics-first-triangle") == 0;
  bool FirstTriangle =
      ReferenceFirstTriangle ||
      ((Argc == 6 || Argc == 4) &&
       std::wcscmp(Argv[1], L"--graphics-first-triangle") == 0);
  if (FirstTriangle && Argc == 4 && std::wcscmp(Argv[3], L"legacy") != 0)
    FirstTriangle = ReferenceFirstTriangle = false;
  // --[reference-]graphics-pipeline MODE PREFIX.
  bool ReferenceGraphicsPipeline =
      Argc == 4 && std::wcscmp(Argv[1], L"--reference-graphics-pipeline") == 0;
  bool GraphicsPipeline =
      ReferenceGraphicsPipeline ||
      (Argc == 4 && std::wcscmp(Argv[1], L"--graphics-pipeline") == 0);
  // --[reference-]graphics-corpus PREFIX renders the off-screen corpus.
  bool ReferenceGraphicsCorpus =
      Argc == 3 && std::wcscmp(Argv[1], L"--reference-graphics-corpus") == 0;
  bool GraphicsCorpus =
      ReferenceGraphicsCorpus ||
      (Argc == 3 && std::wcscmp(Argv[1], L"--graphics-corpus") == 0);
  bool ReferenceGather =
      Argc == 2 && std::wcscmp(Argv[1], L"--reference-gather") == 0;
  bool Gather =
      ReferenceGather || (Argc == 2 && std::wcscmp(Argv[1], L"--gather") == 0);
  bool ReferenceVideoDepth =
      Argc == 2 &&
      std::wcscmp(Argv[1], L"--reference-video-depth-formats") == 0;
  bool VideoDepth =
      ReferenceVideoDepth ||
      (Argc == 2 && std::wcscmp(Argv[1], L"--video-depth-formats") == 0);
  bool ReferenceRangeFlags =
      Argc == 2 && std::wcscmp(Argv[1], L"--reference-range-flags") == 0;
  bool RangeFlags = ReferenceRangeFlags ||
                    (Argc == 2 && std::wcscmp(Argv[1], L"--range-flags") == 0);
  bool ReferenceStructuredAppend =
      Argc == 2 &&
      std::wcscmp(Argv[1], L"--reference-structured-append-consume") == 0;
  bool StructuredAppend =
      ReferenceStructuredAppend ||
      (Argc == 2 && std::wcscmp(Argv[1], L"--structured-append-consume") == 0);
  bool ReferenceDuplicates =
      Argc == 2 &&
      std::wcscmp(Argv[1], L"--reference-duplicate-submissions") == 0;
  bool DuplicateSubmissions =
      ReferenceDuplicates ||
      (Argc == 2 && std::wcscmp(Argv[1], L"--duplicate-submissions") == 0);
  bool MemoryAdmission =
      Argc == 2 && std::wcscmp(Argv[1], L"--memory-admission") == 0;
  bool SharedQuotaAdmission =
      Argc == 2 && std::wcscmp(Argv[1], L"--shared-quota-admission") == 0;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER_SERVICE
  bool ServiceCompilerAdmission =
      Argc == 2 && std::wcscmp(Argv[1], L"--service-compiler-admission") == 0;
  bool ServiceDispatchAdmission =
      Argc == 2 && std::wcscmp(Argv[1], L"--service-dispatch-admission") == 0;
#else
  bool ServiceCompilerAdmission = false;
  bool ServiceDispatchAdmission = false;
#endif
  bool RejectMemoryBudget =
      Argc == 3 && std::wcscmp(Argv[1], L"--reject-memory-budget") == 0;
  // The owned mesh-admission graphics mode runs under the 4 MiB budget.
  bool MeshAdmission = Argc == 4 &&
                       std::wcscmp(Argv[1], L"--graphics-pipeline") == 0 &&
                       std::wcscmp(Argv[2], L"mesh-admission") == 0;
  if (MemoryAdmission || SubmissionAdmission || RejectMemoryBudget ||
      SharedQuotaAdmission || ServiceCompilerAdmission ||
      ServiceDispatchAdmission || MeshAdmission) {
    const wchar_t *Budget = RejectMemoryBudget ? Argv[2] : L"4194304";
    if (SharedQuotaAdmission || ServiceCompilerAdmission ||
        ServiceDispatchAdmission) {
#ifdef FEME_BOOTSTRAP_WARP_COMPILER_SERVICE
      Budget = L"1073741824";
#else
      Budget = L"16777216";
#endif
    }
    if (!SetEnvironmentVariableW(L"FEME_WARP_MEMORY_BUDGET_BYTES", Budget)) {
      report("Configure bounded admission fixture",
             HRESULT_FROM_WIN32(GetLastError()));
      return 1;
    }
  }
  bool UAVHistory = false, TextureUAVHistory = false, LegacyUAVHistory = false;
  bool TextureAliasUAVHistory = false;
  auto UAVProducerType = D3D12_COMMAND_LIST_TYPE_DIRECT;
  auto UAVConsumerType = D3D12_COMMAND_LIST_TYPE_DIRECT;
  bool GlobalHistoryUAV = false, GlobalHistoryAlias = false;
  bool OrderedUAVHistory = false, ReferenceUAVHistory = false;
  if (Argc >= 6 && Argc <= 8) {
    for (auto Prefix :
         {L"", L"ordered-", L"reference-", L"reference-ordered-"}) {
      const auto Option = std::wstring(L"--") + Prefix;
      TextureUAVHistory |= Option + L"texture-uav-history" == Argv[1];
      TextureAliasUAVHistory |=
          Option + L"texture-uav-alias-history" == Argv[1];
      UAVHistory |= Option + L"uav-alias-history" == Argv[1];
    }
    TextureUAVHistory |= TextureAliasUAVHistory;
    UAVHistory |= TextureUAVHistory;
    if (UAVHistory) {
      const int ShaderModeIndex =
          TextureUAVHistory && !TextureAliasUAVHistory ? 6 : 7;
      if (Argc != ShaderModeIndex && Argc != ShaderModeIndex + 1) {
        report("Invalid UAV history argument count", E_INVALIDARG);
        return 2;
      }
      LegacyUAVHistory = Argc == ShaderModeIndex + 1;
      const bool ValidQueues = (!std::wcscmp(Argv[3], L"direct") ||
                                !std::wcscmp(Argv[3], L"compute")) &&
                               (!std::wcscmp(Argv[4], L"direct") ||
                                !std::wcscmp(Argv[4], L"compute"));
      const bool ValidBarriers =
          (!std::wcscmp(Argv[5], L"resource") ||
           !std::wcscmp(Argv[5], L"global")) &&
          ((TextureUAVHistory && !TextureAliasUAVHistory) ||
           !std::wcscmp(Argv[6], L"named") || !std::wcscmp(Argv[6], L"global"));
      if (!ValidQueues || !ValidBarriers ||
          (LegacyUAVHistory && std::wcscmp(Argv[ShaderModeIndex], L"legacy"))) {
        report("Invalid UAV history queue, barrier or shader mode",
               E_INVALIDARG);
        return 2;
      }
      if (!std::wcscmp(Argv[3], L"compute"))
        UAVProducerType = D3D12_COMMAND_LIST_TYPE_COMPUTE;
      if (!std::wcscmp(Argv[4], L"compute"))
        UAVConsumerType = D3D12_COMMAND_LIST_TYPE_COMPUTE;
      GlobalHistoryUAV = !std::wcscmp(Argv[5], L"global");
      GlobalHistoryAlias = (!TextureUAVHistory || TextureAliasUAVHistory) &&
                           !std::wcscmp(Argv[6], L"global");
      OrderedUAVHistory = std::wcsstr(Argv[1], L"ordered") != nullptr;
      ReferenceUAVHistory = std::wcsstr(Argv[1], L"reference") != nullptr;
    }
  }
  bool BufferAtomics =
      (Argc == 4 || Argc == 5) &&
      (std::wcscmp(Argv[1], L"--buffer-atomics") == 0 ||
       std::wcscmp(Argv[1], L"--ordered-buffer-atomics") == 0 ||
       std::wcscmp(Argv[1], L"--compute-buffer-atomics") == 0 ||
       std::wcscmp(Argv[1], L"--ordered-compute-buffer-atomics") == 0 ||
       std::wcscmp(Argv[1], L"--reference-buffer-atomics") == 0 ||
       std::wcscmp(Argv[1], L"--reference-ordered-buffer-atomics") == 0 ||
       std::wcscmp(Argv[1], L"--reference-compute-buffer-atomics") == 0 ||
       std::wcscmp(Argv[1], L"--reference-ordered-compute-buffer-atomics") ==
           0) &&
      (std::wcscmp(Argv[3], L"raw-structured") == 0 ||
       std::wcscmp(Argv[3], L"typed") == 0 ||
       std::wcscmp(Argv[3], L"raw-structured-contention") == 0 ||
       std::wcscmp(Argv[3], L"typed-contention") == 0 ||
       std::wcscmp(Argv[3], L"raw-structured-publication") == 0 ||
       std::wcscmp(Argv[3], L"typed-publication") == 0) &&
      (Argc == 4 || std::wcscmp(Argv[4], L"legacy") == 0);
  bool ReferenceBufferAtomics =
      BufferAtomics && std::wcsstr(Argv[1], L"reference") != nullptr;
  bool OrderedBufferAtomics =
      BufferAtomics && std::wcsstr(Argv[1], L"ordered") != nullptr;
  bool RootPromises = false, TablePromises = false, LegacyPromises = false;
  bool UnboundedPromises = false;
  bool FinitePromiseRanges = false;
  RootPromiseViewKind PromiseViewKind = RootPromiseViewKind::Raw;
  RootPromiseFault PromiseFault = RootPromiseFault::None;
  UINT PromiseFlags = 0;
  if (Argc == 5 &&
      (std::wcscmp(Argv[1], L"--root-promises") == 0 ||
       std::wcscmp(Argv[1], L"--ordered-root-promises") == 0 ||
       std::wcscmp(Argv[1], L"--reference-root-promises") == 0 ||
       std::wcscmp(Argv[1], L"--reference-ordered-root-promises") == 0) &&
      (std::wcscmp(Argv[3], L"root") == 0 ||
       std::wcscmp(Argv[3], L"table") == 0 ||
       std::wcscmp(Argv[3], L"table-alias") == 0 ||
       std::wcscmp(Argv[3], L"finite-image") == 0 ||
       std::wcscmp(Argv[3], L"finite-image1d") == 0 ||
       std::wcscmp(Argv[3], L"finite-image3d") == 0 ||
       std::wcscmp(Argv[3], L"finite-array1d-uav") == 0 ||
       std::wcscmp(Argv[3], L"finite-array2d-uav") == 0 ||
       std::wcscmp(Argv[3], L"finite-comparison") == 0 ||
       std::wcscmp(Argv[3], L"unbounded") == 0 ||
       std::wcscmp(Argv[3], L"unbounded-finite-table") == 0 ||
       std::wcscmp(Argv[3], L"unbounded-typed") == 0 ||
       std::wcscmp(Argv[3], L"unbounded-structured") == 0 ||
       std::wcscmp(Argv[3], L"unbounded-image") == 0 ||
       std::wcscmp(Argv[3], L"unbounded-image1d") == 0 ||
       std::wcscmp(Argv[3], L"unbounded-image3d") == 0 ||
       std::wcscmp(Argv[3], L"unbounded-array1d-uav") == 0 ||
       std::wcscmp(Argv[3], L"unbounded-array2d-uav") == 0 ||
       std::wcscmp(Argv[3], L"unbounded-comparison") == 0 ||
       std::wcscmp(Argv[3], L"unbounded-address-sampling") == 0 ||
       std::wcscmp(Argv[3], L"unbounded-filtered-comparison") == 0 ||
       std::wcscmp(Argv[3], L"finite-filtered-comparison") == 0 ||
       std::wcscmp(Argv[3], L"finite-array1d-srv") == 0 ||
       std::wcscmp(Argv[3], L"finite-array2d-srv") == 0 ||
       std::wcscmp(Argv[3], L"finite-typed") == 0 ||
       std::wcscmp(Argv[3], L"finite-structured") == 0 ||
       std::wcscmp(Argv[3], L"unbounded-array1d-srv") == 0 ||
       std::wcscmp(Argv[3], L"unbounded-array2d-srv") == 0 ||
       std::wcscmp(Argv[3], L"unbounded-cube-srv") == 0 ||
       std::wcscmp(Argv[3], L"unbounded-cube-array-srv") == 0 ||
       std::wcscmp(Argv[3], L"finite-cube-srv") == 0 ||
       std::wcscmp(Argv[3], L"finite-cube-array-srv") == 0 ||
       std::wcscmp(Argv[3], L"unbounded-image1d-srv") == 0 ||
       std::wcscmp(Argv[3], L"unbounded-image3d-srv") == 0 ||
       std::wcscmp(Argv[3], L"finite-image1d-srv") == 0 ||
       std::wcscmp(Argv[3], L"finite-image3d-srv") == 0 ||
       std::wcscmp(Argv[3], L"finite-address-sampling") == 0)) {
    UnboundedPromises = std::wcsncmp(Argv[3], L"unbounded", 9) == 0;
    FinitePromiseRanges = std::wcscmp(Argv[3], L"unbounded-finite-table") == 0;
    PromiseViewKind =
        std::wcscmp(Argv[3], L"unbounded-typed") == 0
            ? RootPromiseViewKind::Typed
        : std::wcscmp(Argv[3], L"unbounded-structured") == 0
            ? RootPromiseViewKind::Structured
        : std::wcscmp(Argv[3], L"finite-typed") == 0
            ? RootPromiseViewKind::FiniteTyped
        : std::wcscmp(Argv[3], L"finite-structured") == 0
            ? RootPromiseViewKind::FiniteStructured
        : std::wcscmp(Argv[3], L"unbounded-image") == 0
            ? RootPromiseViewKind::ImageUAV
        : std::wcscmp(Argv[3], L"unbounded-image1d") == 0
            ? RootPromiseViewKind::ImageUAV1D
        : std::wcscmp(Argv[3], L"unbounded-image3d") == 0
            ? RootPromiseViewKind::ImageUAV3D
        : std::wcscmp(Argv[3], L"unbounded-array1d-uav") == 0
            ? RootPromiseViewKind::Array1DUAV
        : std::wcscmp(Argv[3], L"unbounded-array2d-uav") == 0
            ? RootPromiseViewKind::Array2DUAV
        : std::wcscmp(Argv[3], L"finite-image") == 0
            ? RootPromiseViewKind::FiniteImageUAV
        : std::wcscmp(Argv[3], L"finite-image1d") == 0
            ? RootPromiseViewKind::FiniteImageUAV1D
        : std::wcscmp(Argv[3], L"finite-image3d") == 0
            ? RootPromiseViewKind::FiniteImageUAV3D
        : std::wcscmp(Argv[3], L"finite-array1d-uav") == 0
            ? RootPromiseViewKind::FiniteArray1DUAV
        : std::wcscmp(Argv[3], L"finite-array2d-uav") == 0
            ? RootPromiseViewKind::FiniteArray2DUAV
        : std::wcscmp(Argv[3], L"unbounded-comparison") == 0
            ? RootPromiseViewKind::Comparison
        : std::wcscmp(Argv[3], L"finite-comparison") == 0
            ? RootPromiseViewKind::FiniteComparison
        : std::wcscmp(Argv[3], L"unbounded-address-sampling") == 0
            ? RootPromiseViewKind::AddressSampling
        : std::wcscmp(Argv[3], L"finite-address-sampling") == 0
            ? RootPromiseViewKind::FiniteAddressSampling
        : std::wcscmp(Argv[3], L"unbounded-filtered-comparison") == 0
            ? RootPromiseViewKind::FilteredComparison
        : std::wcscmp(Argv[3], L"finite-filtered-comparison") == 0
            ? RootPromiseViewKind::FiniteFilteredComparison
        : std::wcscmp(Argv[3], L"unbounded-array1d-srv") == 0
            ? RootPromiseViewKind::Array1DSRV
        : std::wcscmp(Argv[3], L"unbounded-array2d-srv") == 0
            ? RootPromiseViewKind::Array2DSRV
        : std::wcscmp(Argv[3], L"finite-array1d-srv") == 0
            ? RootPromiseViewKind::FiniteArray1DSRV
        : std::wcscmp(Argv[3], L"finite-array2d-srv") == 0
            ? RootPromiseViewKind::FiniteArray2DSRV
        : std::wcscmp(Argv[3], L"unbounded-cube-srv") == 0
            ? RootPromiseViewKind::CubeSRV
        : std::wcscmp(Argv[3], L"unbounded-cube-array-srv") == 0
            ? RootPromiseViewKind::CubeArraySRV
        : std::wcscmp(Argv[3], L"finite-cube-srv") == 0
            ? RootPromiseViewKind::FiniteCubeSRV
        : std::wcscmp(Argv[3], L"finite-cube-array-srv") == 0
            ? RootPromiseViewKind::FiniteCubeArraySRV
        : std::wcscmp(Argv[3], L"unbounded-image1d-srv") == 0
            ? RootPromiseViewKind::Image1DSRV
        : std::wcscmp(Argv[3], L"unbounded-image3d-srv") == 0
            ? RootPromiseViewKind::Image3DSRV
        : std::wcscmp(Argv[3], L"finite-image1d-srv") == 0
            ? RootPromiseViewKind::FiniteImage1DSRV
        : std::wcscmp(Argv[3], L"finite-image3d-srv") == 0
            ? RootPromiseViewKind::FiniteImage3DSRV
        : std::wcscmp(Argv[3], L"table-alias") == 0
            ? RootPromiseViewKind::TableAlias
            : RootPromiseViewKind::Raw;
    const bool Finite = isFiniteImagePromise(PromiseViewKind) ||
                        isFiniteBufferPromise(PromiseViewKind);
    TablePromises = UnboundedPromises || Finite ||
                    PromiseViewKind == RootPromiseViewKind::TableAlias ||
                    std::wcscmp(Argv[3], L"table") == 0;
    struct PromiseOption {
      const wchar_t *Name;
      UINT Flags;
      RootPromiseFault Fault = RootPromiseFault::None;
    };
    const PromiseOption Options[] = {
        {L"legacy", 2},
        {L"default", 0},
        {L"volatile", 2},
        {L"static-execute", 4},
        {L"static", 8},
        {L"descriptors-volatile", 1},
        {L"all-volatile", 3},
        {L"invalid-access", 3, RootPromiseFault::DescriptorClass},
        {L"invalid-access-held-queue", 3, RootPromiseFault::HeldQueue},
        {L"volatile-static-execute", 5},
        {L"bounds", 0x10000},
        {L"bounds-volatile", 0x10002},
        {L"bounds-static-execute", 0x10004},
        {L"bounds-static", 0x10008}};
    for (const auto &Option : Options)
      if (std::wcscmp(Argv[4], Option.Name) == 0 &&
          (Option.Fault == RootPromiseFault::None ||
           (UnboundedPromises && !FinitePromiseRanges &&
            std::wcsstr(Argv[1], L"reference") == nullptr)) &&
          (TablePromises || !(Option.Flags & ~14u)) &&
          (!Finite ||
           Option.Flags ==
               D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE ||
           Option.Flags == D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC) &&
          (!UnboundedPromises || Option.Flags == 3 ||
           std::wcscmp(Option.Name, L"legacy") == 0)) {
        RootPromises = true;
        PromiseFlags = Option.Flags;
        LegacyPromises = std::wcscmp(Option.Name, L"legacy") == 0;
        PromiseFault = Option.Fault;
      }
  }
  bool OrderedRootPromises =
      RootPromises && std::wcsstr(Argv[1], L"ordered") != nullptr;
  bool InvalidAccessPromises = PromiseFault != RootPromiseFault::None;
  bool FiniteImagePromises = isFiniteImagePromise(PromiseViewKind);
  bool FiniteBufferPromises = isFiniteBufferPromise(PromiseViewKind);
  bool ArrayUAVPromises = isArrayUAVPromise(PromiseViewKind);
  bool ImageUAVPromises = PromiseViewKind == RootPromiseViewKind::ImageUAV ||
                          PromiseViewKind == RootPromiseViewKind::ImageUAV1D ||
                          PromiseViewKind == RootPromiseViewKind::ImageUAV3D ||
                          ArrayUAVPromises || FiniteImagePromises;
  bool StaticImagePromises =
      (FiniteImagePromises || FiniteBufferPromises) &&
      (PromiseFlags & D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC);
  bool ComparisonPromises =
      PromiseViewKind == RootPromiseViewKind::Comparison ||
      PromiseViewKind == RootPromiseViewKind::FilteredComparison;
  bool ReferenceRootPromises =
      RootPromises && std::wcsstr(Argv[1], L"reference") != nullptr;
#ifdef FEME_WARP_COEXIST
  bool Coexist = Argc == 4 && std::wcscmp(Argv[1], L"--coexist") == 0;
  CoexistState Coexistence;
#else
  constexpr bool Coexist = false;
#endif
  bool ReferenceBufferCommands =
      Argc == 2 && std::wcscmp(Argv[1], L"--reference-buffer-commands") == 0;
  bool ReferenceCBV =
      Argc == 2 && std::wcscmp(Argv[1], L"--reference-cbv-commands") == 0;
  bool OrderedCBV =
      Argc == 2 && std::wcscmp(Argv[1], L"--ordered-cbv-commands") == 0;
  bool DXILCBV = Argc == 3 && std::wcscmp(Argv[1], L"--dxil-cbv-commands") == 0;
  bool CBV = ReferenceCBV || OrderedCBV || DXILCBV ||
             (Argc == 2 && std::wcscmp(Argv[1], L"--cbv-commands") == 0);
  bool ReferenceVisibility =
      Argc == 2 &&
      std::wcscmp(Argv[1], L"--reference-visibility-commands") == 0;
  bool OrderedVisibility =
      Argc == 2 && std::wcscmp(Argv[1], L"--ordered-visibility-commands") == 0;
  bool DXILVisibility =
      Argc == 3 && std::wcscmp(Argv[1], L"--dxil-visibility-commands") == 0;
  bool Visibility =
      ReferenceVisibility || OrderedVisibility || DXILVisibility ||
      (Argc == 2 && std::wcscmp(Argv[1], L"--visibility-commands") == 0);
  bool ReferenceConstants =
      ReferenceVisibility ||
      (Argc == 2 &&
       std::wcscmp(Argv[1], L"--reference-constant-commands") == 0);
  bool OrderedConstants =
      OrderedVisibility ||
      (Argc == 2 && std::wcscmp(Argv[1], L"--ordered-constant-commands") == 0);
  bool DXILConstants =
      DXILVisibility ||
      (Argc == 3 && std::wcscmp(Argv[1], L"--dxil-constant-commands") == 0);
  bool Inline =
      Visibility || ReferenceConstants || OrderedConstants || DXILConstants ||
      (Argc == 2 && std::wcscmp(Argv[1], L"--constant-commands") == 0);
  bool ReferenceTables =
      Argc == 2 && std::wcscmp(Argv[1], L"--reference-table-commands") == 0;
  bool OrderedTables =
      Argc == 2 && std::wcscmp(Argv[1], L"--ordered-table-commands") == 0;
  bool DXILTables =
      Argc == 3 && std::wcscmp(Argv[1], L"--dxil-table-commands") == 0;
  bool Tables = ReferenceTables || OrderedTables || DXILTables ||
                (Argc == 2 && std::wcscmp(Argv[1], L"--table-commands") == 0);
  bool StructuredViews =
      (Argc == 2 &&
       (std::wcscmp(Argv[1], L"--structured-view-commands") == 0 ||
        std::wcscmp(Argv[1], L"--reference-structured-view-commands") == 0 ||
        std::wcscmp(Argv[1], L"--ordered-structured-view-commands") == 0)) ||
      (Argc == 3 &&
       std::wcscmp(Argv[1], L"--dxil-structured-view-commands") == 0);
  bool ReferenceViews =
      Argc == 2 &&
      (std::wcscmp(Argv[1], L"--reference-view-commands") == 0 ||
       std::wcscmp(Argv[1], L"--reference-structured-view-commands") == 0);
  bool OrderedViews =
      Argc == 2 &&
      (std::wcscmp(Argv[1], L"--ordered-view-commands") == 0 ||
       std::wcscmp(Argv[1], L"--ordered-structured-view-commands") == 0);
  bool DXILViews =
      Argc == 3 &&
      (std::wcscmp(Argv[1], L"--dxil-view-commands") == 0 ||
       std::wcscmp(Argv[1], L"--dxil-structured-view-commands") == 0);
  bool Views = StructuredViews || ReferenceViews || OrderedViews || DXILViews ||
               (Argc == 2 && std::wcscmp(Argv[1], L"--view-commands") == 0);
  bool StructuredArrays =
      (Argc == 2 &&
       (std::wcscmp(Argv[1], L"--structured-array-commands") == 0 ||
        std::wcscmp(Argv[1], L"--reference-structured-array-commands") == 0 ||
        std::wcscmp(Argv[1], L"--ordered-structured-array-commands") == 0)) ||
      (Argc == 3 &&
       std::wcscmp(Argv[1], L"--dxil-structured-array-commands") == 0);
  bool ReferenceArrays =
      Argc == 2 &&
      (std::wcscmp(Argv[1], L"--reference-array-commands") == 0 ||
       std::wcscmp(Argv[1], L"--reference-structured-array-commands") == 0);
  bool OrderedArrays =
      Argc == 2 &&
      (std::wcscmp(Argv[1], L"--ordered-array-commands") == 0 ||
       std::wcscmp(Argv[1], L"--ordered-structured-array-commands") == 0);
  bool DXILArrays =
      Argc == 3 &&
      (std::wcscmp(Argv[1], L"--dxil-array-commands") == 0 ||
       std::wcscmp(Argv[1], L"--dxil-structured-array-commands") == 0);
  bool Arrays = StructuredArrays || ReferenceArrays || OrderedArrays ||
                DXILArrays ||
                (Argc == 2 && std::wcscmp(Argv[1], L"--array-commands") == 0);
  DXGI_FORMAT Typed = DXGI_FORMAT_UNKNOWN;
  bool ReferenceTyped = false, OrderedTyped = false, DXILTyped = false;
  bool MappedTyped = false, TypedUAV = false;
  const wchar_t *TypedModes[][4] = {
      {L"--typed-uint-commands", L"--reference-typed-uint-commands",
       L"--ordered-typed-uint-commands", L"--dxil-typed-uint-commands"},
      {L"--typed-sint-commands", L"--reference-typed-sint-commands",
       L"--ordered-typed-sint-commands", L"--dxil-typed-sint-commands"},
      {L"--typed-float-commands", L"--reference-typed-float-commands",
       L"--ordered-typed-float-commands", L"--dxil-typed-float-commands"},
      {L"--typed-uint2-commands", L"--reference-typed-uint2-commands",
       L"--ordered-typed-uint2-commands", L"--dxil-typed-uint2-commands"},
      {L"--typed-sint2-commands", L"--reference-typed-sint2-commands",
       L"--ordered-typed-sint2-commands", L"--dxil-typed-sint2-commands"},
      {L"--typed-float2-commands", L"--reference-typed-float2-commands",
       L"--ordered-typed-float2-commands", L"--dxil-typed-float2-commands"},
      {L"--typed-uint4-commands", L"--reference-typed-uint4-commands",
       L"--ordered-typed-uint4-commands", L"--dxil-typed-uint4-commands"},
      {L"--typed-sint4-commands", L"--reference-typed-sint4-commands",
       L"--ordered-typed-sint4-commands", L"--dxil-typed-sint4-commands"},
      {L"--typed-float4-commands", L"--reference-typed-float4-commands",
       L"--ordered-typed-float4-commands", L"--dxil-typed-float4-commands"},
      {L"--typed-uint16-commands", L"--reference-typed-uint16-commands",
       L"--ordered-typed-uint16-commands", L"--dxil-typed-uint16-commands"},
      {L"--typed-sint16-commands", L"--reference-typed-sint16-commands",
       L"--ordered-typed-sint16-commands", L"--dxil-typed-sint16-commands"},
      {L"--typed-float16-commands", L"--reference-typed-float16-commands",
       L"--ordered-typed-float16-commands", L"--dxil-typed-float16-commands"},
      {L"--typed-uint8-commands", L"--reference-typed-uint8-commands",
       L"--ordered-typed-uint8-commands", L"--dxil-typed-uint8-commands"},
      {L"--typed-sint8-commands", L"--reference-typed-sint8-commands",
       L"--ordered-typed-sint8-commands", L"--dxil-typed-sint8-commands"},
      {L"--typed-unorm8-commands", L"--reference-typed-unorm8-commands",
       L"--ordered-typed-unorm8-commands", L"--dxil-typed-unorm8-commands"},
      {L"--typed-uint16x4-commands", L"--reference-typed-uint16x4-commands",
       L"--ordered-typed-uint16x4-commands", L"--dxil-typed-uint16x4-commands"},
      {L"--typed-sint16x4-commands", L"--reference-typed-sint16x4-commands",
       L"--ordered-typed-sint16x4-commands", L"--dxil-typed-sint16x4-commands"},
      {L"--typed-float16x4-commands", L"--reference-typed-float16x4-commands",
       L"--ordered-typed-float16x4-commands",
       L"--dxil-typed-float16x4-commands"},
      {L"--typed-uint8x4-commands", L"--reference-typed-uint8x4-commands",
       L"--ordered-typed-uint8x4-commands", L"--dxil-typed-uint8x4-commands"},
      {L"--typed-sint8x4-commands", L"--reference-typed-sint8x4-commands",
       L"--ordered-typed-sint8x4-commands", L"--dxil-typed-sint8x4-commands"},
      {L"--typed-unorm8x4-commands", L"--reference-typed-unorm8x4-commands",
       L"--ordered-typed-unorm8x4-commands", L"--dxil-typed-unorm8x4-commands"},
      {L"--typed-uint8x2-commands", L"--reference-typed-uint8x2-commands",
       L"--ordered-typed-uint8x2-commands", L"--dxil-typed-uint8x2-commands"},
      {L"--typed-sint8x2-commands", L"--reference-typed-sint8x2-commands",
       L"--ordered-typed-sint8x2-commands", L"--dxil-typed-sint8x2-commands"},
      {L"--typed-uint16x2-commands", L"--reference-typed-uint16x2-commands",
       L"--ordered-typed-uint16x2-commands", L"--dxil-typed-uint16x2-commands"},
      {L"--typed-sint16x2-commands", L"--reference-typed-sint16x2-commands",
       L"--ordered-typed-sint16x2-commands", L"--dxil-typed-sint16x2-commands"},
      {L"--typed-float16x2-commands", L"--reference-typed-float16x2-commands",
       L"--ordered-typed-float16x2-commands",
       L"--dxil-typed-float16x2-commands"}};
  const DXGI_FORMAT TypedFormats[] = {DXGI_FORMAT_R32_UINT,
                                      DXGI_FORMAT_R32_SINT,
                                      DXGI_FORMAT_R32_FLOAT,
                                      DXGI_FORMAT_R32G32_UINT,
                                      DXGI_FORMAT_R32G32_SINT,
                                      DXGI_FORMAT_R32G32_FLOAT,
                                      DXGI_FORMAT_R32G32B32A32_UINT,
                                      DXGI_FORMAT_R32G32B32A32_SINT,
                                      DXGI_FORMAT_R32G32B32A32_FLOAT,
                                      DXGI_FORMAT_R16_UINT,
                                      DXGI_FORMAT_R16_SINT,
                                      DXGI_FORMAT_R16_FLOAT,
                                      DXGI_FORMAT_R8_UINT,
                                      DXGI_FORMAT_R8_SINT,
                                      DXGI_FORMAT_R8_UNORM,
                                      DXGI_FORMAT_R16G16B16A16_UINT,
                                      DXGI_FORMAT_R16G16B16A16_SINT,
                                      DXGI_FORMAT_R16G16B16A16_FLOAT,
                                      DXGI_FORMAT_R8G8B8A8_UINT,
                                      DXGI_FORMAT_R8G8B8A8_SINT,
                                      DXGI_FORMAT_R8G8B8A8_UNORM,
                                      DXGI_FORMAT_R8G8_UINT,
                                      DXGI_FORMAT_R8G8_SINT,
                                      DXGI_FORMAT_R16G16_UINT,
                                      DXGI_FORMAT_R16G16_SINT,
                                      DXGI_FORMAT_R16G16_FLOAT};
  static_assert(ARRAYSIZE(TypedModes) == ARRAYSIZE(TypedFormats));
  for (UINT I = 0; I < ARRAYSIZE(TypedModes); ++I)
    for (UINT J = 0; J < 4; ++J) {
      std::wstring MappedMode =
          L"--mapped-" + std::wstring(TypedModes[I][J] + 2);
      bool Mapped = Argc == (J == 3 ? 3 : 2) &&
                    std::wcscmp(Argv[1], MappedMode.c_str()) == 0;
      std::wstring UAVMode(TypedModes[I][J]);
      UAVMode.insert(UAVMode.find(L"typed-") + 6, L"uav-");
      bool UAV = Argc == (J == 3 ? 3 : 2) &&
                 std::wcscmp(Argv[1], UAVMode.c_str()) == 0;
      if (Argc == (J == 3 ? 3 : 2) &&
          (std::wcscmp(Argv[1], TypedModes[I][J]) == 0 || Mapped || UAV)) {
        Typed = TypedFormats[I];
        ReferenceTyped = J == 1;
        OrderedTyped = J == 2;
        DXILTyped = J == 3;
        MappedTyped = Mapped;
        TypedUAV = UAV;
      }
    }
  int CounterDelta = 0;
  bool UnboundedCounters = false;
  BufferCounterOperation CounterOperation = BufferCounterOperation::None;
  const BufferCounterOperation CounterOperations[] = {
      BufferCounterOperation::Increment, BufferCounterOperation::Decrement,
      BufferCounterOperation::Append, BufferCounterOperation::Consume};
  const wchar_t *CounterModes[][4] = {
      {L"--counter-increment-commands",
       L"--reference-counter-increment-commands",
       L"--ordered-counter-increment-commands",
       L"--dxil-counter-increment-commands"},
      {L"--counter-decrement-commands",
       L"--reference-counter-decrement-commands",
       L"--ordered-counter-decrement-commands",
       L"--dxil-counter-decrement-commands"},
      {L"--counter-append-commands", L"--reference-counter-append-commands",
       L"--ordered-counter-append-commands", L"--dxil-counter-append-commands"},
      {L"--counter-consume-commands", L"--reference-counter-consume-commands",
       L"--ordered-counter-consume-commands",
       L"--dxil-counter-consume-commands"}};
  for (UINT I = 0; I < ARRAYSIZE(CounterModes); ++I)
    for (UINT J = 0; J < 4; ++J)
      if (Argc >= 2 && std::wcscmp(Argv[1], CounterModes[I][J]) == 0 &&
          (Argc == (J == 3 ? 3 : 2) ||
           (Argc == 3 && J != 3 && std::wcscmp(Argv[2], L"unbounded") == 0) ||
           (Argc == 4 && std::wcscmp(Argv[3], L"unbounded") == 0))) {
        CounterDelta = I == 1 || I == 3 ? -1 : 1;
        CounterOperation = CounterOperations[I];
        UnboundedCounters = Argc == 4 || (Argc == 3 && J != 3);
        ReferenceArrays |= J == 1;
        OrderedArrays |= J == 2;
        DXILArrays |= J == 3 || Argc == 4;
      }
  Arrays |= Typed != DXGI_FORMAT_UNKNOWN || CounterDelta;
  ReferenceArrays |= ReferenceTyped;
  OrderedArrays |= OrderedTyped;
  DXILArrays |= DXILTyped;
  StructuredViews |= StructuredArrays || CounterDelta;
  ReferenceViews |= ReferenceArrays;
  OrderedViews |= OrderedArrays;
  DXILViews |= DXILArrays;
  Views |= Arrays;
  Tables |= Views;
  CBV |= Tables;
  bool ReferenceIndirect =
      Argc == 2 && std::wcscmp(Argv[1], L"--reference-indirect-commands") == 0;
  bool OrderedIndirect =
      Argc == 2 && std::wcscmp(Argv[1], L"--ordered-indirect-commands") == 0;
  bool DXILIndirect =
      Argc == 3 && std::wcscmp(Argv[1], L"--dxil-indirect-commands") == 0;
  bool Indirect =
      ReferenceIndirect || OrderedIndirect || DXILIndirect ||
      (Argc == 2 && std::wcscmp(Argv[1], L"--indirect-commands") == 0);
  bool ReferencePredication =
      Argc == 2 && std::wcscmp(Argv[1], L"--reference-predicate-commands") == 0;
  bool OrderedPredication =
      Argc == 2 && std::wcscmp(Argv[1], L"--ordered-predicate-commands") == 0;
  bool DXILPredication =
      Argc == 3 && std::wcscmp(Argv[1], L"--dxil-predicate-commands") == 0;
  bool Predication =
      ReferencePredication || OrderedPredication || DXILPredication ||
      (Argc == 2 && std::wcscmp(Argv[1], L"--predicate-commands") == 0);
  bool ReferenceIndirectPredication =
      Argc == 2 &&
      std::wcscmp(Argv[1], L"--reference-predicate-indirect-commands") == 0;
  bool OrderedIndirectPredication =
      Argc == 2 &&
      std::wcscmp(Argv[1], L"--ordered-predicate-indirect-commands") == 0;
  bool DXILIndirectPredication =
      Argc == 3 &&
      std::wcscmp(Argv[1], L"--dxil-predicate-indirect-commands") == 0;
  bool IndirectPredication =
      ReferenceIndirectPredication || OrderedIndirectPredication ||
      DXILIndirectPredication ||
      (Argc == 2 &&
       std::wcscmp(Argv[1], L"--predicate-indirect-commands") == 0);
  Predication |= IndirectPredication;
  Indirect |= IndirectPredication;
  ReferencePredication |= ReferenceIndirectPredication;
  OrderedPredication |= OrderedIndirectPredication;
  DXILPredication |= DXILIndirectPredication;
  bool ReferencePlacedResidency =
      Argc == 2 && std::wcscmp(Argv[1], L"--reference-placed-residency") == 0;
  bool PlacedResidency =
      ReferencePlacedResidency ||
      (Argc == 2 && std::wcscmp(Argv[1], L"--placed-residency") == 0);
  bool ReferenceInitiallyNonresident =
      Argc == 2 && std::wcscmp(Argv[1], L"--reference-initial-residency") == 0;
  bool InitiallyNonresident =
      ReferenceInitiallyNonresident ||
      (Argc == 2 && std::wcscmp(Argv[1], L"--initial-residency") == 0);
  bool ComputePlacedProducer =
      Argc == 3 && std::wcscmp(Argv[2], L"compute") == 0;
  bool ReferenceCrossQueuePlacedBuffers =
      ReferencePlacedResidency || ReferenceInitiallyNonresident ||
      ((Argc == 2 || ComputePlacedProducer) &&
       std::wcscmp(Argv[1], L"--reference-cross-queue-placed-buffers") == 0);
  bool CrossQueuePlacedBuffers =
      PlacedResidency || InitiallyNonresident ||
      ReferenceCrossQueuePlacedBuffers ||
      ((Argc == 2 || ComputePlacedProducer) &&
       std::wcscmp(Argv[1], L"--cross-queue-placed-buffers") == 0);
  bool ReferencePlacedBuffers =
      ReferenceCrossQueuePlacedBuffers ||
      (Argc == 2 && std::wcscmp(Argv[1], L"--reference-placed-buffers") == 0);
  bool PlacedBuffers =
      ReferencePlacedBuffers || CrossQueuePlacedBuffers ||
      (Argc == 2 && std::wcscmp(Argv[1], L"--placed-buffers") == 0);
  bool ReservedTexture =
      Argc == 2 && std::wcscmp(Argv[1], L"--reject-reserved-texture") == 0;
  bool ReservedResource =
      ReservedTexture ||
      (Argc == 2 && std::wcscmp(Argv[1], L"--reject-reserved-buffer") == 0);
  bool RejectMSAA =
      Argc == 2 && std::wcscmp(Argv[1], L"--reject-msaa-texture") == 0;
  bool RejectPlanar =
      Argc == 2 && std::wcscmp(Argv[1], L"--reject-planar-formats") == 0;
  DXGI_FORMAT PlanarFormat = DXGI_FORMAT_UNKNOWN;
  bool ReferencePlanar = false, PlacedPlanar = false, PlanarCopyHandoff = false;
  bool PlanarStateHistory = false, OrderedPlanar = false, SplitPlanar = false;
  auto PlanarQueueType = D3D12_COMMAND_LIST_TYPE_DIRECT;
  if (Argc == 6) {
    for (auto Prefix : {L"", L"ordered-", L"reference-", L"reference-ordered-"})
      PlanarStateHistory |=
          std::wstring(L"--") + Prefix + L"planar-state-history" == Argv[1];
    if (PlanarStateHistory) {
      if (!std::wcscmp(Argv[2], L"nv12"))
        PlanarFormat = DXGI_FORMAT_NV12;
      else if (!std::wcscmp(Argv[2], L"p010"))
        PlanarFormat = DXGI_FORMAT_P010;
      else if (!std::wcscmp(Argv[2], L"p016"))
        PlanarFormat = DXGI_FORMAT_P016;
      const bool ValidShape =
          !std::wcscmp(Argv[3], L"scalar") || !std::wcscmp(Argv[3], L"array");
      const bool ValidQueue =
          !std::wcscmp(Argv[4], L"direct") || !std::wcscmp(Argv[4], L"compute");
      const bool ValidState =
          !std::wcscmp(Argv[5], L"ordinary") || !std::wcscmp(Argv[5], L"split");
      if (PlanarFormat == DXGI_FORMAT_UNKNOWN || !ValidShape || !ValidQueue ||
          !ValidState) {
        report("Invalid planar state-history format, shape, queue or mode",
               E_INVALIDARG);
        return 2;
      }
      ReferencePlanar = std::wcsstr(Argv[1], L"reference") != nullptr;
      OrderedPlanar = std::wcsstr(Argv[1], L"ordered") != nullptr;
      PlacedPlanar = !std::wcscmp(Argv[3], L"array");
      PlanarCopyHandoff = true;
      SplitPlanar = !std::wcscmp(Argv[5], L"split");
      if (!std::wcscmp(Argv[4], L"compute"))
        PlanarQueueType = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    }
  }
  if (Argc == 2) {
    std::wstring Mode = Argv[1];
    bool Ref = Mode.compare(0, 12, L"--reference-") == 0;
    if (Ref)
      Mode.erase(2, 10);
    constexpr wchar_t HandoffPrefix[] = L"--copy-handoff-";
    constexpr size_t PrefixSize = std::size(HandoffPrefix) - 1;
    bool Handoff = Mode.compare(0, PrefixSize, HandoffPrefix) == 0;
    if (Handoff)
      Mode.erase(2, PrefixSize - 2);
    constexpr wchar_t ArraySuffix[] = L"-array";
    constexpr size_t SuffixSize = std::size(ArraySuffix) - 1;
    bool Array =
        Mode.size() > SuffixSize &&
        Mode.compare(Mode.size() - SuffixSize, SuffixSize, ArraySuffix) == 0;
    if (Array)
      Mode.resize(Mode.size() - SuffixSize);
    if (Mode == L"--planar-nv12")
      PlanarFormat = DXGI_FORMAT_NV12;
    else if (Mode == L"--planar-p010")
      PlanarFormat = DXGI_FORMAT_P010;
    else if (Mode == L"--planar-p016")
      PlanarFormat = DXGI_FORMAT_P016;
    if (Handoff && !Array)
      PlanarFormat = DXGI_FORMAT_UNKNOWN;
    ReferencePlanar = Ref && PlanarFormat != DXGI_FORMAT_UNKNOWN;
    PlacedPlanar = Array && PlanarFormat != DXGI_FORMAT_UNKNOWN;
    PlanarCopyHandoff = Handoff && PlacedPlanar;
  }
  bool Planar = PlanarFormat != DXGI_FORMAT_UNKNOWN;
  const UINT PlanarExecutions = PlanarStateHistory && !OrderedPlanar ? 3 : 1;
  bool ReferenceResidency =
      Argc == 2 && std::wcscmp(Argv[1], L"--reference-budgeted-residency") == 0;
  bool BudgetedResidency =
      ReferenceResidency ||
      (Argc == 2 && std::wcscmp(Argv[1], L"--budgeted-residency") == 0);
  bool BCCopies = false;
  DXGI_FORMAT BCFormat = DXGI_FORMAT_UNKNOWN, BCStorage = DXGI_FORMAT_UNKNOWN;
  if (Argc == 3 || Argc == 4)
    for (auto Prefix :
         {L"", L"ordered-", L"reference-", L"reference-ordered-"}) {
      std::wstring Mode = std::wstring(L"--") + Prefix + L"bc-texture-copies";
      BCCopies |= Mode == Argv[1];
    }
  const struct {
    const wchar_t *Name;
    DXGI_FORMAT Typed, Typeless;
  } BCFormats[] = {
      {L"bc1", DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC1_TYPELESS},
      {L"bc1-srgb", DXGI_FORMAT_BC1_UNORM_SRGB, DXGI_FORMAT_BC1_TYPELESS},
      {L"bc2", DXGI_FORMAT_BC2_UNORM, DXGI_FORMAT_BC2_TYPELESS},
      {L"bc2-srgb", DXGI_FORMAT_BC2_UNORM_SRGB, DXGI_FORMAT_BC2_TYPELESS},
      {L"bc3", DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_BC3_TYPELESS},
      {L"bc3-srgb", DXGI_FORMAT_BC3_UNORM_SRGB, DXGI_FORMAT_BC3_TYPELESS},
      {L"bc4", DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_BC4_TYPELESS},
      {L"bc4-snorm", DXGI_FORMAT_BC4_SNORM, DXGI_FORMAT_BC4_TYPELESS},
      {L"bc5", DXGI_FORMAT_BC5_UNORM, DXGI_FORMAT_BC5_TYPELESS},
      {L"bc5-snorm", DXGI_FORMAT_BC5_SNORM, DXGI_FORMAT_BC5_TYPELESS},
      {L"bc6", DXGI_FORMAT_BC6H_UF16, DXGI_FORMAT_BC6H_TYPELESS},
      {L"bc6-sfloat", DXGI_FORMAT_BC6H_SF16, DXGI_FORMAT_BC6H_TYPELESS},
      {L"bc7", DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_BC7_TYPELESS},
      {L"bc7-srgb", DXGI_FORMAT_BC7_UNORM_SRGB, DXGI_FORMAT_BC7_TYPELESS}};
  if (BCCopies) {
    for (const auto &Format : BCFormats)
      if (!std::wcscmp(Argv[2], Format.Name)) {
        BCFormat = Format.Typed;
        BCStorage = Argc == 4 ? Format.Typeless : Format.Typed;
      }
    if (BCFormat == DXGI_FORMAT_UNKNOWN ||
        (Argc == 4 && std::wcscmp(Argv[3], L"typeless"))) {
      report("Unsupported BC copy format or storage", E_INVALIDARG);
      return 2;
    }
  }
  bool MixedPlacedTextures =
      Argc == 2 &&
      (!std::wcscmp(Argv[1], L"--mixed-placed-texture-copies") ||
       !std::wcscmp(Argv[1], L"--reference-mixed-placed-texture-copies"));
  bool PredicatedTextureCopies =
      Argc == 2 &&
      (!std::wcscmp(Argv[1], L"--predicated-texture-copies") ||
       !std::wcscmp(Argv[1], L"--reference-predicated-texture-copies"));
  bool SmallPlacedTextures =
      MixedPlacedTextures || PredicatedTextureCopies ||
      Argc == 2 &&
          (!std::wcscmp(Argv[1], L"--small-placed-texture-copies") ||
           !std::wcscmp(Argv[1], L"--reference-small-placed-texture-copies"));
  bool StateHistoryCopies = false;
  if (Argc == 5)
    for (auto Prefix : {L"", L"ordered-", L"reference-", L"reference-ordered-"})
      StateHistoryCopies |=
          std::wstring(L"--") + Prefix + L"state-history-texture-copies" ==
          Argv[1];
  auto CopyStateMode = TextureCopyStateMode::Baseline;
  auto CopyQueueType = D3D12_COMMAND_LIST_TYPE_DIRECT;
  if (StateHistoryCopies) {
    bool ValidQueue = true;
    if (!std::wcscmp(Argv[2], L"compute"))
      CopyQueueType = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    else if (!std::wcscmp(Argv[2], L"copy"))
      CopyQueueType = D3D12_COMMAND_LIST_TYPE_COPY;
    else
      ValidQueue = !std::wcscmp(Argv[2], L"direct");
    if (!std::wcscmp(Argv[4], L"ordinary"))
      CopyStateMode = TextureCopyStateMode::Ordinary;
    else if (!std::wcscmp(Argv[4], L"simultaneous"))
      CopyStateMode = TextureCopyStateMode::Simultaneous;
    else if (!std::wcscmp(Argv[4], L"split"))
      CopyStateMode = TextureCopyStateMode::Split;
    if (!ValidQueue ||
        (std::wcscmp(Argv[3], L"volume") && std::wcscmp(Argv[3], L"array")) ||
        CopyStateMode == TextureCopyStateMode::Baseline ||
        (CopyStateMode == TextureCopyStateMode::Split &&
         CopyQueueType == D3D12_COMMAND_LIST_TYPE_COPY)) {
      report("Invalid state-history copy queue, shape or mode", E_INVALIDARG);
      return 2;
    }
  }
  bool ArrayTexture =
      BCCopies || SmallPlacedTextures ||
      (StateHistoryCopies && !std::wcscmp(Argv[3], L"array")) ||
      Argc == 2 &&
          (std::wcscmp(Argv[1], L"--texture-array-copies") == 0 ||
           std::wcscmp(Argv[1], L"--ordered-texture-array-copies") == 0 ||
           std::wcscmp(Argv[1], L"--reference-texture-array-copies") == 0 ||
           std::wcscmp(Argv[1], L"--reference-ordered-texture-array-copies") ==
               0);
  bool TextureCopies =
      StateHistoryCopies || ArrayTexture ||
      Argc == 2 &&
          (std::wcscmp(Argv[1], L"--texture-copies") == 0 ||
           std::wcscmp(Argv[1], L"--ordered-texture-copies") == 0 ||
           std::wcscmp(Argv[1], L"--reference-texture-copies") == 0 ||
           std::wcscmp(Argv[1], L"--reference-ordered-texture-copies") == 0);
  bool ReferenceFootprints =
      Argc == 2 &&
      (std::wcscmp(Argv[1], L"--reference-footprint-copies") == 0 ||
       std::wcscmp(Argv[1], L"--reference-ordered-footprint-copies") == 0 ||
       std::wcscmp(Argv[1], L"--reference-texture-copies") == 0 ||
       std::wcscmp(Argv[1], L"--reference-ordered-texture-copies") == 0 ||
       std::wcscmp(Argv[1], L"--reference-texture-array-copies") == 0 ||
       std::wcscmp(Argv[1], L"--reference-ordered-texture-array-copies") == 0);
  bool OrderedFootprints =
      Argc == 2 &&
      (std::wcscmp(Argv[1], L"--ordered-footprint-copies") == 0 ||
       std::wcscmp(Argv[1], L"--reference-ordered-footprint-copies") == 0 ||
       std::wcscmp(Argv[1], L"--ordered-texture-copies") == 0 ||
       std::wcscmp(Argv[1], L"--reference-ordered-texture-copies") == 0 ||
       std::wcscmp(Argv[1], L"--ordered-texture-array-copies") == 0 ||
       std::wcscmp(Argv[1], L"--reference-ordered-texture-array-copies") == 0);
  ReferenceFootprints |=
      (BCCopies || SmallPlacedTextures || StateHistoryCopies) &&
      std::wcsstr(Argv[1], L"reference");
  OrderedFootprints |=
      (BCCopies || StateHistoryCopies) && std::wcsstr(Argv[1], L"ordered");
  bool Footprints =
      TextureCopies || ReferenceFootprints || OrderedFootprints ||
      (Argc == 2 && std::wcscmp(Argv[1], L"--footprint-copies") == 0);
  bool StaticComparisonSamplerViews =
      (Argc == 3 || Argc == 4) &&
      (std::wcscmp(Argv[1], L"--static-comparison-sampler-views") == 0 ||
       std::wcscmp(Argv[1], L"--ordered-static-comparison-sampler-views") ==
           0 ||
       std::wcscmp(Argv[1], L"--reference-static-comparison-sampler-views") ==
           0 ||
       std::wcscmp(Argv[1],
                   L"--reference-ordered-static-comparison-sampler-views") ==
           0);
  bool ComparisonSamplerViews =
      StaticComparisonSamplerViews ||
      ((Argc == 3 || Argc == 4) &&
       (std::wcscmp(Argv[1], L"--comparison-sampler-views") == 0 ||
        std::wcscmp(Argv[1], L"--ordered-comparison-sampler-views") == 0 ||
        std::wcscmp(Argv[1], L"--reference-comparison-sampler-views") == 0 ||
        std::wcscmp(Argv[1], L"--reference-ordered-comparison-sampler-views") ==
            0));
  D3D12_COMPARISON_FUNC ComparisonFunction =
      static_cast<D3D12_COMPARISON_FUNC>(0);
  if (ComparisonSamplerViews && Argc == 4) {
    const struct {
      const wchar_t *Name;
      D3D12_COMPARISON_FUNC Function;
    } Functions[] = {{L"never", D3D12_COMPARISON_FUNC_NEVER},
                     {L"less", D3D12_COMPARISON_FUNC_LESS},
                     {L"equal", D3D12_COMPARISON_FUNC_EQUAL},
                     {L"less-equal", D3D12_COMPARISON_FUNC_LESS_EQUAL},
                     {L"greater", D3D12_COMPARISON_FUNC_GREATER},
                     {L"not-equal", D3D12_COMPARISON_FUNC_NOT_EQUAL},
                     {L"greater-equal", D3D12_COMPARISON_FUNC_GREATER_EQUAL},
                     {L"always", D3D12_COMPARISON_FUNC_ALWAYS}};
    for (const auto &Function : Functions)
      if (std::wcscmp(Argv[3], Function.Name) == 0)
        ComparisonFunction = Function.Function;
    if (!ComparisonFunction) {
      report("Unknown sampler comparison function", E_INVALIDARG);
      return 2;
    }
  }
  bool NarrowSamplerViews = false, StaticNarrowSamplerViews = false;
  bool MirrorNarrowSamplerViews = false, AnisotropicSamplerViews = false;
  bool CubeSeamSamplerViews = false;
  MipFilterPattern MipPattern = MipFilterPattern::None;
  bool ClampedMipSamplerViews = false;
  bool ReferenceNarrowSamplerViews = false, OrderedNarrowSamplerViews = false;
  bool TypelessTextureSRVViews =
      Argc == 6 && !std::wcscmp(Argv[5], L"typeless");
  bool TextureLoadViews = false, IntegerTextureLoadViews = false;
  if (Argc == 5 || TypelessTextureSRVViews)
    for (auto Prefix : {L"", L"ordered-", L"reference-", L"reference-ordered-"})
      for (auto Mode : {L"bc-texture-views", L"float-texture-views",
                        L"integer-texture-views"})
        if (std::wstring(L"--") + Prefix + Mode == Argv[1]) {
          TextureLoadViews = true;
          IntegerTextureLoadViews =
              !std::wcscmp(Mode, L"integer-texture-views");
        }
  if (Argc == 4 || Argc == 5 || TypelessTextureSRVViews)
    for (auto Prefix : {L"", L"ordered-", L"reference-", L"reference-ordered-"})
      for (bool Static : {false, true})
        for (bool Mirror : {false, true})
          for (bool Anisotropic : {false, true})
            for (bool Seam : {false, true}) {
              if ((Mirror && Anisotropic) || (Seam && (Mirror || Anisotropic)))
                continue;
              std::wstring Mode =
                  std::wstring(L"--") + Prefix + (Static ? L"static-" : L"") +
                  (Mirror ? L"mirror-" : L"") +
                  (Anisotropic ? L"anisotropic-" : L"") +
                  (Seam ? L"seam-" : L"") + L"narrow-sampler-views";
              if (Mode != Argv[1])
                continue;
              NarrowSamplerViews = true;
              StaticNarrowSamplerViews = Static;
              MirrorNarrowSamplerViews = Mirror;
              AnisotropicSamplerViews = Anisotropic;
              CubeSeamSamplerViews = Seam;
              ReferenceNarrowSamplerViews =
                  std::wcsstr(Prefix, L"reference") != nullptr;
              OrderedNarrowSamplerViews =
                  std::wcsstr(Prefix, L"ordered") != nullptr;
            }
  if (Argc == 5 || TypelessTextureSRVViews)
    for (auto Prefix : {L"", L"ordered-", L"reference-", L"reference-ordered-"})
      for (bool Static : {false, true})
        for (bool Clamped : {false, true}) {
          const struct {
            const wchar_t *Name;
            MipFilterPattern Pattern;
          } Patterns[] = {{L"uniform", MipFilterPattern::Uniform},
                          {L"mixed", MipFilterPattern::Mixed},
                          {L"swapped", MipFilterPattern::Swapped},
                          {L"mixed-swapped", MipFilterPattern::MixedSwapped}};
          for (const auto &Pattern : Patterns) {
            std::wstring Mode = std::wstring(L"--") + Prefix +
                                (Static ? L"static-" : L"") +
                                (Clamped ? L"clamped-" : L"") + L"mip-" +
                                Pattern.Name + L"-narrow-sampler-views";
            if (Mode != Argv[1])
              continue;
            NarrowSamplerViews = true;
            StaticNarrowSamplerViews = Static;
            MipPattern = Pattern.Pattern;
            ClampedMipSamplerViews = Clamped;
            ReferenceNarrowSamplerViews =
                std::wcsstr(Prefix, L"reference") != nullptr;
            OrderedNarrowSamplerViews =
                std::wcsstr(Prefix, L"ordered") != nullptr;
          }
        }
  TypelessTextureSRVViews &= NarrowSamplerViews || TextureLoadViews;
  bool StaticMirrorSamplerViews =
      Argc == 3 &&
      (std::wcscmp(Argv[1], L"--static-mirror-srgb-sampler-views") == 0 ||
       std::wcscmp(Argv[1], L"--ordered-static-mirror-srgb-sampler-views") ==
           0 ||
       std::wcscmp(Argv[1], L"--reference-static-mirror-srgb-sampler-views") ==
           0 ||
       std::wcscmp(Argv[1],
                   L"--reference-ordered-static-mirror-srgb-sampler-views") ==
           0);
  bool StaticSRGBSamplerViews =
      StaticMirrorSamplerViews ||
      Argc == 3 &&
          (std::wcscmp(Argv[1], L"--static-srgb-sampler-views") == 0 ||
           std::wcscmp(Argv[1], L"--ordered-static-srgb-sampler-views") == 0 ||
           std::wcscmp(Argv[1], L"--reference-static-srgb-sampler-views") ==
               0 ||
           std::wcscmp(Argv[1],
                       L"--reference-ordered-static-srgb-sampler-views") == 0);
  bool MirrorSamplerViews =
      StaticMirrorSamplerViews ||
      Argc == 3 &&
          (std::wcscmp(Argv[1], L"--mirror-srgb-sampler-views") == 0 ||
           std::wcscmp(Argv[1], L"--ordered-mirror-srgb-sampler-views") == 0 ||
           std::wcscmp(Argv[1], L"--reference-mirror-srgb-sampler-views") ==
               0 ||
           std::wcscmp(Argv[1],
                       L"--reference-ordered-mirror-srgb-sampler-views") == 0);
  bool SRGBSamplerViews =
      StaticSRGBSamplerViews || MirrorSamplerViews ||
      Argc == 3 &&
          (std::wcscmp(Argv[1], L"--srgb-sampler-views") == 0 ||
           std::wcscmp(Argv[1], L"--ordered-srgb-sampler-views") == 0 ||
           std::wcscmp(Argv[1], L"--reference-srgb-sampler-views") == 0 ||
           std::wcscmp(Argv[1], L"--reference-ordered-srgb-sampler-views") ==
               0);
  bool LargeStaticSamplerViews =
      Argc == 3 &&
      (std::wcscmp(Argv[1], L"--large-static-sampler-views") == 0 ||
       std::wcscmp(Argv[1], L"--ordered-large-static-sampler-views") == 0 ||
       std::wcscmp(Argv[1], L"--reference-large-static-sampler-views") == 0 ||
       std::wcscmp(Argv[1],
                   L"--reference-ordered-large-static-sampler-views") == 0);
  bool StaticSamplerViews =
      LargeStaticSamplerViews || StaticNarrowSamplerViews ||
      StaticSRGBSamplerViews || StaticComparisonSamplerViews ||
      Argc == 3 &&
          (std::wcscmp(Argv[1], L"--static-sampler-views") == 0 ||
           std::wcscmp(Argv[1], L"--ordered-static-sampler-views") == 0 ||
           std::wcscmp(Argv[1], L"--reference-static-sampler-views") == 0 ||
           std::wcscmp(Argv[1], L"--reference-ordered-static-sampler-views") ==
               0);
  bool SamplerViews =
      NarrowSamplerViews || SRGBSamplerViews || ComparisonSamplerViews ||
      StaticSamplerViews ||
      Argc == 3 &&
          (std::wcscmp(Argv[1], L"--sampler-views") == 0 ||
           std::wcscmp(Argv[1], L"--ordered-sampler-views") == 0 ||
           std::wcscmp(Argv[1], L"--reference-sampler-views") == 0 ||
           std::wcscmp(Argv[1], L"--reference-ordered-sampler-views") == 0);
  bool ReferenceSamplerViews =
      ReferenceNarrowSamplerViews ||
      (LargeStaticSamplerViews &&
       std::wcsstr(Argv[1], L"reference") != nullptr) ||
      (SRGBSamplerViews && std::wcsstr(Argv[1], L"reference") != nullptr) ||
      (ComparisonSamplerViews &&
       std::wcsstr(Argv[1], L"reference") != nullptr) ||
      SamplerViews &&
          (std::wcscmp(Argv[1], L"--reference-sampler-views") == 0 ||
           std::wcscmp(Argv[1], L"--reference-ordered-sampler-views") == 0 ||
           std::wcscmp(Argv[1], L"--reference-static-sampler-views") == 0 ||
           std::wcscmp(Argv[1], L"--reference-ordered-static-sampler-views") ==
               0);
  bool OrderedSamplerViews =
      OrderedNarrowSamplerViews ||
      (LargeStaticSamplerViews &&
       std::wcsstr(Argv[1], L"ordered") != nullptr) ||
      (SRGBSamplerViews && std::wcsstr(Argv[1], L"ordered") != nullptr) ||
      (ComparisonSamplerViews && std::wcsstr(Argv[1], L"ordered") != nullptr) ||
      SamplerViews &&
          (std::wcscmp(Argv[1], L"--ordered-sampler-views") == 0 ||
           std::wcscmp(Argv[1], L"--reference-ordered-sampler-views") == 0 ||
           std::wcscmp(Argv[1], L"--ordered-static-sampler-views") == 0 ||
           std::wcscmp(Argv[1], L"--reference-ordered-static-sampler-views") ==
               0);
  bool TypelessTextureUAVViews =
      (Argc == 5 && !std::wcscmp(Argv[4], L"typeless")) ||
      (Argc == 6 && !std::wcscmp(Argv[5], L"typeless"));
  bool NarrowTextureUAVViews =
      (Argc == 4 || Argc == 5 || TypelessTextureUAVViews) &&
      (std::wcscmp(Argv[1], L"--narrow-texture-uav-views") == 0 ||
       std::wcscmp(Argv[1], L"--ordered-narrow-texture-uav-views") == 0 ||
       std::wcscmp(Argv[1], L"--reference-narrow-texture-uav-views") == 0 ||
       std::wcscmp(Argv[1], L"--reference-ordered-narrow-texture-uav-views") ==
           0);
  TypelessTextureUAVViews &= NarrowTextureUAVViews;
  DXGI_FORMAT NarrowFormat = DXGI_FORMAT_UNKNOWN;
  if (SRGBSamplerViews)
    NarrowFormat = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
  if (ComparisonSamplerViews)
    NarrowFormat = DXGI_FORMAT_R32_FLOAT;
  if (NarrowTextureUAVViews || NarrowSamplerViews || TextureLoadViews) {
    for (const auto &Format : TypedImageFormats)
      if (!std::wcscmp(Argv[3], Format.Name))
        NarrowFormat = Format.Format;
    if (NarrowSamplerViews)
      for (const auto &Format : SampledOnlyImageFormats)
        if (!std::wcscmp(Argv[3], Format.Name))
          NarrowFormat = Format.Format;
    if ((NarrowSamplerViews || TextureLoadViews) &&
        !std::wcscmp(Argv[3], L"srgb"))
      NarrowFormat = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    if (NarrowSamplerViews || TextureLoadViews)
      for (const auto &Format : BCFormats)
        if (!std::wcscmp(Argv[3], Format.Name))
          NarrowFormat = Format.Typed;
    if (NarrowFormat == DXGI_FORMAT_UNKNOWN) {
      report("Unknown narrow texture format", E_INVALIDARG);
      return 2;
    }
    if (IntegerTextureLoadViews && std::wcsncmp(Argv[3], L"uint", 4) &&
        std::wcsncmp(Argv[3], L"sint", 4)) {
      report("Unsupported integer texture format", E_INVALIDARG);
      return 2;
    }
    if ((NarrowSamplerViews ||
         (TextureLoadViews && !IntegerTextureLoadViews)) &&
        NarrowFormat != DXGI_FORMAT_R32_FLOAT &&
        NarrowFormat != DXGI_FORMAT_R32G32_FLOAT &&
        NarrowFormat != DXGI_FORMAT_R32G32B32A32_FLOAT &&
        NarrowFormat != DXGI_FORMAT_R16_FLOAT &&
        NarrowFormat != DXGI_FORMAT_R16G16_FLOAT &&
        NarrowFormat != DXGI_FORMAT_R16G16B16A16_FLOAT &&
        NarrowFormat != DXGI_FORMAT_R8_UNORM &&
        NarrowFormat != DXGI_FORMAT_R8G8_UNORM &&
        NarrowFormat != DXGI_FORMAT_R16_UNORM &&
        NarrowFormat != DXGI_FORMAT_R16G16_UNORM &&
        NarrowFormat != DXGI_FORMAT_R8G8B8A8_UNORM &&
        NarrowFormat != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB &&
        NarrowFormat != DXGI_FORMAT_BC1_UNORM &&
        NarrowFormat != DXGI_FORMAT_BC1_UNORM_SRGB &&
        NarrowFormat != DXGI_FORMAT_BC2_UNORM &&
        NarrowFormat != DXGI_FORMAT_BC2_UNORM_SRGB &&
        NarrowFormat != DXGI_FORMAT_BC3_UNORM &&
        NarrowFormat != DXGI_FORMAT_BC3_UNORM_SRGB &&
        NarrowFormat != DXGI_FORMAT_BC4_UNORM &&
        NarrowFormat != DXGI_FORMAT_BC4_SNORM &&
        NarrowFormat != DXGI_FORMAT_BC5_UNORM &&
        NarrowFormat != DXGI_FORMAT_BC5_SNORM &&
        NarrowFormat != DXGI_FORMAT_BC6H_UF16 &&
        NarrowFormat != DXGI_FORMAT_BC6H_SF16 &&
        NarrowFormat != DXGI_FORMAT_BC7_UNORM &&
        NarrowFormat != DXGI_FORMAT_BC7_UNORM_SRGB) {
      report("Narrow sampler format is not filterable", E_INVALIDARG);
      return 2;
    }
  }
  bool ReferenceNarrowTextureUAVViews =
      NarrowTextureUAVViews &&
      (std::wcscmp(Argv[1], L"--reference-narrow-texture-uav-views") == 0 ||
       std::wcscmp(Argv[1], L"--reference-ordered-narrow-texture-uav-views") ==
           0);
  bool OrderedNarrowTextureUAVViews =
      NarrowTextureUAVViews &&
      (std::wcscmp(Argv[1], L"--ordered-narrow-texture-uav-views") == 0 ||
       std::wcscmp(Argv[1], L"--reference-ordered-narrow-texture-uav-views") ==
           0);
  TextureViewDimension TextureDimension = TextureViewDimension::Texture2DArray;
  bool DimensionTextureViews = false, DimensionTextureUAVViews = false;
  bool ReferenceDimensionTextureViews = false,
       OrderedDimensionTextureViews = false;
  bool SingleLayerDimensionTextureViews = false;
  const struct {
    const wchar_t *Name;
    TextureViewDimension Dimension;
    bool SingleLayer;
  } Shapes[] = {
      {L"1d", TextureViewDimension::Texture1D, false},
      {L"1d-array", TextureViewDimension::Texture1DArray, false},
      {L"2d-array", TextureViewDimension::Texture2DArray, false},
      {L"single-layer-1d-array", TextureViewDimension::Texture1DArray, true},
      {L"single-layer-2d-array", TextureViewDimension::Texture2DArray, true},
      {L"3d", TextureViewDimension::Texture3D, false},
      {L"cube", TextureViewDimension::TextureCube, false},
      {L"cube-array", TextureViewDimension::TextureCubeArray, false},
      {L"2d", TextureViewDimension::Texture2D, false}};
  bool CompressedTextureLoadViews =
      TextureLoadViews && !std::wcsncmp(Argv[3], L"bc", 2);
  if (TextureLoadViews || (NarrowSamplerViews && Argc >= 5) ||
      (NarrowTextureUAVViews &&
       ((Argc == 5 && !TypelessTextureUAVViews) || Argc == 6))) {
    bool Found = false;
    for (const auto &Shape : Shapes)
      if (!Shape.SingleLayer &&
          (!CompressedTextureLoadViews ||
           Shape.Dimension == TextureViewDimension::Texture2D ||
           Shape.Dimension == TextureViewDimension::Texture2DArray) &&
          (!TextureLoadViews ||
           (Shape.Dimension != TextureViewDimension::TextureCube &&
            Shape.Dimension != TextureViewDimension::TextureCubeArray)) &&
          (!NarrowTextureUAVViews ||
           (Shape.Dimension != TextureViewDimension::TextureCube &&
            Shape.Dimension != TextureViewDimension::TextureCubeArray)) &&
          !std::wcscmp(Argv[4], Shape.Name)) {
        TextureDimension = Shape.Dimension;
        Found = true;
      }
    if (!Found) {
      report("Unsupported narrow texture dimension", E_INVALIDARG);
      return 2;
    }
  }
  if (Argc == 3) {
    for (const auto &Shape : Shapes)
      for (auto Prefix :
           {L"", L"ordered-", L"reference-", L"reference-ordered-"})
        for (bool UAV : {false, true}) {
          if (UAV &&
              (Shape.Dimension == TextureViewDimension::TextureCube ||
               Shape.Dimension == TextureViewDimension::TextureCubeArray))
            continue;
          std::wstring Mode = std::wstring(L"--") + Prefix + Shape.Name +
                              (UAV ? L"-texture-uav-views" : L"-texture-views");
          if (Mode != Argv[1])
            continue;
          DimensionTextureViews = true;
          DimensionTextureUAVViews = UAV;
          ReferenceDimensionTextureViews =
              std::wcsstr(Prefix, L"reference") != nullptr;
          OrderedDimensionTextureViews =
              std::wcsstr(Prefix, L"ordered") != nullptr;
          SingleLayerDimensionTextureViews = Shape.SingleLayer;
          TextureDimension = Shape.Dimension;
        }
  }
  if (CubeSeamSamplerViews &&
      TextureDimension != TextureViewDimension::TextureCube &&
      TextureDimension != TextureViewDimension::TextureCubeArray) {
    report("Unsupported cube seam sampler fixture", E_INVALIDARG);
    return 2;
  }
  if (AnisotropicSamplerViews &&
      (NarrowFormat != DXGI_FORMAT_R32G32B32A32_FLOAT ||
       (TextureDimension != TextureViewDimension::Texture2D &&
        TextureDimension != TextureViewDimension::Texture2DArray))) {
    report("Unsupported anisotropic sampler fixture", E_INVALIDARG);
    return 2;
  }
  if (MipPattern != MipFilterPattern::None &&
      (NarrowFormat != DXGI_FORMAT_R32G32B32A32_FLOAT ||
       (TextureDimension != TextureViewDimension::Texture2D &&
        TextureDimension != TextureViewDimension::Texture2DArray))) {
    report("Unsupported mip sampler fixture", E_INVALIDARG);
    return 2;
  }
  SamplerViews |= DimensionTextureViews &&
                  (TextureDimension == TextureViewDimension::TextureCube ||
                   TextureDimension == TextureViewDimension::TextureCubeArray);
  bool VolumeTextureUAVViews =
      Argc == 3 &&
      (std::wcscmp(Argv[1], L"--volume-texture-uav-views") == 0 ||
       std::wcscmp(Argv[1], L"--ordered-volume-texture-uav-views") == 0 ||
       std::wcscmp(Argv[1], L"--reference-volume-texture-uav-views") == 0 ||
       std::wcscmp(Argv[1], L"--reference-ordered-volume-texture-uav-views") ==
           0);
  bool TextureAtomics =
      (Argc == 4 || Argc == 5) &&
      (std::wcscmp(Argv[1], L"--texture-atomics") == 0 ||
       std::wcscmp(Argv[1], L"--ordered-texture-atomics") == 0 ||
       std::wcscmp(Argv[1], L"--reference-texture-atomics") == 0 ||
       std::wcscmp(Argv[1], L"--reference-ordered-texture-atomics") == 0) &&
      (std::wcscmp(Argv[3], L"uint") == 0 ||
       std::wcscmp(Argv[3], L"sint") == 0) &&
      (Argc == 4 || std::wcscmp(Argv[4], L"1d") == 0 ||
       std::wcscmp(Argv[4], L"1d-array") == 0 ||
       std::wcscmp(Argv[4], L"2d-array") == 0 ||
       std::wcscmp(Argv[4], L"3d") == 0);
  if (TextureAtomics) {
    NarrowFormat = std::wcscmp(Argv[3], L"sint") == 0 ? DXGI_FORMAT_R32_SINT
                                                      : DXGI_FORMAT_R32_UINT;
    TextureDimension = Argc == 4 ? TextureViewDimension::Texture2D
                       : std::wcscmp(Argv[4], L"1d") == 0
                           ? TextureViewDimension::Texture1D
                       : std::wcscmp(Argv[4], L"1d-array") == 0
                           ? TextureViewDimension::Texture1DArray
                       : std::wcscmp(Argv[4], L"2d-array") == 0
                           ? TextureViewDimension::Texture2DArray
                           : TextureViewDimension::Texture3D;
  }
  bool TextureUAVViews =
      TextureAtomics || DimensionTextureUAVViews || NarrowTextureUAVViews ||
      VolumeTextureUAVViews ||
      Argc == 3 &&
          (std::wcscmp(Argv[1], L"--texture-uav-views") == 0 ||
           std::wcscmp(Argv[1], L"--ordered-texture-uav-views") == 0 ||
           std::wcscmp(Argv[1], L"--reference-texture-uav-views") == 0 ||
           std::wcscmp(Argv[1], L"--reference-ordered-texture-uav-views") == 0);
  bool ReferenceTextureUAVViews =
      (TextureAtomics && std::wcsstr(Argv[1], L"reference") != nullptr) ||
      ReferenceNarrowTextureUAVViews ||
      TextureUAVViews &&
          (std::wcscmp(Argv[1], L"--reference-texture-uav-views") == 0 ||
           std::wcscmp(Argv[1], L"--reference-ordered-texture-uav-views") ==
               0 ||
           std::wcscmp(Argv[1], L"--reference-volume-texture-uav-views") == 0 ||
           std::wcscmp(Argv[1],
                       L"--reference-ordered-volume-texture-uav-views") == 0);
  bool OrderedTextureUAVViews =
      (TextureAtomics && std::wcsstr(Argv[1], L"ordered") != nullptr) ||
      OrderedNarrowTextureUAVViews ||
      TextureUAVViews &&
          (std::wcscmp(Argv[1], L"--ordered-texture-uav-views") == 0 ||
           std::wcscmp(Argv[1], L"--reference-ordered-texture-uav-views") ==
               0 ||
           std::wcscmp(Argv[1], L"--ordered-volume-texture-uav-views") == 0 ||
           std::wcscmp(Argv[1],
                       L"--reference-ordered-volume-texture-uav-views") == 0);
  bool FullWideTextureViews =
      Argc == 3 &&
      (std::wcscmp(Argv[1], L"--full-wide-texture-views") == 0 ||
       std::wcscmp(Argv[1], L"--ordered-full-wide-texture-views") == 0 ||
       std::wcscmp(Argv[1], L"--reference-full-wide-texture-views") == 0 ||
       std::wcscmp(Argv[1], L"--reference-ordered-full-wide-texture-views") ==
           0);
  bool WideTextureViews =
      FullWideTextureViews ||
      Argc == 3 &&
          (std::wcscmp(Argv[1], L"--wide-texture-views") == 0 ||
           std::wcscmp(Argv[1], L"--ordered-wide-texture-views") == 0 ||
           std::wcscmp(Argv[1], L"--reference-wide-texture-views") == 0 ||
           std::wcscmp(Argv[1], L"--reference-ordered-wide-texture-views") ==
               0);
  bool BatchSplitTextureViews =
      (Argc == 3 || (Argc == 4 && std::wcscmp(Argv[3], L"compute") == 0)) &&
      (std::wcscmp(Argv[1], L"--batch-split-texture-views") == 0 ||
       std::wcscmp(Argv[1], L"--ordered-batch-split-texture-views") == 0 ||
       std::wcscmp(Argv[1], L"--reference-batch-split-texture-views") == 0 ||
       std::wcscmp(Argv[1], L"--reference-ordered-batch-split-texture-views") ==
           0);
  bool CrossListSplitTextureViews =
      BatchSplitTextureViews ||
      Argc == 3 &&
          (std::wcscmp(Argv[1], L"--cross-list-split-texture-views") == 0 ||
           std::wcscmp(Argv[1], L"--ordered-cross-list-split-texture-views") ==
               0 ||
           std::wcscmp(Argv[1],
                       L"--reference-cross-list-split-texture-views") == 0 ||
           std::wcscmp(Argv[1],
                       L"--reference-ordered-cross-list-split-texture-views") ==
               0);
  bool SplitTextureViews =
      CrossListSplitTextureViews ||
      Argc == 3 &&
          (std::wcscmp(Argv[1], L"--split-texture-views") == 0 ||
           std::wcscmp(Argv[1], L"--ordered-split-texture-views") == 0 ||
           std::wcscmp(Argv[1], L"--reference-split-texture-views") == 0 ||
           std::wcscmp(Argv[1], L"--reference-ordered-split-texture-views") ==
               0);
  bool ReferenceTextureViews =
      (TextureLoadViews && std::wcsstr(Argv[1], L"reference") != nullptr) ||
      (SplitTextureViews && std::wcsstr(Argv[1], L"reference") != nullptr) ||
      (WideTextureViews && std::wcsstr(Argv[1], L"reference") != nullptr) ||
      ReferenceDimensionTextureViews || ReferenceSamplerViews ||
      ReferenceTextureUAVViews ||
      Argc == 3 &&
          (std::wcscmp(Argv[1], L"--reference-texture-views") == 0 ||
           std::wcscmp(Argv[1], L"--reference-ordered-texture-views") == 0 ||
           std::wcscmp(Argv[1], L"--reference-single-layer-texture-views") ==
               0 ||
           std::wcscmp(Argv[1],
                       L"--reference-ordered-single-layer-texture-views") == 0);
  bool OrderedTextureViews =
      (TextureLoadViews && std::wcsstr(Argv[1], L"ordered") != nullptr) ||
      (SplitTextureViews && std::wcsstr(Argv[1], L"ordered") != nullptr) ||
      (WideTextureViews && std::wcsstr(Argv[1], L"ordered") != nullptr) ||
      OrderedDimensionTextureViews || OrderedSamplerViews ||
      OrderedTextureUAVViews ||
      Argc == 3 &&
          (std::wcscmp(Argv[1], L"--ordered-texture-views") == 0 ||
           std::wcscmp(Argv[1], L"--reference-ordered-texture-views") == 0 ||
           std::wcscmp(Argv[1], L"--ordered-single-layer-texture-views") == 0 ||
           std::wcscmp(Argv[1],
                       L"--reference-ordered-single-layer-texture-views") == 0);
  bool SingleLayerTextureViews =
      SingleLayerDimensionTextureViews ||
      Argc == 3 &&
          (std::wcscmp(Argv[1], L"--single-layer-texture-views") == 0 ||
           std::wcscmp(Argv[1], L"--ordered-single-layer-texture-views") == 0 ||
           std::wcscmp(Argv[1], L"--reference-single-layer-texture-views") ==
               0 ||
           std::wcscmp(Argv[1],
                       L"--reference-ordered-single-layer-texture-views") == 0);
  bool TextureViews =
      TextureLoadViews || SplitTextureViews || WideTextureViews ||
      DimensionTextureViews || TextureUAVViews || SamplerViews ||
      ReferenceTextureViews || OrderedTextureViews || SingleLayerTextureViews ||
      (Argc == 3 && std::wcscmp(Argv[1], L"--texture-views") == 0);
  bool ImmediateWrites =
      Argc == 3 &&
      (std::wcscmp(Argv[1], L"--immediate-writes") == 0 ||
       std::wcscmp(Argv[1], L"--ordered-immediate-writes") == 0 ||
       std::wcscmp(Argv[1], L"--reference-immediate-writes") == 0 ||
       std::wcscmp(Argv[1], L"--reference-ordered-immediate-writes") == 0) &&
      (std::wcscmp(Argv[2], L"compute") == 0 ||
       std::wcscmp(Argv[2], L"copy") == 0 ||
       std::wcscmp(Argv[2], L"direct") == 0 ||
       std::wcscmp(Argv[2], L"bundle") == 0);
  bool ReferenceImmediateWrites =
      ImmediateWrites && std::wcsstr(Argv[1], L"reference") != nullptr;
  bool OrderedImmediateWrites =
      ImmediateWrites && std::wcsstr(Argv[1], L"ordered") != nullptr;
  bool AtomicCopies =
      Argc == 3 &&
      (std::wcscmp(Argv[1], L"--atomic-copies") == 0 ||
       std::wcscmp(Argv[1], L"--ordered-atomic-copies") == 0 ||
       std::wcscmp(Argv[1], L"--reference-atomic-copies") == 0 ||
       std::wcscmp(Argv[1], L"--reference-ordered-atomic-copies") == 0) &&
      (std::wcscmp(Argv[2], L"direct") == 0 ||
       std::wcscmp(Argv[2], L"compute") == 0 ||
       std::wcscmp(Argv[2], L"copy") == 0);
  bool ReferenceAtomicCopies =
      AtomicCopies && std::wcsstr(Argv[1], L"reference") != nullptr;
  bool OrderedAtomicCopies =
      AtomicCopies && std::wcsstr(Argv[1], L"ordered") != nullptr;
  bool IndirectConstants =
      Argc == 3 &&
      (std::wcscmp(Argv[1], L"--indirect-constants") == 0 ||
       std::wcscmp(Argv[1], L"--ordered-indirect-constants") == 0 ||
       std::wcscmp(Argv[1], L"--reference-indirect-constants") == 0 ||
       std::wcscmp(Argv[1], L"--reference-ordered-indirect-constants") == 0);
  IndirectRootMode IndirectMode = IndirectRootMode::Constants;
  UINT StructuredRootStride = 0;
  if (Argc == 3 || Argc == 4) {
    const wchar_t *Prefixes[] = {L"--", L"--ordered-", L"--reference-",
                                 L"--reference-ordered-"};
    struct RootOption {
      const wchar_t *Name;
      IndirectRootMode Mode;
    };
    const RootOption Options[] = {{L"cbv", IndirectRootMode::CBV},
                                  {L"srv", IndirectRootMode::SRV},
                                  {L"uav", IndirectRootMode::UAV}};
    for (const auto *Prefix : Prefixes)
      for (const auto &Option : Options) {
        std::wstring Selector =
            std::wstring(Prefix) +
            (Argc == 4 ? L"indirect-structured-root-" : L"indirect-root-") +
            Option.Name;
        if (Selector == Argv[1]) {
          if (Argc == 4) {
            StructuredRootStride = std::wcscmp(Argv[3], L"20") == 0     ? 20
                                   : std::wcscmp(Argv[3], L"32") == 0   ? 32
                                   : std::wcscmp(Argv[3], L"2048") == 0 ? 2048
                                                                        : 0;
            if (!StructuredRootStride || Option.Mode == IndirectRootMode::CBV)
              continue;
          }
          IndirectConstants = true;
          IndirectMode = Option.Mode;
        }
      }
  }
  bool IndirectBuffers = IndirectMode != IndirectRootMode::Constants;
  bool ReferenceIndirectConstants =
      IndirectConstants && std::wcsstr(Argv[1], L"reference") != nullptr;
  bool OrderedIndirectConstants =
      IndirectConstants && std::wcsstr(Argv[1], L"ordered") != nullptr;
  D3D12_COMMAND_LIST_TYPE AtomicType =
      AtomicCopies && std::wcscmp(Argv[2], L"copy") == 0
          ? D3D12_COMMAND_LIST_TYPE_COPY
      : AtomicCopies && std::wcscmp(Argv[2], L"compute") == 0
          ? D3D12_COMMAND_LIST_TYPE_COMPUTE
          : D3D12_COMMAND_LIST_TYPE_DIRECT;
  D3D12_COMMAND_LIST_TYPE ImmediateType =
      ImmediateWrites && std::wcscmp(Argv[2], L"copy") == 0
          ? D3D12_COMMAND_LIST_TYPE_COPY
      : ImmediateWrites && std::wcscmp(Argv[2], L"bundle") == 0
          ? D3D12_COMMAND_LIST_TYPE_BUNDLE
      : ImmediateWrites && std::wcscmp(Argv[2], L"direct") == 0
          ? D3D12_COMMAND_LIST_TYPE_DIRECT
          : D3D12_COMMAND_LIST_TYPE_COMPUTE;
  bool PredicateSnapshots = false;
  if (Argc == 2) {
    const wchar_t *SnapshotOptions[] = {
        L"--predicate-snapshot-timestamp-queries",
        L"--ordered-predicate-snapshot-timestamp-queries",
        L"--compute-predicate-snapshot-timestamp-queries",
        L"--ordered-compute-predicate-snapshot-timestamp-queries",
        L"--not-equal-predicate-snapshot-timestamp-queries",
        L"--ordered-not-equal-predicate-snapshot-timestamp-queries",
        L"--compute-not-equal-predicate-snapshot-timestamp-queries",
        L"--ordered-compute-not-equal-predicate-snapshot-timestamp-queries"};
    for (const auto *Option : SnapshotOptions)
      PredicateSnapshots |= std::wcscmp(Argv[1], Option) == 0;
  }
  bool NotEqualSnapshot =
      PredicateSnapshots && std::wcsstr(Argv[1], L"not-equal") != nullptr;
  bool SameTypeCrossQueueTimestampQueries =
      Argc == 3 &&
      (std::wcscmp(Argv[1], L"--same-type-cross-queue-timestamp-queries") ==
           0 ||
       std::wcscmp(Argv[1],
                   L"--ordered-same-type-cross-queue-timestamp-queries") == 0 ||
       std::wcscmp(Argv[1],
                   L"--reference-same-type-cross-queue-timestamp-queries") ==
           0 ||
       std::wcscmp(
           Argv[1],
           L"--reference-ordered-same-type-cross-queue-timestamp-queries") ==
           0) &&
      (std::wcscmp(Argv[2], L"direct") == 0 ||
       std::wcscmp(Argv[2], L"compute") == 0 ||
       std::wcscmp(Argv[2], L"copy") == 0);
  bool CrossQueueTimestampQueries =
      SameTypeCrossQueueTimestampQueries ||
      Argc == 3 &&
          (std::wcscmp(Argv[1], L"--cross-queue-timestamp-queries") == 0 ||
           std::wcscmp(Argv[1], L"--ordered-cross-queue-timestamp-queries") ==
               0 ||
           std::wcscmp(Argv[1], L"--reference-cross-queue-timestamp-queries") ==
               0 ||
           std::wcscmp(Argv[1],
                       L"--reference-ordered-cross-queue-timestamp-queries") ==
               0) &&
          (std::wcscmp(Argv[2], L"direct") == 0 ||
           std::wcscmp(Argv[2], L"compute") == 0);
  bool ReferenceTimestampQueries =
      (CrossQueueTimestampQueries &&
       std::wcsstr(Argv[1], L"reference") != nullptr) ||
      Argc == 2 &&
          (std::wcscmp(Argv[1], L"--reference-timestamp-queries") == 0 ||
           std::wcscmp(Argv[1], L"--reference-compute-timestamp-queries") ==
               0 ||
           std::wcscmp(Argv[1], L"--reference-copy-timestamp-queries") == 0 ||
           std::wcscmp(Argv[1],
                       L"--reference-ordered-copy-timestamp-queries") == 0 ||
           std::wcscmp(Argv[1], L"--reference-ordered-timestamp-queries") ==
               0 ||
           std::wcscmp(Argv[1],
                       L"--reference-ordered-compute-timestamp-queries") == 0);
  bool TimestampQueries =
      CrossQueueTimestampQueries || PredicateSnapshots ||
      ReferenceTimestampQueries ||
      Argc == 2 &&
          (std::wcscmp(Argv[1], L"--timestamp-queries") == 0 ||
           std::wcscmp(Argv[1], L"--compute-timestamp-queries") == 0 ||
           std::wcscmp(Argv[1], L"--copy-timestamp-queries") == 0 ||
           std::wcscmp(Argv[1], L"--ordered-copy-timestamp-queries") == 0 ||
           std::wcscmp(Argv[1], L"--ordered-timestamp-queries") == 0 ||
           std::wcscmp(Argv[1], L"--ordered-compute-timestamp-queries") == 0);
  bool OrderedTimestampQueries =
      TimestampQueries && std::wcsstr(Argv[1], L"ordered") != nullptr;
  bool ComputeTimestampQueries =
      (CrossQueueTimestampQueries && std::wcscmp(Argv[2], L"compute") == 0) ||
      (TimestampQueries && std::wcsstr(Argv[1], L"compute") != nullptr);
  bool CopyTimestampQueries =
      (SameTypeCrossQueueTimestampQueries &&
       std::wcscmp(Argv[2], L"copy") == 0) ||
      (TimestampQueries && std::wcsstr(Argv[1], L"copy") != nullptr);
  bool QueryPredicate =
      Argc == 2 &&
      (std::wcscmp(Argv[1], L"--cross-queue-query-predicate") == 0 ||
       std::wcscmp(Argv[1], L"--ordered-cross-queue-query-predicate") == 0 ||
       std::wcscmp(Argv[1], L"--reference-cross-queue-query-predicate") == 0 ||
       std::wcscmp(Argv[1],
                   L"--reference-ordered-cross-queue-query-predicate") == 0);
  bool PipelineStatistics =
      QueryPredicate ||
      (Argc == 2 &&
       (std::wcscmp(Argv[1], L"--pipeline-statistics") == 0 ||
        std::wcscmp(Argv[1], L"--ordered-pipeline-statistics") == 0 ||
        std::wcscmp(Argv[1], L"--reference-pipeline-statistics") == 0 ||
        std::wcscmp(Argv[1], L"--reference-ordered-pipeline-statistics") == 0 ||
        std::wcscmp(Argv[1], L"--cross-queue-pipeline-statistics") == 0 ||
        std::wcscmp(Argv[1], L"--ordered-cross-queue-pipeline-statistics") ==
            0 ||
        std::wcscmp(Argv[1], L"--reference-cross-queue-pipeline-statistics") ==
            0 ||
        std::wcscmp(Argv[1],
                    L"--reference-ordered-cross-queue-pipeline-statistics") ==
            0));
  D3D12_QUERY_TYPE IntervalType = D3D12_QUERY_TYPE_PIPELINE_STATISTICS;
  if (Argc == 2) {
    for (const wchar_t *Prefix :
         {L"--", L"--ordered-", L"--reference-", L"--reference-ordered-",
          L"--cross-queue-", L"--ordered-cross-queue-",
          L"--reference-cross-queue-", L"--reference-ordered-cross-queue-"}) {
      for (bool Binary : {false, true}) {
        std::wstring Selector =
            std::wstring(Prefix) +
            (Binary ? L"binary-occlusion-queries" : L"occlusion-queries");
        if (Selector == Argv[1]) {
          PipelineStatistics = true;
          IntervalType = Binary ? D3D12_QUERY_TYPE_BINARY_OCCLUSION
                                : D3D12_QUERY_TYPE_OCCLUSION;
        }
      }
      if (std::wcsstr(Prefix, L"cross-queue-"))
        for (UINT Stream = 0; Stream < 4; ++Stream) {
          std::wstring Selector = std::wstring(Prefix) +
                                  L"stream-output-queries-" +
                                  std::to_wstring(Stream);
          if (Selector == Argv[1]) {
            PipelineStatistics = true;
            IntervalType = static_cast<D3D12_QUERY_TYPE>(
                D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0 + Stream);
          }
        }
    }
  }
  bool CrossQueueStatistics =
      PipelineStatistics && std::wcsstr(Argv[1], L"cross-queue") != nullptr;
  bool OrderedStatistics =
      PipelineStatistics && std::wcsstr(Argv[1], L"ordered") != nullptr;
  bool ReferenceStatistics =
      PipelineStatistics && std::wcsstr(Argv[1], L"reference") != nullptr;
  bool NonUniformReferenceRecordCounters =
      Argc >= 2 &&
      (std::wcscmp(Argv[1],
                   L"--reference-nonuniform-indexed-record-counters") == 0 ||
       std::wcscmp(Argv[1],
                   L"--reference-ordered-nonuniform-indexed-record-counters") ==
           0);
  bool IndexedRecordCounters =
      NonUniformReferenceRecordCounters ||
      (Argc >= 2 &&
       (std::wcscmp(Argv[1], L"--indexed-record-counters") == 0 ||
        std::wcscmp(Argv[1], L"--ordered-indexed-record-counters") == 0 ||
        std::wcscmp(Argv[1], L"--reference-indexed-record-counters") == 0 ||
        std::wcscmp(Argv[1], L"--reference-ordered-indexed-record-counters") ==
            0));
  bool RecordCounters =
      (IndexedRecordCounters && Argc == 4 &&
       (std::wcscmp(Argv[2], L"16") == 0 || std::wcscmp(Argv[2], L"32") == 0) &&
       (std::wcscmp(Argv[3], L"null") == 0 ||
        std::wcscmp(Argv[3], L"bounds") == 0)) ||
      ((Argc == 2 || (Argc == 3 && (std::wcscmp(Argv[2], L"32") == 0 ||
                                    std::wcscmp(Argv[2], L"2048") == 0))) &&
       ((IndexedRecordCounters &&
         (Argc == 2 || std::wcscmp(Argv[2], L"32") == 0)) ||
        std::wcscmp(Argv[1], L"--record-counters") == 0 ||
        std::wcscmp(Argv[1], L"--ordered-record-counters") == 0 ||
        std::wcscmp(Argv[1], L"--reference-record-counters") == 0 ||
        std::wcscmp(Argv[1], L"--reference-ordered-record-counters") == 0));
  UINT RecordStride = RecordCounters && Argc >= 3
                          ? (std::wcscmp(Argv[2], L"32") == 0     ? 32u
                             : std::wcscmp(Argv[2], L"2048") == 0 ? 2048u
                                                                  : 16u)
                          : 16u;
  RecordCounterWorkload RecordWorkload =
      !IndexedRecordCounters ? RecordCounterWorkload::Single
      : Argc == 4 && std::wcscmp(Argv[3], L"null") == 0
          ? RecordCounterWorkload::Null
      : Argc == 4 && std::wcscmp(Argv[3], L"bounds") == 0
          ? RecordCounterWorkload::Bounds
          : RecordCounterWorkload::Indexed;
  bool DXILRecordCounters = false;
  auto RecordQueueType = D3D12_COMMAND_LIST_TYPE_COMPUTE;
  if (Argc == 7) {
    for (auto Prefix : {L"", L"ordered-", L"reference-", L"reference-ordered-"})
      DXILRecordCounters |=
          std::wstring(L"--") + Prefix + L"dxil-record-counters" == Argv[1];
    if (DXILRecordCounters) {
      bool ValidQueue =
          !std::wcscmp(Argv[4], L"direct") || !std::wcscmp(Argv[4], L"compute");
      bool ValidStride =
          !std::wcscmp(Argv[5], L"16") || !std::wcscmp(Argv[5], L"32");
      bool ValidWorkload = false;
      for (auto Entry : {std::pair{L"single", RecordCounterWorkload::Single},
                         std::pair{L"indexed", RecordCounterWorkload::Indexed},
                         std::pair{L"null", RecordCounterWorkload::Null},
                         std::pair{L"bounds", RecordCounterWorkload::Bounds}})
        if (!std::wcscmp(Argv[6], Entry.first)) {
          RecordWorkload = Entry.second;
          ValidWorkload = true;
        }
      if (!ValidQueue || !ValidStride || !ValidWorkload) {
        report("Invalid DXIL record-counter queue, stride or workload",
               E_INVALIDARG);
        return 2;
      }
      RecordCounters = true;
      IndexedRecordCounters = RecordWorkload != RecordCounterWorkload::Single;
      RecordStride = !std::wcscmp(Argv[5], L"32") ? 32u : 16u;
      if (!std::wcscmp(Argv[4], L"direct"))
        RecordQueueType = D3D12_COMMAND_LIST_TYPE_DIRECT;
    }
  }
  bool OrderedRecordCounters =
      RecordCounters && std::wcsstr(Argv[1], L"ordered") != nullptr;
  bool ReferenceRecordCounters =
      RecordCounters && std::wcsstr(Argv[1], L"reference") != nullptr;
  bool StaticSamplerBudget =
      Argc == 3 &&
      (std::wcscmp(Argv[1], L"--static-sampler-budget") == 0 ||
       std::wcscmp(Argv[1], L"--reference-static-sampler-budget") == 0) &&
      (std::wcscmp(Argv[2], L"1.0") == 0 || std::wcscmp(Argv[2], L"1.1") == 0);
  bool ReferenceStaticSamplerBudget =
      StaticSamplerBudget && std::wcsstr(Argv[1], L"reference") != nullptr;
  bool ReferenceFences =
      Argc == 2 && std::wcscmp(Argv[1], L"--reference-fences") == 0;
  bool ReferenceSharedHeap =
      Argc == 2 && std::wcscmp(Argv[1], L"--reference-shared-heap") == 0;
  bool OwnedSharedHeap =
      Argc == 2 && std::wcscmp(Argv[1], L"--shared-heap-import") == 0;
  bool ReferenceSharedBuffer =
      ReferenceSharedHeap ||
      (Argc == 2 && std::wcscmp(Argv[1], L"--reference-shared-buffer") == 0);
  bool OwnedSharedBufferImport =
      OwnedSharedHeap || SharedQuotaAdmission ||
      (Argc == 2 && std::wcscmp(Argv[1], L"--shared-buffer-import") == 0);
  bool SharedBuffer =
      ReferenceSharedBuffer || OwnedSharedBufferImport ||
      (Argc == 2 && std::wcscmp(Argv[1], L"--shared-buffer-export") == 0);
  UINT SharedQuotaImportCount = 0;
  bool SharedTexture =
      (Argc == 3 || Argc == 4) &&
      (std::wcscmp(Argv[1], L"--shared-texture") == 0 ||
       std::wcscmp(Argv[1], L"--reference-shared-texture") == 0) &&
      (std::wcscmp(Argv[2], L"uint") == 0 ||
       std::wcscmp(Argv[2], L"rgba8") == 0 ||
       std::wcscmp(Argv[2], L"bc1") == 0) &&
      (Argc == 3 ||
       (std::wcscmp(Argv[3], L"1d") == 0 && std::wcscmp(Argv[2], L"bc1") != 0));
  bool ReferenceSharedTexture =
      SharedTexture && std::wcsstr(Argv[1], L"reference") != nullptr;
  bool SharedPlanarShape =
      Argc >= 3 && (std::wcscmp(Argv[2], L"nv12") == 0 ||
                    std::wcscmp(Argv[2], L"nv12-array") == 0 ||
                    std::wcscmp(Argv[2], L"p010") == 0 ||
                    std::wcscmp(Argv[2], L"p010-array") == 0 ||
                    std::wcscmp(Argv[2], L"p016") == 0 ||
                    std::wcscmp(Argv[2], L"p016-array") == 0);
  const wchar_t *SharedShape = Argc >= 3 ? sharedTextureShape(Argv[2]) : L"";
  bool SharedTypedShape = Argc >= 3 && SharedShape != Argv[2] &&
                          (std::wcscmp(SharedShape, L"mips") == 0 ||
                           std::wcscmp(SharedShape, L"array") == 0 ||
                           std::wcscmp(SharedShape, L"volume") == 0 ||
                           std::wcscmp(SharedShape, L"1d-array") == 0);
  if (SharedTypedShape && isSharedBCFormat(sharedTextureFormat(Argv[2])))
    SharedTypedShape = std::wcscmp(SharedShape, L"mips") == 0 ||
                       std::wcscmp(SharedShape, L"array") == 0;
  bool SharedTextureLayout =
      Argc == 3 &&
      (std::wcscmp(Argv[1], L"--shared-texture-layout") == 0 ||
       std::wcscmp(Argv[1], L"--reference-shared-texture-layout") == 0 ||
       (SharedPlanarShape &&
        std::wcscmp(Argv[1], L"--reference-shared-texture-source") == 0)) &&
      (std::wcscmp(Argv[2], L"mips") == 0 ||
       std::wcscmp(Argv[2], L"array") == 0 ||
       std::wcscmp(Argv[2], L"volume") == 0 ||
       std::wcscmp(Argv[2], L"1d-array") == 0 || SharedPlanarShape ||
       SharedTypedShape);
  bool ReferenceSharedTextureLayout =
      SharedTextureLayout && std::wcsstr(Argv[1], L"reference") != nullptr;
  bool SharedProcess =
      (Argc == 3 || Argc == 4) &&
      (std::wcscmp(Argv[1], L"--shared-texture-process") == 0 ||
       std::wcscmp(Argv[1], L"--reference-shared-texture-process") == 0 ||
       std::wcscmp(Argv[1], L"--shared-texture-to-reference") == 0 ||
       std::wcscmp(Argv[1], L"--reference-shared-texture-to-owned") == 0) &&
      (std::wcscmp(Argv[2], L"mips") == 0 ||
       std::wcscmp(Argv[2], L"array") == 0 ||
       std::wcscmp(Argv[2], L"volume") == 0 ||
       std::wcscmp(Argv[2], L"1d-array") == 0 ||
       std::wcscmp(Argv[2], L"uint") == 0 ||
       std::wcscmp(Argv[2], L"rgba8") == 0 ||
       std::wcscmp(Argv[2], L"bc1") == 0 ||
       std::wcscmp(Argv[2], L"uint-1d") == 0 ||
       std::wcscmp(Argv[2], L"rgba8-1d") == 0 || isSharedBindShape(Argv[2]) ||
       sharedLayoutVariant(Argv[2]) != D3D12_TEXTURE_LAYOUT_UNKNOWN ||
       SharedPlanarShape || SharedTypedShape);
  bool ReferenceSharedProcess =
      SharedProcess && std::wcsncmp(Argv[1], L"--reference-", 12) == 0;
  SharedTextureProcess TextureProcess;
  if (SharedProcess) {
    TextureProcess.Child = Argc == 4;
    TextureProcess.ReferenceConsumer =
        std::wcscmp(Argv[1], L"--reference-shared-texture-process") == 0 ||
        std::wcscmp(Argv[1], L"--shared-texture-to-reference") == 0;
    TextureProcess.Shape = Argv[2];
    if (TextureProcess.Child)
      TextureProcess.Name = Argv[3];
  }
  UINT SharedTextureSubresources = 1;
  if (SharedTextureLayout || SharedProcess) {
    if (std::wcscmp(SharedShape, L"mips") == 0 ||
        std::wcsstr(SharedShape, L"-mips"))
      SharedTextureSubresources *= 2;
    if (std::wcsstr(SharedShape, L"array"))
      SharedTextureSubresources *= 2;
    if (SharedPlanarShape || std::wcsncmp(SharedShape, L"d24s8-", 6) == 0 ||
        std::wcsncmp(SharedShape, L"d32s8-", 6) == 0)
      SharedTextureSubresources *= 2;
    if (SharedTypedShape)
      SharedTextureSubresources = std::wcsstr(SharedShape, L"array") ? 12 : 4;
  }
  bool ReferenceExplicitRemoval =
      Argc == 2 && std::wcscmp(Argv[1], L"--reference-explicit-removal") == 0;
  bool SharedFenceChild =
      Argc == 3 &&
      (std::wcscmp(Argv[1], L"--shared-fence-child") == 0 ||
       std::wcscmp(Argv[1], L"--reference-shared-fence-child") == 0);
  bool SharedFenceProcess =
      Argc == 3 &&
      (std::wcscmp(Argv[1], L"--shared-fence-process") == 0 ||
       std::wcscmp(Argv[1], L"--reference-shared-fence-process") == 0 ||
       std::wcscmp(Argv[1], L"--shared-fence-to-reference") == 0 ||
       std::wcscmp(Argv[1], L"--reference-shared-fence-to-owned") == 0) &&
      (std::wcscmp(Argv[2], L"shared") == 0 ||
       std::wcscmp(Argv[2], L"cross-adapter") == 0);
  bool ReferenceSharedFence = (SharedFenceChild || SharedFenceProcess) &&
                              std::wcsncmp(Argv[1], L"--reference-", 12) == 0;
  bool ReferenceFenceChild =
      SharedFenceProcess &&
      (std::wcscmp(Argv[1], L"--reference-shared-fence-process") == 0 ||
       std::wcscmp(Argv[1], L"--shared-fence-to-reference") == 0);
  bool ExplicitRemoval =
      ReferenceExplicitRemoval ||
      (Argc == 2 && std::wcscmp(Argv[1], L"--explicit-removal") == 0);
  bool StaticSamplerMismatch =
      Argc == 4 &&
      (std::wcscmp(Argv[1], L"--static-sampler-mismatch") == 0 ||
       std::wcscmp(Argv[1], L"--reference-static-sampler-mismatch") == 0) &&
      (std::wcscmp(Argv[2], L"regular") == 0 ||
       std::wcscmp(Argv[2], L"comparison") == 0) &&
      (std::wcscmp(Argv[3], L"1.0") == 0 || std::wcscmp(Argv[3], L"1.1") == 0);
  bool ReferenceComputeRootValidation =
      (StaticSamplerMismatch &&
       std::wcsstr(Argv[1], L"reference") != nullptr) ||
      (Argc == 2 &&
       std::wcscmp(Argv[1], L"--reference-compute-root-validation") == 0);
  bool ComputeRootValidation =
      StaticSamplerMismatch || ReferenceComputeRootValidation ||
      (Argc == 2 && std::wcscmp(Argv[1], L"--compute-root-validation") == 0);
  bool ReferenceTypedUAVClear =
      Argc == 6 && std::wcscmp(Argv[1], L"--reference-typed-uav-clear") == 0;
  bool TypedUAVClear =
      ReferenceTypedUAVClear ||
      (Argc == 6 && std::wcscmp(Argv[1], L"--typed-uav-clear") == 0);
  const TypedFormatInfo *ClearType = nullptr;
  if (TypedUAVClear)
    for (const auto &Type : TypedImageFormats)
      if (std::wcscmp(Argv[4], Type.Name) == 0)
        ClearType = &Type;
  TypedUAVClear =
      TypedUAVClear && ClearType &&
      (std::wcscmp(Argv[2], L"direct") == 0 ||
       std::wcscmp(Argv[2], L"compute") == 0) &&
      (std::wcscmp(Argv[3], L"uint") == 0 ||
       (std::wcscmp(Argv[3], L"float") == 0 && ClearType->Floating)) &&
      (std::wcscmp(Argv[5], L"1d") == 0 ||
       std::wcscmp(Argv[5], L"1d-array") == 0 ||
       std::wcscmp(Argv[5], L"2d") == 0 ||
       std::wcscmp(Argv[5], L"2d-array") == 0 ||
       std::wcscmp(Argv[5], L"3d") == 0 ||
       std::wcscmp(Argv[5], L"buffer") == 0);
  bool StructuredUAVClear =
      Argc == 4 &&
      (std::wcscmp(Argv[1], L"--structured-uav-clear") == 0 ||
       std::wcscmp(Argv[1], L"--reference-structured-uav-clear") == 0 ||
       std::wcscmp(Argv[1], L"--ordered-structured-uav-clear") == 0 ||
       std::wcscmp(Argv[1], L"--reference-ordered-structured-uav-clear") ==
           0) &&
      (std::wcscmp(Argv[2], L"direct") == 0 ||
       std::wcscmp(Argv[2], L"compute") == 0) &&
      (std::wcscmp(Argv[3], L"4") == 0 || std::wcscmp(Argv[3], L"12") == 0 ||
       std::wcscmp(Argv[3], L"16") == 0 || std::wcscmp(Argv[3], L"32") == 0 ||
       std::wcscmp(Argv[3], L"2048") == 0);
  UINT ClearStride = StructuredUAVClear
                         ? static_cast<UINT>(std::wcstoul(Argv[3], nullptr, 10))
                         : 0;
  bool OrderedUAVClear =
      StructuredUAVClear && std::wcsstr(Argv[1], L"ordered") != nullptr;
  bool ReferenceUAVClear = (Argc == 4 || Argc == 5) &&
                           std::wcscmp(Argv[1], L"--reference-uav-clear") == 0;
  bool UAVClear =
      (ReferenceUAVClear || ((Argc == 4 || Argc == 5) &&
                             std::wcscmp(Argv[1], L"--uav-clear") == 0)) &&
      (std::wcscmp(Argv[2], L"direct") == 0 ||
       std::wcscmp(Argv[2], L"compute") == 0) &&
      (std::wcscmp(Argv[3], L"float") == 0 ||
       std::wcscmp(Argv[3], L"uint") == 0 ||
       std::wcscmp(Argv[3], L"raw") == 0 ||
       std::wcscmp(Argv[3], L"raw-rect") == 0 ||
       std::wcscmp(Argv[3], L"raw-load") == 0) &&
      (Argc == 4 || ((std::wcscmp(Argv[3], L"float") == 0 ||
                      std::wcscmp(Argv[3], L"uint") == 0) &&
                     (std::wcscmp(Argv[4], L"1d") == 0 ||
                      std::wcscmp(Argv[4], L"1d-array") == 0 ||
                      std::wcscmp(Argv[4], L"2d") == 0 ||
                      std::wcscmp(Argv[4], L"3d") == 0)));
  UAVClear |= TypedUAVClear || StructuredUAVClear;
  ReferenceUAVClear |=
      (ReferenceTypedUAVClear && TypedUAVClear) ||
      (StructuredUAVClear && std::wcsstr(Argv[1], L"reference") != nullptr);
  bool RawLoadClear = UAVClear && std::wcscmp(Argv[3], L"raw-load") == 0;
  bool Reference =
      ReferenceDuplicates || ReferenceUAVHistory || ReferenceBufferAtomics ||
      ReferenceRootPromises || ReferenceStaticSamplerBudget ||
      ReferenceResidency || ReferencePlanar || ReferenceRecordCounters ||
      ReferenceStatistics || ReferenceImmediateWrites ||
      ReferenceAtomicCopies || ReferenceIndirectConstants ||
      ReferenceTimestampQueries || ReferenceViews || ReferenceTables ||
      ReferenceConstants || ReferenceCBV || ReferenceIndirect ||
      ReferencePredication || ReferenceBufferCommands ||
      ReferencePlacedBuffers || ReferenceFootprints || ReferenceTextureViews ||
      ReferenceFences || ReferenceExplicitRemoval || ReferenceSharedFence ||
      ReferenceComputeRootValidation || ReferenceSharedBuffer ||
      ReferenceSharedTexture || ReferenceSharedTextureLayout ||
      ReferenceSharedProcess || ReferenceFormatSupport || ReferenceGather ||
      ReferenceVideoDepth || ReferenceRangeFlags || ReferenceStructuredAppend ||
      ReferenceGraphicsFormats || ReferenceFirstTriangle ||
      ReferenceGraphicsPipeline || ReferenceGraphicsCorpus ||
      (ReferenceUAVClear && UAVClear) ||
      (Argc == 2 && std::wcscmp(Argv[1], L"--reference") == 0);
  bool OrderedBufferCommands =
      OrderedViews || OrderedTables || OrderedConstants || OrderedCBV ||
      OrderedIndirect || OrderedPredication ||
      (Argc == 2 && std::wcscmp(Argv[1], L"--ordered-buffer-commands") == 0);
  bool Fences =
      ReferenceFences || (Argc == 2 && std::wcscmp(Argv[1], L"--fences") == 0);
  bool DXILBufferCommands =
      DXILViews || DXILTables || DXILConstants || DXILCBV || DXILIndirect ||
      DXILPredication ||
      (Argc == 3 && std::wcscmp(Argv[1], L"--dxil-buffer-commands") == 0);
  bool BufferCommands =
      Inline || CBV || Indirect || Predication || DXILBufferCommands ||
      OrderedBufferCommands || ReferenceBufferCommands ||
      (Argc == 2 && std::wcscmp(Argv[1], L"--buffer-commands") == 0);
  bool DXILCommands =
      Argc == 3 && std::wcscmp(Argv[1], L"--dxil-commands") == 0;
  bool Commands = Coexist || DXILCommands || BufferCommands ||
                  (Argc == 2 && std::wcscmp(Argv[1], L"--commands") == 0);
  bool ExpectShaderRejection =
      Argc == 2 && std::wcscmp(Argv[1], L"--expect-shader-rejection") == 0;
  if (Argc != 1 && !Reference && !ExpectShaderRejection && !Commands &&
      !Fences && !ExplicitRemoval && !SharedFenceChild && !SharedFenceProcess &&
      !PlacedBuffers && !Footprints && !TextureViews && !TimestampQueries &&
      !ImmediateWrites && !AtomicCopies && !IndirectConstants &&
      !PipelineStatistics && !RecordCounters && !RootPromises &&
      !ComputeRootValidation && !StaticSamplerBudget && !ReservedResource &&
      !RejectMSAA && !RejectPlanar && !Planar && !BudgetedResidency &&
      !SharedBuffer && !SharedTexture && !SharedTextureLayout &&
      !SharedProcess && !UAVClear && !BufferAtomics && !UAVHistory &&
      !MemoryAdmission && !ServiceCompilerAdmission &&
      !ServiceDispatchAdmission && !RejectMemoryBudget &&
      !DuplicateSubmissions && !SubmissionAdmission && !FormatSupport &&
      !Gather && !VideoDepth && !RangeFlags && !StructuredAppend &&
      !GraphicsFormats && !FirstTriangle && !GraphicsPipeline &&
      !GraphicsCorpus) {
    std::fprintf(
        stderr,
        "Usage: warp-prototype-harness "
        "[--reference|--expect-shader-rejection|--commands|"
        "--[reference-]graphics-format-support|"
        "--[reference-]graphics-first-triangle {VS PS IDSVS IDSPS|"
        "SOURCE legacy}|"
        "--[reference-]graphics-pipeline {topologies|linkage} PREFIX|"
        "--[reference-]graphics-corpus PREFIX|"
        "--[reference-]duplicate-submissions|--submission-admission|"
        "--[reference-]format-support|--[reference-]gather|"
        "--[reference-]video-depth-formats|--[reference-]range-flags|"
        "--[reference-]structured-append-consume|"
        "--buffer-commands|--dxil-commands FILE|"
        "--dxil-buffer-commands FILE|--[reference-]fences|"
        "--[reference-]explicit-removal|"
        "--[reference-]shared-fence-process {shared,cross-adapter}|"
        "--shared-fence-to-reference {shared,cross-adapter}|"
        "--reference-shared-fence-to-owned {shared,cross-adapter}|"
        "--[reference-][ordered-][compute-]buffer-atomics FILE "
        "{raw-structured,typed} "
        "[legacy]|"
        "--[reference-][ordered-]uav-alias-history FILE "
        "{direct,compute} {direct,compute} {resource,global} {named,global} "
        "[legacy]|"
        "--[reference-][ordered-]texture-uav-history FILE "
        "{direct,compute} {direct,compute} {resource,global} [legacy]|"
        "--[reference-][ordered-]texture-uav-alias-history FILE "
        "{direct,compute} {direct,compute} {resource,global} {named,global} "
        "[legacy]|"
        "--[reference-][ordered-]dxil-record-counters APPEND CONSUME "
        "{direct,compute} {16,32} {single,indexed,null,bounds}|"
        "--[reference-]static-sampler-budget 1.0|1.1|"
        "--reject-reserved-{buffer,texture}|"
        "--reject-msaa-texture|"
        "--[reference-]planar-{nv12,p010,p016}[-array]|"
        "--reject-planar-formats|"
        "--[reference-]copy-handoff-planar-{nv12,p010,p016}-array|"
        "--[reference-][ordered-]planar-state-history "
        "{nv12,p010,p016} {scalar,array} {direct,compute} {ordinary,split}|"
        "--[reference-]budgeted-residency|"
        "--memory-admission|"
        "--service-compiler-admission|--service-dispatch-admission|"
        "--reject-memory-budget VALUE|"
        "--shared-buffer-export|--shared-buffer-import|"
        "--shared-quota-admission|--reference-shared-"
        "buffer|--shared-heap-import|--reference-shared-heap|"
        "--[reference-]shared-texture {uint,rgba8,bc1} [1d]|"
        "--[reference-]shared-texture-layout "
        "{mips,array,volume,1d-array,nv12[-array],p010[-array],p016[-array]}|"
        "--reference-shared-texture-source "
        "{nv12[-array],p010[-array],p016[-array]}|"
        "--[reference-]shared-texture-process "
        "{mips,array,volume,1d-array,uint,rgba8,bc1,uint-1d,rgba8-1d,"
        "nv12[-array],p010[-array],p016[-array]}|"
        "--reference-shared-texture-process "
        "{rgba8-rt,r8-rt,d32-ds,d16-ds,d24s8-ds,d32s8-ds}[-mips][-array]|"
        "--reference-shared-texture-process "
        "{rgba8-xadapter,rgba8-64kb-undefined,rgba8-64kb-standard}|"
        "--shared-texture-to-reference SHAPE|"
        "--reference-shared-texture-to-owned SHAPE|"
        "--[reference-]placed-buffers|"
        "--[reference-]cross-queue-placed-buffers [compute]|"
        "--[reference-]placed-residency|"
        "--[reference-]compute-root-validation|"
        "--[reference-]static-sampler-mismatch "
        "{regular,comparison} {1.0,1.1}|"
        "--[reference-]uav-clear "
        "{direct,compute} {float,uint,raw,raw-rect,raw-load} "
        "[1d,1d-array,2d,3d]|"
        "--[reference-]typed-uav-clear {direct,compute} {float,uint} "
        "format {buffer,1d,1d-array,2d,2d-array,3d}|"
        "--[reference-][ordered-]structured-uav-clear "
        "{direct,compute} {4,12,16,32,2048}|"
        "--[reference-][ordered-]cross-queue-timestamp-queries "
        "direct|compute|"
        "--[reference-][ordered-]same-type-cross-queue-timestamp-queries "
        "direct|compute|copy|"
        "--[reference-][ordered-]pipeline-statistics|"
        "--[reference-][ordered-]cross-queue-pipeline-statistics|"
        "--[reference-][ordered-]cross-queue-query-predicate|"
        "--[reference-][ordered-]record-counters "
        "[32|2048]|"
        "--[reference-][ordered-]indexed-record-counters [32]|"
        "--[reference-][ordered-]indexed-record-counters {16|32} {null|bounds}|"
        "--reference-[ordered-]nonuniform-indexed-record-counters [32]|"
        "--[reference-][ordered-]wide-texture-views FILE|"
        "--[reference-][ordered-]full-wide-texture-views FILE|"
        "--[reference-][ordered-][static-]comparison-sampler-views FILE "
        "[never|less|equal|less-equal|greater|not-equal|greater-equal|always]|"
        "--[reference-][ordered-]split-texture-views FILE|"
        "--[reference-][ordered-]cross-list-split-texture-views FILE|"
        "--[reference-][ordered-]batch-split-texture-views FILE [compute]|"
        "--[reference-][ordered-]state-history-texture-copies "
        "direct|compute|copy volume|array ordinary|simultaneous|split|"
        "--[reference-][ordered-]texture-atomics FILE uint|sint "
        "[1d|1d-array|2d-array|3d]|"
        "--timestamp-queries|--compute-timestamp-queries|"
        "--ordered-timestamp-queries|"
        "--ordered-compute-timestamp-queries|"
        "--reference-timestamp-queries|"
        "--reference-compute-timestamp-queries|"
        "--reference-ordered-timestamp-queries|"
        "--reference-ordered-compute-timestamp-queries|"
        "--[reference-][ordered-]copy-timestamp-queries|"
        "--[ordered-][compute-][not-equal-]"
        "predicate-snapshot-timestamp-queries|"
        "--[reference-][ordered-]immediate-writes "
        "direct|bundle|compute|copy|"
        "--[reference-][ordered-]atomic-copies direct|compute|copy|"
        "--[reference-][ordered-]indirect-constants FILE|"
        "--[reference-][ordered-]root-promises FILE "
        "root|table[-alias]|finite-*|unbounded[-*] "
        "POLICY|"
        "--ordered-buffer-commands|"
        "--reference-buffer-commands|"
        "--indirect-commands|--reference-indirect-commands|"
        "--ordered-indirect-commands|"
        "--dxil-indirect-commands FILE|"
        "--predicate-commands|--reference-predicate-commands|"
        "--ordered-predicate-commands|"
        "--dxil-predicate-commands FILE|"
        "--predicate-indirect-commands|"
        "--reference-predicate-indirect-commands|"
        "--ordered-predicate-indirect-commands|"
        "--dxil-predicate-indirect-commands FILE|"
        "--cbv-commands|--reference-cbv-commands|"
        "--ordered-cbv-commands|--dxil-cbv-commands FILE|"
        "--constant-commands|--reference-constant-commands|"
        "--ordered-constant-commands|"
        "--dxil-constant-commands FILE|"
        "--visibility-commands|--reference-visibility-commands|"
        "--ordered-visibility-commands|"
        "--dxil-visibility-commands FILE|"
        "--table-commands|--reference-table-commands|"
        "--ordered-table-commands|--dxil-table-commands FILE|"
        "--view-commands|--reference-view-commands|"
        "--ordered-view-commands|--dxil-view-commands FILE|"
        "--structured-view-commands|"
        "--reference-structured-view-commands|"
        "--ordered-structured-view-commands|"
        "--dxil-structured-view-commands FILE|"
        "--array-commands|--reference-array-commands|"
        "--ordered-array-commands|--dxil-array-commands FILE|"
        "--structured-array-commands|"
        "--reference-structured-array-commands|"
        "--ordered-structured-array-commands|"
        "--dxil-structured-array-commands FILE|"
        "--typed-{uint,sint,float}-commands|"
        "--reference-typed-{uint,sint,float}-commands|"
        "--ordered-typed-{uint,sint,float}-commands|"
        "--dxil-typed-{uint,sint,float}-commands FILE|"
        "--placed-buffers|--reference-placed-buffers|"
        "--footprint-copies|--reference-footprint-copies|"
        "--ordered-footprint-copies|"
        "--reference-ordered-footprint-copies|"
        "--texture-copies|--ordered-texture-copies|"
        "--reference-texture-copies|"
        "--reference-ordered-texture-copies|"
        "--texture-array-copies|--ordered-texture-array-copies|"
        "--reference-texture-array-copies|"
        "--reference-ordered-texture-array-copies|"
        "--small-placed-texture-copies|--reference-small-placed-texture-copies|"
        "--mixed-placed-texture-copies|--reference-mixed-placed-texture-copies|"
        "--predicated-texture-copies|--reference-predicated-texture-copies|"
        "--texture-views FILE|--ordered-texture-views FILE|"
        "--reference-texture-views FILE|"
        "--reference-ordered-texture-views FILE|"
        "--[reference-][ordered-]single-layer-texture-views FILE|"
        "--[reference-][ordered-]sampler-views FILE|"
        "--[reference-][ordered-]static-sampler-views FILE|"
        "--[reference-][ordered-]texture-uav-views FILE|"
        "--[reference-][ordered-]volume-texture-uav-views FILE|"
        "--coexist DXCOMPILER_DLL VULKAN_ICD_DLL]\n");
    return 1;
  }
  std::vector<unsigned char> DXILBytes;
  D3D12_SHADER_BYTECODE DXIL{};
  std::vector<unsigned char> RecordConsumeBytes;
  D3D12_SHADER_BYTECODE RecordDXIL[2]{};
  std::vector<unsigned char> GraphicsBytes[4];
  D3D12_SHADER_BYTECODE GraphicsShaders[4]{};
  if (FirstTriangle) {
    if (Argc == 4) {
      if (FAILED(compileGraphicsFirstTriangleDXBC(Argv[2], GraphicsBytes,
                                                  GraphicsShaders)))
        return 1;
    } else {
      for (unsigned I = 0; I < 4; ++I)
        if (FAILED(readOriginalShader(Argv[2 + I], GraphicsBytes[I],
                                      GraphicsShaders[I])))
          return 1;
    }
  }
#ifdef FEME_WARP_COEXIST
  if (Coexist) {
    if (FAILED(Coexistence.initialize(Argv[2], Argv[3])))
      return 1;
    DXIL = {Coexistence.Shader->GetBufferPointer(),
            Coexistence.Shader->GetBufferSize()};
  }
#endif
  if (DXILCommands || DXILBufferCommands || TextureViews || IndirectConstants ||
      RootPromises || BufferAtomics || UAVHistory || DXILRecordCounters) {
    if (FAILED(readOriginalShader(Argv[2], DXILBytes, DXIL)))
      return 1;
    if (DXILRecordCounters) {
      RecordDXIL[0] = DXIL;
      if (FAILED(
              readOriginalShader(Argv[3], RecordConsumeBytes, RecordDXIL[1])))
        return 1;
    }
  }
  wchar_t Path[32768];
  DWORD Length = Reference ? GetSystemDirectoryW(Path, ARRAYSIZE(Path))
                           : GetModuleFileNameW(nullptr, Path, ARRAYSIZE(Path));
  if (!Length || Length >= ARRAYSIZE(Path)) {
    report("Module directory",
           HRESULT_FROM_WIN32(Length ? ERROR_INSUFFICIENT_BUFFER
                                     : GetLastError()));
    return 1;
  }
  std::wstring ModulePath(Path, Length);
  if (!Reference)
    ModulePath.resize(ModulePath.find_last_of(L'\\'));
  ModulePath += L"\\d3d10warp.dll";
  // W8 F3: FEME_WARP_REFERENCE_MODULE names another stock WARP for the
  // reference twins, such as the preview package's d3d10warp.dll.
  if (Reference) {
    DWORD OverrideLength = GetEnvironmentVariableW(
        L"FEME_WARP_REFERENCE_MODULE", Path, ARRAYSIZE(Path));
    if (OverrideLength >= ARRAYSIZE(Path)) {
      report("FEME_WARP_REFERENCE_MODULE",
             HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER));
      return 1;
    }
    if (OverrideLength)
      ModulePath.assign(Path, OverrideLength);
  }
  HMODULE Module = LoadLibraryExW(ModulePath.c_str(), nullptr,
                                  LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
                                      LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!Module) {
    report("LoadLibraryExW", HRESULT_FROM_WIN32(GetLastError()));
    return 1;
  }
  std::wprintf(L"Selected module: %ls\n", ModulePath.c_str());
  ComPtr<IDXGIFactory4> Factory;
  ComPtr<IDXGIAdapter1> Adapter;
  ComPtr<ID3D12Device> Device;
  HRESULT Result = report("CreateDXGIFactory2",
                          CreateDXGIFactory2(0, IID_PPV_ARGS(&Factory)));
  if (SUCCEEDED(Result))
    Result = report("EnumWarpAdapter",
                    Factory->EnumWarpAdapter(IID_PPV_ARGS(&Adapter)));
  DXGI_ADAPTER_DESC1 Desc{};
  if (SUCCEEDED(Result))
    Result = report("GetDesc1", Adapter->GetDesc1(&Desc));
  if (SUCCEEDED(Result) &&
      (Desc.VendorId != 0x1414 || Desc.DeviceId != 0x008c ||
       !(Desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)))
    Result = report("WARP identity mismatch", E_FAIL);
  if (SUCCEEDED(Result))
    std::printf(
        "WARP vendor=0x%04x device=0x%04x software=%u LUID=%08lx:%08lx\n",
        Desc.VendorId, Desc.DeviceId,
        (Desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0,
        static_cast<unsigned long>(Desc.AdapterLuid.HighPart),
        static_cast<unsigned long>(Desc.AdapterLuid.LowPart));
  HRESULT DeviceResult = E_FAIL;
  if (SUCCEEDED(Result)) {
    DeviceResult = D3D12CreateDevice(Adapter.Get(), D3D_FEATURE_LEVEL_11_0,
                                     IID_PPV_ARGS(&Device));
    Result = report("D3D12CreateDevice(11_0)", DeviceResult);
  }
  bool ValidRejection = ExpectShaderRejection &&
                        DeviceResult == DXGI_ERROR_DEVICE_REMOVED && !Device;
  if (RejectMemoryBudget) {
    bool Refused = DeviceResult == E_INVALIDARG && !Device &&
                   GetModuleHandleW(L"d3d10warp.dll") == Module &&
                   !GetModuleHandleW(L"feme_warp_reference.dll") &&
                   checkExports(Module, WarpExports) == S_OK;
    return report("Invalid memory budget refused before device admission",
                  Refused ? S_OK : E_FAIL) == S_OK
               ? 0
               : 1;
  }
  if (GetModuleHandleW(L"d3d10warp.dll") != Module) {
    Result = report("Selected module mismatch", E_FAIL);
    ValidRejection = false;
  }
  if (!Reference && GetModuleHandleW(L"feme_warp_reference.dll")) {
    Result = report("Unexpected reference WARP dependency", E_FAIL);
    ValidRejection = false;
  }
  if (!Reference && SUCCEEDED(Result)) {
    Result = checkExports(Module, WarpExports);
    HMODULE Compiler = GetModuleHandleW(CompilerModuleName);
    if (Compiler && SUCCEEDED(Result))
      Result = checkExports(Compiler, CompilerExports);
    else if (!ExpectShaderRejection && SUCCEEDED(Result))
      Result = report("Missing owned compiler exports", E_FAIL);
#ifdef FEME_BOOTSTRAP_WARP_COMPILER_SERVICE
    if (GetModuleHandleW(L"feme_warp_compiler.dll") && SUCCEEDED(Result))
      Result = report("Unexpected in-process compiler dependency", E_FAIL);
#endif
  }
  if (SubmissionAdmission) {
    if (SUCCEEDED(Result))
      Result = exerciseSubmissionAdmission(Device.Get());
    return FAILED(Result) ? 1 : 0;
  }
  if (GraphicsFormats) {
    if (SUCCEEDED(Result))
      Result = exerciseGraphicsFormatSupport(Device.Get());
    return FAILED(Result) ? 1 : 0;
  }
  if (FirstTriangle) {
    if (SUCCEEDED(Result))
      Result = exerciseGraphicsFirstTriangle(Device.Get(), GraphicsShaders);
    return FAILED(Result) ? 1 : 0;
  }
  if (GraphicsPipeline) {
    if (SUCCEEDED(Result))
      Result = exerciseGraphicsPipeline(Device.Get(), Argv[2], Argv[3]);
    return FAILED(Result) ? 1 : 0;
  }
  if (GraphicsCorpus) {
    if (SUCCEEDED(Result))
      Result = exerciseGraphicsPipeline(Device.Get(), L"corpus", Argv[2]);
    return FAILED(Result) ? 1 : 0;
  }
  if (FormatSupport) {
    if (SUCCEEDED(Result))
      Result = exerciseFormatSupport(Device.Get());
    return FAILED(Result) ? 1 : 0;
  }
  if (Gather) {
    if (SUCCEEDED(Result))
      Result = exerciseGather(Device.Get());
    return FAILED(Result) ? 1 : 0;
  }
  if (VideoDepth) {
    if (SUCCEEDED(Result))
      Result = exerciseVideoDepthViews(Device.Get());
    return FAILED(Result) ? 1 : 0;
  }
  if (RangeFlags) {
    if (SUCCEEDED(Result))
      Result = exerciseRangeFlags(Device.Get());
    return FAILED(Result) ? 1 : 0;
  }
  if (StructuredAppend) {
    if (SUCCEEDED(Result))
      Result = exerciseStructuredAppendConsume(Device.Get());
    if (SUCCEEDED(Result))
      Result = exerciseUnalignedStructuredRoots(Device.Get());
    if (SUCCEEDED(Result))
      Result = exerciseTypedOverStructuredView(Device.Get());
    if (SUCCEEDED(Result))
      Result = exerciseTypedUAVComponentMismatch(Device.Get());
    return FAILED(Result) ? 1 : 0;
  }
  if (MemoryAdmission) {
    if (SUCCEEDED(Result))
      Result = exerciseMemoryAdmission(Device.Get(), Adapter.Get());
    return FAILED(Result) ? 1 : 0;
  }
#ifdef FEME_BOOTSTRAP_WARP_COMPILER_SERVICE
  if (ServiceCompilerAdmission) {
    if (SUCCEEDED(Result))
      Result = exerciseServiceCompilerAdmission(Device.Get());
    return FAILED(Result) ? 1 : 0;
  }
  if (ServiceDispatchAdmission) {
    if (SUCCEEDED(Result))
      Result = exerciseServiceDispatchAdmission(Device.Get());
    return FAILED(Result) ? 1 : 0;
  }
#endif
  if (SUCCEEDED(Result))
    Result = exerciseBuffer(Device.Get(),
                            BudgetedResidency ? Adapter.Get() : nullptr);
  if (SUCCEEDED(Result) && PlacedBuffers)
    Result = exercisePlacedBuffers(Device.Get(), CrossQueuePlacedBuffers,
                                   PlacedResidency, InitiallyNonresident,
                                   ComputePlacedProducer);
  if (SUCCEEDED(Result) && ReservedResource)
    Result = exerciseReservedResourceRejection(Device.Get(), ReservedTexture);
  if (SUCCEEDED(Result) && RejectMSAA)
    Result = exerciseMultisampleTextureRejection(Device.Get());
  if (SUCCEEDED(Result) && RejectPlanar)
    Result = exerciseUnsupportedPlanarFormats(Device.Get());
  if (SUCCEEDED(Result) && Planar)
    Result = exercisePlanarTexture(Device.Get(), PlanarFormat, PlacedPlanar,
                                   ReferencePlanar, PlanarCopyHandoff,
                                   PlanarStateHistory, OrderedPlanar,
                                   SplitPlanar, PlanarQueueType);
  if (SUCCEEDED(Result) && Footprints)
    Result = exerciseFootprintCopies(
        Device.Get(), OrderedFootprints, TextureCopies, ArrayTexture,
        BCCopies ? BCFormat : DXGI_FORMAT_R8G8B8A8_UINT, BCStorage,
        SmallPlacedTextures, CopyStateMode, CopyQueueType, MixedPlacedTextures,
        PredicatedTextureCopies);
  if (SUCCEEDED(Result) && Fences)
    Result = exerciseFences(Device.Get());
  if (SUCCEEDED(Result) && Fences)
    Result = exerciseCrossQueueFenceProgress(Device.Get());
  if (SUCCEEDED(Result) && DuplicateSubmissions)
    Result = exerciseDuplicateSubmissions(Device.Get());
  if (SUCCEEDED(Result) && SharedBuffer)
    Result = exerciseSharedBuffer(
        Device.Get(), ReferenceSharedBuffer || OwnedSharedBufferImport,
        ReferenceSharedHeap || OwnedSharedHeap, SharedQuotaAdmission,
        SharedQuotaImportCount);
  if (SUCCEEDED(Result) && SharedTexture)
    Result = exerciseSharedTexture(
        Device.Get(),
        std::wcscmp(Argv[2], L"uint") == 0  ? DXGI_FORMAT_R32_UINT
        : std::wcscmp(Argv[2], L"bc1") == 0 ? DXGI_FORMAT_BC1_UNORM
                                            : DXGI_FORMAT_R8G8B8A8_UNORM,
        Argc == 4);
  if (SUCCEEDED(Result) && SharedTextureLayout)
    Result = exerciseSharedTextureLayout(
        Device.Get(), Argv[2],
        std::wcscmp(Argv[1], L"--reference-shared-texture-source") == 0);
  if (SUCCEEDED(Result) && SharedProcess) {
    bool Layout = std::wcscmp(Argv[2], L"mips") == 0 ||
                  std::wcscmp(Argv[2], L"array") == 0 ||
                  std::wcscmp(Argv[2], L"volume") == 0 ||
                  std::wcscmp(Argv[2], L"1d-array") == 0 || SharedPlanarShape ||
                  SharedTypedShape ||
                  sharedLayoutVariant(Argv[2]) != D3D12_TEXTURE_LAYOUT_UNKNOWN;
    DXGI_FORMAT Format = sharedTextureFormat(Argv[2]);
    bool BindShape = isSharedBindShape(Argv[2]);
    Result = exerciseSharedTexture(Device.Get(), Format,
                                   std::wcsstr(Argv[2], L"1d") != nullptr,
                                   Layout || BindShape ? Argv[2] : nullptr,
                                   &TextureProcess, false, BindShape);
  }
  if (SUCCEEDED(Result) && ExplicitRemoval)
    Result = exerciseExplicitDeviceRemoval(Device.Get(), Reference);
  if (SUCCEEDED(Result) && SharedFenceChild)
    Result = exerciseSharedFenceChild(
        Device.Get(), reinterpret_cast<HANDLE>(static_cast<UINT_PTR>(
                          std::wcstoull(Argv[2], nullptr, 10))));
  if (SUCCEEDED(Result) && SharedFenceProcess)
    Result = exerciseSharedFenceProcess(
        Device.Get(), std::wcscmp(Argv[2], L"cross-adapter") == 0,
        ReferenceFenceChild);
  if (SUCCEEDED(Result) && ComputeRootValidation)
    Result = exerciseComputeRootValidation(
        Device.Get(), Reference,
        StaticSamplerMismatch
            ? (std::wcscmp(Argv[2], L"comparison") == 0 ? 2u : 1u)
            : 0u,
        StaticSamplerMismatch && std::wcscmp(Argv[3], L"1.0") == 0);
  if (SUCCEEDED(Result) && UAVClear) {
    RawClearCheck Check = std::wcscmp(Argv[3], L"raw-rect") == 0
                              ? RawClearCheck::Rectangles
                          : RawLoadClear ? RawClearCheck::VectorLoads
                                         : RawClearCheck::Whole;
    bool Raw =
        Check != RawClearCheck::Whole || std::wcscmp(Argv[3], L"raw") == 0;
    DXGI_FORMAT Format = StructuredUAVClear ? DXGI_FORMAT_UNKNOWN
                         : TypedUAVClear    ? ClearType->Format
                         : Raw              ? DXGI_FORMAT_R32_TYPELESS
                         : std::wcscmp(Argv[3], L"uint") == 0
                             ? DXGI_FORMAT_R32_UINT
                             : DXGI_FORMAT_R32_FLOAT;
    D3D12_UAV_DIMENSION Dimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
    if (StructuredUAVClear)
      Dimension = D3D12_UAV_DIMENSION_BUFFER;
    if (Argc == 5 || TypedUAVClear) {
      const auto *Name = Argv[TypedUAVClear ? 5 : 4];
      if (std::wcscmp(Name, L"1d") == 0)
        Dimension = D3D12_UAV_DIMENSION_TEXTURE1D;
      else if (std::wcscmp(Name, L"1d-array") == 0)
        Dimension = D3D12_UAV_DIMENSION_TEXTURE1DARRAY;
      else if (std::wcscmp(Name, L"2d") == 0)
        Dimension = D3D12_UAV_DIMENSION_TEXTURE2D;
      else if (std::wcscmp(Name, L"3d") == 0)
        Dimension = D3D12_UAV_DIMENSION_TEXTURE3D;
      else if (std::wcscmp(Name, L"buffer") == 0)
        Dimension = D3D12_UAV_DIMENSION_BUFFER;
    }
    Result = exerciseUAVClear(
        Device.Get(), std::wcscmp(Argv[2], L"compute") == 0, Format, Check,
        Dimension, TypedUAVClear ? ClearType : nullptr,
        std::wcscmp(Argv[3], L"float") != 0, ClearStride, OrderedUAVClear,
        Reference);
  }
  if (SUCCEEDED(Result) && TimestampQueries)
    Result = exerciseTimestampQueries(
        Device.Get(),
        CopyTimestampQueries      ? D3D12_COMMAND_LIST_TYPE_COPY
        : ComputeTimestampQueries ? D3D12_COMMAND_LIST_TYPE_COMPUTE
                                  : D3D12_COMMAND_LIST_TYPE_DIRECT,
        OrderedTimestampQueries, Reference, PredicateSnapshots,
        NotEqualSnapshot, CrossQueueTimestampQueries,
        SameTypeCrossQueueTimestampQueries);
  if (SUCCEEDED(Result) && PipelineStatistics)
    Result = exercisePipelineStatistics(Device.Get(), OrderedStatistics,
                                        Reference, CrossQueueStatistics,
                                        IntervalType, QueryPredicate);
  if (SUCCEEDED(Result) && RecordCounters)
    Result = exerciseRecordCounters(Device.Get(), OrderedRecordCounters,
                                    Reference, RecordStride, RecordWorkload,
                                    IndexedRecordCounters && Reference &&
                                        !NonUniformReferenceRecordCounters,
                                    DXILRecordCounters ? RecordDXIL : nullptr,
                                    RecordQueueType);
  if (SUCCEEDED(Result) && UAVHistory)
    Result = exerciseUAVHistory(
        Device.Get(), DXIL, LegacyUAVHistory, UAVProducerType, UAVConsumerType,
        GlobalHistoryUAV, GlobalHistoryAlias, OrderedUAVHistory,
        TextureAliasUAVHistory ? UAVHistoryKind::TextureAlias
        : TextureUAVHistory    ? UAVHistoryKind::Texture
                               : UAVHistoryKind::BufferAlias,
        Reference);
  if (SUCCEEDED(Result) && BufferAtomics)
    Result = exerciseBufferAtomics(
        Device.Get(), DXIL, Argc == 5, std::wcsncmp(Argv[3], L"typed", 5) == 0,
        std::wcsstr(Argv[1], L"compute") ? D3D12_COMMAND_LIST_TYPE_COMPUTE
                                         : D3D12_COMMAND_LIST_TYPE_DIRECT,
        OrderedBufferAtomics, Reference,
        std::wcsstr(Argv[3], L"publication") ? BufferAtomicWorkload::Publication
        : std::wcsstr(Argv[3], L"contention")
            ? BufferAtomicWorkload::Contention
            : BufferAtomicWorkload::LaneOwned);
  if (SUCCEEDED(Result) && ImmediateWrites)
    Result = exerciseImmediateWrites(Device.Get(), ImmediateType,
                                     OrderedImmediateWrites, Reference);
  if (SUCCEEDED(Result) && AtomicCopies)
    Result =
        exerciseAtomicCopies(Device.Get(), AtomicType, OrderedAtomicCopies);
  if (SUCCEEDED(Result) && IndirectConstants)
    Result = exerciseIndirectConstants(Device.Get(), DXIL,
                                       OrderedIndirectConstants, Reference,
                                       IndirectMode, StructuredRootStride);
  if (SUCCEEDED(Result) && (Commands || TextureViews || IndirectConstants ||
                            RootPromises || BufferAtomics || UAVHistory))
    if (!Reference)
      Result = queryWavePolicy(Device.Get());
  if (SUCCEEDED(Result) && RootPromises)
    Result = exerciseRootPromises(
        Device.Get(), DXIL, OrderedRootPromises, Reference, TablePromises,
        PromiseFlags, LegacyPromises, UnboundedPromises, FinitePromiseRanges,
        PromiseFault, PromiseViewKind);
  if (SUCCEEDED(Result) && StaticSamplerBudget)
    Result = exerciseStaticSamplerBudget(
        Device.Get(), std::wcscmp(Argv[2], L"1.0") == 0, Reference);
  if (SUCCEEDED(Result) && TextureViews)
    Result = exerciseTextureViews(
        Device.Get(), DXIL, OrderedTextureViews, SingleLayerTextureViews,
        SamplerViews, StaticSamplerViews, TextureUAVViews,
        VolumeTextureUAVViews ? TextureViewDimension::Texture3D
                              : TextureDimension,
        NarrowFormat, WideTextureViews, TextureAtomics, SplitTextureViews,
        FullWideTextureViews, ComparisonSamplerViews, ComparisonFunction,
        TypelessTextureSRVViews || TypelessTextureUAVViews,
        CrossListSplitTextureViews,
        MirrorSamplerViews || MirrorNarrowSamplerViews, LargeStaticSamplerViews,
        BatchSplitTextureViews,
        BatchSplitTextureViews && Argc == 4 ? D3D12_COMMAND_LIST_TYPE_COMPUTE
                                            : D3D12_COMMAND_LIST_TYPE_DIRECT,
        AnisotropicSamplerViews, CubeSeamSamplerViews, Reference, MipPattern,
        ClampedMipSamplerViews);
  if (SUCCEEDED(Result) && Commands)
    Result = exerciseCommands(Device.Get(),
                              DXILCommands || Coexist ? &DXIL : nullptr);
  if (SUCCEEDED(Result) && BufferCommands)
    Result = exerciseBufferCommands(
        Device.Get(), DXILBufferCommands ? &DXIL : nullptr,
        OrderedBufferCommands, Indirect, CBV, Inline, Tables, Views,
        StructuredViews, Arrays, Typed, Predication, CounterOperation,
        MappedTyped, TypedUAV, Visibility, UnboundedCounters, Reference);
#ifdef FEME_WARP_COEXIST
  if (SUCCEEDED(Result) && Coexist)
    Result = Coexistence.compile();
  if (SUCCEEDED(Result) && Coexist)
    Result = Coexistence.query();
#endif
  bool ValidOwned = !Reference && !ExpectShaderRejection &&
                    DeviceResult == S_OK && SUCCEEDED(Result);
  if (ValidOwned) {
    LUID DeviceLuid = Device->GetAdapterLuid();
    ValidOwned &= DeviceLuid.HighPart == Desc.AdapterLuid.HighPart &&
                  DeviceLuid.LowPart == Desc.AdapterLuid.LowPart &&
                  Device->GetNodeCount() == 1;
    HMODULE Compiler = GetModuleHandleW(CompilerModuleName);
    using RevisionFn = const char *(*)();
    auto Revision = Compiler ? reinterpret_cast<RevisionFn>(GetProcAddress(
                                   Compiler, "FeMeWarpCompilerRevision"))
                             : nullptr;
    const char *Source = Revision ? Revision() : nullptr;
    std::wstring Expected =
        ModulePath.substr(0, ModulePath.find_last_of(L'\\')) + L"\\" +
        CompilerModuleName;
    DWORD CompilerLength =
        Compiler ? GetModuleFileNameW(Compiler, Path, ARRAYSIZE(Path)) : 0;
    ValidOwned &= CompilerLength && CompilerLength < ARRAYSIZE(Path) &&
                  _wcsicmp(Expected.c_str(), Path) == 0 && Source &&
                  std::strlen(Source) == 40 &&
                  std::strspn(Source, "0123456789abcdef") == 40;
    if (CompilerLength && Source) {
      std::wprintf(L"Owned compiler: %ls\n", Path);
      std::printf("Compiler source revision: %s\n", Source);
    }
#ifdef FEME_BOOTSTRAP_WARP_COMPILER_SERVICE
    ValidOwned &= !GetModuleHandleW(L"feme_warp_compiler.dll");
    if (ValidOwned)
      std::puts("Compiler execution: isolated worker, no in-process FeMe "
                "compiler DLL");
#endif
  }
  Device.Reset();
  Adapter.Reset();
  Factory.Reset();
  if (!Reference) {
    bool CapsValid = printCaps(Module, ValidOwned);
    ValidRejection &= CapsValid;
    ValidOwned &= CapsValid;
    if (!CapsValid)
      Result = report("Mandatory capability evidence mismatch", E_FAIL);
    using CallsFn = void(APIENTRY *)(LONG *, LONG *, LONG *, LONG *, LONG *,
                                     LONG *, LONG *, LONG *, LONG *);
    auto Calls = reinterpret_cast<CallsFn>(
        GetProcAddress(Module, "FeMeBootstrapGetCalls"));
    if (Calls) {
      LONG Open, Size, Versions, Caps, Optional, Fill, Create, Close, Destroy;
      Calls(&Open, &Size, &Versions, &Caps, &Optional, &Fill, &Create, &Close,
            &Destroy);
      std::printf("Calls: open=%ld size=%ld versions=%ld caps=%ld optional=%ld "
                  "fill=%ld create=%ld close=%ld destroy=%ld\n",
                  Open, Size, Versions, Caps, Optional, Fill, Create, Close,
                  Destroy);
      ValidRejection &= Open == 1 && Size == 1 && Versions == 2 && Caps == 22 &&
                        Optional == 1 && Fill == 5 && Create == 1 &&
                        Close == 1 && Destroy == 1;
      // A process importing a 64KB undefined swizzle sees the runtime name it
      // through two pairs of layout and swizzle cap queries.
      const long ImportCaps =
          TextureProcess.Child &&
                  sharedLayoutVariant(TextureProcess.Shape) ==
                      D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE
              ? 4
              : 0;
      // The owned driver reports shader model 6.8, so the runtime also asks
      // for SHADER_MODEL_6_8_OPTIONS.
      ValidOwned &= Open == 1 && Size == 1 && Versions == 2 &&
                    Caps == 25 + ImportCaps && Optional == 1 && Fill == 5 &&
                    Create == 1 && Close == 1 && Destroy == 1;
    } else {
      Result = report("Missing owned lifecycle counters", E_FAIL);
      ValidRejection = false;
      ValidOwned = false;
    }
    using LastFn = const char *(APIENTRY *)();
    auto Last = reinterpret_cast<LastFn>(
        GetProcAddress(Module, "FeMeWarpGetLastUnsupportedDDI"));
    if (!Last) {
      Result = report("Missing owned diagnostic export", E_FAIL);
      ValidRejection = false;
      ValidOwned = false;
    } else if (const char *Name = Last()) {
      std::printf("Last unavailable DDI: %s\n", Name);
      ValidRejection &= std::strcmp(Name, "pfnCalcPrivateShaderSize") == 0;
      ValidOwned &= StaticSamplerMismatch &&
                    std::strcmp(Name, "pfnCalcPrivatePipelineStateSize") == 0;
    } else {
      ValidRejection = false;
      ValidOwned &= !StaticSamplerMismatch;
    }
    using TableAuditFn =
        void(APIENTRY *)(feme::probe::WarpPrototypeTableAudit *);
    auto TableAudit = reinterpret_cast<TableAuditFn>(
        GetProcAddress(Module, "FeMeWarpGetTableAudit"));
    if (TableAudit) {
      feme::probe::WarpPrototypeTableAudit Audit;
      TableAudit(&Audit);
      std::printf("Tables: core=%u queue=%u lists=%u extended=%u; "
                  "executable shader queries=%u other unavailable calls=%u\n",
                  Audit.CoreTables, Audit.QueueTables, Audit.CommandListTables,
                  Audit.ExtendedTables, Audit.ExecutableShaderQueries,
                  Audit.UnsupportedCalls);
      std::printf("Native shader lifetimes: %u/%u; shared pipelines: %u/%u\n",
                  Audit.CompiledShadersCreated, Audit.CompiledShadersDestroyed,
                  Audit.PipelinesCreated, Audit.PipelinesDestroyed);
      ValidRejection &=
          Audit.CoreTables == 1 && Audit.QueueTables == 1 &&
          Audit.CommandListTables == 2 && Audit.ExtendedTables == 1 &&
          Audit.ExecutableShaderQueries == 1 && Audit.UnsupportedCalls == 0;
      UINT ExpectedShaders =
          StaticSamplerMismatch              ? 3
          : ComputeRootValidation            ? 28
          : BufferCommands || RecordCounters ? 4
          : DuplicateSubmissions || Commands || TextureViews ||
                  PipelineStatistics || IndirectConstants || RootPromises ||
                  Planar || RawLoadClear || BufferAtomics || UAVHistory
              ? 3
              : 2;
      ValidOwned &=
          Audit.CoreTables == 1 && Audit.QueueTables == 1 &&
          Audit.CommandListTables == 2 && Audit.ExtendedTables == 1 &&
          Audit.ExecutableShaderQueries == ExpectedShaders &&
          Audit.UnsupportedCalls == 0 &&
          Audit.CompiledShadersCreated == ExpectedShaders &&
          Audit.CompiledShadersCreated == Audit.CompiledShadersDestroyed &&
          Audit.PipelinesCreated ==
              ExpectedShaders - (StaticSamplerMismatch ? 1u : 0u) &&
          Audit.PipelinesCreated == Audit.PipelinesDestroyed;
    } else {
      ValidRejection = false;
      ValidOwned = false;
      Result = report("Missing table audit export", E_FAIL);
    }
    using ProbeFn = void(APIENTRY *)(feme::probe::WarpDeviceContextProbe *);
    auto Probe = reinterpret_cast<ProbeFn>(
        GetProcAddress(Module, "FeMeBootstrapGetWarpDeviceContextProbe"));
    if (Probe) {
      feme::probe::WarpDeviceContextProbe Data;
      Probe(&Data);
      std::printf("Last table type=%u size=%llu result=0x%08lx; "
                  "device cleanup=0x%08lx\n",
                  Data.FillTableType, Data.FillTableSize,
                  static_cast<unsigned long>(Data.FillTableResult),
                  static_cast<unsigned long>(Data.DestroyResult));
      bool CleanupValid =
          Data.DestroyReturned && Data.DestroyResult == S_OK &&
          Data.PagingQueueDestroyReturned &&
          Data.PagingQueueDestroyResult == S_OK &&
          Data.DmaFenceDestroyReturned && Data.DmaFenceDestroyResult == S_OK &&
          Data.DmaUnlockReturned && Data.DmaUnlockResult == S_OK &&
          Data.DmaDeallocateReturned && Data.DmaDeallocateResult == S_OK &&
          !Data.LiveRootSignaturesAtDestroy && !Data.LiveNullShadersAtDestroy &&
          !Data.LiveCompiledShadersAtDestroy &&
          !Data.LiveImmutableStatesAtDestroy && !Data.LivePipelinesAtDestroy &&
          !Data.LiveCommandPoolsAtDestroy && !Data.LiveHeapsAtDestroy &&
          !Data.LiveCommandQueuesAtDestroy &&
          !Data.LiveCommandRecordersAtDestroy &&
          !Data.LiveCommandListsAtDestroy && !Data.LiveResourcesAtDestroy &&
          !Data.LiveFencesAtDestroy && !Data.ExceptionCode;
      ValidRejection &= CleanupValid;
      ValidOwned &= CleanupValid;
      if (!CleanupValid)
        Result = report("Device cleanup mismatch", E_FAIL);
    } else {
      Result = report("Missing owned context export", E_FAIL);
      ValidRejection = false;
      ValidOwned = false;
    }
    using HeapAuditFn =
        void(APIENTRY *)(feme::probe::WarpApplicationHeapAudit *);
    auto HeapAudit = reinterpret_cast<HeapAuditFn>(
        GetProcAddress(Module, "FeMeWarpGetApplicationHeapAudit"));
    if (HeapAudit) {
      feme::probe::WarpApplicationHeapAudit Data;
      HeapAudit(&Data);
      std::printf("Application KMD heaps: %u/%u maps=%u/%u "
                  "resident=%u evict=%u runtime paging queue=%u\n",
                  Data.Created, Data.Destroyed, Data.Maps, Data.Unmaps,
                  Data.MakeResidentCallbacks, Data.EvictCallbacks,
                  Data.HasRuntimePagingQueue);
      UINT ExpectedHeaps = SharedQuotaAdmission   ? SharedQuotaImportCount + 7
                           : DuplicateSubmissions ? 4
                           : ImageUAVPromises     ? 6
                           : UnboundedPromises || FiniteBufferPromises ? 5
                           : IndirectBuffers                           ? 6
                           : AtomicCopies || IndirectConstants         ? 5
                           : UAVHistory                                ? 5
                           : UAVClear                                  ? 4
                           : RecordCounters || BufferAtomics           ? 6
                           : PredicateSnapshots || ImmediateWrites ||
                                   PipelineStatistics || RootPromises
                               ? 4
                           : TimestampQueries ? 3
                           : TextureViews     ? 6
                           : TextureCopies    ? (SmallPlacedTextures ? 6 : 5)
                           : CounterDelta     ? 9
                           : CBV || Indirect || Predication ? 6
                           : BufferCommands                 ? 4
                           : OwnedSharedBufferImport        ? 6
                           : Planar              ? (PlacedPlanar ? 5 : 6)
                           : SharedProcess       ? 4
                           : SharedTextureLayout ? 5
                           : SharedBuffer || SharedTexture ? 5
                           : ExplicitRemoval ? 2 + RemovalQueueCount
                           : CrossQueuePlacedBuffers || Fences ? 4
                           : PlacedBuffers || Footprints || SharedFenceProcess
                               ? 3
                               : 1;
      ValidOwned &=
          (!SharedQuotaAdmission ||
           (SharedQuotaImportCount >= 2 && SharedQuotaImportCount <= 512)) &&
          Data.Created == ExpectedHeaps && Data.Destroyed == ExpectedHeaps &&
          Data.Maps > 0 && Data.Maps == Data.Unmaps &&
          Data.MakeResidentCallbacks ==
              (SharedQuotaAdmission                        ? ExpectedHeaps + 1
               : DuplicateSubmissions                      ? 5u
               : ImageUAVPromises                          ? 7u
               : UnboundedPromises || FiniteBufferPromises ? 6u
               : IndirectBuffers                           ? 7u
               : AtomicCopies || IndirectConstants         ? 6u
               : UAVHistory                                ? 6u
               : UAVClear                                  ? 5u
               : RecordCounters || BufferAtomics           ? 7u
               : PredicateSnapshots || ImmediateWrites || PipelineStatistics ||
                       RootPromises
                   ? 5u
               : TimestampQueries ? 4u
               : TextureViews     ? 7u
               : TextureCopies    ? (SmallPlacedTextures ? 7u : 6u)
               : CounterDelta     ? 10u
               : CBV || Indirect || Predication    ? 7u
               : BufferCommands                    ? 5u
               : OwnedSharedBufferImport           ? 7u
               : Planar                            ? (PlacedPlanar ? 6u : 7u)
               : SharedProcess                     ? 5u
               : SharedTextureLayout               ? 6u
               : SharedBuffer || SharedTexture     ? 6u
               : PlacedResidency                   ? 7u
               : ExplicitRemoval                   ? 3 + RemovalQueueCount
               : CrossQueuePlacedBuffers || Fences ? 5u
               : PlacedBuffers || Footprints || SharedFenceProcess ? 4u
                                                                   : 2u) &&
          Data.EvictCallbacks == (PlacedResidency ? 3u : 1u) &&
          Data.HasRuntimePagingQueue;
    } else
      ValidOwned = false;
    if (DuplicateSubmissions || Commands || PlacedBuffers || Footprints ||
        TextureViews || TimestampQueries || ImmediateWrites || AtomicCopies ||
        IndirectConstants || PipelineStatistics || RecordCounters ||
        RootPromises || ExplicitRemoval || Planar || SharedBuffer ||
        SharedTexture || SharedTextureLayout || SharedProcess || Fences ||
        SharedFenceProcess || BufferAtomics || UAVHistory) {
      using CommandAuditFn = void(APIENTRY *)(UINT *, UINT *);
      auto Audit = reinterpret_cast<CommandAuditFn>(
          GetProcAddress(Module, "FeMeWarpGetCommandAudit"));
      UINT Dispatches = 0, Copies = 0;
      if (Audit)
        Audit(&Dispatches, &Copies);
      std::printf("Native command execution: dispatches=%u copies=%u\n",
                  Dispatches, Copies);
      UINT TextureSubresources =
          TextureDimension == TextureViewDimension::TextureCubeArray ? 36
          : TextureDimension == TextureViewDimension::TextureCube    ? 12
          : VolumeTextureUAVViews ||
                  TextureDimension == TextureViewDimension::Texture3D ||
                  TextureDimension == TextureViewDimension::Texture1D ||
                  TextureDimension == TextureViewDimension::Texture2D
              ? 2
              : 6;
      UINT TextureCopiesExpected =
          2 * TextureSubresources + 1 +
          (TextureAtomics ? 4 * TextureSubresources + 2
           : TextureUAVViews || MipPattern != MipFilterPattern::None ||
                   NarrowFormat == DXGI_FORMAT_BC1_UNORM ||
                   NarrowFormat == DXGI_FORMAT_BC1_UNORM_SRGB ||
                   NarrowFormat == DXGI_FORMAT_BC2_UNORM ||
                   NarrowFormat == DXGI_FORMAT_BC2_UNORM_SRGB ||
                   NarrowFormat == DXGI_FORMAT_BC3_UNORM ||
                   NarrowFormat == DXGI_FORMAT_BC3_UNORM_SRGB ||
                   NarrowFormat == DXGI_FORMAT_BC4_UNORM ||
                   NarrowFormat == DXGI_FORMAT_BC4_SNORM ||
                   NarrowFormat == DXGI_FORMAT_BC5_UNORM ||
                   NarrowFormat == DXGI_FORMAT_BC5_SNORM ||
                   NarrowFormat == DXGI_FORMAT_BC6H_UF16 ||
                   NarrowFormat == DXGI_FORMAT_BC6H_SF16 ||
                   NarrowFormat == DXGI_FORMAT_BC7_UNORM ||
                   NarrowFormat == DXGI_FORMAT_BC7_UNORM_SRGB
               ? 2 * TextureSubresources + 1
               : 1) *
              (OrderedTextureViews ? 1 : 3);
      UINT TimestampCopiesExpected =
          (PredicateSnapshots     ? (NotEqualSnapshot ? 4u : 3u)
           : CopyTimestampQueries ? 2u
                                  : 1u) *
          (OrderedTimestampQueries ? 1u : 3u);
      UINT ImmediateCopiesExpected =
          (ImmediateType == D3D12_COMMAND_LIST_TYPE_BUNDLE ? 3u : 2u) *
          (OrderedImmediateWrites ? 1u : 3u);
      const UINT SampledImageCopies = sampledPromiseLayers(PromiseViewKind) *
                                      sampledPromiseMips(PromiseViewKind);
      UINT PromiseCopiesPerExecution =
          (ArrayUAVPromises   ? 14u
           : ImageUAVPromises ? 6u
                              : 2u) +
          (UnboundedPromises || FiniteImagePromises || FiniteBufferPromises
               ? SampledImageCopies
               : 0);
      UINT PromiseExecutions = OrderedRootPromises ? 1u : 3u;
      UINT PromiseCopiesExpected =
          StaticImagePromises
              ? (PromiseCopiesPerExecution - SampledImageCopies) *
                        PromiseExecutions +
                    SampledImageCopies
          : InvalidAccessPromises
              ? 1u + SampledImageCopies +
                    (ArrayUAVPromises   ? 6u
                     : ImageUAVPromises ? 2u
                                        : 0u)
              : PromiseCopiesPerExecution * PromiseExecutions;
      ValidOwned &=
          Audit &&
          Dispatches ==
              (InvalidAccessPromises ? (ComparisonPromises ? 2u : 1u)
               : RootPromises ? (ImageUAVPromises || FiniteBufferPromises ? 5u
                                 : UnboundedPromises ? 4u
                                                     : 3u) *
                                    (OrderedRootPromises ? 1u : 3u)
               : IndirectConstants  ? (OrderedIndirectConstants ? 4u : 7u)
               : RecordCounters     ? (OrderedRecordCounters ? 2u : 6u)
               : UAVHistory         ? (OrderedUAVHistory ? 4u : 12u)
               : BufferAtomics      ? (OrderedBufferAtomics ? 3u : 9u)
               : PipelineStatistics ? (OrderedStatistics ? 5u : 15u)
               : TimestampQueries || ImmediateWrites || AtomicCopies ||
                       ExplicitRemoval || SharedBuffer || SharedTexture ||
                       SharedTextureLayout || SharedProcess || Fences ||
                       SharedFenceProcess
                   ? 0u
               : Planar                      ? 2u * PlanarExecutions
               : TextureViews                ? (OrderedTextureViews ? 1u : 3u)
               : Predication                 ? 11u
               : Indirect                    ? 10u
               : BufferCommands              ? 9u
               : PlacedBuffers || Footprints ? 0u
                                             : 6u) &&
          Copies ==
              (DuplicateSubmissions ? 2u
               : RootPromises       ? PromiseCopiesExpected
               : IndirectConstants  ? (IndirectBuffers ? 5u : 3u) *
                                          (OrderedIndirectConstants ? 1u : 3u)
               : AtomicCopies       ? (OrderedAtomicCopies ? 11u : 33u)
               : RecordCounters     ? (IndexedRecordCounters ? 8u : 6u) *
                                          (OrderedRecordCounters ? 1u : 3u)
               : UAVHistory         ? (TextureUAVHistory ? 10u : 4u) *
                                          (OrderedUAVHistory ? 1u : 3u)
               : BufferAtomics      ? (OrderedBufferAtomics ? 18u : 54u)
               : PipelineStatistics
                   ? (QueryPredicate ? 5u : 2u) * (OrderedStatistics ? 1u : 3u)
               : ImmediateWrites  ? ImmediateCopiesExpected
               : TimestampQueries ? TimestampCopiesExpected
               : TextureViews     ? TextureCopiesExpected
               : BCCopies         ? 31u
               : ArrayTexture
                   ? 19u * (StateHistoryCopies && !OrderedFootprints ? 3u
                                                                     : 1u) +
                         (MixedPlacedTextures ? 1u : 0u)
               : TextureCopies
                   ? 10u * (StateHistoryCopies && !OrderedFootprints ? 3u : 1u)
               : CounterDelta            ? 10u
               : Indirect || Predication ? 7u
               : BufferCommands          ? 4u
               : Planar ? (PlacedPlanar ? 21u : 8u) * PlanarExecutions
               : CrossQueuePlacedBuffers ? 4u
               : SharedTexture           ? 3u
               : SharedProcess           ? SharedTextureSubresources *
                                               (TextureProcess.Child ? 2u : 1u)
               : SharedTextureLayout     ? 3 * SharedTextureSubresources
               : SharedFenceProcess      ? 1u
               : PlacedBuffers || Footprints || SharedBuffer || Fences ? 2u
                                                                       : 0u);
    }
  }
#ifdef FEME_WARP_COEXIST
  if (Coexist) {
    HRESULT Cleanup = Coexistence.close();
    if (FAILED(Cleanup))
      Result = Cleanup;
    if (SUCCEEDED(Result))
      std::printf("DXC, FeMe Vulkan ICD and owned WARP coexistence PASS\n");
  }
#endif
  if (!FreeLibrary(Module)) {
    Result = report("FreeLibrary", HRESULT_FROM_WIN32(GetLastError()));
    ValidRejection = false;
    ValidOwned = false;
  }
  if (ExpectShaderRejection) {
    report("Expected executable-shader rejection",
           ValidRejection ? S_OK : E_FAIL);
    return ValidRejection ? 0 : 1;
  }
  if (!Reference) {
    report("Owned device/resource/provenance gate", ValidOwned ? S_OK : E_FAIL);
    return ValidOwned && SUCCEEDED(Result) ? 0 : 1;
  }
  return SUCCEEDED(Result) ? 0 : 1;
}
