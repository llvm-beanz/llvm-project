//===- WarpGraphicsSM610Probe.cpp - Shader model 6.9/6.10 probe -----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Public-API checks of the W8 shader model 6.9 and 6.10 rows, shared by the
// owned and stock WARP probes. The owned driver reports these shader models
// when it is built with the preview DDI headers.
//
//  - sm610-caps: the owned driver negotiates a DDI revision past 0110 and
//    answers every capability the runtime asks for, and the runtime reports
//    shader model 6.9 when it negotiated DDI 0120 or later (6.8 before).
//  - sm610-long-vectors: GraphicsSM610.hlsl's LongVecCS (cs_6_9).
//  - sm610-group-wave: WaveIndexCS (cs_6_10).
//
// The expected values come from an analytic model. A driver or runtime that
// does not report the shader model a mode needs skips it with a message:
// stock twins need the preview D3D12 runtime, which this machine cannot load
// (see "W8 Shader Model 6.9/6.10" in WARPRoadmap.md).
//
//===----------------------------------------------------------------------===//

#include <windows.h>
#include <winternl.h>

#include <d3d12.h>
#include <d3d12umddi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

bool isGraphicsSM610Mode(const wchar_t *Mode);
HRESULT exerciseGraphicsSM610(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                              const wchar_t *Mode, const wchar_t *Prefix);

namespace {
using Bytes = std::vector<std::uint8_t>;

constexpr UINT BufferBytes = 9216;
constexpr UINT InputFloats = 128;
// D3D_SHADER_MODEL_6_10, which the Windows SDK does not name yet.
constexpr D3D_SHADER_MODEL ShaderModel610 = D3D_SHADER_MODEL(0x6a);

HRESULT check(const char *What, HRESULT Result) {
  if (FAILED(Result))
    std::fprintf(stderr, "%s failed: 0x%08lx\n", What,
                 static_cast<unsigned long>(Result));
  return Result;
}

HRESULT pass(const char *Name, HRESULT Result) {
  if (SUCCEEDED(Result))
    std::printf("Graphics %s PASS\n", Name);
  else
    std::fprintf(stderr, "Graphics %s FAIL\n", Name);
  return Result;
}

HRESULT skip(const char *Name, const char *Why) {
  std::printf("Graphics %s SKIP: %s\n", Name, Why);
  return S_OK;
}

template <typename T> T get(const Bytes &B, size_t Offset) {
  T Value;
  std::memcpy(&Value, B.data() + Offset, sizeof(T));
  return Value;
}

std::uint32_t bits(float Value) {
  std::uint32_t Out;
  std::memcpy(&Out, &Value, sizeof(Out));
  return Out;
}

/// The owned driver exports the bootstrap audit; stock WARP does not.
HMODULE ownedDriver() {
  HMODULE Module = GetModuleHandleW(L"d3d10warp.dll");
  return Module && GetProcAddress(Module, "FeMeBootstrapGetAudit") ? Module
                                                                   : nullptr;
}

/// The highest shader model, up to \p Wanted, the runtime reports.
D3D_SHADER_MODEL highestModel(ID3D12Device *Device, D3D_SHADER_MODEL Wanted) {
  D3D12_FEATURE_DATA_SHADER_MODEL Model{Wanted};
  if (FAILED(Device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &Model,
                                         sizeof(Model))))
    return D3D_SHADER_MODEL(0);
  return Model.HighestShaderModel;
}

/// Compares words of \p Got at \p Offset with \p Want, reporting the first
/// few mismatches.
struct Checker {
  const char *Name;
  unsigned Mismatches = 0;

  void word(const Bytes &Got, size_t Offset, std::uint32_t Want,
            const char *What) {
    std::uint32_t Value = get<std::uint32_t>(Got, Offset);
    if (Value != Want && Mismatches++ < 16)
      std::fprintf(stderr, "%s %s at %zu: got 0x%08x want 0x%08x\n", Name, What,
                   Offset, Value, Want);
  }

  HRESULT result() const { return pass(Name, Mismatches ? E_FAIL : S_OK); }
};

