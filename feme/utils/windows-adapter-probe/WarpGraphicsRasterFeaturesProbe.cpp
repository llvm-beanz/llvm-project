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
  // Bytecode that overrides the VS and PS fixtures when set.
  D3D12_SHADER_BYTECODE VSCode{}, PSCode{};
  bool Target = true;
  DXGI_FORMAT DSV = DXGI_FORMAT_UNKNOWN;
  D3D12_DEPTH_STENCIL_DESC1 Depth = depthState();
  D3D12_RASTERIZER_DESC Raster = rasterState();
  // Optional geometry and tessellation stage fixtures.
  const wchar_t *GS = nullptr, *HS = nullptr, *DS = nullptr;
  const D3D12_VIEW_INSTANCING_DESC *ViewInstancing = nullptr;
  UINT Samples = 1;
  UINT SampleMask = UINT_MAX;
  D3D12_PRIMITIVE_TOPOLOGY_TYPE Topology =
      D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  // Back-face stencil masks; when set, the stream uses DEPTH_STENCIL2.
  int BackReadMask = -1, BackWriteMask = -1;
  // When set, the stream uses RASTERIZER2 with this float bias and line mode.
  bool Raster2 = false;
  float DepthBias2 = 0;
  D3D12_LINE_RASTERIZATION_MODE LineMode =
      D3D12_LINE_RASTERIZATION_MODE_ALIASED;
  D3D12_PIPELINE_STATE_FLAGS Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
  D3D12_INDEX_BUFFER_STRIP_CUT_VALUE StripCut =
      D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
  UINT Targets = 1;
};

