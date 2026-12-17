//===- WarpGraphicsQueryProbe.cpp - Graphics queries and predication ------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Public-API checks of occlusion, binary-occlusion and pipeline-statistics
// queries around draws, and of predicated draws, clears and resolves, shared
// by the owned and stock WARP probes. Every expected count is derived from
// the drawn geometry: rectangles have even pixel corners, so their quads are
// whole, and the counting rules are those stock WARP follows (recorded in
// the roadmap's "W3 graphics queries and predication" section).
//
//===----------------------------------------------------------------------===//

#include <windows.h>

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

bool isGraphicsQueryMode(const wchar_t *Mode);
HRESULT exerciseGraphicsQuery(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                              const wchar_t *Mode, const wchar_t *Prefix);

namespace {
constexpr UINT Size = 32;
constexpr UINT ReadPitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
constexpr std::uint32_t Red = 0xff0000ffu, Green = 0xff00ff00u,
                        Blue = 0xffff0000u, Black = 0xff000000u;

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

struct Float3 {
  float X, Y, Z;
};

constexpr D3D12_INPUT_ELEMENT_DESC Elements[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,
     D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};

/// Two clockwise triangles covering [X0, X1) x [Y0, Y1), split along the
/// (X1, Y0)-(X0, Y1) diagonal.
std::vector<Float3> rect(float X0, float Y0, float X1, float Y1,
                         float Z = 0.5f) {
  return {{X0, Y0, Z}, {X1, Y0, Z}, {X0, Y1, Z},
          {X0, Y1, Z}, {X1, Y0, Z}, {X1, Y1, Z}};
}

/// Pixel-shader invocations stock WARP counts for rect() of a square of
/// side 2K at even coordinates: each triangle's span covers K(K+1)/2 whole
/// quads, helper lanes included.
std::uint64_t squareInvocations(std::uint64_t K) { return 4 * K * (K + 1); }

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
  return check("Wait for query queue", Result);
}

struct Context {
  ID3D12Device *Device = nullptr;
  ID3D12CommandQueue *Queue = nullptr;
  ComPtr<ID3D12RootSignature> Root;
  std::wstring Prefix;
  std::deque<std::vector<unsigned char>> Blobs;

  HRESULT shader(const wchar_t *Entry, D3D12_SHADER_BYTECODE &Out) {
    if (!Entry)
      return S_OK;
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
};

struct Shape {
  const wchar_t *VS = L"QuadVS";
  const wchar_t *PS = L"ColorPS";
  const wchar_t *GS = nullptr;
  const wchar_t *HS = nullptr;
  const wchar_t *DS = nullptr;
  D3D12_PRIMITIVE_TOPOLOGY_TYPE Type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  UINT SampleMask = UINT_MAX;
  bool Target = true;
  /// Whether draws bind the pipeline's targets.
  bool BindTargets = true;
  bool Depth = false;
  D3D12_COMPARISON_FUNC DepthFunc = D3D12_COMPARISON_FUNC_LESS;
  bool DepthWrite = true;
  bool Stencil = false;
  D3D12_COMPARISON_FUNC StencilFunc = D3D12_COMPARISON_FUNC_EQUAL;
  D3D12_CULL_MODE Cull = D3D12_CULL_MODE_NONE;
  D3D12_INDEX_BUFFER_STRIP_CUT_VALUE Cut =
      D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
};

/// One recorded direct command list drawing into a 32x32 RGBA8 target with
/// an optional depth-stencil target, with readbacks mapped on submit.
class Frame {
public:
  explicit Frame(Context &Ctx) : Ctx(Ctx) {}

  ID3D12GraphicsCommandList *operator->() const { return List.Get(); }
  ID3D12GraphicsCommandList *list() const { return List.Get(); }
  D3D12_CPU_DESCRIPTOR_HANDLE rtv() const {
    return RTVs->GetCPUDescriptorHandleForHeapStart();
  }
  D3D12_CPU_DESCRIPTOR_HANDLE dsv() const {
    return DSVs->GetCPUDescriptorHandleForHeapStart();
  }
  ID3D12Resource *target() const { return Target.Get(); }

  HRESULT begin(UINT SampleCount = 1,
                DXGI_FORMAT DepthStencilFormat = DXGI_FORMAT_UNKNOWN,
                float ClearDepth = 0.5f, UINT8 ClearStencil = 0) {
    Samples = SampleCount;
    DepthFormat = DepthStencilFormat;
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
    D3D12_DESCRIPTOR_HEAP_DESC DSVDesc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
    if (SUCCEEDED(Result))
      Result =
          check("Create RTV heap",
                Device->CreateDescriptorHeap(&RTVDesc, IID_PPV_ARGS(&RTVs)));
    if (SUCCEEDED(Result))
      Result =
          check("Create DSV heap",
                Device->CreateDescriptorHeap(&DSVDesc, IID_PPV_ARGS(&DSVs)));
    if (SUCCEEDED(Result))
      Result = texture(DXGI_FORMAT_R8G8B8A8_UNORM, Samples,
                       D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                       D3D12_RESOURCE_STATE_RENDER_TARGET, Target);
    if (SUCCEEDED(Result) && DepthFormat != DXGI_FORMAT_UNKNOWN)
      Result =
          texture(DepthFormat, Samples, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                  D3D12_RESOURCE_STATE_DEPTH_WRITE, Depth);
    if (FAILED(Result))
      return Result;
    Device->CreateRenderTargetView(Target.Get(), nullptr, rtv());
    const float Clear[4] = {0, 0, 0, 1};
    List->ClearRenderTargetView(rtv(), Clear, 0, nullptr);
    if (Depth) {
      Device->CreateDepthStencilView(Depth.Get(), nullptr, dsv());
      List->ClearDepthStencilView(
          dsv(), D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, ClearDepth,
          ClearStencil, 0, nullptr);
    }
    List->SetGraphicsRootSignature(Ctx.Root.Get());
    D3D12_VIEWPORT VP{0, 0, Size, Size, 0, 1};
    D3D12_RECT Scissor{0, 0, LONG(Size), LONG(Size)};
    List->RSSetViewports(1, &VP);
    List->RSSetScissorRects(1, &Scissor);
    return S_OK;
  }

  HRESULT texture(DXGI_FORMAT Format, UINT Count, D3D12_RESOURCE_FLAGS Flags,
                  D3D12_RESOURCE_STATES State, ComPtr<ID3D12Resource> &Out) {
    D3D12_HEAP_PROPERTIES Default{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC Desc{};
    Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    Desc.Width = Size;
    Desc.Height = Size;
    Desc.DepthOrArraySize = 1;
    Desc.MipLevels = 1;
    Desc.Format = Format;
    Desc.SampleDesc.Count = Count;
    Desc.Flags = Flags;
    return check("Create texture", Ctx.Device->CreateCommittedResource(
                                       &Default, D3D12_HEAP_FLAG_NONE, &Desc,
                                       State, nullptr, IID_PPV_ARGS(&Out)));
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

  HRESULT pipeline(const Shape &S, ComPtr<ID3D12PipelineState> &Out) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc{};
    Desc.pRootSignature = Ctx.Root.Get();
    HRESULT Result = Ctx.shader(S.VS, Desc.VS);
    if (SUCCEEDED(Result))
      Result = Ctx.shader(S.PS, Desc.PS);
    if (SUCCEEDED(Result))
      Result = Ctx.shader(S.GS, Desc.GS);
    if (SUCCEEDED(Result))
      Result = Ctx.shader(S.HS, Desc.HS);
    if (SUCCEEDED(Result))
      Result = Ctx.shader(S.DS, Desc.DS);
    if (FAILED(Result))
      return Result;
    auto &Blend = Desc.BlendState.RenderTarget[0];
    Blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    Blend.SrcBlend = Blend.SrcBlendAlpha = D3D12_BLEND_ONE;
    Blend.DestBlend = Blend.DestBlendAlpha = D3D12_BLEND_ZERO;
    Blend.BlendOp = Blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    Blend.LogicOp = D3D12_LOGIC_OP_NOOP;
    Desc.SampleMask = S.SampleMask;
    Desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    Desc.RasterizerState.CullMode = S.Cull;
    Desc.RasterizerState.DepthClipEnable = TRUE;
    Desc.InputLayout = {Elements, UINT(std::size(Elements))};
    Desc.IBStripCutValue = S.Cut;
    Desc.PrimitiveTopologyType = S.Type;
    Desc.NumRenderTargets = S.Target ? 1 : 0;
    Desc.RTVFormats[0] =
        S.Target ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_UNKNOWN;
    if (S.Depth) {
      Desc.DSVFormat = DepthFormat;
      Desc.DepthStencilState.DepthEnable = TRUE;
      Desc.DepthStencilState.DepthWriteMask = S.DepthWrite
                                                  ? D3D12_DEPTH_WRITE_MASK_ALL
                                                  : D3D12_DEPTH_WRITE_MASK_ZERO;
      Desc.DepthStencilState.DepthFunc = S.DepthFunc;
      if (S.Stencil) {
        auto &D = Desc.DepthStencilState;
        D.StencilEnable = TRUE;
        D.StencilReadMask = D.StencilWriteMask = 0xff;
        D.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                       D3D12_STENCIL_OP_KEEP, S.StencilFunc};
        D.BackFace = D.FrontFace;
      }
    }
    Desc.SampleDesc.Count = Samples;
    Result = check(
        "Create query pipeline",
        Ctx.Device->CreateGraphicsPipelineState(&Desc, IID_PPV_ARGS(&Out)));
    if (SUCCEEDED(Result))
      Pipelines.push_back(Out);
    return Result;
  }

