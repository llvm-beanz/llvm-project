//===- WarpGraphicsSM67Probe.cpp - Shader model 6.7 probe -----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Public-API checks of the operations shader model 6.7 adds, shared by the
// owned and stock WARP probes: the advanced texture operations (GatherRaw,
// SampleCmpLevel, programmable texel offsets and integer-format sampling),
// writeable multisampled textures, QuadAny and QuadAll, and the
// WaveOpsIncludeHelperLanes attribute. The shaders in GraphicsSM67.hlsl write
// their results to the root UAV and the expected values come from an analytic
// model.
//
//===----------------------------------------------------------------------===//

#include <windows.h>

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

bool isGraphicsSM67Mode(const wchar_t *Mode);
HRESULT exerciseGraphicsSM67(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                             const wchar_t *Mode, const wchar_t *Prefix);

namespace {
using Bytes = std::vector<std::uint8_t>;

constexpr UINT BufferBytes = 4096;
// The CBV/SRV/UAV heap: t0-t5, b0, then u1-u2, as GraphicsSM67.hlsl numbers
// its slots.
constexpr UINT ResourceSlots = 9;
constexpr UINT TexSize = 8, TexMips = 4, RawSize = 4, MSSize = 4, MSSamples = 4,
               MSLayers = 2;
// The per-thread programmable offsets, including ones outside [-8, 7].
constexpr std::int32_t OffX[4] = {1, -2, 9, -9};
constexpr std::int32_t OffY[4] = {-1, 7, -8, 15};

HRESULT check(const char *What, HRESULT Result) {
  if (FAILED(Result))
    std::fprintf(stderr, "%s failed: 0x%08lx\n", What,
                 static_cast<unsigned long>(Result));
  return Result;
}

HRESULT pass(const std::string &Name, HRESULT Result) {
  if (SUCCEEDED(Result))
    std::printf("Graphics %s PASS\n", Name.c_str());
  else
    std::fprintf(stderr, "Graphics %s FAIL\n", Name.c_str());
  return Result;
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

float texel(UINT Mip, UINT X, UINT Y) { return float(1000 * Mip + X + 16 * Y); }
std::uint32_t utexel(UINT Mip, UINT X, UINT Y) {
  return 0x10000 * (Mip + 1) + X + 16 * Y;
}
std::uint16_t raw16(UINT X, UINT Y) {
  return std::uint16_t(0x8000 + X + 16 * Y);
}
std::uint64_t raw64(UINT X, UINT Y) {
  return std::uint64_t(0xaaaa0000u + X + 16 * Y) << 32 |
         (0x11110000u + X + 16 * Y);
}
std::uint32_t uintSample(UINT X, UINT Y, UINT S) {
  return 0xa0000 + 0x1000 * S + X + 16 * Y;
}
float floatSample(UINT X, UINT Y, UINT L, UINT S) {
  return float(100 * L + 10 * S + X + 4 * Y) + 0.5f;
}

/// The low four bits of a sample or load offset, sign extended.
std::int32_t wrap4(std::int32_t V) { return ((V & 15) ^ 8) - 8; }
UINT clampTo(std::int32_t V, UINT Size) {
  return UINT(std::clamp<std::int32_t>(V, 0, std::int32_t(Size) - 1));
}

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

HRESULT createTexture(ID3D12Device *Device, DXGI_FORMAT Format, UINT Size,
                      UINT16 Layers, UINT16 Mips, UINT Samples,
                      D3D12_RESOURCE_STATES State, D3D12_RESOURCE_FLAGS Flags,
                      ComPtr<ID3D12Resource> &Out) {
  D3D12_HEAP_PROPERTIES Properties{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  Desc.Width = Desc.Height = Size;
  Desc.DepthOrArraySize = Layers;
  Desc.MipLevels = Mips;
  Desc.Format = Format;
  Desc.SampleDesc.Count = Samples;
  Desc.Flags = Flags;
  return check("Create texture", Device->CreateCommittedResource(
                                     &Properties, D3D12_HEAP_FLAG_NONE, &Desc,
                                     State, nullptr, IID_PPV_ARGS(&Out)));
}

HRESULT upload(ID3D12Device *Device, const void *Data, size_t Size,
               ComPtr<ID3D12Resource> &Out) {
  HRESULT Result = createBuffer(Device, D3D12_HEAP_TYPE_UPLOAD, Size,
                                D3D12_RESOURCE_STATE_GENERIC_READ,
                                D3D12_RESOURCE_FLAG_NONE, Out);
  void *Mapped = nullptr;
  D3D12_RANGE Empty{0, 0};
  if (SUCCEEDED(Result))
    Result = check("Map upload", Out->Map(0, &Empty, &Mapped));
  if (FAILED(Result))
    return Result;
  std::memcpy(Mapped, Data, Size);
  Out->Unmap(0, nullptr);
  return S_OK;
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
  return check("Wait for SM 6.7 queue", Result);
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

struct Context {
  ID3D12Device *Device = nullptr;
  ID3D12CommandQueue *Queue = nullptr;
  std::wstring Prefix;
  std::deque<Bytes> Blobs;
  ComPtr<ID3D12RootSignature> Root;
  ComPtr<ID3D12DescriptorHeap> Resources, Samplers;
  ComPtr<ID3D12Resource> Constants, FloatTex, UintTex, Raw16Tex, Raw64Tex,
      MSUint, MSFloat;

  HRESULT shader(const wchar_t *Entry, D3D12_SHADER_BYTECODE &Out) {
    std::wstring Path = Prefix + L"-" + Entry + L".dxil";
    FILE *File = nullptr;
    if (_wfopen_s(&File, Path.c_str(), L"rb") || !File) {
      std::fprintf(stderr, "Open %ls failed\n", Path.c_str());
      return E_FAIL;
    }
    Bytes Data;
    unsigned char Buffer[4096];
    size_t Read;
    while ((Read = std::fread(Buffer, 1, sizeof(Buffer), File)) != 0)
      Data.insert(Data.end(), Buffer, Buffer + Read);
    std::fclose(File);
    if (Data.empty())
      return check("Read shader", E_FAIL);
    Blobs.push_back(std::move(Data));
    Out = {Blobs.back().data(), Blobs.back().size()};
    return S_OK;
  }

  /// A root UAV at u0, a table of t0-t5, b0 and u1-u2, and a table of s0-s3.
  HRESULT createRoot() {
    D3D12_DESCRIPTOR_RANGE1 Ranges[3]{};
    Ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV,           6, 0, 0,
                 D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE, 0};
    Ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_CBV,           1, 0, 0,
                 D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE, 6};
    Ranges[2] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV,           2, 1, 0,
                 D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE, 7};
    D3D12_DESCRIPTOR_RANGE1 SamplerRange{
        D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 4, 0, 0,
        D3D12_DESCRIPTOR_RANGE_FLAG_NONE,    0};
    D3D12_ROOT_PARAMETER1 Params[3]{};
    Params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    Params[0].Descriptor = {0, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    Params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    Params[1].DescriptorTable = {3, Ranges};
    Params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    Params[2].DescriptorTable = {1, &SamplerRange};
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC Desc{};
    Desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    Desc.Desc_1_1.NumParameters = 3;
    Desc.Desc_1_1.pParameters = Params;
    ComPtr<ID3DBlob> Blob, Error;
    HRESULT Result =
        check("Serialize SM 6.7 root",
              D3D12SerializeVersionedRootSignature(&Desc, &Blob, &Error));
    if (FAILED(Result)) {
      if (Error)
        std::fprintf(stderr, "%.*s\n", int(Error->GetBufferSize()),
                     static_cast<const char *>(Error->GetBufferPointer()));
      return Result;
    }
    return check("Create SM 6.7 root",
                 Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                             Blob->GetBufferSize(),
                                             IID_PPV_ARGS(&Root)));
  }

  /// Fills every mip of \p Texture through \p Fill(Mip, X, Y, Texel).
  HRESULT fill(ID3D12Resource *Texture, UINT TexelBytes,
               const std::function<void(UINT, UINT, UINT, void *)> &Fill) {
    D3D12_RESOURCE_DESC Desc = Texture->GetDesc();
    UINT Mips = Desc.MipLevels;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> Layouts(Mips);
    std::vector<UINT> Rows(Mips);
    std::vector<UINT64> RowBytes(Mips);
    UINT64 Total = 0;
    Device->GetCopyableFootprints(&Desc, 0, Mips, 0, Layouts.data(),
                                  Rows.data(), RowBytes.data(), &Total);
    Bytes Data(size_t(Total), 0);
    for (UINT M = 0; M < Mips; ++M)
      for (UINT Y = 0; Y < Rows[M]; ++Y)
        for (UINT X = 0; X < Layouts[M].Footprint.Width; ++X)
          Fill(M, X, Y,
               Data.data() + Layouts[M].Offset +
                   Y * Layouts[M].Footprint.RowPitch + TexelBytes * X);
    ComPtr<ID3D12Resource> Staging;
    ComPtr<ID3D12CommandAllocator> Allocator;
    ComPtr<ID3D12GraphicsCommandList> List;
    HRESULT Result = upload(Device, Data.data(), Data.size(), Staging);
    if (SUCCEEDED(Result))
      Result =
          check("CreateCommandAllocator",
                Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                               IID_PPV_ARGS(&Allocator)));
    if (SUCCEEDED(Result))
      Result = check("CreateCommandList",
                     Device->CreateCommandList(
                         0, D3D12_COMMAND_LIST_TYPE_DIRECT, Allocator.Get(),
                         nullptr, IID_PPV_ARGS(&List)));
    if (FAILED(Result))
      return Result;
    for (UINT M = 0; M < Mips; ++M) {
      D3D12_TEXTURE_COPY_LOCATION Dst{
          Texture, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      Dst.SubresourceIndex = M;
      D3D12_TEXTURE_COPY_LOCATION Src{Staging.Get(),
                                      D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      Src.PlacedFootprint = Layouts[M];
      List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
    }
    D3D12_RESOURCE_BARRIER Barrier =
        transition(Texture, D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    List->ResourceBarrier(1, &Barrier);
    Result = check("Close upload list", List->Close());
    if (FAILED(Result))
      return Result;
    ID3D12CommandList *Lists[] = {List.Get()};
    Queue->ExecuteCommandLists(1, Lists);
    return waitForQueue(Device, Queue);
  }

  HRESULT createResources() {
    std::int32_t ConstantWords[64]{};
    std::memcpy(ConstantWords, OffX, sizeof(OffX));
    std::memcpy(ConstantWords + 4, OffY, sizeof(OffY));
    const D3D12_RESOURCE_STATES Copy = D3D12_RESOURCE_STATE_COPY_DEST;
    const D3D12_RESOURCE_FLAGS None = D3D12_RESOURCE_FLAG_NONE;
    HRESULT Result =
        upload(Device, ConstantWords, sizeof(ConstantWords), Constants);
    if (SUCCEEDED(Result))
      Result = createTexture(Device, DXGI_FORMAT_R32_FLOAT, TexSize, 1, TexMips,
                             1, Copy, None, FloatTex);
    if (SUCCEEDED(Result))
      Result = createTexture(Device, DXGI_FORMAT_R32_UINT, TexSize, 1, TexMips,
                             1, Copy, None, UintTex);
    if (SUCCEEDED(Result))
      Result = createTexture(Device, DXGI_FORMAT_R16_UINT, RawSize, 1, 1, 1,
                             Copy, None, Raw16Tex);
    if (SUCCEEDED(Result))
      Result = createTexture(Device, DXGI_FORMAT_R32G32_UINT, RawSize, 1, 1, 1,
                             Copy, None, Raw64Tex);
    // The runtime still requires multisampled textures to be render targets.
    const D3D12_RESOURCE_STATES UAV = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    const D3D12_RESOURCE_FLAGS Unordered =
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (SUCCEEDED(Result))
      Result = createTexture(Device, DXGI_FORMAT_R32_UINT, MSSize, 1, 1,
                             MSSamples, UAV, Unordered, MSUint);
    if (SUCCEEDED(Result))
      Result = createTexture(Device, DXGI_FORMAT_R32_FLOAT, MSSize, MSLayers, 1,
                             MSSamples, UAV, Unordered, MSFloat);
    if (SUCCEEDED(Result))
      Result = fill(FloatTex.Get(), 4, [](UINT M, UINT X, UINT Y, void *T) {
        float V = texel(M, X, Y);
        std::memcpy(T, &V, 4);
      });
    if (SUCCEEDED(Result))
      Result = fill(UintTex.Get(), 4, [](UINT M, UINT X, UINT Y, void *T) {
        std::uint32_t V = utexel(M, X, Y);
        std::memcpy(T, &V, 4);
      });
    if (SUCCEEDED(Result))
      Result = fill(Raw16Tex.Get(), 2, [](UINT, UINT X, UINT Y, void *T) {
        std::uint16_t V = raw16(X, Y);
        std::memcpy(T, &V, 2);
      });
    if (SUCCEEDED(Result))
      Result = fill(Raw64Tex.Get(), 8, [](UINT, UINT X, UINT Y, void *T) {
        std::uint64_t V = raw64(X, Y);
        std::memcpy(T, &V, 8);
      });
    return Result;
  }

  HRESULT createViews() {
    D3D12_DESCRIPTOR_HEAP_DESC HeapDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, ResourceSlots,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    HRESULT Result = check(
        "Create resource heap",
        Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&Resources)));
    D3D12_DESCRIPTOR_HEAP_DESC SamplerDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 4,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    if (SUCCEEDED(Result))
      Result = check(
          "Create sampler heap",
          Device->CreateDescriptorHeap(&SamplerDesc, IID_PPV_ARGS(&Samplers)));
    if (FAILED(Result))
      return Result;
    UINT Step = Device->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE Base =
        Resources->GetCPUDescriptorHandleForHeapStart();
    auto Slot = [&](UINT I) {
      return D3D12_CPU_DESCRIPTOR_HANDLE{Base.ptr + SIZE_T(I) * Step};
    };
    Device->CreateShaderResourceView(FloatTex.Get(), nullptr, Slot(0));
    Device->CreateShaderResourceView(UintTex.Get(), nullptr, Slot(1));
    Device->CreateShaderResourceView(Raw16Tex.Get(), nullptr, Slot(2));
    Device->CreateShaderResourceView(Raw64Tex.Get(), nullptr, Slot(3));
    D3D12_SHADER_RESOURCE_VIEW_DESC MS{};
    MS.Format = DXGI_FORMAT_R32_UINT;
    MS.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
    MS.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    Device->CreateShaderResourceView(MSUint.Get(), &MS, Slot(4));
    MS.Format = DXGI_FORMAT_R32_FLOAT;
    MS.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
    MS.Texture2DMSArray = {0, MSLayers};
    Device->CreateShaderResourceView(MSFloat.Get(), &MS, Slot(5));
    D3D12_CONSTANT_BUFFER_VIEW_DESC CBV{Constants->GetGPUVirtualAddress(), 256};
    Device->CreateConstantBufferView(&CBV, Slot(6));
    D3D12_UNORDERED_ACCESS_VIEW_DESC UAV{};
    UAV.Format = DXGI_FORMAT_R32_UINT;
    UAV.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DMS;
    Device->CreateUnorderedAccessView(MSUint.Get(), nullptr, &UAV, Slot(7));
    UAV.Format = DXGI_FORMAT_R32_FLOAT;
    UAV.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DMSARRAY;
    UAV.Texture2DMSArray = {0, MSLayers};
    Device->CreateUnorderedAccessView(MSFloat.Get(), nullptr, &UAV, Slot(8));
    UINT SamplerStep = Device->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    D3D12_CPU_DESCRIPTOR_HANDLE SamplerBase =
        Samplers->GetCPUDescriptorHandleForHeapStart();
    const D3D12_FILTER Filters[4] = {
        D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_FILTER_MIN_MAG_MIP_LINEAR,
        D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT,
        D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT};
    for (UINT I = 0; I < 4; ++I) {
      D3D12_SAMPLER_DESC Sampler{};
      Sampler.Filter = Filters[I];
      Sampler.AddressU = Sampler.AddressV = Sampler.AddressW =
          D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
      Sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
      Sampler.MaxLOD = D3D12_FLOAT32_MAX;
      Device->CreateSampler(&Sampler, D3D12_CPU_DESCRIPTOR_HANDLE{
                                          SamplerBase.ptr + I * SamplerStep});
    }
    return S_OK;
  }

  HRESULT init() {
    HRESULT Result = createRoot();
    if (SUCCEEDED(Result))
      Result = createResources();
    if (SUCCEEDED(Result))
      Result = createViews();
    return Result;
  }

  HRESULT compute(const wchar_t *Entry, ComPtr<ID3D12PipelineState> &Out) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC Desc{};
    Desc.pRootSignature = Root.Get();
    HRESULT Result = shader(Entry, Desc.CS);
    if (FAILED(Result))
      return Result;
    return check("Create compute pipeline",
                 Device->CreateComputePipelineState(&Desc, IID_PPV_ARGS(&Out)));
  }

