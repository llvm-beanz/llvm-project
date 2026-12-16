//===- WarpGraphicsRasterFeaturesProbe.cpp - Raster feature probes -------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Public-API checks of the raster features in group C of the W4 acceptance
// list, shared by the owned and stock WARP probes: the depth bounds test,
// rasterizer ordered views, view instancing, variable-rate shading and
// conservative rasterization. Every expected value comes from an analytic
// model that stock WARP also satisfies.
//
//===----------------------------------------------------------------------===//

#include <windows.h>

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

bool isGraphicsRasterFeaturesMode(const wchar_t *Mode);
HRESULT exerciseGraphicsRasterFeatures(ID3D12Device *Device,
                                       ID3D12CommandQueue *Queue,
                                       const wchar_t *Mode,
                                       const wchar_t *Prefix);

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
  return Result;
}

using Color = std::array<float, 4>;
constexpr Color Black{0, 0, 0, 0};
constexpr Color Green{0, 1, 0, 1};

struct Vertex {
  float X, Y, Z;
  Color C;
};

constexpr D3D12_INPUT_ELEMENT_DESC Elements[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,
     D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12,
     D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};

// Appends a clockwise rectangle in 32x32 viewport pixel coordinates.
void rect(std::vector<Vertex> &Out, float X0, float Y0, float X1, float Y1,
          float Z, const Color &C) {
  Vertex TL{X0, Y0, Z, C}, TR{X1, Y0, Z, C}, BL{X0, Y1, Z, C}, BR{X1, Y1, Z, C};
  Out.insert(Out.end(), {TL, TR, BL, TR, BR, BL});
}

enum class DepthKind { D16, D24, D32 };

DepthKind depthKind(DXGI_FORMAT Format) {
  switch (Format) {
  case DXGI_FORMAT_D16_UNORM:
    return DepthKind::D16;
  case DXGI_FORMAT_D24_UNORM_S8_UINT:
    return DepthKind::D24;
  default:
    return DepthKind::D32;
  }
}

bool hasStencil(DXGI_FORMAT Format) {
  return Format == DXGI_FORMAT_D24_UNORM_S8_UINT ||
         Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
}

const char *formatName(DXGI_FORMAT Format) {
  switch (Format) {
  case DXGI_FORMAT_D16_UNORM:
    return "D16";
  case DXGI_FORMAT_D24_UNORM_S8_UINT:
    return "D24S8";
  case DXGI_FORMAT_D32_FLOAT:
    return "D32";
  case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    return "D32S8";
  default:
    return "none";
  }
}

// The stored depth for \p Z: UNORM formats round the single-precision
// product with 2^n - 1 half to even after clamping to [0, 1]; D32 stores the
// float32 bits.
std::uint32_t encodeDepth(DepthKind Kind, float Z) {
  switch (Kind) {
  case DepthKind::D16:
    return std::uint32_t(std::nearbyint(std::clamp(Z, 0.0f, 1.0f) * 65535.0f));
  case DepthKind::D24:
    return std::uint32_t(
        std::nearbyint(std::clamp(Z, 0.0f, 1.0f) * 16777215.0f));
  case DepthKind::D32: {
    std::uint32_t Bits;
    std::memcpy(&Bits, &Z, 4);
    return Bits;
  }
  }
  return 0;
}

float asFloat(std::uint32_t Bits) {
  float F;
  std::memcpy(&F, &Bits, 4);
  return F;
}