//===----------------------------------------------------------------------===//
// sm610-caps
//===----------------------------------------------------------------------===//

// The owned driver reports ray tracing tier 1.2 (W8 row D3).
// Through a runtime that passes it on, an opacity micromap array's prebuild
// info is the FeMe blob size for one level 1 4-state OMM: no scratch, and a
// result that holds the header, the descriptor and its byte of states.
HRESULT exerciseOpacityMicromapCaps(ID3D12Device *Device, UINT Build) {
  D3D12_FEATURE_DATA_D3D12_OPTIONS5 Options{};
  if (FAILED(check("OPTIONS5",
                   Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5,
                                               &Options, sizeof(Options)))))
    return E_FAIL;
  std::printf("SM 6.10 caps: ray tracing tier 0x%x\n",
              unsigned(Options.RaytracingTier));
  // The runtime passes tier 1.2 on from a DDI 0118 driver.
  if (Options.RaytracingTier < D3D12_RAYTRACING_TIER_1_2) {
    if (Build >= 118) {
      std::fprintf(stderr, "Ray tracing tier 0x%x at DDI 0%u, expected 0x%x\n",
                   unsigned(Options.RaytracingTier), Build,
                   unsigned(D3D12_RAYTRACING_TIER_1_2));
      return E_FAIL;
    }
    std::printf("SM 6.10 caps: the DDI 0%u runtime reports ray tracing tier "
                "0x%x; opacity micromaps need tier 1.2\n",
                Build, unsigned(Options.RaytracingTier));
    return S_OK;
  }
  ComPtr<ID3D12Device5> Device5;
  if (FAILED(check("ID3D12Device5",
                   Device->QueryInterface(IID_PPV_ARGS(&Device5)))))
    return E_FAIL;
  D3D12_RAYTRACING_OPACITY_MICROMAP_HISTOGRAM_ENTRY Histogram{
      1, 1, D3D12_RAYTRACING_OPACITY_MICROMAP_FORMAT_OC1_4_STATE};
  D3D12_RAYTRACING_OPACITY_MICROMAP_ARRAY_DESC Array{};
  Array.NumOmmHistogramEntries = 1;
  Array.pOmmHistogram = &Histogram;
  Array.PerOmmDescs.StrideInBytes = 8;
  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS Inputs{};
  Inputs.Type =
      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_OPACITY_MICROMAP_ARRAY;
  Inputs.NumDescs = 1;
  Inputs.pOpacityMicromapArrayDesc = &Array;
  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO Info{};
  Device5->GetRaytracingAccelerationStructurePrebuildInfo(&Inputs, &Info);
  std::printf(
      "SM 6.10 caps: opacity micromap array prebuild result %llu "
      "scratch %llu update %llu\n",
      static_cast<unsigned long long>(Info.ResultDataMaxSizeInBytes),
      static_cast<unsigned long long>(Info.ScratchDataSizeInBytes),
      static_cast<unsigned long long>(Info.UpdateScratchDataSizeInBytes));
  if (!Info.ResultDataMaxSizeInBytes || Info.ScratchDataSizeInBytes ||
      Info.UpdateScratchDataSizeInBytes) {
    std::fprintf(stderr, "Unexpected opacity micromap prebuild info\n");
    return E_FAIL;
  }
  return S_OK;
}

// The owned driver reports work graphs tier 1.1 (mesh nodes, W8 row E1), as
// stock's preview build does. The DDI 0118 runtime
// predates tier 1.1 and reports 1.0, so either is acceptable here; the DDI
// tests check the driver's own answer.
HRESULT exerciseWorkGraphCaps(ID3D12Device *Device, UINT Build) {
  D3D12_FEATURE_DATA_D3D12_OPTIONS21 Options{};
  if (FAILED(check("OPTIONS21",
                   Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS21,
                                               &Options, sizeof(Options)))))
    return E_FAIL;
  constexpr unsigned Tier1_1 = 11;
  unsigned Tier = unsigned(Options.WorkGraphsTier);
  std::printf("SM 6.10 caps: work graphs tier 0x%x\n", Tier);
  if (Tier != unsigned(D3D12_WORK_GRAPHS_TIER_1_0) && Tier != Tier1_1) {
    std::fprintf(stderr, "Unexpected work graphs tier 0x%x\n", Tier);
    return E_FAIL;
  }
  if (Tier < Tier1_1)
    std::printf("SM 6.10 caps: the DDI 0%u runtime reports work graphs tier "
                "0x%x; mesh nodes need tier 1.1 and the preview runtime\n",
                Build, Tier);
  return S_OK;
}

