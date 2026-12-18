//===- WarpGraphicsSM68Probe.cpp - Shader model 6.8 probe -----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Public-API checks of the non-work-graph operations shader model 6.8 adds,
// shared by the owned and stock WARP probes: SampleCmpBias and SampleCmpGrad,
// SV_StartVertexLocation and SV_StartInstanceLocation for direct, indexed and
// indirect draws, the ranged WaveSize attribute, and BarrierByMemoryType and
// BarrierByMemoryHandle. The shaders in GraphicsSM68.hlsl write their results
// to the root UAV and the expected values come from an analytic model.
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

bool isGraphicsSM68Mode(const wchar_t *Mode);
HRESULT exerciseGraphicsSM68(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                             const wchar_t *Mode, const wchar_t *Prefix);

namespace {
using Bytes = std::vector<std::uint8_t>;

constexpr UINT BufferBytes = 4096;
constexpr UINT TexSize = 8, TexMips = 4;
// The comparison cases per pixel or thread, and their references' offsets in
// the reference buffer.
constexpr UINT Cases = 5, PixelRefs = 0, ThreadRefs = 512;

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

UINT clampTo(std::int32_t V, UINT Size) {
  return UINT(std::clamp<std::int32_t>(V, 0, std::int32_t(Size) - 1));
}

/// The texel case \p Case of pixel or thread (\p X, \p Y) reads: its mip and
/// offset (\p OX, \p OY), sampling at the centre of cell (X, Y) of a 4x4 grid.
float caseTexel(UINT Mip, UINT X, UINT Y, std::int32_t OX, std::int32_t OY) {
  UINT Size = TexSize >> Mip;
  // The cell centre (X + 0.5) / 4 lies in texel floor((2X + 1) * Size / 8).
  std::int32_t TX = std::int32_t((2 * X + 1) * Size / 8) + OX;
  std::int32_t TY = std::int32_t((2 * Y + 1) * Size / 8) + OY;
  return texel(Mip, clampTo(TX, Size), clampTo(TY, Size));
}

struct CaseModel {
  UINT Mip;
  std::int32_t OX, OY;
};
// CmpBiasPS: the pixel shader's implicit LOD is 1; biases -1, 0 and 1, an
// offset at bias -1, and bias -1 clamped to a MinLOD of 2.
const CaseModel BiasCases[Cases] = {
    {0, 0, 0}, {1, 0, 0}, {2, 0, 0}, {0, 1, -1}, {2, 0, 0}};
// CmpGradCS: gradients of one, two and four mip-0 texels, an offset, and a
// one-texel gradient clamped to a MinLOD of 1.
const CaseModel GradCases[Cases] = {
    {0, 0, 0}, {1, 0, 0}, {2, 0, 0}, {0, -1, 1}, {1, 0, 0}};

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
  return check("Wait for SM 6.8 queue", Result);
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
  ComPtr<ID3D12Resource> Depth, Refs;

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