// One copied-back subresource with tightly packed rows.
struct Plane {
  std::vector<unsigned char> Bytes;
  UINT Width = 0, Height = 0;
  UINT64 RowBytes = 0;
  template <typename T> T at(UINT X, UINT Y) const {
    T Value{};
    std::memcpy(&Value, Bytes.data() + Y * RowBytes + X * sizeof(T), sizeof(T));
    return Value;
  }
  Color color(UINT X, UINT Y) const { return at<Color>(X, Y); }
  std::uint32_t depth(DepthKind Kind, UINT X, UINT Y) const {
    if (Kind == DepthKind::D16)
      return at<std::uint16_t>(X, Y);
    std::uint32_t Raw = at<std::uint32_t>(X, Y);
    return Kind == DepthKind::D24 ? Raw & 0xffffff : Raw;
  }
  std::uint8_t stencil(UINT X, UINT Y) const { return at<std::uint8_t>(X, Y); }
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
  void color(const Plane &Got, const std::function<Color(UINT, UINT)> &Want) {
    for (UINT Y = 0; Y < Got.Height; ++Y)
      for (UINT X = 0; X < Got.Width; ++X) {
        Color W = Want(X, Y), G = Got.color(X, Y);
        if (W != G)
          fail("color (%u,%u) got (%g %g %g %g) expected (%g %g %g %g)", X, Y,
               G[0], G[1], G[2], G[3], W[0], W[1], W[2], W[3]);
      }
  }
  void depth(const Plane &Got, DepthKind Kind,
             const std::function<std::uint32_t(UINT, UINT)> &Want) {
    for (UINT Y = 0; Y < Got.Height; ++Y)
      for (UINT X = 0; X < Got.Width; ++X) {
        std::uint32_t W = Want(X, Y), G = Got.depth(Kind, X, Y);
        if (W != G)
          fail("depth (%u,%u) got 0x%08x expected 0x%08x", X, Y, G, W);
      }
  }
  void stencil(const Plane &Got, const std::function<UINT(UINT, UINT)> &Want) {
    for (UINT Y = 0; Y < Got.Height; ++Y)
      for (UINT X = 0; X < Got.Width; ++X) {
        UINT W = Want(X, Y) & 0xff, G = Got.stencil(X, Y);
        if (W != G)
          fail("stencil (%u,%u) got 0x%02x expected 0x%02x", X, Y, G, W);
      }
  }
  HRESULT result() {
    if (Mismatches)
      std::fprintf(stderr, "%s: %u mismatches\n", Name.c_str(), Mismatches);
    return pass(Name, Mismatches ? E_FAIL : S_OK);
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
  if (SUCCEEDED(Result) && WaitForSingleObject(Event, 60000) != WAIT_OBJECT_0)
    Result = E_FAIL;
  CloseHandle(Event);
  if (SUCCEEDED(Result) && Fence->GetCompletedValue() != 1)
    Result = E_FAIL;
  return check("Wait for raster-feature queue", Result);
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

D3D12_DEPTH_STENCIL_DESC1
depthState(D3D12_COMPARISON_FUNC Func = D3D12_COMPARISON_FUNC_ALWAYS,
           bool Write = false, bool Enable = false, bool Bounds = false) {
  D3D12_DEPTH_STENCIL_DESC1 Desc{};
  Desc.DepthEnable = Enable;
  Desc.DepthWriteMask =
      Write ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
  Desc.DepthFunc = Func;
  Desc.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
  Desc.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
  for (auto *Face : {&Desc.FrontFace, &Desc.BackFace})
    *Face = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
             D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
  Desc.DepthBoundsTestEnable = Bounds;
  return Desc;
}

D3D12_RASTERIZER_DESC rasterState() {
  D3D12_RASTERIZER_DESC Desc{};
  Desc.FillMode = D3D12_FILL_MODE_SOLID;
  Desc.CullMode = D3D12_CULL_MODE_NONE;
  Desc.DepthClipEnable = TRUE;
  return Desc;
}

struct PipelineShape {
  const wchar_t *VS = L"DepthVS";
  const wchar_t *PS = L"ColorPS";
  bool Target = true;
  DXGI_FORMAT DSV = DXGI_FORMAT_UNKNOWN;
  D3D12_DEPTH_STENCIL_DESC1 Depth = depthState();
  D3D12_RASTERIZER_DESC Raster = rasterState();
};

struct Context {
  ID3D12Device *Device = nullptr;
  ID3D12CommandQueue *Queue = nullptr;
  // Input layout and a root UAV at u0 visible to every stage.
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
    D3D12_ROOT_PARAMETER UAV{};
    UAV.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    UAV.Descriptor = {0, 0};
    UAV.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC Desc{};
    Desc.NumParameters = 1;
    Desc.pParameters = &UAV;
    Desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ComPtr<ID3DBlob> Blob, Error;
    HRESULT Result =
        check("Serialize raster-feature root",
              D3D12SerializeRootSignature(&Desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                          &Blob, &Error));
    if (FAILED(Result))
      return Result;
    return check("Create raster-feature root",
                 Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                             Blob->GetBufferSize(),
                                             IID_PPV_ARGS(&Root)));
  }

