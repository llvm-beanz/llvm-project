//===- WarpGraphicsSM66Probe.cpp - Shader model 6.6 probe -----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Public-API checks of the operations shader model 6.6 adds, shared by the
// owned and stock WARP probes: register-bound resources
// (CreateHandleFromBinding and AnnotateHandle), ResourceDescriptorHeap and
// SamplerDescriptorHeap, 64-bit atomics, pack and unpack, IsHelperLane, the
// WaveSize attribute, derivatives and implicit-LOD sampling in compute, mesh
// and amplification shaders, and the bitwise float atomics. The shaders in
// GraphicsSM66.hlsl write their results to the root UAV and the expected values
// come from an analytic model.
//
//===----------------------------------------------------------------------===//

#include <windows.h>

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

bool isGraphicsSM66Mode(const wchar_t *Mode);
HRESULT exerciseGraphicsSM66(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                             const wchar_t *Mode, const wchar_t *Prefix);

namespace {
using Bytes = std::vector<std::uint8_t>;

constexpr UINT BufferBytes = 4096;
constexpr UINT InputWords = 256;
// The CBV/SRV/UAV heap: t0-t3, b0, then u1-u8, as GraphicsSM66.hlsl numbers
// its slots.
constexpr UINT ResourceSlots = 13;
constexpr UINT MipSize = 8, MipLevels = 4;
constexpr std::uint32_t K0[4] = {7, 11, 13, 17};
constexpr float K1[4] = {0.25f, 0.5f, 0.75f, 1.0f};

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

std::uint32_t inputWord(UINT I) {
  if (I == 48)
    return 0;
  if (I == 49)
    return 1;
  return 0x1000 + I * 0x11;
}

float texel(UINT Mip, UINT X, UINT Y) { return float(1000 * Mip + X + 16 * Y); }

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

HRESULT createTexture(ID3D12Device *Device, DXGI_FORMAT Format, UINT Width,
                      UINT Height, UINT16 Mips, D3D12_RESOURCE_STATES State,
                      D3D12_RESOURCE_FLAGS Flags, ComPtr<ID3D12Resource> &Out) {
  D3D12_HEAP_PROPERTIES Properties{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  Desc.Width = Width;
  Desc.Height = Height;
  Desc.DepthOrArraySize = 1;
  Desc.MipLevels = Mips;
  Desc.Format = Format;
  Desc.SampleDesc.Count = 1;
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
  return check("Wait for SM 6.6 queue", Result);
}

// A pipeline state stream; each subobject is pointer aligned, like
// CD3DX12_PIPELINE_STATE_STREAM_SUBOBJECT.
class Stream {
public:
  template <typename T>
  void add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, const T &Value) {
    size_t Start = Data.size();
    size_t Offset = (Start + sizeof(Type) + alignof(T) - 1) & ~(alignof(T) - 1);
    size_t End = (Offset + sizeof(T) + 7) & ~size_t(7);
    Data.resize(End);
    std::memcpy(Data.data() + Start, &Type, sizeof(Type));
    std::memcpy(Data.data() + Offset, &Value, sizeof(T));
  }
  D3D12_PIPELINE_STATE_STREAM_DESC desc() {
    Storage.assign((Data.size() + 7) / 8, 0);
    std::memcpy(Storage.data(), Data.data(), Data.size());
    return {Data.size(), Storage.data()};
  }

private:
  std::vector<unsigned char> Data;
  std::vector<std::uint64_t> Storage;
};

struct Context {
  ID3D12Device *Device = nullptr;
  ID3D12CommandQueue *Queue = nullptr;
  std::wstring Prefix;
  std::deque<Bytes> Blobs;
  ComPtr<ID3D12RootSignature> Root;
  ComPtr<ID3D12DescriptorHeap> Resources, Samplers;
  ComPtr<ID3D12Resource> Input, Constants, MipTex, Tex64, Buf64, Struct64,
      FloatTex, FloatBuf, Scratch;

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

