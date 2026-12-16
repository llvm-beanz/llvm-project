//===- WarpGraphicsTessellationProbe.cpp - Tessellation cases -------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Public-API checks of hull and domain shaders, shared by the owned and
// stock WARP probes. The domain shaders in GraphicsTessellation.hlsl write
// SV_DomainLocation, the patch's IDs and its patch constants to stream
// output, so every generated domain point and the order of every primitive
// is compared bit for bit with feme::graphics::tessellateD3D -- an
// implementation of the Direct3D 11 reference tessellator that stock WARP
// matches -- and with the per-group digests stock WARP recorded. Rendering
// cases check that tessellated patches cover their quads with the
// patch's SV_PrimitiveID, through a geometry shader or not.
//
//===----------------------------------------------------------------------===//

#include <windows.h>

#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include "feme/Graphics/D3DTessellator.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace feme::graphics;

bool isGraphicsTessellationMode(const wchar_t *Mode);
HRESULT exerciseGraphicsTessellation(ID3D12Device *Device,
                                     ID3D12CommandQueue *Queue,
                                     const wchar_t *Mode,
                                     const wchar_t *Prefix);

namespace {
constexpr UINT Size = 32;
constexpr std::uint8_t Sentinel = 0xcd;
constexpr std::uint32_t DomainTag = 77;
constexpr UINT RecordBytes = 32;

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

struct Vertex {
  float P[4];
  float C[4];
};

constexpr D3D12_INPUT_ELEMENT_DESC Elements[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0,
     D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16,
     D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};

std::vector<Vertex> vertices(UINT Count) {
  std::vector<Vertex> V;
  for (UINT I = 0; I < Count; ++I) {
    float F = float(I);
    V.push_back({{F, F, 0.5f, 1.0f}, {F, F, F, F}});
  }
  return V;
}

HRESULT createBuffer(ID3D12Device *Device, D3D12_HEAP_TYPE Heap, UINT64 Bytes,
                     D3D12_RESOURCE_STATES State, ComPtr<ID3D12Resource> &Out) {
  D3D12_HEAP_PROPERTIES Properties{Heap};
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Desc.Width = std::max<UINT64>(Bytes, 4);
  Desc.Height = 1;
  Desc.DepthOrArraySize = 1;
  Desc.MipLevels = 1;
  Desc.SampleDesc.Count = 1;
  Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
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
  return check("Wait for tessellation queue", Result);
}

struct Context {
  ID3D12Device *Device = nullptr;
  ID3D12CommandQueue *Queue = nullptr;
  // Hull-visible factors at b0, a domain-visible tag also at b0.
  ComPtr<ID3D12RootSignature> Root;
  std::wstring Prefix;
  // PREFIX is the HLSL source, compiled to DXBC with the shader model 5
  // profiles.
  bool Legacy = false;
  std::deque<std::vector<unsigned char>> Blobs;

  HRESULT shader(const wchar_t *Entry, D3D12_SHADER_BYTECODE &Out) {
    if (Legacy)
      return compile(Entry, Out);
    std::wstring Path = Prefix + L"-" + Entry + L".dxil";
    FILE *Input = nullptr;
    if (_wfopen_s(&Input, Path.c_str(), L"rb") || !Input) {
      std::fprintf(stderr, "Open %ls failed\n", Path.c_str());
      return E_FAIL;
    }
    std::vector<unsigned char> Bytes;
    unsigned char Buffer[4096];
    size_t Read;
    while ((Read = std::fread(Buffer, 1, sizeof(Buffer), Input)) != 0)
      Bytes.insert(Bytes.end(), Buffer, Buffer + Read);
    std::fclose(Input);
    if (Bytes.empty())
      return check("Read shader", E_FAIL);
    Blobs.push_back(std::move(Bytes));
    Out = {Blobs.back().data(), Blobs.back().size()};
    return S_OK;
  }

private:
  HRESULT compile(const wchar_t *Entry, D3D12_SHADER_BYTECODE &Out) {
    std::wstring Name = Entry;
    std::wstring Suffix = Name.substr(Name.size() - 2);
    const char *Profile = "vs_5_0";
    if (Suffix == L"HS")
      Profile = "hs_5_0";
    else if (Suffix == L"DS")
      Profile = "ds_5_0";
    else if (Suffix == L"GS")
      Profile = "gs_5_0";
    else if (Suffix == L"PS")
      Profile = "ps_5_0";
    std::string Narrow;
    for (wchar_t C : Name)
      Narrow.push_back(char(C));
    ComPtr<ID3DBlob> Code, Errors;
    HRESULT Result =
        D3DCompileFromFile(Prefix.c_str(), nullptr, nullptr, Narrow.c_str(),
                           Profile, 0, 0, &Code, &Errors);
    if (FAILED(Result)) {
      if (Errors)
        std::fprintf(stderr, "%s\n",
                     static_cast<const char *>(Errors->GetBufferPointer()));
      return check("D3DCompileFromFile", Result);
    }
    auto *Bytes = static_cast<const unsigned char *>(Code->GetBufferPointer());
    Blobs.emplace_back(Bytes, Bytes + Code->GetBufferSize());
    Out = {Blobs.back().data(), Blobs.back().size()};
    return S_OK;
  }
};

HRESULT createRoot(Context &Ctx) {
  D3D12_ROOT_PARAMETER Params[2]{};
  Params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  Params[0].Constants = {0, 0, 8};
  Params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_HULL;
  Params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  Params[1].Constants = {0, 0, 1};
  Params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_DOMAIN;
  D3D12_ROOT_SIGNATURE_DESC Desc{};
  Desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
               D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT;
  Desc.NumParameters = 2;
  Desc.pParameters = Params;
  ComPtr<ID3DBlob> Blob, Error;
  HRESULT Result =
      check("Serialize tessellation root",
            D3D12SerializeRootSignature(&Desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                        &Blob, &Error));
  if (SUCCEEDED(Result))
    Result = check("Create tessellation root",
                   Ctx.Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                                   Blob->GetBufferSize(),
                                                   IID_PPV_ARGS(&Ctx.Root)));
  return Result;
}

struct Shape {
  const wchar_t *VS = L"PassVS";
  const wchar_t *HS = nullptr;
  const wchar_t *DS = nullptr;
  const wchar_t *GS = nullptr;
  const wchar_t *PS = nullptr;
  // Stream output of LOC and IDS, or, with RecordGS, LOCA, LOCB and IDS.
  bool SO = true;
};

