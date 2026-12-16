//===- WarpGraphicsGeometryProbe.cpp - Geometry and stream-output cases ---===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Public-API checks of geometry shaders and stream output, shared by the
// owned and stock WARP probes. The geometry shaders in GraphicsGeometry.hlsl
// draw pixel-sized cells indexed by values the probe predicts -- the input
// vertex slot, SV_PrimitiveID, SV_GSInstanceID -- so each pixel has an exact
// expected colour, and stream output is checked byte for byte against the
// primitive assembly D3D12 defines, including the bytes it must not write.
//
//===----------------------------------------------------------------------===//

#include <windows.h>

#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

bool isGraphicsGeometryMode(const wchar_t *Mode);
HRESULT exerciseGraphicsGeometry(ID3D12Device *Device,
                                 ID3D12CommandQueue *Queue, const wchar_t *Mode,
                                 const wchar_t *Prefix);

namespace {
constexpr UINT Size = 32;
constexpr std::uint8_t Sentinel = 0xcd;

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

using Color = std::array<float, 4>;
using Expect = std::optional<Color>;
using Oracle = std::function<Expect(UINT, UINT)>;

struct Vertex {
  float P[4];
  float C[4];
};

constexpr D3D12_INPUT_ELEMENT_DESC Elements[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0,
     D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16,
     D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};

// Vertex I of a draw whose values the stream-output checks predict.
Vertex vertex(UINT I) {
  float F = float(I);
  return {{F, F + 0.5f, 0.25f * F, 1.0f},
          {10.0f + F, 20.0f + F, 30.0f + F, 40.0f + F}};
}

std::vector<Vertex> vertices(UINT Count) {
  std::vector<Vertex> V;
  for (UINT I = 0; I < Count; ++I)
    V.push_back(vertex(I));
  return V;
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
  if (SUCCEEDED(Result) && WaitForSingleObject(Event, 60000) != WAIT_OBJECT_0)
    Result = E_FAIL;
  CloseHandle(Event);
  if (SUCCEEDED(Result) && Fence->GetCompletedValue() != 1)
    Result = E_FAIL;
  return check("Wait for geometry queue", Result);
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

struct Context {
  ID3D12Device *Device = nullptr;
  ID3D12CommandQueue *Queue = nullptr;
  // Input layout and stream output; plus a geometry root constant at b0 and
  // a geometry root SRV at t0.
  ComPtr<ID3D12RootSignature> Root, BindRoot;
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
    const char *Profile = "vs_5_0";
    if (Name.size() > 2 && Name.compare(Name.size() - 2, 2, L"GS") == 0)
      Profile = "gs_5_0";
    else if (Name.size() > 2 && Name.compare(Name.size() - 2, 2, L"PS") == 0)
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

HRESULT createRoots(Context &Ctx) {
  auto Create = [&](const D3D12_ROOT_SIGNATURE_DESC &Desc,
                    ComPtr<ID3D12RootSignature> &Root) {
    ComPtr<ID3DBlob> Blob, Error;
    HRESULT Result =
        check("Serialize geometry root",
              D3D12SerializeRootSignature(&Desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                          &Blob, &Error));
    if (FAILED(Result))
      return Result;
    return check("Create geometry root",
                 Ctx.Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                                 Blob->GetBufferSize(),
                                                 IID_PPV_ARGS(&Root)));
  };
  D3D12_ROOT_SIGNATURE_DESC Desc{};
  Desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
               D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT;
  HRESULT Result = Create(Desc, Ctx.Root);
  D3D12_ROOT_PARAMETER Params[2]{};
  Params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  Params[0].Constants = {0, 0, 1};
  Params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_GEOMETRY;
  Params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
  Params[1].Descriptor = {0, 0};
  Params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_GEOMETRY;
  Desc.NumParameters = 2;
  Desc.pParameters = Params;
  if (SUCCEEDED(Result))
    Result = Create(Desc, Ctx.BindRoot);
  return Result;
}

struct StreamOutputDesc {
  std::vector<D3D12_SO_DECLARATION_ENTRY> Entries;
  std::vector<UINT> Strides;
  UINT RasterizedStream = 0;
};

struct Shape {
  const wchar_t *VS = L"PassVS";
  const wchar_t *GS = nullptr;
  const wchar_t *PS = L"ColorPS";
  D3D12_PRIMITIVE_TOPOLOGY_TYPE Type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  std::optional<StreamOutputDesc> SO;
  bool Bind = false;
  D3D12_INDEX_BUFFER_STRIP_CUT_VALUE Cut =
      D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
};

HRESULT createPipeline(Context &Ctx, const Shape &S,
                       ComPtr<ID3D12PipelineState> &Pipeline,
                       bool Quiet = false) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc{};
  Desc.pRootSignature = S.Bind ? Ctx.BindRoot.Get() : Ctx.Root.Get();
  HRESULT Result = Ctx.shader(S.VS, Desc.VS);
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
  Desc.IBStripCutValue = S.Cut;
  Desc.PrimitiveTopologyType = S.Type;
  bool Target = S.PS != nullptr;
  Desc.NumRenderTargets = Target ? 1 : 0;
  Desc.RTVFormats[0] =
      Target ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_UNKNOWN;
  Desc.SampleDesc.Count = 1;
  if (S.SO) {
    Desc.StreamOutput.pSODeclaration = S.SO->Entries.data();
    Desc.StreamOutput.NumEntries = UINT(S.SO->Entries.size());
    Desc.StreamOutput.pBufferStrides = S.SO->Strides.data();
    Desc.StreamOutput.NumStrides = UINT(S.SO->Strides.size());
    Desc.StreamOutput.RasterizedStream = S.SO->RasterizedStream;
  }
  Result =
      Ctx.Device->CreateGraphicsPipelineState(&Desc, IID_PPV_ARGS(&Pipeline));
  return Quiet ? Result : check("Create geometry pipeline", Result);
}

// One copied-back render-target slice.
struct Plane {
  std::vector<Color> Pixels;
  Color color(UINT X, UINT Y) const { return Pixels[Y * Size + X]; }
};

HRESULT compare(const std::string &Name, const Plane &Got, const Oracle &Want) {
  unsigned Mismatches = 0;
  for (UINT Y = 0; Y < Size; ++Y)
    for (UINT X = 0; X < Size; ++X) {
      Expect W = Want(X, Y);
      if (!W)
        continue;
      Color G = Got.color(X, Y);
      if (G != *W && ++Mismatches <= 8)
        std::fprintf(stderr,
                     "%s (%u,%u): got (%g %g %g %g) expected (%g %g %g %g)\n",
                     Name.c_str(), X, Y, G[0], G[1], G[2], G[3], (*W)[0],
                     (*W)[1], (*W)[2], (*W)[3]);
    }
  if (Mismatches) {
    std::fprintf(stderr, "%s: %u mismatched pixels\n", Name.c_str(),
                 Mismatches);
    return E_FAIL;
  }
  return S_OK;
}

HRESULT compareBytes(const std::string &Name,
                     const std::vector<std::uint8_t> &Got,
                     const std::vector<std::uint8_t> &Want) {
  unsigned Mismatches = 0;
  if (Got.size() != Want.size()) {
    std::fprintf(stderr, "%s: got %zu bytes, expected %zu\n", Name.c_str(),
                 Got.size(), Want.size());
    return E_FAIL;
  }
  for (size_t I = 0; I + 4 <= Got.size(); I += 4) {
    std::uint32_t G, W;
    std::memcpy(&G, Got.data() + I, 4);
    std::memcpy(&W, Want.data() + I, 4);
    if (G != W && ++Mismatches <= 8) {
      float GF, WF;
      std::memcpy(&GF, &G, 4);
      std::memcpy(&WF, &W, 4);
      std::fprintf(stderr,
                   "%s byte %zu: got 0x%08x (%g) expected 0x%08x (%g)\n",
                   Name.c_str(), I, G, GF, W, WF);
    }
  }
  if (Mismatches) {
    std::fprintf(stderr, "%s: %u mismatched words\n", Name.c_str(), Mismatches);
    return E_FAIL;
  }
  return S_OK;
}

// One recorded command list with an optional R32G32B32A32_FLOAT target of
// \p Layers slices, stream-output buffers and readbacks.
class Frame {
public:
  explicit Frame(Context &Ctx) : Ctx(Ctx) {}