struct Context {
  ID3D12Device *Device = nullptr;
  ID3D12CommandQueue *Queue = nullptr;
  // Input layout, a root UAV at u0 and a table of UAVs u1-u2, all visible
  // to every stage.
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
    D3D12_DESCRIPTOR_RANGE Range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 1, 0, 0};
    Params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    Params[1].DescriptorTable = {1, &Range};
    Params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC Desc{};
    Desc.NumParameters = 2;
    Desc.pParameters = Params;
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
    D3D12_SHADER_BYTECODE VS = Shape.VSCode, PS = Shape.PSCode;
    HRESULT Result = S_OK;
    if (!VS.pShaderBytecode)
      Result = shader(Shape.VS, VS);
    if (SUCCEEDED(Result) && Shape.PS && !PS.pShaderBytecode)
      Result = shader(Shape.PS, PS);
    D3D12_SHADER_BYTECODE GS{}, HS{}, DS{};
    if (SUCCEEDED(Result) && Shape.GS)
      Result = shader(Shape.GS, GS);
    if (SUCCEEDED(Result) && Shape.HS)
      Result = shader(Shape.HS, HS);
    if (SUCCEEDED(Result) && Shape.DS)
      Result = shader(Shape.DS, DS);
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
      Formats.NumRenderTargets = Shape.Targets;
      for (UINT I = 0; I < Shape.Targets; ++I)
        Formats.RTFormats[I] = DXGI_FORMAT_R32G32B32A32_FLOAT;
    }
    Stream S;
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, Root.Get());
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, VS);
    if (PS.pShaderBytecode)
      S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, PS);
    if (GS.pShaderBytecode)
      S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS, GS);
    if (HS.pShaderBytecode)
      S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS, HS);
    if (DS.pShaderBytecode)
      S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS, DS);
    if (Shape.ViewInstancing)
      S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING,
            *Shape.ViewInstancing);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, Blend);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, Shape.SampleMask);
    if (Shape.Raster2) {
      const D3D12_RASTERIZER_DESC &R = Shape.Raster;
      D3D12_RASTERIZER_DESC2 Raster2{
          R.FillMode,          R.CullMode,       R.FrontCounterClockwise,
          Shape.DepthBias2,    R.DepthBiasClamp, R.SlopeScaledDepthBias,
          R.DepthClipEnable,   Shape.LineMode,   R.ForcedSampleCount,
          R.ConservativeRaster};
      S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2, Raster2);
    } else {
      S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, Shape.Raster);
    }
    if (Shape.BackReadMask >= 0) {
      const D3D12_DEPTH_STENCIL_DESC1 &D = Shape.Depth;
      auto Face = [](const D3D12_DEPTH_STENCILOP_DESC &Op, UINT Read,
                     UINT Write) {
        return D3D12_DEPTH_STENCILOP_DESC1{
            Op.StencilFailOp, Op.StencilDepthFailOp, Op.StencilPassOp,
            Op.StencilFunc,   UINT8(Read),           UINT8(Write)};
      };
      D3D12_DEPTH_STENCIL_DESC2 Depth2{
          D.DepthEnable,
          D.DepthWriteMask,
          D.DepthFunc,
          D.StencilEnable,
          Face(D.FrontFace, D.StencilReadMask, D.StencilWriteMask),
          Face(D.BackFace, UINT(Shape.BackReadMask), UINT(Shape.BackWriteMask)),
          D.DepthBoundsTestEnable};
      S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2, Depth2);
    } else {
      S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1, Shape.Depth);
    }
    if (Shape.Flags)
      S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS, Shape.Flags);
    if (Shape.StripCut)
      S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE,
            Shape.StripCut);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT,
          D3D12_INPUT_LAYOUT_DESC{Elements, UINT(std::size(Elements))});
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY,
          HS.pShaderBytecode ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH
                             : Shape.Topology);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, Formats);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, Shape.DSV);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC,
          DXGI_SAMPLE_DESC{Shape.Samples, 0});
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

  HRESULT begin(DXGI_FORMAT DepthFormat, UINT Samples = 1) {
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
    Desc.SampleDesc.Count = Samples;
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
    Desc.Format = DXGI_FORMAT_R32_UINT;
    Desc.SampleDesc.Count = 1;
    Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (SUCCEEDED(Result))
      Result = check(
          "Create texture UAV",
          Device->CreateCommittedResource(&Default, D3D12_HEAP_FLAG_NONE, &Desc,
                                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          nullptr, IID_PPV_ARGS(&TextureUAV)));
    if (SUCCEEDED(Result))
      Result =
          check("Create typed UAV",
                createBuffer(Device, D3D12_HEAP_TYPE_DEFAULT, 4096,
                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS, TypedUAV,
                             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
    D3D12_DESCRIPTOR_HEAP_DESC ViewDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    if (SUCCEEDED(Result))
      Result =
          check("Create view heap",
                Device->CreateDescriptorHeap(&ViewDesc, IID_PPV_ARGS(&Views)));
    if (FAILED(Result))
      return Result;
    D3D12_CPU_DESCRIPTOR_HANDLE View =
        Views->GetCPUDescriptorHandleForHeapStart();
    Device->CreateUnorderedAccessView(TextureUAV.Get(), nullptr, nullptr, View);
    View.ptr += Device->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_UNORDERED_ACCESS_VIEW_DESC Typed{};
    Typed.Format = DXGI_FORMAT_R32_UINT;
    Typed.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    Typed.Buffer.NumElements = 1024;
    Device->CreateUnorderedAccessView(TypedUAV.Get(), nullptr, &Typed, View);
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
    ID3D12DescriptorHeap *Heaps[] = {Views.Get()};
    List->SetDescriptorHeaps(1, Heaps);
    List->SetGraphicsRootDescriptorTable(
        1, Views->GetGPUDescriptorHandleForHeapStart());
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

  // Draws \p Vertices, first binding \p Pipeline unless it is null.
  HRESULT draw(ID3D12PipelineState *Pipeline,
               const std::vector<Vertex> &Vertices) {
    D3D12_VERTEX_BUFFER_VIEW View;
    HRESULT Result = vertices(Vertices, View);
    if (FAILED(Result))
      return Result;
    if (Pipeline)
      List->SetPipelineState(Pipeline);
    List->IASetVertexBuffers(0, 1, &View);
    List->DrawInstanced(UINT(Vertices.size()), 1, 0, 0);
    return S_OK;
  }

  // Uploads \p Bytes bytes into a new upload-heap buffer.
  HRESULT upload(const void *Data, UINT64 Bytes, ComPtr<ID3D12Resource> &Out) {
    HRESULT Result =
        check("Create upload buffer",
              createBuffer(Ctx.Device, D3D12_HEAP_TYPE_UPLOAD, Bytes,
                           D3D12_RESOURCE_STATE_GENERIC_READ, Out));
    void *Mapped = nullptr;
    D3D12_RANGE Empty{0, 0};
    if (SUCCEEDED(Result))
      Result = check("Map upload buffer", Out->Map(0, &Empty, &Mapped));
    if (FAILED(Result))
      return Result;
    std::memcpy(Mapped, Data, size_t(Bytes));
    Out->Unmap(0, nullptr);
    Keep.push_back(Out);
    return S_OK;
  }

  // Draws \p Indices (16-bit) of \p Vertices with \p Pipeline bound unless
  // it is null.
  HRESULT drawIndexed(ID3D12PipelineState *Pipeline,
                      const std::vector<Vertex> &Vertices,
                      const std::vector<std::uint16_t> &Indices) {
    D3D12_VERTEX_BUFFER_VIEW View;
    HRESULT Result = vertices(Vertices, View);
    ComPtr<ID3D12Resource> IndexBuffer;
    if (SUCCEEDED(Result))
      Result = upload(Indices.data(), Indices.size() * 2, IndexBuffer);
    if (FAILED(Result))
      return Result;
    D3D12_INDEX_BUFFER_VIEW IndexView{IndexBuffer->GetGPUVirtualAddress(),
                                      UINT(Indices.size() * 2),
                                      DXGI_FORMAT_R16_UINT};
    if (Pipeline)
      List->SetPipelineState(Pipeline);
    List->IASetVertexBuffers(0, 1, &View);
    List->IASetIndexBuffer(&IndexView);
    List->DrawIndexedInstanced(UINT(Indices.size()), 1, 0, 0, 0);
    return S_OK;
  }

  // Creates a texture from tightly packed subresources and leaves it in
  // \p State.
  HRESULT texture(const D3D12_RESOURCE_DESC &Desc,
                  const std::vector<std::vector<unsigned char>> &Data,
                  D3D12_RESOURCE_STATES State, ComPtr<ID3D12Resource> &Out) {
    D3D12_HEAP_PROPERTIES Default{D3D12_HEAP_TYPE_DEFAULT};
    HRESULT Result =
        check("Create texture",
              Ctx.Device->CreateCommittedResource(
                  &Default, D3D12_HEAP_FLAG_NONE, &Desc,
                  D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&Out)));
    UINT Count = UINT(Data.size());
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> Footprints(Count);
    std::vector<UINT> Rows(Count);
    std::vector<UINT64> RowBytes(Count);
    UINT64 Total = 0;
    Ctx.Device->GetCopyableFootprints(&Desc, 0, Count, 0, Footprints.data(),
                                      Rows.data(), RowBytes.data(), &Total);
    std::vector<unsigned char> Staging(static_cast<size_t>(Total));
    for (UINT S = 0; S < Count; ++S)
      for (UINT Y = 0; Y < Rows[S]; ++Y)
        std::memcpy(Staging.data() + Footprints[S].Offset +
                        Y * Footprints[S].Footprint.RowPitch,
                    Data[S].data() + Y * RowBytes[S], size_t(RowBytes[S]));
    ComPtr<ID3D12Resource> Upload;
    if (SUCCEEDED(Result))
      Result = upload(Staging.data(), Total, Upload);
    if (FAILED(Result))
      return Result;
    for (UINT S = 0; S < Count; ++S) {
      D3D12_TEXTURE_COPY_LOCATION Dst{
          Out.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      Dst.SubresourceIndex = S;
      D3D12_TEXTURE_COPY_LOCATION Src{Upload.Get(),
                                      D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      Src.PlacedFootprint = Footprints[S];
      List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
    }
    transition(Out.Get(), D3D12_RESOURCE_STATE_COPY_DEST, State);
    Keep.push_back(Out);
    return S_OK;
  }

  // Replaces the render target with a cleared \p Slices-slice array, bound
  // through one array view.
  HRESULT arrayTarget(UINT Slices) {
    D3D12_HEAP_PROPERTIES Default{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC Desc{};
    Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    Desc.Width = Desc.Height = Size;
    Desc.DepthOrArraySize = UINT16(Slices);
    Desc.MipLevels = 1;
    Desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    Desc.SampleDesc.Count = 1;
    Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    // The list still clears the original target.
    Keep.push_back(Target);
    Target.Reset();
    HRESULT Result = check("Create array render target",
                           Ctx.Device->CreateCommittedResource(
                               &Default, D3D12_HEAP_FLAG_NONE, &Desc,
                               D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                               IID_PPV_ARGS(&Target)));
    if (FAILED(Result))
      return Result;
    D3D12_RENDER_TARGET_VIEW_DESC View{};
    View.Format = Desc.Format;
    View.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
    View.Texture2DArray.ArraySize = Slices;
    Ctx.Device->CreateRenderTargetView(Target.Get(), &View, RTV);
    const float Clear[4] = {0, 0, 0, 0};
    List->ClearRenderTargetView(RTV, Clear, 0, nullptr);
    List->OMSetRenderTargets(1, &RTV, FALSE, nullptr);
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

  // Resolves the multisampled render target into a new texture and copies
  // that back.
  HRESULT readResolved(Plane &Out) {
    D3D12_RESOURCE_DESC Desc = Target->GetDesc();
    Desc.SampleDesc = {1, 0};
    Desc.Alignment = 0;
    Desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    D3D12_HEAP_PROPERTIES Default{D3D12_HEAP_TYPE_DEFAULT};
    ComPtr<ID3D12Resource> Resolved;
    HRESULT Result = check("Create resolve target",
                           Ctx.Device->CreateCommittedResource(
                               &Default, D3D12_HEAP_FLAG_NONE, &Desc,
                               D3D12_RESOURCE_STATE_RESOLVE_DEST, nullptr,
                               IID_PPV_ARGS(&Resolved)));
    if (FAILED(Result))
      return Result;
    transition(Target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
               D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
    List->ResolveSubresource(Resolved.Get(), 0, Target.Get(), 0, Desc.Format);
    transition(Resolved.Get(), D3D12_RESOURCE_STATE_RESOLVE_DEST,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
    Keep.push_back(Resolved);
    return read(Resolved.Get(), 0, Out);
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
  ComPtr<ID3D12DescriptorHeap> RTVs, DSVs, Views;
  ComPtr<ID3D12Resource> Target, Depth, UAV, TextureUAV, TypedUAV;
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

//===----------------------------------------------------------------------===//
// Rasterizer ordered views: per-pixel primitive order.
//===----------------------------------------------------------------------===//

// The rov fixtures for the shader model 5.1 (DXBC) run.
constexpr char RovSource[] = R"(
struct VSIn { float3 Pos : POSITION; float4 C : COLOR; };
struct VSOut { float4 Pos : SV_Position; float4 C : COLOR; };
VSOut DepthVS(VSIn In) {
  VSOut Out;
  Out.Pos = float4(In.Pos.x / 16.0 - 1.0, 1.0 - In.Pos.y / 16.0, In.Pos.z, 1.0);
  Out.C = In.C;
  return Out;
}
RasterizerOrderedByteAddressBuffer RawROV : register(u0);
RasterizerOrderedTexture2D<uint> TexROV : register(u1);
RasterizerOrderedBuffer<uint> TypedROV : register(u2);
float4 RovPS(VSOut In) : SV_Target {
  uint2 P = uint2(In.Pos.xy);
  uint Id = uint(In.C.x + 0.5);
  uint I = P.y * 32 + P.x;
  TexROV[P] = TexROV[P] * 3 + Id;
  RawROV.Store(I * 4, RawROV.Load(I * 4) * 5 + Id);
  TypedROV[I] = TypedROV[I] * 7 + Id;
  return float4(0, 1, 0, 1);
}
)";

HRESULT compileDxbc(Context &Ctx, const char *Entry, const char *Profile,
                    D3D12_SHADER_BYTECODE &Out) {
  ComPtr<ID3DBlob> Code, Errors;
  HRESULT Result = D3DCompile(RovSource, sizeof(RovSource) - 1, "rov", nullptr,
                              nullptr, Entry, Profile, 0, 0, &Code, &Errors);
  if (FAILED(Result)) {
    if (Errors)
      std::fprintf(stderr, "%s\n",
                   static_cast<const char *>(Errors->GetBufferPointer()));
    return check("D3DCompile", Result);
  }
  auto *Bytes = static_cast<const unsigned char *>(Code->GetBufferPointer());
  Ctx.Blobs.emplace_back(Bytes, Bytes + Code->GetBufferSize());
  Out = {Ctx.Blobs.back().data(), Ctx.Blobs.back().size()};
  return S_OK;
}

// Overlapping rectangles, each tagged with an id: the first draw's six in
// one call, then a second draw's two.
struct TaggedRect {
  float X0, Y0, X1, Y1;
  UINT Id;
};
constexpr TaggedRect RovRects[] = {
    {0, 0, 32, 32, 1},  {0, 0, 24, 24, 2},  {8, 8, 32, 32, 3},
    {4, 4, 28, 28, 4},  {0, 12, 32, 20, 5}, {0, 0, 32, 32, 6},
    {0, 16, 16, 32, 7}, {2, 0, 30, 32, 8},
};
constexpr UINT RovFirstDraw = 6;

// Every pixel folds the ids of the rectangles covering it, in primitive
// order, into each view: v * K + id with K = 3 (texture), 5 (raw buffer)
// and 7 (typed buffer), wrapping modulo 2^32.
HRESULT rovCase(Context &Ctx, bool Dxbc) {
  Checker Check{Dxbc ? "rov DXBC" : "rov DXIL"};
  PipelineShape Shape;
  Shape.PS = L"RovPS";
  HRESULT Result = S_OK;
  if (Dxbc) {
    Result = compileDxbc(Ctx, "DepthVS", "vs_5_1", Shape.VSCode);
    if (SUCCEEDED(Result))
      Result = compileDxbc(Ctx, "RovPS", "ps_5_1", Shape.PSCode);
  }
  ComPtr<ID3D12PipelineState> Pipeline;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Shape, Pipeline);
  Frame F(Ctx);
  if (SUCCEEDED(Result))
    Result = F.begin(DXGI_FORMAT_UNKNOWN);
  if (FAILED(Result))
    return Result;
  std::vector<Vertex> First, Second;
  for (UINT I = 0; I < std::size(RovRects); ++I) {
    const TaggedRect &R = RovRects[I];
    rect(I < RovFirstDraw ? First : Second, R.X0, R.Y0, R.X1, R.Y1, 0.5f,
         {float(R.Id), 0, 0, 1});
  }
  Result = F.draw(Pipeline.Get(), First);
  if (SUCCEEDED(Result))
    Result = F.draw(Pipeline.Get(), Second);
  Plane Color, Texture, Raw, Typed;
  if (SUCCEEDED(Result))
    Result = F.readAll(Color);
  if (SUCCEEDED(Result)) {
    F.transition(F.TextureUAV.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                 D3D12_RESOURCE_STATE_COPY_SOURCE);
    Result = F.read(F.TextureUAV.Get(), 0, Texture);
  }
  if (SUCCEEDED(Result))
    Result =
        F.readBuffer(F.UAV.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, Raw);
  if (SUCCEEDED(Result))
    Result = F.readBuffer(F.TypedUAV.Get(),
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS, Typed);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (FAILED(Result))
    return Result;
  Check.color(Color, [](UINT, UINT) { return Green; });
  for (UINT Y = 0; Y < Size; ++Y)
    for (UINT X = 0; X < Size; ++X) {
      std::uint32_t Want[3] = {0, 0, 0};
      for (const TaggedRect &R : RovRects)
        if (X + 0.5f > R.X0 && X + 0.5f < R.X1 && Y + 0.5f > R.Y0 &&
            Y + 0.5f < R.Y1) {
          Want[0] = Want[0] * 3 + R.Id;
          Want[1] = Want[1] * 5 + R.Id;
          Want[2] = Want[2] * 7 + R.Id;
        }
      UINT I = Y * Size + X;
      std::uint32_t Got[3] = {Texture.at<std::uint32_t>(X, Y),
                              Raw.at<std::uint32_t>(I, 0),
                              Typed.at<std::uint32_t>(I, 0)};
      const char *Names[3] = {"texture", "raw", "typed"};
      for (UINT V = 0; V < 3; ++V)
        if (Got[V] != Want[V])
          Check.fail("%s (%u,%u) got 0x%08x expected 0x%08x", Names[V], X, Y,
                     Got[V], Want[V]);
    }
  return Check.result();
}

HRESULT exerciseRov(Context &Ctx) {
  D3D12_FEATURE_DATA_D3D12_OPTIONS Options{};
  HRESULT Status =
      check("Query options",
            Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS,
                                            &Options, sizeof(Options)));
  if (SUCCEEDED(Status) && !Options.ROVsSupported)
    Status = check("ROVsSupported", E_FAIL);
  for (bool Dxbc : {false, true})
    if (FAILED(rovCase(Ctx, Dxbc)))
      Status = E_FAIL;
  return Status;
}

//===----------------------------------------------------------------------===//
// Shader stencil references (feature level 11_1).
//===----------------------------------------------------------------------===//

// Columns of 4 pixels take references from the shader: the first draw
// replaces the cleared 0x10 with each column's reference, and the second
// increments (wrapping) where its own shader reference equals the stored
// value, on every other row, and zeroes elsewhere. References use their low
// 8 bits.
HRESULT stencilRefCase(Context &Ctx, DXGI_FORMAT Format) {
  Checker Check{std::string("stencil ref ") + formatName(Format)};
  constexpr UINT Refs[] = {0, 1, 0x10, 0x7f, 0x80, 0xff, 0x1a5, 0x300};
  constexpr UINT Seconds[] = {0, 2, 0x10, 0x7f, 0x81, 0xff, 0xa5, 0x300};
  D3D12_DEPTH_STENCIL_DESC1 Replace = depthState();
  Replace.StencilEnable = TRUE;
  Replace.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                       D3D12_STENCIL_OP_REPLACE, D3D12_COMPARISON_FUNC_ALWAYS};
  Replace.BackFace = Replace.FrontFace;
  D3D12_DEPTH_STENCIL_DESC1 Equal = Replace;
  Equal.FrontFace = {D3D12_STENCIL_OP_ZERO, D3D12_STENCIL_OP_KEEP,
                     D3D12_STENCIL_OP_INCR, D3D12_COMPARISON_FUNC_EQUAL};
  Equal.BackFace = Equal.FrontFace;
  ComPtr<ID3D12PipelineState> First, Second;
  PipelineShape Shape;
  Shape.PS = L"StencilRefPS";
  Shape.DSV = Format;
  Shape.Depth = Replace;
  HRESULT Result = Ctx.pipeline(Shape, First);
  Shape.Depth = Equal;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Shape, Second);
  Frame F(Ctx);
  if (SUCCEEDED(Result))
    Result = F.begin(Format);
  if (FAILED(Result))
    return Result;
  F.clearDepth({{{0, 0, LONG(Size), LONG(Size)}, 1.0f, 0x10}});
  F.List->OMSetStencilRef(0x33);
  std::vector<Vertex> A, B;
  for (UINT C = 0; C < 8; ++C) {
    rect(A, float(C * 4), 0, float(C * 4 + 4), 32, 0.5f,
         {float(Refs[C]), 0, 0, 1});
    for (UINT R = 0; R < 4; ++R)
      rect(B, float(C * 4), float(R * 8), float(C * 4 + 4), float(R * 8 + 4),
           0.5f, {float(Seconds[C]), 0, 0, 1});
  }
  Result = F.draw(First.Get(), A);
  if (SUCCEEDED(Result))
    Result = F.draw(Second.Get(), B);
  Plane Color, Stencil;
  if (SUCCEEDED(Result))
    Result = F.readAll(Color, nullptr, &Stencil);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (FAILED(Result))
    return Result;
  Check.color(Color, [](UINT, UINT) { return Green; });
  Check.stencil(Stencil, [&](UINT X, UINT Y) -> UINT {
    UINT Stored = Refs[X / 4] & 0xff;
    if (Y % 8 >= 4)
      return Stored;
    return (Seconds[X / 4] & 0xff) == Stored ? (Stored + 1) & 0xff : 0;
  });
  return Check.result();
}

HRESULT exerciseStencilRef(Context &Ctx) {
  D3D12_FEATURE_DATA_D3D12_OPTIONS Options{};
  HRESULT Status =
      check("Query options",
            Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS,
                                            &Options, sizeof(Options)));
  if (SUCCEEDED(Status) && !Options.PSSpecifiedStencilRefSupported)
    Status = check("PSSpecifiedStencilRefSupported", E_FAIL);
  for (DXGI_FORMAT Format :
       {DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_D32_FLOAT_S8X24_UINT})
    if (FAILED(stencilRefCase(Ctx, Format)))
      Status = E_FAIL;
  return Status;
}

//===----------------------------------------------------------------------===//
// View instancing: the VIEW_INSTANCING subobject, SV_ViewID in every stage,
// the per-view viewport and render-target array offsets and
// SetViewInstanceMask.
//===----------------------------------------------------------------------===//

constexpr UINT ViewSlices = 6;

// A rectangle in viewport pixel coordinates with its draw tag and the
// render-target and viewport array indices ViewIndexVS writes.
struct ViewRect {
  float X0, Y0, X1, Y1;
  UINT Tag, RT, VP;
};

struct ViewCase {
  const char *Name;
  const wchar_t *VS, *PS, *GS, *HS, *DS;
  // ViewIndexVS/ViewIndexPS: the shader writes and reads back the indices.
  bool Indices;
  UINT Count;
  D3D12_VIEW_INSTANCE_LOCATION Locations[4];
  bool Masking;
  // The list's SetViewInstanceMask calls, in order.
  std::vector<UINT> Masks;
  // The pixel shader's VSView for view v is v * Fold.
  UINT Fold;
  std::vector<ViewRect> Rects;
};

const std::vector<ViewRect> ViewRects = {{0, 0, 32, 32, 1, 0, 0},
                                         {8, 8, 24, 24, 2, 0, 0}};

// Like stock, the view-instance mask is queue state: it starts at 0, a list
// that does not set it inherits the last list's, and masks with bits past
// the four views are ignored. The cases run in order on one queue.
const ViewCase ViewCases[] = {
    {"view-instancing initial mask",
     L"ViewVS",
     L"ViewPS",
     nullptr,
     nullptr,
     nullptr,
     false,
     2,
     {{0, 0}, {1, 1}},
     true,
     {},
     1,
     ViewRects},
    {"view-instancing four views",
     L"ViewVS",
     L"ViewPS",
     nullptr,
     nullptr,
     nullptr,
     false,
     4,
     {{0, 0}, {1, 1}, {2, 3}, {3, 5}},
     false,
     {0x5},
     1,
     ViewRects},
    {"view-instancing inherited mask",
     L"ViewVS",
     L"ViewPS",
     nullptr,
     nullptr,
     nullptr,
     false,
     4,
     {{0, 0}, {1, 1}, {2, 3}, {3, 5}},
     true,
     {},
     1,
     ViewRects},
    {"view-instancing masked",
     L"ViewVS",
     L"ViewPS",
     nullptr,
     nullptr,
     nullptr,
     false,
     4,
     {{0, 0}, {1, 1}, {2, 3}, {3, 5}},
     true,
     {0xa, 0x3a},
     1,
     ViewRects},
    {"view-instancing one view",
     L"ViewVS",
     L"ViewPS",
     nullptr,
     nullptr,
     nullptr,
     false,
     1,
     {{2, 4}},
     false,
     {},
     1,
     ViewRects},
    {"view-instancing geometry shader",
     L"ViewVS",
     L"ViewPS",
     L"ViewGS",
     nullptr,
     nullptr,
     false,
     2,
     {{1, 2}, {2, 0}},
     false,
     {},
     17,
     ViewRects},
    {"view-instancing tessellation",
     L"ViewVS",
     L"ViewPS",
     nullptr,
     L"ViewHS",
     L"ViewDS",
     false,
     2,
     {{3, 1}, {0, 4}},
     false,
     {},
     4369,
     ViewRects},
    {"view-instancing shader indices",
     L"ViewIndexVS",
     L"ViewIndexPS",
     nullptr,
     nullptr,
     nullptr,
     true,
     2,
     {{1, 1}, {0, 2}},
     false,
     {},
     17,
     {{0, 0, 32, 32, 1, 1, 2}, {8, 8, 24, 24, 2, 4, 0}}},
};

HRESULT viewCase(Context &Ctx, const ViewCase &Case, UINT &QueueMask) {
  Checker Check{Case.Name};
  D3D12_VIEW_INSTANCING_DESC Desc{
      Case.Count, Case.Locations,
      Case.Masking ? D3D12_VIEW_INSTANCING_FLAG_ENABLE_VIEW_INSTANCE_MASKING
                   : D3D12_VIEW_INSTANCING_FLAG_NONE};
  PipelineShape Shape;
  Shape.VS = Case.VS;
  Shape.PS = Case.PS;
  Shape.GS = Case.GS;
  Shape.HS = Case.HS;
  Shape.DS = Case.DS;
  Shape.ViewInstancing = &Desc;
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = Ctx.pipeline(Shape, Pipeline);
  Frame F(Ctx);
  if (SUCCEEDED(Result))
    Result = F.begin(DXGI_FORMAT_UNKNOWN);
  if (SUCCEEDED(Result))
    Result = F.arrayTarget(ViewSlices);
  if (FAILED(Result))
    return Result;
  // Viewport i is the i-th 16x16 quadrant; every scissor is the target.
  D3D12_VIEWPORT Viewports[4];
  D3D12_RECT Scissors[4];
  for (UINT I = 0; I < 4; ++I) {
    Viewports[I] = {float(I % 2 * 16), float(I / 2 * 16), 16, 16, 0, 1};
    Scissors[I] = {0, 0, LONG(Size), LONG(Size)};
  }
  F.List->RSSetViewports(4, Viewports);
  F.List->RSSetScissorRects(4, Scissors);
  for (UINT Mask : Case.Masks) {
    F.List->SetViewInstanceMask(Mask);
    if (Mask < 16)
      QueueMask = Mask;
  }
  F.List->SetPipelineState(Pipeline.Get());
  F.List->IASetPrimitiveTopology(
      Case.HS ? D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST
              : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  // One draw per rectangle: stock transforms a batch of vertices through
  // its first vertex's viewport.
  for (const ViewRect &R : Case.Rects) {
    std::vector<Vertex> Vertices;
    rect(Vertices, R.X0, R.Y0, R.X1, R.Y1, 0.5f,
         {float(R.Tag), float(R.RT), float(R.VP), 1});
    D3D12_VERTEX_BUFFER_VIEW View;
    Result = F.vertices(Vertices, View);
    if (FAILED(Result))
      return Result;
    F.List->IASetVertexBuffers(0, 1, &View);
    F.List->DrawInstanced(UINT(Vertices.size()), 1, 0, 0);
  }
  F.transition(F.Target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
  Plane Slices[ViewSlices];
  for (UINT S = 0; S < ViewSlices && SUCCEEDED(Result); ++S)
    Result = F.read(F.Target.Get(), S, Slices[S]);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (FAILED(Result))
    return Result;
  // Each view replays the draw with the location's offsets added to the
  // shader's indices; an index past the array selects slice 0.
  std::vector<Color> Want(ViewSlices * Size * Size, Black);
  for (UINT V = 0; V < Case.Count; ++V) {
    if (Case.Masking && !(QueueMask >> V & 1))
      continue;
    for (const ViewRect &R : Case.Rects) {
      UINT Layer = R.RT + Case.Locations[V].RenderTargetArrayIndex;
      if (Layer >= ViewSlices)
        Layer = 0;
      UINT VP = R.VP + Case.Locations[V].ViewportArrayIndex;
      UINT OX = VP % 2 * 16, OY = VP / 2 * 16;
      Color C = Case.Indices
                    ? Color{float(V * Case.Fold), float(R.RT), float(R.VP),
                            float(R.Tag)}
                    : Color{float(V * Case.Fold), float(V), float(R.Tag), 1};
      for (UINT Y = OY; Y < OY + 16; ++Y)
        for (UINT X = OX; X < OX + 16; ++X) {
          float LX = (X - OX + 0.5f) * 2, LY = (Y - OY + 0.5f) * 2;
          if (LX > R.X0 && LX < R.X1 && LY > R.Y0 && LY < R.Y1)
            Want[(Layer * Size + Y) * Size + X] = C;
        }
    }
  }
  for (UINT S = 0; S < ViewSlices; ++S)
    for (UINT Y = 0; Y < Size; ++Y)
      for (UINT X = 0; X < Size; ++X) {
        Color W = Want[(S * Size + Y) * Size + X], G = Slices[S].color(X, Y);
        if (W != G)
          Check.fail("slice %u (%u,%u) got (%g %g %g %g) expected "
                     "(%g %g %g %g)",
                     S, X, Y, G[0], G[1], G[2], G[3], W[0], W[1], W[2], W[3]);
      }
  return Check.result();
}

HRESULT exerciseViewInstancing(Context &Ctx) {
  D3D12_FEATURE_DATA_D3D12_OPTIONS3 Options{};
  HRESULT Status =
      check("Query options3",
            Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3,
                                            &Options, sizeof(Options)));
  if (SUCCEEDED(Status) &&
      Options.ViewInstancingTier != D3D12_VIEW_INSTANCING_TIER_1)
    Status = check("ViewInstancingTier", E_FAIL);
  UINT QueueMask = 0;
  for (const ViewCase &Case : ViewCases)
    if (FAILED(viewCase(Ctx, Case, QueueMask)))
      Status = E_FAIL;
  return Status;
}

//===----------------------------------------------------------------------===//
// Variable-rate shading tier 1: RSSetShadingRate.
//===----------------------------------------------------------------------===//

struct CoarseSize {
  UINT X, Y;
};

// Stock WARP clamps each axis of the per-draw rate by the sample count: up
// to 4x4 at one sample, 2x4 at two, 2x2 at four and 1x1 beyond.
CoarseSize coarseSize(D3D12_SHADING_RATE Rate, UINT Samples) {
  UINT LogX = UINT(Rate) >> 2, LogY = UINT(Rate) & 3;
  UINT MaxX = Samples == 1 ? 2 : Samples <= 4 ? 1 : 0;
  UINT MaxY = Samples <= 2 ? 2 : Samples == 4 ? 1 : 0;
  return {1u << std::min(LogX, MaxX), 1u << std::min(LogY, MaxY)};
}

// The standard sample positions in sixteenths of a pixel.
const std::vector<std::array<int, 2>> &samplePositions(UINT Samples) {
  static const std::vector<std::array<int, 2>> One{{0, 0}};
  static const std::vector<std::array<int, 2>> Two{{4, 4}, {-4, -4}};
  static const std::vector<std::array<int, 2>> Four{
      {-2, -6}, {6, -2}, {-6, 2}, {2, 6}};
  static const std::vector<std::array<int, 2>> Eight{
      {1, -3}, {-1, 3}, {5, 1}, {-3, -5}, {-5, 5}, {-7, -1}, {3, 7}, {7, -7}};
  return Samples == 1 ? One : Samples == 2 ? Two : Samples == 4 ? Four : Eight;
}

enum class VrsDraw {
  // Two triangles covering the target, split along x + y = 32.
  Full,
  // A triangle whose hypotenuse x + y = 31.3 cuts through coarse pixels.
  Partial,
  // A triangle past the hypotenuse x + y = 32.7.
  Flipped,
  // Points at a few pixel centers.
  Points,
  // Full with z sloping across the target, an SV_Depth pixel shader and an
  // ALWAYS depth test.
  DepthOutput,
  // Full with z sloping across the target, a LESS test against 3-pixel
  // columns of stored depth.
  DepthTest,
  // DepthTest with an SV_Depth pixel shader.
  DepthOutputTest,
  // A triangle reaching x + y = 96, which both drivers clip at the viewport
  // and split into two triangles along x + y = 32, so the coarse pixels on
  // that diagonal shade twice.
  Clipped,
};

constexpr std::array<UINT, 2> VrsPoints[] = {
    {1, 1}, {6, 3}, {10, 10}, {21, 13}, {30, 29}};

struct VrsCase {
  std::string Name;
  D3D12_SHADING_RATE Rate;
  UINT Samples = 1;
  VrsDraw Draw = VrsDraw::Full;
  // Combiners passed with the rate, or none.
  std::array<D3D12_SHADING_RATE_COMBINER, 2> Combiners{};
  bool SetCombiners = false;
  // Whether stock WARP shades at full rate whatever the per-draw rate.
  bool Fine = false;
  // Whether the list sets the rate at all.
  bool SetRate = true;
  // A second draw of the same geometry after RSSetShadingRate(Second,
  // nullptr), when set.
  bool HasSecond = false;
  D3D12_SHADING_RATE Second = D3D12_SHADING_RATE_1X1;
  // Whether the second draw shades at full rate.
  bool SecondFine = false;
  // Points under a LESS test against the column depths.
  bool DepthTest = false;
};

constexpr auto PassThrough = D3D12_SHADING_RATE_COMBINER_PASSTHROUGH;
constexpr auto Override = D3D12_SHADING_RATE_COMBINER_OVERRIDE;
constexpr auto CombineMin = D3D12_SHADING_RATE_COMBINER_MIN;
constexpr auto CombineMax = D3D12_SHADING_RATE_COMBINER_MAX;
constexpr auto CombineSum = D3D12_SHADING_RATE_COMBINER_SUM;

// Tier 1 has no shading-rate image or SV_ShadingRate output, and stock WARP
// ignores the combiners: every draw shades at the per-draw rate.
std::vector<VrsCase> vrsCases() {
  std::vector<VrsCase> Cases;
  auto add = [&](std::string Name, D3D12_SHADING_RATE Rate) -> VrsCase & {
    Cases.push_back({});
    Cases.back().Name = Name;
    Cases.back().Rate = Rate;
    return Cases.back();
  };
  add("1x1", D3D12_SHADING_RATE_1X1);
  add("1x2", D3D12_SHADING_RATE_1X2);
  add("2x1", D3D12_SHADING_RATE_2X1);
  add("2x2", D3D12_SHADING_RATE_2X2);
  add("2x4", D3D12_SHADING_RATE_2X4);
  add("4x2", D3D12_SHADING_RATE_4X2);
  add("4x4", D3D12_SHADING_RATE_4X4);
  add("viewport clipped 2x2", D3D12_SHADING_RATE_2X2).Draw = VrsDraw::Clipped;
  add("viewport clipped 4x4", D3D12_SHADING_RATE_4X4).Draw = VrsDraw::Clipped;
  add("partial 1x2", D3D12_SHADING_RATE_1X2).Draw = VrsDraw::Partial;
  add("partial 2x2", D3D12_SHADING_RATE_2X2).Draw = VrsDraw::Partial;
  add("partial 2x4", D3D12_SHADING_RATE_2X4).Draw = VrsDraw::Partial;
  add("partial 4x2", D3D12_SHADING_RATE_4X2).Draw = VrsDraw::Partial;
  add("partial 4x4", D3D12_SHADING_RATE_4X4).Draw = VrsDraw::Partial;
  add("flipped 1x2", D3D12_SHADING_RATE_1X2).Draw = VrsDraw::Flipped;
  add("flipped 2x2", D3D12_SHADING_RATE_2X2).Draw = VrsDraw::Flipped;
  add("flipped 4x4", D3D12_SHADING_RATE_4X4).Draw = VrsDraw::Flipped;
  add("2 samples 4x4", D3D12_SHADING_RATE_4X4).Samples = 2;
  add("2 samples 4x2", D3D12_SHADING_RATE_4X2).Samples = 2;
  add("4 samples 4x4", D3D12_SHADING_RATE_4X4).Samples = 4;
  add("8 samples 2x2", D3D12_SHADING_RATE_2X2).Samples = 8;
  {
    VrsCase &C = add("2 samples partial 2x4", D3D12_SHADING_RATE_2X4);
    C.Samples = 2;
    C.Draw = VrsDraw::Partial;
  }
  {
    VrsCase &C = add("4 samples partial 2x2", D3D12_SHADING_RATE_2X2);
    C.Samples = 4;
    C.Draw = VrsDraw::Partial;
  }
  {
    VrsCase &C = add("4 samples flipped 2x2", D3D12_SHADING_RATE_2X2);
    C.Samples = 4;
    C.Draw = VrsDraw::Flipped;
  }
  static const char *const CombinerNames[] = {"passthrough", "override", "min",
                                              "max", "sum"};
  for (UINT Slot = 0; Slot < 2; ++Slot)
    for (auto Combiner :
         {PassThrough, Override, CombineMin, CombineMax, CombineSum}) {
      VrsCase &C = add(std::string(Slot ? "image " : "geometry ") +
                           CombinerNames[Combiner] + " 2x2",
                       D3D12_SHADING_RATE_2X2);
      C.Combiners = {PassThrough, PassThrough};
      C.Combiners[Slot] = Combiner;
      C.SetCombiners = true;
    }
  {
    // Combiners stay set until the next call that passes them.
    VrsCase &C = add("combiners kept", D3D12_SHADING_RATE_2X2);
    C.Combiners = {PassThrough, Override};
    C.SetCombiners = true;
    C.HasSecond = true;
    C.Second = D3D12_SHADING_RATE_4X4;
  }
  add("new list after combiners", D3D12_SHADING_RATE_2X2);
  {
    VrsCase &C = add("4x4 then 1x2", D3D12_SHADING_RATE_4X4);
    C.HasSecond = true;
    C.Second = D3D12_SHADING_RATE_1X2;
  }
  // A new command list starts at 1x1.
  add("new list unset", D3D12_SHADING_RATE_1X1).SetRate = false;
  {
    VrsCase &C = add("points 2x2", D3D12_SHADING_RATE_2X2);
    C.Draw = VrsDraw::Points;
    C.Fine = true;
  }
  add("depth output 2x2", D3D12_SHADING_RATE_2X2).Draw = VrsDraw::DepthOutput;
  add("depth output 1x1", D3D12_SHADING_RATE_1X1).Draw = VrsDraw::DepthOutput;
  add("depth test 1x1", D3D12_SHADING_RATE_1X1).Draw = VrsDraw::DepthTest;
  add("depth test 2x2", D3D12_SHADING_RATE_2X2).Draw = VrsDraw::DepthTest;
  add("depth test 1x2", D3D12_SHADING_RATE_1X2).Draw = VrsDraw::DepthTest;
  add("depth output test 2x2", D3D12_SHADING_RATE_2X2).Draw =
      VrsDraw::DepthOutputTest;
  add("depth output test 1x1", D3D12_SHADING_RATE_1X1).Draw =
      VrsDraw::DepthOutputTest;
  {
    // Stock clamps 8 samples to 1x1 but still takes its coarse depth path.
    VrsCase &C = add("8 samples depth test 2x2", D3D12_SHADING_RATE_2X2);
    C.Samples = 8;
    C.Draw = VrsDraw::DepthTest;
  }
  {
    VrsCase &C = add("points depth test 2x2", D3D12_SHADING_RATE_2X2);
    C.Draw = VrsDraw::Points;
    C.DepthTest = true;
    C.Fine = true;
  }
  return Cases;
}

// Sloped z of the depth-test triangle at pixel x coordinate \p X.
float vrsSlopeZ(float X) { return 0.2f + X * 0.0125f; }

float vrsColumnDepth(UINT X) { return X / 3 % 2 ? 0.7f : 0.3f; }

// Under a per-draw rate other than 1x1, stock WARP's coarse depth path
// passes every triangle sample whatever the comparison and writes 0, unless
// an SV_Depth shader runs an ALWAYS test, which writes the shader's depth.
// Points shade and test at full rate.
HRESULT vrsCase(Context &Ctx, const VrsCase &Case) {
  Checker Check{std::string("vrs ") + Case.Name};
  bool DepthOutput = Case.Draw == VrsDraw::DepthOutput ||
                     Case.Draw == VrsDraw::DepthOutputTest;
  bool DepthTest = Case.DepthTest || Case.Draw == VrsDraw::DepthTest ||
                   Case.Draw == VrsDraw::DepthOutputTest;
  bool Sloped = Case.Draw == VrsDraw::DepthTest || DepthOutput;
  bool HasDepth = DepthTest || DepthOutput;
  // Depth planes are read back only for single-sampled targets.
  bool ReadDepth = HasDepth && Case.Samples == 1;
  PipelineShape Shape;
  Shape.PS = DepthOutput ? L"VrsDepthPS" : L"VrsPS";
  Shape.Samples = Case.Samples;
  if (Case.Draw == VrsDraw::Points)
    Shape.Topology = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
  if (HasDepth) {
    Shape.DSV = DXGI_FORMAT_D32_FLOAT;
    Shape.Depth = depthState(DepthTest ? D3D12_COMPARISON_FUNC_LESS
                                       : D3D12_COMPARISON_FUNC_ALWAYS,
                             true, true);
  }
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = Ctx.pipeline(Shape, Pipeline);
  Frame F(Ctx);
  if (SUCCEEDED(Result))
    Result = F.begin(Shape.DSV, Case.Samples);
  ComPtr<ID3D12GraphicsCommandList5> List5;
  if (SUCCEEDED(Result))
    Result = check("Query ID3D12GraphicsCommandList5",
                   F.List->QueryInterface(IID_PPV_ARGS(&List5)));
  if (FAILED(Result))
    return Result;
  if (HasDepth) {
    std::vector<DepthClear> Clears;
    for (UINT X = 0; X < Size; X += 3)
      Clears.push_back({{LONG(X), 0, LONG(std::min(X + 3, Size)), LONG(Size)},
                        vrsColumnDepth(X),
                        0});
    F.clearDepth(Clears);
  }
  // COLOR carries each vertex's pixel position. Each triangle has a
  // coverage test on a sample position.
  std::vector<Vertex> Vertices;
  std::vector<std::function<bool(float, float)>> Triangles;
  auto vertex = [&](float X, float Y) {
    Vertices.push_back({X, Y, Sloped ? vrsSlopeZ(X) : 0.5f, {X, Y, 0, 0}});
  };
  if (Case.Draw == VrsDraw::Points) {
    for (auto [X, Y] : VrsPoints)
      vertex(X + 0.5f, Y + 0.5f);
    F.List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
  } else if (Case.Draw == VrsDraw::Partial) {
    // The hypotenuse snaps to 31.30078 in 16.8 fixed point.
    vertex(0, 0);
    vertex(31.3f, 0);
    vertex(0, 31.3f);
    Triangles.push_back(
        [](float X, float Y) { return X + Y < 8013.0f / 256.0f; });
  } else if (Case.Draw == VrsDraw::Clipped) {
    vertex(0, 0);
    vertex(96, 0);
    vertex(0, 96);
    Triangles.push_back([](float X, float Y) { return X + Y < 32; });
    Triangles.push_back([](float X, float Y) { return X + Y >= 32; });
  } else if (Case.Draw == VrsDraw::Flipped) {
    // The hypotenuse snaps to 32.69922, a left edge.
    vertex(32, 0.7f);
    vertex(32, 32);
    vertex(0.7f, 32);
    Triangles.push_back(
        [](float X, float Y) { return X + Y >= 8371.0f / 256.0f; });
  } else {
    // The split is the second triangle's left edge.
    vertex(0, 0);
    vertex(32, 0);
    vertex(0, 32);
    vertex(32, 0);
    vertex(32, 32);
    vertex(0, 32);
    Triangles.push_back([](float X, float Y) { return X + Y < 32; });
    Triangles.push_back([](float X, float Y) { return X + Y >= 32; });
  }
  if (Case.SetRate)
    List5->RSSetShadingRate(Case.Rate, Case.SetCombiners ? Case.Combiners.data()
                                                         : nullptr);
  Result = F.draw(Pipeline.Get(), Vertices);
  if (SUCCEEDED(Result) && Case.HasSecond) {
    List5->RSSetShadingRate(Case.Second, nullptr);
    Result = F.draw(Pipeline.Get(), Vertices);
  }
  Plane Target, Counter, Coverage, DepthPlane;
  if (SUCCEEDED(Result))
    Result = Case.Samples > 1 ? F.readResolved(Target) : F.readAll(Target);
  if (SUCCEEDED(Result) && ReadDepth) {
    F.transition(F.Depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                 D3D12_RESOURCE_STATE_COPY_SOURCE);
    Result = F.read(F.Depth.Get(), 0, DepthPlane);
  }
  if (SUCCEEDED(Result))
    Result = F.readBuffer(F.UAV.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                          Counter);
  if (SUCCEEDED(Result)) {
    F.transition(F.TextureUAV.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                 D3D12_RESOURCE_STATE_COPY_SOURCE);
    Result = F.read(F.TextureUAV.Get(), 0, Coverage);
  }
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (FAILED(Result))
    return Result;

  const auto &Positions = samplePositions(Case.Samples);
  UINT S = Case.Samples;
  auto samplePos = [&](UINT X, UINT Y, UINT Sample) {
    return std::array<float, 2>{X + 0.5f + Positions[Sample][0] / 16.0f,
                                Y + 0.5f + Positions[Sample][1] / 16.0f};
  };
  // Each draw shades each coarse pixel holding a sample one triangle
  // covers once per triangle, at the coarse pixel's center. Stock's coarse
  // SV_Coverage has only bit 0 (sample 0 of the first fine pixel) and, from
  // two samples, bit 1 (sample 1 of the second fine pixel in the row).
  std::vector<Color> Want(Size * Size, Black);
  std::vector<std::uint32_t> WantCoverage(Size * Size, 0);
  std::vector<bool> Partial(Size * Size, false);
  std::vector<float> WantDepth(Size * Size);
  for (UINT Y = 0; Y < Size; ++Y)
    for (UINT X = 0; X < Size; ++X)
      WantDepth[Y * Size + X] = vrsColumnDepth(X);
  std::uint32_t WantCount = 0;
  auto shade = [&](D3D12_SHADING_RATE Rate, bool Fine) {
    bool Coarse = !Fine && Rate != D3D12_SHADING_RATE_1X1;
    CoarseSize C = Fine ? CoarseSize{1, 1} : coarseSize(Rate, S);
    if (Case.Draw == VrsDraw::Points) {
      for (auto [X, Y] : VrsPoints) {
        ++WantCount;
        WantCoverage[Y * Size + X] |= (1u << S) - 1;
        float Z = 0.5f;
        if (DepthTest && !(Z < WantDepth[Y * Size + X]))
          continue;
        WantDepth[Y * Size + X] = Z;
        Want[Y * Size + X] = {X + 0.5f, Y + 0.5f, 1, 17};
      }
      return;
    }
    for (const auto &Covers : Triangles)
      for (UINT CY = 0; CY < Size; CY += C.Y)
        for (UINT CX = 0; CX < Size; CX += C.X) {
          std::uint32_t Mask = 0;
          for (UINT FY = 0; FY < C.Y; ++FY)
            for (UINT FX = 0; FX < C.X; ++FX)
              for (UINT Sample = 0; Sample < S; ++Sample) {
                auto [PX, PY] = samplePos(CX + FX, CY + FY, Sample);
                if (Covers(PX, PY))
                  Mask |= 1u << ((FY * C.X + FX) * S + Sample);
              }
          if (!Mask)
            continue;
          ++WantCount;
          float PosX = CX + C.X / 2.0f, PosY = CY + C.Y / 2.0f;
          std::uint32_t Bits = Mask;
          if (Coarse) {
            Bits = Mask & 1;
            if (S >= 2 && C.X >= 2 && (Mask >> (S + 1) & 1))
              Bits |= 2;
          }
          WantCoverage[UINT(PosY) * Size + UINT(PosX)] |= Bits;
          Color Out{PosX, PosY, 1, float(C.X * 16 + C.Y)};
          float ShaderZ = vrsSlopeZ(PosX);
          for (UINT FY = 0; FY < C.Y; ++FY)
            for (UINT FX = 0; FX < C.X; ++FX) {
              UINT X = CX + FX, Y = CY + FY, I = Y * Size + X;
              UINT Pixel = (Mask >> ((FY * C.X + FX) * S)) & ((1u << S) - 1);
              if (!Pixel)
                continue;
              float Z = DepthOutput ? ShaderZ
                        : Sloped    ? vrsSlopeZ(X + 0.5f)
                                    : 0.5f;
              if (Coarse && HasDepth) {
                if (DepthTest || !DepthOutput)
                  Z = 0;
              } else if (DepthTest && !(Z < WantDepth[I])) {
                continue;
              }
              if (HasDepth)
                WantDepth[I] = Z;
              Want[I] = Out;
              Partial[I] = Pixel != (1u << S) - 1;
            }
        }
  };
  shade(Case.SetRate ? Case.Rate : D3D12_SHADING_RATE_1X1, Case.Fine);
  if (Case.HasSecond)
    shade(Case.Second, Case.SecondFine);

  for (UINT Y = 0; Y < Size; ++Y)
    for (UINT X = 0; X < Size; ++X) {
      UINT I = Y * Size + X;
      Color W = Want[I], G = Target.color(X, Y);
      // A resolve averages a partly covered pixel with the clear color.
      if (!Partial[I] && W != G)
        Check.fail("color (%u,%u) got (%g %g %g %g) expected (%g %g %g %g)", X,
                   Y, G[0], G[1], G[2], G[3], W[0], W[1], W[2], W[3]);
      std::uint32_t GotMask = Coverage.at<std::uint32_t>(X, Y);
      if (GotMask != WantCoverage[I])
        Check.fail("coverage (%u,%u) got 0x%x expected 0x%x", X, Y, GotMask,
                   WantCoverage[I]);
      if (ReadDepth) {
        float Got = asFloat(DepthPlane.depth(DepthKind::D32, X, Y));
        if (std::fabs(Got - WantDepth[I]) > 1e-5f)
          Check.fail("depth (%u,%u) got %g expected %g", X, Y, Got,
                     WantDepth[I]);
      }
    }
  std::uint32_t GotCount = Counter.at<std::uint32_t>(0, 0);
  if (GotCount != WantCount)
    Check.fail("invocations got %u expected %u", GotCount, WantCount);
  return Check.result();
}

HRESULT exerciseVrs(Context &Ctx) {
  D3D12_FEATURE_DATA_D3D12_OPTIONS6 Options{};
  HRESULT Status =
      check("Query options6",
            Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS6,
                                            &Options, sizeof(Options)));
  if (SUCCEEDED(Status) &&
      (Options.VariableShadingRateTier != D3D12_VARIABLE_SHADING_RATE_TIER_1 ||
       !Options.AdditionalShadingRatesSupported))
    Status = check("VariableShadingRateTier", E_FAIL);
  if (FAILED(Status))
    return Status;
  for (const VrsCase &Case : vrsCases())
    if (FAILED(vrsCase(Ctx, Case)))
      Status = E_FAIL;
  return Status;
}

//===----------------------------------------------------------------------===//
// Conservative rasterization tier 3 and SV_InnerCoverage.
//===----------------------------------------------------------------------===//

// One triangle in 16.8 fixed-point pixel coordinates, the stage's own
// vertex order.
struct CrTriangle {
  std::array<int, 3> X, Y;
};

// The pixels of each row the triangle covers, [Left, Right).
struct CrCoverage {
  int Top = 0, Bottom = 0;
  std::vector<std::array<int, 2>> Rows;
  bool covers(int PX, int PY) const {
    if (PY < Top || PY >= Bottom)
      return false;
    const auto &R = Rows[PY - Top];
    return PX >= R[0] && PX < R[1];
  }
};

std::int64_t crDeterminant(const CrTriangle &T) {
  return std::int64_t(T.X[1] - T.X[0]) * (T.Y[2] - T.Y[0]) -
         std::int64_t(T.X[2] - T.X[0]) * (T.Y[1] - T.Y[0]);
}

// Stock WARP's clipper starts each triangle at its leftmost vertex, the
// topmost of those on a tie, keeping the winding.
CrTriangle crRotate(const CrTriangle &T, UINT &First) {
  First = 0;
  for (UINT I = 1; I < 3; ++I)
    if (T.X[I] < T.X[First] || (T.X[I] == T.X[First] && T.Y[I] < T.Y[First]))
      First = I;
  CrTriangle R;
  for (UINT I = 0; I < 3; ++I) {
    R.X[I] = T.X[(First + I) % 3];
    R.Y[I] = T.Y[(First + I) % 3];
  }
  return R;
}

// The x of the pixel an edge from (TopX, TopY) to (BottomX, BottomY) starts
// at in a row sampled at y = SampleY: the first pixel whose center is at or
// right of the edge, from a 22.42 fixed-point slope.
int crEdgeX(int TopX, int TopY, int BottomX, int BottomY, int SampleY) {
  std::uint32_t DeltaY = std::uint32_t(BottomY - TopY);
  std::uint64_t Tangent;
  if (TopX <= BottomX)
    Tangent = (std::uint64_t(std::uint32_t(BottomX - TopX)) << 42) / DeltaY;
  else
    Tangent =
        0 - ((std::uint64_t(std::uint32_t(TopX - BottomX)) << 42) + DeltaY) /
                DeltaY;
  std::uint64_t Offset = Tangent * std::uint64_t(std::int64_t(SampleY - TopY));
  std::uint64_t One = std::uint64_t(1) << 50;
  std::uint64_t X = (std::uint64_t(std::int64_t(TopX)) << 42) + Offset +
                    (One - 1 - (One >> 1));
  return int(std::int64_t(X) >> 50);
}

int crRowIndex(int Y) { return (Y + 127) >> 8; }

// Stock WARP bins each primitive into the screen tiles its unexpanded
// bounding box touches and rasterizes it only inside those tiles, which
// clips the grown coverage of a conservative triangle at the tile edges.
// The tile grid depends on the target size and the processor count.
struct CrTiles {
  int SizeX, SizeY, CountX, CountY;
};

CrTiles crTiles(int Width, int Height) {
  SYSTEM_INFO Info;
  GetSystemInfo(&Info);
  int Cores = int(Info.dwNumberOfProcessors);
  if (Cores <= 1)
    return {Width, Height, 1, 1};
  int SizeX = std::max(Width, 16);
  int SizeY = std::max(Height / std::min(Cores * 8, 63), 8);
  if (SizeY >= Height) {
    if (Height / Cores >= 2)
      SizeY = Height / Cores;
    else if (SizeX > 16)
      SizeX = std::max(Width / Cores, 16);
  }
  SizeX = (SizeX + 7) & ~7;
  SizeY = (SizeY + 7) & ~7;
  for (;;) {
    int CountX = (Width + SizeX - 1) / SizeX;
    int CountY = (Height + SizeY - 1) / SizeY;
    if (CountX * CountY <= 64)
      return {SizeX, SizeY, CountX, CountY};
    if (Width > Height && SizeX <= Width)
      SizeX *= 2;
    else
      SizeY *= 2;
  }
}

// The pixel rectangle of the tiles a triangle with these vertices is binned
// into.
D3D12_RECT crTileBand(const CrTriangle &T, const CrTiles &Tiles) {
  int Left = std::min({T.X[0], T.X[1], T.X[2]}) >> 8;
  int Right = (std::max({T.X[0], T.X[1], T.X[2]}) + 255) >> 8;
  int Top = std::min({T.Y[0], T.Y[1], T.Y[2]}) >> 8;
  int Bottom = (std::max({T.Y[0], T.Y[1], T.Y[2]}) + 255) >> 8;
  D3D12_RECT Band{0, 0, LONG(Tiles.SizeX * Tiles.CountX),
                  LONG(Tiles.SizeY * Tiles.CountY)};
  auto floorDiv = [](int A, int B) {
    return A >= 0 ? A / B : -((B - 1 - A) / B);
  };
  if (Tiles.CountX > 1) {
    Band.left = LONG(std::max(floorDiv(Left, Tiles.SizeX), 0) * Tiles.SizeX);
    Band.right = LONG(std::clamp(floorDiv(Right + Tiles.SizeX - 1, Tiles.SizeX),
                                 0, Tiles.CountX) *
                      Tiles.SizeX);
  }
  if (Tiles.CountY > 1) {
    Band.top = LONG(std::max(floorDiv(Top, Tiles.SizeY), 0) * Tiles.SizeY);
    Band.bottom =
        LONG(std::clamp(floorDiv(Bottom + Tiles.SizeY - 1, Tiles.SizeY), 0,
                        Tiles.CountY) *
             Tiles.SizeY);
  }
  return Band;
}

// The model of stock WARP's conservative rasterizer: the triangle grows by
// moving each edge 129/256 of a pixel outward along its nearest diagonal,
// rounds the grown corners to 16.8 and scan converts that triangle at pixel
// centers inside the bounding box grown by the same amount. A degenerate
// triangle becomes a parallelogram around its segment instead. Clip is the
// viewport and scissor intersection.
CrCoverage crCoverage(const CrTriangle &Input, const D3D12_RECT &Clip,
                      bool Multisample = false, int OffsetX = 0,
                      int OffsetY = 0) {
  UINT First;
  CrTriangle T = crRotate(Input, First);
  std::int64_t Det = crDeterminant(T);
  bool Positive = Det >= 0, Degenerate = Det == 0;
  int MinX = (std::min({T.X[0], T.X[1], T.X[2]}) - 1) >> 8;
  int MaxX = (std::max({T.X[0], T.X[1], T.X[2]}) + 256) >> 8;
  int MinY = std::min({T.Y[0], T.Y[1], T.Y[2]}) - 1;
  int MaxY = std::max({T.Y[0], T.Y[1], T.Y[2]}) + 256;
  // A multisampled draw's bounding box reaches one more pixel down.
  if (Multisample)
    MaxY += 256;
  for (UINT I = 0; I < 3; ++I) {
    T.X[I] -= OffsetX;
    T.Y[I] -= OffsetY;
  }
  std::array<int, 3> X = T.X, Y = T.Y;
  if (!Degenerate) {
    std::array<float, 3> FX, FY;
    for (UINT I = 0; I < 3; ++I) {
      FX[I] = float(T.X[I]);
      FY[I] = float(T.Y[I]);
    }
    float Radius = Positive ? -129.0f : 129.0f;
    // Each plane is the edge into vertex I from vertex I - 1.
    std::array<std::array<float, 3>, 3> Planes;
    const UINT From[3] = {2, 0, 1}, To[3] = {0, 1, 2};
    for (UINT P = 0; P < 3; ++P) {
      UINT A = To[P], B = From[P];
      float PX = FY[A] - FY[B];
      float PY = FX[B] - FX[A];
      float Cross = FX[A] * FY[B];
      Cross -= FY[A] * FX[B];
      float Grow = std::fabs(PX) + std::fabs(PY);
      Grow *= Radius;
      Planes[P] = {PX, PY, Cross + Grow};
    }
    for (UINT I = 0; I < 3; ++I) {
      const auto &P0 = Planes[I], &P1 = Planes[(I + 1) % 3];
      float A = P0[1] * P1[2], B = P1[1] * P0[2];
      float PX = A - B;
      A = P0[2] * P1[0];
      B = P1[2] * P0[0];
      float PY = A - B;
      A = P0[0] * P1[1];
      B = P1[0] * P0[1];
      float PW = A - B;
      X[I] = int(std::nearbyint(PX / PW));
      Y[I] = int(std::nearbyint(PY / PW));
    }
  }
  UINT Top = 0;
  for (UINT I = 1; I < 3; ++I)
    if (Y[I] < Y[Top] || (Y[I] == Y[Top] && X[I] < X[Top]))
      Top = I;
  UINT LeftIndex = (Top + (Positive ? 2 : 1)) % 3;
  UINT RightIndex = (Top + (Positive ? 1 : 2)) % 3;
  int TopX = X[Top], TopY = Y[Top];
  int LeftX = X[LeftIndex], LeftY = Y[LeftIndex];
  int RightX = X[RightIndex], RightY = Y[RightIndex];
  int LeftTopX = TopX, RightTopX = TopX;
  if (Degenerate) {
    int BottomX, BottomY;
    bool Horizontal = false;
    if (LeftY > RightY) {
      BottomX = LeftX;
      BottomY = LeftY;
    } else if (LeftY < RightY) {
      BottomX = RightX;
      BottomY = RightY;
    } else {
      Horizontal = true;
      if (LeftX > RightX) {
        TopX = std::min(TopX, RightX);
        BottomX = LeftX;
      } else {
        TopX = std::min(TopX, LeftX);
        BottomX = RightX;
      }
      BottomY = LeftY;
    }
    TopY -= 129;
    LeftY = RightY = BottomY + 129;
    if (Horizontal) {
      LeftTopX = LeftX = TopX - 129;
      RightTopX = RightX = BottomX + 129;
    } else {
      int Shift = (BottomX - TopX) * 258 / (LeftY - TopY);
      if (TopX < BottomX) {
        LeftTopX = TopX - 129 - Shift;
        RightTopX = TopX + 129;
        LeftX = BottomX - 129;
        RightX = BottomX + 129 + Shift;
      } else {
        LeftTopX = TopX - 129;
        RightTopX = TopX + 129 - Shift;
        LeftX = BottomX - 129 + Shift;
        RightX = BottomX + 129;
      }
    }
  }
  int MiddleY = std::min(LeftY, RightY), BottomY = std::max(LeftY, RightY);
  CrCoverage Out;
  Out.Top = std::max({crRowIndex(TopY), int(Clip.top), MinY >> 8});
  Out.Bottom = std::min({crRowIndex(BottomY), int(Clip.bottom), MaxY >> 8});
  if (Out.Top >= Out.Bottom) {
    Out.Bottom = Out.Top;
    return Out;
  }
  int Middle = std::clamp(crRowIndex(MiddleY), int(Clip.top), int(Clip.bottom));
  if (Degenerate)
    Middle = Out.Bottom;
  int ClipLeft = std::max(int(Clip.left), MinX);
  int ClipRight = std::min(int(Clip.right), MaxX);
  bool Clamp = false;
  for (int V : {TopX, LeftX, RightX})
    Clamp |= V < ClipLeft * 256 || V > ClipRight * 256;
  for (int Row = Out.Top; Row < Out.Bottom; ++Row) {
    int SampleY = Row * 256 + 128;
    int L, R;
    if (Degenerate) {
      L = crEdgeX(LeftTopX, TopY, LeftX, LeftY, SampleY);
      R = crEdgeX(RightTopX, TopY, RightX, RightY, SampleY);
    } else if (Row < Middle) {
      L = crEdgeX(TopX, TopY, LeftX, LeftY, SampleY);
      R = crEdgeX(TopX, TopY, RightX, RightY, SampleY);
    } else if (LeftY < RightY) {
      L = crEdgeX(LeftX, LeftY, RightX, RightY, SampleY);
      R = crEdgeX(TopX, TopY, RightX, RightY, SampleY);
    } else {
      L = crEdgeX(TopX, TopY, LeftX, LeftY, SampleY);
      R = crEdgeX(RightX, RightY, LeftX, LeftY, SampleY);
    }
    if (Clamp) {
      L = std::clamp(L, ClipLeft, ClipRight);
      R = std::clamp(R, ClipLeft, ClipRight);
    }
    Out.Rows.push_back({L, R});
  }
  return Out;
}

// Stock WARP's inner coverage: each edge of the triangle, in the stage's
// vertex order, moves by half a pixel along its nearest diagonal, toward
// the opposite vertex when that vertex has a positive edge distance and
// away from it otherwise; a pixel is inner when its center is strictly
// inside the moved edges. Returns false when stock leaves its equations
// unset, for an edge within half a pixel of the opposite vertex on its
// positive side.
struct CrInner {
  float S0, S1, S2, T0, T1, T2;
  bool inner(int PX, int PY) const {
    float X = float(PX * 256 + 128), Y = float(PY * 256 + 128);
    float A = S0 * X, B = S1 * Y;
    float S = A + B;
    S += S2;
    A = T0 * X;
    B = T1 * Y;
    float T = A + B;
    T += T2;
    float R = 1.0f - (S + T);
    return S > 0 && T > 0 && R > 0;
  }
};

bool crInner(const CrTriangle &T, CrInner &Out) {
  std::array<float, 3> EX, EY, EW;
  for (UINT I0 = 0; I0 < 3; ++I0) {
    UINT I1 = (I0 + 1) % 3, I2 = (I0 + 2) % 3;
    EX[I0] = float(T.Y[I1]) - float(T.Y[I2]);
    EY[I0] = float(T.X[I2]) - float(T.X[I1]);
    float A = EX[I0] * float(T.X[I1]), B = EY[I0] * float(T.Y[I1]);
    EW[I0] = A + B;
    A = EX[I0] * float(T.X[I0]);
    B = EY[I0] * float(T.Y[I0]);
    float Dist = A + B;
    Dist -= EW[I0];
    float Shift = std::fabs(EX[I0]) + std::fabs(EY[I0]);
    Shift *= 128.0f;
    if (!((Dist > 0 && Dist > Shift) || (Dist < 0 && Dist < Shift)))
      return false;
    EW[I0] += Shift;
  }
  std::array<float, 3> FX, FY;
  for (UINT I0 = 0; I0 < 3; ++I0) {
    UINT I1 = (I0 + 1) % 3, I2 = (I0 + 2) % 3;
    float A = EY[I1] * EW[I2], B = EY[I2] * EW[I1];
    float PX = A - B;
    A = EW[I1] * EX[I2];
    B = EW[I2] * EX[I1];
    float PY = A - B;
    A = EX[I2] * EY[I1];
    B = EX[I1] * EY[I2];
    float PW = A - B;
    FX[I0] = PX / PW;
    FY[I0] = PY / PW;
  }
  float A = FX[1] * FY[2], B = FY[1] * FX[2];
  float Area = A - B;
  A = FX[2] - FX[1];
  A *= FY[0];
  Area += A;
  A = FY[1] - FY[2];
  A *= FX[0];
  Area += A;
  Out.S0 = (FY[2] - FY[0]) / Area;
  Out.S1 = (FX[0] - FX[2]) / Area;
  A = FY[0] * FX[2];
  B = FX[0] * FY[2];
  Out.S2 = (A - B) / Area;
  Out.T0 = (FY[0] - FY[1]) / Area;
  Out.T1 = (FX[1] - FX[0]) / Area;
  A = FX[0] * FY[1];
  B = FY[0] * FX[1];
  Out.T2 = (A - B) / Area;
  return true;
}

struct CrCase {
  std::string Name;
  // Vertices in 1/256 pixel units and their z.
  std::array<std::array<int, 2>, 3> V;
  std::array<float, 3> Z{0.5f, 0.5f, 0.5f};
  D3D12_CULL_MODE Cull = D3D12_CULL_MODE_NONE;
  BOOL FrontCCW = FALSE;
  UINT Samples = 1;
  // Whether the pixel shader reads SV_InnerCoverage instead of SV_Coverage.
  bool Inner = false;
  bool DepthTarget = false;
  D3D12_RECT Scissor{0, 0, LONG(Size), LONG(Size)};
  // Conservative rasterization off, for the inner-coverage default.
  bool Off = false;
};

std::vector<CrCase> crCases() {
  auto px = [](float X, float Y) {
    return std::array<int, 2>{int(std::lround(X * 256)),
                              int(std::lround(Y * 256))};
  };
  std::vector<CrCase> Cases;
  auto add = [&](std::string Name, std::array<float, 2> A,
                 std::array<float, 2> B, std::array<float, 2> C) -> CrCase & {
    Cases.push_back({});
    Cases.back().Name = Name;
    Cases.back().V = {px(A[0], A[1]), px(B[0], B[1]), px(C[0], C[1])};
    return Cases.back();
  };
  // Clockwise on screen (y down) unless named otherwise.
  add("small", {4.3f, 4.1f}, {9.7f, 5.3f}, {6.2f, 10.9f});
  add("small ccw", {4.3f, 4.1f}, {6.2f, 10.9f}, {9.7f, 5.3f});
  add("large", {2.4f, 1.6f}, {29.1f, 6.3f}, {9.8f, 30.2f});
  add("large ccw", {2.4f, 1.6f}, {9.8f, 30.2f}, {29.1f, 6.3f});
  add("left major", {20.6f, 2.2f}, {26.3f, 28.7f}, {3.1f, 17.4f});
  add("flat top", {5.25f, 6.5f}, {25.75f, 6.5f}, {12.4f, 22.6f});
  add("flat bottom", {14.6f, 3.3f}, {27.2f, 24.5f}, {4.1f, 24.5f});
  add("pixel aligned", {8, 8}, {24, 8}, {8, 24});
  add("sliver", {2.2f, 2.1f}, {29.6f, 4.4f}, {29.5f, 4.9f});
  add("steep sliver", {15.1f, 1.3f}, {16.2f, 30.4f}, {15.6f, 30.7f});
  add("tiny", {10.3f, 10.3f}, {10.6f, 10.4f}, {10.4f, 10.7f});
  add("tiny ccw", {10.3f, 10.3f}, {10.4f, 10.7f}, {10.6f, 10.4f});
  add("degenerate down", {5.2f, 5.1f}, {15.2f, 10.1f}, {25.2f, 15.1f});
  add("degenerate up", {25.2f, 5.1f}, {15.2f, 10.1f}, {5.2f, 15.1f});
  add("degenerate order", {15.2f, 10.1f}, {25.2f, 15.1f}, {5.2f, 5.1f});
  add("degenerate horizontal", {4.4f, 8.6f}, {20.3f, 8.6f}, {12.1f, 8.6f});
  add("degenerate vertical", {8.6f, 20.3f}, {8.6f, 4.4f}, {8.6f, 12.1f});
  add("degenerate steep", {12.1f, 2.3f}, {13.4f, 27.9f}, {12.75f, 15.1f});
  add("degenerate point", {12.3f, 12.7f}, {12.3f, 12.7f}, {12.3f, 12.7f});
  add("degenerate pair", {6.3f, 7.7f}, {18.6f, 21.2f}, {6.3f, 7.7f});
  add("cull back cw", {4.3f, 4.1f}, {9.7f, 5.3f}, {6.2f, 10.9f}).Cull =
      D3D12_CULL_MODE_BACK;
  add("cull back ccw", {4.3f, 4.1f}, {6.2f, 10.9f}, {9.7f, 5.3f}).Cull =
      D3D12_CULL_MODE_BACK;
  add("cull back degenerate", {5.2f, 5.1f}, {15.2f, 10.1f}, {25.2f, 15.1f})
      .Cull = D3D12_CULL_MODE_BACK;
  add("cull front degenerate", {5.2f, 5.1f}, {15.2f, 10.1f}, {25.2f, 15.1f})
      .Cull = D3D12_CULL_MODE_FRONT;
  {
    CrCase &C = add("front ccw cull back degenerate", {5.2f, 5.1f},
                    {15.2f, 10.1f}, {25.2f, 15.1f});
    C.Cull = D3D12_CULL_MODE_BACK;
    C.FrontCCW = TRUE;
  }
  add("scissor", {2.4f, 1.6f}, {29.1f, 6.3f}, {9.8f, 30.2f}).Scissor = {9, 7,
                                                                        21, 25};
  add("scissor degenerate", {5.2f, 5.1f}, {15.2f, 10.1f}, {25.2f, 15.1f})
      .Scissor = {8, 4, 18, 30};
  add("4 samples", {4.3f, 4.1f}, {19.7f, 8.3f}, {9.2f, 22.9f}).Samples = 4;
  add("2 samples tiny", {10.3f, 10.3f}, {10.6f, 10.4f}, {10.4f, 10.7f})
      .Samples = 2;
  add("2 samples left major", {20.6f, 2.2f}, {26.3f, 28.7f}, {3.1f, 17.4f})
      .Samples = 2;
  add("2 samples steep sliver", {15.1f, 1.3f}, {16.2f, 30.4f}, {15.6f, 30.7f})
      .Samples = 2;
  add("4 samples flat top", {5.25f, 6.5f}, {25.75f, 6.5f}, {12.4f, 22.6f})
      .Samples = 4;
  add("4 samples degenerate steep", {12.1f, 2.3f}, {13.4f, 27.9f},
      {12.75f, 15.1f})
      .Samples = 4;
  add("8 samples large", {2.4f, 1.6f}, {29.1f, 6.3f}, {9.8f, 30.2f}).Samples =
      8;
  add("8 samples small", {4.3f, 4.1f}, {9.7f, 5.3f}, {6.2f, 10.9f}).Samples = 8;
  add("8 samples degenerate", {5.2f, 5.1f}, {15.2f, 10.1f}, {25.2f, 15.1f})
      .Samples = 8;
  {
    CrCase &C = add("depth", {10.2f, 10.3f}, {14.1f, 10.6f}, {10.6f, 14.4f});
    C.Z = {0.0f, 1.0f, 0.5f};
    C.DepthTarget = true;
  }
  {
    CrCase &C =
        add("depth degenerate", {5.2f, 5.1f}, {15.2f, 10.1f}, {25.2f, 15.1f});
    C.Z = {0.25f, 0.5f, 0.75f};
    C.DepthTarget = true;
  }
  for (CrCase C : std::vector<CrCase>(Cases)) {
    if (C.Name.rfind("cull", 0) == 0 || C.Name.rfind("front", 0) == 0 ||
        C.Name.rfind("depth", 0) == 0)
      continue;
    C.Name = "inner " + C.Name;
    C.Inner = true;
    Cases.push_back(C);
  }
  {
    CrCase &C = add("inner off", {2.4f, 1.6f}, {29.1f, 6.3f}, {9.8f, 30.2f});
    C.Inner = true;
    C.Off = true;
  }
  return Cases;
}

// Draws one triangle with each pixel shader invocation counted and its
// SV_Coverage (or SV_InnerCoverage, in bit 8) ORed into its pixel's texel.
// The pixel shader returns (COLOR.xy, SV_Position.z, 1 for front-facing or
// 2, plus 4 * COLOR.z); COLOR is the vertex position and COLOR.z its index.
HRESULT crCase(Context &Ctx, const CrCase &Case) {
  Checker Check{std::string("conservative ") + Case.Name};
  PipelineShape Shape;
  Shape.PS = Case.Inner ? L"InnerCoveragePS" : L"ConservativePS";
  Shape.Samples = Case.Samples;
  Shape.Raster.CullMode = Case.Cull;
  Shape.Raster.FrontCounterClockwise = Case.FrontCCW;
  if (!Case.Off)
    Shape.Raster.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_ON;
  if (Case.DepthTarget) {
    Shape.DSV = DXGI_FORMAT_D32_FLOAT;
    Shape.Depth = depthState(D3D12_COMPARISON_FUNC_ALWAYS, true, true);
  }
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = Ctx.pipeline(Shape, Pipeline);
  // SV_InnerCoverage needs conservative rasterization.
  if (Case.Off) {
    if (Result != E_INVALIDARG)
      Check.fail("pipeline creation got 0x%08lx expected E_INVALIDARG",
                 static_cast<unsigned long>(Result));
    return Check.result();
  }
  Frame F(Ctx);
  if (SUCCEEDED(Result))
    Result = F.begin(Shape.DSV, Case.Samples);
  if (FAILED(Result))
    return Result;
  F.List->RSSetScissorRects(1, &Case.Scissor);
  if (Case.DepthTarget)
    F.clearDepth({{{0, 0, LONG(Size), LONG(Size)}, 0.125f, 0}});
  CrTriangle T;
  for (UINT I = 0; I < 3; ++I) {
    T.X[I] = Case.V[I][0];
    T.Y[I] = Case.V[I][1];
  }
  std::int64_t Det = crDeterminant(T);
  bool Degenerate = Det == 0;
  // COLOR.z tags a degenerate triangle's vertices.
  std::vector<Vertex> Vertices;
  for (UINT I = 0; I < 3; ++I) {
    float X = T.X[I] / 256.0f, Y = T.Y[I] / 256.0f;
    Vertices.push_back(
        {X, Y, Case.Z[I], {X, Y, Degenerate ? float(I) : 0.0f, 0}});
  }
  Result = F.draw(Pipeline.Get(), Vertices);
  Plane Target, Counter, Coverage, DepthPlane;
  if (SUCCEEDED(Result))
    Result = Case.Samples > 1 ? F.readResolved(Target) : F.readAll(Target);
  if (SUCCEEDED(Result) && Case.DepthTarget) {
    F.transition(F.Depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                 D3D12_RESOURCE_STATE_COPY_SOURCE);
    Result = F.read(F.Depth.Get(), 0, DepthPlane);
  }
  if (SUCCEEDED(Result))
    Result = F.readBuffer(F.UAV.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                          Counter);
  if (SUCCEEDED(Result)) {
    F.transition(F.TextureUAV.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                 D3D12_RESOURCE_STATE_COPY_SOURCE);
    Result = F.read(F.TextureUAV.Get(), 0, Coverage);
  }
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (FAILED(Result))
    return Result;

  bool Front = !Degenerate && (Case.FrontCCW ? Det < 0 : Det > 0);
  bool Culled = (Case.Cull == D3D12_CULL_MODE_BACK && !Front) ||
                (Case.Cull == D3D12_CULL_MODE_FRONT && Front);
  D3D12_RECT Clip = Case.Scissor;
  CrCoverage Cover;
  if (!Culled) {
    // Multisampling covers every sample of each pixel that any sample's
    // shifted copy of the triangle covers.
    Cover.Top = 0;
    Cover.Bottom = Size;
    Cover.Rows.assign(Size, {int(Size), 0});
    for (auto P : samplePositions(Case.Samples)) {
      CrCoverage C =
          crCoverage(T, Clip, Case.Samples > 1, P[0] * 16, P[1] * 16);
      for (int Row = std::max(C.Top, 0); Row < std::min(C.Bottom, int(Size));
           ++Row) {
        auto Span = C.Rows[Row - C.Top];
        if (Span[0] >= Span[1])
          continue;
        Cover.Rows[Row][0] = std::min(Cover.Rows[Row][0], Span[0]);
        Cover.Rows[Row][1] = std::max(Cover.Rows[Row][1], Span[1]);
      }
    }
    for (auto &Span : Cover.Rows)
      if (Span[0] >= Span[1])
        Span = {0, 0};
    D3D12_RECT Band = crTileBand(T, crTiles(Size, Size));
    for (int Row = Cover.Top; Row < Cover.Bottom; ++Row) {
      auto &Span = Cover.Rows[Row - Cover.Top];
      if (Row < Band.top || Row >= Band.bottom) {
        Span = {0, 0};
        continue;
      }
      Span[0] = std::max(Span[0], int(Band.left));
      Span[1] = std::max(Span[0], std::min(Span[1], int(Band.right)));
    }
  }
  CrInner Inner{};
  bool HasInner = crInner(T, Inner);
  // A degenerate triangle shades with the attributes and z of its first
  // vertex.
  const UINT First = 0;
  std::array<float, 3> FX, FY;
  for (UINT I = 0; I < 3; ++I) {
    FX[I] = T.X[I] / 256.0f;
    FY[I] = T.Y[I] / 256.0f;
  }
  float Area =
      (FX[1] - FX[0]) * (FY[2] - FY[0]) - (FX[2] - FX[0]) * (FY[1] - FY[0]);
  auto interpolate = [&](const std::array<float, 3> &Value, float X, float Y) {
    if (Degenerate)
      return Value[First];
    float B1 =
        ((X - FX[0]) * (FY[2] - FY[0]) - (FX[2] - FX[0]) * (Y - FY[0])) / Area;
    float B2 =
        ((FX[1] - FX[0]) * (Y - FY[0]) - (X - FX[0]) * (FY[1] - FY[0])) / Area;
    return Value[0] + B1 * (Value[1] - Value[0]) + B2 * (Value[2] - Value[0]);
  };
  std::uint32_t WantCount = 0;
  UINT AllSamples = (1u << Case.Samples) - 1;
  for (int Y = 0; Y < int(Size); ++Y)
    for (int X = 0; X < int(Size); ++X) {
      bool Covered = Cover.covers(X, Y) && X >= Clip.left && X < Clip.right &&
                     Y >= Clip.top && Y < Clip.bottom;
      WantCount += Covered;
      float CX = X + 0.5f, CY = Y + 0.5f;
      Color G = Target.color(X, Y);
      std::uint32_t GotMask = Coverage.at<std::uint32_t>(X, Y);
      std::uint32_t WantMask = 0;
      if (Covered)
        WantMask =
            Case.Inner ? (HasInner && Inner.inner(X, Y)) << 8 | 1 : AllSamples;
      if (GotMask != WantMask)
        Check.fail("coverage (%d,%d) got 0x%x expected 0x%x", X, Y, GotMask,
                   WantMask);
      if (!Covered) {
        if (G != Black)
          Check.fail("color (%d,%d) got (%g %g %g %g) expected nothing", X, Y,
                     G[0], G[1], G[2], G[3]);
        continue;
      }
      float WantW = (Front ? 1.0f : 2.0f) + (Degenerate ? 4.0f * First : 0.0f);
      float WantX = interpolate(FX, CX, CY), WantY = interpolate(FY, CX, CY);
      float WantZ = interpolate(Case.Z, CX, CY);
      if (G[3] != WantW || std::fabs(G[0] - WantX) > 0.02f ||
          std::fabs(G[1] - WantY) > 0.02f || std::fabs(G[2] - WantZ) > 1e-3f)
        Check.fail("color (%d,%d) got (%g %g %g %g) expected (%g %g %g %g)", X,
                   Y, G[0], G[1], G[2], G[3], WantX, WantY, WantZ, WantW);
      if (Case.DepthTarget) {
        float Got = asFloat(DepthPlane.depth(DepthKind::D32, X, Y));
        float Want = std::clamp(WantZ, 0.0f, 1.0f);
        if (std::fabs(Got - Want) > 1e-3f)
          Check.fail("depth (%d,%d) got %g expected %g", X, Y, Got, Want);
      }
    }
  std::uint32_t GotCount = Counter.at<std::uint32_t>(0, 0);
  if (GotCount != WantCount)
    Check.fail("invocations got %u expected %u", GotCount, WantCount);
  return Check.result();
}

HRESULT exerciseConservative(Context &Ctx) {
  D3D12_FEATURE_DATA_D3D12_OPTIONS Options{};
  HRESULT Status =
      check("Query options",
            Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS,
                                            &Options, sizeof(Options)));
  if (SUCCEEDED(Status) && Options.ConservativeRasterizationTier !=
                               D3D12_CONSERVATIVE_RASTERIZATION_TIER_3)
    Status = check("ConservativeRasterizationTier", E_FAIL);
  if (FAILED(Status))
    return Status;
  for (const CrCase &Case : crCases())
    if (FAILED(crCase(Ctx, Case)))
      Status = E_FAIL;
  return Status;
}

//===----------------------------------------------------------------------===//
// W4 rows A8 to A13 and G7: features the runtime reports for every DDI 0110
// driver.
//===----------------------------------------------------------------------===//

// A convex polygon in target pixel coordinates with one color.
struct Tri {
  std::vector<double> P;
  Color C;
};

// The image \p Tris draw, later triangles on top, averaged over the standard
// \p Samples positions. A sample within 1/64 pixel of an edge makes the
// fixture ambiguous and is reported as a mismatch.
std::vector<Color> rasterize(const std::vector<Tri> &Tris, Checker &Check,
                             UINT Samples = 1) {
  std::vector<Color> Out(Size * Size, Black);
  const auto &Positions = samplePositions(Samples);
  for (UINT Y = 0; Y < Size; ++Y)
    for (UINT X = 0; X < Size; ++X) {
      Color Sum{};
      for (const auto &S : Positions) {
        double PX = X + 0.5 + S[0] / 16.0, PY = Y + 0.5 + S[1] / 16.0;
        Color Got = Black;
        for (const Tri &T : Tris) {
          const auto &P = T.P;
          size_t N = P.size() / 2;
          double Area = 0;
          for (size_t E = 0; E < N; ++E)
            Area += P[E * 2] * P[(E + 1) % N * 2 + 1] -
                    P[(E + 1) % N * 2] * P[E * 2 + 1];
          if (Area == 0)
            continue;
          double Min = std::numeric_limits<double>::max();
          for (size_t E = 0; E < N; ++E) {
            double AX = P[E * 2], AY = P[E * 2 + 1];
            double BX = P[(E + 1) % N * 2], BY = P[(E + 1) % N * 2 + 1];
            double D = ((BX - AX) * (PY - AY) - (BY - AY) * (PX - AX)) /
                       std::hypot(BX - AX, BY - AY);
            Min = std::min(Min, Area > 0 ? D : -D);
          }
          if (std::fabs(Min) <= 1.0 / 64)
            Check.fail("ambiguous fixture sample (%g,%g)", PX, PY);
          if (Min > 0)
            Got = T.C;
        }
        for (UINT I = 0; I < 4; ++I)
          Sum[I] += Got[I];
      }
      for (UINT I = 0; I < 4; ++I)
        Sum[I] /= float(Positions.size());
      Out[Y * Size + X] = Sum;
    }
  return Out;
}

Tri tri(const Vertex &A, const Vertex &B, const Vertex &C, const Color &Col) {
  return {{A.X, A.Y, B.X, B.Y, C.X, C.Y}, Col};
}

// Appends a counterclockwise (back-facing) rectangle.
void backRect(std::vector<Vertex> &Out, float X0, float Y0, float X1, float Y1,
              float Z, const Color &C) {
  Vertex TL{X0, Y0, Z, C}, TR{X1, Y0, Z, C}, BL{X0, Y1, Z, C}, BR{X1, Y1, Z, C};
  Out.insert(Out.end(), {TL, BL, TR, TR, BL, BR});
}

template <typename T>
HRESULT queryList(Frame &F, ComPtr<T> &Out, const char *What) {
  return check(What, F.List.As(&Out));
}

//--- A8: independent front and back stencil references and masks. ---------

// Rows 0-23 replace the cleared 0x33 with references 0x5A (front, left half)
// and 0xA5 (back, right half) through write masks 0x0F and 0xF0. Rows 0-7
// then pass an EQUAL test through read masks 0x0F and 0xF0 and increment;
// rows 8-15 fail it and zero. Rows 24-31 use OMSetStencilRef, which sets both
// faces, with a DEPTH_STENCIL1 pipeline.
HRESULT stencilFacesCase(Context &Ctx, DXGI_FORMAT Format) {
  Checker Check{std::string("stencil faces ") + formatName(Format)};
  D3D12_DEPTH_STENCIL_DESC1 Replace = depthState();
  Replace.StencilEnable = TRUE;
  Replace.StencilReadMask = 0xff;
  Replace.StencilWriteMask = 0x0f;
  Replace.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                       D3D12_STENCIL_OP_REPLACE, D3D12_COMPARISON_FUNC_ALWAYS};
  Replace.BackFace = Replace.FrontFace;
  D3D12_DEPTH_STENCIL_DESC1 Equal = Replace;
  Equal.StencilReadMask = 0x0f;
  Equal.StencilWriteMask = 0xff;
  Equal.FrontFace = {D3D12_STENCIL_OP_ZERO, D3D12_STENCIL_OP_KEEP,
                     D3D12_STENCIL_OP_INCR, D3D12_COMPARISON_FUNC_EQUAL};
  Equal.BackFace = Equal.FrontFace;
  ComPtr<ID3D12PipelineState> First, Second, Third;
  PipelineShape Shape;
  Shape.DSV = Format;
  Shape.Depth = Replace;
  Shape.BackReadMask = 0xff;
  Shape.BackWriteMask = 0xf0;
  HRESULT Result = Ctx.pipeline(Shape, First);
  Shape.Depth = Equal;
  Shape.BackReadMask = 0xf0;
  Shape.BackWriteMask = 0xff;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Shape, Second);
  Shape.Depth = Replace;
  Shape.Depth.StencilWriteMask = 0xff;
  Shape.BackReadMask = Shape.BackWriteMask = -1;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Shape, Third);
  Frame F(Ctx);
  if (SUCCEEDED(Result))
    Result = F.begin(Format);
  ComPtr<ID3D12GraphicsCommandList8> List8;
  if (SUCCEEDED(Result))
    Result = queryList(F, List8, "Query ID3D12GraphicsCommandList8");
  if (FAILED(Result))
    return Result;
  F.clearDepth({{{0, 0, LONG(Size), LONG(Size)}, 1.0f, 0x33}});
  auto faces = [](float Y0, float Y1) {
    std::vector<Vertex> V;
    rect(V, 0, Y0, 16, Y1, 0.5f, Green);
    backRect(V, 16, Y0, 32, Y1, 0.5f, Green);
    return V;
  };
  List8->OMSetFrontAndBackStencilRef(0x5a, 0xa5);
  Result = F.draw(First.Get(), faces(0, 24));
  List8->OMSetFrontAndBackStencilRef(0x1a, 0xa7);
  if (SUCCEEDED(Result))
    Result = F.draw(Second.Get(), faces(0, 8));
  List8->OMSetFrontAndBackStencilRef(0x1b, 0xb7);
  if (SUCCEEDED(Result))
    Result = F.draw(nullptr, faces(8, 16));
  F.List->OMSetStencilRef(0x5c);
  if (SUCCEEDED(Result))
    Result = F.draw(Third.Get(), faces(24, 32));
  Plane Image, Stencil;
  if (SUCCEEDED(Result))
    Result = F.readAll(Image, nullptr, &Stencil);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (FAILED(Result))
    return Result;
  Check.color(Image, [](UINT, UINT) { return Green; });
  Check.stencil(Stencil, [](UINT X, UINT Y) -> UINT {
    bool Front = X < 16;
    if (Y >= 24)
      return 0x5c;
    if (Y >= 16)
      return Front ? 0x3a : 0xa3;
    if (Y >= 8)
      return 0;
    return Front ? 0x3b : 0xa4;
  });
  return Check.result();
}