  /// A triangle pipeline with no render targets; the pixel shader writes the
  /// root UAV.
  HRESULT graphics(const wchar_t *VS, const wchar_t *PS,
                   ComPtr<ID3D12PipelineState> &Out) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc{};
    Desc.pRootSignature = Root.Get();
    HRESULT Result = shader(VS, Desc.VS);
    if (SUCCEEDED(Result))
      Result = shader(PS, Desc.PS);
    if (FAILED(Result))
      return Result;
    Desc.SampleMask = UINT_MAX;
    Desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    Desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    Desc.RasterizerState.DepthClipEnable = TRUE;
    Desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    Desc.SampleDesc.Count = 1;
    return check(
        "Create graphics pipeline",
        Device->CreateGraphicsPipelineState(&Desc, IID_PPV_ARGS(&Out)));
  }

  /// Runs \p Record with the root UAV bound to a zeroed buffer and both heaps
  /// and tables bound, and reads the buffer back into \p Out.
  HRESULT run(const std::function<void(ID3D12GraphicsCommandList *)> &Record,
              Bytes &Out) {
    Bytes Initial(BufferBytes, 0);
    ComPtr<ID3D12Resource> Source, Buffer, Readback;
    ComPtr<ID3D12CommandAllocator> Allocator;
    ComPtr<ID3D12GraphicsCommandList> List;
    HRESULT Result = upload(Device, Initial.data(), Initial.size(), Source);
    if (SUCCEEDED(Result))
      Result = createBuffer(Device, D3D12_HEAP_TYPE_DEFAULT, BufferBytes,
                            D3D12_RESOURCE_STATE_COPY_DEST,
                            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, Buffer);
    if (SUCCEEDED(Result))
      Result = createBuffer(Device, D3D12_HEAP_TYPE_READBACK, BufferBytes,
                            D3D12_RESOURCE_STATE_COPY_DEST,
                            D3D12_RESOURCE_FLAG_NONE, Readback);
    if (SUCCEEDED(Result))
      Result =
          check("CreateCommandAllocator",
                Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                               IID_PPV_ARGS(&Allocator)));
    if (SUCCEEDED(Result))
      Result = check("CreateCommandList",
                     Device->CreateCommandList(
                         0, D3D12_COMMAND_LIST_TYPE_DIRECT, Allocator.Get(),
                         nullptr, IID_PPV_ARGS(&List)));
    if (FAILED(Result))
      return Result;
    List->CopyBufferRegion(Buffer.Get(), 0, Source.Get(), 0, BufferBytes);
    D3D12_RESOURCE_BARRIER Barrier =
        transition(Buffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    List->ResourceBarrier(1, &Barrier);
    ID3D12DescriptorHeap *Heaps[] = {Resources.Get(), Samplers.Get()};
    List->SetDescriptorHeaps(2, Heaps);
    D3D12_GPU_DESCRIPTOR_HANDLE Table =
        Resources->GetGPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE SamplerTable =
        Samplers->GetGPUDescriptorHandleForHeapStart();
    List->SetComputeRootSignature(Root.Get());
    List->SetComputeRootUnorderedAccessView(0, Buffer->GetGPUVirtualAddress());
    List->SetComputeRootDescriptorTable(1, Table);
    List->SetComputeRootDescriptorTable(2, SamplerTable);
    List->SetGraphicsRootSignature(Root.Get());
    List->SetGraphicsRootUnorderedAccessView(0, Buffer->GetGPUVirtualAddress());
    List->SetGraphicsRootDescriptorTable(1, Table);
    List->SetGraphicsRootDescriptorTable(2, SamplerTable);
    D3D12_VIEWPORT Viewport{0, 0, 4, 4, 0, 1};
    D3D12_RECT Scissor{0, 0, 4, 4};
    List->RSSetViewports(1, &Viewport);
    List->RSSetScissorRects(1, &Scissor);
    List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    Record(List.Get());
    Barrier = transition(Buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                         D3D12_RESOURCE_STATE_COPY_SOURCE);
    List->ResourceBarrier(1, &Barrier);
    List->CopyBufferRegion(Readback.Get(), 0, Buffer.Get(), 0, BufferBytes);
    Result = check("Close SM 6.7 list", List->Close());
    if (FAILED(Result))
      return Result;
    ID3D12CommandList *Lists[] = {List.Get()};
    Queue->ExecuteCommandLists(1, Lists);
    Result = waitForQueue(Device, Queue);
    if (SUCCEEDED(Result))
      Result = check("Device health", Device->GetDeviceRemovedReason());
    void *Mapped = nullptr;
    D3D12_RANGE Range{0, BufferBytes};
    if (SUCCEEDED(Result))
      Result = check("Map readback", Readback->Map(0, &Range, &Mapped));
    if (FAILED(Result))
      return Result;
    auto *Data = static_cast<const std::uint8_t *>(Mapped);
    Out.assign(Data, Data + BufferBytes);
    D3D12_RANGE Written{0, 0};
    Readback->Unmap(0, &Written);
    return S_OK;
  }

  HRESULT dispatch(const wchar_t *Entry, Bytes &Out) {
    ComPtr<ID3D12PipelineState> Pipeline;
    HRESULT Result = compute(Entry, Pipeline);
    if (FAILED(Result))
      return Result;
    return run(
        [&](ID3D12GraphicsCommandList *List) {
          List->SetPipelineState(Pipeline.Get());
          List->Dispatch(1, 1, 1);
        },
        Out);
  }

  HRESULT draw(const wchar_t *VS, const wchar_t *PS, Bytes &Out) {
    ComPtr<ID3D12PipelineState> Pipeline;
    HRESULT Result = graphics(VS, PS, Pipeline);
    if (FAILED(Result))
      return Result;
    return run(
        [&](ID3D12GraphicsCommandList *List) {
          List->SetPipelineState(Pipeline.Get());
          List->DrawInstanced(3, 1, 0, 0);
        },
        Out);
  }
};