  HRESULT pipeline(const PipelineShape &Shape,
                   ComPtr<ID3D12PipelineState> &Out) {
    D3D12_SHADER_BYTECODE VS{}, PS{};
    HRESULT Result = shader(Shape.VS, VS);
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
    D3D12_RT_FORMAT_ARRAY Formats{};
    if (Shape.Target) {
      Formats.NumRenderTargets = 1;
      Formats.RTFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
    }
    Stream S;
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, Root.Get());
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, VS);
    if (Shape.PS)
      S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, PS);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, Blend);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, UINT_MAX);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, Shape.Raster);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1, Shape.Depth);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT,
          D3D12_INPUT_LAYOUT_DESC{Elements, UINT(std::size(Elements))});
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY,
          D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, Formats);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, Shape.DSV);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC,
          DXGI_SAMPLE_DESC{1, 0});
    ComPtr<ID3D12Device2> Device2;
    Result = check("Query ID3D12Device2",
                   Device->QueryInterface(IID_PPV_ARGS(&Device2)));
    D3D12_PIPELINE_STATE_STREAM_DESC Desc = S.desc();
    if (SUCCEEDED(Result))
      Result = check("Create raster-feature pipeline",
                     Device2->CreatePipelineState(&Desc, IID_PPV_ARGS(&Out)));
    return Result;
  }
};

struct DepthClear {
  D3D12_RECT Rect;
  float Depth;
  UINT8 Stencil;
};

// One recorded command list: one R32G32B32A32 render target, an optional
// depth-stencil resource, and readbacks.
class Frame {
public:
  explicit Frame(Context &Ctx) : Ctx(Ctx) {}