HRESULT exerciseCaps(ID3D12Device *Device, ID3D12CommandQueue *,
                     const wchar_t *) {
  const char *Name = "sm610-caps";
  D3D_SHADER_MODEL Model = highestModel(Device, D3D_SHADER_MODEL_6_9);
  std::printf("SM 6.10 caps: highest shader model 0x%x (6.10 query 0x%x)\n",
              unsigned(Model), unsigned(highestModel(Device, ShaderModel610)));
  HMODULE Owned = ownedDriver();
  if (!Owned) {
    if (Model < D3D_SHADER_MODEL_6_9)
      return skip(Name, "stock WARP twin does not report shader model 6.9 "
                        "through this runtime");
    return pass(Name, exerciseWorkGraphCaps(Device, 0));
  }
  using CapacityFn = UINT32(APIENTRY *)();
  using AuditFn =
      void(APIENTRY *)(LONG *, LONG *, UINT32 *, LONG *, UINT *, UINT *, LONG *,
                       LONG *, LONG *, LONG *, LONG *);
  auto Capacity = reinterpret_cast<CapacityFn>(
      GetProcAddress(Owned, "FeMeBootstrapGetAuditCapacity"));
  auto Audit =
      reinterpret_cast<AuditFn>(GetProcAddress(Owned, "FeMeBootstrapGetAudit"));
  if (!Capacity || !Audit)
    return pass(Name, check("Find bootstrap audit", E_FAIL));
  UINT32 Size = Capacity();
  std::vector<LONG> Types(Size), Results(Size);
  std::vector<UINT32> Sizes(Size);
  LONG Count = 0, KT = 0, UM = 0, Allocate = 0, Deallocate = 0, SetError = 0;
  UINT Interface = 0, Version = 0;
  Audit(&Count, Types.data(), Sizes.data(), Results.data(), &Interface,
        &Version, &KT, &UM, &Allocate, &Deallocate, &SetError);
  std::uint64_t Negotiated =
      (std::uint64_t(Interface) << 32) | std::uint64_t(Version);
  // A D3D12DDI_SUPPORTED value holds the build revision in bits 16 to 31.
  UINT Build = (Version >> 16) & 0xffff;
  std::printf("SM 6.10 caps: negotiated 0x%016llx (DDI 0%u)\n",
              static_cast<unsigned long long>(Negotiated), Build);
  HRESULT Result = S_OK;
  if (Interface != UINT(D3D12DDI_SUPPORTED_0110 >> 32) || Build <= 110 ||
      Build > 122) {
    std::fprintf(stderr, "Negotiated DDI 0x%016llx is not past 0110\n",
                 static_cast<unsigned long long>(Negotiated));
    Result = E_FAIL;
  }
  // Every capability the runtime asked for is answered, but OPTIONS_0098 and
  // OPTIONS_0101, which stock fails with E_UNEXPECTED too.
  UINT32 Logged = Count <= 0 ? 0 : std::min(UINT32(Count), Size);
  for (UINT32 I = 0; I < Logged; ++I) {
    bool StockFails = Types[I] == D3D12DDICAPS_TYPE_OPTIONS_0098 ||
                      Types[I] == D3D12DDICAPS_TYPE_OPTIONS_0101;
    if (StockFails ? Results[I] != E_UNEXPECTED : FAILED(Results[I])) {
      std::fprintf(stderr, "DDI cap type %ld size %u failed: 0x%08lx\n",
                   Types[I], Sizes[I], static_cast<unsigned long>(Results[I]));
      Result = E_FAIL;
    }
  }
  std::printf("SM 6.10 caps: %u DDI caps answered\n", Logged);
  // The runtime knows the shader model 6.9 and 6.10 release tokens only from
  // DDI 0120; an older one stops at 6.8.
  D3D_SHADER_MODEL Wanted =
      Build >= 120 ? D3D_SHADER_MODEL_6_9 : D3D_SHADER_MODEL_6_8;
  if (Build < 120)
    std::printf("SM 6.10 caps: the DDI 0%u runtime predates the shader model "
                "6.9 release token; 6.9 needs the preview runtime\n",
                Build);
  if (Model < Wanted) {
    std::fprintf(stderr, "Highest shader model 0x%x, expected 0x%x\n",
                 unsigned(Model), unsigned(Wanted));
    Result = E_FAIL;
  }
  if (FAILED(exerciseOpacityMicromapCaps(Device, Build)))
    Result = E_FAIL;
  if (FAILED(exerciseWorkGraphCaps(Device, Build)))
    Result = E_FAIL;
  return pass(Name, Result);
}