HRESULT exerciseStencilFaces(Context &Ctx) {
  D3D12_FEATURE_DATA_D3D12_OPTIONS14 Options{};
  HRESULT Status =
      check("Query options 14",
            Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS14,
                                            &Options, sizeof(Options)));
  if (SUCCEEDED(Status) &&
      !Options.IndependentFrontAndBackStencilRefMaskSupported)
    Status = check("IndependentFrontAndBackStencilRefMaskSupported", E_FAIL);
  for (DXGI_FORMAT Format :
       {DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_D32_FLOAT_S8X24_UINT})
    if (FAILED(stencilFacesCase(Ctx, Format)))
      Status = E_FAIL;
  return Status;
}

//--- A9: triangle fans. ----------------------------------------------------

constexpr std::uint16_t Cut16 = 0xffff;

// Fan triangle i is (v[i+1], v[i+2], v[0]) with the provoking vertex
// v[i+1]. The indexed fixture has no strip cut: stock draws stray geometry
// for a fan restarted by a cut index, which no restart model reproduces.
std::vector<Tri> fanTriangles(const std::vector<Vertex> &V,
                              const std::vector<std::uint16_t> &Run) {
  std::vector<Tri> Out;
  for (size_t K = 0; K + 2 < Run.size(); ++K)
    Out.push_back(
        tri(V[Run[K + 1]], V[Run[K + 2]], V[Run[0]], V[Run[K + 1]].C));
  return Out;
}