/// Compares words of \p Got at \p Offset with \p Want, reporting the first
/// few mismatches.
struct Checker {
  std::string Name;
  unsigned Mismatches = 0;

  bool fail() { return Mismatches++ < 16; }
  void word(const Bytes &Got, size_t Offset, std::uint32_t Want,
            const char *What) {
    std::uint32_t Value = get<std::uint32_t>(Got, Offset);
    if (Value != Want && fail())
      std::fprintf(stderr, "%s %s at %zu: got 0x%08x want 0x%08x\n",
                   Name.c_str(), What, Offset, Value, Want);
  }
  void wide(const Bytes &Got, size_t Offset, std::uint64_t Want,
            const char *What) {
    std::uint64_t Value = get<std::uint64_t>(Got, Offset);
    if (Value != Want && fail())
      std::fprintf(stderr, "%s %s at %zu: got 0x%016llx want 0x%016llx\n",
                   Name.c_str(), What, Offset,
                   static_cast<unsigned long long>(Value),
                   static_cast<unsigned long long>(Want));
  }
  void half(const Bytes &Got, size_t Offset, std::uint16_t Want,
            const char *What) {
    std::uint16_t Value = get<std::uint16_t>(Got, Offset);
    if (Value != Want && fail())
      std::fprintf(stderr, "%s %s at %zu: got 0x%04x want 0x%04x\n",
                   Name.c_str(), What, Offset, Value, Want);
  }
  HRESULT result() { return pass(Name, Mismatches ? E_FAIL : S_OK); }
};