HRESULT createPipeline(Context &Ctx, const Shape &S,
                       ComPtr<ID3D12PipelineState> &Pipeline) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc{};
  Desc.pRootSignature = Ctx.Root.Get();
  HRESULT Result = Ctx.shader(S.VS, Desc.VS);
  if (SUCCEEDED(Result))
    Result = Ctx.shader(S.HS, Desc.HS);
  if (SUCCEEDED(Result))
    Result = Ctx.shader(S.DS, Desc.DS);
  if (SUCCEEDED(Result) && S.GS)
    Result = Ctx.shader(S.GS, Desc.GS);
  if (SUCCEEDED(Result) && S.PS)
    Result = Ctx.shader(S.PS, Desc.PS);
  if (FAILED(Result))
    return Result;
  auto &Blend = Desc.BlendState.RenderTarget[0];
  Blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  Blend.SrcBlend = Blend.SrcBlendAlpha = D3D12_BLEND_ONE;
  Blend.DestBlend = Blend.DestBlendAlpha = D3D12_BLEND_ZERO;
  Blend.BlendOp = Blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
  Blend.LogicOp = D3D12_LOGIC_OP_NOOP;
  Desc.SampleMask = UINT_MAX;
  Desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  Desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  Desc.RasterizerState.DepthClipEnable = TRUE;
  Desc.InputLayout = {Elements, UINT(std::size(Elements))};
  Desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
  bool Target = S.PS != nullptr;
  Desc.NumRenderTargets = Target ? 1 : 0;
  Desc.RTVFormats[0] =
      Target ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_UNKNOWN;
  Desc.SampleDesc.Count = 1;
  static const D3D12_SO_DECLARATION_ENTRY DomainEntries[] = {
      {0, "LOC", 0, 0, 4, 0}, {0, "IDS", 0, 0, 4, 0}};
  static const D3D12_SO_DECLARATION_ENTRY RecordEntries[] = {
      {0, "LOCA", 0, 0, 4, 0}, {0, "LOCB", 0, 0, 2, 0}, {0, "IDS", 0, 0, 4, 0}};
  static const UINT DomainStride = RecordBytes, RecordStride = 40;
  if (S.SO) {
    bool Record = S.GS != nullptr;
    Desc.StreamOutput.pSODeclaration = Record ? RecordEntries : DomainEntries;
    Desc.StreamOutput.NumEntries = Record ? UINT(std::size(RecordEntries))
                                          : UINT(std::size(DomainEntries));
    Desc.StreamOutput.pBufferStrides = Record ? &RecordStride : &DomainStride;
    Desc.StreamOutput.NumStrides = 1;
    Desc.StreamOutput.RasterizedStream =
        Target ? 0 : D3D12_SO_NO_RASTERIZED_STREAM;
  }
  return check(
      "Create tessellation pipeline",
      Ctx.Device->CreateGraphicsPipelineState(&Desc, IID_PPV_ARGS(&Pipeline)));
}

/// The hull stage's root constants: edge factors, inside factors, and one
/// patch whose first edge factor is replaced.
struct Factors {
  std::array<float, 4> Edges{};
  std::array<float, 2> Insides{};
  std::uint32_t CullPrim = 0xffffffffu;
  float CullValue = 0;
};

/// One recorded command list with stream-output targets, an optional
/// render target and readbacks.
class Frame {
public:
  explicit Frame(Context &Ctx) : Ctx(Ctx) {}