//===----------------------------------------------------------------------===//
// Compute dispatch
//===----------------------------------------------------------------------===//

HRESULT createBuffer(ID3D12Device *Device, D3D12_HEAP_TYPE Heap, UINT64 Size,
                     D3D12_RESOURCE_STATES State, D3D12_RESOURCE_FLAGS Flags,
                     ComPtr<ID3D12Resource> &Out) {
  D3D12_HEAP_PROPERTIES Properties{Heap};
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Desc.Width = Size;
  Desc.Height = 1;
  Desc.DepthOrArraySize = 1;
  Desc.MipLevels = 1;
  Desc.SampleDesc.Count = 1;
  Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  Desc.Flags = Flags;
  return check("Create buffer", Device->CreateCommittedResource(
                                    &Properties, D3D12_HEAP_FLAG_NONE, &Desc,
                                    State, nullptr, IID_PPV_ARGS(&Out)));
}

HRESULT waitForQueue(ID3D12Device *Device, ID3D12CommandQueue *Queue) {
  ComPtr<ID3D12Fence> Fence;
  HRESULT Result =
      Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Fence));
  if (FAILED(Result))
    return check("CreateFence", Result);
  Result = Queue->Signal(Fence.Get(), 1);
  if (FAILED(Result))
    return check("Signal", Result);
  HANDLE Event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!Event)
    return check("CreateEvent", HRESULT_FROM_WIN32(GetLastError()));
  Result = Fence->SetEventOnCompletion(1, Event);
  if (SUCCEEDED(Result) && WaitForSingleObject(Event, 120000) != WAIT_OBJECT_0)
    Result = E_FAIL;
  CloseHandle(Event);
  if (SUCCEEDED(Result) && Fence->GetCompletedValue() != 1)
    Result = E_FAIL;
  return check("Wait for SM 6.10 queue", Result);
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource *Resource,
                                  D3D12_RESOURCE_STATES Before,
                                  D3D12_RESOURCE_STATES After) {
  D3D12_RESOURCE_BARRIER Barrier{};
  Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  Barrier.Transition = {Resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        Before, After};
  return Barrier;
}

HRESULT readShader(const std::wstring &Path, Bytes &Out) {
  FILE *File = nullptr;
  if (_wfopen_s(&File, Path.c_str(), L"rb") || !File) {
    std::fprintf(stderr, "Open %ls failed\n", Path.c_str());
    return E_FAIL;
  }
  unsigned char Buffer[4096];
  size_t Read;
  while ((Read = std::fread(Buffer, 1, sizeof(Buffer), File)) != 0)
    Out.insert(Out.end(), Buffer, Buffer + Read);
  std::fclose(File);
  return Out.empty() ? check("Read shader", E_FAIL) : S_OK;
}