/// The texel coordinates Gather reads, in its (-x,+y), (+x,+y), (+x,-y),
/// (-x,-y) component order, for the corner whose top-left texel is (X, Y).
void gatherTexels(std::int32_t X, std::int32_t Y, UINT Size, UINT (&TX)[4],
                  UINT (&TY)[4]) {
  UINT X0 = clampTo(X, Size), X1 = clampTo(X + 1, Size);
  UINT Y0 = clampTo(Y, Size), Y1 = clampTo(Y + 1, Size);
  const UINT XS[4] = {X0, X1, X1, X0}, YS[4] = {Y1, Y1, Y0, Y0};
  std::copy(XS, XS + 4, TX);
  std::copy(YS, YS + 4, TY);
}

//===----------------------------------------------------------------------===//
// sm67-texture-ops
//===----------------------------------------------------------------------===//

HRESULT exerciseTextureOps(Context &Ctx) {
  Bytes Got, Half;
  HRESULT Result = Ctx.dispatch(L"TexOpsCS", Got);
  if (SUCCEEDED(Result))
    Result = Ctx.dispatch(L"HalfRawCS", Half);
  if (FAILED(Result))
    return pass("sm67-texture-ops", Result);
  Checker C{"sm67-texture-ops"};
  for (UINT I = 0; I < 4; ++I) {
    size_t Base = 256 * I;
    std::int32_t WX = wrap4(OffX[I]), WY = wrap4(OffY[I]);
    // Point sampling at the centre of texel (3, 3) of mip 0.
    UINT SX = clampTo(3 + WX, TexSize), SY = clampTo(3 + WY, TexSize);
    C.word(Got, Base + 0, bits(texel(0, SX, SY)), "offset SampleLevel");
    bool Inside = 3 + WX >= 0 && 3 + WX < 8 && 3 + WY >= 0 && 3 + WY < 8;
    C.word(Got, Base + 4, Inside ? bits(texel(0, 3 + WX, 3 + WY)) : 0,
           "offset Load");
    C.word(Got, Base + 8, bits(texel(0, SX, SY)), "offset SampleGrad");
    // Gather offsets keep six bits, so these are not wrapped.
    UINT TX[4], TY[4];
    gatherTexels(3 + OffX[I], 3 + OffY[I], TexSize, TX, TY);
    for (UINT K = 0; K < 4; ++K) {
      C.word(Got, Base + 12 + 4 * K, bits(texel(0, TX[K], TY[K])),
             "offset Gather");
      C.word(Got, Base + 60 + 4 * K, utexel(0, TX[K], TY[K]),
             "offset GatherRaw");
    }
    // Mip 1 is 4x4: the centre of mip-0 texel (3, 3) is in texel (1, 1).
    float Level1 =
        texel(1, clampTo(1 + WX, TexSize / 2), clampTo(1 + WY, TexSize / 2));
    C.word(Got, Base + 28, bits(1013.0f + 2 * I <= Level1 ? 1.0f : 0.0f),
           "offset SampleCmpLevel");
    // The corner of texels 51, 52, 67 and 68 weighs each a quarter.
    float Ref = 50.0f + 6 * I;
    float Passed = 0;
    for (float T : {51.0f, 52.0f, 67.0f, 68.0f})
      Passed += Ref <= T ? 0.25f : 0.0f;
    C.word(Got, Base + 32, bits(Passed), "linear SampleCmpLevel");
    C.word(Got, Base + 36, bits(I == 0 ? 1.0f : 0.0f), "mip 2 SampleCmpLevel");
    C.word(Got, Base + 40, utexel(1, 1, 1), "uint SampleLevel");
    C.word(Got, Base + 44, utexel(0, SX, SY), "uint offset SampleLevel");
    // Two texels per thread step select mip 1.
    C.word(Got, Base + 48, utexel(1, 1, 1), "uint SampleGrad");
    // Compute derivatives of a uniform coordinate are zero, selecting mip 0.
    C.word(Got, Base + 52, utexel(0, 3, 3), "uint Sample");
    C.word(Got, Base + 56, utexel(0, 3, 3), "uint SampleBias");
    // The centre of the 4x4 raw textures is the corner of texels (1, 1) and
    // (2, 2).
    UINT RX[4], RY[4], OX[4], OY[4];
    gatherTexels(1, 1, RawSize, RX, RY);
    gatherTexels(1 + OffX[I], 1 + OffY[I], RawSize, OX, OY);
    for (UINT K = 0; K < 4; ++K) {
      C.wide(Got, Base + 80 + 8 * K, raw64(RX[K], RY[K]), "GatherRaw 64");
      C.wide(Got, Base + 112 + 8 * K, raw64(OX[K], OY[K]),
             "offset GatherRaw 64");
      C.half(Half, 1024 + 8 * I + 2 * K, raw16(OX[K], OY[K]),
             "offset GatherRaw 16");
    }
  }
  return C.result();
}