  HRESULT begin(bool Target) {
    ID3D12Device *Device = Ctx.Device;
    HRESULT Result =
        check("CreateCommandAllocator",
              Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                             IID_PPV_ARGS(&Allocator)));
    if (SUCCEEDED(Result))
      Result = check("CreateCommandList",
                     Device->CreateCommandList(
                         0, D3D12_COMMAND_LIST_TYPE_DIRECT, Allocator.Get(),
                         nullptr, IID_PPV_ARGS(&List)));
    if (SUCCEEDED(Result) && Target) {
      D3D12_DESCRIPTOR_HEAP_DESC RTVDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
      Result =
          check("Create RTV heap",
                Device->CreateDescriptorHeap(&RTVDesc, IID_PPV_ARGS(&RTVs)));
      D3D12_HEAP_PROPERTIES Default{D3D12_HEAP_TYPE_DEFAULT};
      D3D12_RESOURCE_DESC Desc{};
      Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
      Desc.Width = Size;
      Desc.Height = Size;
      Desc.DepthOrArraySize = 1;
      Desc.MipLevels = 1;
      Desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
      Desc.SampleDesc.Count = 1;
      Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
      if (SUCCEEDED(Result))
        Result = check("Create render target",
                       Device->CreateCommittedResource(
                           &Default, D3D12_HEAP_FLAG_NONE, &Desc,
                           D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                           IID_PPV_ARGS(&RenderTarget)));
      if (SUCCEEDED(Result)) {
        D3D12_CPU_DESCRIPTOR_HANDLE RTV =
            RTVs->GetCPUDescriptorHandleForHeapStart();
        Device->CreateRenderTargetView(RenderTarget.Get(), nullptr, RTV);
        const float Clear[4] = {-1, -1, -1, -1};
        List->ClearRenderTargetView(RTV, Clear, 0, nullptr);
        List->OMSetRenderTargets(1, &RTV, FALSE, nullptr);
      }
    }
    if (FAILED(Result))
      return Result;
    List->SetGraphicsRootSignature(Ctx.Root.Get());
    List->SetGraphicsRoot32BitConstant(1, DomainTag, 0);
    D3D12_VIEWPORT VP{0, 0, Size, Size, 0, 1};
    D3D12_RECT Scissor{0, 0, LONG(Size), LONG(Size)};
    List->RSSetViewports(1, &VP);
    List->RSSetScissorRects(1, &Scissor);
    return S_OK;
  }

  HRESULT upload(const void *Data, UINT64 Bytes,
                 D3D12_GPU_VIRTUAL_ADDRESS &Address) {
    ComPtr<ID3D12Resource> Upload;
    HRESULT Result = createBuffer(Ctx.Device, D3D12_HEAP_TYPE_UPLOAD, Bytes,
                                  D3D12_RESOURCE_STATE_GENERIC_READ, Upload);
    void *Mapped = nullptr;
    D3D12_RANGE Empty{0, 0};
    if (SUCCEEDED(Result))
      Result = check("Map upload", Upload->Map(0, &Empty, &Mapped));
    if (FAILED(Result))
      return Result;
    if (Bytes)
      std::memcpy(Mapped, Data, size_t(Bytes));
    Upload->Unmap(0, nullptr);
    Address = Upload->GetGPUVirtualAddress();
    Keep.push_back(Upload);
    return S_OK;
  }

  void factors(const Factors &F) {
    std::uint32_t Words[8];
    std::memcpy(Words, F.Edges.data(), 16);
    std::memcpy(Words + 4, F.Insides.data(), 8);
    Words[6] = F.CullPrim;
    std::memcpy(Words + 7, &F.CullValue, 4);
    List->SetGraphicsRoot32BitConstants(0, 8, Words, 0);
  }

  /// Binds a sentinel-filled stream-output buffer of \p Bytes bytes and
  /// reads it and its filled size back on submit.
  HRESULT streamOutput(UINT64 Bytes, std::vector<std::uint8_t> &Out,
                       std::uint32_t &Filled) {
    ComPtr<ID3D12Resource> Buffer, Counter;
    std::vector<std::uint8_t> Initial(size_t(Bytes), Sentinel);
    HRESULT Result = fill(Initial, Buffer);
    std::uint32_t Zero = 0;
    std::vector<std::uint8_t> ZeroBytes(4);
    std::memcpy(ZeroBytes.data(), &Zero, 4);
    if (SUCCEEDED(Result))
      Result = fill(ZeroBytes, Counter);
    if (FAILED(Result))
      return Result;
    D3D12_STREAM_OUTPUT_BUFFER_VIEW View{Buffer->GetGPUVirtualAddress(), Bytes,
                                         Counter->GetGPUVirtualAddress()};
    List->SOSetTargets(0, 1, &View);
    Reads.push_back({Buffer, Bytes, &Out, nullptr});
    Reads.push_back({Counter, 4, nullptr, &Filled});
    return S_OK;
  }

  HRESULT draw(ID3D12PipelineState *Pipeline, UINT ControlPoints,
               UINT VertexCount, UINT Instances = 1,
               const std::vector<std::uint32_t> *Indices = nullptr,
               const std::vector<Vertex> *Custom = nullptr) {
    std::vector<Vertex> V = Custom ? *Custom : vertices(VertexCount);
    std::vector<unsigned char> Bytes(V.size() * sizeof(Vertex));
    std::memcpy(Bytes.data(), V.data(), Bytes.size());
    UINT64 VertexBytes = Bytes.size();
    if (Indices) {
      Bytes.resize(Bytes.size() + Indices->size() * 4);
      std::memcpy(Bytes.data() + VertexBytes, Indices->data(),
                  Indices->size() * 4);
    }
    D3D12_GPU_VIRTUAL_ADDRESS Address = 0;
    HRESULT Result = upload(Bytes.data(), Bytes.size(), Address);
    if (FAILED(Result))
      return Result;
    D3D12_VERTEX_BUFFER_VIEW View{Address, UINT(VertexBytes), sizeof(Vertex)};
    List->SetPipelineState(Pipeline);
    List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY(
        D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST + ControlPoints - 1));
    List->IASetVertexBuffers(0, 1, &View);
    if (Indices) {
      D3D12_INDEX_BUFFER_VIEW IB{Address + VertexBytes,
                                 UINT(Indices->size() * 4),
                                 DXGI_FORMAT_R32_UINT};
      List->IASetIndexBuffer(&IB);
      List->DrawIndexedInstanced(UINT(Indices->size()), Instances, 0, 0, 0);
    } else {
      List->DrawInstanced(VertexCount, Instances, 0, 0);
    }
    return S_OK;
  }

  // Reads the render target back on submit.
  void readTarget(std::vector<std::array<float, 4>> &Out) { Pixels = &Out; }

  HRESULT submit() {
    if (Pixels) {
      D3D12_RESOURCE_DESC Desc = RenderTarget->GetDesc();
      UINT Rows = 0;
      UINT64 RowBytes = 0, Total = 0;
      Ctx.Device->GetCopyableFootprints(&Desc, 0, 1, 0, &Footprint, &Rows,
                                        &RowBytes, &Total);
      HRESULT Result =
          createBuffer(Ctx.Device, D3D12_HEAP_TYPE_READBACK, Total,
                       D3D12_RESOURCE_STATE_COPY_DEST, PixelReadback);
      if (FAILED(Result))
        return Result;
      transition(RenderTarget.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                 D3D12_RESOURCE_STATE_COPY_SOURCE);
      D3D12_TEXTURE_COPY_LOCATION Dst{PixelReadback.Get(),
                                      D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      Dst.PlacedFootprint = Footprint;
      D3D12_TEXTURE_COPY_LOCATION Src{
          RenderTarget.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
    }
    for (Read &R : Reads) {
      HRESULT Result =
          createBuffer(Ctx.Device, D3D12_HEAP_TYPE_READBACK, R.Bytes,
                       D3D12_RESOURCE_STATE_COPY_DEST, R.Readback);
      if (FAILED(Result))
        return Result;
      transition(R.Source.Get(), D3D12_RESOURCE_STATE_STREAM_OUT,
                 D3D12_RESOURCE_STATE_COPY_SOURCE);
      List->CopyBufferRegion(R.Readback.Get(), 0, R.Source.Get(), 0, R.Bytes);
    }
    HRESULT Result = check("Close tessellation list", List->Close());
    if (FAILED(Result))
      return Result;
    ID3D12CommandList *Lists[] = {List.Get()};
    Ctx.Queue->ExecuteCommandLists(1, Lists);
    Result = waitForQueue(Ctx.Device, Ctx.Queue);
    if (SUCCEEDED(Result))
      Result = check("Device health", Ctx.Device->GetDeviceRemovedReason());
    for (Read &R : Reads) {
      if (FAILED(Result))
        break;
      unsigned char *Bytes = nullptr;
      Result =
          check("Map buffer readback",
                R.Readback->Map(0, nullptr, reinterpret_cast<void **>(&Bytes)));
      if (FAILED(Result))
        break;
      if (R.Out)
        R.Out->assign(Bytes, Bytes + R.Bytes);
      else
        std::memcpy(R.Filled, Bytes, 4);
      D3D12_RANGE Written{0, 0};
      R.Readback->Unmap(0, &Written);
    }
    if (SUCCEEDED(Result) && Pixels) {
      unsigned char *Bytes = nullptr;
      Result = check(
          "Map readback",
          PixelReadback->Map(0, nullptr, reinterpret_cast<void **>(&Bytes)));
      if (SUCCEEDED(Result)) {
        Pixels->resize(Size * Size);
        for (UINT Y = 0; Y < Size; ++Y)
          std::memcpy(Pixels->data() + Y * Size,
                      Bytes + Footprint.Offset +
                          Y * Footprint.Footprint.RowPitch,
                      Size * 16);
        D3D12_RANGE Written{0, 0};
        PixelReadback->Unmap(0, &Written);
      }
    }
    return Result;
  }

  ComPtr<ID3D12GraphicsCommandList> List;

private:
  HRESULT fill(const std::vector<std::uint8_t> &Initial,
               ComPtr<ID3D12Resource> &Out) {
    D3D12_GPU_VIRTUAL_ADDRESS Source = 0;
    HRESULT Result =
        createBuffer(Ctx.Device, D3D12_HEAP_TYPE_DEFAULT, Initial.size(),
                     D3D12_RESOURCE_STATE_COPY_DEST, Out);
    if (SUCCEEDED(Result))
      Result = upload(Initial.data(), Initial.size(), Source);
    if (FAILED(Result))
      return Result;
    List->CopyBufferRegion(Out.Get(), 0, Keep.back().Get(), 0, Initial.size());
    transition(Out.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_STREAM_OUT);
    return S_OK;
  }

  void transition(ID3D12Resource *Resource, D3D12_RESOURCE_STATES Before,
                  D3D12_RESOURCE_STATES After) {
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Transition = {Resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          Before, After};
    List->ResourceBarrier(1, &Barrier);
  }

  struct Read {
    ComPtr<ID3D12Resource> Source;
    UINT64 Bytes;
    std::vector<std::uint8_t> *Out;
    std::uint32_t *Filled;
    ComPtr<ID3D12Resource> Readback;
  };

  Context &Ctx;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12DescriptorHeap> RTVs;
  ComPtr<ID3D12Resource> RenderTarget, PixelReadback;
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT Footprint{};
  std::vector<std::array<float, 4>> *Pixels = nullptr;
  std::vector<ComPtr<ID3D12Resource>> Keep;
  std::vector<Read> Reads;
};

//===----------------------------------------------------------------------===//
// Expected stream output
//===----------------------------------------------------------------------===//

void put(std::vector<std::uint8_t> &Bytes, size_t Offset, float Value) {
  std::memcpy(Bytes.data() + Offset, &Value, 4);
}

void put(std::vector<std::uint8_t> &Bytes, size_t Offset, std::uint32_t Value) {
  std::memcpy(Bytes.data() + Offset, &Value, 4);
}

float word(const std::vector<std::uint8_t> &Bytes, size_t Offset) {
  float F;
  std::memcpy(&F, Bytes.data() + Offset, 4);
  return F;
}

std::uint32_t uword(const std::vector<std::uint8_t> &Bytes, size_t Offset) {
  std::uint32_t U;
  std::memcpy(&U, Bytes.data() + Offset, 4);
  return U;
}

/// Compares stream-output records of \p Stride bytes, printing the first
/// mismatched records as words.
HRESULT compareRecords(const std::string &Name,
                       const std::vector<std::uint8_t> &Got,
                       const std::vector<std::uint8_t> &Want, UINT Stride) {
  size_t Common = std::min(Got.size(), Want.size());
  unsigned Mismatches = 0;
  for (size_t R = 0; R * Stride < Common; ++R) {
    size_t Base = R * Stride;
    size_t Bytes = std::min<size_t>(Stride, Common - Base);
    if (std::memcmp(Got.data() + Base, Want.data() + Base, Bytes) == 0)
      continue;
    if (++Mismatches > 6)
      continue;
    std::string Line = Name + " record " + std::to_string(R) + ":";
    for (size_t W = 0; W + 4 <= Bytes; W += 4) {
      char Buffer[96];
      std::snprintf(Buffer, sizeof(Buffer), " %g/%g",
                    double(word(Got, Base + W)), double(word(Want, Base + W)));
      if (uword(Got, Base + W) != uword(Want, Base + W))
        std::snprintf(Buffer, sizeof(Buffer), " [%08x/%08x]",
                      uword(Got, Base + W), uword(Want, Base + W));
      Line += Buffer;
    }
    std::fprintf(stderr, "%s (got/expected)\n", Line.c_str());
  }
  if (Mismatches)
    std::fprintf(stderr, "%s: %u mismatched records\n", Name.c_str(),
                 Mismatches);
  if (Got.size() != Want.size())
    std::fprintf(stderr, "%s: got %zu bytes, expected %zu\n", Name.c_str(),
                 Got.size(), Want.size());
  return Mismatches || Got.size() != Want.size() ? E_FAIL : S_OK;
}

/// FNV-1a over a case's stream output, folded into a group digest.
std::uint64_t digest(std::uint64_t Hash, const std::vector<std::uint8_t> &B) {
  for (std::uint8_t Byte : B) {
    Hash ^= Byte;
    Hash *= 0x100000001b3ull;
  }
  return Hash;
}

constexpr std::uint64_t DigestSeed = 0xcbf29ce484222325ull;

//===----------------------------------------------------------------------===//
// Domains and partitionings
//===----------------------------------------------------------------------===//

struct DomainInfo {
  const char *Name;
  TessellatorDomain Domain;
  UINT ControlPoints;
  const wchar_t *DS;
};

constexpr DomainInfo Domains[] = {
    {"tri", TessellatorDomain::Triangle, 3, L"TriDS"},
    {"quad", TessellatorDomain::Quad, 4, L"QuadDS"},
    {"isoline", TessellatorDomain::Isoline, 2, L"IsoDS"}};

struct PartitioningInfo {
  const char *Name;
  TessPartitioning Partitioning;
};

constexpr PartitioningInfo Partitionings[] = {
    {"integer", TessPartitioning::Integer},
    {"pow2", TessPartitioning::Pow2},
    {"fractional_odd", TessPartitioning::FractionalOdd},
    {"fractional_even", TessPartitioning::FractionalEven}};

/// One hull shader of GraphicsTessellation.hlsl.
struct Hull {
  const wchar_t *HS;
  const DomainInfo *Domain;
  TessPartitioning Partitioning;
  TessOutputPrimitive Output;
  // [maxtessfactor]: shader model 5 tessellation clamps factors to it.
  float MaxFactor = std::numeric_limits<float>::infinity();
};

std::string factorText(const Factors &F) {
  char Buffer[160];
  std::snprintf(Buffer, sizeof(Buffer), "(%g %g %g %g / %g %g)",
                double(F.Edges[0]), double(F.Edges[1]), double(F.Edges[2]),
                double(F.Edges[3]), double(F.Insides[0]), double(F.Insides[1]));
  std::string Text = Buffer;
  if (F.CullPrim != 0xffffffffu) {
    std::snprintf(Buffer, sizeof(Buffer), " patch %u edge 0 = %g", F.CullPrim,
                  double(F.CullValue));
    Text += Buffer;
  }
  return Text;
}

/// The stream output of \p Patches patches (\p Instances times) through
/// \p H with factors \p F: per primitive vertex, its domain location and
/// the patch's IDs. Stock treats shader model 5 hull shaders (\p Legacy)
/// differently: an isoline's first factor is its density rather than its
/// detail, and fxc clamps every factor to [maxtessfactor] in the hull shader.
std::vector<std::uint8_t> expectedDomainOutput(const Hull &H, const Factors &F,
                                               UINT Patches, UINT Instances,
                                               bool Legacy) {
  std::vector<std::uint8_t> Bytes;
  UINT N = H.Domain->ControlPoints;
  for (UINT Instance = 0; Instance < Instances; ++Instance)
    for (UINT P = 0; P < Patches; ++P) {
      TessFactors T;
      for (int E = 0; E < 4; ++E)
        T.Edges[E] = F.Edges[E];
      if (P == F.CullPrim)
        T.Edges[0] = F.CullValue;
      T.Inside = {F.Insides[0], F.Insides[1]};
      Factors Seen = F;
      if (Legacy) {
        for (float &X : T.Edges)
          X = X > H.MaxFactor ? H.MaxFactor : X;
        for (float &X : T.Inside)
          X = X > H.MaxFactor ? H.MaxFactor : X;
        Seen.Insides = {T.Inside[0], T.Inside[1]};
      }
      TessFactors Used = T;
      if (Legacy && H.Domain->Domain == TessellatorDomain::Isoline)
        std::swap(Used.Edges[0], Used.Edges[1]);
      TessellatedPatch Patch =
          tessellateD3D(H.Domain->Domain, H.Partitioning, H.Output, Used);
      std::uint32_t LastInput = P * N + N - 1;
      std::uint32_t Ids[4] = {P, 1000 * P + LastInput,
                              LastInput + 100 * (N - 1) + 10000 * P, DomainTag};
      for (std::uint32_t Index : Patch.Indices) {
        const DomainPoint &D = Patch.Points[Index];
        size_t Base = Bytes.size();
        Bytes.resize(Base + RecordBytes);
        put(Bytes, Base, D.U);
        put(Bytes, Base + 4, D.V);
        switch (H.Domain->Domain) {
        case TessellatorDomain::Triangle:
          put(Bytes, Base + 8, D.W);
          put(Bytes, Base + 12, Seen.Insides[0]);
          break;
        case TessellatorDomain::Quad:
          put(Bytes, Base + 8, Seen.Insides[0]);
          put(Bytes, Base + 12, Seen.Insides[1]);
          break;
        case TessellatorDomain::Isoline:
          put(Bytes, Base + 8, T.Edges[0]);
          put(Bytes, Base + 12, T.Edges[1]);
          break;
        }
        for (int K = 0; K < 4; ++K)
          put(Bytes, Base + 16 + 4 * K, Ids[K]);
      }
    }
  return Bytes;
}

/// Draws \p Patches patches through \p H once per factor set and checks
/// every case's stream output against the reference tessellator, folding
/// each into \p Digest.
HRESULT domainCases(Context &Ctx, const std::string &Group, const Hull &H,
                    const std::vector<Factors> &Cases, std::uint64_t &Digest,
                    UINT Patches = 2, UINT Instances = 1) {
  Shape S;
  S.HS = H.HS;
  S.DS = H.Domain->DS;
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createPipeline(Ctx, S, Pipeline);
  Frame F(Ctx);
  if (SUCCEEDED(Result))
    Result = F.begin(false);
  std::vector<std::vector<std::uint8_t>> Want(Cases.size()), Got(Cases.size());
  std::vector<std::uint32_t> Filled(Cases.size());
  for (size_t I = 0; I < Cases.size() && SUCCEEDED(Result); ++I) {
    Want[I] = expectedDomainOutput(H, Cases[I], Patches, Instances, Ctx.Legacy);
    // Room past the expected output catches extra primitives.
    Result =
        F.streamOutput(Want[I].size() + 4 * RecordBytes * 3, Got[I], Filled[I]);
    if (SUCCEEDED(Result)) {
      F.factors(Cases[I]);
      Result = F.draw(Pipeline.Get(), H.Domain->ControlPoints,
                      Patches * H.Domain->ControlPoints, Instances);
    }
  }
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (FAILED(Result))
    return pass(Group, Result);
  for (size_t I = 0; I < Cases.size(); ++I) {
    std::string Name = Group + " " + factorText(Cases[I]);
    std::vector<std::uint8_t> Written(
        Got[I].begin(),
        Got[I].begin() + std::min<size_t>(Filled[I], Got[I].size()));
    if (FAILED(compareRecords(Name, Written, Want[I], RecordBytes)))
      Result = E_FAIL;
    for (size_t B = Want[I].size(); B < Got[I].size(); ++B)
      if (Got[I][B] != Sentinel) {
        std::fprintf(stderr, "%s: wrote past its output\n", Name.c_str());
        Result = E_FAIL;
        break;
      }
    Digest = digest(Digest, Written);
  }
  return pass(Group, Result);
}

Factors uniform(float X) { return {{X, X, X, X}, {X, X}}; }

std::vector<Factors> factorCases() {
  std::vector<Factors> Cases;
  for (float X : {1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f, 7.0f, 8.0f, 13.0f, 16.0f,
                  33.0f, 64.0f})
    Cases.push_back(uniform(X));
  for (float X : {1.25f, 1.5f, 2.3f, 2.5f, 3.7f, 4.5f, 6.1f, 9.99f, 17.25f,
                  31.5f, 62.7f, 63.5f})
    Cases.push_back(uniform(X));
  // Mixed edges and insides.
  Cases.push_back({{1.2f, 5.7f, 2.5f, 9.1f}, {3.3f, 7.6f}});
  Cases.push_back({{2, 3, 4, 5}, {6, 7}});
  Cases.push_back({{7, 1, 1, 1}, {1, 1}});
  Cases.push_back({{1, 1, 1, 1}, {2.5f, 1}});
  Cases.push_back({{1, 1, 1, 1}, {1, 4}});
  Cases.push_back({{4, 4, 4, 4}, {1, 1}});
  Cases.push_back({{3, 8, 2, 6}, {9, 2}});
  Cases.push_back({{5.5f, 2.2f, 11.9f, 3.1f}, {2.2f, 12.6f}});
  Cases.push_back({{1.00001f, 1, 1, 1}, {1, 1}});
  Cases.push_back({{40, 20, 10, 5}, {30, 15}});
  Cases.push_back({{3, 4, 5, 6}, {3, 12}});
  Cases.push_back({{6, 5, 4, 3}, {7, 10}});
  Cases.push_back({{2, 9, 2, 9}, {12, 5}});
  // Clamping: above the maximum, below the minimum, and NaN, zero and
  // negative inside factors.
  float NaN = std::numeric_limits<float>::quiet_NaN();
  Cases.push_back(uniform(100.0f));
  Cases.push_back(uniform(0.25f));
  Cases.push_back({{3, 3, 3, 3}, {NaN, NaN}});
  Cases.push_back({{3, 3, 3, 3}, {0, 0}});
  Cases.push_back({{5, 6, 7, 8}, {-1, 200}});
  // A zero, negative or NaN edge factor culls the patch.
  for (float Cull : {0.0f, -1.0f, NaN, -0.0f}) {
    Factors F = uniform(3.5f);
    F.CullPrim = 0;
    F.CullValue = Cull;
    Cases.push_back(F);
  }
  for (float Cull : {0.0f, NaN}) {
    Factors F = uniform(4.0f);
    F.CullPrim = 1;
    F.CullValue = Cull;
    Cases.push_back(F);
  }
  return Cases;
}

// Digests stock WARP's stream output produced for each domain and
// partitioning group, in Domains x Partitionings order, followed by the
// output-topology groups: [0] for DXIL hull shaders, [1] for shader model 5.
constexpr std::uint64_t StockDigests[2][17] = {{
                                                   0x1834fc184a81c020ull,
                                                   0x1834fc184a81c020ull,
                                                   0x61c49c03b1780285ull,
                                                   0x633b11ac64faf72dull,
                                                   0x0a3e9f520ecc7b0eull,
                                                   0x0a3e9f520ecc7b0eull,
                                                   0x3c55cd83dd64bcf9ull,
                                                   0x1d07c0aa0f83aab5ull,
                                                   0x1715b6643e9d8ba9ull,
                                                   0x1715b6643e9d8ba9ull,
                                                   0xc128ca404e90cfa9ull,
                                                   0x84224ef4345c94fdull,
                                                   0x3f4bc3ced0480051ull,
                                                   0xa6b00e87f59fc378ull,
                                                   0x232d95dcf3d08555ull,
                                                   0x9d858997600855e6ull,
                                                   0xf2cef222112af5e1ull,
                                               },
                                               {
                                                   0x1834fc184a81c020ull,
                                                   0x1834fc184a81c020ull,
                                                   0x61c49c03b1780285ull,
                                                   0x633b11ac64faf72dull,
                                                   0x0a3e9f520ecc7b0eull,
                                                   0x0a3e9f520ecc7b0eull,
                                                   0x3c55cd83dd64bcf9ull,
                                                   0x1d07c0aa0f83aab5ull,
                                                   0xc043dfeb431efa99ull,
                                                   0xc043dfeb431efa99ull,
                                                   0x1364c367be67b65dull,
                                                   0x47f27a73043f51ddull,
                                                   0x3f4bc3ced0480051ull,
                                                   0xa6b00e87f59fc378ull,
                                                   0x232d95dcf3d08555ull,
                                                   0x9d858997600855e6ull,
                                                   0x2cd4d7f59f5c27d9ull,
                                               }};

HRESULT exerciseDomains(Context &Ctx) {
  static const wchar_t *const Names[3][4] = {
      {L"TriIntegerHS", L"TriPow2HS", L"TriOddHS", L"TriEvenHS"},
      {L"QuadIntegerHS", L"QuadPow2HS", L"QuadOddHS", L"QuadEvenHS"},
      {L"IsoIntegerHS", L"IsoPow2HS", L"IsoOddHS", L"IsoEvenHS"}};
  std::vector<Factors> Cases = factorCases();
  std::vector<Hull> Hulls;
  for (size_t D = 0; D < 3; ++D)
    for (size_t P = 0; P < 4; ++P)
      Hulls.push_back({Names[D][P], &Domains[D], Partitionings[P].Partitioning,
                       D == 2 ? TessOutputPrimitive::Line
                              : TessOutputPrimitive::TriangleCw});
  Hulls.push_back({L"TriEvenCcwHS", &Domains[0],
                   TessPartitioning::FractionalEven,
                   TessOutputPrimitive::TriangleCcw});
  Hulls.push_back({L"TriOddPointHS", &Domains[0],
                   TessPartitioning::FractionalOdd,
                   TessOutputPrimitive::Point});
  Hulls.push_back({L"QuadOddCcwHS", &Domains[1],
                   TessPartitioning::FractionalOdd,
                   TessOutputPrimitive::TriangleCcw});
  Hulls.push_back({L"QuadIntegerPointHS", &Domains[1],
                   TessPartitioning::Integer, TessOutputPrimitive::Point});
  Hulls.push_back({L"IsoEvenPointHS", &Domains[2],
                   TessPartitioning::FractionalEven,
                   TessOutputPrimitive::Point});
  static const char *const OutputNames[] = {"point", "line", "triangle_cw",
                                            "triangle_ccw"};
  HRESULT Result = S_OK;
  bool Record =
      GetEnvironmentVariableW(L"FEME_TESSELLATION_RECORD", nullptr, 0) != 0;
  for (size_t I = 0; I < Hulls.size(); ++I) {
    const Hull &H = Hulls[I];
    std::string Group = std::string("tessellation ") + H.Domain->Name + " " +
                        Partitionings[size_t(H.Partitioning)].Name + " " +
                        OutputNames[size_t(H.Output)];
    std::uint64_t Digest = DigestSeed;
    if (FAILED(domainCases(Ctx, Group, H, Cases, Digest)))
      Result = E_FAIL;
    if (Record)
      std::printf("%s digest 0x%016llxull\n", Group.c_str(),
                  static_cast<unsigned long long>(Digest));
    else if (Digest != StockDigests[Ctx.Legacy][I]) {
      std::fprintf(
          stderr, "%s: digest 0x%016llx differs from stock's 0x%016llx\n",
          Group.c_str(), static_cast<unsigned long long>(Digest),
          static_cast<unsigned long long>(StockDigests[Ctx.Legacy][I]));
      Result = E_FAIL;
    }
  }
  // SV_PrimitiveID restarts with each instance.
  std::uint64_t Unused = DigestSeed;
  if (FAILED(domainCases(Ctx, "tessellation instanced", Hulls[1],
                         {uniform(2.5f)}, Unused, 2, 3)))
    Result = E_FAIL;
  return Result;
}

//===----------------------------------------------------------------------===//
// Hull, domain, geometry and pixel shaders together
//===----------------------------------------------------------------------===//

using Pixels = std::vector<std::array<float, 4>>;

// Two quad patches covering the left and right halves of the target, with
// control points top-left, top-right, bottom-left, bottom-right.
std::vector<Vertex> halves() {
  std::vector<Vertex> V;
  for (int P = 0; P < 2; ++P) {
    float Left = P ? 0.0f : -1.0f, Right = P ? 1.0f : 0.0f;
    for (int K = 0; K < 4; ++K)
      V.push_back({{(K & 1) ? Right : Left, (K & 2) ? -1.0f : 1.0f, 0.5f, 1},
                   {0, 0, 0, 0}});
  }
  return V;
}

HRESULT renderCase(Context &Ctx, const std::string &Name, const Shape &S,
                   const Factors &F, bool GS) {
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createPipeline(Ctx, S, Pipeline);
  Frame Fr(Ctx);
  Pixels Got;
  if (SUCCEEDED(Result))
    Result = Fr.begin(true);
  if (SUCCEEDED(Result)) {
    Fr.factors(F);
    std::vector<Vertex> V = halves();
    Result = Fr.draw(Pipeline.Get(), 4, 8, 1, nullptr, &V);
  }
  if (SUCCEEDED(Result)) {
    Fr.readTarget(Got);
    Result = Fr.submit();
  }
  if (FAILED(Result))
    return pass(Name, Result);
  unsigned Mismatches = 0;
  for (UINT Y = 0; Y < Size; ++Y)
    for (UINT X = 0; X < Size; ++X) {
      std::uint32_t P = X < Size / 2 ? 0 : 1;
      std::uint32_t LastInput = 4 * P + 3;
      std::array<float, 4> Want = {
          float(GS ? 2 * P + 1 : P), float(1000 * P + LastInput),
          float(LastInput + 300 + 10000 * P), float(DomainTag)};
      const std::array<float, 4> &G = Got[Y * Size + X];
      if (G != Want && ++Mismatches <= 6)
        std::fprintf(stderr,
                     "%s (%u,%u): got (%g %g %g %g) expected (%g %g %g %g)\n",
                     Name.c_str(), X, Y, double(G[0]), double(G[1]),
                     double(G[2]), double(G[3]), double(Want[0]),
                     double(Want[1]), double(Want[2]), double(Want[3]));
    }
  if (Mismatches) {
    std::fprintf(stderr, "%s: %u mismatched pixels\n", Name.c_str(),
                 Mismatches);
    Result = E_FAIL;
  }
  return pass(Name, Result);
}

// A geometry shader after tessellation writing one stream-output record
// per tessellated triangle.
HRESULT geometryRecordCase(Context &Ctx) {
  std::string Name = "tessellation geometry stream-output";
  Shape S;
  S.HS = L"QuadOddHS";
  S.DS = L"QuadDS";
  S.GS = L"RecordGS";
  Factors F{{2.5f, 3.25f, 1.5f, 4.75f}, {3.5f, 2.25f}};
  constexpr UINT Instances = 2, Patches = 2, Stride = 40;
  std::vector<std::uint8_t> Want;
  for (UINT I = 0; I < Instances; ++I)
    for (UINT P = 0; P < Patches; ++P) {
      TessFactors T;
      T.Edges = F.Edges;
      T.Inside = F.Insides;
      TessellatedPatch Patch = tessellateD3D(
          TessellatorDomain::Quad, TessPartitioning::FractionalOdd,
          TessOutputPrimitive::TriangleCw, T);
      std::uint32_t LastInput = 4 * P + 3;
      std::uint32_t Ids[4] = {0, 1000 * P + LastInput,
                              LastInput + 300 + 10000 * P, DomainTag};
      for (size_t K = 0; K + 3 <= Patch.Indices.size(); K += 3) {
        Ids[0] = P + std::uint32_t(K / 3);
        size_t Base = Want.size();
        Want.resize(Base + Stride);
        for (int V = 0; V < 3; ++V) {
          const DomainPoint &D = Patch.Points[Patch.Indices[K + V]];
          put(Want, Base + 8 * V, D.U);
          put(Want, Base + 8 * V + 4, D.V);
        }
        for (int J = 0; J < 4; ++J)
          put(Want, Base + 24 + 4 * J, Ids[J]);
      }
    }
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createPipeline(Ctx, S, Pipeline);
  Frame Fr(Ctx);
  std::vector<std::uint8_t> Got;
  std::uint32_t Filled = 0;
  if (SUCCEEDED(Result))
    Result = Fr.begin(false);
  if (SUCCEEDED(Result))
    Result = Fr.streamOutput(Want.size() + 4 * Stride, Got, Filled);
  if (SUCCEEDED(Result)) {
    Fr.factors(F);
    Result = Fr.draw(Pipeline.Get(), 4, 4 * Patches, Instances);
  }
  if (SUCCEEDED(Result))
    Result = Fr.submit();
  if (SUCCEEDED(Result)) {
    if (Filled != Want.size()) {
      std::fprintf(stderr, "%s: filled size %u, expected %zu\n", Name.c_str(),
                   Filled, Want.size());
      Result = E_FAIL;
    } else {
      Got.resize(Want.size());
      Result = compareRecords(Name, Got, Want, Stride);
    }
  }
  return pass(Name, Result);
}

// Factors above [maxtessfactor] are clamped to it for a shader model 5 hull
// shader and tessellate unchanged for a DXIL one.
HRESULT maxFactorCase(Context &Ctx) {
  Hull H{L"QuadMaxHS", &Domains[1], TessPartitioning::Integer,
         TessOutputPrimitive::TriangleCw, 5.0f};
  std::uint64_t Unused = DigestSeed;
  return domainCases(Ctx, "tessellation maxtessfactor", H,
                     {uniform(9.0f), uniform(64.0f), uniform(3.5f)}, Unused);
}

HRESULT exercisePipeline(Context &Ctx) {
  HRESULT Result = S_OK;
  Factors F{{3.7f, 2.2f, 5.1f, 1.4f}, {4.6f, 2.9f}};
  Shape S;
  S.HS = L"QuadOddHS";
  S.DS = L"RenderDS";
  S.PS = L"RenderPS";
  S.SO = false;
  if (FAILED(renderCase(Ctx, "tessellation render", S, F, false)))
    Result = E_FAIL;
  S.GS = L"RenderGS";
  S.PS = L"RenderGSPS";
  if (FAILED(renderCase(Ctx, "tessellation geometry render", S, F, true)))
    Result = E_FAIL;
  S.HS = L"QuadEvenHS";
  if (FAILED(renderCase(Ctx, "tessellation geometry render even", S,
                        uniform(6.3f), true)))
    Result = E_FAIL;
  if (FAILED(geometryRecordCase(Ctx)))
    Result = E_FAIL;
  if (FAILED(maxFactorCase(Ctx)))
    Result = E_FAIL;
  return Result;
}

//===----------------------------------------------------------------------===//
// Patch lists of 1 to 32 control points
//===----------------------------------------------------------------------===//

/// The stream output of \p Patch.size() patches of \p N control points
/// through PatchNHS and PatchDS; \p Vertices names each patch's vertices.
std::vector<std::uint8_t>
expectedPatchOutput(UINT N, const std::vector<std::vector<UINT>> &Patches) {
  // The minimum quad tessellation: two triangles.
  static const float Corners[6][2] = {{0, 0}, {1, 0}, {0, 1},
                                      {1, 0}, {1, 1}, {0, 1}};
  std::vector<std::uint8_t> Bytes;
  for (UINT P = 0; P < Patches.size(); ++P) {
    std::uint32_t Tag = 0;
    for (UINT J = 0; J < N; ++J)
      Tag += Patches[P][J] * (J + 1);
    std::uint32_t Ids[4] = {P, Tag, Patches[P][N - 1] + 10000 * P, DomainTag};
    for (const float *C : Corners) {
      size_t Base = Bytes.size();
      Bytes.resize(Base + RecordBytes);
      put(Bytes, Base, C[0]);
      put(Bytes, Base + 4, C[1]);
      put(Bytes, Base + 8, 0.0f);
      put(Bytes, Base + 12, 0.0f);
      for (int K = 0; K < 4; ++K)
        put(Bytes, Base + 16 + 4 * K, Ids[K]);
    }
  }
  return Bytes;
}

HRESULT patchCase(Context &Ctx, UINT N) {
  std::string Name = "patch-list " + std::to_string(N) + " control points";
  std::wstring HS = L"Patch" + std::to_wstring(N) + L"HS";
  Shape S;
  S.HS = HS.c_str();
  S.DS = L"PatchDS";
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createPipeline(Ctx, S, Pipeline);
  // Three patches plus a trailing incomplete one, which is dropped; then
  // an indexed draw of two patches whose indices run backwards.
  std::vector<std::vector<UINT>> Plain(3), Indexed(2);
  for (UINT P = 0; P < 3; ++P)
    for (UINT J = 0; J < N; ++J)
      Plain[P].push_back(P * N + J);
  std::vector<std::uint32_t> Indices;
  for (UINT P = 0; P < 2; ++P)
    for (UINT J = 0; J < N; ++J) {
      Indices.push_back(2 * N - 1 - (P * N + J));
      Indexed[P].push_back(Indices.back());
    }
  std::vector<std::uint8_t> WantPlain = expectedPatchOutput(N, Plain);
  std::vector<std::uint8_t> WantIndexed = expectedPatchOutput(N, Indexed);
  Frame F(Ctx);
  std::vector<std::uint8_t> GotPlain, GotIndexed;
  std::uint32_t FilledPlain = 0, FilledIndexed = 0;
  if (SUCCEEDED(Result))
    Result = F.begin(false);
  if (SUCCEEDED(Result))
    Result = F.streamOutput(WantPlain.size() + 6 * RecordBytes, GotPlain,
                            FilledPlain);
  if (SUCCEEDED(Result))
    Result = F.draw(Pipeline.Get(), N, 3 * N + (N > 1 ? N - 1 : 0));
  if (SUCCEEDED(Result))
    Result = F.streamOutput(WantIndexed.size() + 6 * RecordBytes, GotIndexed,
                            FilledIndexed);
  if (SUCCEEDED(Result))
    Result = F.draw(Pipeline.Get(), N, 2 * N, 1, &Indices);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (SUCCEEDED(Result)) {
    if (FilledPlain != WantPlain.size() ||
        FilledIndexed != WantIndexed.size()) {
      std::fprintf(stderr, "%s: filled sizes %u %u, expected %zu %zu\n",
                   Name.c_str(), FilledPlain, FilledIndexed, WantPlain.size(),
                   WantIndexed.size());
      Result = E_FAIL;
    } else {
      GotPlain.resize(WantPlain.size());
      GotIndexed.resize(WantIndexed.size());
      if (FAILED(compareRecords(Name, GotPlain, WantPlain, RecordBytes)) ||
          FAILED(compareRecords(Name + " indexed", GotIndexed, WantIndexed,
                                RecordBytes)))
        Result = E_FAIL;
    }
  }
  return pass(Name, Result);
}

HRESULT exercisePatchTopologies(Context &Ctx) {
  HRESULT Result = S_OK;
  for (UINT N = 1; N <= 32; ++N)
    if (FAILED(patchCase(Ctx, N)))
      Result = E_FAIL;
  return Result;
}
} // namespace