  /// A root UAV at u0, a table of t0-t3, b0 and u1-u8, and a table of s0-s1,
  /// with both heaps directly indexed.
  HRESULT createRoot() {
    D3D12_DESCRIPTOR_RANGE1 Ranges[3]{};
    Ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV,           4, 0, 0,
                 D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE, 0};
    Ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_CBV,           1, 0, 0,
                 D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE, 4};
    Ranges[2] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV,           8, 1, 0,
                 D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE, 5};
    D3D12_DESCRIPTOR_RANGE1 SamplerRange{
        D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 2, 0, 0,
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
    Desc.Desc_1_1.Flags =
        D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
        D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
        D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED;
    ComPtr<ID3DBlob> Blob, Error;
    HRESULT Result =
        check("Serialize SM 6.6 root",
              D3D12SerializeVersionedRootSignature(&Desc, &Blob, &Error));
    if (FAILED(Result)) {
      if (Error)
        std::fprintf(stderr, "%.*s\n", int(Error->GetBufferSize()),
                     static_cast<const char *>(Error->GetBufferPointer()));
      return Result;
    }
    return check("Create SM 6.6 root",
                 Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                             Blob->GetBufferSize(),
                                             IID_PPV_ARGS(&Root)));
  }

  HRESULT createResources() {
    std::uint32_t Words[InputWords];
    for (UINT I = 0; I < InputWords; ++I)
      Words[I] = inputWord(I);
    std::uint8_t ConstantBytes[256]{};
    std::memcpy(ConstantBytes, K0, sizeof(K0));
    std::memcpy(ConstantBytes + 16, K1, sizeof(K1));
    const D3D12_RESOURCE_STATES UAV = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    const D3D12_RESOURCE_FLAGS Unordered =
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    HRESULT Result = upload(Device, Words, sizeof(Words), Input);
    if (SUCCEEDED(Result))
      Result = upload(Device, ConstantBytes, sizeof(ConstantBytes), Constants);
    if (SUCCEEDED(Result))
      Result = createTexture(Device, DXGI_FORMAT_R32_FLOAT, MipSize, MipSize,
                             MipLevels, D3D12_RESOURCE_STATE_COPY_DEST,
                             D3D12_RESOURCE_FLAG_NONE, MipTex);
    if (SUCCEEDED(Result))
      Result = createTexture(Device, DXGI_FORMAT_R32G32_UINT, 4, 2, 1, UAV,
                             Unordered, Tex64);
    if (SUCCEEDED(Result))
      Result = createBuffer(Device, D3D12_HEAP_TYPE_DEFAULT, 64, UAV, Unordered,
                            Buf64);
    if (SUCCEEDED(Result))
      Result = createBuffer(Device, D3D12_HEAP_TYPE_DEFAULT, 32, UAV, Unordered,
                            Struct64);
    if (SUCCEEDED(Result))
      Result = createTexture(Device, DXGI_FORMAT_R32_FLOAT, 4, 1, 1, UAV,
                             Unordered, FloatTex);
    if (SUCCEEDED(Result))
      Result = createBuffer(Device, D3D12_HEAP_TYPE_DEFAULT, 16, UAV, Unordered,
                            FloatBuf);
    if (SUCCEEDED(Result))
      Result = createBuffer(Device, D3D12_HEAP_TYPE_DEFAULT, 256, UAV,
                            Unordered, Scratch);
    if (FAILED(Result))
      return Result;
    return uploadMips();
  }

  /// Fills mip M of MipTex with texel(M, X, Y).
  HRESULT uploadMips() {
    D3D12_RESOURCE_DESC Desc = MipTex->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT Layouts[MipLevels];
    UINT Rows[MipLevels];
    UINT64 RowBytes[MipLevels], Total = 0;
    Device->GetCopyableFootprints(&Desc, 0, MipLevels, 0, Layouts, Rows,
                                  RowBytes, &Total);
    Bytes Data(size_t(Total), 0);
    for (UINT M = 0; M < MipLevels; ++M)
      for (UINT Y = 0; Y < Rows[M]; ++Y)
        for (UINT X = 0; X < Layouts[M].Footprint.Width; ++X) {
          float Value = texel(M, X, Y);
          std::memcpy(Data.data() + Layouts[M].Offset +
                          Y * Layouts[M].Footprint.RowPitch + 4 * X,
                      &Value, 4);
        }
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
    for (UINT M = 0; M < MipLevels; ++M) {
      D3D12_TEXTURE_COPY_LOCATION Dst{
          MipTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      Dst.SubresourceIndex = M;
      D3D12_TEXTURE_COPY_LOCATION Src{Staging.Get(),
                                      D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      Src.PlacedFootprint = Layouts[M];
      List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
    }
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Transition = {MipTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          D3D12_RESOURCE_STATE_COPY_DEST,
                          D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE};
    List->ResourceBarrier(1, &Barrier);
    Result = check("Close upload list", List->Close());
    if (FAILED(Result))
      return Result;
    ID3D12CommandList *Lists[] = {List.Get()};
    Queue->ExecuteCommandLists(1, Lists);
    return waitForQueue(Device, Queue);
  }

  HRESULT createViews() {
    D3D12_DESCRIPTOR_HEAP_DESC HeapDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, ResourceSlots,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    HRESULT Result = check(
        "Create resource heap",
        Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&Resources)));
    D3D12_DESCRIPTOR_HEAP_DESC SamplerDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 2,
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
    auto BufferSRV = [&](UINT I, DXGI_FORMAT Format, UINT Count, UINT Stride,
                         D3D12_BUFFER_SRV_FLAGS Flags) {
      D3D12_SHADER_RESOURCE_VIEW_DESC View{};
      View.Format = Format;
      View.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
      View.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      View.Buffer = {0, Count, Stride, Flags};
      Device->CreateShaderResourceView(Input.Get(), &View, Slot(I));
    };
    BufferSRV(0, DXGI_FORMAT_R32_TYPELESS, InputWords, 0,
              D3D12_BUFFER_SRV_FLAG_RAW);
    BufferSRV(1, DXGI_FORMAT_UNKNOWN, InputWords / 2, 8,
              D3D12_BUFFER_SRV_FLAG_NONE);
    BufferSRV(2, DXGI_FORMAT_R32_UINT, InputWords, 0,
              D3D12_BUFFER_SRV_FLAG_NONE);
    Device->CreateShaderResourceView(MipTex.Get(), nullptr, Slot(3));
    D3D12_CONSTANT_BUFFER_VIEW_DESC CBV{Constants->GetGPUVirtualAddress(), 256};
    Device->CreateConstantBufferView(&CBV, Slot(4));
    auto TextureUAV = [&](UINT I, ID3D12Resource *Resource,
                          DXGI_FORMAT Format) {
      D3D12_UNORDERED_ACCESS_VIEW_DESC View{};
      View.Format = Format;
      View.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
      Device->CreateUnorderedAccessView(Resource, nullptr, &View, Slot(I));
    };
    auto BufferUAV = [&](UINT I, ID3D12Resource *Resource, DXGI_FORMAT Format,
                         UINT Count, UINT Stride,
                         D3D12_BUFFER_UAV_FLAGS Flags) {
      D3D12_UNORDERED_ACCESS_VIEW_DESC View{};
      View.Format = Format;
      View.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
      View.Buffer = {0, Count, Stride, 0, Flags};
      Device->CreateUnorderedAccessView(Resource, nullptr, &View, Slot(I));
    };
    // Tex64 and Buf64 each have a uint64_t view and a uint2 view.
    TextureUAV(5, Tex64.Get(), DXGI_FORMAT_R32G32_UINT);
    TextureUAV(6, Tex64.Get(), DXGI_FORMAT_R32G32_UINT);
    BufferUAV(7, Buf64.Get(), DXGI_FORMAT_R32G32_UINT, 8, 0,
              D3D12_BUFFER_UAV_FLAG_NONE);
    BufferUAV(8, Buf64.Get(), DXGI_FORMAT_R32G32_UINT, 8, 0,
              D3D12_BUFFER_UAV_FLAG_NONE);
    BufferUAV(9, Struct64.Get(), DXGI_FORMAT_UNKNOWN, 4, 8,
              D3D12_BUFFER_UAV_FLAG_NONE);
    TextureUAV(10, FloatTex.Get(), DXGI_FORMAT_R32_FLOAT);
    BufferUAV(11, FloatBuf.Get(), DXGI_FORMAT_UNKNOWN, 4, 4,
              D3D12_BUFFER_UAV_FLAG_NONE);
    BufferUAV(12, Scratch.Get(), DXGI_FORMAT_R32_TYPELESS, 64, 0,
              D3D12_BUFFER_UAV_FLAG_RAW);
    UINT SamplerStep = Device->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    D3D12_CPU_DESCRIPTOR_HANDLE SamplerBase =
        Samplers->GetCPUDescriptorHandleForHeapStart();
    D3D12_FILTER Filters[2] = {D3D12_FILTER_MIN_MAG_MIP_POINT,
                               D3D12_FILTER_MIN_MAG_MIP_LINEAR};
    for (UINT I = 0; I < 2; ++I) {
      D3D12_SAMPLER_DESC Sampler{};
      Sampler.Filter = Filters[I];
      Sampler.AddressU = Sampler.AddressV = Sampler.AddressW =
          D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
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

  HRESULT compute(const wchar_t *Entry, ComPtr<ID3D12PipelineState> &Out,
                  bool Quiet = false) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC Desc{};
    Desc.pRootSignature = Root.Get();
    HRESULT Result = shader(Entry, Desc.CS);
    if (FAILED(Result))
      return Result;
    Result = Device->CreateComputePipelineState(&Desc, IID_PPV_ARGS(&Out));
    return Quiet ? Result : check("Create compute pipeline", Result);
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

  /// A mesh pipeline with no pixel shader and no render targets.
  HRESULT mesh(const wchar_t *AS, const wchar_t *MS,
               ComPtr<ID3D12PipelineState> &Out) {
    ComPtr<ID3D12Device2> Device2;
    HRESULT Result =
        check("ID3D12Device2", Device->QueryInterface(IID_PPV_ARGS(&Device2)));
    D3D12_SHADER_BYTECODE ASCode{}, MSCode{};
    if (SUCCEEDED(Result) && AS)
      Result = shader(AS, ASCode);
    if (SUCCEEDED(Result))
      Result = shader(MS, MSCode);
    if (FAILED(Result))
      return Result;
    D3D12_RASTERIZER_DESC Raster{};
    Raster.FillMode = D3D12_FILL_MODE_SOLID;
    Raster.CullMode = D3D12_CULL_MODE_NONE;
    Raster.DepthClipEnable = TRUE;
    D3D12_DEPTH_STENCIL_DESC1 Depth{};
    D3D12_BLEND_DESC Blend{};
    Blend.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    D3D12_RT_FORMAT_ARRAY Formats{};
    Stream S;
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, Root.Get());
    if (AS)
      S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS, ASCode);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, MSCode);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, Blend);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, UINT_MAX);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, Raster);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1, Depth);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, Formats);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT,
          DXGI_FORMAT_UNKNOWN);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC,
          DXGI_SAMPLE_DESC{1, 0});
    D3D12_PIPELINE_STATE_STREAM_DESC Desc = S.desc();
    return check("Create mesh pipeline",
                 Device2->CreatePipelineState(&Desc, IID_PPV_ARGS(&Out)));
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
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Transition = {Buffer.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          D3D12_RESOURCE_STATE_COPY_DEST,
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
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
    Barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    Barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    List->ResourceBarrier(1, &Barrier);
    List->CopyBufferRegion(Readback.Get(), 0, Buffer.Get(), 0, BufferBytes);
    Result = check("Close SM 6.6 list", List->Close());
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

  /// Draws one triangle over the 4x4 viewport.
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

  HRESULT dispatchMesh(const wchar_t *AS, const wchar_t *MS, Bytes &Out) {
    ComPtr<ID3D12PipelineState> Pipeline;
    HRESULT Result = mesh(AS, MS, Pipeline);
    if (FAILED(Result))
      return Result;
    return run(
        [&](ID3D12GraphicsCommandList *List) {
          ComPtr<ID3D12GraphicsCommandList6> List6;
          if (FAILED(List->QueryInterface(IID_PPV_ARGS(&List6))))
            return;
          List6->SetPipelineState(Pipeline.Get());
          List6->DispatchMesh(1, 1, 1);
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
  /// Four threads each exchanged one of \p Values into a location holding
  /// \p Initial: the originals and the final value are a permutation of the
  /// initial value and the four values.
  template <typename T>
  void exchanged(const std::vector<T> &Originals, T Final, T Initial,
                 std::vector<T> Values, const char *What) {
    std::vector<T> Got = Originals;
    Got.push_back(Final);
    Values.push_back(Initial);
    std::sort(Got.begin(), Got.end());
    std::sort(Values.begin(), Values.end());
    if (Got != Values && fail())
      std::fprintf(stderr,
                   "%s %s: the originals and final value are not a "
                   "permutation of the stored values\n",
                   Name.c_str(), What);
  }
  /// Four threads compare-exchanged against \p Initial: exactly one saw it
  /// and the rest saw the winner's value, which is one of \p Values.
  template <typename T>
  void compared(const std::vector<T> &Originals, T Final, T Initial,
                const std::vector<T> &Values, const char *What) {
    bool Valid =
        std::find(Values.begin(), Values.end(), Final) != Values.end() &&
        std::count(Originals.begin(), Originals.end(), Initial) == 1 &&
        std::count(Originals.begin(), Originals.end(), Final) ==
            std::ptrdiff_t(Originals.size()) - 1;
    if (!Valid && fail())
      std::fprintf(stderr, "%s %s: not a single compare-exchange winner\n",
                   Name.c_str(), What);
  }
  /// A float result; derivatives of equal values may be either zero.
  void real(const Bytes &Got, size_t Offset, float Want, const char *What) {
    float Value = get<float>(Got, Offset);
    if (Value != Want && fail())
      std::fprintf(stderr, "%s %s at %zu: got %g want %g\n", Name.c_str(), What,
                   Offset, Value, Want);
  }
  HRESULT result() { return pass(Name, Mismatches ? E_FAIL : S_OK); }
};

//===----------------------------------------------------------------------===//
// sm66-handles and sm66-heap
//===----------------------------------------------------------------------===//

void checkReads(Checker &C, const Bytes &Got, size_t Base) {
  C.word(Got, Base + 0, inputWord(1), "ByteAddressBuffer");
  C.word(Got, Base + 4, inputWord(6), "StructuredBuffer x");
  C.word(Got, Base + 8, inputWord(7), "StructuredBuffer y");
  C.word(Got, Base + 12, inputWord(5), "Buffer<uint>");
  C.word(Got, Base + 16, bits(texel(1, 1, 2)), "Texture2D Load");
  for (UINT K = 0; K < 4; ++K)
    C.word(Got, Base + 20 + 4 * K, K0[K], "cbuffer uint4");
  C.word(Got, Base + 36, bits(K1[1]), "cbuffer float");
  C.word(Got, Base + 40, bits(texel(1, 2, 1)), "point SampleLevel");
  // Halfway between the four texels of mip 2.
  C.word(
      Got, Base + 44,
      bits((texel(2, 0, 0) + texel(2, 1, 0) + texel(2, 0, 1) + texel(2, 1, 1)) /
           4),
      "linear SampleLevel");
  C.word(Got, Base + 48, MipSize, "GetDimensions width");
  C.word(Got, Base + 52, MipSize, "GetDimensions height");
  C.word(Got, Base + 56, MipLevels, "GetDimensions levels");
}

HRESULT bindingCase(Context &Ctx, const char *Name, const wchar_t *CS,
                    const wchar_t *VS, const wchar_t *PS, bool Heap) {
  HRESULT Result = S_OK;
  {
    std::string CaseName = std::string(Name) + " compute";
    Bytes Got;
    HRESULT Run = Ctx.dispatch(CS, Got);
    if (FAILED(Run)) {
      Result = pass(CaseName, Run);
    } else {
      Checker C{CaseName};
      checkReads(C, Got, 0);
      if (Heap)
        C.word(Got, 60, 0x600d, "heap-indexed RWByteAddressBuffer");
      if (FAILED(C.result()))
        Result = E_FAIL;
    }
  }
  std::string CaseName = std::string(Name) + " graphics";
  Bytes Got;
  HRESULT Run = Ctx.draw(VS, PS, Got);
  if (FAILED(Run))
    return pass(CaseName, Run);
  Checker C{CaseName};
  checkReads(C, Got, 512);
  C.word(Got, 512 + 60, K0[3] + inputWord(0), "vertex reads");
  if (Heap) {
    // Pixels alternate between the point and linear samplers by a
    // non-uniform index: a quarter texel past the first texel of mip 2.
    float Linear = texel(2, 0, 0) * 0.5625f + texel(2, 1, 0) * 0.1875f +
                   texel(2, 0, 1) * 0.1875f + texel(2, 1, 1) * 0.0625f;
    for (UINT Y = 0; Y < 4; ++Y)
      for (UINT X = 0; X < 4; ++X)
        C.word(Got, 1024 + 4 * (X + 4 * Y),
               bits((X + Y) & 1 ? Linear : texel(2, 0, 0)),
               "non-uniform sampler");
  }
  if (FAILED(C.result()))
    Result = E_FAIL;
  return Result;
}

HRESULT exerciseHandles(Context &Ctx) {
  return bindingCase(Ctx, "sm66-handles", L"HandlesCS", L"HandlesVS",
                     L"HandlesPS", false);
}

HRESULT exerciseHeap(Context &Ctx) {
  return bindingCase(Ctx, "sm66-heap", L"HeapCS", L"HeapVS", L"HeapPS", true);
}

//===----------------------------------------------------------------------===//
// sm66-atomic64
//===----------------------------------------------------------------------===//

HRESULT exerciseAtomic64(Context &Ctx) {
  Bytes Got;
  HRESULT Result = Ctx.dispatch(L"Atomic64CS", Got);
  if (FAILED(Result))
    return pass("sm66-atomic64", Result);
  using U64 = std::uint64_t;
  constexpr U64 C64 = 0x100000001ull, Top = 0x8000000000000003ull;
  constexpr U64 Xor = 0x00ff00ff00ff00ffull, Low60 = 0x0fffffffffffffffull;
  Checker C{"sm66-atomic64"};
  auto Originals = [&](size_t Offset) {
    std::vector<U64> Out;
    for (UINT I = 0; I < 4; ++I)
      Out.push_back(get<U64>(Got, 256 + 64 * I + Offset));
    return Out;
  };
  auto Values = [](U64 First, U64 Step) {
    std::vector<U64> Out;
    for (UINT I = 0; I < 4; ++I)
      Out.push_back(First + I * Step);
    return Out;
  };
  // Raw buffer.
  C.wide(Got, 0, 4 * C64, "raw add");
  C.exchanged(Originals(0), U64(4 * C64), U64(0), Values(C64, C64),
              "raw add originals");
  C.wide(Got, 8, 1, "raw signed max");
  C.wide(Got, 16, 0x0101010100000000ull, "raw or");
  C.wide(Got, 24, Xor, "raw xor");
  C.exchanged(Originals(8), get<U64>(Got, 32), U64(0),
              Values(0x1111111111ull, 0x1111111111ull), "raw exchange");
  C.compared(Originals(16), get<U64>(Got, 40), U64(0),
             Values(0x123456789abcdef0ull, 1), "raw compare-exchange");
  C.wide(Got, 48, Top, "raw unsigned max");
  C.wide(Got, 56, U64(-2), "raw signed min");
  C.wide(Got, 64, Low60, "raw and");
  // Group shared.
  C.wide(Got, 72, 4 * C64, "groupshared add");
  C.wide(Got, 80, Top, "groupshared unsigned max");
  C.wide(Got, 88, 1, "groupshared signed max");
  // Structured, through the heap and the table.
  C.wide(Got, 96, 4 * C64, "heap structured add");
  C.wide(Got, 104, 0xf0000000000ull, "structured or");
  // Typed texture and buffer, read back through uint2 views.
  C.wide(Got, 112, 4 * C64, "texture add");
  C.wide(Got, 120, Top, "texture unsigned max");
  C.compared(Originals(24), get<U64>(Got, 128), U64(0),
             Values(0xabcd00000000ull, 1), "texture compare-exchange");
  C.wide(Got, 136, 4 * C64, "typed buffer add");
  C.wide(Got, 144, Low60, "typed buffer and");
  C.wide(Got, 152, Xor, "heap texture xor");
  C.exchanged(Originals(32), get<U64>(Got, 160), U64(0),
              Values(0x2222222222ull, 0x2222222222ull),
              "heap typed buffer exchange");
  return C.result();
}

//===----------------------------------------------------------------------===//
// sm66-pack
//===----------------------------------------------------------------------===//

std::uint32_t packBytes(const std::int32_t (&V)[4], std::int32_t Min,
                        std::int32_t Max) {
  std::uint32_t Out = 0;
  for (UINT K = 0; K < 4; ++K)
    Out |= std::uint32_t(std::uint8_t(std::clamp(V[K], Min, Max))) << (8 * K);
  return Out;
}

HRESULT exercisePack(Context &Ctx) {
  Bytes Got, Half;
  HRESULT Result = Ctx.dispatch(L"PackCS", Got);
  if (SUCCEEDED(Result))
    Result = Ctx.dispatch(L"HalfPackCS", Half);
  if (FAILED(Result))
    return pass("sm66-pack", Result);
  Checker C{"sm66-pack"};
  for (UINT I = 0; I < 4; ++I) {
    std::int32_t Signed = std::int32_t(I);
    const std::int32_t V[4] = {Signed * 100 - 150, 300 - 200 * Signed,
                               Signed * Signed * 37 - 50, -Signed};
    std::uint32_t Truncated = packBytes(V, INT32_MIN, INT32_MAX);
    std::uint32_t ClampU = packBytes(V, 0, 255),
                  ClampS = packBytes(V, -128, 127);
    std::uint32_t P = 0x80ff7f01u ^ (I * 0x01020304u);
    for (const Bytes *B : {&Got, &Half}) {
      size_t Base = B == &Got ? 16 * I : 512 + 16 * I;
      C.word(*B, Base + 0, Truncated, "pack_u8");
      C.word(*B, Base + 4, Truncated, "pack_s8");
      C.word(*B, Base + 8, ClampU, "pack_clamp_u8");
      C.word(*B, Base + 12, ClampS, "pack_clamp_s8");
    }
    for (UINT K = 0; K < 4; ++K) {
      std::uint8_t Byte = std::uint8_t(P >> (8 * K));
      C.word(Got, 64 + 32 * I + 4 * K, Byte, "unpack_u8u32");
      C.word(Got, 64 + 32 * I + 16 + 4 * K,
             std::uint32_t(std::int32_t(std::int8_t(Byte))), "unpack_s8s32");
      C.half(Half, 576 + 16 * I + 2 * K, Byte, "unpack_u8u16");
      C.half(Half, 576 + 16 * I + 8 + 2 * K,
             std::uint16_t(std::int16_t(std::int8_t(Byte))), "unpack_s8s16");
    }
  }
  return C.result();
}

//===----------------------------------------------------------------------===//
// sm66-helper
//===----------------------------------------------------------------------===//

HRESULT exerciseHelper(Context &Ctx) {
  Bytes Got, Compute;
  HRESULT Result = Ctx.draw(L"HelperVS", L"HelperPS", Got);
  if (SUCCEEDED(Result))
    Result = Ctx.dispatch(L"HelperCS", Compute);
  if (FAILED(Result))
    return pass("sm66-helper", Result);
  Checker C{"sm66-helper"};
  // Only pixel (0, 0) is covered; the rest of its quad are helper lanes,
  // whose stores are discarded.
  C.word(Got, 0, 0x100, "covered lane IsHelperLane");
  C.word(Got, 4, 0x101, "QuadReadAcrossX IsHelperLane");
  C.word(Got, 8, 0x101, "QuadReadAcrossY IsHelperLane");
  C.word(Got, 12, 0x101, "QuadReadAcrossDiagonal IsHelperLane");
  for (size_t Offset = 16; Offset < 256; Offset += 4)
    C.word(Got, Offset, 0, "helper lane store");
  C.word(Got, 256, 1, "pixel invocations");
  for (UINT V = 0; V < 3; ++V)
    C.word(Got, 4 * (128 + V), 0x100, "vertex IsHelperLane");
  for (UINT I = 0; I < 4; ++I)
    C.word(Compute, 4 * (136 + I), 0x100, "compute IsHelperLane");
  return C.result();
}

//===----------------------------------------------------------------------===//
// sm66-wave-size
//===----------------------------------------------------------------------===//

// WARP runs four-lane waves, so only WaveSize(4) is accepted; the other sizes
// are refused at pipeline creation and leave the device healthy.
HRESULT exerciseWaveSize(Context &Ctx) {
  HRESULT Result = S_OK;
  for (UINT Size : {4u, 8u, 16u, 32u, 64u, 128u}) {
    char Name[64];
    std::snprintf(Name, sizeof(Name), "sm66-wave-size %u", Size);
    wchar_t Entry[32];
    std::swprintf(Entry, 32, L"Wave%uCS", Size);
    ComPtr<ID3D12PipelineState> Pipeline;
    HRESULT Created = Ctx.compute(Entry, Pipeline, /*Quiet=*/true);
    std::printf("%s pipeline: 0x%08lx\n", Name,
                static_cast<unsigned long>(Created));
    HRESULT Health = Ctx.Device->GetDeviceRemovedReason();
    if (FAILED(Health)) {
      Result = pass(Name, check("Device health", Health));
      continue;
    }
    if (Size != 4) {
      if (SUCCEEDED(Created)) {
        std::fprintf(stderr, "%s: expected a refusal\n", Name);
        Result = pass(Name, E_FAIL);
      } else {
        pass(Name, S_OK);
      }
      continue;
    }
    Bytes Got;
    HRESULT Run = FAILED(Created)
                      ? Created
                      : Ctx.run(
                            [&](ID3D12GraphicsCommandList *List) {
                              List->SetPipelineState(Pipeline.Get());
                              List->Dispatch(1, 1, 1);
                            },
                            Got);
    if (FAILED(Run)) {
      Result = pass(Name, Run);
      continue;
    }
    Checker C{Name};
    C.word(Got, 0, Size, "WaveGetLaneCount");
    C.word(Got, 4, 8, "invocations");
    if (FAILED(C.result()))
      Result = E_FAIL;
  }
  return Result;
}

//===----------------------------------------------------------------------===//
// sm66-derivatives
//===----------------------------------------------------------------------===//

/// ddx_fine and ddy_fine of I * I where quads are four consecutive lanes.
void checkLinear(Checker &C, const Bytes &Got, size_t Base, UINT Lanes,
                 const char *Stage) {
  std::string What = std::string(Stage) + " linear-quad derivative";
  for (UINT I = 0; I < Lanes; ++I) {
    UINT Left = I & ~1u, Top = I & ~2u;
    float DX = float((Left + 1) * (Left + 1)) - float(Left * Left);
    float DY = float((Top + 2) * (Top + 2)) - float(Top * Top);
    C.real(Got, Base + 8 * I, DX, What.c_str());
    C.real(Got, Base + 8 * I + 4, DY, What.c_str());
  }
}

HRESULT exerciseDerivatives(Context &Ctx) {
  Bytes Got, Linear, Mesh, Amplified;
  HRESULT Result = Ctx.dispatch(L"DerivCS", Got);
  if (SUCCEEDED(Result))
    Result = Ctx.dispatch(L"DerivLinearCS", Linear);
  if (SUCCEEDED(Result))
    Result = Ctx.dispatchMesh(nullptr, L"DerivMS", Mesh);
  if (SUCCEEDED(Result))
    Result = Ctx.dispatchMesh(L"DerivAS", L"PayloadMS", Amplified);
  if (FAILED(Result))
    return pass("sm66-derivatives", Result);
  Checker C{"sm66-derivatives"};
  // F = x * y + x * x over 2x2 quads of SV_GroupThreadID.
  for (UINT Y = 0; Y < 4; ++Y)
    for (UINT X = 0; X < 4; ++X) {
      UINT Index = X + 4 * Y, QX = X & ~1u, QY = Y & ~1u;
      size_t Base = 16 * Index;
      C.real(Got, Base + 0, float(Y + 2 * QX + 1), "ddx_fine");
      C.real(Got, Base + 4, float(QY + 2 * QX + 1), "ddx_coarse");
      C.real(Got, Base + 8, float(X), "ddy_fine");
      C.real(Got, Base + 12, float(QX), "ddy_coarse");
      // Four texels per thread select mip 2, and a bias of -1 mip 1.
      C.word(Got, 256 + 4 * Index,
             bits(texel(2, std::min(X, 1u), std::min(Y, 1u))),
             "implicit-LOD Sample");
      C.word(Got, 320 + 4 * Index, bits(2.0f), "CalculateLevelOfDetail");
      C.word(Got, 384 + 4 * Index,
             bits(texel(1, std::min(2 * X, 3u), std::min(2 * Y, 3u))),
             "SampleBias");
    }
  checkLinear(C, Linear, 512, 16, "compute");
  checkLinear(C, Mesh, 640, 4, "mesh");
  checkLinear(C, Amplified, 704, 4, "amplification");
  // ddy steps two lanes, eight texels, so the samples select mip 3.
  for (UINT I = 0; I < 4; ++I) {
    C.word(Mesh, 768 + 4 * I, bits(texel(3, 0, 0)), "mesh Sample");
    C.word(Amplified, 784 + 4 * I, bits(texel(3, 0, 0)),
           "amplification Sample");
  }
  C.word(Amplified, 800, 7, "amplification payload");
  return C.result();
}

//===----------------------------------------------------------------------===//
// sm66-float-atomics
//===----------------------------------------------------------------------===//

HRESULT exerciseFloatAtomics(Context &Ctx) {
  Bytes Got;
  HRESULT Result = Ctx.dispatch(L"FloatAtomicCS", Got);
  if (FAILED(Result))
    return pass("sm66-float-atomics", Result);
  using U32 = std::uint32_t;
  constexpr U32 NegZero = 0x80000000u;
  Checker C{"sm66-float-atomics"};
  auto Originals = [&](size_t Offset) {
    std::vector<U32> Out;
    for (UINT I = 0; I < 4; ++I)
      Out.push_back(get<U32>(Got, 256 + 32 * I + Offset));
    return Out;
  };
  auto Values = [](float First) {
    std::vector<U32> Out;
    for (UINT I = 0; I < 4; ++I)
      Out.push_back(bits(float(I) + First));
    return Out;
  };
  C.word(Got, 0, bits(1.5f), "raw compare-store +0");
  C.word(Got, 4, 0, "raw compare-store -0 against +0");
  C.compared(Originals(0), get<U32>(Got, 8), U32(0x7fc00001u), {bits(3.5f)},
             "raw compare-exchange NaN");
  C.exchanged(Originals(4), get<U32>(Got, 12), U32(0), Values(0.5f),
              "raw exchange");
  C.word(Got, 16, NegZero, "groupshared compare-store +0 against -0");
  C.compared(Originals(8), get<U32>(Got, 20), U32(0x7fc00002u), Values(10.0f),
             "groupshared compare-exchange NaN");
  C.compared(Originals(12), get<U32>(Got, 24), U32(0), {bits(4.5f)},
             "texture compare-exchange");
  C.word(Got, 28, NegZero, "texture compare-store +0 against -0");
  C.exchanged(Originals(16), get<U32>(Got, 32), U32(0), Values(0.25f),
              "texture exchange");
  C.word(Got, 36, bits(6.5f), "heap structured compare-store +0");
  C.word(Got, 40, bits(7.5f), "heap structured compare-store -0");
  C.exchanged(Originals(20), get<U32>(Got, 44), U32(0), Values(0.75f),
              "structured exchange");
  return C.result();
}

struct ModeEntry {
  const wchar_t *Name;
  HRESULT (*Run)(Context &);
};

const ModeEntry Modes[] = {
    {L"sm66-handles", exerciseHandles},
    {L"sm66-heap", exerciseHeap},
    {L"sm66-atomic64", exerciseAtomic64},
    {L"sm66-pack", exercisePack},
    {L"sm66-helper", exerciseHelper},
    {L"sm66-wave-size", exerciseWaveSize},
    {L"sm66-derivatives", exerciseDerivatives},
    {L"sm66-float-atomics", exerciseFloatAtomics},
};
} // namespace

bool isGraphicsSM66Mode(const wchar_t *Mode) {
  for (const ModeEntry &M : Modes)
    if (std::wcscmp(Mode, M.Name) == 0)
      return true;
  return false;
}

HRESULT exerciseGraphicsSM66(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                             const wchar_t *Mode, const wchar_t *Prefix) {
  Context Ctx;
  Ctx.Device = Device;
  Ctx.Queue = Queue;
  Ctx.Prefix = Prefix;
  HRESULT Result = Ctx.init();
  if (FAILED(Result))
    return pass("sm66 setup", Result);
  for (const ModeEntry &M : Modes)
    if (std::wcscmp(Mode, M.Name) == 0)
      return M.Run(Ctx);
  return E_INVALIDARG;
}