/// Runs \p Entry once over one 64-thread group with a root UAV u0 over a
/// zeroed buffer and a root SRV t0 over In[K] = K, and reads u0 back.
HRESULT dispatch(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                 const wchar_t *Prefix, const wchar_t *Entry, Bytes &Out) {
  D3D12_ROOT_PARAMETER Params[2]{};
  Params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  Params[0].Descriptor = {0, 0};
  Params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
  Params[1].Descriptor = {0, 0};
  D3D12_ROOT_SIGNATURE_DESC RootDesc{2, Params};
  ComPtr<ID3DBlob> Blob, Error;
  ComPtr<ID3D12RootSignature> Root;
  HRESULT Result =
      check("Serialize SM 6.10 root",
            D3D12SerializeRootSignature(&RootDesc, D3D_ROOT_SIGNATURE_VERSION_1,
                                        &Blob, &Error));
  if (SUCCEEDED(Result))
    Result = check("Create SM 6.10 root",
                   Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                               Blob->GetBufferSize(),
                                               IID_PPV_ARGS(&Root)));
  Bytes Code;
  if (SUCCEEDED(Result))
    Result = readShader(std::wstring(Prefix) + L"-" + Entry + L".dxil", Code);
  ComPtr<ID3D12PipelineState> Pipeline;
  if (SUCCEEDED(Result)) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC Desc{};
    Desc.pRootSignature = Root.Get();
    Desc.CS = {Code.data(), Code.size()};
    Result = check(
        "Create compute pipeline",
        Device->CreateComputePipelineState(&Desc, IID_PPV_ARGS(&Pipeline)));
  }
  ComPtr<ID3D12Resource> Input, Buffer, Readback;
  if (SUCCEEDED(Result))
    Result = createBuffer(
        Device, D3D12_HEAP_TYPE_UPLOAD, InputFloats * sizeof(float),
        D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE, Input);
  if (SUCCEEDED(Result))
    Result = createBuffer(Device, D3D12_HEAP_TYPE_DEFAULT, BufferBytes,
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, Buffer);
  if (SUCCEEDED(Result))
    Result = createBuffer(Device, D3D12_HEAP_TYPE_READBACK, BufferBytes,
                          D3D12_RESOURCE_STATE_COPY_DEST,
                          D3D12_RESOURCE_FLAG_NONE, Readback);
  void *Mapped = nullptr;
  D3D12_RANGE Empty{0, 0};
  if (SUCCEEDED(Result))
    Result = check("Map input", Input->Map(0, &Empty, &Mapped));
  if (FAILED(Result))
    return Result;
  for (UINT K = 0; K < InputFloats; ++K)
    static_cast<float *>(Mapped)[K] = float(K);
  Input->Unmap(0, nullptr);
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  Result = check("CreateCommandAllocator",
                 Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                IID_PPV_ARGS(&Allocator)));
  if (SUCCEEDED(Result))
    Result = check("CreateCommandList",
                   Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                             Allocator.Get(), Pipeline.Get(),
                                             IID_PPV_ARGS(&List)));
  if (FAILED(Result))
    return Result;
  List->SetComputeRootSignature(Root.Get());
  List->SetComputeRootUnorderedAccessView(0, Buffer->GetGPUVirtualAddress());
  List->SetComputeRootShaderResourceView(1, Input->GetGPUVirtualAddress());
  List->Dispatch(1, 1, 1);
  D3D12_RESOURCE_BARRIER Barrier =
      transition(Buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                 D3D12_RESOURCE_STATE_COPY_SOURCE);
  List->ResourceBarrier(1, &Barrier);
  List->CopyBufferRegion(Readback.Get(), 0, Buffer.Get(), 0, BufferBytes);
  Result = check("Close SM 6.10 list", List->Close());
  if (FAILED(Result))
    return Result;
  ID3D12CommandList *Lists[] = {List.Get()};
  Queue->ExecuteCommandLists(1, Lists);
  Result = waitForQueue(Device, Queue);
  if (SUCCEEDED(Result))
    Result = check("Device health", Device->GetDeviceRemovedReason());
  D3D12_RANGE Range{0, BufferBytes};
  if (SUCCEEDED(Result))
    Result = check("Map readback", Readback->Map(0, &Range, &Mapped));
  if (FAILED(Result))
    return Result;
  auto *Data = static_cast<const std::uint8_t *>(Mapped);
  Out.assign(Data, Data + BufferBytes);
  Readback->Unmap(0, &Empty);
  return S_OK;
}

