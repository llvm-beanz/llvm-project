//===- WarpGraphicsMeshProbe.cpp - Mesh and amplification shader probes ---===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Public-API checks of mesh and amplification shaders, group E of the W4
// acceptance list, shared by the owned and stock WARP probes: DispatchMesh,
// payloads, per-primitive attributes, SV_ViewID, ExecuteIndirect, bundles,
// predication, PIPELINE_STATISTICS1, culling, empty output, dispatch limits
// and pipeline libraries. The fixtures in GraphicsMesh.hlsl draw
// pixel-aligned rectangles, so every expected image and count comes from an
// analytic model that stock WARP also satisfies.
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

bool isGraphicsMeshMode(const wchar_t *Mode);
HRESULT exerciseGraphicsMesh(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                             const wchar_t *Mode, const wchar_t *Prefix);
HRESULT queryAdmissionCapacity(ID3D12Device *Device, UINT &Count, UINT Limit);
HRESULT measureQuerySlotBytes(ID3D12Device *Device, UINT &SlotBytes);

namespace {
constexpr UINT Size = 32;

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

bool ownedDriver() {
  return GetModuleHandleW(L"feme_warp_runtime.dll") ||
         GetModuleHandleW(L"feme_warp_compiler.dll");
}

using Color = std::array<float, 4>;
constexpr Color Black{0, 0, 0, 0};
// An expected pixel whose value is not checked.
constexpr Color Any{-1, -1, -1, -1};

// palette() in GraphicsMesh.hlsl.
Color palette(UINT I) {
  return {(I & 1) ? 1.0f : 0.25f, (I & 2) ? 1.0f : 0.5f, (I & 4) ? 1.0f : 0.0f,
          1.0f};
}

// The expected contents of one 32x32 render-target slice.
struct Canvas {
  std::vector<Color> Pixels = std::vector<Color>(Size * Size, Black);
  // Fills the pixels whose centres lie in [X0, X1) x [Y0, Y1).
  void fill(int X0, int Y0, int X1, int Y1, const Color &C) {
    for (int Y = std::max(Y0, 0); Y < std::min(Y1, int(Size)); ++Y)
      for (int X = std::max(X0, 0); X < std::min(X1, int(Size)); ++X)
        Pixels[Y * Size + X] = C;
  }
  // A square split into the fixtures' triangles (0, 1, 2) and (1, 3, 2):
  // the shared diagonal is the right edge of the first, so the top-left rule
  // gives its pixels to the second.
  void square(int X0, int Y0, int N, const std::function<Color(int)> &Of) {
    for (int J = 0; J < N; ++J)
      for (int I = 0; I < N; ++I)
        fill(X0 + I, Y0 + J, X0 + I + 1, Y0 + J + 1, Of(I + J >= N - 1));
  }
};

// One copied-back subresource with tightly packed rows.
struct Plane {
  std::vector<unsigned char> Bytes;
  UINT Width = 0, Height = 0;
  UINT64 RowBytes = 0;
  Color color(UINT X, UINT Y) const {
    Color Value;
    std::memcpy(&Value, Bytes.data() + Y * RowBytes + X * sizeof(Color),
                sizeof(Color));
    return Value;
  }
  UINT word(UINT I) const {
    UINT Value;
    std::memcpy(&Value, Bytes.data() + I * 4, 4);
    return Value;
  }
};

// Counts mismatches and prints the first few.
struct Checker {
  std::string Name;
  unsigned Mismatches = 0;
  template <typename... Args> void fail(const char *Format, Args... Values) {
    if (++Mismatches <= 8) {
      std::fprintf(stderr, "%s: ", Name.c_str());
      std::fprintf(stderr, Format, Values...);
      std::fprintf(stderr, "\n");
    }
  }
  void image(const Plane &Got, const Canvas &Want, const char *What = "") {
    for (UINT Y = 0; Y < Size; ++Y)
      for (UINT X = 0; X < Size; ++X) {
        Color W = Want.Pixels[Y * Size + X], G = Got.color(X, Y);
        if (W != G && W != Any)
          fail("%s(%u,%u) got (%g %g %g %g) expected (%g %g %g %g)", What, X, Y,
               G[0], G[1], G[2], G[3], W[0], W[1], W[2], W[3]);
      }
  }
  void value(const char *What, UINT64 Got, UINT64 Want) {
    if (Got != Want)
      fail("%s got %llu expected %llu", What, Got, Want);
  }
  HRESULT result(HRESULT Status = S_OK) {
    if (Mismatches)
      std::fprintf(stderr, "%s: %u mismatches\n", Name.c_str(), Mismatches);
    return pass(Name, FAILED(Status) ? Status : Mismatches ? E_FAIL : S_OK);
  }
};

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
  if (SUCCEEDED(Result) && WaitForSingleObject(Event, 300000) != WAIT_OBJECT_0)
    Result = E_FAIL;
  CloseHandle(Event);
  if (SUCCEEDED(Result) && Fence->GetCompletedValue() != 1)
    Result = E_FAIL;
  return check("Wait for mesh queue", Result);
}

HRESULT createBuffer(ID3D12Device *Device, D3D12_HEAP_TYPE Heap, UINT64 Bytes,
                     D3D12_RESOURCE_STATES State, ComPtr<ID3D12Resource> &Out,
                     D3D12_RESOURCE_FLAGS Flags = D3D12_RESOURCE_FLAG_NONE) {
  D3D12_HEAP_PROPERTIES Properties{Heap};
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Desc.Width = Bytes;
  Desc.Height = 1;
  Desc.DepthOrArraySize = 1;
  Desc.MipLevels = 1;
  Desc.SampleDesc.Count = 1;
  Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  Desc.Flags = Flags;
  return Device->CreateCommittedResource(&Properties, D3D12_HEAP_FLAG_NONE,
                                         &Desc, State, nullptr,
                                         IID_PPV_ARGS(&Out));
}

// A pipeline state stream; each subobject is pointer aligned, like
// CD3DX12_PIPELINE_STATE_STREAM_SUBOBJECT.
class Stream {
public:
  template <typename T>
  void add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, const T &Value) {
    size_t Start = Bytes.size();
    size_t Offset = (Start + sizeof(Type) + alignof(T) - 1) & ~(alignof(T) - 1);
    size_t End = (Offset + sizeof(T) + 7) & ~size_t(7);
    Bytes.resize(End);
    std::memcpy(Bytes.data() + Start, &Type, sizeof(Type));
    std::memcpy(Bytes.data() + Offset, &Value, sizeof(T));
  }
  D3D12_PIPELINE_STATE_STREAM_DESC desc() {
    Storage.assign((Bytes.size() + 7) / 8, 0);
    std::memcpy(Storage.data(), Bytes.data(), Bytes.size());
    return {Bytes.size(), Storage.data()};
  }