  HRESULT begin(bool Target = true, UINT Layers = 1, bool Bind = false) {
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
    D3D12_DESCRIPTOR_HEAP_DESC RTVDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    if (SUCCEEDED(Result))
      Result =
          check("Create RTV heap",
                Device->CreateDescriptorHeap(&RTVDesc, IID_PPV_ARGS(&RTVs)));
    if (SUCCEEDED(Result) && Target) {
      D3D12_HEAP_PROPERTIES Default{D3D12_HEAP_TYPE_DEFAULT};
      D3D12_RESOURCE_DESC Desc{};
      Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
      Desc.Width = Size;
      Desc.Height = Size;
      Desc.DepthOrArraySize = UINT16(Layers);
      Desc.MipLevels = 1;
      Desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
      Desc.SampleDesc.Count = 1;
      Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
      Result = check(
          "Create render target",
          Device->CreateCommittedResource(&Default, D3D12_HEAP_FLAG_NONE, &Desc,
                                          D3D12_RESOURCE_STATE_RENDER_TARGET,
                                          nullptr, IID_PPV_ARGS(&Target_)));
      if (SUCCEEDED(Result)) {
        RTV = RTVs->GetCPUDescriptorHandleForHeapStart();
        D3D12_RENDER_TARGET_VIEW_DESC View{};
        View.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        View.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
        View.Texture2DArray = {0, 0, Layers, 0};
        Device->CreateRenderTargetView(Target_.Get(), &View, RTV);
        const float Clear[4] = {0, 0, 0, 0};
        List->ClearRenderTargetView(RTV, Clear, 0, nullptr);
        List->OMSetRenderTargets(1, &RTV, FALSE, nullptr);
      }
    }
    if (FAILED(Result))
      return Result;
    if (!Target)
      List->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
    List->SetGraphicsRootSignature(Bind ? Ctx.BindRoot.Get() : Ctx.Root.Get());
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

  HRESULT draw(ID3D12PipelineState *Pipeline, D3D_PRIMITIVE_TOPOLOGY Topology,
               const std::vector<Vertex> &Vertices,
               const std::vector<std::uint32_t> *Indices = nullptr,
               UINT Instances = 1) {
    std::vector<unsigned char> Bytes(Vertices.size() * sizeof(Vertex));
    if (!Bytes.empty())
      std::memcpy(Bytes.data(), Vertices.data(), Bytes.size());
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
    D3D12_VERTEX_BUFFER_VIEW View{
        Address, UINT(std::max<UINT64>(VertexBytes, 4)), sizeof(Vertex)};
    List->SetPipelineState(Pipeline);
    List->IASetPrimitiveTopology(Topology);
    List->IASetVertexBuffers(0, 1, &View);
    if (Indices) {
      D3D12_INDEX_BUFFER_VIEW IB{Address + VertexBytes,
                                 UINT(Indices->size() * 4),
                                 DXGI_FORMAT_R32_UINT};
      List->IASetIndexBuffer(&IB);
      List->DrawIndexedInstanced(UINT(Indices->size()), Instances, 0, 0, 0);
    } else {
      List->DrawInstanced(UINT(Vertices.size()), Instances, 0, 0);
    }
    return S_OK;
  }

  // A default-heap buffer filled with \p Initial and left in \p State.
  HRESULT buffer(const std::vector<std::uint8_t> &Initial,
                 D3D12_RESOURCE_STATES State, ComPtr<ID3D12Resource> &Out) {
    D3D12_GPU_VIRTUAL_ADDRESS Source = 0;
    HRESULT Result =
        createBuffer(Ctx.Device, D3D12_HEAP_TYPE_DEFAULT, Initial.size(),
                     D3D12_RESOURCE_STATE_COPY_DEST, Out);
    if (SUCCEEDED(Result))
      Result = upload(Initial.data(), Initial.size(), Source);
    if (FAILED(Result))
      return Result;
    List->CopyBufferRegion(Out.Get(), 0, Keep.back().Get(), 0, Initial.size());
    transition(Out.Get(), D3D12_RESOURCE_STATE_COPY_DEST, State);
    return S_OK;
  }

  // Records a copy of \p Bytes bytes of \p Resource, currently in \p State;
  // filled by submit().
  HRESULT readBuffer(ID3D12Resource *Resource, D3D12_RESOURCE_STATES State,
                     UINT64 Bytes, std::vector<std::uint8_t> &Out) {
    BufferRead Entry;
    HRESULT Result = createBuffer(Ctx.Device, D3D12_HEAP_TYPE_READBACK, Bytes,
                                  D3D12_RESOURCE_STATE_COPY_DEST, Entry.Buffer);
    if (FAILED(Result))
      return Result;
    if (State != D3D12_RESOURCE_STATE_COPY_SOURCE)
      transition(Resource, State, D3D12_RESOURCE_STATE_COPY_SOURCE);
    List->CopyBufferRegion(Entry.Buffer.Get(), 0, Resource, 0, Bytes);
    Entry.Bytes = Bytes;
    Entry.Out = &Out;
    BufferReads.push_back(std::move(Entry));
    return S_OK;
  }

  // Records a copy of render-target slice \p Layer; filled by submit().
  HRESULT readTarget(UINT Layer, Plane &Out) {
    if (!Transitioned) {
      transition(Target_.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                 D3D12_RESOURCE_STATE_COPY_SOURCE);
      Transitioned = true;
    }
    D3D12_RESOURCE_DESC Desc = Target_->GetDesc();
    TargetRead Entry;
    UINT Rows = 0;
    UINT64 RowBytes = 0, Total = 0;
    Ctx.Device->GetCopyableFootprints(&Desc, Layer, 1, 0, &Entry.Footprint,
                                      &Rows, &RowBytes, &Total);
    HRESULT Result = createBuffer(Ctx.Device, D3D12_HEAP_TYPE_READBACK, Total,
                                  D3D12_RESOURCE_STATE_COPY_DEST, Entry.Buffer);
    if (FAILED(Result))
      return Result;
    D3D12_TEXTURE_COPY_LOCATION Dst{Entry.Buffer.Get(),
                                    D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    Dst.PlacedFootprint = Entry.Footprint;
    D3D12_TEXTURE_COPY_LOCATION Src{Target_.Get(),
                                    D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    Src.SubresourceIndex = Layer;
    List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
    Entry.Out = &Out;
    TargetReads.push_back(std::move(Entry));
    return S_OK;
  }

  HRESULT submit() {
    HRESULT Result = check("Close geometry list", List->Close());
    if (FAILED(Result))
      return Result;
    ID3D12CommandList *Lists[] = {List.Get()};
    Ctx.Queue->ExecuteCommandLists(1, Lists);
    Result = waitForQueue(Ctx.Device, Ctx.Queue);
    if (SUCCEEDED(Result))
      Result = check("Device health", Ctx.Device->GetDeviceRemovedReason());
    for (auto &Entry : TargetReads) {
      if (FAILED(Result))
        break;
      unsigned char *Bytes = nullptr;
      Result = check(
          "Map readback",
          Entry.Buffer->Map(0, nullptr, reinterpret_cast<void **>(&Bytes)));
      if (FAILED(Result))
        break;
      Entry.Out->Pixels.resize(Size * Size);
      for (UINT Y = 0; Y < Size; ++Y)
        std::memcpy(Entry.Out->Pixels.data() + Y * Size,
                    Bytes + Entry.Footprint.Offset +
                        Y * Entry.Footprint.Footprint.RowPitch,
                    Size * sizeof(Color));
      D3D12_RANGE Written{0, 0};
      Entry.Buffer->Unmap(0, &Written);
    }
    for (auto &Entry : BufferReads) {
      if (FAILED(Result))
        break;
      unsigned char *Bytes = nullptr;
      Result = check(
          "Map buffer readback",
          Entry.Buffer->Map(0, nullptr, reinterpret_cast<void **>(&Bytes)));
      if (FAILED(Result))
        break;
      Entry.Out->assign(Bytes, Bytes + Entry.Bytes);
      D3D12_RANGE Written{0, 0};
      Entry.Buffer->Unmap(0, &Written);
    }
    return Result;
  }

  void transition(ID3D12Resource *Resource, D3D12_RESOURCE_STATES Before,
                  D3D12_RESOURCE_STATES After) {
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Transition = {Resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          Before, After};
    List->ResourceBarrier(1, &Barrier);
  }

  Context &Ctx;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  ComPtr<ID3D12DescriptorHeap> RTVs;
  ComPtr<ID3D12Resource> Target_;
  D3D12_CPU_DESCRIPTOR_HANDLE RTV{};
  std::vector<ComPtr<ID3D12Resource>> Keep;

private:
  struct TargetRead {
    ComPtr<ID3D12Resource> Buffer;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT Footprint{};
    Plane *Out = nullptr;
  };
  struct BufferRead {
    ComPtr<ID3D12Resource> Buffer;
    UINT64 Bytes = 0;
    std::vector<std::uint8_t> *Out = nullptr;
  };
  std::vector<TargetRead> TargetReads;
  std::vector<BufferRead> BufferReads;
  bool Transitioned = false;
};

//===----------------------------------------------------------------------===//
// Geometry-shader input assembly
//===----------------------------------------------------------------------===//

using Primitive = std::vector<UINT>;

// D3D12 orders odd triangles of a strip {n, n + 2, n + 1}, so every
// triangle keeps the strip's winding and its first vertex leads.
Primitive stripTriangle(UINT N) {
  if (N % 2)
    return {N, N + 2, N + 1};
  return {N, N + 1, N + 2};
}

// The six vertices a geometry shader sees for triangle \p I of an adjacency
// strip of \p Count primitives, ordered (v0, adj01, v1, adj12, v2, adj20).
Primitive stripAdjacency(UINT I, UINT Count) {
  UINT B = 2 * I;
  if (Count == 1)
    return {0, 1, 2, 5, 4, 3};
  if (I == 0)
    return {0, 1, 2, 6, 4, 3};
  bool Last = I + 1 == Count;
  if (I % 2)
    return {B, B + 3, B + 4, Last ? B + 5 : B + 6, B + 2, B - 2};
  return {B, B - 2, B + 2, Last ? B + 5 : B + 6, B + 4, B + 3};
}

// Pixel (K, P) holds (vertex ID of slot K of primitive P, K, P, 1).
Oracle cellOracle(const std::vector<Primitive> &Prims,
                  const std::vector<UINT> &Ids = {}) {
  return [Prims, Ids](UINT X, UINT Y) -> Expect {
    if (Y < Prims.size() && X < Prims[Y].size()) {
      UINT V = Prims[Y][X];
      float Id = float(Ids.empty() ? V : Ids[V]);
      return Color{Id, float(X), float(Y), 1};
    }
    return Color{0, 0, 0, 0};
  };
}

D3D12_PRIMITIVE_TOPOLOGY_TYPE typeOf(D3D_PRIMITIVE_TOPOLOGY Topology) {
  switch (Topology) {
  case D3D_PRIMITIVE_TOPOLOGY_POINTLIST:
    return D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
  case D3D_PRIMITIVE_TOPOLOGY_LINELIST:
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP:
  case D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ:
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ:
    return D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
  default:
    return D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  }
}

HRESULT renderAndCompare(Context &Ctx, const std::string &Name, Shape S,
                         D3D_PRIMITIVE_TOPOLOGY Topology, UINT VertexCount,
                         const Oracle &Want,
                         const std::vector<std::uint32_t> *Indices = nullptr,
                         UINT Instances = 1) {
  S.Type = typeOf(Topology);
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createPipeline(Ctx, S, Pipeline);
  Frame F(Ctx);
  Plane Got;
  if (SUCCEEDED(Result))
    Result = F.begin(true, 1, S.Bind);
  if (SUCCEEDED(Result))
    Result = F.draw(Pipeline.Get(), Topology, vertices(VertexCount), Indices,
                    Instances);
  if (SUCCEEDED(Result))
    Result = F.readTarget(0, Got);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (SUCCEEDED(Result))
    Result = compare(Name, Got, Want);
  return pass(Name, Result);
}

HRESULT inputCase(Context &Ctx, const std::string &Name, const wchar_t *GS,
                  D3D_PRIMITIVE_TOPOLOGY Topology, UINT VertexCount,
                  const std::vector<Primitive> &Prims,
                  const std::vector<std::uint32_t> *Indices = nullptr) {
  Shape S;
  S.GS = GS;
  if (Indices)
    S.Cut = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF;
  std::vector<UINT> Ids;
  if (Indices)
    Ids.assign(Indices->begin(), Indices->end());
  return renderAndCompare(Ctx, "gs-input " + Name, S, Topology, VertexCount,
                          cellOracle(Prims, Ids), Indices);
}

HRESULT exerciseInputs(Context &Ctx) {
  HRESULT Status = S_OK;
  auto Run = [&](HRESULT Result) {
    if (FAILED(Result))
      Status = E_FAIL;
  };
  std::vector<Primitive> Prims;
  for (UINT I = 0; I < 5; ++I)
    Prims.push_back({I});
  Run(inputCase(Ctx, "point-list", L"PointGS", D3D_PRIMITIVE_TOPOLOGY_POINTLIST,
                5, Prims));
  Prims.clear();
  for (UINT I = 0; I < 4; ++I)
    Prims.push_back({2 * I, 2 * I + 1});
  Run(inputCase(Ctx, "line-list", L"LineGS", D3D_PRIMITIVE_TOPOLOGY_LINELIST, 8,
                Prims));
  Prims.clear();
  for (UINT I = 0; I < 4; ++I)
    Prims.push_back({I, I + 1});
  Run(inputCase(Ctx, "line-strip", L"LineGS", D3D_PRIMITIVE_TOPOLOGY_LINESTRIP,
                5, Prims));
  Prims.clear();
  for (UINT I = 0; I < 3; ++I)
    Prims.push_back({4 * I, 4 * I + 1, 4 * I + 2, 4 * I + 3});
  Run(inputCase(Ctx, "line-list-adj", L"LineAdjGS",
                D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ, 12, Prims));
  Prims.clear();
  for (UINT I = 0; I < 4; ++I)
    Prims.push_back({I, I + 1, I + 2, I + 3});
  Run(inputCase(Ctx, "line-strip-adj", L"LineAdjGS",
                D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ, 7, Prims));
  Prims.clear();
  for (UINT I = 0; I < 3; ++I)
    Prims.push_back({3 * I, 3 * I + 1, 3 * I + 2});
  Run(inputCase(Ctx, "triangle-list", L"TriGS",
                D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, 9, Prims));
  Prims.clear();
  for (UINT I = 0; I < 5; ++I)
    Prims.push_back(stripTriangle(I));
  Run(inputCase(Ctx, "triangle-strip", L"TriGS",
                D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP, 7, Prims));
  Prims.clear();
  for (UINT I = 0; I < 2; ++I)
    Prims.push_back(
        {6 * I, 6 * I + 1, 6 * I + 2, 6 * I + 3, 6 * I + 4, 6 * I + 5});
  Run(inputCase(Ctx, "triangle-list-adj", L"TriAdjGS",
                D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ, 12, Prims));
  for (UINT Count : {1u, 2u, 4u, 5u}) {
    Prims.clear();
    for (UINT I = 0; I < Count; ++I)
      Prims.push_back(stripAdjacency(I, Count));
    Run(inputCase(Ctx, "triangle-strip-adj-" + std::to_string(Count),
                  L"TriAdjGS", D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ,
                  2 * Count + 4, Prims));
  }

  // A strip cut restarts the winding but not SV_PrimitiveID; the vertex ID
  // of an indexed draw is the index.
  std::vector<std::uint32_t> Indices = {7, 6, 5, 4, 0xffffffffu, 3, 2, 1, 0};
  Prims = {{0, 1, 2}, {1, 3, 2}, {5, 6, 7}, {6, 8, 7}};
  Run(inputCase(Ctx, "triangle-strip-cut", L"TriGS",
                D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP, 8, Prims, &Indices));

  // SV_PrimitiveID restarts with every instance; the last instance's
  // cells are drawn last.
  Shape S;
  S.VS = L"InstVS";
  S.GS = L"PointGS";
  Prims.clear();
  for (UINT I = 0; I < 3; ++I)
    Prims.push_back({I});
  Run(renderAndCompare(Ctx, "gs-input instanced", S,
                       D3D_PRIMITIVE_TOPOLOGY_POINTLIST, 3,
                       cellOracle(Prims, {100, 101, 102}), nullptr, 2));
  return Status;
}

HRESULT exerciseOutputs(Context &Ctx) {
  HRESULT Status = S_OK;
  auto Run = [&](HRESULT Result) {
    if (FAILED(Result))
      Status = E_FAIL;
  };
  Shape S;
  S.GS = L"PointOutGS";
  Run(renderAndCompare(
      Ctx, "gs-output points", S, D3D_PRIMITIVE_TOPOLOGY_POINTLIST, 4,
      [](UINT X, UINT Y) -> Expect {
        if (X % 2 == 0 && Y % 2 == 0 && X < 6 && Y < 8)
          return Color{float(Y / 2), float(X / 2), float(Y / 2), 1};
        return Color{0, 0, 0, 0};
      }));
  S.GS = L"LineOutGS";
  Run(renderAndCompare(Ctx, "gs-output line-strips", S,
                       D3D_PRIMITIVE_TOPOLOGY_POINTLIST, 4,
                       [](UINT X, UINT Y) -> Expect {
                         float P = float(Y / 4);
                         UINT Row = Y % 4;
                         if (Y < 16 && Row == 0 && X < 4)
                           return Color{P, 0, P, 1};
                         if (Y < 16 && Row < 3 && X == 4)
                           return Color{P, 0, P, 1};
                         if (Y < 16 && Row == 0 && X >= 8 && X < 12)
                           return Color{P, 1, P, 1};
                         return Color{0, 0, 0, 0};
                       }));
  S.GS = L"PrimOutGS";
  S.PS = L"PrimPS";
  Run(renderAndCompare(Ctx, "gs-output primitive-id", S,
                       D3D_PRIMITIVE_TOPOLOGY_POINTLIST, 6,
                       [](UINT X, UINT Y) -> Expect {
                         if (Y == 0 && X < 6)
                           return Color{float(X), float(3 * X + 5), 0, 1};
                         return Color{0, 0, 0, 0};
                       }));
  return Status;
}

HRESULT exerciseBindings(Context &Ctx) {
  Shape S;
  S.GS = L"BindGS";
  S.Bind = true;
  S.Type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createPipeline(Ctx, S, Pipeline);
  Frame F(Ctx);
  Plane Got;
  std::vector<Color> Colors;
  for (UINT I = 0; I < 6; ++I)
    Colors.push_back({I * 0.25f, 1, 2, float(I)});
  D3D12_GPU_VIRTUAL_ADDRESS ColorAddress = 0;
  if (SUCCEEDED(Result))
    Result = F.begin(true, 1, true);
  if (SUCCEEDED(Result))
    Result =
        F.upload(Colors.data(), Colors.size() * sizeof(Color), ColorAddress);
  if (SUCCEEDED(Result)) {
    F.List->SetGraphicsRoot32BitConstant(0, 3, 0);
    F.List->SetGraphicsRootShaderResourceView(1, ColorAddress);
    Result =
        F.draw(Pipeline.Get(), D3D_PRIMITIVE_TOPOLOGY_POINTLIST, vertices(6));
  }
  if (SUCCEEDED(Result))
    Result = F.readTarget(0, Got);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (SUCCEEDED(Result))
    Result = compare("gs-bindings", Got, [&](UINT X, UINT Y) -> Expect {
      if (Y == 0 && X >= 3 && X < 9)
        return Colors[X - 3];
      return Color{0, 0, 0, 0};
    });
  return pass("gs-bindings", Result);
}

HRESULT exerciseGeometryShader(Context &Ctx) {
  HRESULT Status = S_OK;
  for (auto Case : {exerciseInputs, exerciseOutputs, exerciseBindings})
    if (FAILED(Case(Ctx)))
      Status = E_FAIL;
  return Status;
}

HRESULT exerciseInstancing(Context &Ctx) {
  HRESULT Status = S_OK;
  auto Run = [&](HRESULT Result) {
    if (FAILED(Result))
      Status = E_FAIL;
  };
  Shape S;
  S.GS = L"Inst32GS";
  Run(renderAndCompare(Ctx, "gs-instancing 32", S,
                       D3D_PRIMITIVE_TOPOLOGY_POINTLIST, 4,
                       [](UINT X, UINT Y) -> Expect {
                         if (Y < 4)
                           return Color{float(X), float(Y), float(Y), 1};
                         return Color{0, 0, 0, 0};
                       }));
  S.GS = L"Inst3GS";
  Run(renderAndCompare(Ctx, "gs-instancing 3", S,
                       D3D_PRIMITIVE_TOPOLOGY_POINTLIST, 5,
                       [](UINT X, UINT Y) -> Expect {
                         if (Y < 5 && X < 3)
                           return Color{float(X), float(Y), float(Y), 1};
                         if (Y < 5 && X >= 8 && X < 11)
                           return Color{float(X - 8), float(Y), float(Y), 2};
                         return Color{0, 0, 0, 0};
                       }));
  // Instances run in order for every primitive, so a triangle list's
  // primitives and instances are both visible in SV_PrimitiveID-major
  // order.
  S.VS = L"InstVS";
  S.GS = L"Inst3GS";
  Run(renderAndCompare(
      Ctx, "gs-instancing draw-instances", S, D3D_PRIMITIVE_TOPOLOGY_POINTLIST,
      2,
      [](UINT X, UINT Y) -> Expect {
        if (Y < 2 && X < 3)
          return Color{float(X), float(Y), float(100 + Y), 1};
        if (Y < 2 && X >= 8 && X < 11)
          return Color{float(X - 8), float(Y), float(100 + Y), 2};
        return Color{0, 0, 0, 0};
      },
      nullptr, 2));
  return Status;
}

HRESULT exerciseLayers(Context &Ctx) {
  constexpr UINT Layers = 4;
  Shape S;
  S.GS = L"LayerGS";
  S.PS = L"LayerPS";
  S.Type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createPipeline(Ctx, S, Pipeline);
  Frame F(Ctx);
  std::array<Plane, Layers> Got;
  if (SUCCEEDED(Result))
    Result = F.begin(true, Layers);
  if (SUCCEEDED(Result)) {
    D3D12_VIEWPORT VPs[2] = {{0, 0, Size, Size, 0, 1},
                             {0, 0, Size / 2, Size / 2, 0, 1}};
    D3D12_RECT Scissors[2] = {{0, 0, LONG(Size), LONG(Size)},
                              {0, 0, LONG(Size), LONG(Size)}};
    F.List->RSSetViewports(2, VPs);
    F.List->RSSetScissorRects(2, Scissors);
    Result = F.draw(Pipeline.Get(), D3D_PRIMITIVE_TOPOLOGY_POINTLIST,
                    vertices(Layers));
  }
  for (UINT L = 0; L < Layers && SUCCEEDED(Result); ++L)
    Result = F.readTarget(L, Got[L]);
  if (SUCCEEDED(Result))
    Result = F.submit();
  for (UINT L = 0; L < Layers && SUCCEEDED(Result); ++L)
    Result =
        compare("gs-layers slice " + std::to_string(L), Got[L],
                [L](UINT X, UINT Y) -> Expect {
                  bool Half = L % 2;
                  if (Half && (X >= Size / 2 || Y >= Size / 2))
                    return Color{0, 0, 0, 0};
                  return Color{float(L + 1), float(L), float(L), float(L % 2)};
                });
  return pass("gs-layers", Result);
}

//===----------------------------------------------------------------------===//
// Stream output
//===----------------------------------------------------------------------===//

void put(std::vector<std::uint8_t> &Bytes, size_t Offset, float Value) {
  std::memcpy(Bytes.data() + Offset, &Value, 4);
}

void put(std::vector<std::uint8_t> &Bytes, size_t Offset, std::uint32_t Value) {
  std::memcpy(Bytes.data() + Offset, &Value, 4);
}

std::vector<std::uint8_t> counter(std::uint32_t Value) {
  std::vector<std::uint8_t> Bytes(4);
  put(Bytes, 0, Value);
  return Bytes;
}

// One bound stream-output buffer: its contents start as sentinel bytes and
// its filled size as \p Filled.
struct Target {
  UINT64 Bytes = 0;
  std::uint32_t Filled = 0;
  bool Bound = true;
  ComPtr<ID3D12Resource> Buffer, Counter;
  std::vector<std::uint8_t> Got, GotCounter;
};

HRESULT bindTargets(Frame &F, std::vector<Target> &Targets) {
  std::vector<D3D12_STREAM_OUTPUT_BUFFER_VIEW> Views;
  for (Target &T : Targets) {
    HRESULT Result = F.buffer(std::vector<std::uint8_t>(T.Bytes, Sentinel),
                              D3D12_RESOURCE_STATE_STREAM_OUT, T.Buffer);
    if (SUCCEEDED(Result))
      Result = F.buffer(counter(T.Filled), D3D12_RESOURCE_STATE_STREAM_OUT,
                        T.Counter);
    if (FAILED(Result))
      return Result;
    D3D12_STREAM_OUTPUT_BUFFER_VIEW View{};
    if (T.Bound) {
      View.BufferLocation = T.Buffer->GetGPUVirtualAddress();
      View.SizeInBytes = T.Bytes;
    }
    View.BufferFilledSizeLocation = T.Counter->GetGPUVirtualAddress();
    Views.push_back(View);
  }
  F.List->SOSetTargets(0, UINT(Views.size()), Views.data());
  return S_OK;
}

HRESULT readTargets(Frame &F, std::vector<Target> &Targets) {
  for (Target &T : Targets) {
    HRESULT Result = F.readBuffer(
        T.Buffer.Get(), D3D12_RESOURCE_STATE_STREAM_OUT, T.Bytes, T.Got);
    if (SUCCEEDED(Result))
      Result = F.readBuffer(T.Counter.Get(), D3D12_RESOURCE_STATE_STREAM_OUT, 4,
                            T.GotCounter);
    if (FAILED(Result))
      return Result;
  }
  return S_OK;
}

HRESULT checkTargets(const std::string &Name, std::vector<Target> &Targets,
                     const std::vector<std::vector<std::uint8_t>> &Want,
                     const std::vector<std::uint32_t> &WantFilled) {
  HRESULT Result = S_OK;
  for (size_t I = 0; I < Targets.size(); ++I) {
    std::string Slot = Name + " slot " + std::to_string(I);
    if (FAILED(compareBytes(Slot, Targets[I].Got, Want[I])))
      Result = E_FAIL;
    std::uint32_t Filled = 0;
    std::memcpy(&Filled, Targets[I].GotCounter.data(), 4);
    if (Filled != WantFilled[I]) {
      std::fprintf(stderr, "%s filled size: got %u expected %u\n", Slot.c_str(),
                   Filled, WantFilled[I]);
      Result = E_FAIL;
    }
  }
  return Result;
}

// Expected contents of a sentinel-filled buffer after primitives are
// appended at \p Offset by \p Write, one call per vertex.
struct Expected {
  std::vector<std::uint8_t> Bytes;
  size_t Offset;
  Expected(UINT64 ByteCount, size_t Offset)
      : Bytes(size_t(ByteCount), Sentinel), Offset(Offset) {}
};

// The vertex stage's stream-output records: position, colour.xy, a gap and,
// in slot 1, the vertex ID followed by 4 unwritten bytes.
StreamOutputDesc vertexStreamOutput(UINT RasterizedStream) {
  StreamOutputDesc SO;
  SO.Entries = {{0, "SV_Position", 0, 0, 4, 0},
                {0, "COLOR", 0, 0, 2, 0},
                {0, nullptr, 0, 0, 1, 0},
                {0, "VID", 0, 0, 1, 1}};
  SO.Strides = {28, 8};
  SO.RasterizedStream = RasterizedStream;
  return SO;
}

void vertexRecord(Expected &Slot0, Expected &Slot1, UINT V) {
  Vertex In = vertex(V);
  for (UINT C = 0; C < 4; ++C)
    put(Slot0.Bytes, Slot0.Offset + 4 * C, In.P[C]);
  put(Slot0.Bytes, Slot0.Offset + 16, In.C[0]);
  put(Slot0.Bytes, Slot0.Offset + 20, In.C[1]);
  put(Slot1.Bytes, Slot1.Offset, std::uint32_t(V));
  Slot0.Offset += 28;
  Slot1.Offset += 8;
}

HRESULT vertexStreamOutputCase(Context &Ctx) {
  Shape S;
  S.PS = nullptr;
  S.SO = vertexStreamOutput(D3D12_SO_NO_RASTERIZED_STREAM);
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createPipeline(Ctx, S, Pipeline);
  Frame F(Ctx);
  // Room for four triangles in slot 0: the strip's three and the first of
  // the list's two. Slot 1 has room for more, but a primitive is written
  // only when every buffer of its stream has room.
  std::vector<Target> Targets(2);
  Targets[0].Bytes = 4 * 3 * 28;
  Targets[1].Bytes = 200;
  if (SUCCEEDED(Result))
    Result = F.begin(false);
  if (SUCCEEDED(Result))
    Result = bindTargets(F, Targets);
  if (SUCCEEDED(Result))
    Result = F.draw(Pipeline.Get(), D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP,
                    vertices(5));
  if (SUCCEEDED(Result))
    Result = F.draw(Pipeline.Get(), D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST,
                    vertices(6));
  if (SUCCEEDED(Result))
    Result = readTargets(F, Targets);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (SUCCEEDED(Result)) {
    Expected Slot0(Targets[0].Bytes, 0), Slot1(Targets[1].Bytes, 0);
    for (UINT T = 0; T < 3; ++T)
      for (UINT V : stripTriangle(T))
        vertexRecord(Slot0, Slot1, V);
    for (UINT V = 0; V < 3; ++V)
      vertexRecord(Slot0, Slot1, V);
    Result = checkTargets("stream-output vertex", Targets,
                          {Slot0.Bytes, Slot1.Bytes}, {336, 96});
  }
  return pass("stream-output vertex", Result);
}

// Appending at a filled size the buffer already holds, and at one past its
// end, which writes nothing and clamps the filled size to the view.
HRESULT filledSizeCase(Context &Ctx) {
  Shape S;
  S.PS = nullptr;
  S.Type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
  S.SO = StreamOutputDesc{
      {{0, "SV_Position", 0, 0, 4, 0}, {0, "COLOR", 0, 2, 2, 1}},
      {16, 8},
      D3D12_SO_NO_RASTERIZED_STREAM};
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createPipeline(Ctx, S, Pipeline);
  Frame F(Ctx);
  std::vector<Target> Targets(2);
  Targets[0].Bytes = 128;
  Targets[0].Filled = 32;
  Targets[1].Bytes = 64;
  Targets[1].Filled = 1000;
  if (SUCCEEDED(Result))
    Result = F.begin(false);
  if (SUCCEEDED(Result))
    Result = bindTargets(F, Targets);
  if (SUCCEEDED(Result))
    Result =
        F.draw(Pipeline.Get(), D3D_PRIMITIVE_TOPOLOGY_POINTLIST, vertices(3));
  if (SUCCEEDED(Result))
    Result = readTargets(F, Targets);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (SUCCEEDED(Result))
    Result = checkTargets("stream-output filled-size", Targets,
                          {std::vector<std::uint8_t>(128, Sentinel),
                           std::vector<std::uint8_t>(64, Sentinel)},
                          {32, 64});
  return pass("stream-output filled-size", Result);
}

HRESULT appendCase(Context &Ctx) {
  Shape S;
  S.PS = nullptr;
  S.Type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
  S.SO = StreamOutputDesc{
      {{0, "SV_Position", 0, 0, 4, 0}, {0, "COLOR", 0, 2, 2, 1}},
      {16, 12},
      D3D12_SO_NO_RASTERIZED_STREAM};
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createPipeline(Ctx, S, Pipeline);
  Frame F(Ctx);
  std::vector<Target> Targets(2);
  Targets[0].Bytes = 128;
  Targets[0].Filled = 32;
  Targets[1].Bytes = 96;
  Targets[1].Filled = 4;
  if (SUCCEEDED(Result))
    Result = F.begin(false);
  if (SUCCEEDED(Result))
    Result = bindTargets(F, Targets);
  // Two draws append back to back; the third point of the second draw no
  // longer fits slot 0.
  if (SUCCEEDED(Result))
    Result =
        F.draw(Pipeline.Get(), D3D_PRIMITIVE_TOPOLOGY_POINTLIST, vertices(4));
  if (SUCCEEDED(Result))
    Result =
        F.draw(Pipeline.Get(), D3D_PRIMITIVE_TOPOLOGY_POINTLIST, vertices(3));
  if (SUCCEEDED(Result))
    Result = readTargets(F, Targets);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (SUCCEEDED(Result)) {
    Expected Slot0(128, 32), Slot1(96, 4);
    auto Record = [&](UINT V) {
      Vertex In = vertex(V);
      for (UINT C = 0; C < 4; ++C)
        put(Slot0.Bytes, Slot0.Offset + 4 * C, In.P[C]);
      put(Slot1.Bytes, Slot1.Offset, In.C[2]);
      put(Slot1.Bytes, Slot1.Offset + 4, In.C[3]);
      Slot0.Offset += 16;
      Slot1.Offset += 12;
    };
    for (UINT V = 0; V < 4; ++V)
      Record(V);
    for (UINT V = 0; V < 2; ++V)
      Record(V);
    Result = checkTargets("stream-output append", Targets,
                          {Slot0.Bytes, Slot1.Bytes}, {128, 76});
  }
  return pass("stream-output append", Result);
}

// Geometry-stage strips are written as lists.
HRESULT geometryStripCase(Context &Ctx, bool Lines) {
  std::string Name =
      std::string("stream-output gs-") + (Lines ? "lines" : "triangles");
  Shape S;
  S.GS = Lines ? L"LineStripGS" : L"StripGS";
  S.PS = nullptr;
  S.Type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
  S.SO = StreamOutputDesc{
      {{0, "DATA", 0, 1, 3, 0}, {0, "SV_Position", 0, 0, 1, 0}},
      {20},
      D3D12_SO_NO_RASTERIZED_STREAM};
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createPipeline(Ctx, S, Pipeline);
  Frame F(Ctx);
  std::vector<Target> Targets(1);
  Targets[0].Bytes = 1024;
  if (SUCCEEDED(Result))
    Result = F.begin(false);
  if (SUCCEEDED(Result))
    Result = bindTargets(F, Targets);
  if (SUCCEEDED(Result))
    Result =
        F.draw(Pipeline.Get(), D3D_PRIMITIVE_TOPOLOGY_POINTLIST, vertices(2));
  if (SUCCEEDED(Result))
    Result = readTargets(F, Targets);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (SUCCEEDED(Result)) {
    Expected Slot0(1024, 0);
    auto Record = [&](UINT P, UINT K) {
      put(Slot0.Bytes, Slot0.Offset, float(K));
      put(Slot0.Bytes, Slot0.Offset + 4, float(P));
      put(Slot0.Bytes, Slot0.Offset + 8, Lines ? 9.0f : 7.0f);
      put(Slot0.Bytes, Slot0.Offset + 12, float(K) * 0.1f);
      Slot0.Offset += 20;
    };
    for (UINT P = 0; P < 2; ++P) {
      if (Lines) {
        for (UINT K : {0u, 1u, 1u, 2u, 3u, 4u})
          Record(P, K);
      } else {
        for (UINT T = 0; T < 3; ++T)
          for (UINT K : stripTriangle(T))
            Record(P, K);
        for (UINT K : {5u, 6u, 7u})
          Record(P, K);
      }
    }
    Result = checkTargets(Name, Targets, {Slot0.Bytes},
                          {std::uint32_t(Slot0.Offset)});
  }
  return pass(Name, Result);
}

// Every stream of StreamsGS to its own buffer, while \p Rasterized is
// rasterized. The runtime links the pixel shader against stream 0 whichever
// stream is rasterized, so streams 0 and 1 share a layout. Slot 2 only has room
// for five of stream 2's nine points.
StreamOutputDesc streamsOutput(UINT Rasterized) {
  return {{{0, "COLOR", 0, 0, 4, 0},
           {1, "COLOR", 0, 0, 4, 1},
           {2, "GAMMA", 0, 0, 2, 2},
           {3, nullptr, 0, 0, 1, 3},
           {3, "DELTA", 0, 1, 2, 3}},
          {16, 16, 8, 12},
          Rasterized};
}

HRESULT streamsCase(Context &Ctx, UINT Rasterized) {
  std::string Name =
      "stream-output streams rasterized " + std::to_string(Rasterized);
  Shape S;
  S.GS = L"StreamsGS";
  S.PS = Rasterized == 1 ? L"Stream1PS" : L"Stream0PS";
  S.Type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
  S.SO = streamsOutput(Rasterized);
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createPipeline(Ctx, S, Pipeline);
  Frame F(Ctx);
  Plane Got;
  std::vector<Target> Targets(4);
  Targets[0].Bytes = 64;
  Targets[1].Bytes = 128;
  Targets[2].Bytes = 40;
  Targets[3].Bytes = 256;
  if (SUCCEEDED(Result))
    Result = F.begin(true);
  if (SUCCEEDED(Result))
    Result = bindTargets(F, Targets);
  if (SUCCEEDED(Result))
    Result =
        F.draw(Pipeline.Get(), D3D_PRIMITIVE_TOPOLOGY_POINTLIST, vertices(3));
  if (SUCCEEDED(Result))
    Result = readTargets(F, Targets);
  if (SUCCEEDED(Result))
    Result = F.readTarget(0, Got);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (SUCCEEDED(Result)) {
    std::vector<std::vector<std::uint8_t>> Want;
    for (const Target &T : Targets)
      Want.emplace_back(size_t(T.Bytes), Sentinel);
    for (UINT P = 0; P < 3; ++P) {
      size_t A = 16 * P;
      put(Want[0], A, 0.0f);
      put(Want[0], A + 4, float(P));
      put(Want[0], A + 8, float(P));
      put(Want[0], A + 12, 0.0f);
      for (UINT K = 0; K < 2; ++K) {
        size_t C = 16 * (2 * P + K);
        put(Want[1], C, 1.0f);
        put(Want[1], C + 4, float(P));
        put(Want[1], C + 8, float(K));
        put(Want[1], C + 12, 1.0f);
      }
      for (UINT J = 0; J < 3; ++J) {
        size_t G = 8 * (3 * P + J);
        if (G + 8 > 40)
          continue;
        put(Want[2], G, std::uint32_t(2));
        put(Want[2], G + 4, std::uint32_t(P * 16 + J));
      }
      for (UINT L = 0; L < 4; ++L) {
        size_t D = 12 * (4 * P + L);
        put(Want[3], D + 4, float(P));
        put(Want[3], D + 8, float(L));
      }
    }
    Result = checkTargets(Name, Targets, Want, {48, 96, 40, 144});
    if (SUCCEEDED(Result))
      Result = compare(Name, Got, [Rasterized](UINT X, UINT Y) -> Expect {
        if (Rasterized == 1 && X < 3 && Y < 2)
          return Color{1, float(X), float(Y), 1};
        if (Rasterized == 0 && X < 3 && Y == 8)
          return Color{5, float(X), float(X), 1};
        return Color{0, 0, 0, 0};
      });
  }
  return pass(Name, Result);
}

// Stream output with RasterizedStream 0 still rasterizes the vertex stage.
HRESULT rasterizedVertexCase(Context &Ctx) {
  Shape S;
  S.GS = nullptr;
  S.SO = vertexStreamOutput(0);
  S.Type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createPipeline(Ctx, S, Pipeline);
  Frame F(Ctx);
  Plane Got;
  std::vector<Target> Targets(2);
  Targets[0].Bytes = 3 * 28;
  Targets[1].Bytes = 3 * 8;
  // A full-target triangle pair whose colour is its COLOR input.
  std::vector<Vertex> V = {{{-1, 1, 0.5f, 1}, {1, 2, 3, 4}},
                           {{3, 1, 0.5f, 1}, {1, 2, 3, 4}},
                           {{-1, -3, 0.5f, 1}, {1, 2, 3, 4}}};
  if (SUCCEEDED(Result))
    Result = F.begin(true);
  if (SUCCEEDED(Result))
    Result = bindTargets(F, Targets);
  if (SUCCEEDED(Result))
    Result = F.draw(Pipeline.Get(), D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, V);
  if (SUCCEEDED(Result))
    Result = readTargets(F, Targets);
  if (SUCCEEDED(Result))
    Result = F.readTarget(0, Got);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (SUCCEEDED(Result)) {
    std::vector<std::uint8_t> Slot0(3 * 28, Sentinel), Slot1(3 * 8, Sentinel);
    for (UINT I = 0; I < 3; ++I) {
      for (UINT C = 0; C < 4; ++C)
        put(Slot0, 28 * I + 4 * C, V[I].P[C]);
      put(Slot0, 28 * I + 16, V[I].C[0]);
      put(Slot0, 28 * I + 20, V[I].C[1]);
      put(Slot1, 8 * I, std::uint32_t(I));
    }
    Result = checkTargets("stream-output rasterized-vertex", Targets,
                          {Slot0, Slot1}, {84, 24});
    if (SUCCEEDED(Result))
      Result = compare("stream-output rasterized-vertex", Got,
                       [](UINT, UINT) -> Expect { return Color{1, 2, 3, 4}; });
  }
  return pass("stream-output rasterized-vertex", Result);
}

// Declarations the runtime or driver must reject.
HRESULT rejectionCases(Context &Ctx) {
  struct Case {
    const char *Name;
    const wchar_t *GS;
    StreamOutputDesc SO;
  };
  std::vector<Case> Cases = {
      {"unaligned stride",
       nullptr,
       {{{0, "SV_Position", 0, 0, 4, 0}}, {18}, D3D12_SO_NO_RASTERIZED_STREAM}},
      {"stride too small",
       nullptr,
       {{{0, "SV_Position", 0, 0, 4, 0}}, {12}, D3D12_SO_NO_RASTERIZED_STREAM}},
      {"unknown semantic",
       nullptr,
       {{{0, "MISSING", 0, 0, 4, 0}}, {16}, D3D12_SO_NO_RASTERIZED_STREAM}},
      {"component range",
       nullptr,
       {{{0, "COLOR", 0, 2, 3, 0}}, {16}, D3D12_SO_NO_RASTERIZED_STREAM}},
      {"rasterized stream", L"StreamsGS", streamsOutput(4)},
      {"slot shared by streams",
       L"StreamsGS",
       {{{0, "COLOR", 0, 0, 4, 0}, {1, "COLOR", 0, 0, 4, 0}},
        {32},
        D3D12_SO_NO_RASTERIZED_STREAM}},
  };
  HRESULT Status = S_OK;
  for (const Case &C : Cases) {
    Shape S;
    S.GS = C.GS;
    S.PS = nullptr;
    S.Type = C.GS ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT
                  : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    S.SO = C.SO;
    ComPtr<ID3D12PipelineState> Pipeline;
    HRESULT Result = createPipeline(Ctx, S, Pipeline, true);
    if (SUCCEEDED(Result)) {
      std::fprintf(stderr, "stream-output rejects %s: pipeline was created\n",
                   C.Name);
      Status = E_FAIL;
    }
  }
  return pass("stream-output rejections", Status);
}

// The runtime derives SO_BUFFER from the driver's buffer support.
HRESULT formatSupportCase(Context &Ctx) {
  struct Want {
    DXGI_FORMAT Format;
    bool SOBuffer;
  };
  const Want Formats[] = {{DXGI_FORMAT_R32G32B32A32_FLOAT, true},
                          {DXGI_FORMAT_R32G32B32A32_UINT, true},
                          {DXGI_FORMAT_R32G32B32_FLOAT, true},
                          {DXGI_FORMAT_R32G32_SINT, true},
                          {DXGI_FORMAT_R32_FLOAT, true},
                          {DXGI_FORMAT_R32_UINT, true},
                          {DXGI_FORMAT_R16G16B16A16_FLOAT, false},
                          {DXGI_FORMAT_R8G8B8A8_UNORM, false},
                          {DXGI_FORMAT_D32_FLOAT, false}};
  HRESULT Status = S_OK;
  for (const Want &W : Formats) {
    D3D12_FEATURE_DATA_FORMAT_SUPPORT Data{W.Format};
    HRESULT Result = Ctx.Device->CheckFeatureSupport(
        D3D12_FEATURE_FORMAT_SUPPORT, &Data, sizeof(Data));
    bool Got =
        SUCCEEDED(Result) && (Data.Support1 & D3D12_FORMAT_SUPPORT1_SO_BUFFER);
    if (Got != W.SOBuffer) {
      std::fprintf(stderr, "format %u SO_BUFFER: got %d expected %d (0x%08x)\n",
                   unsigned(W.Format), int(Got), int(W.SOBuffer),
                   unsigned(Data.Support1));
      Status = E_FAIL;
    }
  }
  return pass("stream-output format-support", Status);
}

HRESULT exerciseStreamOutput(Context &Ctx) {
  HRESULT Status = S_OK;
  auto Run = [&](HRESULT Result) {
    if (FAILED(Result))
      Status = E_FAIL;
  };
  Run(vertexStreamOutputCase(Ctx));
  Run(filledSizeCase(Ctx));
  Run(appendCase(Ctx));
  Run(rasterizedVertexCase(Ctx));
  Run(geometryStripCase(Ctx, false));
  Run(geometryStripCase(Ctx, true));
  Run(streamsCase(Ctx, 1));
  Run(streamsCase(Ctx, 0));
  Run(rejectionCases(Ctx));
  Run(formatSupportCase(Ctx));
  return Status;
}

// SO_STATISTICS_STREAM0..3 across two draws: stream N needs N + 1 points per
// input point; slot 1 holds four records, slot 3 is unbound.
HRESULT exerciseStatistics(Context &Ctx) {
  Shape S;
  S.GS = L"StreamsGS";
  S.PS = nullptr;
  S.Type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
  S.SO = streamsOutput(D3D12_SO_NO_RASTERIZED_STREAM);
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createPipeline(Ctx, S, Pipeline);
  ComPtr<ID3D12QueryHeap> Heap;
  D3D12_QUERY_HEAP_DESC HeapDesc{D3D12_QUERY_HEAP_TYPE_SO_STATISTICS, 8, 0};
  if (SUCCEEDED(Result))
    Result = check("CreateQueryHeap",
                   Ctx.Device->CreateQueryHeap(&HeapDesc, IID_PPV_ARGS(&Heap)));
  Frame F(Ctx);
  std::vector<Target> Targets(4);
  Targets[0].Bytes = 256;
  Targets[1].Bytes = 64;
  Targets[2].Bytes = 256;
  Targets[3].Bytes = 64;
  Targets[3].Bound = false;
  ComPtr<ID3D12Resource> Resolved;
  std::vector<std::uint8_t> Got;
  constexpr UINT Bytes = 8 * sizeof(D3D12_QUERY_DATA_SO_STATISTICS);
  if (SUCCEEDED(Result))
    Result = F.begin(false);
  if (SUCCEEDED(Result))
    Result = createBuffer(Ctx.Device, D3D12_HEAP_TYPE_DEFAULT, Bytes,
                          D3D12_RESOURCE_STATE_COPY_DEST, Resolved);
  if (SUCCEEDED(Result))
    Result = bindTargets(F, Targets);
  if (SUCCEEDED(Result)) {
    // Queries 0-3 span both draws; 4-7 span nothing.
    for (UINT Q = 0; Q < 4; ++Q)
      F.List->BeginQuery(
          Heap.Get(),
          D3D12_QUERY_TYPE(D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0 + Q), Q);
    Result =
        F.draw(Pipeline.Get(), D3D_PRIMITIVE_TOPOLOGY_POINTLIST, vertices(3));
  }
  if (SUCCEEDED(Result))
    Result =
        F.draw(Pipeline.Get(), D3D_PRIMITIVE_TOPOLOGY_POINTLIST, vertices(3));
  if (SUCCEEDED(Result)) {
    for (UINT Q = 0; Q < 4; ++Q)
      F.List->EndQuery(
          Heap.Get(),
          D3D12_QUERY_TYPE(D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0 + Q), Q);
    for (UINT Q = 4; Q < 8; ++Q) {
      auto Type =
          D3D12_QUERY_TYPE(D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0 + Q - 4);
      F.List->BeginQuery(Heap.Get(), Type, Q);
      F.List->EndQuery(Heap.Get(), Type, Q);
    }
    F.List->ResolveQueryData(Heap.Get(), D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0,
                             0, 1, Resolved.Get(), 0);
    for (UINT Q = 1; Q < 8; ++Q)
      F.List->ResolveQueryData(
          Heap.Get(),
          D3D12_QUERY_TYPE(D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0 + Q % 4), Q,
          1, Resolved.Get(), Q * sizeof(D3D12_QUERY_DATA_SO_STATISTICS));
    Result = F.readBuffer(Resolved.Get(), D3D12_RESOURCE_STATE_COPY_DEST, Bytes,
                          Got);
  }
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (SUCCEEDED(Result)) {
    const D3D12_QUERY_DATA_SO_STATISTICS Want[8] = {
        {6, 6}, {4, 12}, {18, 18}, {0, 24}, {0, 0}, {0, 0}, {0, 0}, {0, 0}};
    for (UINT Q = 0; Q < 8; ++Q) {
      D3D12_QUERY_DATA_SO_STATISTICS Data;
      std::memcpy(&Data, Got.data() + Q * sizeof(Data), sizeof(Data));
      if (Data.NumPrimitivesWritten != Want[Q].NumPrimitivesWritten ||
          Data.PrimitivesStorageNeeded != Want[Q].PrimitivesStorageNeeded) {
        std::fprintf(stderr,
                     "so-statistics query %u: got written %llu needed %llu, "
                     "expected %llu %llu\n",
                     Q, Data.NumPrimitivesWritten, Data.PrimitivesStorageNeeded,
                     Want[Q].NumPrimitivesWritten,
                     Want[Q].PrimitivesStorageNeeded);
        Result = E_FAIL;
      }
    }
  }
  return pass("so-statistics", Result);
}
} // namespace

bool isGraphicsGeometryMode(const wchar_t *Mode) {
  for (const wchar_t *Known :
       {L"geometry-shader", L"gs-instancing", L"gs-layers", L"stream-output",
        L"so-statistics", L"geometry-shader-dxbc", L"stream-output-dxbc"})
    if (std::wcscmp(Mode, Known) == 0)
      return true;
  return false;
}

// --[reference-]graphics-pipeline MODE PREFIX, where PREFIX-<Entry>.dxil holds
// each GraphicsGeometry.hlsl entry, or, for the -dxbc modes, PREFIX is
// GraphicsGeometry.hlsl itself.
HRESULT exerciseGraphicsGeometry(ID3D12Device *Device,
                                 ID3D12CommandQueue *Queue, const wchar_t *Mode,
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
  HRESULT Result = createRoots(Ctx);
  if (FAILED(Result))
    return Result;
  if (Name == L"geometry-shader")
    return exerciseGeometryShader(Ctx);
  if (Name == L"gs-instancing")
    return exerciseInstancing(Ctx);
  if (Name == L"gs-layers")
    return exerciseLayers(Ctx);
  if (Name == L"stream-output")
    return exerciseStreamOutput(Ctx);
  if (Name == L"so-statistics")
    return exerciseStatistics(Ctx);
  return E_INVALIDARG;
}