  /// Binds \p S's targets and pipeline, uploads \p V (and \p Indices) and
  /// draws them once per instance.
  HRESULT draw(const Shape &S, D3D_PRIMITIVE_TOPOLOGY Topology,
               const std::vector<Float3> &V, UINT Instances = 1,
               const std::vector<std::uint32_t> *Indices = nullptr,
               bool Index16 = false) {
    ComPtr<ID3D12PipelineState> Pipeline;
    HRESULT Result = pipeline(S, Pipeline);
    if (FAILED(Result))
      return Result;
    std::vector<unsigned char> Bytes(V.size() * sizeof(Float3));
    if (!V.empty())
      std::memcpy(Bytes.data(), V.data(), Bytes.size());
    UINT64 VertexBytes = Bytes.size();
    if (Indices) {
      if (Index16)
        for (std::uint32_t I : *Indices) {
          auto Narrow = static_cast<std::uint16_t>(I);
          auto *P = reinterpret_cast<const unsigned char *>(&Narrow);
          Bytes.insert(Bytes.end(), P, P + 2);
        }
      else {
        Bytes.resize(Bytes.size() + Indices->size() * 4);
        std::memcpy(Bytes.data() + VertexBytes, Indices->data(),
                    Indices->size() * 4);
      }
    }
    D3D12_GPU_VIRTUAL_ADDRESS Address = 0;
    Result = upload(Bytes.data(), Bytes.size(), Address);
    if (FAILED(Result))
      return Result;
    D3D12_CPU_DESCRIPTOR_HANDLE RTV = rtv(), DSV = dsv();
    bool BindRTV = S.Target && S.BindTargets,
         BindDSV = S.Depth && S.BindTargets;
    List->OMSetRenderTargets(BindRTV ? 1 : 0, BindRTV ? &RTV : nullptr, FALSE,
                             BindDSV ? &DSV : nullptr);
    List->SetPipelineState(Pipeline.Get());
    List->IASetPrimitiveTopology(Topology);
    D3D12_VERTEX_BUFFER_VIEW View{
        Address, UINT(std::max<UINT64>(VertexBytes, 4)), sizeof(Float3)};
    List->IASetVertexBuffers(0, 1, &View);
    if (Indices) {
      D3D12_INDEX_BUFFER_VIEW IB{
          Address + VertexBytes, UINT(Indices->size() * (Index16 ? 2 : 4)),
          Index16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT};
      List->IASetIndexBuffer(&IB);
      List->DrawIndexedInstanced(UINT(Indices->size()), Instances, 0, 0, 0);
    } else
      List->DrawInstanced(UINT(V.size()), Instances, 0, 0);
    return S_OK;
  }

  HRESULT queryHeap(D3D12_QUERY_HEAP_TYPE Type, UINT Count,
                    ComPtr<ID3D12QueryHeap> &Out) {
    D3D12_QUERY_HEAP_DESC Desc{Type, Count, 0};
    return check("CreateQueryHeap",
                 Ctx.Device->CreateQueryHeap(&Desc, IID_PPV_ARGS(&Out)));
  }

  /// Resolves \p Count queries into a readback buffer mapped into \p Out.
  HRESULT resolve(ID3D12QueryHeap *Heap, D3D12_QUERY_TYPE Type, UINT First,
                  UINT Count, UINT Stride, std::vector<std::uint8_t> &Out) {
    ComPtr<ID3D12Resource> Buffer;
    HRESULT Result = createBuffer(Ctx.Device, D3D12_HEAP_TYPE_READBACK,
                                  UINT64(Count) * Stride,
                                  D3D12_RESOURCE_STATE_COPY_DEST, Buffer);
    if (FAILED(Result))
      return Result;
    List->ResolveQueryData(Heap, Type, First, Count, Buffer.Get(), 0);
    Reads.push_back({Buffer, UINT64(Count) * Stride, &Out});
    return S_OK;
  }

  /// Copies the single-sample render target into \p Out, one RGBA8 word per
  /// pixel, on submit.
  HRESULT readTarget(std::vector<std::uint32_t> &Out) {
    ComPtr<ID3D12Resource> Buffer;
    HRESULT Result =
        createBuffer(Ctx.Device, D3D12_HEAP_TYPE_READBACK, ReadPitch * Size,
                     D3D12_RESOURCE_STATE_COPY_DEST, Buffer);
    if (FAILED(Result))
      return Result;
    copyOut(Target.Get(), Buffer.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
            D3D12_RESOURCE_STATE_RENDER_TARGET);
    TargetReads.push_back({Buffer, &Out});
    return S_OK;
  }

  /// Copies the D32_FLOAT depth plane into \p Out on submit.
  HRESULT readDepth(std::vector<float> &Out) {
    ComPtr<ID3D12Resource> Buffer;
    HRESULT Result =
        createBuffer(Ctx.Device, D3D12_HEAP_TYPE_READBACK, ReadPitch * Size,
                     D3D12_RESOURCE_STATE_COPY_DEST, Buffer);
    if (FAILED(Result))
      return Result;
    copyOut(Depth.Get(), Buffer.Get(), DXGI_FORMAT_D32_FLOAT,
            D3D12_RESOURCE_STATE_DEPTH_WRITE);
    DepthReads.push_back({Buffer, &Out});
    return S_OK;
  }

  void copyOut(ID3D12Resource *Source, ID3D12Resource *Buffer,
               DXGI_FORMAT Format, D3D12_RESOURCE_STATES State) {
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Transition.pResource = Source;
    Barrier.Transition.Subresource = 0;
    Barrier.Transition.StateBefore = State;
    Barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    List->ResourceBarrier(1, &Barrier);
    D3D12_TEXTURE_COPY_LOCATION Dst{};
    Dst.pResource = Buffer;
    Dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    Dst.PlacedFootprint.Footprint = {Format, Size, Size, 1, ReadPitch};
    D3D12_TEXTURE_COPY_LOCATION Src{};
    Src.pResource = Source;
    Src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
    std::swap(Barrier.Transition.StateBefore, Barrier.Transition.StateAfter);
    List->ResourceBarrier(1, &Barrier);
  }

  /// A predication buffer holding \p Values, in the PREDICATION state.
  HRESULT predicate(const std::vector<std::uint64_t> &Values,
                    ComPtr<ID3D12Resource> &Out) {
    D3D12_GPU_VIRTUAL_ADDRESS Address = 0;
    UINT64 Bytes = Values.size() * sizeof(std::uint64_t);
    HRESULT Result = upload(Values.data(), Bytes, Address);
    if (SUCCEEDED(Result))
      Result = createBuffer(Ctx.Device, D3D12_HEAP_TYPE_DEFAULT, Bytes,
                            D3D12_RESOURCE_STATE_COPY_DEST, Out);
    if (FAILED(Result))
      return Result;
    List->CopyBufferRegion(Out.Get(), 0, Keep.back().Get(), 0, Bytes);
    transition(Out.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_PREDICATION);
    Keep.push_back(Out);
    return S_OK;
  }

  void transition(ID3D12Resource *Resource, D3D12_RESOURCE_STATES Before,
                  D3D12_RESOURCE_STATES After) {
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Transition.pResource = Resource;
    Barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    Barrier.Transition.StateBefore = Before;
    Barrier.Transition.StateAfter = After;
    List->ResourceBarrier(1, &Barrier);
  }

  void keep(ComPtr<ID3D12Resource> Resource) { Keep.push_back(Resource); }

  HRESULT submit() {
    HRESULT Result = check("Close query list", List->Close());
    if (FAILED(Result))
      return Result;
    ID3D12CommandList *Lists[] = {List.Get()};
    Ctx.Queue->ExecuteCommandLists(1, Lists);
    Result = waitForQueue(Ctx.Device, Ctx.Queue);
    if (FAILED(Result))
      return Result;
    return collect();
  }