//===----------------------------------------------------------------------===//
// sm610-long-vectors
//===----------------------------------------------------------------------===//

HRESULT exerciseLongVectors(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                            const wchar_t *Prefix) {
  const char *Name = "sm610-long-vectors";
  if (highestModel(Device, D3D_SHADER_MODEL_6_9) < D3D_SHADER_MODEL_6_9)
    return skip(Name, "the runtime does not report shader model 6.9; it "
                      "needs the preview D3D12 runtime");
  Bytes Got;
  HRESULT Result = dispatch(Device, Queue, Prefix, L"LongVecCS", Got);
  if (FAILED(Result))
    return pass(Name, Result);
  Checker C{Name};
  // Thread I loads A[J] = I + J.
  for (UINT I = 0; I < 64; ++I) {
    float Dot = 0, Clamped = 0;
    for (UINT J = 0; J < 32; ++J) {
      float A = float(I + J);
      C.word(Got, 128 * I + 4 * J, bits(2 * A + 1), "vector store");
      Dot += A;
      Clamped += std::max(A, 40.0f);
    }
    size_t Base = 8192 + 16 * I;
    C.word(Got, Base, bits(Dot), "dot");
    C.word(Got, Base + 4, I + 39 < 72, "all");
    C.word(Got, Base + 8, I <= 50 && I + 39 >= 50, "any");
    C.word(Got, Base + 12, bits(Clamped), "max");
  }
  return C.result();
}

//===----------------------------------------------------------------------===//
// sm610-group-wave
//===----------------------------------------------------------------------===//

HRESULT exerciseGroupWave(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                          const wchar_t *Prefix) {
  const char *Name = "sm610-group-wave";
  if (highestModel(Device, ShaderModel610) < ShaderModel610)
    return skip(Name, "the runtime does not report shader model 6.10; it "
                      "needs the preview D3D12 runtime");
  Bytes Got;
  HRESULT Result = dispatch(Device, Queue, Prefix, L"WaveIndexCS", Got);
  if (FAILED(Result))
    return pass(Name, Result);
  Checker C{Name};
  std::uint32_t Lanes = get<std::uint32_t>(Got, 8);
  if (Lanes < 4 || Lanes > 128 || (Lanes & (Lanes - 1)))
    return pass(Name, check("Read wave lane count", E_FAIL));
  for (UINT I = 0; I < 64; ++I) {
    C.word(Got, 16 * I, I / Lanes, "GetGroupWaveIndex");
    C.word(Got, 16 * I + 4, (64 + Lanes - 1) / Lanes, "GetGroupWaveCount");
    C.word(Got, 16 * I + 8, Lanes, "WaveGetLaneCount");
    C.word(Got, 16 * I + 12, 0, "IsDebuggingEnabled");
  }
  return C.result();
}

struct ModeEntry {
  const wchar_t *Name;
  HRESULT (*Run)(ID3D12Device *, ID3D12CommandQueue *, const wchar_t *);
};

const ModeEntry Modes[] = {
    {L"sm610-caps", exerciseCaps},
    {L"sm610-long-vectors", exerciseLongVectors},
    {L"sm610-group-wave", exerciseGroupWave},
};
} // namespace

bool isGraphicsSM610Mode(const wchar_t *Mode) {
  for (const ModeEntry &M : Modes)
    if (std::wcscmp(Mode, M.Name) == 0)
      return true;
  return false;
}

HRESULT exerciseGraphicsSM610(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                              const wchar_t *Mode, const wchar_t *Prefix) {
  for (const ModeEntry &M : Modes)
    if (std::wcscmp(Mode, M.Name) == 0)
      return M.Run(Device, Queue, Prefix);
  return E_INVALIDARG;
}