  HRESULT begin(DXGI_FORMAT DepthFormat) {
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
      Result = check(
          "Create render target",
          Device->CreateCommittedResource(&Default, D3D12_HEAP_FLAG_NONE, &Desc,
                                          D3D12_RESOURCE_STATE_RENDER_TARGET,
                                          nullptr, IID_PPV_ARGS(&Target)));
    if (SUCCEEDED(Result) && DepthFormat != DXGI_FORMAT_UNKNOWN) {
      Desc.Format = DepthFormat;
      Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
      Result = check(
          "Create depth-stencil resource",
          Device->CreateCommittedResource(&Default, D3D12_HEAP_FLAG_NONE, &Desc,
                                          D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                          nullptr, IID_PPV_ARGS(&Depth)));
    }
    if (SUCCEEDED(Result))
      Result = check("Create scratch UAV",
                     createBuffer(Device, D3D12_HEAP_TYPE_DEFAULT, 4096,
                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS, UAV,
                                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
    if (FAILED(Result))
      return Result;
    RTV = RTVs->GetCPUDescriptorHandleForHeapStart();
    Device->CreateRenderTargetView(Target.Get(), nullptr, RTV);
    const float Clear[4] = {0, 0, 0, 0};
    List->ClearRenderTargetView(RTV, Clear, 0, nullptr);
    if (Depth) {
      DSV = DSVs->GetCPUDescriptorHandleForHeapStart();
      Device->CreateDepthStencilView(Depth.Get(), nullptr, DSV);
    }
    List->OMSetRenderTargets(1, &RTV, FALSE, Depth ? &DSV : nullptr);
    List->SetGraphicsRootSignature(Ctx.Root.Get());
    List->SetGraphicsRootUnorderedAccessView(0, UAV->GetGPUVirtualAddress());
    List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    D3D12_VIEWPORT Viewport{0, 0, float(Size), float(Size), 0, 1};
    D3D12_RECT Scissor{0, 0, LONG(Size), LONG(Size)};
    List->RSSetViewports(1, &Viewport);
    List->RSSetScissorRects(1, &Scissor);
    return S_OK;
  }

  void clearDepth(const std::vector<DepthClear> &Clears) {
    D3D12_CLEAR_FLAGS Flags =
        hasStencil(Depth->GetDesc().Format)
            ? D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL
            : D3D12_CLEAR_FLAG_DEPTH;
    for (const DepthClear &C : Clears)
      List->ClearDepthStencilView(DSV, Flags, C.Depth, C.Stencil, 1, &C.Rect);
  }

  // Uploads \p Vertices and returns their view.
  HRESULT vertices(const std::vector<Vertex> &Vertices,
                   D3D12_VERTEX_BUFFER_VIEW &View) {
    ComPtr<ID3D12Resource> Upload;
    UINT64 Bytes = Vertices.size() * sizeof(Vertex);
    HRESULT Result =
        check("Create vertex upload",
              createBuffer(Ctx.Device, D3D12_HEAP_TYPE_UPLOAD, Bytes,
                           D3D12_RESOURCE_STATE_GENERIC_READ, Upload));
    void *Mapped = nullptr;
    D3D12_RANGE Empty{0, 0};
    if (SUCCEEDED(Result))
      Result = check("Map vertex upload", Upload->Map(0, &Empty, &Mapped));
    if (FAILED(Result))
      return Result;
    std::memcpy(Mapped, Vertices.data(), size_t(Bytes));
    Upload->Unmap(0, nullptr);
    View = {Upload->GetGPUVirtualAddress(), UINT(Bytes), sizeof(Vertex)};
    Keep.push_back(Upload);
    return S_OK;
  }

  HRESULT draw(ID3D12PipelineState *Pipeline,
               const std::vector<Vertex> &Vertices) {
    D3D12_VERTEX_BUFFER_VIEW View;
    HRESULT Result = vertices(Vertices, View);
    if (FAILED(Result))
      return Result;
    List->SetPipelineState(Pipeline);
    List->IASetVertexBuffers(0, 1, &View);
    List->DrawInstanced(UINT(Vertices.size()), 1, 0, 0);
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

  // Copies back the render target, the depth plane and, for formats with
  // stencil, the stencil plane.
  HRESULT readAll(Plane &Color, Plane *DepthOut = nullptr,
                  Plane *StencilOut = nullptr) {
    transition(Target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
    HRESULT Result = read(Target.Get(), 0, Color);
    if (Depth && (DepthOut || StencilOut))
      transition(Depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                 D3D12_RESOURCE_STATE_COPY_SOURCE);
    if (SUCCEEDED(Result) && DepthOut)
      Result = read(Depth.Get(), 0, *DepthOut);
    if (SUCCEEDED(Result) && StencilOut)
      Result = read(Depth.Get(), 1, *StencilOut);
    return Result;
  }

  HRESULT submit() {
    HRESULT Result = check("Close raster-feature list", List->Close());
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

  Context &Ctx;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList1> List;
  ComPtr<ID3D12DescriptorHeap> RTVs, DSVs;
  ComPtr<ID3D12Resource> Target, Depth, UAV;
  D3D12_CPU_DESCRIPTOR_HANDLE RTV{}, DSV{};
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

//===----------------------------------------------------------------------===//
// Depth bounds: OMSetDepthBounds and DepthBoundsTestEnable.
//===----------------------------------------------------------------------===//

constexpr DXGI_FORMAT DepthFormats[] = {
    DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_D32_FLOAT,
    DXGI_FORMAT_D32_FLOAT_S8X24_UINT};

// Eight 4-pixel columns of stored depth, the stencil cleared to 0x10.
constexpr float ColumnDepth[] = {0.0f, 0.1f, 0.25f, 0.3f,
                                 0.5f, 0.7f, 0.75f, 1.0f};

void clearColumns(Frame &F) {
  std::vector<DepthClear> Clears;
  for (UINT C = 0; C < 8; ++C)
    Clears.push_back(
        {{LONG(C * 4), 0, LONG(C * 4 + 4), LONG(Size)}, ColumnDepth[C], 0x10});
  F.clearDepth(Clears);
}

// Stock WARP's bounds test reads a NaN bound as zero. Fixed-point formats
// compare the stored integer with each bound converted like a depth value;
// floating-point formats compare floats. Inclusive at both ends.
bool boundsPass(DepthKind Kind, std::uint32_t Stored, float Min, float Max) {
  for (float *Bound : {&Min, &Max})
    if (std::isnan(*Bound))
      *Bound = 0.0f;
  if (Kind == DepthKind::D32)
    return asFloat(Stored) >= Min && asFloat(Stored) <= Max;
  return encodeDepth(Kind, Min) <= Stored && Stored <= encodeDepth(Kind, Max);
}

const float NaN = std::numeric_limits<float>::quiet_NaN();

// Eight 4-pixel rows, each drawn at z = 0.4 with its own bounds over the
// column depths and an ALWAYS depth test, except the LESS row. Stock WARP
// lets the bounds alone decide the write when the bounds test is on, so
// the LESS comparison has no effect on color.
HRESULT boundsFormatCase(Context &Ctx, DXGI_FORMAT Format) {
  Checker Check{std::string("depth bounds ") + formatName(Format)};
  DepthKind Kind = depthKind(Format);
  struct Row {
    float Min, Max;
    bool Less;
  } Rows[] = {
      {0.25f, 0.75f, false},
      {0.3f, 0.3f, false},
      {0.75f, 0.25f, false},
      {-1.0f, 2.0f, false},
      {0.1000001f, 0.6999999f, false},
      {0.5f, 1.0f, true},
      {NaN, 1.0f, false},
      {0.0f, NaN, false},
  };
  ComPtr<ID3D12PipelineState> Plain, Less;
  PipelineShape Shape;
  Shape.DSV = Format;
  Shape.Depth = depthState(D3D12_COMPARISON_FUNC_ALWAYS, false, true, true);
  HRESULT Result = Ctx.pipeline(Shape, Plain);
  Shape.Depth = depthState(D3D12_COMPARISON_FUNC_LESS, false, true, true);
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Shape, Less);
  Frame F(Ctx);
  if (SUCCEEDED(Result))
    Result = F.begin(Format);
  if (FAILED(Result))
    return Result;
  clearColumns(F);
  for (UINT R = 0; R < std::size(Rows) && SUCCEEDED(Result); ++R) {
    F.List->OMSetDepthBounds(Rows[R].Min, Rows[R].Max);
    std::vector<Vertex> V;
    rect(V, 0, float(R * 4), 32, float(R * 4 + 4), 0.4f, Green);
    Result = F.draw(Rows[R].Less ? Less.Get() : Plain.Get(), V);
  }
  Plane Color, Depth;
  if (SUCCEEDED(Result))
    Result = F.readAll(Color, &Depth);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (FAILED(Result))
    return Result;
  auto Stored = [&](UINT X) { return encodeDepth(Kind, ColumnDepth[X / 4]); };
  Check.depth(Depth, Kind, [&](UINT X, UINT) { return Stored(X); });
  Check.color(Color, [&](UINT X, UINT Y) {
    const Row &R = Rows[Y / 4];
    return boundsPass(Kind, Stored(X), R.Min, R.Max) ? Green : Black;
  });
  return Check.result();
}

D3D12_DEPTH_STENCIL_DESC1 boundsStencil(D3D12_COMPARISON_FUNC Stencil,
                                        D3D12_COMPARISON_FUNC DepthFunc,
                                        bool DepthEnable) {
  D3D12_DEPTH_STENCIL_DESC1 Desc =
      depthState(DepthFunc, DepthEnable, DepthEnable, true);
  Desc.StencilEnable = TRUE;
  Desc.FrontFace = {D3D12_STENCIL_OP_INVERT, D3D12_STENCIL_OP_REPLACE,
                    D3D12_STENCIL_OP_INCR, Stencil};
  Desc.BackFace = Desc.FrontFace;
  return Desc;
}

// Four 8-pixel rows under bounds [0.25, 0.75] with stencil ops INVERT on
// stencil fail, REPLACE (0x80) on depth fail and INCR on pass: no depth
// test, an ALWAYS test writing z = 0.6, a NEVER test writing z = 0.6, and a
// NEVER stencil test. As in stock WARP, the depth comparison only selects
// the stencil op while the bounds alone gate the color and depth writes;
// without a depth test, an out-of-bounds sample keeps its stencil.
HRESULT boundsStencilCase(Context &Ctx, DXGI_FORMAT Format) {
  Checker Check{std::string("depth bounds stencil ") + formatName(Format)};
  DepthKind Kind = depthKind(Format);
  const D3D12_DEPTH_STENCIL_DESC1 States[] = {
      boundsStencil(D3D12_COMPARISON_FUNC_ALWAYS, D3D12_COMPARISON_FUNC_ALWAYS,
                    false),
      boundsStencil(D3D12_COMPARISON_FUNC_ALWAYS, D3D12_COMPARISON_FUNC_ALWAYS,
                    true),
      boundsStencil(D3D12_COMPARISON_FUNC_ALWAYS, D3D12_COMPARISON_FUNC_NEVER,
                    true),
      boundsStencil(D3D12_COMPARISON_FUNC_NEVER, D3D12_COMPARISON_FUNC_ALWAYS,
                    true),
  };
  ComPtr<ID3D12PipelineState> Pipelines[4];
  HRESULT Result = S_OK;
  for (UINT I = 0; I < 4 && SUCCEEDED(Result); ++I) {
    PipelineShape Shape;
    Shape.DSV = Format;
    Shape.Depth = States[I];
    Result = Ctx.pipeline(Shape, Pipelines[I]);
  }
  Frame F(Ctx);
  if (SUCCEEDED(Result))
    Result = F.begin(Format);
  if (FAILED(Result))
    return Result;
  clearColumns(F);
  F.List->OMSetDepthBounds(0.25f, 0.75f);
  F.List->OMSetStencilRef(0x80);
  for (UINT R = 0; R < 4 && SUCCEEDED(Result); ++R) {
    std::vector<Vertex> V;
    rect(V, 0, float(R * 8), 32, float(R * 8 + 8), 0.6f, Green);
    Result = F.draw(Pipelines[R].Get(), V);
  }
  Plane Color, Depth, Stencil;
  if (SUCCEEDED(Result))
    Result = F.readAll(Color, &Depth, &Stencil);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (FAILED(Result))
    return Result;
  auto Stored = [&](UINT X) { return encodeDepth(Kind, ColumnDepth[X / 4]); };
  auto In = [&](UINT X) { return boundsPass(Kind, Stored(X), 0.25f, 0.75f); };
  Check.color(Color, [&](UINT X, UINT Y) {
    return Y / 8 < 3 && In(X) ? Green : Black;
  });
  Check.depth(Depth, Kind, [&](UINT X, UINT Y) {
    UINT R = Y / 8;
    return (R == 1 || R == 2) && In(X) ? encodeDepth(Kind, 0.6f) : Stored(X);
  });
  Check.stencil(Stencil, [&](UINT X, UINT Y) -> UINT {
    switch (Y / 8) {
    case 0:
      return In(X) ? 0x11 : 0x10;
    case 1:
      return 0x11;
    case 2:
      return 0x80;
    default:
      return 0xef;
    }
  });
  return Check.result();
}

enum class BoundsUse { Default, NoDSV, NoTests };

// A fresh list starts with bounds [0, 1], which pass at both column ends.
// Without a depth-stencil view, or with neither the depth nor the stencil
// test enabled, stock WARP ignores the bounds.
HRESULT boundsDefaultCase(Context &Ctx, BoundsUse Use) {
  bool WithDepth = Use != BoundsUse::NoDSV;
  Checker Check{Use == BoundsUse::Default ? "depth bounds default"
                : WithDepth               ? "depth bounds without tests"
                                          : "depth bounds no DSV"};
  ComPtr<ID3D12PipelineState> Pipeline;
  PipelineShape Shape;
  Shape.DSV = WithDepth ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_UNKNOWN;
  Shape.Depth = depthState(D3D12_COMPARISON_FUNC_ALWAYS, false,
                           Use == BoundsUse::Default, true);
  HRESULT Result = Ctx.pipeline(Shape, Pipeline);
  Frame F(Ctx);
  if (SUCCEEDED(Result))
    Result = F.begin(Shape.DSV);
  if (FAILED(Result))
    return Result;
  if (WithDepth)
    clearColumns(F);
  if (Use != BoundsUse::Default)
    F.List->OMSetDepthBounds(0.75f, 0.25f);
  std::vector<Vertex> V;
  rect(V, 0, 0, 32, 32, 0.4f, Green);
  Result = F.draw(Pipeline.Get(), V);
  Plane Color;
  if (SUCCEEDED(Result))
    Result = F.readAll(Color);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (FAILED(Result))
    return Result;
  Check.color(Color, [](UINT, UINT) { return Green; });
  return Check.result();
}

// A bundle draws rows 0-7 with the bounds it inherits, sets [0.25, 0.75]
// and draws rows 8-15; the direct list then draws rows 16-31 after the
// bundle returns.
HRESULT boundsBundleCase(Context &Ctx) {
  Checker Check{"depth bounds bundle"};
  ComPtr<ID3D12PipelineState> Pipeline;
  PipelineShape Shape;
  Shape.DSV = DXGI_FORMAT_D32_FLOAT;
  Shape.Depth = depthState(D3D12_COMPARISON_FUNC_ALWAYS, false, true, true);
  HRESULT Result = Ctx.pipeline(Shape, Pipeline);
  Frame F(Ctx);
  if (SUCCEEDED(Result))
    Result = F.begin(Shape.DSV);
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList1> Bundle;
  if (SUCCEEDED(Result))
    Result =
        check("Create bundle allocator",
              Ctx.Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_BUNDLE,
                                                 IID_PPV_ARGS(&Allocator)));
  if (SUCCEEDED(Result))
    Result = check("Create bundle",
                   Ctx.Device->CreateCommandList(
                       0, D3D12_COMMAND_LIST_TYPE_BUNDLE, Allocator.Get(),
                       Pipeline.Get(), IID_PPV_ARGS(&Bundle)));
  std::vector<Vertex> Top, Middle, Bottom;
  rect(Top, 0, 0, 32, 8, 0.4f, Green);
  rect(Middle, 0, 8, 32, 16, 0.4f, Green);
  rect(Bottom, 0, 16, 32, 32, 0.4f, Green);
  D3D12_VERTEX_BUFFER_VIEW TopView, MiddleView;
  if (SUCCEEDED(Result))
    Result = F.vertices(Top, TopView);
  if (SUCCEEDED(Result))
    Result = F.vertices(Middle, MiddleView);
  if (FAILED(Result))
    return Result;
  Bundle->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  Bundle->IASetVertexBuffers(0, 1, &TopView);
  Bundle->DrawInstanced(6, 1, 0, 0);
  Bundle->OMSetDepthBounds(0.25f, 0.75f);
  Bundle->IASetVertexBuffers(0, 1, &MiddleView);
  Bundle->DrawInstanced(6, 1, 0, 0);
  Result = check("Close bundle", Bundle->Close());
  if (FAILED(Result))
    return Result;
  clearColumns(F);
  F.List->OMSetDepthBounds(0.5f, 1.0f);
  F.List->SetPipelineState(Pipeline.Get());
  F.List->ExecuteBundle(Bundle.Get());
  Result = F.draw(Pipeline.Get(), Bottom);
  Plane Color;
  if (SUCCEEDED(Result))
    Result = F.readAll(Color);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (FAILED(Result))
    return Result;
  Check.color(Color, [](UINT X, UINT Y) {
    float Z = ColumnDepth[X / 4];
    bool Pass = Y < 8    ? Z >= 0.5f
                : Y < 16 ? Z >= 0.25f && Z <= 0.75f
                         : Z >= 0.25f && Z <= 0.75f;
    return Pass ? Green : Black;
  });
  return Check.result();
}

HRESULT exerciseDepthBounds(Context &Ctx) {
  HRESULT Status = S_OK;
  for (DXGI_FORMAT Format : DepthFormats) {
    if (FAILED(boundsFormatCase(Ctx, Format)))
      Status = E_FAIL;
    if (hasStencil(Format) && FAILED(boundsStencilCase(Ctx, Format)))
      Status = E_FAIL;
  }
  for (BoundsUse Use :
       {BoundsUse::Default, BoundsUse::NoDSV, BoundsUse::NoTests})
    if (FAILED(boundsDefaultCase(Ctx, Use)))
      Status = E_FAIL;
  if (FAILED(boundsBundleCase(Ctx)))
    Status = E_FAIL;
  return Status;
}

struct ModeEntry {
  const wchar_t *Name;
  HRESULT (*Run)(Context &);
};

constexpr ModeEntry Modes[] = {
    {L"depth-bounds", exerciseDepthBounds},
};
} // namespace

bool isGraphicsRasterFeaturesMode(const wchar_t *Mode) {
  for (const ModeEntry &M : Modes)
    if (std::wcscmp(Mode, M.Name) == 0)
      return true;
  return false;
}

// --[reference-]graphics-pipeline MODE PREFIX, where PREFIX-<Entry>.dxil
// holds each GraphicsRasterFeatures.hlsl entry.
HRESULT exerciseGraphicsRasterFeatures(ID3D12Device *Device,
                                       ID3D12CommandQueue *Queue,
                                       const wchar_t *Mode,
                                       const wchar_t *Prefix) {
  Context Ctx;
  Ctx.Device = Device;
  Ctx.Queue = Queue;
  Ctx.Prefix = Prefix;
  HRESULT Result = Ctx.init();
  if (FAILED(Result))
    return Result;
  for (const ModeEntry &M : Modes)
    if (std::wcscmp(Mode, M.Name) == 0)
      return M.Run(Ctx);
  return E_INVALIDARG;
}