  /// Maps every readback recorded so far; for frames another frame's
  /// submission executes.
  HRESULT collect() {
    for (auto &Read : Reads) {
      void *Mapped = nullptr;
      D3D12_RANGE Range{0, size_t(Read.Bytes)};
      HRESULT Result =
          check("Map readback", Read.Buffer->Map(0, &Range, &Mapped));
      if (FAILED(Result))
        return Result;
      auto *Bytes = static_cast<const std::uint8_t *>(Mapped);
      Read.Out->assign(Bytes, Bytes + Read.Bytes);
      Read.Buffer->Unmap(0, nullptr);
    }
    for (auto &Read : TargetReads) {
      void *Mapped = nullptr;
      HRESULT Result =
          check("Map target", Read.Buffer->Map(0, nullptr, &Mapped));
      if (FAILED(Result))
        return Result;
      Read.Out->resize(Size * Size);
      for (UINT Y = 0; Y < Size; ++Y)
        std::memcpy(Read.Out->data() + Y * Size,
                    static_cast<const std::uint8_t *>(Mapped) + Y * ReadPitch,
                    Size * 4);
      Read.Buffer->Unmap(0, nullptr);
    }
    for (auto &Read : DepthReads) {
      void *Mapped = nullptr;
      HRESULT Result =
          check("Map depth", Read.Buffer->Map(0, nullptr, &Mapped));
      if (FAILED(Result))
        return Result;
      Read.Out->resize(Size * Size);
      for (UINT Y = 0; Y < Size; ++Y)
        std::memcpy(Read.Out->data() + Y * Size,
                    static_cast<const std::uint8_t *>(Mapped) + Y * ReadPitch,
                    Size * 4);
      Read.Buffer->Unmap(0, nullptr);
    }
    return S_OK;
  }