Color vertexColor(UINT I) { return {float(I + 1), float(I * 2), 0.5f, 1}; }

HRESULT fanCase(Context &Ctx, bool Indexed) {
  Checker Check{Indexed ? "triangle fan indexed" : "triangle fan"};
  std::vector<std::array<float, 2>> Points;
  std::vector<std::uint16_t> Indices;
  if (!Indexed) {
    Points = {{0, 0}, {32, 0}, {32, 16}, {32, 30}, {16, 32}, {0, 32}};
    for (std::uint16_t I = 0; I < Points.size(); ++I)
      Indices.push_back(I);
  } else {
    Points = {{6.2f, 20.3f},  {14.0f, 2.4f}, {25.8f, 26.8f}, {31.3f, 15.0f},
              {17.2f, 16.3f}, {4.7f, 11.7f}, {14.2f, 28.6f}, {24.7f, 4.1f}};
    Indices = {4, 3, 7, 1, 5, 0, 6, 2};
  }
  std::vector<Vertex> V;
  for (UINT I = 0; I < Points.size(); ++I)
    V.push_back({Points[I][0], Points[I][1], 0.5f, vertexColor(I)});
  ComPtr<ID3D12PipelineState> Pipeline;
  PipelineShape Shape;
  Shape.VS = L"FlatVS";
  Shape.PS = L"FlatPS";
  HRESULT Result = Ctx.pipeline(Shape, Pipeline);
  Frame F(Ctx);
  if (SUCCEEDED(Result))
    Result = F.begin(DXGI_FORMAT_UNKNOWN);
  if (FAILED(Result))
    return Result;
  F.List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLEFAN);
  Result = Indexed ? F.drawIndexed(Pipeline.Get(), V, Indices)
                   : F.draw(Pipeline.Get(), V);
  Plane Image;
  if (SUCCEEDED(Result))
    Result = F.readAll(Image);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (FAILED(Result))
    return Result;
  std::vector<Color> Want = rasterize(fanTriangles(V, Indices), Check);
  Check.color(Image, [&](UINT X, UINT Y) { return Want[Y * Size + X]; });
  return Check.result();
}