private:
  std::vector<unsigned char> Bytes;
  std::vector<std::uint64_t> Storage;
};

struct PipelineShape {
  const wchar_t *AS = nullptr;
  const wchar_t *MS = L"RectMS";
  const wchar_t *PS = L"ColorPS";
  const D3D12_VIEW_INSTANCING_DESC *ViewInstancing = nullptr;
  // A cached blob to create the pipeline from.
  D3D12_CACHED_PIPELINE_STATE Cached{};
};

struct Context {
  ID3D12Device *Device = nullptr;
  ID3D12CommandQueue *Queue = nullptr;
  // A root UAV at u0 and four root constants at b0, visible to every stage.
  ComPtr<ID3D12RootSignature> Root;
  std::wstring Prefix;
  std::deque<std::vector<unsigned char>> Blobs;

  // Loads <Prefix>-<Entry>.dxil.
  HRESULT shader(const wchar_t *Entry, D3D12_SHADER_BYTECODE &Out) {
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

  HRESULT init() {
    D3D12_ROOT_PARAMETER Params[2]{};
    Params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    Params[0].Descriptor = {0, 0};
    Params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    Params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    Params[1].Constants = {0, 0, 4};
    Params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC Desc{2, Params};
    ComPtr<ID3DBlob> Blob, Error;
    HRESULT Result =
        check("Serialize mesh root",
              D3D12SerializeRootSignature(&Desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                          &Blob, &Error));
    if (FAILED(Result))
      return Result;
    return check("Create mesh root",
                 Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                             Blob->GetBufferSize(),
                                             IID_PPV_ARGS(&Root)));
  }

  HRESULT stream(const PipelineShape &Shape, Stream &S) {
    D3D12_SHADER_BYTECODE AS{}, MS{}, PS{};
    HRESULT Result = shader(Shape.MS, MS);
    if (SUCCEEDED(Result) && Shape.AS)
      Result = shader(Shape.AS, AS);
    if (SUCCEEDED(Result) && Shape.PS)
      Result = shader(Shape.PS, PS);
    if (FAILED(Result))
      return Result;
    D3D12_BLEND_DESC Blend{};
    for (auto &Target : Blend.RenderTarget) {
      Target.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
      Target.SrcBlend = Target.SrcBlendAlpha = D3D12_BLEND_ONE;
      Target.DestBlend = Target.DestBlendAlpha = D3D12_BLEND_ZERO;
      Target.BlendOp = Target.BlendOpAlpha = D3D12_BLEND_OP_ADD;
      Target.LogicOp = D3D12_LOGIC_OP_NOOP;
    }
    D3D12_RASTERIZER_DESC Raster{};
    Raster.FillMode = D3D12_FILL_MODE_SOLID;
    Raster.CullMode = D3D12_CULL_MODE_NONE;
    Raster.DepthClipEnable = TRUE;
    D3D12_DEPTH_STENCIL_DESC1 Depth{};
    D3D12_RT_FORMAT_ARRAY Formats{};
    Formats.NumRenderTargets = 1;
    Formats.RTFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, Root.Get());
    if (AS.pShaderBytecode)
      S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS, AS);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, MS);
    if (PS.pShaderBytecode)
      S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, PS);
    if (Shape.ViewInstancing)
      S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING,
            *Shape.ViewInstancing);
    if (Shape.Cached.pCachedBlob)
      S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO, Shape.Cached);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, Blend);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, UINT_MAX);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, Raster);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1, Depth);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, Formats);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT,
          DXGI_FORMAT_UNKNOWN);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC,
          DXGI_SAMPLE_DESC{1, 0});
    // Mesh pipelines ignore the topology type, but the D3D12 runtime's
    // pipeline library only matches a mesh pipeline whose stream names it.
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY,
          D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
    return S_OK;
  }

  HRESULT pipeline(const PipelineShape &Shape,
                   ComPtr<ID3D12PipelineState> &Out) {
    Stream S;
    ComPtr<ID3D12Device2> Device2;
    HRESULT Result = stream(Shape, S);
    if (SUCCEEDED(Result))
      Result = check("Query ID3D12Device2",
                     Device->QueryInterface(IID_PPV_ARGS(&Device2)));
    D3D12_PIPELINE_STATE_STREAM_DESC Desc = S.desc();
    if (SUCCEEDED(Result))
      Result = check("Create mesh pipeline",
                     Device2->CreatePipelineState(&Desc, IID_PPV_ARGS(&Out)));
    return Result;
  }
};

// One recorded direct list: a cleared R32G32B32A32 render target of one or
// more slices, a zeroed 256-byte counter UAV at u0, and readbacks.
class Frame {
public:
  explicit Frame(Context &Ctx) : Ctx(Ctx) {}