bool isGraphicsTessellationMode(const wchar_t *Mode) {
  for (const wchar_t *Known :
       {L"tessellation-domains", L"tessellation-pipeline", L"patch-topologies",
        L"tessellation-domains-dxbc", L"tessellation-pipeline-dxbc",
        L"patch-topologies-dxbc"})
    if (std::wcscmp(Mode, Known) == 0)
      return true;
  return false;
}

// --[reference-]graphics-pipeline MODE PREFIX, where PREFIX-<Entry>.dxil holds
// each GraphicsTessellation.hlsl entry, or, for the -dxbc modes, PREFIX is
// GraphicsTessellation.hlsl itself.
HRESULT exerciseGraphicsTessellation(ID3D12Device *Device,
                                     ID3D12CommandQueue *Queue,
                                     const wchar_t *Mode,
                                     const wchar_t *Prefix) {
  Context Ctx;
  Ctx.Device = Device;
  Ctx.Queue = Queue;
  Ctx.Prefix = Prefix;
  std::wstring Name = Mode;
  constexpr std::wstring_view Suffix = L"-dxbc";
  if (Name.size() > Suffix.size() &&
      Name.compare(Name.size() - Suffix.size(), Suffix.size(), Suffix) == 0) {
    Ctx.Legacy = true;
    Name.resize(Name.size() - Suffix.size());
  }
  HRESULT Result = createRoot(Ctx);
  if (FAILED(Result))
    return Result;
  if (Name == L"tessellation-domains")
    return exerciseDomains(Ctx);
  if (Name == L"tessellation-pipeline")
    return exercisePipeline(Ctx);
  if (Name == L"patch-topologies")
    return exercisePatchTopologies(Ctx);
  return E_INVALIDARG;
}