  UINT Samples = 1;

private:
  struct Read {
    ComPtr<ID3D12Resource> Buffer;
    UINT64 Bytes;
    std::vector<std::uint8_t> *Out;
  };
  struct TargetRead {
    ComPtr<ID3D12Resource> Buffer;
    std::vector<std::uint32_t> *Out;
  };
  struct DepthRead {
    ComPtr<ID3D12Resource> Buffer;
    std::vector<float> *Out;
  };
  Context &Ctx;
  DXGI_FORMAT DepthFormat = DXGI_FORMAT_UNKNOWN;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  ComPtr<ID3D12DescriptorHeap> RTVs, DSVs;
  ComPtr<ID3D12Resource> Target, Depth;
  std::vector<ComPtr<ID3D12Resource>> Keep;
  std::vector<ComPtr<ID3D12PipelineState>> Pipelines;
  std::vector<Read> Reads;
  std::vector<TargetRead> TargetReads;
  std::vector<DepthRead> DepthReads;
};

std::vector<std::uint64_t> words(const std::vector<std::uint8_t> &Bytes) {
  std::vector<std::uint64_t> Words(Bytes.size() / 8);
  if (!Words.empty())
    std::memcpy(Words.data(), Bytes.data(), Words.size() * 8);
  return Words;
}

HRESULT compareWords(const std::string &Name,
                     const std::vector<std::uint64_t> &Got,
                     const std::vector<std::uint64_t> &Want) {
  bool Good = Got.size() == Want.size();
  for (size_t I = 0; Good && I < Got.size(); ++I)
    Good = Got[I] == Want[I];
  if (!Good) {
    std::fprintf(stderr, "%s:", Name.c_str());
    for (size_t I = 0; I < std::max(Got.size(), Want.size()); ++I)
      std::fprintf(stderr, " [%zu] got %llu want %llu", I,
                   I < Got.size() ? (unsigned long long)Got[I] : 0ull,
                   I < Want.size() ? (unsigned long long)Want[I] : 0ull);
    std::fprintf(stderr, "\n");
  }
  return pass(Name, Good ? S_OK : E_FAIL);
}

// --- Occlusion queries. ---

/// Records \p Body between BeginQuery and EndQuery of an occlusion slot and
/// a binary-occlusion slot, and checks both resolved values.
HRESULT occlusionCase(Context &Ctx, const std::string &Name, std::uint64_t Want,
                      UINT Samples, DXGI_FORMAT Depth,
                      const std::function<HRESULT(Frame &)> &Body,
                      float ClearDepth = 0.5f, UINT8 ClearStencil = 0) {
  Frame F(Ctx);
  ComPtr<ID3D12QueryHeap> Heap;
  HRESULT Result = F.begin(Samples, Depth, ClearDepth, ClearStencil);
  if (SUCCEEDED(Result))
    Result = F.queryHeap(D3D12_QUERY_HEAP_TYPE_OCCLUSION, 2, Heap);
  if (FAILED(Result))
    return pass("occlusion " + Name, Result);
  F->BeginQuery(Heap.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0);
  F->BeginQuery(Heap.Get(), D3D12_QUERY_TYPE_BINARY_OCCLUSION, 1);
  Result = Body(F);
  F->EndQuery(Heap.Get(), D3D12_QUERY_TYPE_BINARY_OCCLUSION, 1);
  F->EndQuery(Heap.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0);
  std::vector<std::uint8_t> Counted, Binary;
  if (SUCCEEDED(Result))
    Result =
        F.resolve(Heap.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0, 1, 8, Counted);
  if (SUCCEEDED(Result))
    Result = F.resolve(Heap.Get(), D3D12_QUERY_TYPE_BINARY_OCCLUSION, 1, 1, 8,
                       Binary);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (FAILED(Result))
    return pass("occlusion " + Name, Result);
  std::vector<std::uint64_t> Got = words(Counted);
  for (std::uint64_t W : words(Binary))
    Got.push_back(W);
  return compareWords("occlusion " + Name, Got, {Want, Want != 0});
}

HRESULT exerciseOcclusion(Context &Ctx) {
  HRESULT Status = S_OK;
  auto Run = [&](HRESULT Result) {
    if (FAILED(Result))
      Status = E_FAIL;
  };
  constexpr auto List = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
  constexpr DXGI_FORMAT NoDepth = DXGI_FORMAT_UNKNOWN;
  Shape Plain;
  Run(occlusionCase(Ctx, "empty", 0, 1, NoDepth, [](Frame &) { return S_OK; }));
  Run(occlusionCase(Ctx, "visible", 64, 1, NoDepth, [&](Frame &F) {
    return F.draw(Plain, List, rect(8, 8, 16, 16));
  }));
  // Samples are counted per draw, overlapping or not.
  Run(occlusionCase(Ctx, "draws", 64 + 16 + 64, 1, NoDepth, [&](Frame &F) {
    HRESULT Result = F.draw(Plain, List, rect(8, 8, 16, 16));
    if (SUCCEEDED(Result))
      Result = F.draw(Plain, List, rect(20, 20, 24, 24));
    if (SUCCEEDED(Result))
      Result = F.draw(Plain, List, rect(8, 8, 16, 16));
    return Result;
  }));
  Run(occlusionCase(Ctx, "instances", 3 * 16, 1, NoDepth, [&](Frame &F) {
    return F.draw(Plain, List, rect(0, 0, 4, 4), 3);
  }));
  // Partly outside the target and the scissor.
  Run(occlusionCase(Ctx, "clipped", 4 * 4, 1, NoDepth, [&](Frame &F) {
    return F.draw(Plain, List, rect(28, -4, 40, 4));
  }));
  Shape Culled;
  Culled.Cull = D3D12_CULL_MODE_FRONT;
  Run(occlusionCase(Ctx, "culled", 0, 1, NoDepth, [&](Frame &F) {
    return F.draw(Culled, List, rect(8, 8, 16, 16));
  }));
  Shape Discard;
  Discard.PS = L"DiscardPS";
  Run(occlusionCase(Ctx, "discard", 32, 1, NoDepth, [&](Frame &F) {
    return F.draw(Discard, List, rect(8, 8, 16, 16));
  }));

  constexpr DXGI_FORMAT D32 = DXGI_FORMAT_D32_FLOAT;
  constexpr DXGI_FORMAT D24S8 = DXGI_FORMAT_D24_UNORM_S8_UINT;
  Shape Tested;
  Tested.Depth = true;
  Run(occlusionCase(Ctx, "depth-pass", 64, 1, D32, [&](Frame &F) {
    return F.draw(Tested, List, rect(8, 8, 16, 16, 0.25f));
  }));
  Run(occlusionCase(Ctx, "depth-fail", 0, 1, D32, [&](Frame &F) {
    return F.draw(Tested, List, rect(8, 8, 16, 16, 0.75f));
  }));
  // The first draw's depth hides half of the second.
  Run(occlusionCase(Ctx, "depth-partial", 64 + 64, 1, D32, [&](Frame &F) {
    HRESULT Result = F.draw(Tested, List, rect(8, 8, 16, 16, 0.25f));
    if (SUCCEEDED(Result))
      Result = F.draw(Tested, List, rect(8, 8, 24, 16, 0.375f));
    return Result;
  }));
  Shape Early = Tested;
  Early.PS = L"EarlyPS";
  Run(occlusionCase(Ctx, "early-depth", 64, 1, D32, [&](Frame &F) {
    HRESULT Result = F.draw(Early, List, rect(8, 8, 16, 16, 0.75f));
    if (SUCCEEDED(Result))
      Result = F.draw(Early, List, rect(16, 16, 24, 24, 0.25f));
    return Result;
  }));
  // Shader depth 0.75 fails against the cleared 0.5 whatever the geometry.
  Shape ShaderDepth = Tested;
  ShaderDepth.PS = L"DepthPS";
  Run(occlusionCase(Ctx, "shader-depth", 0, 1, D32, [&](Frame &F) {
    return F.draw(ShaderDepth, List, rect(8, 8, 16, 16, 0.25f));
  }));
  Run(occlusionCase(
      Ctx, "shader-depth-pass", 64, 1, D32,
      [&](Frame &F) {
        return F.draw(ShaderDepth, List, rect(8, 8, 16, 16, 0.25f));
      },
      1.0f));
  Shape DepthOnly = Tested;
  DepthOnly.PS = nullptr;
  DepthOnly.Target = false;
  Run(occlusionCase(Ctx, "depth-only", 64 + 0, 1, D32, [&](Frame &F) {
    HRESULT Result = F.draw(DepthOnly, List, rect(8, 8, 16, 16, 0.25f));
    if (SUCCEEDED(Result))
      Result = F.draw(DepthOnly, List, rect(8, 8, 16, 16, 0.375f));
    return Result;
  }));
  Shape StencilFail = Tested;
  StencilFail.Stencil = true;
  Run(occlusionCase(Ctx, "stencil-fail", 0, 1, D24S8, [&](Frame &F) {
    F->OMSetStencilRef(1);
    return F.draw(StencilFail, List, rect(8, 8, 16, 16, 0.25f));
  }));
  Run(occlusionCase(Ctx, "stencil-pass", 64, 1, D24S8, [&](Frame &F) {
    F->OMSetStencilRef(0);
    return F.draw(StencilFail, List, rect(8, 8, 16, 16, 0.25f));
  }));
  // Multisampled targets count every passing sample.
  Run(occlusionCase(Ctx, "msaa", 4 * 64, 4, NoDepth, [&](Frame &F) {
    return F.draw(Plain, List, rect(8, 8, 16, 16));
  }));
  Shape Coverage;
  Coverage.PS = L"CoveragePS";
  Run(occlusionCase(Ctx, "msaa-coverage", 64, 4, NoDepth, [&](Frame &F) {
    return F.draw(Coverage, List, rect(8, 8, 16, 16));
  }));
  Shape Masked;
  Masked.SampleMask = 0x6;
  Run(occlusionCase(Ctx, "msaa-sample-mask", 2 * 64, 4, NoDepth, [&](Frame &F) {
    return F.draw(Masked, List, rect(8, 8, 16, 16));
  }));
  Shape PerSample;
  PerSample.PS = L"SamplePS";
  Run(occlusionCase(Ctx, "msaa-sample-rate", 4 * 64, 4, NoDepth, [&](Frame &F) {
    return F.draw(PerSample, List, rect(8, 8, 16, 16));
  }));
  Shape MSAADepthOnly = DepthOnly;
  Run(occlusionCase(Ctx, "msaa-depth-only", 4 * 64, 4, D32, [&](Frame &F) {
    return F.draw(MSAADepthOnly, List, rect(8, 8, 16, 16, 0.25f));
  }));
  return Status;
}

/// Queries begun and ended in separate command lists' scopes, resolved by a
/// later list, and slots reused after a resolve.
HRESULT occlusionListsCase(Context &Ctx) {
  Frame First(Ctx), Second(Ctx), Resolver(Ctx);
  ComPtr<ID3D12QueryHeap> Heap;
  HRESULT Result = First.begin();
  if (SUCCEEDED(Result))
    Result = Second.begin();
  if (SUCCEEDED(Result))
    Result = Resolver.begin();
  if (SUCCEEDED(Result))
    Result = First.queryHeap(D3D12_QUERY_HEAP_TYPE_OCCLUSION, 4, Heap);
  if (FAILED(Result))
    return pass("occlusion lists", Result);
  Shape Plain;
  constexpr auto List = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
  First->BeginQuery(Heap.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0);
  Result = First.draw(Plain, List, rect(0, 0, 8, 8));
  First->EndQuery(Heap.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0);
  Second->BeginQuery(Heap.Get(), D3D12_QUERY_TYPE_OCCLUSION, 2);
  if (SUCCEEDED(Result))
    Result = Second.draw(Plain, List, rect(0, 0, 4, 2));
  Second->EndQuery(Heap.Get(), D3D12_QUERY_TYPE_OCCLUSION, 2);
  Second->BeginQuery(Heap.Get(), D3D12_QUERY_TYPE_BINARY_OCCLUSION, 3);
  Second->EndQuery(Heap.Get(), D3D12_QUERY_TYPE_BINARY_OCCLUSION, 3);
  // Slot 1 is begun and ended twice; the second interval wins.
  Second->BeginQuery(Heap.Get(), D3D12_QUERY_TYPE_OCCLUSION, 1);
  if (SUCCEEDED(Result))
    Result = Second.draw(Plain, List, rect(0, 0, 2, 2));
  Second->EndQuery(Heap.Get(), D3D12_QUERY_TYPE_OCCLUSION, 1);
  Second->BeginQuery(Heap.Get(), D3D12_QUERY_TYPE_OCCLUSION, 1);
  if (SUCCEEDED(Result))
    Result = Second.draw(Plain, List, rect(0, 0, 6, 2));
  Second->EndQuery(Heap.Get(), D3D12_QUERY_TYPE_OCCLUSION, 1);
  std::vector<std::uint8_t> Counted, Binary;
  if (SUCCEEDED(Result))
    Result = Resolver.resolve(Heap.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0, 3, 8,
                              Counted);
  if (SUCCEEDED(Result))
    Result = Resolver.resolve(Heap.Get(), D3D12_QUERY_TYPE_BINARY_OCCLUSION, 3,
                              1, 8, Binary);
  for (Frame *F : {&First, &Second, &Resolver})
    if (SUCCEEDED(Result))
      Result = check("Close list", (*F)->Close());
  if (FAILED(Result))
    return pass("occlusion lists", Result);
  ID3D12CommandList *Lists[] = {First.list(), Second.list(), Resolver.list()};
  Ctx.Queue->ExecuteCommandLists(3, Lists);
  Result = waitForQueue(Ctx.Device, Ctx.Queue);
  if (SUCCEEDED(Result))
    Result = Resolver.collect();
  if (FAILED(Result))
    return pass("occlusion lists", Result);
  std::vector<std::uint64_t> Got = words(Counted);
  for (std::uint64_t W : words(Binary))
    Got.push_back(W);
  return compareWords("occlusion lists", Got, {64, 12, 8, 0});
}

// --- Pipeline statistics. ---

struct Statistics {
  std::uint64_t IAVertices = 0, IAPrimitives = 0, VSInvocations = 0,
                GSInvocations = 0, GSPrimitives = 0, CInvocations = 0,
                CPrimitives = 0, PSInvocations = 0, HSInvocations = 0,
                DSInvocations = 0, CSInvocations = 0;
};
static_assert(sizeof(Statistics) ==
              sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS));