HRESULT exerciseTriangleFan(Context &Ctx) {
  D3D12_FEATURE_DATA_D3D12_OPTIONS15 Options{};
  HRESULT Status =
      check("Query options 15",
            Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS15,
                                            &Options, sizeof(Options)));
  if (SUCCEEDED(Status) && !Options.TriangleFanSupported)
    Status = check("TriangleFanSupported", E_FAIL);
  for (bool Indexed : {false, true})
    if (FAILED(fanCase(Ctx, Indexed)))
      Status = E_FAIL;
  return Status;
}

//--- A10 and A11: depth bias. ----------------------------------------------

// The biased depth of a flat primitive at \p Z: the bias scales by 2^-16 for
// D16, 2^-24 for D24 and by the unit in
// the last place of Z for D32, the clamp limits the offset, and the sum
// rounds to float.
float biasedDepth(DepthKind Kind, float Z, float Bias, float Clamp) {
  float R = Kind == DepthKind::D16   ? std::ldexp(1.0f, -16)
            : Kind == DepthKind::D24 ? std::ldexp(1.0f, -24)
                                     : std::ldexp(1.0f, std::ilogb(Z) - 23);
  float Offset = Bias * R;
  if (Clamp > 0)
    Offset = std::min(Offset, Clamp);
  else if (Clamp < 0)
    Offset = std::max(Offset, Clamp);
  return Z + Offset;
}