//===----------------------------------------------------------------------===//
// sm67-msaa-uav
//===----------------------------------------------------------------------===//

HRESULT exerciseMSAAUAV(Context &Ctx) {
  ComPtr<ID3D12PipelineState> Write, Read;
  HRESULT Result = Ctx.compute(L"MSAAWriteCS", Write);
  if (SUCCEEDED(Result))
    Result = Ctx.compute(L"MSAAReadCS", Read);
  Bytes Got;
  if (SUCCEEDED(Result))
    Result = Ctx.run(
        [&](ID3D12GraphicsCommandList *List) {
          List->SetPipelineState(Write.Get());
          List->Dispatch(1, 1, 1);
          D3D12_RESOURCE_BARRIER Barriers[3] = {
              transition(Ctx.MSUint.Get(),
                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
              transition(Ctx.MSFloat.Get(),
                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)};
          Barriers[2].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
          List->ResourceBarrier(3, Barriers);
          List->SetPipelineState(Read.Get());
          List->Dispatch(1, 1, 1);
          for (UINT I = 0; I < 2; ++I)
            std::swap(Barriers[I].Transition.StateBefore,
                      Barriers[I].Transition.StateAfter);
          List->ResourceBarrier(2, Barriers);
        },
        Got);
  if (FAILED(Result))
    return pass("sm67-msaa-uav", Result);
  Checker C{"sm67-msaa-uav"};
  for (UINT Y = 0; Y < MSSize; ++Y)
    for (UINT X = 0; X < MSSize; ++X) {
      size_t Base = 64 * (X + 4 * Y);
      UINT NX = 3 - X, NY = 3 - Y;
      for (UINT S = 0; S < MSSamples; ++S) {
        C.word(Got, Base + 4 * S, uintSample(NX, NY, S), "RWTexture2DMS Load");
        C.word(Got, 2048 + Base + 4 * S, uintSample(X, Y, S),
               "Texture2DMS Load");
        for (UINT L = 0; L < MSLayers; ++L) {
          size_t Offset = Base + 16 + 4 * (2 * S + L);
          C.word(Got, Offset, bits(floatSample(NX, NY, L, S)),
                 "RWTexture2DMSArray sample");
          C.word(Got, 2048 + Offset, bits(floatSample(X, Y, L, S)),
                 "Texture2DMSArray Load");
        }
      }
    }
  for (UINT K = 0; K < 3; ++K)
    C.word(Got, 1024 + 4 * K, K < 2 ? MSSize : MSSamples,
           "RWTexture2DMS GetDimensions");
  const std::uint32_t ArrayDims[4] = {MSSize, MSSize, MSLayers, MSSamples};
  for (UINT K = 0; K < 4; ++K)
    C.word(Got, 1036 + 4 * K, ArrayDims[K], "RWTexture2DMSArray GetDimensions");
  return C.result();
}

//===----------------------------------------------------------------------===//
// sm67-quad-vote
//===----------------------------------------------------------------------===//

HRESULT exerciseQuadVote(Context &Ctx) {
  Bytes Compute, Pixels, Helpers;
  HRESULT Result = Ctx.dispatch(L"QuadVoteCS", Compute);
  if (SUCCEEDED(Result))
    Result = Ctx.draw(L"FullVS", L"QuadVotePS", Pixels);
  if (SUCCEEDED(Result))
    Result = Ctx.draw(L"HelperVS", L"QuadHelperPS", Helpers);
  if (FAILED(Result))
    return pass("sm67-quad-vote", Result);
  Checker C{"sm67-quad-vote"};
  auto Vote = [](const bool (&A)[4], const bool (&B)[4]) {
    bool Any = A[0] || A[1] || A[2] || A[3];
    bool All = B[0] && B[1] && B[2] && B[3];
    return std::uint32_t(Any) | std::uint32_t(All) << 1;
  };
  for (UINT Q = 0; Q < 4; ++Q) {
    bool A[4], B[4];
    for (UINT L = 0; L < 4; ++L) {
      UINT I = 4 * Q + L;
      A[L] = I == 1 || I == 6 || I == 14;
      B[L] = I != 9 && I != 13;
    }
    for (UINT L = 0; L < 4; ++L)
      C.word(Compute, 4 * (4 * Q + L), Vote(A, B), "compute vote");
  }
  for (UINT QY = 0; QY < 2; ++QY)
    for (UINT QX = 0; QX < 2; ++QX) {
      bool A[4], B[4];
      for (UINT L = 0; L < 4; ++L) {
        UINT X = 2 * QX + (L & 1), Y = 2 * QY + L / 2;
        A[L] = (X == 1 && Y == 2) || (X == 3 && Y == 0);
        B[L] = !(X == 0 && Y == 3);
      }
      for (UINT L = 0; L < 4; ++L) {
        UINT X = 2 * QX + (L & 1), Y = 2 * QY + L / 2;
        C.word(Pixels, 256 + 4 * (X + 4 * Y), Vote(A, B), "pixel vote");
      }
    }
  // Quad votes include helper lanes; their stores are discarded.
  C.word(Helpers, 512, 0x105, "helper quad vote");
  for (size_t Offset = 516; Offset < 576; Offset += 4)
    C.word(Helpers, Offset, 0, "helper lane store");
  return C.result();
}

//===----------------------------------------------------------------------===//
// sm67-helper-lanes
//===----------------------------------------------------------------------===//

HRESULT exerciseHelperLanes(Context &Ctx) {
  Bytes Exclude, Include;
  HRESULT Result = Ctx.draw(L"HelperVS", L"ExcludePS", Exclude);
  if (SUCCEEDED(Result))
    Result = Ctx.draw(L"HelperVS", L"IncludePS", Include);
  if (FAILED(Result))
    return pass("sm67-helper-lanes", Result);
  Checker C{"sm67-helper-lanes"};
  // Only pixel (0, 0), quad lane 0, is covered.
  const std::uint32_t Excluded[6] = {1, 0, 0, 0, 0, 1};
  const std::uint32_t Included[6] = {4, 3, 1, 0xe, 0, 1};
  const char *What[6] = {"WaveActiveCountBits", "WaveActiveSum",
                         "WaveActiveAnyTrue",   "WaveActiveBallot",
                         "WavePrefixCountBits", "WaveIsFirstLane"};
  for (UINT K = 0; K < 6; ++K) {
    C.word(Exclude, 4 * K, Excluded[K], What[K]);
    C.word(Include, 32 + 4 * K, Included[K], What[K]);
  }
  return C.result();
}

struct ModeEntry {
  const wchar_t *Name;
  HRESULT (*Run)(Context &);
};

const ModeEntry Modes[] = {
    {L"sm67-texture-ops", exerciseTextureOps},
    {L"sm67-msaa-uav", exerciseMSAAUAV},
    {L"sm67-quad-vote", exerciseQuadVote},
    {L"sm67-helper-lanes", exerciseHelperLanes},
};
} // namespace

bool isGraphicsSM67Mode(const wchar_t *Mode) {
  for (const ModeEntry &M : Modes)
    if (std::wcscmp(Mode, M.Name) == 0)
      return true;
  return false;
}

HRESULT exerciseGraphicsSM67(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                             const wchar_t *Mode, const wchar_t *Prefix) {
  Context Ctx;
  Ctx.Device = Device;
  Ctx.Queue = Queue;
  Ctx.Prefix = Prefix;
  HRESULT Result = Ctx.init();
  if (FAILED(Result))
    return pass("sm67 setup", Result);
  for (const ModeEntry &M : Modes)
    if (std::wcscmp(Mode, M.Name) == 0)
      return M.Run(Ctx);
  return E_INVALIDARG;
}