  HRESULT begin(UINT Slices = 1) {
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
    D3D12_HEAP_PROPERTIES Default{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC Desc{};
    Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    Desc.Width = Desc.Height = Size;
    Desc.DepthOrArraySize = UINT16(Slices);
    Desc.MipLevels = 1;
    Desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    Desc.SampleDesc.Count = 1;
    Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (SUCCEEDED(Result))
      Result = check(
          "Create render target",
          Device->CreateCommittedResource(&Default, D3D12_HEAP_FLAG_NONE, &Desc,
                                          D3D12_RESOURCE_STATE_RENDER_TARGET,
                                          nullptr, IID_PPV_ARGS(&Target)));
    if (SUCCEEDED(Result))
      Result = check("Create counter UAV",
                     createBuffer(Device, D3D12_HEAP_TYPE_DEFAULT, 256,
                                  D3D12_RESOURCE_STATE_COPY_DEST, Counters,
                                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
    ComPtr<ID3D12Resource> Zero;
    if (SUCCEEDED(Result))
      Result = upload(std::vector<UINT>(64, 0), Zero);
    if (FAILED(Result))
      return Result;
    List->CopyBufferRegion(Counters.Get(), 0, Zero.Get(), 0, 256);
    transition(Counters.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    RTV = RTVs->GetCPUDescriptorHandleForHeapStart();
    D3D12_RENDER_TARGET_VIEW_DESC View{};
    View.Format = Desc.Format;
    View.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
    View.Texture2DArray.ArraySize = Slices;
    Device->CreateRenderTargetView(Target.Get(), &View, RTV);
    const float Clear[4] = {0, 0, 0, 0};
    List->ClearRenderTargetView(RTV, Clear, 0, nullptr);
    List->OMSetRenderTargets(1, &RTV, FALSE, nullptr);
    List->SetGraphicsRootSignature(Ctx.Root.Get());
    List->SetGraphicsRootUnorderedAccessView(0,
                                             Counters->GetGPUVirtualAddress());
    D3D12_VIEWPORT Viewport{0, 0, float(Size), float(Size), 0, 1};
    D3D12_RECT Scissor{0, 0, LONG(Size), LONG(Size)};
    List->RSSetViewports(1, &Viewport);
    List->RSSetScissorRects(1, &Scissor);
    return S_OK;
  }

  // Sets the four root constants at b0.
  void constants(UINT X, UINT Y = 0, UINT Z = 0, UINT W = 0) {
    const UINT Values[4] = {X, Y, Z, W};
    List->SetGraphicsRoot32BitConstants(1, 4, Values, 0);
  }

  // Creates an upload buffer holding \p Words.
  HRESULT upload(const std::vector<UINT> &Words, ComPtr<ID3D12Resource> &Out) {
    UINT64 Bytes = Words.size() * 4;
    HRESULT Result = check(
        "Create upload", createBuffer(Ctx.Device, D3D12_HEAP_TYPE_UPLOAD, Bytes,
                                      D3D12_RESOURCE_STATE_GENERIC_READ, Out));
    void *Mapped = nullptr;
    D3D12_RANGE Empty{0, 0};
    if (SUCCEEDED(Result))
      Result = check("Map upload", Out->Map(0, &Empty, &Mapped));
    if (FAILED(Result))
      return Result;
    std::memcpy(Mapped, Words.data(), size_t(Bytes));
    Out->Unmap(0, nullptr);
    Keep.push_back(Out);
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

  // Records a copy of one subresource; \p Out is filled by submit().
  HRESULT read(ID3D12Resource *Resource, UINT Subresource, Plane &Out) {
    D3D12_RESOURCE_DESC Desc = Resource->GetDesc();
    Readback Entry;
    UINT64 Total = 0;
    Ctx.Device->GetCopyableFootprints(&Desc, Subresource, 1, 0,
                                      &Entry.Footprint, &Entry.Rows,
                                      &Entry.RowBytes, &Total);
    HRESULT Result =
        check("Create readback",
              createBuffer(Ctx.Device, D3D12_HEAP_TYPE_READBACK, Total,
                           D3D12_RESOURCE_STATE_COPY_DEST, Entry.Buffer));
    if (FAILED(Result))
      return Result;
    D3D12_TEXTURE_COPY_LOCATION Dst{Entry.Buffer.Get(),
                                    D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    Dst.PlacedFootprint = Entry.Footprint;
    D3D12_TEXTURE_COPY_LOCATION Src{Resource,
                                    D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    Src.SubresourceIndex = Subresource;
    List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
    Entry.Out = &Out;
    Reads.push_back(std::move(Entry));
    return S_OK;
  }

  // Records a copy of a whole buffer in \p State; \p Out is filled by
  // submit() as one row.
  HRESULT readBuffer(ID3D12Resource *Resource, D3D12_RESOURCE_STATES State,
                     Plane &Out) {
    UINT64 Bytes = Resource->GetDesc().Width;
    Readback Entry;
    HRESULT Result =
        check("Create buffer readback",
              createBuffer(Ctx.Device, D3D12_HEAP_TYPE_READBACK, Bytes,
                           D3D12_RESOURCE_STATE_COPY_DEST, Entry.Buffer));
    if (FAILED(Result))
      return Result;
    if (State != D3D12_RESOURCE_STATE_COPY_SOURCE)
      transition(Resource, State, D3D12_RESOURCE_STATE_COPY_SOURCE);
    List->CopyBufferRegion(Entry.Buffer.Get(), 0, Resource, 0, Bytes);
    Entry.Footprint.Footprint.Width = UINT(Bytes / 4);
    Entry.Footprint.Footprint.RowPitch = UINT(Bytes);
    Entry.Rows = 1;
    Entry.RowBytes = Bytes;
    Entry.Out = &Out;
    Reads.push_back(std::move(Entry));
    return S_OK;
  }

  // Copies back every render-target slice and the counters.
  HRESULT readAll(std::vector<Plane> &Slices, Plane &CounterOut) {
    transition(Target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
    Slices.resize(Target->GetDesc().DepthOrArraySize);
    HRESULT Result = S_OK;
    for (UINT S = 0; S < Slices.size() && SUCCEEDED(Result); ++S)
      Result = read(Target.Get(), S, Slices[S]);
    if (SUCCEEDED(Result))
      Result = readBuffer(Counters.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                          CounterOut);
    return Result;
  }

  HRESULT submit() {
    HRESULT Result = check("Close mesh list", List->Close());
    if (FAILED(Result))
      return Result;
    ID3D12CommandList *Lists[] = {List.Get()};
    Ctx.Queue->ExecuteCommandLists(1, Lists);
    Result = waitForQueue(Ctx.Device, Ctx.Queue);
    if (SUCCEEDED(Result))
      Result = check("Device health", Ctx.Device->GetDeviceRemovedReason());
    for (auto &Entry : Reads) {
      if (FAILED(Result))
        break;
      unsigned char *Bytes = nullptr;
      Result = check(
          "Map readback",
          Entry.Buffer->Map(0, nullptr, reinterpret_cast<void **>(&Bytes)));
      if (FAILED(Result))
        break;
      Plane &Out = *Entry.Out;
      Out.Width = Entry.Footprint.Footprint.Width;
      Out.Height = Entry.Rows;
      Out.RowBytes = Entry.RowBytes;
      Out.Bytes.resize(size_t(Entry.RowBytes * Entry.Rows));
      for (UINT Y = 0; Y < Entry.Rows; ++Y)
        std::memcpy(Out.Bytes.data() + Y * Entry.RowBytes,
                    Bytes + Entry.Footprint.Offset +
                        Y * Entry.Footprint.Footprint.RowPitch,
                    size_t(Entry.RowBytes));
      D3D12_RANGE Written{0, 0};
      Entry.Buffer->Unmap(0, &Written);
    }
    return Result;
  }

  // Submits, then compares slice 0 (or every slice) and the counters.
  HRESULT finish(Checker &C, const std::vector<Canvas> &Want,
                 const std::vector<UINT> &WantCounters = {}) {
    std::vector<Plane> Slices;
    Plane CounterOut;
    HRESULT Result = readAll(Slices, CounterOut);
    if (SUCCEEDED(Result))
      Result = submit();
    if (FAILED(Result))
      return Result;
    for (size_t S = 0; S < Want.size() && S < Slices.size(); ++S) {
      char What[32];
      std::snprintf(What, sizeof(What), "slice %zu ", S);
      C.image(Slices[S], Want[S], What);
    }
    for (size_t I = 0; I < WantCounters.size(); ++I) {
      char What[32];
      std::snprintf(What, sizeof(What), "counter %zu", I);
      C.value(What, CounterOut.word(UINT(I)), WantCounters[I]);
    }
    return S_OK;
  }

  Context &Ctx;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList6> List;
  ComPtr<ID3D12DescriptorHeap> RTVs;
  ComPtr<ID3D12Resource> Target, Counters;
  D3D12_CPU_DESCRIPTOR_HANDLE RTV{};
  std::vector<ComPtr<ID3D12Resource>> Keep;

private:
  struct Readback {
    ComPtr<ID3D12Resource> Buffer;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT Footprint{};
    UINT Rows = 0;
    UINT64 RowBytes = 0;
    Plane *Out = nullptr;
  };
  std::vector<Readback> Reads;
};

// RectMS group (X, Y) with constants (Base, Row): a 6x6 square in cell
// (X, Y + Row).
void rectCell(Canvas &C, UINT Base, UINT Row, UINT X, UINT Y) {
  C.fill(X * 8 + 1, (Y + Row) * 8 + 1, X * 8 + 7, (Y + Row) * 8 + 7,
         palette(Base + X + Y));
}

void rectGroups(Canvas &C, UINT Base, UINT Row, UINT GX, UINT GY) {
  for (UINT Y = 0; Y < GY; ++Y)
    for (UINT X = 0; X < GX; ++X)
      rectCell(C, Base, Row, X, Y);
}

// Runs \p Record on a fresh frame with \p Pipeline and checks the image.
HRESULT drawCase(Context &Ctx, const char *Name, const PipelineShape &Shape,
                 const std::function<void(Frame &)> &Record,
                 const std::vector<Canvas> &Want,
                 const std::vector<UINT> &WantCounters = {}, UINT Slices = 1) {
  Checker C{std::string("mesh ") + Name};
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = Ctx.pipeline(Shape, Pipeline);
  Frame F(Ctx);
  if (SUCCEEDED(Result))
    Result = F.begin(Slices);
  if (FAILED(Result))
    return C.result(Result);
  F.List->SetPipelineState(Pipeline.Get());
  Record(F);
  return C.result(F.finish(C, Want, WantCounters));
}

HRESULT combine(std::initializer_list<HRESULT> Results) {
  HRESULT Result = S_OK;
  for (HRESULT Case : Results)
    if (FAILED(Case))
      Result = E_FAIL;
  return Result;
}

//===----------------------------------------------------------------------===//
// mesh-basic
//===----------------------------------------------------------------------===//

HRESULT exerciseBasic(Context &Ctx) {
  Canvas Grid;
  rectGroups(Grid, 2, 0, 4, 3);
  Canvas Order;
  for (UINT G = 0; G < 2; ++G)
    for (UINT P = 0; P < 3; ++P) {
      int X = 2 + G * 6 + P * 4, Y = 2 + G * 2 + P * 4;
      Order.fill(X, Y, X + 12, Y + 12, palette(G * 3 + P + 1));
    }
  Canvas Max;
  for (UINT S = 0; S < 64; ++S) {
    int X = (S % 8) * 4 + 1, Y = (S / 8) * 4 + 1;
    Max.fill(X, Y, X + 2, Y + 2, palette(S + 5));
  }
  Canvas Lines;
  for (int G = 0; G < 2; ++G) {
    Lines.fill(2, 4 + G * 8, 20, 5 + G * 8, palette(G * 2 + 1));
    Lines.fill(24 + G * 2, 2 + G * 16, 25 + G * 2, 14 + G * 16,
               palette(G * 2 + 2));
  }
  return combine(
      {drawCase(Ctx, "basic grid", {},
                [](Frame &F) {
                  F.constants(2);
                  F.List->DispatchMesh(4, 3, 1);
                },
                {Grid}, {4 * 3 * 4}),
       drawCase(Ctx, "basic order", {nullptr, L"OrderMS"},
                [](Frame &F) { F.List->DispatchMesh(2, 1, 1); }, {Order}),
       drawCase(Ctx, "basic maximum output", {nullptr, L"GridMS"},
                [](Frame &F) {
                  F.constants(5);
                  F.List->DispatchMesh(1, 1, 1);
                },
                {Max}),
       drawCase(Ctx, "basic lines", {nullptr, L"LineMS"},
                [](Frame &F) { F.List->DispatchMesh(2, 1, 1); }, {Lines}),
       drawCase(Ctx, "basic zero dimension", {},
                [](Frame &F) {
                  F.constants(2);
                  F.List->DispatchMesh(0, 1, 1);
                  F.List->DispatchMesh(1, 0, 1);
                  F.List->DispatchMesh(1, 1, 0);
                },
                {Canvas{}}, {0})});
}

//===----------------------------------------------------------------------===//
// mesh-amplification
//===----------------------------------------------------------------------===//

// BigAS launches 2x2 BigMS groups, each a green square when every payload
// word arrived.
Canvas bigCanvas() {
  Canvas Big;
  for (UINT Y = 0; Y < 2; ++Y)
    for (UINT X = 0; X < 2; ++X)
      Big.fill(X * 16 + 2, Y * 16 + 2, X * 16 + 14, Y * 16 + 14, {0, 1, 0, 1});
  return Big;
}

HRESULT exerciseAmplification(Context &Ctx) {
  // Row R keeps the cells whose bit R * 8 + C is set; row 1 keeps none.
  static constexpr UINT Mask = 0xA50F00F3u;
  Canvas Cells;
  UINT Kept = 0;
  for (UINT R = 0; R < 4; ++R)
    for (UINT C = 0; C < 8; ++C)
      if ((Mask >> (R * 8 + C)) & 1) {
        Cells.fill(C * 4 + 1, R * 4 + 1, C * 4 + 4, R * 4 + 4, palette(C + R));
        ++Kept;
      }
  return combine(
      {drawCase(Ctx, "amplification cells", {L"CellAS", L"CellMS"},
                [](Frame &F) {
                  F.constants(Mask);
                  F.List->DispatchMesh(4, 1, 1);
                },
                {Cells}, {0, 4 * 8, Kept * 4}),
       drawCase(Ctx, "amplification zero dimension", {L"CellAS", L"CellMS"},
                [](Frame &F) {
                  F.constants(Mask);
                  F.List->DispatchMesh(4, 0, 1);
                },
                {Canvas{}}, {0, 0, 0}),
       drawCase(Ctx, "amplification 16 KiB payload", {L"BigAS", L"BigMS"},
                [](Frame &F) {
                  F.constants(0, 7);
                  F.List->DispatchMesh(1, 1, 1);
                },
                {bigCanvas()})});
}

//===----------------------------------------------------------------------===//
// mesh-attributes
//===----------------------------------------------------------------------===//

HRESULT exerciseAttributes(Context &Ctx) {
  // AttrMS square T: slice T & 1, viewport (T >> 1) & 1. Viewport 1 maps the
  // 32x32 NDC square at half scale to (16, 16).
  std::vector<Canvas> Attr(2);
  for (UINT T = 0; T < 8; ++T) {
    int X = (T % 4) * 8, Y = (T / 4) * 8 + 4, N = 6;
    if ((T >> 1) & 1) {
      X = 16 + X / 2;
      Y = 16 + Y / 2;
      N = 3;
    }
    Attr[T & 1].square(X, Y, N, [T](int K) {
      return Color{T / 8.0f, float(K), float(100 + T * 2 + K), 1};
    });
  }
  // View V of ViewMS lands in slice V, moved right by 8V.
  std::vector<Canvas> Views(2), Masked(2);
  for (UINT V = 0; V < 2; ++V)
    Views[V].fill(4 + V * 8, 4, 10 + V * 8, 20, palette(V + 1));
  Masked[1] = Views[1];
  D3D12_VIEW_INSTANCE_LOCATION Locations[2] = {{0, 0}, {0, 1}};
  D3D12_VIEW_INSTANCING_DESC Instancing{2, Locations,
                                        D3D12_VIEW_INSTANCING_FLAG_NONE};
  PipelineShape ViewShape{nullptr, L"ViewMS"};
  ViewShape.ViewInstancing = &Instancing;
  D3D12_VIEW_INSTANCING_DESC MaskedInstancing{
      2, Locations, D3D12_VIEW_INSTANCING_FLAG_ENABLE_VIEW_INSTANCE_MASKING};
  PipelineShape MaskedShape{nullptr, L"ViewMS"};
  MaskedShape.ViewInstancing = &MaskedInstancing;
  return combine(
      {drawCase(
           Ctx, "attributes per-primitive", {nullptr, L"AttrMS", L"AttrPS"},
           [](Frame &F) {
             D3D12_VIEWPORT Viewports[2] = {{0, 0, 32, 32, 0, 1},
                                            {16, 16, 16, 16, 0, 1}};
             D3D12_RECT Scissors[2] = {{0, 0, 32, 32}, {0, 0, 32, 32}};
             F.List->RSSetViewports(2, Viewports);
             F.List->RSSetScissorRects(2, Scissors);
             F.List->DispatchMesh(1, 1, 1);
           },
           Attr, {}, 2),
       drawCase(
           Ctx, "attributes view id", ViewShape,
           [](Frame &F) { F.List->DispatchMesh(1, 1, 1); }, Views, {}, 2),
       drawCase(
           Ctx, "attributes view mask", MaskedShape,
           [](Frame &F) {
             F.List->SetViewInstanceMask(2);
             F.List->DispatchMesh(1, 1, 1);
           },
           Masked, {}, 2)});
}

//===----------------------------------------------------------------------===//
// mesh-indirect
//===----------------------------------------------------------------------===//

HRESULT signature(Context &Ctx,
                  const std::vector<D3D12_INDIRECT_ARGUMENT_DESC> &Arguments,
                  UINT Stride, bool Root, ComPtr<ID3D12CommandSignature> &Out) {
  D3D12_COMMAND_SIGNATURE_DESC Desc{Stride, UINT(Arguments.size()),
                                    Arguments.data()};
  return check("CreateCommandSignature",
               Ctx.Device->CreateCommandSignature(
                   &Desc, Root ? Ctx.Root.Get() : nullptr, IID_PPV_ARGS(&Out)));
}

D3D12_INDIRECT_ARGUMENT_DESC meshArgument() {
  D3D12_INDIRECT_ARGUMENT_DESC Desc{};
  Desc.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
  return Desc;
}

// An argument that writes root constant b0.y, the row.
D3D12_INDIRECT_ARGUMENT_DESC rowArgument(bool Incrementing) {
  D3D12_INDIRECT_ARGUMENT_DESC Desc{};
  if (Incrementing) {
    Desc.Type = D3D12_INDIRECT_ARGUMENT_TYPE_INCREMENTING_CONSTANT;
    Desc.IncrementingConstant = {1, 1};
  } else {
    Desc.Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
    Desc.Constant = {1, 1, 1};
  }
  return Desc;
}

HRESULT exerciseIndirect(Context &Ctx) {
  ComPtr<ID3D12CommandSignature> Plain, Row, Incrementing;
  HRESULT Result = signature(Ctx, {meshArgument()}, 12, false, Plain);
  if (SUCCEEDED(Result))
    Result =
        signature(Ctx, {rowArgument(false), meshArgument()}, 16, true, Row);
  if (SUCCEEDED(Result))
    Result = signature(Ctx, {rowArgument(true), meshArgument()}, 12, true,
                       Incrementing);
  if (FAILED(Result))
    return Result;
  // Rows 0 and 2 draw; the command for row 1 has a zero dimension and the
  // count buffer stops before row 3.
  Canvas Counted;
  rectGroups(Counted, 1, 0, 3, 1);
  rectGroups(Counted, 1, 2, 2, 1);
  Canvas PlainWant;
  rectGroups(PlainWant, 1, 1, 2, 1);
  Canvas IncrementingWant;
  for (UINT R = 0; R < 3; ++R)
    rectGroups(IncrementingWant, 1, R, R + 1, 1);
  Canvas BundleWant;
  rectGroups(BundleWant, 3, 1, 2, 2);
  Canvas Predicated;
  rectGroups(Predicated, 1, 1, 2, 1);
  rectGroups(Predicated, 1, 2, 3, 1);
  // The bundle outlives its frame's submission.
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList6> Bundle;
  ComPtr<ID3D12PipelineState> Pipeline;
  auto Indirect = [&](Frame &F, ID3D12CommandSignature *Signature,
                      const std::vector<UINT> &Arguments, UINT MaxCount,
                      const UINT *Count) {
    ComPtr<ID3D12Resource> Buffer, CountBuffer;
    if (FAILED(F.upload(Arguments, Buffer)))
      return;
    if (Count && FAILED(F.upload({*Count}, CountBuffer)))
      return;
    F.List->ExecuteIndirect(Signature, MaxCount, Buffer.Get(), 0,
                            CountBuffer.Get(), 0);
  };
  return combine(
      {drawCase(Ctx, "indirect count buffer", {},
                [&](Frame &F) {
                  F.constants(1);
                  const UINT Count = 3;
                  Indirect(F, Row.Get(),
                           {0, 3, 1, 1, 1, 0, 2, 1, 2, 2, 1, 1, 3, 1, 1, 1}, 4,
                           &Count);
                },
                {Counted}, {5 * 4}),
       drawCase(Ctx, "indirect plain", {},
                [&](Frame &F) {
                  F.constants(1, 1);
                  Indirect(F, Plain.Get(), {1, 1, 1, 2, 1, 1}, 2, nullptr);
                },
                {PlainWant}, {3 * 4}),
       drawCase(Ctx, "indirect incrementing constant", {},
                [&](Frame &F) {
                  F.constants(1);
                  Indirect(F, Incrementing.Get(), {1, 1, 1, 2, 1, 1, 3, 1, 1},
                           3, nullptr);
                },
                {IncrementingWant}, {6 * 4}),
       drawCase(Ctx, "indirect bundle", {},
                [&](Frame &F) {
                  if (FAILED(Ctx.pipeline({}, Pipeline)) ||
                      FAILED(check("Create bundle allocator",
                                   Ctx.Device->CreateCommandAllocator(
                                       D3D12_COMMAND_LIST_TYPE_BUNDLE,
                                       IID_PPV_ARGS(&Allocator)))) ||
                      FAILED(check("Create bundle",
                                   Ctx.Device->CreateCommandList(
                                       0, D3D12_COMMAND_LIST_TYPE_BUNDLE,
                                       Allocator.Get(), Pipeline.Get(),
                                       IID_PPV_ARGS(&Bundle)))))
                    return;
                  Bundle->DispatchMesh(2, 2, 1);
                  if (FAILED(check("Close bundle", Bundle->Close())))
                    return;
                  F.constants(3, 1);
                  F.List->ExecuteBundle(Bundle.Get());
                },
                {BundleWant}, {4 * 4}),
       drawCase(Ctx, "indirect predication", {},
                [&](Frame &F) {
                  ComPtr<ID3D12Resource> Predicate;
                  if (FAILED(F.upload({0, 0, 1, 0}, Predicate)))
                    return;
                  F.constants(1, 0);
                  F.List->SetPredication(Predicate.Get(), 0,
                                         D3D12_PREDICATION_OP_EQUAL_ZERO);
                  F.List->DispatchMesh(1, 1, 1);
                  F.constants(1, 3);
                  Indirect(F, Plain.Get(), {1, 1, 1}, 1, nullptr);
                  F.List->SetPredication(Predicate.Get(), 8,
                                         D3D12_PREDICATION_OP_EQUAL_ZERO);
                  F.constants(1, 1);
                  F.List->DispatchMesh(2, 1, 1);
                  F.List->SetPredication(nullptr, 0,
                                         D3D12_PREDICATION_OP_EQUAL_ZERO);
                  F.constants(1, 2);
                  F.List->DispatchMesh(3, 1, 1);
                },
                {Predicated}, {5 * 4})});
}

//===----------------------------------------------------------------------===//
// mesh-statistics
//===----------------------------------------------------------------------===//

struct StatisticsCase {
  const char *Name;
  PipelineShape Shape;
  UINT Constant;
  UINT Groups[3];
  // ASInvocations, MSInvocations, MSPrimitives and PSInvocations.
  UINT64 AS, MS, Primitives, PS;
};

HRESULT exerciseStatistics(Context &Ctx) {
  D3D12_FEATURE_DATA_D3D12_OPTIONS9 Options9{};
  D3D12_FEATURE_DATA_D3D12_OPTIONS12 Options12{};
  Checker Caps{"mesh statistics caps"};
  HRESULT Result = check(
      "OPTIONS9", Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS9,
                                                  &Options9, sizeof(Options9)));
  if (SUCCEEDED(Result))
    Result =
        check("OPTIONS12",
              Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12,
                                              &Options12, sizeof(Options12)));
  if (FAILED(Result))
    return Caps.result(Result);
  Caps.value("MeshShaderPipelineStatsSupported",
             Options9.MeshShaderPipelineStatsSupported, 1);
  Caps.value(
      "MSPrimitivesPipelineStatisticIncludesCulledPrimitives",
      UINT64(Options12.MSPrimitivesPipelineStatisticIncludesCulledPrimitives),
      0);
  HRESULT Status = Caps.result();
  constexpr UINT Mask = 0x0000F0A5u;
  // PSInvocations counts 4 per quad each triangle marks (the roadmap's
  // "W3 graphics queries and predication" rules). A 6x6 square at odd
  // corners marks 9 + 10 quads and a 3x3 one 3 + 3.
  const StatisticsCase Cases[] = {
      {"rect", {}, 2, {3, 2, 1}, 0, 6 * 4, 6 * 2, 6 * 4 * 19},
      {"amplification",
       {L"CellAS", L"CellMS"},
       Mask,
       {2, 1, 1},
       16,
       8 * 4,
       8 * 2,
       8 * 4 * 6},
      {"cull", {nullptr, L"CullMS"}, 0x5, {1, 1, 1}, 0, 4, 4, 2 * 4 * 19},
      {"empty", {nullptr, L"EmptyMS"}, 0, {2, 1, 1}, 0, 8, 0, 0},
  };
  for (const StatisticsCase &Case : Cases) {
    Checker C{std::string("mesh statistics ") + Case.Name};
    ComPtr<ID3D12PipelineState> Pipeline;
    ComPtr<ID3D12QueryHeap> Heap, Legacy;
    ComPtr<ID3D12Resource> Results;
    Result = Ctx.pipeline(Case.Shape, Pipeline);
    D3D12_QUERY_HEAP_DESC HeapDesc{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1,
                                   1};
    if (SUCCEEDED(Result))
      Result =
          check("Create PIPELINE_STATISTICS1 heap",
                Ctx.Device->CreateQueryHeap(&HeapDesc, IID_PPV_ARGS(&Heap)));
    HeapDesc.Type = D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS;
    if (SUCCEEDED(Result))
      Result =
          check("Create PIPELINE_STATISTICS heap",
                Ctx.Device->CreateQueryHeap(&HeapDesc, IID_PPV_ARGS(&Legacy)));
    constexpr UINT LegacyOffset = 256;
    if (SUCCEEDED(Result))
      Result = check("Create statistics results",
                     createBuffer(Ctx.Device, D3D12_HEAP_TYPE_DEFAULT, 512,
                                  D3D12_RESOURCE_STATE_COPY_DEST, Results));
    Frame F(Ctx);
    if (SUCCEEDED(Result))
      Result = F.begin();
    if (FAILED(Result)) {
      Status = C.result(Result);
      continue;
    }
    F.List->SetPipelineState(Pipeline.Get());
    F.constants(Case.Constant);
    F.List->BeginQuery(Heap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS1, 0);
    F.List->BeginQuery(Legacy.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
    F.List->DispatchMesh(Case.Groups[0], Case.Groups[1], Case.Groups[2]);
    F.List->EndQuery(Legacy.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
    F.List->EndQuery(Heap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS1, 0);
    F.List->ResolveQueryData(Heap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS1,
                             0, 1, Results.Get(), 0);
    F.List->ResolveQueryData(Legacy.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS,
                             0, 1, Results.Get(), LegacyOffset);
    Plane Data;
    Result = F.readBuffer(Results.Get(), D3D12_RESOURCE_STATE_COPY_DEST, Data);
    if (SUCCEEDED(Result))
      Result = F.submit();
    if (FAILED(Result)) {
      Status = C.result(Result);
      continue;
    }
    D3D12_QUERY_DATA_PIPELINE_STATISTICS1 Got;
    D3D12_QUERY_DATA_PIPELINE_STATISTICS Old;
    std::memcpy(&Got, Data.Bytes.data(), sizeof(Got));
    std::memcpy(&Old, Data.Bytes.data() + LegacyOffset, sizeof(Old));
    std::printf("mesh statistics %s: IA %llu/%llu VS %llu GS %llu/%llu "
                "C %llu/%llu PS %llu HS %llu DS %llu CS %llu AS %llu MS %llu "
                "MSPrimitives %llu\n",
                Case.Name, Got.IAVertices, Got.IAPrimitives, Got.VSInvocations,
                Got.GSInvocations, Got.GSPrimitives, Got.CInvocations,
                Got.CPrimitives, Got.PSInvocations, Got.HSInvocations,
                Got.DSInvocations, Got.CSInvocations, Got.ASInvocations,
                Got.MSInvocations, Got.MSPrimitives);
    C.value("ASInvocations", Got.ASInvocations, Case.AS);
    C.value("MSInvocations", Got.MSInvocations, Case.MS);
    C.value("MSPrimitives", Got.MSPrimitives, Case.Primitives);
    C.value("CInvocations", Got.CInvocations, Case.Primitives);
    C.value("CPrimitives", Got.CPrimitives, Case.Primitives);
    C.value("PSInvocations", Got.PSInvocations, Case.PS);
    for (UINT64 Zero : {Got.IAVertices, Got.IAPrimitives, Got.VSInvocations,
                        Got.GSInvocations, Got.GSPrimitives, Got.HSInvocations,
                        Got.DSInvocations, Got.CSInvocations})
      C.value("non-mesh statistic", Zero, 0);
    // The legacy query sees the same draw without the mesh fields.
    C.value("legacy CInvocations", Old.CInvocations, Got.CInvocations);
    C.value("legacy CPrimitives", Old.CPrimitives, Got.CPrimitives);
    C.value("legacy PSInvocations", Old.PSInvocations, Got.PSInvocations);
    C.value("legacy IAPrimitives", Old.IAPrimitives, 0);
    if (FAILED(C.result()))
      Status = E_FAIL;
  }
  return Status;
}

//===----------------------------------------------------------------------===//
// mesh-limits
//===----------------------------------------------------------------------===//

HRESULT exerciseLimits(Context &Ctx) {
  Canvas Culled;
  for (UINT T = 0; T < 4; ++T)
    if (!((0xA >> T) & 1))
      Culled.fill(T * 8 + 1, 9, T * 8 + 7, 15, palette(T + 1));
  // Triangle 1 of RangeMS names a vertex past the output count, whose
  // contents are undefined: stock WARP reads whatever an earlier mesh draw
  // left in that slot (vertex 7 of the CullMS draw above), the owned driver
  // drops the primitive. Only triangle 0 is checked.
  Canvas Range;
  Range.fill(0, 0, Size, Size, Any);
  Range.square(2, 2, 12, [](int K) { return K ? Any : palette(3); });
  // CountMS counters: groups, then the largest group ID in each dimension.
  struct LimitCase {
    const char *Name;
    UINT X, Y, Z;
  };
  const LimitCase Limits[] = {{"dispatch limit x", 65535, 1, 1},
                              {"dispatch limit y", 1, 65535, 1},
                              {"dispatch limit z", 1, 1, 65535},
                              {"dispatch limit total", 64, 256, 256}};
  std::vector<HRESULT> Results = {
      drawCase(Ctx, "limits cull", {nullptr, L"CullMS"},
               [](Frame &F) {
                 F.constants(0xA);
                 F.List->DispatchMesh(1, 1, 1);
               },
               {Culled}),
      drawCase(Ctx, "limits empty output", {nullptr, L"EmptyMS"},
               [](Frame &F) { F.List->DispatchMesh(3, 1, 1); }, {Canvas{}},
               {3 * 4}),
      drawCase(Ctx, "limits index past output count", {nullptr, L"RangeMS"},
               [](Frame &F) {
                 F.constants(7);
                 F.List->DispatchMesh(1, 1, 1);
               },
               {Range}),
      drawCase(Ctx, "limits index past output array", {nullptr, L"RangeMS"},
               [](Frame &F) {
                 F.constants(1000);
                 F.List->DispatchMesh(1, 1, 1);
               },
               {Range})};
  for (const LimitCase &L : Limits)
    Results.push_back(
        drawCase(Ctx, L.Name, {nullptr, L"CountMS"},
                 [&L](Frame &F) { F.List->DispatchMesh(L.X, L.Y, L.Z); },
                 {Canvas{}}, {L.X * L.Y * L.Z, L.X - 1, L.Y - 1, L.Z - 1}));
  HRESULT Result = S_OK;
  for (HRESULT Case : Results)
    if (FAILED(Case))
      Result = E_FAIL;
  return Result;
}

//===----------------------------------------------------------------------===//
// mesh-library
//===----------------------------------------------------------------------===//

HRESULT exerciseLibrary(Context &Ctx) {
  Checker C{"mesh library"};
  ComPtr<ID3D12Device1> Device1;
  ComPtr<ID3D12PipelineLibrary1> Library, Loaded;
  ComPtr<ID3D12PipelineState> Rect, Cells;
  PipelineShape CellShape{L"CellAS", L"CellMS"};
  HRESULT Result = check("ID3D12Device1",
                         Ctx.Device->QueryInterface(IID_PPV_ARGS(&Device1)));
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline({}, Rect);
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(CellShape, Cells);
  if (SUCCEEDED(Result))
    Result = check(
        "CreatePipelineLibrary",
        Device1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&Library)));
  if (SUCCEEDED(Result))
    Result = check("StorePipeline rect",
                   Library->StorePipeline(L"rect", Rect.Get()));
  if (SUCCEEDED(Result))
    Result = check("StorePipeline cells",
                   Library->StorePipeline(L"cells", Cells.Get()));
  std::vector<unsigned char> Serialized;
  if (SUCCEEDED(Result)) {
    Serialized.resize(Library->GetSerializedSize());
    Result = check("Serialize pipeline library",
                   Library->Serialize(Serialized.data(), Serialized.size()));
  }
  if (SUCCEEDED(Result))
    Result =
        check("Reload pipeline library",
              Device1->CreatePipelineLibrary(
                  Serialized.data(), Serialized.size(), IID_PPV_ARGS(&Loaded)));
  // Load both pipelines from the reloaded library and create the rect
  // pipeline again from its cached blob.
  ComPtr<ID3D12PipelineState> LoadedRect, LoadedCells, CachedRect;
  ComPtr<ID3DBlob> Blob;
  auto Load = [&](const wchar_t *Name, const PipelineShape &Shape,
                  ComPtr<ID3D12PipelineState> &Out) {
    if (FAILED(Result))
      return;
    Stream S;
    Result = Ctx.stream(Shape, S);
    D3D12_PIPELINE_STATE_STREAM_DESC Desc = S.desc();
    if (SUCCEEDED(Result))
      Result = check("LoadPipeline",
                     Loaded->LoadPipeline(Name, &Desc, IID_PPV_ARGS(&Out)));
  };
  Load(L"rect", {}, LoadedRect);
  Load(L"cells", CellShape, LoadedCells);
  if (SUCCEEDED(Result))
    Result = check("GetCachedBlob", Rect->GetCachedBlob(&Blob));
  if (SUCCEEDED(Result)) {
    PipelineShape Shape;
    Shape.Cached = {Blob->GetBufferPointer(), Blob->GetBufferSize()};
    Result = Ctx.pipeline(Shape, CachedRect);
  }
  Frame F(Ctx);
  if (SUCCEEDED(Result))
    Result = F.begin();
  if (FAILED(Result))
    return C.result(Result);
  constexpr UINT Mask = 0x0000F0A5u;
  F.List->SetPipelineState(LoadedRect.Get());
  F.constants(1, 0);
  F.List->DispatchMesh(2, 1, 1);
  F.List->SetPipelineState(CachedRect.Get());
  F.constants(4, 1);
  F.List->DispatchMesh(3, 1, 1);
  F.List->SetPipelineState(LoadedCells.Get());
  F.constants(Mask);
  F.List->DispatchMesh(2, 1, 1);
  Canvas Want;
  rectGroups(Want, 1, 0, 2, 1);
  rectGroups(Want, 4, 1, 3, 1);
  for (UINT R = 0; R < 2; ++R)
    for (UINT Cell = 0; Cell < 8; ++Cell)
      if ((Mask >> (R * 8 + Cell)) & 1)
        Want.fill(Cell * 4 + 1, R * 4 + 1, Cell * 4 + 4, R * 4 + 4,
                  palette(Cell + R));
  return C.result(F.finish(C, {Want}));
}

//===----------------------------------------------------------------------===//
// Memory admission
//===----------------------------------------------------------------------===//

// Owned only, under the harness's 4 MiB budget: pipeline creation reserves
// the payload, groupshared and output storage of a mesh pipeline after its
// code charges. Timestamp-query storage fills the budget until creation
// sits at the boundary, then a denial 8 KiB short of it must fail cleanly
// with E_OUTOFMEMORY and leave the device usable. In process, that denial
// falls inside the payload reservation.
HRESULT exerciseAdmission(Context &Ctx) {
  Checker C{"mesh admission"};
  PipelineShape Shape{L"BigAS", L"BigMS"};
  UINT SlotBytes = 0, Capacity = 0;
  HRESULT Result = measureQuerySlotBytes(Ctx.Device, SlotBytes);
  if (SUCCEEDED(Result))
    Result = queryAdmissionCapacity(Ctx.Device, Capacity, 1u << 22);
  if (FAILED(Result))
    return C.result(Result);
  ComPtr<ID3D12QueryHeap> Heap;
  D3D12_QUERY_HEAP_DESC Queries{};
  Queries.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
  auto Try = [&](UINT Count) -> HRESULT {
    Heap.Reset();
    Queries.Count = Count;
    HRESULT Created =
        Ctx.Device->CreateQueryHeap(&Queries, IID_PPV_ARGS(&Heap));
    if (FAILED(Created))
      return check("Fill mesh admission budget", Created);
    ComPtr<ID3D12PipelineState> Pipeline;
    Created = Ctx.pipeline(Shape, Pipeline);
    if (Ctx.Device->GetDeviceRemovedReason() != S_OK ||
        !(Created == S_OK && Pipeline) &&
            !(Created == E_OUTOFMEMORY && !Pipeline))
      return check("Mesh admission boundary was not clean", E_FAIL);
    return Created;
  };
  UINT Admitted = 1, Denied = Capacity;
  Result = Try(Admitted);
  if (Result != S_OK)
    return C.result(check("Mesh pipeline under a filled budget", Result));
  while (Denied - Admitted > 1) {
    UINT Count = Admitted + (Denied - Admitted) / 2;
    Result = Try(Count);
    if (Result == S_OK)
      Admitted = Count;
    else if (Result == E_OUTOFMEMORY)
      Denied = Count;
    else
      return C.result(Result);
  }
  UINT Back = 16384 / 2 / SlotBytes + 1;
  std::printf("Mesh storage boundary: admitted=%u denial=%u\n", Admitted,
              Admitted + Back);
  Result = Try(Admitted + Back);
  if (Result != E_OUTOFMEMORY)
    return C.result(check("Mesh storage denial", E_FAIL));
  // Releasing the budget admits the pipeline again, and it still draws.
  Heap.Reset();
  ComPtr<ID3D12PipelineState> Pipeline;
  Frame F(Ctx);
  Result = Ctx.pipeline(Shape, Pipeline);
  if (SUCCEEDED(Result))
    Result = F.begin();
  if (FAILED(Result))
    return C.result(Result);
  F.List->SetPipelineState(Pipeline.Get());
  F.constants(0, 7);
  F.List->DispatchMesh(1, 1, 1);
  return C.result(F.finish(C, {bigCanvas()}));
}
struct ModeEntry {
  const wchar_t *Name;
  HRESULT (*Run)(Context &);
};

constexpr ModeEntry Modes[] = {
    {L"mesh-basic", exerciseBasic},
    {L"mesh-amplification", exerciseAmplification},
    {L"mesh-attributes", exerciseAttributes},
    {L"mesh-indirect", exerciseIndirect},
    {L"mesh-statistics", exerciseStatistics},
    {L"mesh-limits", exerciseLimits},
    {L"mesh-library", exerciseLibrary},
    {L"mesh-admission", exerciseAdmission},
};
} // namespace

bool isGraphicsMeshMode(const wchar_t *Mode) {
  for (const ModeEntry &M : Modes)
    if (std::wcscmp(Mode, M.Name) == 0)
      return true;
  return false;
}

// --[reference-]graphics-pipeline MODE PREFIX, where PREFIX-<Entry>.dxil
// holds each GraphicsMesh.hlsl entry.
HRESULT exerciseGraphicsMesh(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                             const wchar_t *Mode, const wchar_t *Prefix) {
  Context Ctx;
  Ctx.Device = Device;
  Ctx.Queue = Queue;
  Ctx.Prefix = Prefix;
  D3D12_FEATURE_DATA_D3D12_OPTIONS7 Options7{};
  HRESULT Result = check(
      "OPTIONS7", Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7,
                                              &Options7, sizeof(Options7)));
  if (SUCCEEDED(Result) && Options7.MeshShaderTier != D3D12_MESH_SHADER_TIER_1)
    Result = check("MeshShaderTier", E_FAIL);
  if (SUCCEEDED(Result))
    Result = Ctx.init();
  if (FAILED(Result))
    return Result;
  for (const ModeEntry &M : Modes)
    if (std::wcscmp(Mode, M.Name) == 0)
      return M.Run(Ctx);
  return E_INVALIDARG;
}