float depthFor(DepthKind Kind) { return Kind == DepthKind::D24 ? 0.25f : 0.5f; }

constexpr DXGI_FORMAT BiasFormats[] = {DXGI_FORMAT_D16_UNORM,
                                       DXGI_FORMAT_D24_UNORM_S8_UINT,
                                       DXGI_FORMAT_D32_FLOAT};

D3D12_DEPTH_STENCIL_DESC1 alwaysWrite() {
  return depthState(D3D12_COMPARISON_FUNC_ALWAYS, true, true);
}

// Eight columns of the dynamic depth bias: pipelines A and B take the
// dynamic flag with static biases 100 and 200, C has a static bias of 300.
// Binding any pipeline sets the bias to its own, and RSSetDepthBias then
// overrides it whether or not the pipeline has the dynamic flag.
HRESULT dynamicBiasCase(Context &Ctx, DXGI_FORMAT Format) {
  Checker Check{std::string("dynamic depth bias ") + formatName(Format)};
  DepthKind Kind = depthKind(Format);
  float Z = depthFor(Kind);
  ComPtr<ID3D12PipelineState> A, B, C;
  PipelineShape Shape;
  Shape.DSV = Format;
  Shape.Depth = alwaysWrite();
  Shape.Flags = D3D12_PIPELINE_STATE_FLAG_DYNAMIC_DEPTH_BIAS;
  Shape.Raster.DepthBias = 100;
  HRESULT Result = Ctx.pipeline(Shape, A);
  Shape.Raster.DepthBias = 200;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Shape, B);
  Shape.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
  Shape.Raster.DepthBias = 300;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Shape, C);
  Frame F(Ctx);
  if (SUCCEEDED(Result))
    Result = F.begin(Format);
  ComPtr<ID3D12GraphicsCommandList9> List9;
  if (SUCCEEDED(Result))
    Result = queryList(F, List9, "Query ID3D12GraphicsCommandList9");
  if (FAILED(Result))
    return Result;
  F.clearDepth({{{0, 0, LONG(Size), LONG(Size)}, 1.0f, 0}});
  struct Step {
    ID3D12PipelineState *Pipeline;
    bool SetBias;
    float Bias, Clamp;
    float Want, WantClamp;
  };
  const Step Steps[] = {
      {A.Get(), false, 0, 0, 100, 0},
      {nullptr, true, 1000, 0, 1000, 0},
      {nullptr, true, 1000, 1e-5f, 1000, 1e-5f},
      {nullptr, true, -500.5f, 0, -500.5f, 0},
      {B.Get(), true, 1000, 0, 200, 0},
      {C.Get(), true, 1000, 0, 300, 0},
      {nullptr, true, 700, 0, 700, 0},
      {A.Get(), false, 0, 0, 100, 0},
  };
  for (UINT I = 0; I < 8 && SUCCEEDED(Result); ++I) {
    const Step &S = Steps[I];
    if (S.SetBias)
      List9->RSSetDepthBias(S.Bias, S.Clamp, 0);
    std::vector<Vertex> V;
    rect(V, float(I * 4), 0, float(I * 4 + 4), 32, Z, Green);
    Result = F.draw(S.Pipeline, V);
  }
  Plane Image, Depth;
  if (SUCCEEDED(Result))
    Result = F.readAll(Image, &Depth);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (FAILED(Result))
    return Result;
  Check.color(Image, [](UINT, UINT) { return Green; });
  Check.depth(Depth, Kind, [&](UINT X, UINT) {
    const Step &S = Steps[X / 4];
    return encodeDepth(Kind, biasedDepth(Kind, Z, S.Want, S.WantClamp));
  });
  return Check.result();
}

// A strip of two rectangles joined by index 0xFFFF, which names vertex 65535
// when it does not cut.
enum class CutStep { Dynamic, DynamicOff, Reset, Static, StaticOverride };

HRESULT dynamicCutCase(Context &Ctx, CutStep Step) {
  static const char *Names[] = {"dynamic", "dynamic off", "reset", "static",
                                "static override"};
  Checker Check{std::string("dynamic strip cut ") + Names[UINT(Step)]};
  ComPtr<ID3D12PipelineState> Off, On, Static;
  PipelineShape Shape;
  Shape.Flags = D3D12_PIPELINE_STATE_FLAG_DYNAMIC_INDEX_BUFFER_STRIP_CUT;
  HRESULT Result = Ctx.pipeline(Shape, Off);
  Shape.StripCut = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Shape, On);
  Shape.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Shape, Static);
  Frame F(Ctx);
  if (SUCCEEDED(Result))
    Result = F.begin(DXGI_FORMAT_UNKNOWN);
  ComPtr<ID3D12GraphicsCommandList9> List9;
  if (SUCCEEDED(Result))
    Result = queryList(F, List9, "Query ID3D12GraphicsCommandList9");
  if (FAILED(Result))
    return Result;
  std::vector<Vertex> V(0x10000, Vertex{0, 0, 0.5f, Green});
  const float Points[][2] = {{1.8f, 1.6f},   {13.3f, 2.5f},  {2.1f, 13.4f},
                             {12.0f, 13.3f}, {17.7f, 17.6f}, {30.2f, 17.9f},
                             {17.7f, 30.7f}, {30.7f, 29.6f}};
  for (UINT I = 0; I < 8; ++I)
    V[I] = {Points[I][0], Points[I][1], 0.5f, Green};
  V[0xffff] = {3.0f, 28.1f, 0.5f, Green};
  const std::vector<std::uint16_t> Indices = {0, 1, 2, 3, Cut16, 4, 5, 6, 7};
  F.List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
  bool Cuts = false;
  switch (Step) {
  case CutStep::Dynamic:
    F.List->SetPipelineState(Off.Get());
    List9->IASetIndexBufferStripCutValue(
        D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF);
    Cuts = true;
    break;
  case CutStep::DynamicOff:
    F.List->SetPipelineState(On.Get());
    List9->IASetIndexBufferStripCutValue(
        D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED);
    break;
  case CutStep::Reset:
    List9->IASetIndexBufferStripCutValue(
        D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF);
    F.List->SetPipelineState(Off.Get());
    break;
  case CutStep::Static:
    F.List->SetPipelineState(Static.Get());
    Cuts = true;
    break;
  case CutStep::StaticOverride:
    F.List->SetPipelineState(Static.Get());
    List9->IASetIndexBufferStripCutValue(
        D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED);
    break;
  }
  Result = F.drawIndexed(nullptr, V, Indices);
  Plane Image;
  if (SUCCEEDED(Result))
    Result = F.readAll(Image);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (FAILED(Result))
    return Result;
  std::vector<Tri> Tris;
  std::vector<std::uint16_t> Run;
  auto flush = [&] {
    for (size_t K = 0; K + 2 < Run.size(); ++K)
      Tris.push_back(tri(V[Run[K]], V[Run[K + 1]], V[Run[K + 2]], Green));
    Run.clear();
  };
  for (std::uint16_t I : Indices) {
    if (Cuts && I == Cut16)
      flush();
    else
      Run.push_back(I);
  }
  flush();
  std::vector<Color> Want = rasterize(Tris, Check);
  Check.color(Image, [&](UINT X, UINT Y) { return Want[Y * Size + X]; });
  return Check.result();
}

HRESULT exerciseDynamicState(Context &Ctx) {
  D3D12_FEATURE_DATA_D3D12_OPTIONS15 Options15{};
  D3D12_FEATURE_DATA_D3D12_OPTIONS16 Options16{};
  HRESULT Status =
      check("Query options 15",
            Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS15,
                                            &Options15, sizeof(Options15)));
  if (SUCCEEDED(Status))
    Status =
        check("Query options 16",
              Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS16,
                                              &Options16, sizeof(Options16)));
  if (SUCCEEDED(Status) && !Options15.DynamicIndexBufferStripCutSupported)
    Status = check("DynamicIndexBufferStripCutSupported", E_FAIL);
  if (SUCCEEDED(Status) && !Options16.DynamicDepthBiasSupported)
    Status = check("DynamicDepthBiasSupported", E_FAIL);
  for (DXGI_FORMAT Format : BiasFormats)
    if (FAILED(dynamicBiasCase(Ctx, Format)))
      Status = E_FAIL;
  for (CutStep Step : {CutStep::Dynamic, CutStep::DynamicOff, CutStep::Reset,
                       CutStep::Static, CutStep::StaticOverride})
    if (FAILED(dynamicCutCase(Ctx, Step)))
      Status = E_FAIL;
  return Status;
}

//--- A11: narrow quadrilateral lines and non-integral depth bias. ----------

// Each line rasterizes as the rectangle one pixel wide centered on it, with
// no extension past its endpoints.
HRESULT narrowLineCase(Context &Ctx, UINT Samples) {
  Checker Check{"narrow lines " + std::to_string(Samples) + "x"};
  const float Lines[][4] = {
      {2.3f, 3.4f, 29.6f, 3.4f},   {3.6f, 8.5f, 28.5f, 16.8f},
      {5.3f, 30.5f, 12.7f, 19.4f}, {20.3f, 28.6f, 30.8f, 21.6f},
      {16.2f, 6.1f, 18.9f, 6.7f},  {25.4f, 9.3f, 25.4f, 1.2f}};
  std::vector<Vertex> V;
  std::vector<Tri> Tris;
  for (const auto &L : Lines) {
    V.push_back({L[0], L[1], 0.5f, Green});
    V.push_back({L[2], L[3], 0.5f, Green});
    double DX = L[2] - L[0], DY = L[3] - L[1], Len = std::hypot(DX, DY);
    double NX = -DY / Len * 0.5, NY = DX / Len * 0.5;
    std::array<double, 2> P0{L[0] + NX, L[1] + NY}, P1{L[2] + NX, L[3] + NY},
        P2{L[2] - NX, L[3] - NY}, P3{L[0] - NX, L[1] - NY};
    Tris.push_back(
        {{P0[0], P0[1], P1[0], P1[1], P2[0], P2[1], P3[0], P3[1]}, Green});
  }
  ComPtr<ID3D12PipelineState> Pipeline;
  PipelineShape Shape;
  Shape.Raster2 = true;
  Shape.LineMode = D3D12_LINE_RASTERIZATION_MODE_QUADRILATERAL_NARROW;
  Shape.Topology = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
  Shape.Samples = Samples;
  HRESULT Result = Ctx.pipeline(Shape, Pipeline);
  Frame F(Ctx);
  if (SUCCEEDED(Result))
    Result = F.begin(DXGI_FORMAT_UNKNOWN, Samples);
  if (FAILED(Result))
    return Result;
  F.List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_LINELIST);
  Result = F.draw(Pipeline.Get(), V);
  Plane Image;
  if (SUCCEEDED(Result))
    Result = Samples == 1 ? F.readAll(Image) : F.readResolved(Image);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (FAILED(Result))
    return Result;
  std::vector<Color> Want = rasterize(Tris, Check, Samples);
  Check.color(Image, [&](UINT X, UINT Y) { return Want[Y * Size + X]; });
  return Check.result();
}

// Eight columns, each with its own float RASTERIZER2 bias.
HRESULT fractionalBiasCase(Context &Ctx, DXGI_FORMAT Format) {
  Checker Check{std::string("fractional depth bias ") + formatName(Format)};
  DepthKind Kind = depthKind(Format);
  float Z = depthFor(Kind);
  constexpr float Biases[] = {100.5f, -37.25f, 1.0f,   -1.0f,
                              0.5f,   100.75f, -0.75f, 2.0f};
  std::vector<ComPtr<ID3D12PipelineState>> Pipelines(8);
  PipelineShape Shape;
  Shape.DSV = Format;
  Shape.Depth = alwaysWrite();
  Shape.Raster2 = true;
  HRESULT Result = S_OK;
  for (UINT I = 0; I < 8 && SUCCEEDED(Result); ++I) {
    Shape.DepthBias2 = Biases[I];
    Result = Ctx.pipeline(Shape, Pipelines[I]);
  }
  Frame F(Ctx);
  if (SUCCEEDED(Result))
    Result = F.begin(Format);
  if (FAILED(Result))
    return Result;
  F.clearDepth({{{0, 0, LONG(Size), LONG(Size)}, 1.0f, 0}});
  for (UINT I = 0; I < 8 && SUCCEEDED(Result); ++I) {
    std::vector<Vertex> V;
    rect(V, float(I * 4), 0, float(I * 4 + 4), 32, Z, Green);
    Result = F.draw(Pipelines[I].Get(), V);
  }
  Plane Image, Depth;
  if (SUCCEEDED(Result))
    Result = F.readAll(Image, &Depth);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (FAILED(Result))
    return Result;
  Check.color(Image, [](UINT, UINT) { return Green; });
  Check.depth(Depth, Kind, [&](UINT X, UINT) {
    return encodeDepth(Kind, biasedDepth(Kind, Z, Biases[X / 4], 0));
  });
  return Check.result();
}

HRESULT exerciseNarrowLines(Context &Ctx) {
  D3D12_FEATURE_DATA_D3D12_OPTIONS19 Options{};
  HRESULT Status =
      check("Query options 19",
            Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS19,
                                            &Options, sizeof(Options)));
  if (SUCCEEDED(Status) && !Options.NarrowQuadrilateralLinesSupported)
    Status = check("NarrowQuadrilateralLinesSupported", E_FAIL);
  for (UINT Samples : {1u, 4u})
    if (FAILED(narrowLineCase(Ctx, Samples)))
      Status = E_FAIL;
  for (DXGI_FORMAT Format : BiasFormats)
    if (FAILED(fractionalBiasCase(Ctx, Format)))
      Status = E_FAIL;
  return Status;
}

//--- A12, A13 and G7: compute fixtures. ------------------------------------

// A compute list with a version 1.2 root signature: a root UAV at u0, a
// table of SRVs t0-t4 and a UAV at u1, and samplers s0-s2 that are either
// static or in a descriptor table.
struct ComputeRig {
  explicit ComputeRig(Context &Ctx) : Ctx(Ctx), F(Ctx) {}