HRESULT statisticsCase(Context &Ctx, const std::string &Name,
                       const Statistics &Want, UINT Samples, DXGI_FORMAT Depth,
                       const std::function<HRESULT(Frame &)> &Body) {
  Frame F(Ctx);
  ComPtr<ID3D12QueryHeap> Heap;
  HRESULT Result = F.begin(Samples, Depth);
  if (SUCCEEDED(Result))
    Result = F.queryHeap(D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, 1, Heap);
  if (FAILED(Result))
    return pass("statistics " + Name, Result);
  F->BeginQuery(Heap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
  Result = Body(F);
  F->EndQuery(Heap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
  std::vector<std::uint8_t> Bytes;
  if (SUCCEEDED(Result))
    Result = F.resolve(Heap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0, 1,
                       sizeof(Statistics), Bytes);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (FAILED(Result))
    return pass("statistics " + Name, Result);
  std::vector<std::uint64_t> WantWords(11);
  std::memcpy(WantWords.data(), &Want, sizeof(Want));
  return compareWords("statistics " + Name, words(Bytes), WantWords);
}

/// Statistics of a draw of \p Vertices vertices assembled into \p Prims
/// primitives that all reach the clipper and are drawn unclipped.
Statistics drawn(std::uint64_t Vertices, std::uint64_t Unique,
                 std::uint64_t Prims, std::uint64_t PS) {
  Statistics S;
  S.IAVertices = Vertices;
  S.VSInvocations = Unique;
  S.IAPrimitives = S.CInvocations = S.CPrimitives = Prims;
  S.PSInvocations = PS;
  return S;
}

/// Statistics of primitives rejected whole by the far plane.
Statistics rejected(std::uint64_t Vertices, std::uint64_t Unique,
                    std::uint64_t Prims) {
  Statistics S = drawn(Vertices, Unique, Prims, 0);
  S.CPrimitives = 0;
  return S;
}

HRESULT exerciseStatistics(Context &Ctx) {
  HRESULT Status = S_OK;
  auto Run = [&](HRESULT Result) {
    if (FAILED(Result))
      Status = E_FAIL;
  };
  constexpr DXGI_FORMAT NoDepth = DXGI_FORMAT_UNKNOWN;
  constexpr DXGI_FORMAT D32 = DXGI_FORMAT_D32_FLOAT;
  constexpr auto TriList = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
  constexpr auto TriStrip = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
  Shape Plain;
  // Beyond the far plane: every primitive is clipped away whole.
  constexpr float Far = 2.0f;
  auto Square = rect(8, 8, 16, 16);
  Run(statisticsCase(Ctx, "empty", {}, 1, NoDepth,
                     [](Frame &) { return S_OK; }));
  Run(statisticsCase(Ctx, "list", drawn(6, 6, 2, squareInvocations(4)), 1,
                     NoDepth,
                     [&](Frame &F) { return F.draw(Plain, TriList, Square); }));
  Run(statisticsCase(
      Ctx, "list-sizes",
      drawn(12, 12, 4, squareInvocations(1) + squareInvocations(8)), 1, NoDepth,
      [&](Frame &F) {
        HRESULT Result = F.draw(Plain, TriList, rect(0, 0, 2, 2));
        if (SUCCEEDED(Result))
          Result = F.draw(Plain, TriList, rect(16, 16, 32, 32));
        return Result;
      }));
  // At odd corners, stock also marks the quad at the start of the empty
  // last row of the first triangle's span: 9 + 10 quads, not 8 + 10.
  Run(statisticsCase(
      Ctx, "list-odd", drawn(6, 6, 2, 4 * 19), 1, NoDepth,
      [&](Frame &F) { return F.draw(Plain, TriList, rect(9, 9, 15, 15)); }));
  // An incomplete trailing primitive is fetched but never shaded.
  Run(statisticsCase(Ctx, "list-tail", rejected(8, 6, 2), 1, NoDepth,
                     [&](Frame &F) {
                       auto V = rect(0, 0, 4, 4, Far);
                       V.push_back(V[0]);
                       V.push_back(V[1]);
                       return F.draw(Plain, TriList, V);
                     }));
  // Indexed vertices are shaded once per batch of primitives.
  std::vector<Float3> Corners = {
      {8, 8, 0.5f}, {16, 8, 0.5f}, {8, 16, 0.5f}, {16, 16, 0.5f}};
  std::vector<std::uint32_t> Quad = {0, 1, 2, 2, 1, 3};
  Run(statisticsCase(
      Ctx, "indexed", drawn(6, 4, 2, squareInvocations(4)), 1, NoDepth,
      [&](Frame &F) { return F.draw(Plain, TriList, Corners, 1, &Quad); }));
  Run(statisticsCase(Ctx, "indexed-16", drawn(6, 4, 2, squareInvocations(4)), 1,
                     NoDepth, [&](Frame &F) {
                       return F.draw(Plain, TriList, Corners, 1, &Quad, true);
                     }));
  Run(statisticsCase(
      Ctx, "instances", drawn(18, 12, 6, 3 * squareInvocations(4)), 1, NoDepth,
      [&](Frame &F) { return F.draw(Plain, TriList, Corners, 3, &Quad); }));
  // One triangle repeated 600 times: a batch holds 512 indices, so whole
  // triangles fill batches of 170 and the vertices are shaded in each of
  // four batches.
  std::vector<Float3> FarCorners = {
      {0, 0, Far}, {4, 0, Far}, {0, 4, Far}, {4, 4, Far}};
  std::vector<std::uint32_t> Repeated;
  for (UINT I = 0; I < 600; ++I)
    Repeated.insert(Repeated.end(), {0, 1, 2});
  Run(statisticsCase(Ctx, "batches", rejected(1800, 4 * 3, 600), 1, NoDepth,
                     [&](Frame &F) {
                       return F.draw(Plain, TriList, FarCorners, 1, &Repeated);
                     }));
  // Each instance shades its unique indices again.
  std::vector<std::uint32_t> Wide = {0, 1, 2, 2, 1, 3, 0, 1, 2};
  Run(statisticsCase(
      Ctx, "indexed-instances", rejected(18, 8, 6), 1, NoDepth,
      [&](Frame &F) { return F.draw(Plain, TriList, FarCorners, 2, &Wide); }));
  // Strip cuts drop the primitives they interrupt.
  std::vector<Float3> Strip;
  for (UINT I = 0; I < 8; ++I)
    Strip.push_back({float(I), float(I & 1), Far});
  std::vector<std::uint32_t> Cut = {0, 1, 2, 3, 0xffff, 4, 5, 6, 7};
  Shape CutShape;
  CutShape.Cut = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF;
  Run(statisticsCase(Ctx, "strip-cut", rejected(9, 8, 4), 1, NoDepth,
                     [&](Frame &F) {
                       return F.draw(CutShape, TriStrip, Strip, 1, &Cut, true);
                     }));
  Run(statisticsCase(Ctx, "strip", rejected(8, 8, 6), 1, NoDepth,
                     [&](Frame &F) { return F.draw(Plain, TriStrip, Strip); }));
  // A cut inside a list restarts the list after it.
  std::vector<std::uint32_t> ListCut = {0, 1, 0xffff, 2, 3, 4, 5, 6};
  Run(statisticsCase(
      Ctx, "list-cut", rejected(8, 3, 1), 1, NoDepth, [&](Frame &F) {
        return F.draw(CutShape, TriList, Strip, 1, &ListCut, true);
      }));
  Shape Points;
  Points.Type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
  Run(statisticsCase(Ctx, "points", rejected(5, 5, 5), 1, NoDepth,
                     [&](Frame &F) {
                       return F.draw(Points, D3D_PRIMITIVE_TOPOLOGY_POINTLIST,
                                     {Strip.begin(), Strip.begin() + 5});
                     }));
  Shape Lines;
  Lines.Type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
  Run(statisticsCase(Ctx, "line-strip", rejected(5, 5, 4), 1, NoDepth,
                     [&](Frame &F) {
                       return F.draw(Lines, D3D_PRIMITIVE_TOPOLOGY_LINESTRIP,
                                     {Strip.begin(), Strip.begin() + 5});
                     }));
  Run(statisticsCase(Ctx, "line-list", rejected(5, 4, 2), 1, NoDepth,
                     [&](Frame &F) {
                       return F.draw(Lines, D3D_PRIMITIVE_TOPOLOGY_LINELIST,
                                     {Strip.begin(), Strip.begin() + 5});
                     }));
  // Adjacency vertices are shaded too.
  std::vector<Float3> Adjacent;
  for (UINT I = 0; I < 12; ++I)
    Adjacent.push_back({float(I), float(I % 3), Far});
  Run(statisticsCase(
      Ctx, "triangle-adjacency", rejected(12, 12, 2), 1, NoDepth,
      [&](Frame &F) {
        return F.draw(Plain, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ, Adjacent);
      }));
  Run(statisticsCase(Ctx, "triangle-strip-adjacency", rejected(10, 10, 3), 1,
                     NoDepth, [&](Frame &F) {
                       return F.draw(Plain,
                                     D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ,
                                     {Adjacent.begin(), Adjacent.begin() + 10});
                     }));
  Run(statisticsCase(Ctx, "line-strip-adjacency", rejected(6, 6, 3), 1, NoDepth,
                     [&](Frame &F) {
                       return F.draw(Lines,
                                     D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ,
                                     {Adjacent.begin(), Adjacent.begin() + 6});
                     }));

  // Clipping: primitives wholly outside the viewport never reach setup,
  // culling happens after the clipper, and the near plane splits a triangle
  // into a fan.
  Run(statisticsCase(
      Ctx, "outside-viewport", rejected(6, 6, 2), 1, NoDepth,
      [&](Frame &F) { return F.draw(Plain, TriList, rect(40, 8, 48, 16)); }));
  // Without a viewport nothing is rasterized, but primitives are still
  // assembled, shaded and clipped.
  Run(statisticsCase(Ctx, "no-viewport", drawn(6, 6, 2, 0), 1, NoDepth,
                     [&](Frame &F) {
                       F->RSSetViewports(0, nullptr);
                       return F.draw(Plain, TriList, Square);
                     }));
  Run(statisticsCase(Ctx, "no-viewport-indexed", drawn(18, 12, 6, 0), 1,
                     NoDepth, [&](Frame &F) {
                       F->RSSetViewports(0, nullptr);
                       return F.draw(Plain, TriList, Corners, 3, &Quad);
                     }));
  Run(statisticsCase(Ctx, "no-viewport-strip-cut", rejected(9, 8, 4), 1,
                     NoDepth, [&](Frame &F) {
                       F->RSSetViewports(0, nullptr);
                       return F.draw(CutShape, TriStrip, Strip, 1, &Cut, true);
                     }));
  // A pipeline whose targets are not bound rasterizes nothing, but stock
  // still assembles, shades and clips its primitives.
  Shape Unbound;
  Unbound.BindTargets = false;
  Run(statisticsCase(
      Ctx, "unbound-target", drawn(6, 6, 2, squareInvocations(4)), 1, NoDepth,
      [&](Frame &F) { return F.draw(Unbound, TriList, Square); }));
  Shape Culled;
  Culled.Cull = D3D12_CULL_MODE_BACK;
  Run(statisticsCase(Ctx, "culled", drawn(6, 6, 2, 0), 1, NoDepth,
                     [&](Frame &F) {
                       auto V = Square;
                       std::swap(V[1], V[2]);
                       std::swap(V[4], V[5]);
                       return F.draw(Culled, TriList, V);
                     }));
  Shape DepthOnly;
  DepthOnly.PS = nullptr;
  DepthOnly.Target = false;
  DepthOnly.Depth = true;
  DepthOnly.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
  Run(statisticsCase(
      Ctx, "near-clip",
      [] {
        Statistics S = drawn(3, 3, 1, 0);
        S.CPrimitives = 2;
        return S;
      }(),
      1, D32,
      [&](Frame &F) {
        return F.draw(DepthOnly, TriList,
                      {{8, 8, -1.0f}, {24, 8, 0.5f}, {8, 24, 0.5f}});
      }));
  Run(statisticsCase(
      Ctx, "depth-only", drawn(6, 6, 2, 0), 1, D32,
      [&](Frame &F) { return F.draw(DepthOnly, TriList, Square); }));
  Shape UnboundDepth = DepthOnly;
  UnboundDepth.BindTargets = false;
  Run(statisticsCase(
      Ctx, "unbound-depth", drawn(6, 6, 2, 0), 1, D32,
      [&](Frame &F) { return F.draw(UnboundDepth, TriList, Square); }));
  Shape VertexOnly;
  VertexOnly.PS = nullptr;
  VertexOnly.Target = false;
  // With neither a pixel shader nor a target, nothing reaches the clipper.
  Run(statisticsCase(
      Ctx, "vertex-only",
      [] {
        Statistics S = drawn(6, 6, 2, 0);
        S.CInvocations = S.CPrimitives = 0;
        return S;
      }(),
      1, NoDepth,
      [&](Frame &F) { return F.draw(VertexOnly, TriList, Square); }));

  // Pixel shaders: invocations are counted over each primitive's whole
  // quads before depth, discard or coverage, and per pixel at MSAA unless
  // the shader runs per sample.
  Shape Tested;
  Tested.Depth = true;
  Run(statisticsCase(Ctx, "depth-fail", drawn(6, 6, 2, squareInvocations(4)), 1,
                     D32, [&](Frame &F) {
                       return F.draw(Tested, TriList,
                                     rect(8, 8, 16, 16, 0.75f));
                     }));
  Shape Early = Tested;
  Early.PS = L"EarlyPS";
  Run(statisticsCase(Ctx, "early-depth-fail", drawn(6, 6, 2, 0), 1, D32,
                     [&](Frame &F) {
                       return F.draw(Early, TriList, rect(8, 8, 16, 16, 0.75f));
                     }));
  Run(statisticsCase(Ctx, "early-depth-pass",
                     drawn(6, 6, 2, squareInvocations(4)), 1, D32,
                     [&](Frame &F) {
                       return F.draw(Early, TriList, rect(8, 8, 16, 16, 0.25f));
                     }));
  Shape Discard;
  Discard.PS = L"DiscardPS";
  Run(statisticsCase(
      Ctx, "discard", drawn(6, 6, 2, squareInvocations(4)), 1, NoDepth,
      [&](Frame &F) { return F.draw(Discard, TriList, Square); }));
  Run(statisticsCase(Ctx, "msaa", drawn(6, 6, 2, squareInvocations(4)), 4,
                     NoDepth,
                     [&](Frame &F) { return F.draw(Plain, TriList, Square); }));
  Shape PerSample;
  PerSample.PS = L"SamplePS";
  Run(statisticsCase(
      Ctx, "msaa-sample-rate", drawn(6, 6, 2, squareInvocations(4)), 4, NoDepth,
      [&](Frame &F) { return F.draw(PerSample, TriList, Square); }));

  // Geometry shaders count input primitives per instance and emitted
  // primitives; the clipper sees what they emit.
  Shape Pass;
  Pass.GS = L"PassGS";
  auto WithGS = [](Statistics S, std::uint64_t Invocations,
                   std::uint64_t Emitted) {
    S.GSInvocations = Invocations;
    S.GSPrimitives = S.CInvocations = Emitted;
    S.CPrimitives = S.PSInvocations ? Emitted : 0;
    return S;
  };
  Run(statisticsCase(
      Ctx, "gs", WithGS(drawn(6, 6, 2, squareInvocations(4)), 2, 2), 1, NoDepth,
      [&](Frame &F) { return F.draw(Pass, TriList, Square); }));
  Shape Twice;
  Twice.GS = L"TwiceGS";
  Run(statisticsCase(
      Ctx, "gs-strips", WithGS(rejected(6, 6, 2), 2, 4), 1, NoDepth,
      [&](Frame &F) { return F.draw(Twice, TriList, rect(0, 0, 4, 4, Far)); }));
  Shape StripGS;
  StripGS.GS = L"StripGS";
  Run(statisticsCase(Ctx, "gs-strip", WithGS(rejected(6, 6, 2), 2, 4), 1,
                     NoDepth, [&](Frame &F) {
                       return F.draw(StripGS, TriList, rect(0, 0, 4, 4, Far));
                     }));
  Shape Inst;
  Inst.GS = L"InstGS";
  Run(statisticsCase(
      Ctx, "gs-instances", WithGS(rejected(6, 6, 2), 6, 4), 1, NoDepth,
      [&](Frame &F) { return F.draw(Inst, TriList, rect(0, 0, 4, 4, Far)); }));
  Shape None;
  None.GS = L"NoneGS";
  Run(statisticsCase(
      Ctx, "gs-none", WithGS(rejected(6, 6, 2), 2, 0), 1, NoDepth,
      [&](Frame &F) { return F.draw(None, TriList, rect(0, 0, 4, 4, Far)); }));
  Shape Adj;
  Adj.GS = L"AdjGS";
  Run(statisticsCase(
      Ctx, "gs-adjacency", WithGS(rejected(12, 12, 2), 2, 2), 1, NoDepth,
      [&](Frame &F) {
        return F.draw(Adj, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ, Adjacent);
      }));

  // Tessellation: one hull invocation per patch, one domain invocation per
  // domain point (7 for integer factor 2), and the clipper sees the
  // tessellated triangles.
  Shape Tess;
  Tess.HS = L"TriHS";
  Tess.DS = L"TriDS";
  Tess.Type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
  Run(statisticsCase(
      Ctx, "tessellation",
      [] {
        Statistics S = rejected(6, 6, 2);
        S.HSInvocations = 2;
        S.DSInvocations = 2 * 6 * 3;
        S.CInvocations = 2 * 6;
        return S;
      }(),
      1, NoDepth,
      [&](Frame &F) {
        return F.draw(Tess, D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST,
                      rect(0, 0, 4, 4, Far));
      }));
  Shape TessGS = Tess;
  TessGS.GS = L"TwiceGS";
  Run(statisticsCase(
      Ctx, "tessellation-gs",
      [] {
        Statistics S = rejected(3, 3, 1);
        S.HSInvocations = 1;
        S.DSInvocations = 6 * 3;
        S.GSInvocations = 6;
        S.GSPrimitives = S.CInvocations = 12;
        return S;
      }(),
      1, NoDepth,
      [&](Frame &F) {
        return F.draw(TessGS, D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST,
                      {{0, 0, Far}, {4, 0, Far}, {0, 4, Far}});
      }));
  return Status;
}

/// Statistics accumulate over several draws and are independent of other
/// slots, and compute dispatches are not counted by graphics fields.
HRESULT statisticsSlotsCase(Context &Ctx) {
  Frame F(Ctx);
  ComPtr<ID3D12QueryHeap> Heap;
  HRESULT Result = F.begin();
  if (SUCCEEDED(Result))
    Result = F.queryHeap(D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, 2, Heap);
  if (FAILED(Result))
    return pass("statistics slots", Result);
  Shape Plain;
  constexpr auto List = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
  F->BeginQuery(Heap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
  Result = F.draw(Plain, List, rect(0, 0, 4, 4));
  F->BeginQuery(Heap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 1);
  if (SUCCEEDED(Result))
    Result = F.draw(Plain, List, rect(8, 8, 16, 16));
  F->EndQuery(Heap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
  if (SUCCEEDED(Result))
    Result = F.draw(Plain, List, rect(0, 0, 2, 2));
  F->EndQuery(Heap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 1);
  std::vector<std::uint8_t> Bytes;
  if (SUCCEEDED(Result))
    Result = F.resolve(Heap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0, 2,
                       sizeof(Statistics), Bytes);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (FAILED(Result))
    return pass("statistics slots", Result);
  Statistics First =
      drawn(12, 12, 4, squareInvocations(2) + squareInvocations(4));
  Statistics Second =
      drawn(12, 12, 4, squareInvocations(4) + squareInvocations(1));
  std::vector<std::uint64_t> Want(22);
  std::memcpy(Want.data(), &First, sizeof(First));
  std::memcpy(Want.data() + 11, &Second, sizeof(Second));
  return compareWords("statistics slots", words(Bytes), Want);
}

// --- Predication. ---

struct Fill {
  UINT X0, Y0, X1, Y1;
  std::uint32_t Value;
};

/// Checks every pixel of \p Pixels holds the value of the last of \p Fills
/// covering it, or \p Outside.
HRESULT compareFills(const std::string &Name,
                     const std::vector<std::uint32_t> &Pixels,
                     const std::vector<Fill> &Fills,
                     std::uint32_t Outside = Black) {
  UINT Bad = 0;
  for (UINT Y = 0; Y < Size; ++Y)
    for (UINT X = 0; X < Size; ++X) {
      std::uint32_t Want = Outside;
      for (const Fill &F : Fills)
        if (X >= F.X0 && X < F.X1 && Y >= F.Y0 && Y < F.Y1)
          Want = F.Value;
      std::uint32_t Got = Pixels[Y * Size + X];
      if (Got != Want && !Bad++)
        std::fprintf(stderr, "%s: pixel (%u, %u) got 0x%08x want 0x%08x\n",
                     Name.c_str(), X, Y, Got, Want);
    }
  return pass(Name, Bad ? E_FAIL : S_OK);
}

/// Predicate values at offsets 0, 8 and 16: zero, one and a value whose
/// only set bit is in the high word.
const std::vector<std::uint64_t> PredicateValues = {0, 1, 1ull << 40};

bool predicated(UINT Slot, D3D12_PREDICATION_OP Op) {
  bool Zero = PredicateValues[Slot] == 0;
  return Op == D3D12_PREDICATION_OP_EQUAL_ZERO ? Zero : !Zero;
}

const char *opName(D3D12_PREDICATION_OP Op) {
  return Op == D3D12_PREDICATION_OP_EQUAL_ZERO ? "equal-zero"
                                               : "not-equal-zero";
}

HRESULT predicatedDrawCases(Context &Ctx) {
  HRESULT Status = S_OK;
  Shape Plain;
  for (bool Indexed : {false, true})
    for (UINT Slot = 0; Slot < 3; ++Slot)
      for (auto Op : {D3D12_PREDICATION_OP_EQUAL_ZERO,
                      D3D12_PREDICATION_OP_NOT_EQUAL_ZERO}) {
        std::string Name = std::string("predicated ") +
                           (Indexed ? "indexed draw " : "draw ") + opName(Op) +
                           " value " + std::to_string(Slot);
        Frame F(Ctx);
        ComPtr<ID3D12Resource> Predicate;
        std::vector<std::uint32_t> Pixels;
        HRESULT Result = F.begin();
        if (SUCCEEDED(Result))
          Result = F.predicate(PredicateValues, Predicate);
        std::vector<Float3> Corners = {
            {8, 8, 0.5f}, {16, 8, 0.5f}, {8, 16, 0.5f}, {16, 16, 0.5f}};
        std::vector<std::uint32_t> Quad = {0, 1, 2, 2, 1, 3};
        if (SUCCEEDED(Result)) {
          F->SetPredication(Predicate.Get(), Slot * 8, Op);
          Result = Indexed ? F.draw(Plain, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST,
                                    Corners, 1, &Quad)
                           : F.draw(Plain, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST,
                                    rect(8, 8, 16, 16));
          // Unpredicated again: the readback copy runs.
          F->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
        }
        Shape Second;
        Second.PS = L"GreenPS";
        if (SUCCEEDED(Result))
          Result = F.draw(Second, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST,
                          rect(24, 24, 32, 32));
        if (SUCCEEDED(Result))
          Result = F.readTarget(Pixels);
        if (SUCCEEDED(Result))
          Result = F.submit();
        if (FAILED(Result)) {
          Status = pass(Name, Result);
          continue;
        }
        // The unpredicated second draw always lands.
        bool Skipped = predicated(Slot, Op);
        if (FAILED(compareFills(Name, Pixels,
                                {{8, 8, 16, 16, Skipped ? Black : Red},
                                 {24, 24, 32, 32, Green}})))
          Status = E_FAIL;
      }
  return Status;
}

HRESULT predicatedClearCases(Context &Ctx) {
  HRESULT Status = S_OK;
  for (UINT Slot = 0; Slot < 3; ++Slot)
    for (auto Op : {D3D12_PREDICATION_OP_EQUAL_ZERO,
                    D3D12_PREDICATION_OP_NOT_EQUAL_ZERO}) {
      std::string Suffix =
          std::string(opName(Op)) + " value " + std::to_string(Slot);
      Frame F(Ctx);
      ComPtr<ID3D12Resource> Predicate;
      std::vector<std::uint32_t> Pixels;
      std::vector<float> Depth;
      HRESULT Result = F.begin(1, DXGI_FORMAT_D32_FLOAT, 0.5f);
      if (SUCCEEDED(Result))
        Result = F.predicate(PredicateValues, Predicate);
      if (SUCCEEDED(Result)) {
        F->SetPredication(Predicate.Get(), Slot * 8, Op);
        const float Blue4[4] = {0, 0, 1, 1};
        D3D12_RECT Rect{4, 4, 12, 12};
        F->ClearRenderTargetView(F.rtv(), Blue4, 1, &Rect);
        F->ClearDepthStencilView(F.dsv(), D3D12_CLEAR_FLAG_DEPTH, 0.25f, 0, 1,
                                 &Rect);
        F->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
        Result = F.readTarget(Pixels);
      }
      if (SUCCEEDED(Result))
        Result = F.readDepth(Depth);
      if (SUCCEEDED(Result))
        Result = F.submit();
      if (FAILED(Result)) {
        Status = pass("predicated clear " + Suffix, Result);
        continue;
      }
      bool Skipped = predicated(Slot, Op);
      if (FAILED(compareFills("predicated render-target clear " + Suffix,
                              Pixels,
                              {{4, 4, 12, 12, Skipped ? Black : Blue}})))
        Status = E_FAIL;
      std::vector<std::uint32_t> DepthBits(Depth.size());
      std::memcpy(DepthBits.data(), Depth.data(), Depth.size() * 4);
      float Quarter = 0.25f, Half = 0.5f;
      std::uint32_t QuarterBits, HalfBits;
      std::memcpy(&QuarterBits, &Quarter, 4);
      std::memcpy(&HalfBits, &Half, 4);
      if (FAILED(compareFills(
              "predicated depth clear " + Suffix, DepthBits,
              {{4, 4, 12, 12, Skipped ? HalfBits : QuarterBits}}, HalfBits)))
        Status = E_FAIL;
    }
  return Status;
}

HRESULT predicatedResolveCases(Context &Ctx) {
  HRESULT Status = S_OK;
  for (UINT Slot = 0; Slot < 3; ++Slot)
    for (auto Op : {D3D12_PREDICATION_OP_EQUAL_ZERO,
                    D3D12_PREDICATION_OP_NOT_EQUAL_ZERO}) {
      std::string Name = std::string("predicated resolve ") + opName(Op) +
                         " value " + std::to_string(Slot);
      Frame F(Ctx);
      ComPtr<ID3D12Resource> Predicate, Source;
      std::vector<std::uint32_t> Pixels;
      HRESULT Result = F.begin();
      if (SUCCEEDED(Result))
        Result = F.predicate(PredicateValues, Predicate);
      if (SUCCEEDED(Result))
        Result = F.texture(DXGI_FORMAT_R8G8B8A8_UNORM, 4,
                           D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                           D3D12_RESOURCE_STATE_RENDER_TARGET, Source);
      if (FAILED(Result)) {
        Status = pass(Name, Result);
        continue;
      }
      ComPtr<ID3D12DescriptorHeap> Heap;
      D3D12_DESCRIPTOR_HEAP_DESC HeapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
      Result = check("Create RTV heap", Ctx.Device->CreateDescriptorHeap(
                                            &HeapDesc, IID_PPV_ARGS(&Heap)));
      if (FAILED(Result)) {
        Status = pass(Name, Result);
        continue;
      }
      auto RTV = Heap->GetCPUDescriptorHandleForHeapStart();
      Ctx.Device->CreateRenderTargetView(Source.Get(), nullptr, RTV);
      const float Green4[4] = {0, 1, 0, 1};
      F->ClearRenderTargetView(RTV, Green4, 0, nullptr);
      F.transition(Source.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                   D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
      F.transition(F.target(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                   D3D12_RESOURCE_STATE_RESOLVE_DEST);
      F->SetPredication(Predicate.Get(), Slot * 8, Op);
      F->ResolveSubresource(F.target(), 0, Source.Get(), 0,
                            DXGI_FORMAT_R8G8B8A8_UNORM);
      F->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
      F.transition(F.target(), D3D12_RESOURCE_STATE_RESOLVE_DEST,
                   D3D12_RESOURCE_STATE_RENDER_TARGET);
      F.keep(Source);
      Result = F.readTarget(Pixels);
      if (SUCCEEDED(Result))
        Result = F.submit();
      if (FAILED(Result)) {
        Status = pass(Name, Result);
        continue;
      }
      if (FAILED(compareFills(
              Name, Pixels,
              {{0, 0, Size, Size, predicated(Slot, Op) ? Black : Green}})))
        Status = E_FAIL;
    }
  return Status;
}

/// The occlusion-culling pattern: resolved occlusion results of a visible
/// and a hidden proxy predicate the real draws.
HRESULT occlusionCullingCases(Context &Ctx) {
  HRESULT Status = S_OK;
  for (auto Type :
       {D3D12_QUERY_TYPE_OCCLUSION, D3D12_QUERY_TYPE_BINARY_OCCLUSION}) {
    std::string Name =
        std::string("predicated occlusion culling ") +
        (Type == D3D12_QUERY_TYPE_OCCLUSION ? "occlusion" : "binary");
    Frame F(Ctx);
    ComPtr<ID3D12QueryHeap> Heap;
    ComPtr<ID3D12Resource> Results;
    std::vector<std::uint32_t> Pixels;
    HRESULT Result = F.begin(1, DXGI_FORMAT_D32_FLOAT, 0.5f);
    if (SUCCEEDED(Result))
      Result = F.queryHeap(D3D12_QUERY_HEAP_TYPE_OCCLUSION, 2, Heap);
    if (SUCCEEDED(Result))
      Result = createBuffer(Ctx.Device, D3D12_HEAP_TYPE_DEFAULT, 16,
                            D3D12_RESOURCE_STATE_COPY_DEST, Results);
    if (FAILED(Result)) {
      Status = pass(Name, Result);
      continue;
    }
    // Proxies test depth without writing color or depth.
    Shape Proxy;
    Proxy.Depth = true;
    Proxy.DepthWrite = false;
    Proxy.PS = nullptr;
    Proxy.Target = false;
    constexpr auto List = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    F->BeginQuery(Heap.Get(), Type, 0);
    Result = F.draw(Proxy, List, rect(0, 0, 8, 8, 0.25f));
    F->EndQuery(Heap.Get(), Type, 0);
    F->BeginQuery(Heap.Get(), Type, 1);
    if (SUCCEEDED(Result))
      Result = F.draw(Proxy, List, rect(16, 16, 24, 24, 0.75f));
    F->EndQuery(Heap.Get(), Type, 1);
    F->ResolveQueryData(Heap.Get(), Type, 0, 2, Results.Get(), 0);
    F.transition(Results.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                 D3D12_RESOURCE_STATE_PREDICATION);
    Shape Real;
    Real.Depth = true;
    Real.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    F->SetPredication(Results.Get(), 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    if (SUCCEEDED(Result))
      Result = F.draw(Real, List, rect(0, 0, 8, 8));
    F->SetPredication(Results.Get(), 8, D3D12_PREDICATION_OP_EQUAL_ZERO);
    if (SUCCEEDED(Result))
      Result = F.draw(Real, List, rect(16, 16, 24, 24));
    // The inverse predicate draws only what the hidden proxy culled.
    Shape Fallback = Real;
    Fallback.PS = L"GreenPS";
    F->SetPredication(Results.Get(), 8, D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
    if (SUCCEEDED(Result))
      Result = F.draw(Fallback, List, rect(16, 0, 24, 8));
    F->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    F.keep(Results);
    if (SUCCEEDED(Result))
      Result = F.readTarget(Pixels);
    if (SUCCEEDED(Result))
      Result = F.submit();
    if (FAILED(Result)) {
      Status = pass(Name, Result);
      continue;
    }
    if (FAILED(compareFills(Name, Pixels,
                            {{0, 0, 8, 8, Red}, {16, 0, 24, 8, Green}})))
      Status = E_FAIL;
  }
  return Status;
}

/// A query around a predicated-away draw still completes, with nothing
/// counted.
HRESULT predicatedQueryCase(Context &Ctx) {
  Frame F(Ctx);
  ComPtr<ID3D12Resource> Predicate;
  ComPtr<ID3D12QueryHeap> Occlusion, Stats;
  HRESULT Result = F.begin();
  if (SUCCEEDED(Result))
    Result = F.predicate(PredicateValues, Predicate);
  if (SUCCEEDED(Result))
    Result = F.queryHeap(D3D12_QUERY_HEAP_TYPE_OCCLUSION, 1, Occlusion);
  if (SUCCEEDED(Result))
    Result = F.queryHeap(D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, 1, Stats);
  if (FAILED(Result))
    return pass("predicated queries", Result);
  F->SetPredication(Predicate.Get(), 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
  F->BeginQuery(Occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0);
  F->BeginQuery(Stats.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
  Shape Plain;
  Result =
      F.draw(Plain, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, rect(8, 8, 16, 16));
  F->EndQuery(Stats.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
  F->EndQuery(Occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0);
  F->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
  std::vector<std::uint8_t> Samples, Pipeline;
  if (SUCCEEDED(Result))
    Result = F.resolve(Occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0, 1, 8,
                       Samples);
  if (SUCCEEDED(Result))
    Result = F.resolve(Stats.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0, 1,
                       sizeof(Statistics), Pipeline);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (FAILED(Result))
    return pass("predicated queries", Result);
  std::vector<std::uint64_t> Got = words(Samples);
  for (std::uint64_t W : words(Pipeline))
    Got.push_back(W);
  return compareWords("predicated queries", Got,
                      std::vector<std::uint64_t>(12, 0));
}

HRESULT exercisePredication(Context &Ctx) {
  HRESULT Result = S_OK;
  for (auto Case :
       {predicatedDrawCases, predicatedClearCases, predicatedResolveCases,
        occlusionCullingCases, predicatedQueryCase})
    if (FAILED(Case(Ctx)))
      Result = E_FAIL;
  return Result;
}
} // namespace

bool isGraphicsQueryMode(const wchar_t *Mode) {
  for (const wchar_t *Name :
       {L"occlusion-queries", L"pipeline-statistics", L"predicated-draws"})
    if (std::wcscmp(Mode, Name) == 0)
      return true;
  return false;
}

HRESULT exerciseGraphicsQuery(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                              const wchar_t *Mode, const wchar_t *Prefix) {
  Context Ctx;
  Ctx.Device = Device;
  Ctx.Queue = Queue;
  Ctx.Prefix = Prefix;
  D3D12_ROOT_SIGNATURE_DESC Desc{};
  Desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
  ComPtr<ID3DBlob> Blob, Error;
  HRESULT Result =
      check("Serialize query root",
            D3D12SerializeRootSignature(&Desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                        &Blob, &Error));
  if (SUCCEEDED(Result))
    Result = check("Create query root",
                   Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                               Blob->GetBufferSize(),
                                               IID_PPV_ARGS(&Ctx.Root)));
  if (FAILED(Result))
    return Result;
  if (std::wcscmp(Mode, L"occlusion-queries") == 0) {
    Result = exerciseOcclusion(Ctx);
    if (FAILED(occlusionListsCase(Ctx)))
      Result = E_FAIL;
  } else if (std::wcscmp(Mode, L"pipeline-statistics") == 0) {
    Result = exerciseStatistics(Ctx);
    if (FAILED(statisticsSlotsCase(Ctx)))
      Result = E_FAIL;
  } else
    Result = exercisePredication(Ctx);
  return Result;
}