  /// A root UAV at u0, a root SRV at t1, a table holding t0, a table holding
  /// s0 and one root constant at b0.
  HRESULT createRoot() {
    D3D12_DESCRIPTOR_RANGE1 Range{
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV,           1, 0, 0,
        D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE, 0};
    D3D12_DESCRIPTOR_RANGE1 SamplerRange{
        D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 0, 0,
        D3D12_DESCRIPTOR_RANGE_FLAG_NONE,    0};
    D3D12_ROOT_PARAMETER1 Params[5]{};
    Params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    Params[0].Descriptor = {0, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    Params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    Params[1].Descriptor = {1, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    Params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    Params[2].DescriptorTable = {1, &Range};
    Params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    Params[3].DescriptorTable = {1, &SamplerRange};
    Params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    Params[4].Constants = {0, 0, 1};
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC Desc{};
    Desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    Desc.Desc_1_1.NumParameters = 5;
    Desc.Desc_1_1.pParameters = Params;
    ComPtr<ID3DBlob> Blob, Error;
    HRESULT Result =
        check("Serialize SM 6.8 root",
              D3D12SerializeVersionedRootSignature(&Desc, &Blob, &Error));
    if (FAILED(Result)) {
      if (Error)
        std::fprintf(stderr, "%.*s\n", int(Error->GetBufferSize()),
                     static_cast<const char *>(Error->GetBufferPointer()));
      return Result;
    }
    return check("Create SM 6.8 root",
                 Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                             Blob->GetBufferSize(),
                                             IID_PPV_ARGS(&Root)));
  }

  /// The 8x8 R32_FLOAT depth texture with every mip filled by texel().
  HRESULT createDepth() {
    D3D12_HEAP_PROPERTIES Properties{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC Desc{};
    Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    Desc.Width = Desc.Height = TexSize;
    Desc.DepthOrArraySize = 1;
    Desc.MipLevels = TexMips;
    Desc.Format = DXGI_FORMAT_R32_FLOAT;
    Desc.SampleDesc.Count = 1;
    HRESULT Result = check(
        "Create depth texture",
        Device->CreateCommittedResource(&Properties, D3D12_HEAP_FLAG_NONE,
                                        &Desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                        nullptr, IID_PPV_ARGS(&Depth)));
    if (FAILED(Result))
      return Result;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT Layouts[TexMips];
    UINT Rows[TexMips];
    UINT64 RowBytes[TexMips], Total = 0;
    Device->GetCopyableFootprints(&Desc, 0, TexMips, 0, Layouts, Rows, RowBytes,
                                  &Total);
    Bytes Data(size_t(Total), 0);
    for (UINT M = 0; M < TexMips; ++M)
      for (UINT Y = 0; Y < Rows[M]; ++Y)
        for (UINT X = 0; X < Layouts[M].Footprint.Width; ++X) {
          float V = texel(M, X, Y);
          std::memcpy(Data.data() + Layouts[M].Offset +
                          Y * Layouts[M].Footprint.RowPitch + 4 * X,
                      &V, 4);
        }
    ComPtr<ID3D12Resource> Staging;
    ComPtr<ID3D12CommandAllocator> Allocator;
    ComPtr<ID3D12GraphicsCommandList> List;
    Result = upload(Device, Data.data(), Data.size(), Staging);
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
    for (UINT M = 0; M < TexMips; ++M) {
      D3D12_TEXTURE_COPY_LOCATION Dst{
          Depth.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      Dst.SubresourceIndex = M;
      D3D12_TEXTURE_COPY_LOCATION Src{Staging.Get(),
                                      D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      Src.PlacedFootprint = Layouts[M];
      List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
    }
    D3D12_RESOURCE_BARRIER Barrier =
        transition(Depth.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    List->ResourceBarrier(1, &Barrier);
    Result = check("Close upload list", List->Close());
    if (FAILED(Result))
      return Result;
    ID3D12CommandList *Lists[] = {List.Get()};
    Queue->ExecuteCommandLists(1, Lists);
    return waitForQueue(Device, Queue);
  }

  /// The comparison references: each case's expected texel.
  HRESULT createRefs() {
    float Values[BufferBytes / 4]{};
    for (UINT I = 0; I < 16; ++I)
      for (UINT K = 0; K < Cases; ++K) {
        const CaseModel &B = BiasCases[K], &G = GradCases[K];
        Values[PixelRefs / 4 + Cases * I + K] =
            caseTexel(B.Mip, I % 4, I / 4, B.OX, B.OY);
        Values[ThreadRefs / 4 + Cases * I + K] =
            caseTexel(G.Mip, I % 4, I / 4, G.OX, G.OY);
      }
    return upload(Device, Values, sizeof(Values), Refs);
  }

  HRESULT createViews() {
    D3D12_DESCRIPTOR_HEAP_DESC HeapDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    HRESULT Result = check(
        "Create resource heap",
        Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&Resources)));
    D3D12_DESCRIPTOR_HEAP_DESC SamplerDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    if (SUCCEEDED(Result))
      Result = check(
          "Create sampler heap",
          Device->CreateDescriptorHeap(&SamplerDesc, IID_PPV_ARGS(&Samplers)));
    if (FAILED(Result))
      return Result;
    Device->CreateShaderResourceView(
        Depth.Get(), nullptr, Resources->GetCPUDescriptorHandleForHeapStart());
    D3D12_SAMPLER_DESC Sampler{};
    Sampler.Filter = D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT;
    Sampler.AddressU = Sampler.AddressV = Sampler.AddressW =
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    Sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    Sampler.MaxLOD = D3D12_FLOAT32_MAX;
    Device->CreateSampler(&Sampler,
                          Samplers->GetCPUDescriptorHandleForHeapStart());
    return S_OK;
  }

  HRESULT init() {
    HRESULT Result = createRoot();
    if (SUCCEEDED(Result))
      Result = createDepth();
    if (SUCCEEDED(Result))
      Result = createRefs();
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

  /// A pipeline with no render targets; the shaders write the root UAV. A
  /// null \p PS leaves the pixel stage empty.
  HRESULT graphics(const wchar_t *VS, const wchar_t *PS,
                   D3D12_PRIMITIVE_TOPOLOGY_TYPE Topology,
                   ComPtr<ID3D12PipelineState> &Out) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc{};
    Desc.pRootSignature = Root.Get();
    HRESULT Result = shader(VS, Desc.VS);
    if (SUCCEEDED(Result) && PS)
      Result = shader(PS, Desc.PS);
    if (FAILED(Result))
      return Result;
    Desc.SampleMask = UINT_MAX;
    Desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    Desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    Desc.RasterizerState.DepthClipEnable = TRUE;
    Desc.PrimitiveTopologyType = Topology;
    Desc.SampleDesc.Count = 1;
    return check(
        "Create graphics pipeline",
        Device->CreateGraphicsPipelineState(&Desc, IID_PPV_ARGS(&Out)));
  }

  /// Runs \p Record with the root UAV bound to a zeroed buffer and every root
  /// parameter but the constant bound, and reads the buffer back into \p Out.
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
    List->SetComputeRootShaderResourceView(1, Refs->GetGPUVirtualAddress());
    List->SetComputeRootDescriptorTable(2, Table);
    List->SetComputeRootDescriptorTable(3, SamplerTable);
    List->SetComputeRoot32BitConstant(4, 0, 0);
    List->SetGraphicsRootSignature(Root.Get());
    List->SetGraphicsRootUnorderedAccessView(0, Buffer->GetGPUVirtualAddress());
    List->SetGraphicsRootShaderResourceView(1, Refs->GetGPUVirtualAddress());
    List->SetGraphicsRootDescriptorTable(2, Table);
    List->SetGraphicsRootDescriptorTable(3, SamplerTable);
    List->SetGraphicsRoot32BitConstant(4, 0, 0);
    D3D12_VIEWPORT Viewport{0, 0, 4, 4, 0, 1};
    D3D12_RECT Scissor{0, 0, 4, 4};
    List->RSSetViewports(1, &Viewport);
    List->RSSetScissorRects(1, &Scissor);
    Record(List.Get());
    Barrier = transition(Buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                         D3D12_RESOURCE_STATE_COPY_SOURCE);
    List->ResourceBarrier(1, &Barrier);
    List->CopyBufferRegion(Readback.Get(), 0, Buffer.Get(), 0, BufferBytes);
    Result = check("Close SM 6.8 list", List->Close());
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
};

/// Compares words of \p Got at \p Offset with \p Want, reporting the first
/// few mismatches.
struct Checker {
  std::string Name;
  unsigned Mismatches = 0;

  void word(const Bytes &Got, size_t Offset, std::uint32_t Want,
            const char *What) {
    std::uint32_t Value = get<std::uint32_t>(Got, Offset);
    if (Value != Want && Mismatches++ < 16)
      std::fprintf(stderr, "%s %s at %zu: got 0x%08x want 0x%08x\n",
                   Name.c_str(), What, Offset, Value, Want);
  }
  HRESULT result() { return pass(Name, Mismatches ? E_FAIL : S_OK); }
};

//===----------------------------------------------------------------------===//
// sm68-sample-cmp
//===----------------------------------------------------------------------===//

HRESULT exerciseSampleCmp(Context &Ctx) {
  ComPtr<ID3D12PipelineState> Pixel;
  HRESULT Result = Ctx.graphics(L"CmpVS", L"CmpBiasPS",
                                D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE, Pixel);
  Bytes Got, Grad;
  if (SUCCEEDED(Result))
    Result = Ctx.run(
        [&](ID3D12GraphicsCommandList *List) {
          List->SetPipelineState(Pixel.Get());
          List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
          List->DrawInstanced(3, 1, 0, 0);
        },
        Got);
  if (SUCCEEDED(Result))
    Result = Ctx.dispatch(L"CmpGradCS", Grad);
  if (FAILED(Result))
    return pass("sm68-sample-cmp", Result);
  Checker C{"sm68-sample-cmp"};
  const char *BiasWhat[Cases] = {"bias -1", "bias 0", "bias 1", "bias offset",
                                 "bias clamp"};
  const char *GradWhat[Cases] = {"grad 1", "grad 2", "grad 4", "grad offset",
                                 "grad clamp"};
  // The reference (the expected texel) passes LESS_EQUAL; half above fails.
  for (UINT I = 0; I < 16; ++I)
    for (UINT K = 0; K < Cases; ++K) {
      size_t Slot = 8 * (Cases * I + K);
      C.word(Got, Slot, bits(1.0f), BiasWhat[K]);
      C.word(Got, Slot + 4, bits(0.0f), BiasWhat[K]);
      C.word(Grad, 1024 + Slot, bits(1.0f), GradWhat[K]);
      C.word(Grad, 1024 + Slot + 4, bits(0.0f), GradWhat[K]);
    }
  return C.result();
}

//===----------------------------------------------------------------------===//
// sm68-start-location
//===----------------------------------------------------------------------===//

struct StartDraw {
  bool Indexed, Indirect;
  UINT Count, Instances, Start;
  INT BaseVertex;
  UINT StartInstance;
};
// The draws, numbered by the DrawIndex root constant. An indexed draw reads
// indices 0-3 from StartIndex Start.
const StartDraw StartDraws[] = {
    {false, false, 3, 2, 5, 0, 7},
    {true, false, 3, 2, 1, -2, 9},
    {false, true, 3, 1, 11, 0, 4},
    {true, true, 3, 1, 0, 6, 13},
};

HRESULT exerciseStartLocation(Context &Ctx) {
  ComPtr<ID3D12PipelineState> Pipeline;
  ComPtr<ID3D12CommandSignature> DrawSig, IndexedSig;
  ComPtr<ID3D12Resource> Indices, Arguments;
  HRESULT Result = Ctx.graphics(L"StartVS", nullptr,
                                D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT, Pipeline);
  D3D12_INDIRECT_ARGUMENT_DESC Arg{};
  D3D12_COMMAND_SIGNATURE_DESC SigDesc{};
  SigDesc.NumArgumentDescs = 1;
  SigDesc.pArgumentDescs = &Arg;
  if (SUCCEEDED(Result)) {
    Arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
    SigDesc.ByteStride = sizeof(D3D12_DRAW_ARGUMENTS);
    Result = check("Create draw signature",
                   Ctx.Device->CreateCommandSignature(&SigDesc, nullptr,
                                                      IID_PPV_ARGS(&DrawSig)));
  }
  if (SUCCEEDED(Result)) {
    Arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
    SigDesc.ByteStride = sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
    Result = check("Create indexed signature",
                   Ctx.Device->CreateCommandSignature(
                       &SigDesc, nullptr, IID_PPV_ARGS(&IndexedSig)));
  }
  const std::uint16_t IndexData[4] = {0, 1, 2, 3};
  if (SUCCEEDED(Result))
    Result = upload(Ctx.Device, IndexData, sizeof(IndexData), Indices);
  // The indirect arguments: a draw at offset 0 and an indexed draw at 256.
  std::uint8_t ArgumentData[512]{};
  const StartDraw &D2 = StartDraws[2], &D3 = StartDraws[3];
  D3D12_DRAW_ARGUMENTS Direct{D2.Count, D2.Instances, D2.Start,
                              D2.StartInstance};
  D3D12_DRAW_INDEXED_ARGUMENTS Indexed{D3.Count, D3.Instances, D3.Start,
                                       D3.BaseVertex, D3.StartInstance};
  std::memcpy(ArgumentData, &Direct, sizeof(Direct));
  std::memcpy(ArgumentData + 256, &Indexed, sizeof(Indexed));
  if (SUCCEEDED(Result))
    Result = upload(Ctx.Device, ArgumentData, sizeof(ArgumentData), Arguments);
  Bytes Got;
  if (SUCCEEDED(Result))
    Result = Ctx.run(
        [&](ID3D12GraphicsCommandList *List) {
          List->SetPipelineState(Pipeline.Get());
          List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
          D3D12_INDEX_BUFFER_VIEW View{Indices->GetGPUVirtualAddress(),
                                       sizeof(IndexData), DXGI_FORMAT_R16_UINT};
          List->IASetIndexBuffer(&View);
          for (UINT N = 0; N < 4; ++N) {
            const StartDraw &D = StartDraws[N];
            List->SetGraphicsRoot32BitConstant(4, N, 0);
            if (D.Indirect)
              List->ExecuteIndirect(
                  D.Indexed ? IndexedSig.Get() : DrawSig.Get(), 1,
                  Arguments.Get(), D.Indexed ? 256 : 0, nullptr, 0);
            else if (D.Indexed)
              List->DrawIndexedInstanced(D.Count, D.Instances, D.Start,
                                         D.BaseVertex, D.StartInstance);
            else
              List->DrawInstanced(D.Count, D.Instances, D.Start,
                                  D.StartInstance);
          }
        },
        Got);
  if (FAILED(Result))
    return pass("sm68-start-location", Result);
  Checker C{"sm68-start-location"};
  for (UINT N = 0; N < 4; ++N) {
    const StartDraw &D = StartDraws[N];
    // Every slot the draw does not write stays zero.
    std::uint32_t Want[64]{};
    for (UINT Inst = 0; Inst < D.Instances; ++Inst)
      for (UINT I = 0; I < D.Count; ++I) {
        // SV_VertexID excludes StartVertexLocation and BaseVertexLocation:
        // the index read for an indexed draw, else the vertex's position.
        UINT V = D.Indexed ? IndexData[D.Start + I] : I;
        std::uint32_t *Slot = Want + 16 * Inst + 4 * (V & 3);
        Slot[0] = std::uint32_t(D.Indexed ? D.BaseVertex : INT(D.Start));
        Slot[1] = D.StartInstance;
        Slot[2] = V;
        Slot[3] = Inst + 1;
      }
    const char *What[4] = {"SV_StartVertexLocation", "SV_StartInstanceLocation",
                           "SV_VertexID", "SV_InstanceID"};
    for (UINT W = 0; W < 64; ++W)
      C.word(Got, 256 * N + 4 * W, Want[W], What[W % 4]);
  }
  return C.result();
}

//===----------------------------------------------------------------------===//
// sm68-wave-size-range
//===----------------------------------------------------------------------===//

// WARP runs four-lane waves, so only the ranges containing 4 are accepted;
// the others are refused at pipeline creation and leave the device healthy.
HRESULT exerciseWaveSizeRange(Context &Ctx) {
  struct RangeCase {
    const wchar_t *Entry;
    const char *Name;
    bool Accepted;
  };
  const RangeCase Ranges[] = {
      {L"Range4To16CS", "sm68-wave-size-range 4-16", true},
      {L"Range4To64CS", "sm68-wave-size-range 4-64", true},
      {L"Range8To16CS", "sm68-wave-size-range 8-16", false},
      {L"Range16To128CS", "sm68-wave-size-range 16-128", false},
  };
  HRESULT Result = S_OK;
  for (const RangeCase &R : Ranges) {
    ComPtr<ID3D12PipelineState> Pipeline;
    HRESULT Created = Ctx.compute(R.Entry, Pipeline, /*Quiet=*/true);
    std::printf("%s pipeline: 0x%08lx\n", R.Name,
                static_cast<unsigned long>(Created));
    HRESULT Health = Ctx.Device->GetDeviceRemovedReason();
    if (FAILED(Health)) {
      Result = pass(R.Name, check("Device health", Health));
      continue;
    }
    if (!R.Accepted) {
      if (SUCCEEDED(Created)) {
        std::fprintf(stderr, "%s: expected a refusal\n", R.Name);
        Result = pass(R.Name, E_FAIL);
      } else {
        pass(R.Name, S_OK);
      }
      continue;
    }
    if (FAILED(Created)) {
      Result = pass(R.Name, check("Create compute pipeline", Created));
      continue;
    }
    Bytes Got;
    HRESULT Ran = Ctx.run(
        [&](ID3D12GraphicsCommandList *List) {
          List->SetPipelineState(Pipeline.Get());
          List->Dispatch(1, 1, 1);
        },
        Got);
    if (FAILED(Ran)) {
      Result = pass(R.Name, Ran);
      continue;
    }
    Checker C{R.Name};
    for (UINT L = 0; L < 16; ++L) {
      C.word(Got, 4 * L, L < 4 ? 4 : 0, "WaveGetLaneCount");
      C.word(Got, 64 + 4 * L, L < 4 ? 4 : 0, "WaveActiveCountBits");
    }
    if (FAILED(C.result()))
      Result = E_FAIL;
  }
  return pass("sm68-wave-size-range", Result);
}

//===----------------------------------------------------------------------===//
// sm68-barriers
//===----------------------------------------------------------------------===//

HRESULT exerciseBarriers(Context &Ctx) {
  Bytes Got;
  HRESULT Result = Ctx.dispatch(L"BarrierCS", Got);
  if (FAILED(Result))
    return pass("sm68-barriers", Result);
  Checker C{"sm68-barriers"};
  for (UINT I = 0; I < 64; ++I) {
    UINT J = (I + 5) % 64;
    C.word(Got, 4 * I, 0x3000 + I, "UAV store");
    C.word(Got, 256 + 4 * I, 0x4000 + I, "handle UAV store");
    C.word(Got, 512 + 16 * I, 0x1000 + 63 - I, "groupshared exchange");
    C.word(Got, 516 + 16 * I, 0x3000 + (I + 17) % 64, "UAV exchange");
    C.word(Got, 520 + 16 * I, 0x3000 + 63 - J, "all-memory exchange");
    C.word(Got, 524 + 16 * I, 0x4000 + (I + 31) % 64, "handle exchange");
  }
  return C.result();
}

struct ModeEntry {
  const wchar_t *Name;
  HRESULT (*Run)(Context &);
};

const ModeEntry Modes[] = {
    {L"sm68-sample-cmp", exerciseSampleCmp},
    {L"sm68-start-location", exerciseStartLocation},
    {L"sm68-wave-size-range", exerciseWaveSizeRange},
    {L"sm68-barriers", exerciseBarriers},
};
} // namespace

bool isGraphicsSM68Mode(const wchar_t *Mode) {
  for (const ModeEntry &M : Modes)
    if (std::wcscmp(Mode, M.Name) == 0)
      return true;
  return false;
}

HRESULT exerciseGraphicsSM68(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                             const wchar_t *Mode, const wchar_t *Prefix) {
  Context Ctx;
  Ctx.Device = Device;
  Ctx.Queue = Queue;
  Ctx.Prefix = Prefix;
  HRESULT Result = Ctx.init();
  if (FAILED(Result))
    return pass("sm68 setup", Result);
  for (const ModeEntry &M : Modes)
    if (std::wcscmp(Mode, M.Name) == 0)
      return M.Run(Ctx);
  return E_INVALIDARG;
}