  HRESULT begin(const std::vector<D3D12_STATIC_SAMPLER_DESC1> &Static,
                const std::vector<D3D12_SAMPLER_DESC2> &Dynamic = {}) {
    ID3D12Device *Device = Ctx.Device;
    D3D12_DESCRIPTOR_RANGE1 Ranges[3] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 0, 0,
         D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE |
             D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE,
         0},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 0,
         D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE |
             D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE,
         5},
        {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, UINT(Dynamic.size()), 0, 0,
         D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0}};
    D3D12_ROOT_PARAMETER1 Params[3]{};
    Params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    Params[0].Descriptor = {0, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    Params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    Params[1].DescriptorTable = {2, Ranges};
    Params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    Params[2].DescriptorTable = {1, Ranges + 2};
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC Desc{};
    Desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_2;
    Desc.Desc_1_2.NumParameters = Dynamic.empty() ? 2 : 3;
    Desc.Desc_1_2.pParameters = Params;
    Desc.Desc_1_2.NumStaticSamplers = UINT(Static.size());
    Desc.Desc_1_2.pStaticSamplers = Static.data();
    ComPtr<ID3DBlob> Blob, Error;
    HRESULT Result =
        check("Serialize root signature 1.2",
              D3D12SerializeVersionedRootSignature(&Desc, &Blob, &Error));
    if (FAILED(Result) && Error)
      std::fprintf(stderr, "%s\n",
                   static_cast<const char *>(Error->GetBufferPointer()));
    if (SUCCEEDED(Result))
      Result = check("Create root signature 1.2",
                     Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                                 Blob->GetBufferSize(),
                                                 IID_PPV_ARGS(&Root)));
    if (SUCCEEDED(Result))
      Result = F.begin(DXGI_FORMAT_UNKNOWN);
    if (SUCCEEDED(Result))
      Result =
          check("Create results",
                createBuffer(Device, D3D12_HEAP_TYPE_DEFAULT, 4096,
                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS, Results,
                             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
    D3D12_DESCRIPTOR_HEAP_DESC ViewDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 6,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    if (SUCCEEDED(Result))
      Result =
          check("Create compute view heap",
                Device->CreateDescriptorHeap(&ViewDesc, IID_PPV_ARGS(&Views)));
    if (SUCCEEDED(Result) && !Dynamic.empty()) {
      D3D12_DESCRIPTOR_HEAP_DESC SamplerDesc{
          D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, UINT(Dynamic.size()),
          D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
      Result = check(
          "Create sampler heap",
          Device->CreateDescriptorHeap(&SamplerDesc, IID_PPV_ARGS(&Samplers)));
      ComPtr<ID3D12Device11> Device11;
      if (SUCCEEDED(Result))
        Result = check("Query ID3D12Device11",
                       Device->QueryInterface(IID_PPV_ARGS(&Device11)));
      if (FAILED(Result))
        return Result;
      D3D12_CPU_DESCRIPTOR_HANDLE Handle =
          Samplers->GetCPUDescriptorHandleForHeapStart();
      UINT Step = Device->GetDescriptorHandleIncrementSize(
          D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
      for (const D3D12_SAMPLER_DESC2 &S : Dynamic) {
        Device11->CreateSampler2(&S, Handle);
        Handle.ptr += Step;
      }
    }
    if (FAILED(Result))
      return Result;
    Increment = Device->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_SHADER_RESOURCE_VIEW_DESC Null{};
    Null.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    Null.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    Null.Texture2D.MipLevels = 1;
    for (UINT Slot : {0u, 1u, 2u, 4u}) {
      Null.Format =
          Slot == 1 ? DXGI_FORMAT_R32G32B32A32_UINT : DXGI_FORMAT_R32_FLOAT;
      Device->CreateShaderResourceView(nullptr, &Null, cpu(Slot));
    }
    Null.Format = DXGI_FORMAT_R32_TYPELESS;
    Null.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    Null.Buffer = {0, 1, 0, D3D12_BUFFER_SRV_FLAG_RAW};
    Device->CreateShaderResourceView(nullptr, &Null, cpu(3));
    D3D12_UNORDERED_ACCESS_VIEW_DESC NullUAV{};
    NullUAV.Format = DXGI_FORMAT_R32_UINT;
    NullUAV.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    Device->CreateUnorderedAccessView(nullptr, nullptr, &NullUAV, cpu(5));
    return S_OK;
  }

  D3D12_CPU_DESCRIPTOR_HANDLE cpu(UINT Slot) {
    D3D12_CPU_DESCRIPTOR_HANDLE Handle =
        Views->GetCPUDescriptorHandleForHeapStart();
    Handle.ptr += Slot * Increment;
    return Handle;
  }

  // A Texture2D view of every mip of \p Resource at t<Slot>.
  void texture(UINT Slot, ID3D12Resource *Resource, DXGI_FORMAT Format) {
    D3D12_SHADER_RESOURCE_VIEW_DESC View{};
    View.Format = Format;
    View.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    View.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    View.Texture2D.MipLevels = UINT(-1);
    Ctx.Device->CreateShaderResourceView(Resource, &View, cpu(Slot));
  }

  // Uploads \p Bytes bytes as the raw Coords buffer at t3.
  HRESULT coords(const void *Data, UINT64 Bytes) {
    ComPtr<ID3D12Resource> Buffer;
    HRESULT Result = F.upload(Data, Bytes, Buffer);
    if (FAILED(Result))
      return Result;
    D3D12_SHADER_RESOURCE_VIEW_DESC View{};
    View.Format = DXGI_FORMAT_R32_TYPELESS;
    View.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    View.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    View.Buffer = {0, UINT(Bytes / 4), 0, D3D12_BUFFER_SRV_FLAG_RAW};
    Ctx.Device->CreateShaderResourceView(Buffer.Get(), &View, cpu(3));
    return S_OK;
  }

  HRESULT dispatch(const wchar_t *Entry, UINT X = 1) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC Desc{};
    Desc.pRootSignature = Root.Get();
    HRESULT Result = Ctx.shader(Entry, Desc.CS);
    ComPtr<ID3D12PipelineState> Pipeline;
    if (SUCCEEDED(Result))
      Result = check("Create compute pipeline",
                     Ctx.Device->CreateComputePipelineState(
                         &Desc, IID_PPV_ARGS(&Pipeline)));
    if (FAILED(Result))
      return Result;
    Pipelines.push_back(Pipeline);
    ID3D12GraphicsCommandList1 *List = F.List.Get();
    ID3D12DescriptorHeap *Heaps[] = {Views.Get(), Samplers.Get()};
    List->SetDescriptorHeaps(Samplers ? 2 : 1, Heaps);
    List->SetComputeRootSignature(Root.Get());
    List->SetPipelineState(Pipeline.Get());
    List->SetComputeRootUnorderedAccessView(0, Results->GetGPUVirtualAddress());
    List->SetComputeRootDescriptorTable(
        1, Views->GetGPUDescriptorHandleForHeapStart());
    if (Samplers)
      List->SetComputeRootDescriptorTable(
          2, Samplers->GetGPUDescriptorHandleForHeapStart());
    List->Dispatch(X, 1, 1);
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    List->ResourceBarrier(1, &Barrier);
    return S_OK;
  }

  // Submits the list and returns the first \p Count result words.
  HRESULT finish(std::vector<std::uint32_t> &Words, UINT Count) {
    Plane Out;
    HRESULT Result =
        F.readBuffer(Results.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, Out);
    if (SUCCEEDED(Result))
      Result = F.submit();
    if (FAILED(Result))
      return Result;
    Words.resize(Count);
    std::memcpy(Words.data(), Out.Bytes.data(), Count * 4);
    return S_OK;
  }

  Context &Ctx;
  Frame F;
  ComPtr<ID3D12RootSignature> Root;
  ComPtr<ID3D12DescriptorHeap> Views, Samplers;
  ComPtr<ID3D12Resource> Results;
  std::vector<ComPtr<ID3D12PipelineState>> Pipelines;
  UINT Increment = 0;
};

D3D12_RESOURCE_DESC textureDesc(UINT Width, UINT Height, DXGI_FORMAT Format,
                                UINT Mips = 1) {
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  Desc.Width = Width;
  Desc.Height = Height;
  Desc.DepthOrArraySize = 1;
  Desc.MipLevels = UINT16(Mips);
  Desc.Format = Format;
  Desc.SampleDesc.Count = 1;
  return Desc;
}

template <typename T>
std::vector<unsigned char> bytesOf(const std::vector<T> &V) {
  std::vector<unsigned char> Out(V.size() * sizeof(T));
  std::memcpy(Out.data(), V.data(), Out.size());
  return Out;
}

D3D12_STATIC_SAMPLER_DESC1 staticSampler(UINT Register, D3D12_FILTER Filter,
                                         D3D12_TEXTURE_ADDRESS_MODE Address,
                                         D3D12_SAMPLER_FLAGS Flags) {
  D3D12_STATIC_SAMPLER_DESC1 Desc{};
  Desc.Filter = Filter;
  Desc.AddressU = Desc.AddressV = Desc.AddressW = Address;
  Desc.MaxAnisotropy = 1;
  Desc.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
  Desc.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
  Desc.MaxLOD = Flags & D3D12_SAMPLER_FLAG_NON_NORMALIZED_COORDINATES
                    ? 0
                    : D3D12_FLOAT32_MAX;
  Desc.ShaderRegister = Register;
  Desc.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  Desc.Flags = Flags;
  return Desc;
}

D3D12_SAMPLER_DESC2 dynamicSampler(const D3D12_STATIC_SAMPLER_DESC1 &S) {
  D3D12_SAMPLER_DESC2 Desc{};
  Desc.Filter = S.Filter;
  Desc.AddressU = S.AddressU;
  Desc.AddressV = S.AddressV;
  Desc.AddressW = S.AddressW;
  Desc.MaxAnisotropy = S.MaxAnisotropy;
  Desc.ComparisonFunc = S.ComparisonFunc;
  Desc.MinLOD = S.MinLOD;
  Desc.MaxLOD = S.MaxLOD;
  Desc.Flags = S.Flags;
  return Desc;
}

HRESULT checkWords(Checker &Check, const std::vector<std::uint32_t> &Got,
                   const std::vector<std::uint32_t> &Want) {
  for (size_t I = 0; I < Want.size(); ++I)
    if (Got[I] != Want[I])
      Check.fail("word %zu got 0x%08x (%g) expected 0x%08x (%g)", I, Got[I],
                 double(asFloat(Got[I])), Want[I], double(asFloat(Want[I])));
  return Check.result();
}

std::uint32_t floatBits(float F) {
  std::uint32_t Bits;
  std::memcpy(&Bits, &F, 4);
  return Bits;
}

//--- A12: non-normalized coordinates and UINT border colors. ---------------

// S0 point-samples and S1 bilinearly filters the 8x8 texture x + 8y with
// texel coordinates; S1 has a transparent black border. S2 gathers a 2x2
// RGBA32_UINT texture outside [0, 1] for its UINT border color.
HRESULT samplerFlagsCase(Context &Ctx, bool Descriptors) {
  Checker Check{Descriptors ? "sampler flags descriptors"
                            : "sampler flags static"};
  std::vector<D3D12_STATIC_SAMPLER_DESC1> Static = {
      staticSampler(0, D3D12_FILTER_MIN_MAG_MIP_POINT,
                    D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                    D3D12_SAMPLER_FLAG_NON_NORMALIZED_COORDINATES),
      staticSampler(1, D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT,
                    D3D12_TEXTURE_ADDRESS_MODE_BORDER,
                    D3D12_SAMPLER_FLAG_NON_NORMALIZED_COORDINATES),
      staticSampler(2, D3D12_FILTER_MIN_MAG_MIP_POINT,
                    D3D12_TEXTURE_ADDRESS_MODE_BORDER,
                    D3D12_SAMPLER_FLAG_UINT_BORDER_COLOR)};
  std::array<std::uint32_t, 4> Border;
  std::vector<D3D12_SAMPLER_DESC2> Dynamic;
  if (Descriptors) {
    for (const auto &S : Static)
      Dynamic.push_back(dynamicSampler(S));
    Border = {0x87654321u, 0xffffffffu, 0x01000001u, 0x7fffffffu};
    std::memcpy(Dynamic[2].UintBorderColor, Border.data(), 16);
    Static.clear();
  } else {
    Static[2].BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE_UINT;
    Border = {1, 1, 1, 1};
  }
  ComputeRig Rig(Ctx);
  HRESULT Result = Rig.begin(Static, Dynamic);
  std::vector<float> Values(64);
  for (UINT I = 0; I < 64; ++I)
    Values[I] = float(I);
  std::vector<std::uint32_t> Texels(16);
  for (UINT I = 0; I < 4; ++I)
    for (UINT C = 0; C < 4; ++C)
      Texels[I * 4 + C] = 0x100 * (C + 1) + I;
  ComPtr<ID3D12Resource> FloatTex, UintTex;
  if (SUCCEEDED(Result))
    Result = Rig.F.texture(
        textureDesc(8, 8, DXGI_FORMAT_R32_FLOAT), {bytesOf(Values)},
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, FloatTex);
  if (SUCCEEDED(Result))
    Result = Rig.F.texture(
        textureDesc(2, 2, DXGI_FORMAT_R32G32B32A32_UINT), {bytesOf(Texels)},
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, UintTex);
  const std::vector<float> Coords = {0.5f,  0.5f, 3.5f,  2.5f, 1.0f,  0.5f,
                                     2.25f, 3.5f, -3.0f, 0.5f, 10.0f, 1.5f,
                                     0.0f,  1.5f, 8.0f,  7.5f};
  if (SUCCEEDED(Result))
    Result = Rig.coords(Coords.data(), Coords.size() * 4);
  if (FAILED(Result))
    return Result;
  Rig.texture(0, FloatTex.Get(), DXGI_FORMAT_R32_FLOAT);
  Rig.texture(1, UintTex.Get(), DXGI_FORMAT_R32G32B32A32_UINT);
  Result = Rig.dispatch(L"SamplerCS");
  std::vector<std::uint32_t> Words;
  if (SUCCEEDED(Result))
    Result = Rig.finish(Words, 36);
  if (FAILED(Result))
    return Result;
  std::vector<std::uint32_t> Want;
  for (float V : {0.0f, 19.0f, 1.0f, 26.0f, 0.0f, 15.0f, 8.0f, 63.0f})
    Want.push_back(floatBits(V));
  for (float V : {0.0f, 19.0f, 0.5f, 25.75f, 0.0f, 0.0f, 4.0f, 31.5f})
    Want.push_back(floatBits(V));
  for (UINT C = 0; C < 4; ++C)
    for (UINT I = 0; I < 4; ++I)
      Want.push_back(Border[C]);
  for (UINT I : {2u, 3u, 1u, 0u})
    Want.push_back(Texels[I * 4]);
  return checkWords(Check, Words, Want);
}

HRESULT exerciseSamplerFlags(Context &Ctx) {
  D3D12_FEATURE_DATA_D3D12_OPTIONS17 Options{};
  HRESULT Status =
      check("Query options 17",
            Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS17,
                                            &Options, sizeof(Options)));
  if (SUCCEEDED(Status) && !Options.NonNormalizedCoordinateSamplersSupported)
    Status = check("NonNormalizedCoordinateSamplersSupported", E_FAIL);
  // The runtime refuses sampler flags below shader model 6.7 though it
  // reports the cap; check that refusal leaves the device usable.
  D3D12_FEATURE_DATA_SHADER_MODEL Model{D3D_SHADER_MODEL_6_7};
  if (FAILED(Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &Model,
                                             sizeof(Model))))
    Model.HighestShaderModel = D3D_SHADER_MODEL_5_1;
  if (Model.HighestShaderModel < D3D_SHADER_MODEL_6_7) {
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC Desc{D3D_ROOT_SIGNATURE_VERSION_1_2};
    auto Sampler = staticSampler(0, D3D12_FILTER_MIN_MAG_MIP_POINT,
                                 D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                                 D3D12_SAMPLER_FLAG_NON_NORMALIZED_COORDINATES);
    Desc.Desc_1_2.NumStaticSamplers = 1;
    Desc.Desc_1_2.pStaticSamplers = &Sampler;
    ComPtr<ID3DBlob> Blob, Error;
    ComPtr<ID3D12RootSignature> Root;
    HRESULT Result = D3D12SerializeVersionedRootSignature(&Desc, &Blob, &Error);
    HRESULT Created = SUCCEEDED(Result)
                          ? Ctx.Device->CreateRootSignature(
                                0, Blob->GetBufferPointer(),
                                Blob->GetBufferSize(), IID_PPV_ARGS(&Root))
                          : Result;
    bool Refused = SUCCEEDED(Result) && FAILED(Created) &&
                   Ctx.Device->GetDeviceRemovedReason() == S_OK;
    std::printf("Sampler flags below shader model 6.7 serialize=0x%08lx "
                "create=0x%08lx refused=%u: %s\n",
                static_cast<unsigned long>(Result),
                static_cast<unsigned long>(Created), Refused,
                Refused ? "PASS" : "FAIL");
    return Refused ? Status : E_FAIL;
  }
  for (bool Descriptors : {false, true})
    if (FAILED(samplerFlagsCase(Ctx, Descriptors)))
      Status = E_FAIL;
  return Status;
}

//--- A13: behavior guarantees. ---------------------------------------------

// Render targets and the depth buffer of different sizes: only the region
// they share is checked. \p DepthMip puts the depth view on mip 1 of a 32x32
// resource instead of shrinking the second render target.
HRESULT mismatchCase(Context &Ctx, bool DepthMip) {
  Checker Check{DepthMip ? "mismatched depth mip" : "mismatched target"};
  constexpr UINT Common = 16;
  ComPtr<ID3D12PipelineState> Pipeline;
  PipelineShape Shape;
  Shape.PS = L"TwoTargetPS";
  Shape.Targets = 2;
  Shape.DSV = DXGI_FORMAT_D32_FLOAT;
  Shape.Depth = depthState(D3D12_COMPARISON_FUNC_LESS, true, true);
  HRESULT Result = Ctx.pipeline(Shape, Pipeline);
  Frame F(Ctx);
  if (SUCCEEDED(Result))
    Result = F.begin(DepthMip ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_D32_FLOAT);
  if (FAILED(Result))
    return Result;
  ID3D12Device *Device = Ctx.Device;
  D3D12_HEAP_PROPERTIES Default{D3D12_HEAP_TYPE_DEFAULT};
  UINT Second = DepthMip ? Size : Common;
  D3D12_RESOURCE_DESC Desc =
      textureDesc(Second, Second, DXGI_FORMAT_R32G32B32A32_FLOAT);
  Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  ComPtr<ID3D12Resource> Target1, DepthTex;
  Result = check(
      "Create second target",
      Device->CreateCommittedResource(&Default, D3D12_HEAP_FLAG_NONE, &Desc,
                                      D3D12_RESOURCE_STATE_RENDER_TARGET,
                                      nullptr, IID_PPV_ARGS(&Target1)));
  ID3D12Resource *DepthRes = F.Depth.Get();
  if (SUCCEEDED(Result) && DepthMip) {
    Desc = textureDesc(Size, Size, DXGI_FORMAT_D32_FLOAT, 2);
    Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    Result = check(
        "Create depth mips",
        Device->CreateCommittedResource(&Default, D3D12_HEAP_FLAG_NONE, &Desc,
                                        D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                        nullptr, IID_PPV_ARGS(&DepthTex)));
    DepthRes = DepthTex.Get();
  }
  ComPtr<ID3D12DescriptorHeap> RTVs, DSVs;
  D3D12_DESCRIPTOR_HEAP_DESC RTVDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2};
  D3D12_DESCRIPTOR_HEAP_DESC DSVDesc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
  if (SUCCEEDED(Result))
    Result = check("Create RTV heap",
                   Device->CreateDescriptorHeap(&RTVDesc, IID_PPV_ARGS(&RTVs)));
  if (SUCCEEDED(Result))
    Result = check("Create DSV heap",
                   Device->CreateDescriptorHeap(&DSVDesc, IID_PPV_ARGS(&DSVs)));
  if (FAILED(Result))
    return Result;
  D3D12_CPU_DESCRIPTOR_HANDLE RTV[2] = {
      RTVs->GetCPUDescriptorHandleForHeapStart()};
  RTV[1].ptr = RTV[0].ptr + Device->GetDescriptorHandleIncrementSize(
                                D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  D3D12_CPU_DESCRIPTOR_HANDLE DSV = DSVs->GetCPUDescriptorHandleForHeapStart();
  Device->CreateRenderTargetView(F.Target.Get(), nullptr, RTV[0]);
  Device->CreateRenderTargetView(Target1.Get(), nullptr, RTV[1]);
  D3D12_DEPTH_STENCIL_VIEW_DESC DSVView{};
  DSVView.Format = DXGI_FORMAT_D32_FLOAT;
  DSVView.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
  DSVView.Texture2D.MipSlice = DepthMip ? 1 : 0;
  Device->CreateDepthStencilView(DepthRes, &DSVView, DSV);
  const float Clear[4] = {0, 0, 0, 0};
  F.List->ClearRenderTargetView(RTV[1], Clear, 0, nullptr);
  F.List->ClearDepthStencilView(DSV, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0,
                                nullptr);
  F.List->OMSetRenderTargets(2, RTV, FALSE, &DSV);
  const Color A{0.25f, 0.5f, 0, 1}, B{0.5f, 0.25f, 1, 1}, C{1, 0, 0.5f, 1};
  std::vector<Vertex> V;
  rect(V, 0, 0, 32, 32, 0.5f, A);
  rect(V, 0, 0, 32, 32, 0.75f, B);
  rect(V, 4, 4, 12, 12, 0.25f, C);
  Result = F.draw(Pipeline.Get(), V);
  Plane Image, Image1, Depth;
  if (SUCCEEDED(Result))
    Result = F.readAll(Image);
  F.transition(Target1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
  F.transition(DepthRes, D3D12_RESOURCE_STATE_DEPTH_WRITE,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
  if (SUCCEEDED(Result))
    Result = F.read(Target1.Get(), 0, Image1);
  if (SUCCEEDED(Result))
    Result = F.read(DepthRes, DepthMip ? 1 : 0, Depth);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (FAILED(Result))
    return Result;
  auto inner = [](UINT X, UINT Y) {
    return X >= 4 && X < 12 && Y >= 4 && Y < 12;
  };
  for (UINT Y = 0; Y < Common; ++Y)
    for (UINT X = 0; X < Common; ++X) {
      Color W = inner(X, Y) ? C : A, W1 = W;
      for (float &Channel : W1)
        Channel *= 2;
      Color G = Image.color(X, Y), G1 = Image1.color(X, Y);
      if (G != W || G1 != W1)
        Check.fail("targets (%u,%u) got (%g %g %g %g)/(%g %g %g %g)", X, Y,
                   G[0], G[1], G[2], G[3], G1[0], G1[1], G1[2], G1[3]);
      std::uint32_t WD =
          encodeDepth(DepthKind::D32, inner(X, Y) ? 0.25f : 0.5f);
      std::uint32_t GD = Depth.depth(DepthKind::D32, X, Y);
      if (GD != WD)
        Check.fail("depth (%u,%u) got 0x%08x expected 0x%08x", X, Y, GD, WD);
    }
  // Stock draws only within the extent every bound output shares, leaving
  // the larger first target cleared outside it.
  for (UINT Y = 0; Y < Size; ++Y)
    for (UINT X = 0; X < Size; ++X)
      if (X >= Common || Y >= Common) {
        Color G = Image.color(X, Y);
        if (G != Color{0, 0, 0, 0})
          Check.fail("outside shared extent (%u,%u) got (%g %g %g %g)", X, Y,
                     G[0], G[1], G[2], G[3]);
      }
  return Check.result();
}

// Point sampling a W-texel row at u selects floor(u W) with the product
// rounded to float: each coordinate k/W is tried as rounded and one ulp
// toward zero.
HRESULT pointRoundCase(Context &Ctx, UINT Width) {
  Checker Check{"point rounding " + std::to_string(Width)};
  ComputeRig Rig(Ctx);
  HRESULT Result = Rig.begin({staticSampler(0, D3D12_FILTER_MIN_MAG_MIP_POINT,
                                            D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                                            D3D12_SAMPLER_FLAG_NONE)});
  std::vector<float> Values(Width);
  for (UINT I = 0; I < Width; ++I)
    Values[I] = float(I);
  ComPtr<ID3D12Resource> Texture;
  if (SUCCEEDED(Result))
    Result = Rig.F.texture(
        textureDesc(Width, 1, DXGI_FORMAT_R32_FLOAT), {bytesOf(Values)},
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, Texture);
  std::vector<float> Coords;
  std::vector<std::uint32_t> Want;
  for (UINT I = 0; I < 32; ++I) {
    UINT K = 1 + I * (Width - 2) / 31;
    float Exact = float(K) / float(Width);
    for (float U : {std::nextafter(Exact, 0.0f), Exact}) {
      Coords.insert(Coords.end(), {U, 0.5f});
      float Texel = std::floor(U * float(Width));
      Want.push_back(floatBits(std::min(Texel, float(Width - 1))));
    }
  }
  if (SUCCEEDED(Result))
    Result = Rig.coords(Coords.data(), Coords.size() * 4);
  if (FAILED(Result))
    return Result;
  Rig.texture(0, Texture.Get(), DXGI_FORMAT_R32_FLOAT);
  Result = Rig.dispatch(L"PointCS");
  std::vector<std::uint32_t> Words;
  if (SUCCEEDED(Result))
    Result = Rig.finish(Words, 64);
  if (FAILED(Result))
    return Result;
  return checkWords(Check, Words, Want);
}

// MIN_MAG_ANISOTROPIC_MIP_POINT on a 16x16 texture whose mip m holds m + 1:
// the minor axis sets the level of detail, which rounds to the nearest mip.
// The root signature serializer refuses the filter for static samplers.
HRESULT anisoPointMipCase(Context &Ctx) {
  Checker Check{"aniso point mip"};
  D3D12_STATIC_SAMPLER_DESC1 Sampler =
      staticSampler(0, D3D12_FILTER_MIN_MAG_ANISOTROPIC_MIP_POINT,
                    D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_SAMPLER_FLAG_NONE);
  Sampler.MaxAnisotropy = 16;
  ComputeRig Rig(Ctx);
  HRESULT Result = Rig.begin({}, {dynamicSampler(Sampler)});
  std::vector<std::vector<unsigned char>> Mips;
  for (UINT M = 0; M < 5; ++M) {
    UINT Side = 16 >> M;
    Mips.push_back(bytesOf(std::vector<float>(Side * Side, float(M + 1))));
  }
  ComPtr<ID3D12Resource> Texture;
  if (SUCCEEDED(Result))
    Result =
        Rig.F.texture(textureDesc(16, 16, DXGI_FORMAT_R32_FLOAT, 5), Mips,
                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, Texture);
  struct Case {
    float Lod, RatioX, RatioY;
    UINT Mip;
  };
  const Case Cases[] = {{0.25f, 1, 1, 0}, {0.75f, 1, 1, 1}, {1.25f, 1, 1, 1},
                        {1.75f, 1, 1, 2}, {2.25f, 4, 1, 2}, {2.75f, 1, 4, 3},
                        {3.25f, 1, 1, 3}, {3.75f, 1, 1, 4}};
  std::vector<float> Gradients;
  std::vector<std::uint32_t> Want;
  for (const Case &C : Cases) {
    float Step = std::exp2(C.Lod) / 16;
    Gradients.insert(Gradients.end(), {Step * C.RatioX, 0, 0, Step * C.RatioY});
    Want.push_back(floatBits(float(C.Mip + 1)));
  }
  if (SUCCEEDED(Result))
    Result = Rig.coords(Gradients.data(), Gradients.size() * 4);
  if (FAILED(Result))
    return Result;
  Rig.texture(2, Texture.Get(), DXGI_FORMAT_R32_FLOAT);
  Result = Rig.dispatch(L"AnisoCS");
  std::vector<std::uint32_t> Words;
  if (SUCCEEDED(Result))
    Result = Rig.finish(Words, 8);
  if (FAILED(Result))
    return Result;
  return checkWords(Check, Words, Want);
}

HRESULT exerciseGuarantees(Context &Ctx) {
  D3D12_FEATURE_DATA_D3D12_OPTIONS19 Options{};
  HRESULT Status =
      check("Query options 19",
            Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS19,
                                            &Options, sizeof(Options)));
  if (SUCCEEDED(Status) && !Options.MismatchingOutputDimensionsSupported)
    Status = check("MismatchingOutputDimensionsSupported", E_FAIL);
  if (SUCCEEDED(Status) && !Options.PointSamplingAddressesNeverRoundUp)
    Status = check("PointSamplingAddressesNeverRoundUp", E_FAIL);
  if (SUCCEEDED(Status) && !Options.AnisoFilterWithPointMipSupported)
    Status = check("AnisoFilterWithPointMipSupported", E_FAIL);
  for (bool DepthMip : {false, true})
    if (FAILED(mismatchCase(Ctx, DepthMip)))
      Status = E_FAIL;
  for (UINT Width : {8u, 7u, 100u, 4093u})
    if (FAILED(pointRoundCase(Ctx, Width)))
      Status = E_FAIL;
  if (FAILED(anisoPointMipCase(Ctx)))
    Status = E_FAIL;
  return Status;
}

//--- G7: castable formats and relaxed casting. -----------------------------

// An RGBA8_UNORM texture created with castable formats R32_UINT and
// R32_FLOAT is written through an R32_UINT UAV and read back through an
// R32_FLOAT SRV and by copy.
// A BC1 texture castable to R32G32_UINT is written one block per texel through
// an unordered-access view of that format, then read through its BC1 view.
HRESULT castableBlockCase(Context &Ctx) {
  Checker Check{"castable block view"};
  ComputeRig Rig(Ctx);
  HRESULT Result = Rig.begin({});
  ComPtr<ID3D12Device10> Device10;
  if (SUCCEEDED(Result))
    Result = check("Query ID3D12Device10",
                   Ctx.Device->QueryInterface(IID_PPV_ARGS(&Device10)));
  D3D12_RESOURCE_DESC1 Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  Desc.Width = Desc.Height = 8;
  Desc.DepthOrArraySize = 1;
  Desc.MipLevels = 1;
  Desc.Format = DXGI_FORMAT_BC1_UNORM;
  Desc.SampleDesc.Count = 1;
  Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  const DXGI_FORMAT Castable[] = {DXGI_FORMAT_R32G32_UINT};
  D3D12_HEAP_PROPERTIES Default{D3D12_HEAP_TYPE_DEFAULT};
  ComPtr<ID3D12Resource> Texture;
  if (SUCCEEDED(Result))
    Result = check("CreateCommittedResource3 BC1 castable to R32G32_UINT",
                   Device10->CreateCommittedResource3(
                       &Default, D3D12_HEAP_FLAG_NONE, &Desc,
                       D3D12_BARRIER_LAYOUT_COMMON, nullptr, nullptr, 1,
                       Castable, IID_PPV_ARGS(&Texture)));
  if (FAILED(Result))
    return Result;
  D3D12_UNORDERED_ACCESS_VIEW_DESC UAV{};
  UAV.Format = DXGI_FORMAT_R32G32_UINT;
  UAV.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
  Ctx.Device->CreateUnorderedAccessView(Texture.Get(), nullptr, &UAV,
                                        Rig.cpu(5));
  Rig.texture(4, Texture.Get(), DXGI_FORMAT_BC1_UNORM);
  Rig.F.transition(Texture.Get(), D3D12_RESOURCE_STATE_COMMON,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  Result = Rig.dispatch(L"BlockWriteCS");
  Rig.F.transition(Texture.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  if (SUCCEEDED(Result))
    Result = Rig.dispatch(L"BlockReadCS");
  std::vector<std::uint32_t> Words;
  if (SUCCEEDED(Result))
    Result = Rig.finish(Words, 64);
  if (FAILED(Result))
    return Result;
  const std::uint32_t Colors[4] = {0xff0000ffu, 0xff00ff00u, 0xffff0000u,
                                   0xffffffffu};
  for (UINT I = 0; I < 64; ++I) {
    UINT X = I % 8, Y = I / 8;
    std::uint32_t Want = Colors[(Y / 4) * 2 + X / 4];
    if (Words[I] != Want)
      Check.fail("texel (%u,%u) got 0x%08x expected 0x%08x", X, Y, Words[I],
                 Want);
  }
  return Check.result();
}

// An R8G8B8A8_UNORM render target castable to R32_FLOAT is cleared through
// an R32_FLOAT render-target view.
HRESULT castableTargetCase(Context &Ctx) {
  Checker Check{"castable render target"};
  Frame F(Ctx);
  HRESULT Result = F.begin(DXGI_FORMAT_UNKNOWN);
  ComPtr<ID3D12Device10> Device10;
  if (SUCCEEDED(Result))
    Result = check("Query ID3D12Device10",
                   Ctx.Device->QueryInterface(IID_PPV_ARGS(&Device10)));
  D3D12_RESOURCE_DESC1 Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  Desc.Width = Desc.Height = 4;
  Desc.DepthOrArraySize = 1;
  Desc.MipLevels = 1;
  Desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  Desc.SampleDesc.Count = 1;
  Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  const DXGI_FORMAT Castable[] = {DXGI_FORMAT_R32_FLOAT};
  D3D12_HEAP_PROPERTIES Default{D3D12_HEAP_TYPE_DEFAULT};
  ComPtr<ID3D12Resource> Texture;
  ComPtr<ID3D12DescriptorHeap> RTVs;
  if (SUCCEEDED(Result))
    Result = check("CreateCommittedResource3 castable target",
                   Device10->CreateCommittedResource3(
                       &Default, D3D12_HEAP_FLAG_NONE, &Desc,
                       D3D12_BARRIER_LAYOUT_RENDER_TARGET, nullptr, nullptr, 1,
                       Castable, IID_PPV_ARGS(&Texture)));
  D3D12_DESCRIPTOR_HEAP_DESC RTVDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  if (SUCCEEDED(Result))
    Result =
        check("Create RTV heap",
              Ctx.Device->CreateDescriptorHeap(&RTVDesc, IID_PPV_ARGS(&RTVs)));
  if (FAILED(Result))
    return Result;
  D3D12_RENDER_TARGET_VIEW_DESC View{};
  View.Format = DXGI_FORMAT_R32_FLOAT;
  View.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
  D3D12_CPU_DESCRIPTOR_HANDLE RTV = RTVs->GetCPUDescriptorHandleForHeapStart();
  Ctx.Device->CreateRenderTargetView(Texture.Get(), &View, RTV);
  const float Clear[4] = {2.5f, 0, 0, 0};
  F.List->ClearRenderTargetView(RTV, Clear, 0, nullptr);
  F.transition(Texture.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
  Plane Copy;
  Result = F.read(Texture.Get(), 0, Copy);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (FAILED(Result))
    return Result;
  for (UINT Y = 0; Y < 4; ++Y)
    for (UINT X = 0; X < 4; ++X) {
      std::uint32_t Got = Copy.at<std::uint32_t>(X, Y);
      if (Got != 0x40200000u)
        Check.fail("texel (%u,%u) got 0x%08x", X, Y, Got);
    }
  return Check.result();
}

HRESULT castableRefusalCase(Context &Ctx) {
  ComPtr<ID3D12Device10> Device10;
  HRESULT Result = check("Query ID3D12Device10",
                         Ctx.Device->QueryInterface(IID_PPV_ARGS(&Device10)));
  if (FAILED(Result))
    return Result;
  D3D12_RESOURCE_DESC1 Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  Desc.Width = Desc.Height = 4;
  Desc.DepthOrArraySize = 1;
  Desc.MipLevels = 1;
  Desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  Desc.SampleDesc.Count = 1;
  const DXGI_FORMAT Castable[] = {DXGI_FORMAT_R32_UINT};
  D3D12_HEAP_PROPERTIES Default{D3D12_HEAP_TYPE_DEFAULT};
  ComPtr<ID3D12Resource> Texture;
  HRESULT Created = Device10->CreateCommittedResource3(
      &Default, D3D12_HEAP_FLAG_NONE, &Desc, D3D12_BARRIER_LAYOUT_COMMON,
      nullptr, nullptr, 1, Castable, IID_PPV_ARGS(&Texture));
  bool Refused =
      Created == E_INVALIDARG && Ctx.Device->GetDeviceRemovedReason() == S_OK;
  std::printf("Castable formats without enhanced barriers create=0x%08lx "
              "refused=%u: %s\n",
              static_cast<unsigned long>(Created), Refused,
              Refused ? "PASS" : "FAIL");
  return Refused ? S_OK : E_FAIL;
}

HRESULT exerciseCastableFormats(Context &Ctx) {
  Checker Check{"castable formats"};
  D3D12_FEATURE_DATA_D3D12_OPTIONS12 Options{};
  HRESULT Status =
      check("Query options 12",
            Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12,
                                            &Options, sizeof(Options)));
  // The runtime reports relaxed casting only with enhanced barriers (W6), and
  // refuses castable-format lists without it; check that refusal leaves the
  // device usable.
  if (SUCCEEDED(Status) && !Options.RelaxedFormatCastingSupported &&
      !Options.EnhancedBarriersSupported)
    return castableRefusalCase(Ctx);
  if (SUCCEEDED(Status) && !Options.RelaxedFormatCastingSupported)
    Status = check("RelaxedFormatCastingSupported", E_FAIL);
  ComputeRig Rig(Ctx);
  HRESULT Result = Rig.begin({});
  ComPtr<ID3D12Device10> Device10;
  if (SUCCEEDED(Result))
    Result = check("Query ID3D12Device10",
                   Ctx.Device->QueryInterface(IID_PPV_ARGS(&Device10)));
  D3D12_RESOURCE_DESC1 Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  Desc.Width = Desc.Height = 4;
  Desc.DepthOrArraySize = 1;
  Desc.MipLevels = 1;
  Desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  Desc.SampleDesc.Count = 1;
  Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  const DXGI_FORMAT Castable[] = {DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_FLOAT};
  D3D12_HEAP_PROPERTIES Default{D3D12_HEAP_TYPE_DEFAULT};
  ComPtr<ID3D12Resource> Texture;
  if (SUCCEEDED(Result))
    Result = check("CreateCommittedResource3 with castable formats",
                   Device10->CreateCommittedResource3(
                       &Default, D3D12_HEAP_FLAG_NONE, &Desc,
                       D3D12_BARRIER_LAYOUT_COMMON, nullptr, nullptr, 2,
                       Castable, IID_PPV_ARGS(&Texture)));
  if (FAILED(Result))
    return Result;
  D3D12_UNORDERED_ACCESS_VIEW_DESC UAV{};
  UAV.Format = DXGI_FORMAT_R32_UINT;
  UAV.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
  Ctx.Device->CreateUnorderedAccessView(Texture.Get(), nullptr, &UAV,
                                        Rig.cpu(5));
  Rig.texture(4, Texture.Get(), DXGI_FORMAT_R32_FLOAT);
  Rig.F.transition(Texture.Get(), D3D12_RESOURCE_STATE_COMMON,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  Result = Rig.dispatch(L"CastWriteCS");
  Rig.F.transition(Texture.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  if (SUCCEEDED(Result))
    Result = Rig.dispatch(L"CastReadCS");
  Rig.F.transition(Texture.Get(),
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
  Plane Copy;
  if (SUCCEEDED(Result))
    Result = Rig.F.read(Texture.Get(), 0, Copy);
  std::vector<std::uint32_t> Words;
  if (SUCCEEDED(Result))
    Result = Rig.finish(Words, 16);
  if (FAILED(Result))
    return Result;
  for (UINT I = 0; I < 16; ++I) {
    std::uint32_t Want = 0x40000000u + I * 0x12345u;
    std::uint32_t Read = Words[I],
                  Copied = Copy.at<std::uint32_t>(I % 4, I / 4);
    if (Read != Want || Copied != Want)
      Check.fail("texel %u read 0x%08x copied 0x%08x expected 0x%08x", I, Read,
                 Copied, Want);
  }
  HRESULT Checked = Check.result();
  if (SUCCEEDED(Checked))
    Checked = castableBlockCase(Ctx);
  if (SUCCEEDED(Checked))
    Checked = castableTargetCase(Ctx);
  return FAILED(Status) ? Status : Checked;
}

// Zero-element null buffer views: a typed SRV, a structured SRV, a raw SRV and
// a typed UAV, each with NumElements 0. Stock accepts them, loads read zero,
// GetDimensions reports zero elements and writes are dropped.
HRESULT exerciseNullBufferViews(Context &Ctx) {
  Checker Check{"null buffer views"};
  ComputeRig Rig(Ctx);
  HRESULT Result = Rig.begin({});
  if (FAILED(Result))
    return Result;
  D3D12_SHADER_RESOURCE_VIEW_DESC SRV{};
  SRV.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  SRV.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
  SRV.Format = DXGI_FORMAT_R32G32B32A32_UINT;
  Ctx.Device->CreateShaderResourceView(nullptr, &SRV, Rig.cpu(0));
  SRV.Format = DXGI_FORMAT_UNKNOWN;
  SRV.Buffer.StructureByteStride = 4;
  Ctx.Device->CreateShaderResourceView(nullptr, &SRV, Rig.cpu(1));
  SRV.Format = DXGI_FORMAT_R32_TYPELESS;
  SRV.Buffer.StructureByteStride = 0;
  SRV.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
  Ctx.Device->CreateShaderResourceView(nullptr, &SRV, Rig.cpu(3));
  D3D12_UNORDERED_ACCESS_VIEW_DESC UAV{};
  UAV.Format = DXGI_FORMAT_R32_UINT;
  UAV.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  Ctx.Device->CreateUnorderedAccessView(nullptr, nullptr, &UAV, Rig.cpu(5));
  Result = check("Create zero-element null buffer views",
                 Ctx.Device->GetDeviceRemovedReason());
  if (SUCCEEDED(Result))
    Result = Rig.dispatch(L"NullViewsCS");
  std::vector<std::uint32_t> Words;
  if (SUCCEEDED(Result))
    Result = Rig.finish(Words, 12);
  if (SUCCEEDED(Result))
    Result = check("Device health", Ctx.Device->GetDeviceRemovedReason());
  if (FAILED(Result))
    return Result;
  static const char *const Names[12] = {
      "typed x", "typed y",  "typed z",   "typed w",    "struct",    "raw",
      "uav",     "sentinel", "typed dim", "struct dim", "raw bytes", "uav dim"};
  for (UINT I = 0; I < 12; ++I) {
    std::uint32_t Want = I == 7 ? 0x600du : 0;
    if (Words[I] != Want)
      Check.fail("%s got 0x%08x expected 0x%08x", Names[I], Words[I], Want);
  }
  return Check.result();
}

struct ModeEntry {
  const wchar_t *Name;
  HRESULT (*Run)(Context &);
};

constexpr ModeEntry Modes[] = {
    {L"castable-formats", exerciseCastableFormats},
    {L"conservative", exerciseConservative},
    {L"depth-bounds", exerciseDepthBounds},
    {L"dynamic-state", exerciseDynamicState},
    {L"guarantees", exerciseGuarantees},
    {L"narrow-lines", exerciseNarrowLines},
    {L"null-buffer-views", exerciseNullBufferViews},
    {L"rov", exerciseRov},
    {L"sampler-flags", exerciseSamplerFlags},
    {L"stencil-faces", exerciseStencilFaces},
    {L"stencil-ref", exerciseStencilRef},
    {L"triangle-fan", exerciseTriangleFan},
    {L"view-instancing", exerciseViewInstancing},
    {L"vrs", exerciseVrs},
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
