//===- WarpGraphicsDepthProbe.cpp - Depth-stencil probe cases -------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Public-API checks of depth-stencil resources, views, clears, depth and
// stencil state, depth bias, depth clip and clamp, and pixel-shader depth
// output, shared by the owned and stock WARP probes. Scenes draw pixel-aligned
// rectangles, so every expected color, depth and stencil value comes from an
// analytic model of the D3D12 output merger.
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
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

bool isGraphicsDepthMode(const wchar_t *Mode);
HRESULT exerciseGraphicsDepth(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                              const wchar_t *Mode, const wchar_t *Prefix);

namespace {
constexpr UINT Size = 32;

HRESULT check(const char *What, HRESULT Result) {
  if (FAILED(Result))
    std::fprintf(stderr, "%s failed: 0x%08lx\n", What,
                 static_cast<unsigned long>(Result));
  return Result;
}

using Color = std::array<float, 4>;
constexpr Color Black{0, 0, 0, 0};
constexpr Color Red{1, 0, 0, 1};
constexpr Color Green{0, 1, 0, 1};
constexpr Color Blue{0, 0, 1, 1};

struct Vertex {
  float X, Y, Z;
  Color C;
};

constexpr D3D12_INPUT_ELEMENT_DESC Elements[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,
     D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12,
     D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};

// Appends a rectangle in 32x32 viewport pixel coordinates as two triangles.
// Depth runs from \p ZL at the left edge to \p ZR at the right edge. Front
// rectangles wind clockwise on screen; back rectangles wind the other way.
void rect(std::vector<Vertex> &Out, float X0, float Y0, float X1, float Y1,
          float ZL, float ZR, const Color &C, bool Back = false) {
  Vertex TL{X0, Y0, ZL, C}, TR{X1, Y0, ZR, C}, BL{X0, Y1, ZL, C},
      BR{X1, Y1, ZR, C};
  if (Back)
    Out.insert(Out.end(), {TL, BL, TR, TR, BL, BR});
  else
    Out.insert(Out.end(), {TL, TR, BL, TR, BR, BL});
}

void rect(std::vector<Vertex> &Out, float X0, float Y0, float X1, float Y1,
          float Z, const Color &C, bool Back = false) {
  rect(Out, X0, Y0, X1, Y1, Z, Z, C, Back);
}

bool inside(UINT X, UINT Y, LONG X0, LONG Y0, LONG X1, LONG Y1) {
  return LONG(X) >= X0 && LONG(X) < X1 && LONG(Y) >= Y0 && LONG(Y) < Y1;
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

// The stored depth for \p Z: UNORM formats round the single-precision
// product with 2^n - 1 half to even after clamping to [0, 1], as stock WARP
// does; D32 stores the float32 value.
std::uint32_t encodeDepth(DepthKind Kind, double Z) {
  switch (Kind) {
  case DepthKind::D16:
    return std::uint32_t(
        std::nearbyint(std::clamp(float(Z), 0.0f, 1.0f) * 65535.0f));
  case DepthKind::D24:
    return std::uint32_t(
        std::nearbyint(std::clamp(float(Z), 0.0f, 1.0f) * 16777215.0f));
  case DepthKind::D32: {
    float F = float(Z);
    std::uint32_t Bits;
    std::memcpy(&Bits, &F, 4);
    return Bits;
  }
  }
  return 0;
}

double decodeDepth(DepthKind Kind, std::uint32_t Raw) {
  switch (Kind) {
  case DepthKind::D16:
    return Raw / 65535.0;
  case DepthKind::D24:
    return Raw / 16777215.0;
  case DepthKind::D32: {
    float F;
    std::memcpy(&F, &Raw, 4);
    return F;
  }
  }
  return 0;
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

using ColorOracle = std::function<Color(UINT, UINT)>;
using DepthOracle = std::function<double(UINT, UINT)>;
using StencilOracle = std::function<UINT(UINT, UINT)>;

HRESULT compareColor(const std::string &Name, const Plane &Got,
                     const ColorOracle &Want, float Tolerance = 1e-5f) {
  unsigned Mismatches = 0;
  for (UINT Y = 0; Y < Got.Height; ++Y)
    for (UINT X = 0; X < Got.Width; ++X) {
      Color W = Want(X, Y), G = Got.color(X, Y);
      bool Same = true;
      for (unsigned C = 0; C < 4; ++C)
        Same &= std::fabs(W[C] - G[C]) <= Tolerance;
      if (!Same && ++Mismatches <= 8)
        std::fprintf(stderr,
                     "%s color (%u,%u): got (%.6f %.6f %.6f %.6f) expected "
                     "(%.6f %.6f %.6f %.6f)\n",
                     Name.c_str(), X, Y, G[0], G[1], G[2], G[3], W[0], W[1],
                     W[2], W[3]);
    }
  if (Mismatches) {
    std::fprintf(stderr, "%s: %u mismatched colors\n", Name.c_str(),
                 Mismatches);
    return E_FAIL;
  }
  return S_OK;
}

HRESULT compareDepth(const std::string &Name, const Plane &Got, DepthKind Kind,
                     const DepthOracle &Want, std::uint32_t Tolerance = 0) {
  unsigned Mismatches = 0;
  for (UINT Y = 0; Y < Got.Height; ++Y)
    for (UINT X = 0; X < Got.Width; ++X) {
      std::uint32_t W = encodeDepth(Kind, Want(X, Y)),
                    G = Got.depth(Kind, X, Y);
      std::uint32_t Diff = W > G ? W - G : G - W;
      if (Diff > Tolerance && ++Mismatches <= 8)
        std::fprintf(stderr,
                     "%s depth (%u,%u): got 0x%08x (%.9g) expected 0x%08x "
                     "(%.9g)\n",
                     Name.c_str(), X, Y, G, decodeDepth(Kind, G), W,
                     decodeDepth(Kind, W));
    }
  if (Mismatches) {
    std::fprintf(stderr, "%s: %u mismatched depths\n", Name.c_str(),
                 Mismatches);
    return E_FAIL;
  }
  return S_OK;
}

HRESULT compareStencil(const std::string &Name, const Plane &Got,
                       const StencilOracle &Want) {
  unsigned Mismatches = 0;
  for (UINT Y = 0; Y < Got.Height; ++Y)
    for (UINT X = 0; X < Got.Width; ++X) {
      UINT W = Want(X, Y) & 0xff, G = Got.stencil(X, Y);
      if (W != G && ++Mismatches <= 8)
        std::fprintf(stderr, "%s stencil (%u,%u): got 0x%02x expected 0x%02x\n",
                     Name.c_str(), X, Y, G, W);
    }
  if (Mismatches) {
    std::fprintf(stderr, "%s: %u mismatched stencil values\n", Name.c_str(),
                 Mismatches);
    return E_FAIL;
  }
  return S_OK;
}

HRESULT pass(const std::string &Name, HRESULT Result) {
  if (SUCCEEDED(Result))
    std::printf("Graphics %s PASS\n", Name.c_str());
  return Result;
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
  return check("Wait for depth queue", Result);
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

struct Context {
  ID3D12Device *Device = nullptr;
  ID3D12CommandQueue *Queue = nullptr;
  // Input layout only; one pixel SRV table at t0; one pixel root UAV at u0.
  ComPtr<ID3D12RootSignature> Root, SRVRoot, UAVRoot;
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
};

HRESULT createRoot(Context &Ctx, const D3D12_ROOT_SIGNATURE_DESC &Desc,
                   ComPtr<ID3D12RootSignature> &Root) {
  ComPtr<ID3DBlob> Blob, Error;
  HRESULT Result =
      check("Serialize depth root",
            D3D12SerializeRootSignature(&Desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                        &Blob, &Error));
  if (FAILED(Result))
    return Result;
  return check("Create depth root",
               Ctx.Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                               Blob->GetBufferSize(),
                                               IID_PPV_ARGS(&Root)));
}

HRESULT createRoots(Context &Ctx) {
  D3D12_ROOT_SIGNATURE_DESC Desc{};
  Desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
  HRESULT Result = createRoot(Ctx, Desc, Ctx.Root);
  D3D12_DESCRIPTOR_RANGE Range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
  D3D12_ROOT_PARAMETER Table{};
  Table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  Table.DescriptorTable = {1, &Range};
  Table.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  Desc.NumParameters = 1;
  Desc.pParameters = &Table;
  if (SUCCEEDED(Result))
    Result = createRoot(Ctx, Desc, Ctx.SRVRoot);
  D3D12_ROOT_PARAMETER UAV{};
  UAV.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  UAV.Descriptor = {0, 0};
  UAV.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  Desc.pParameters = &UAV;
  if (SUCCEEDED(Result))
    Result = createRoot(Ctx, Desc, Ctx.UAVRoot);
  return Result;
}

D3D12_DEPTH_STENCIL_DESC
depthState(D3D12_COMPARISON_FUNC Func = D3D12_COMPARISON_FUNC_LESS,
           bool Write = true, bool Enable = true) {
  D3D12_DEPTH_STENCIL_DESC Desc{};
  Desc.DepthEnable = Enable;
  Desc.DepthWriteMask =
      Write ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
  Desc.DepthFunc = Func;
  Desc.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
  Desc.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
  for (auto *Face : {&Desc.FrontFace, &Desc.BackFace})
    *Face = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
             D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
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
  const wchar_t *PS = L"ColorPS";
  bool Target = true;
  DXGI_FORMAT DSV = DXGI_FORMAT_D32_FLOAT;
  D3D12_DEPTH_STENCIL_DESC Depth = depthState();
  D3D12_RASTERIZER_DESC Raster = rasterState();
  ID3D12RootSignature *Root = nullptr;
};

HRESULT createPipeline(Context &Ctx, const PipelineShape &Shape,
                       ComPtr<ID3D12PipelineState> &Pipeline) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc{};
  Desc.pRootSignature = Shape.Root ? Shape.Root : Ctx.Root.Get();
  HRESULT Result = Ctx.shader(L"DepthVS", Desc.VS);
  if (SUCCEEDED(Result) && Shape.PS)
    Result = Ctx.shader(Shape.PS, Desc.PS);
  if (FAILED(Result))
    return Result;
  auto &Blend = Desc.BlendState.RenderTarget[0];
  Blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  Blend.SrcBlend = Blend.SrcBlendAlpha = D3D12_BLEND_ONE;
  Blend.DestBlend = Blend.DestBlendAlpha = D3D12_BLEND_ZERO;
  Blend.BlendOp = Blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
  Blend.LogicOp = D3D12_LOGIC_OP_NOOP;
  Desc.SampleMask = UINT_MAX;
  Desc.RasterizerState = Shape.Raster;
  Desc.DepthStencilState = Shape.Depth;
  Desc.InputLayout = {Elements, UINT(std::size(Elements))};
  Desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  Desc.NumRenderTargets = Shape.Target ? 1 : 0;
  Desc.RTVFormats[0] =
      Shape.Target ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_UNKNOWN;
  Desc.DSVFormat = Shape.DSV;
  Desc.SampleDesc.Count = 1;
  return check("Create depth pipeline", Ctx.Device->CreateGraphicsPipelineState(
                                            &Desc, IID_PPV_ARGS(&Pipeline)));
}

struct DepthResource {
  DXGI_FORMAT Format = DXGI_FORMAT_D32_FLOAT;
  UINT Width = Size, Height = Size;
  UINT16 Mips = 1, Array = 1;
};

// One recorded command list: render targets, an optional depth-stencil
// resource, descriptor heaps, uploads and readbacks.
class Frame {
public:
  explicit Frame(Context &Ctx) : Ctx(Ctx) {}

  HRESULT begin(UINT TargetCount, const DepthResource *DS) {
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
    D3D12_DESCRIPTOR_HEAP_DESC RTVDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4};
    D3D12_DESCRIPTOR_HEAP_DESC DSVDesc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 8};
    D3D12_DESCRIPTOR_HEAP_DESC SRVDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    if (SUCCEEDED(Result))
      Result =
          check("Create RTV heap",
                Device->CreateDescriptorHeap(&RTVDesc, IID_PPV_ARGS(&RTVs)));
    if (SUCCEEDED(Result))
      Result =
          check("Create DSV heap",
                Device->CreateDescriptorHeap(&DSVDesc, IID_PPV_ARGS(&DSVs)));
    if (SUCCEEDED(Result))
      Result =
          check("Create SRV heap",
                Device->CreateDescriptorHeap(&SRVDesc, IID_PPV_ARGS(&SRVs)));
    D3D12_HEAP_PROPERTIES Default{D3D12_HEAP_TYPE_DEFAULT};
    for (UINT I = 0; I < TargetCount && SUCCEEDED(Result); ++I) {
      D3D12_RESOURCE_DESC Desc{};
      Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
      Desc.Width = Size;
      Desc.Height = Size;
      Desc.DepthOrArraySize = 1;
      Desc.MipLevels = 1;
      Desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
      Desc.SampleDesc.Count = 1;
      Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
      ComPtr<ID3D12Resource> Target;
      Result = check(
          "Create render target",
          Device->CreateCommittedResource(&Default, D3D12_HEAP_FLAG_NONE, &Desc,
                                          D3D12_RESOURCE_STATE_RENDER_TARGET,
                                          nullptr, IID_PPV_ARGS(&Target)));
      if (FAILED(Result))
        break;
      D3D12_CPU_DESCRIPTOR_HANDLE Handle =
          RTVs->GetCPUDescriptorHandleForHeapStart();
      Handle.ptr += I * Device->GetDescriptorHandleIncrementSize(
                            D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
      Device->CreateRenderTargetView(Target.Get(), nullptr, Handle);
      const float Clear[4] = {0, 0, 0, 0};
      List->ClearRenderTargetView(Handle, Clear, 0, nullptr);
      Targets.push_back(Target);
      RTV.push_back(Handle);
    }
    if (SUCCEEDED(Result) && DS) {
      DepthDesc = {};
      DepthDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
      DepthDesc.Width = DS->Width;
      DepthDesc.Height = DS->Height;
      DepthDesc.DepthOrArraySize = DS->Array;
      DepthDesc.MipLevels = DS->Mips;
      DepthDesc.Format = DS->Format;
      DepthDesc.SampleDesc.Count = 1;
      DepthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
      Result = check("Create depth-stencil resource",
                     Device->CreateCommittedResource(
                         &Default, D3D12_HEAP_FLAG_NONE, &DepthDesc,
                         D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr,
                         IID_PPV_ARGS(&Depth)));
    }
    if (FAILED(Result))
      return Result;
    List->SetGraphicsRootSignature(Ctx.Root.Get());
    List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    viewport(0, 0, Size, Size);
    return S_OK;
  }

  void viewport(float X, float Y, float W, float H, float MinZ = 0.0f,
                float MaxZ = 1.0f) {
    D3D12_VIEWPORT Viewport{X, Y, W, H, MinZ, MaxZ};
    D3D12_RECT Scissor{LONG(X), LONG(Y), LONG(X + W), LONG(Y + H)};
    List->RSSetViewports(1, &Viewport);
    List->RSSetScissorRects(1, &Scissor);
  }

  // Creates a DSV of the depth resource in the next DSV heap slot.
  D3D12_CPU_DESCRIPTOR_HANDLE dsv(DXGI_FORMAT Format, UINT Mip = 0,
                                  UINT First = 0, UINT Count = 1,
                                  D3D12_DSV_FLAGS Flags = D3D12_DSV_FLAG_NONE) {
    D3D12_DEPTH_STENCIL_VIEW_DESC Desc{};
    Desc.Format = Format;
    Desc.Flags = Flags;
    if (DepthDesc.DepthOrArraySize > 1) {
      Desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
      Desc.Texture2DArray = {Mip, First, Count};
    } else {
      Desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
      Desc.Texture2D.MipSlice = Mip;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE Handle =
        DSVs->GetCPUDescriptorHandleForHeapStart();
    Handle.ptr += NextDSV++ * Ctx.Device->GetDescriptorHandleIncrementSize(
                                  D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    Ctx.Device->CreateDepthStencilView(Depth.Get(), &Desc, Handle);
    return Handle;
  }

  // Creates a shader-visible SRV of the depth resource and binds its table.
  void bindSRV(DXGI_FORMAT Format, UINT Plane) {
    D3D12_SHADER_RESOURCE_VIEW_DESC Desc{};
    Desc.Format = Format;
    Desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    Desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    Desc.Texture2D.MipLevels = 1;
    Desc.Texture2D.PlaneSlice = Plane;
    UINT Increment = Ctx.Device->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE CPU =
        SRVs->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE GPU =
        SRVs->GetGPUDescriptorHandleForHeapStart();
    CPU.ptr += NextSRV * Increment;
    GPU.ptr += NextSRV++ * Increment;
    Ctx.Device->CreateShaderResourceView(Depth.Get(), &Desc, CPU);
    ID3D12DescriptorHeap *Heaps[] = {SRVs.Get()};
    List->SetDescriptorHeaps(1, Heaps);
    List->SetGraphicsRootSignature(Ctx.SRVRoot.Get());
    List->SetGraphicsRootDescriptorTable(0, GPU);
  }

  HRESULT draw(ID3D12PipelineState *Pipeline,
               const std::vector<Vertex> &Vertices) {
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
    D3D12_VERTEX_BUFFER_VIEW View{Upload->GetGPUVirtualAddress(), UINT(Bytes),
                                  sizeof(Vertex)};
    List->SetPipelineState(Pipeline);
    List->IASetVertexBuffers(0, 1, &View);
    List->DrawInstanced(UINT(Vertices.size()), 1, 0, 0);
    Keep.push_back(Upload);
    return S_OK;
  }

  void transition(ID3D12Resource *Resource, D3D12_RESOURCE_STATES Before,
                  D3D12_RESOURCE_STATES After,
                  UINT Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) {
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Transition = {Resource, Subresource, Before, After};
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

  // Copies back render target \p I.
  HRESULT readTarget(UINT I, Plane &Out) {
    transition(Targets[I].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
    return read(Targets[I].Get(), 0, Out);
  }

  UINT subresource(UINT Mip, UINT Slice, UINT PlaneSlice) const {
    return Mip + Slice * DepthDesc.MipLevels +
           PlaneSlice * DepthDesc.MipLevels * DepthDesc.DepthOrArraySize;
  }

  HRESULT submit() {
    HRESULT Result = check("Close depth list", List->Close());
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
  ComPtr<ID3D12GraphicsCommandList> List;
  ComPtr<ID3D12DescriptorHeap> RTVs, DSVs, SRVs;
  std::vector<ComPtr<ID3D12Resource>> Targets;
  std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> RTV;
  ComPtr<ID3D12Resource> Depth;
  D3D12_RESOURCE_DESC DepthDesc{};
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
  UINT NextDSV = 0, NextSRV = 0;
};

D3D12_CLEAR_FLAGS clearFlags(DXGI_FORMAT Format) {
  return hasStencil(Format) ? D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL
                            : D3D12_CLEAR_FLAG_DEPTH;
}

const char *formatName(DXGI_FORMAT Format) {
  switch (Format) {
  case DXGI_FORMAT_D16_UNORM:
    return "D16";
  case DXGI_FORMAT_R16_TYPELESS:
    return "R16-typeless";
  case DXGI_FORMAT_D24_UNORM_S8_UINT:
    return "D24S8";
  case DXGI_FORMAT_R24G8_TYPELESS:
    return "R24G8-typeless";
  case DXGI_FORMAT_D32_FLOAT:
    return "D32";
  case DXGI_FORMAT_R32_TYPELESS:
    return "R32-typeless";
  case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    return "D32S8";
  case DXGI_FORMAT_R32G8X24_TYPELESS:
    return "R32G8X24-typeless";
  default:
    return "format";
  }
}

//===----------------------------------------------------------------------===//
// Depth: formats, typeless aliases, comparisons, mips, arrays, clears.
//===----------------------------------------------------------------------===//

struct FormatCase {
  DXGI_FORMAT Resource;
  DXGI_FORMAT DSV;
  DXGI_FORMAT DepthSRV;   // UNKNOWN for typed resources.
  DXGI_FORMAT StencilSRV; // UNKNOWN when there is no stencil alias.
};

constexpr FormatCase FormatCases[] = {
    {DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_UNKNOWN,
     DXGI_FORMAT_UNKNOWN},
    {DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_R16_UNORM,
     DXGI_FORMAT_UNKNOWN},
    {DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_D24_UNORM_S8_UINT,
     DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN},
    {DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_D24_UNORM_S8_UINT,
     DXGI_FORMAT_R24_UNORM_X8_TYPELESS, DXGI_FORMAT_X24_TYPELESS_G8_UINT},
    {DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_UNKNOWN,
     DXGI_FORMAT_UNKNOWN},
    {DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_R32_FLOAT,
     DXGI_FORMAT_UNKNOWN},
    {DXGI_FORMAT_D32_FLOAT_S8X24_UINT, DXGI_FORMAT_D32_FLOAT_S8X24_UINT,
     DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN},
    {DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_D32_FLOAT_S8X24_UINT,
     DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, DXGI_FORMAT_X32_TYPELESS_G8X24_UINT},
};

// Three overlapping rectangles under LESS: green (0.3) covers the left half
// in front of red (0.6); blue (0.45) shows in the middle of the right half.
// 0.3 is not exactly representable in UNORM formats, so this also observes
// quantization. Stencil is cleared to 0x5A in the top half.
HRESULT formatCase(Context &Ctx, const FormatCase &F) {
  std::string Name = std::string("depth format ") + formatName(F.Resource);
  DepthKind Kind = depthKind(F.DSV);
  bool Stencil = hasStencil(F.DSV);
  ComPtr<ID3D12PipelineState> Draw, ReadDepth, ReadStencil;
  PipelineShape Shape;
  Shape.DSV = F.DSV;
  HRESULT Result = createPipeline(Ctx, Shape, Draw);
  if (SUCCEEDED(Result) && F.DepthSRV != DXGI_FORMAT_UNKNOWN) {
    PipelineShape Read;
    Read.PS = L"ReadDepthPS";
    Read.DSV = DXGI_FORMAT_UNKNOWN;
    Read.Depth = depthState(D3D12_COMPARISON_FUNC_ALWAYS, false, false);
    Read.Root = Ctx.SRVRoot.Get();
    Result = createPipeline(Ctx, Read, ReadDepth);
    if (SUCCEEDED(Result) && F.StencilSRV != DXGI_FORMAT_UNKNOWN) {
      Read.PS = L"ReadStencilPS";
      Result = createPipeline(Ctx, Read, ReadStencil);
    }
  }
  if (FAILED(Result))
    return Result;
  Frame Frame(Ctx);
  DepthResource DS;
  DS.Format = F.Resource;
  Result = Frame.begin(3, &DS);
  if (FAILED(Result))
    return Result;
  auto DSV = Frame.dsv(F.DSV);
  Frame.List->ClearDepthStencilView(DSV, clearFlags(F.DSV), 1.0f, 0, 0,
                                    nullptr);
  D3D12_RECT Top{0, 0, LONG(Size), LONG(Size / 2)};
  if (Stencil)
    Frame.List->ClearDepthStencilView(DSV, D3D12_CLEAR_FLAG_STENCIL, 0.0f, 0x5A,
                                      1, &Top);
  Frame.List->OMSetRenderTargets(1, &Frame.RTV[0], FALSE, &DSV);
  std::vector<Vertex> V;
  rect(V, 0, 0, 32, 32, 0.6f, Red);
  rect(V, 0, 0, 16, 32, 0.3f, Green);
  rect(V, 8, 8, 24, 24, 0.45f, Blue);
  Result = Frame.draw(Draw.Get(), V);
  if (FAILED(Result))
    return Result;
  auto WantColor = [](UINT X, UINT Y) {
    if (X < 16)
      return Green;
    return inside(X, Y, 8, 8, 24, 24) ? Blue : Red;
  };
  auto WantDepth = [](UINT X, UINT Y) {
    if (X < 16)
      return double(0.3f);
    return inside(X, Y, 8, 8, 24, 24) ? double(0.45f) : double(0.6f);
  };
  auto WantStencil = [](UINT, UINT Y) { return Y < 16 ? 0x5Au : 0u; };
  // Sample the stored planes through the typeless aliases.
  std::vector<Vertex> Full;
  rect(Full, 0, 0, 32, 32, 0.5f, Black);
  if (ReadDepth) {
    Frame.transition(Frame.Depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                     D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Frame.List->OMSetRenderTargets(1, &Frame.RTV[1], FALSE, nullptr);
    Frame.bindSRV(F.DepthSRV, 0);
    Result = Frame.draw(ReadDepth.Get(), Full);
    if (SUCCEEDED(Result) && ReadStencil) {
      Frame.List->OMSetRenderTargets(1, &Frame.RTV[2], FALSE, nullptr);
      Frame.bindSRV(F.StencilSRV, 1);
      Result = Frame.draw(ReadStencil.Get(), Full);
    }
    Frame.transition(Frame.Depth.Get(),
                     D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                     D3D12_RESOURCE_STATE_COPY_SOURCE);
  } else
    Frame.transition(Frame.Depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                     D3D12_RESOURCE_STATE_COPY_SOURCE);
  Plane Target, Sampled, SampledStencil, DepthPlane, StencilPlane;
  if (SUCCEEDED(Result))
    Result = Frame.readTarget(0, Target);
  if (SUCCEEDED(Result) && ReadDepth)
    Result = Frame.readTarget(1, Sampled);
  if (SUCCEEDED(Result) && ReadStencil)
    Result = Frame.readTarget(2, SampledStencil);
  if (SUCCEEDED(Result))
    Result =
        Frame.read(Frame.Depth.Get(), Frame.subresource(0, 0, 0), DepthPlane);
  if (SUCCEEDED(Result) && Stencil)
    Result =
        Frame.read(Frame.Depth.Get(), Frame.subresource(0, 0, 1), StencilPlane);
  if (SUCCEEDED(Result))
    Result = Frame.submit();
  if (FAILED(Result))
    return Result;
  HRESULT Status = compareColor(Name, Target, WantColor);
  if (FAILED(compareDepth(Name, DepthPlane, Kind, WantDepth)))
    Status = E_FAIL;
  if (Stencil && FAILED(compareStencil(Name, StencilPlane, WantStencil)))
    Status = E_FAIL;
  if (ReadDepth &&
      FAILED(compareColor(
          Name + " depth SRV", Sampled,
          [&](UINT X, UINT Y) {
            return Color{
                float(decodeDepth(Kind, encodeDepth(Kind, WantDepth(X, Y)))), 0,
                0, 1};
          },
          1e-6f)))
    Status = E_FAIL;
  if (ReadStencil &&
      FAILED(compareColor(Name + " stencil SRV", SampledStencil,
                          [&](UINT X, UINT Y) {
                            return Color{float(WantStencil(X, Y)), 0, 0, 1};
                          })))
    Status = E_FAIL;
  return pass(Name, Status);
}

// Every comparison function against a stored 0.5, with rectangles at 0.25,
// 0.5 and 0.75, plus a disabled write mask and a disabled depth test.
HRESULT comparisonCases(Context &Ctx) {
  struct Case {
    const char *Name;
    D3D12_COMPARISON_FUNC Func;
    bool Write;
    bool Enable;
  } Cases[] = {
      {"never", D3D12_COMPARISON_FUNC_NEVER, true, true},
      {"less", D3D12_COMPARISON_FUNC_LESS, true, true},
      {"equal", D3D12_COMPARISON_FUNC_EQUAL, true, true},
      {"less-equal", D3D12_COMPARISON_FUNC_LESS_EQUAL, true, true},
      {"greater", D3D12_COMPARISON_FUNC_GREATER, true, true},
      {"not-equal", D3D12_COMPARISON_FUNC_NOT_EQUAL, true, true},
      {"greater-equal", D3D12_COMPARISON_FUNC_GREATER_EQUAL, true, true},
      {"always", D3D12_COMPARISON_FUNC_ALWAYS, true, true},
      {"write-mask-zero", D3D12_COMPARISON_FUNC_LESS, false, true},
      {"test-disabled", D3D12_COMPARISON_FUNC_NEVER, true, false},
  };
  constexpr float Z[] = {0.25f, 0.5f, 0.75f};
  const Color Colors[] = {Red, Green, Blue};
  HRESULT Status = S_OK;
  for (const auto &C : Cases) {
    std::string Name = std::string("depth compare ") + C.Name;
    ComPtr<ID3D12PipelineState> Pipeline;
    PipelineShape Shape;
    Shape.Depth = depthState(C.Func, C.Write, C.Enable);
    HRESULT Result = createPipeline(Ctx, Shape, Pipeline);
    Frame Frame(Ctx);
    DepthResource DS;
    if (SUCCEEDED(Result))
      Result = Frame.begin(1, &DS);
    if (FAILED(Result))
      return Result;
    auto DSV = Frame.dsv(DXGI_FORMAT_D32_FLOAT);
    Frame.List->ClearDepthStencilView(DSV, D3D12_CLEAR_FLAG_DEPTH, 0.5f, 0, 0,
                                      nullptr);
    Frame.List->OMSetRenderTargets(1, &Frame.RTV[0], FALSE, &DSV);
    std::vector<Vertex> V;
    for (UINT I = 0; I < 3; ++I)
      rect(V, float(I * 8), 0, float(I * 8 + 8), 32, Z[I], Colors[I]);
    Result = Frame.draw(Pipeline.Get(), V);
    Frame.transition(Frame.Depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                     D3D12_RESOURCE_STATE_COPY_SOURCE);
    Plane Target, Depth;
    if (SUCCEEDED(Result))
      Result = Frame.readTarget(0, Target);
    if (SUCCEEDED(Result))
      Result = Frame.read(Frame.Depth.Get(), 0, Depth);
    if (SUCCEEDED(Result))
      Result = Frame.submit();
    if (FAILED(Result))
      return Result;
    auto Passes = [&](UINT I) {
      if (!C.Enable)
        return true;
      float S = 0.5f, D = Z[I];
      switch (C.Func) {
      case D3D12_COMPARISON_FUNC_NEVER:
        return false;
      case D3D12_COMPARISON_FUNC_LESS:
        return D < S;
      case D3D12_COMPARISON_FUNC_EQUAL:
        return D == S;
      case D3D12_COMPARISON_FUNC_LESS_EQUAL:
        return D <= S;
      case D3D12_COMPARISON_FUNC_GREATER:
        return D > S;
      case D3D12_COMPARISON_FUNC_NOT_EQUAL:
        return D != S;
      case D3D12_COMPARISON_FUNC_GREATER_EQUAL:
        return D >= S;
      default:
        return true;
      }
    };
    HRESULT CaseStatus = compareColor(Name, Target, [&](UINT X, UINT) {
      UINT I = X / 8;
      return I < 3 && Passes(I) ? Colors[I] : Black;
    });
    // A disabled depth test also disables depth writes.
    if (FAILED(compareDepth(Name, Depth, DepthKind::D32, [&](UINT X, UINT) {
          UINT I = X / 8;
          return I < 3 && C.Enable && C.Write && Passes(I) ? Z[I] : 0.5;
        })))
      CaseStatus = E_FAIL;
    if (FAILED(pass(Name, CaseStatus)))
      Status = E_FAIL;
  }
  return Status;
}

// Depth-only rendering (no render target, no pixel shader) into one mip and
// array slice of a mipmapped array, observing that other subresources keep
// their clears. An array DSV clears every slice it names.
HRESULT subresourceCase(Context &Ctx, DXGI_FORMAT Resource, DXGI_FORMAT View) {
  std::string Name = std::string("depth subresources ") + formatName(Resource);
  DepthKind Kind = depthKind(View);
  ComPtr<ID3D12PipelineState> Pipeline;
  PipelineShape Shape;
  Shape.PS = nullptr;
  Shape.Target = false;
  Shape.DSV = View;
  HRESULT Result = createPipeline(Ctx, Shape, Pipeline);
  Frame Frame(Ctx);
  DepthResource DS;
  DS.Format = Resource;
  DS.Mips = 3;
  DS.Array = 3;
  if (SUCCEEDED(Result))
    Result = Frame.begin(0, &DS);
  if (FAILED(Result))
    return Result;
  auto All0 = Frame.dsv(View, 0, 0, 3);
  auto Mip1Slice2 = Frame.dsv(View, 1, 2, 1);
  auto Mip0Slice1 = Frame.dsv(View, 0, 1, 1);
  auto Mip2 = Frame.dsv(View, 2, 0, 3);
  auto Flags = clearFlags(View);
  Frame.List->ClearDepthStencilView(All0, Flags, 0.5f, 3, 0, nullptr);
  Frame.List->ClearDepthStencilView(Mip2, Flags, 0.75f, 4, 0, nullptr);
  Frame.List->ClearDepthStencilView(Mip1Slice2, Flags, 1.0f, 5, 0, nullptr);
  Frame.List->OMSetRenderTargets(0, nullptr, FALSE, &Mip1Slice2);
  Frame.viewport(0, 0, 16, 16);
  std::vector<Vertex> Left;
  rect(Left, 0, 0, 16, 32, 0.25f, Black);
  Result = Frame.draw(Pipeline.Get(), Left);
  Frame.List->OMSetRenderTargets(0, nullptr, FALSE, &Mip0Slice1);
  Frame.viewport(0, 0, 32, 32);
  std::vector<Vertex> Top;
  rect(Top, 0, 0, 32, 16, 0.125f, Black);
  if (SUCCEEDED(Result))
    Result = Frame.draw(Pipeline.Get(), Top);
  Frame.transition(Frame.Depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
  struct Read {
    UINT Mip, Slice;
    DepthOracle Want;
    UINT Stencil;
  };
  std::vector<Read> Reads = {
      {0, 0, [](UINT, UINT) { return 0.5; }, 3},
      {0, 1, [](UINT, UINT Y) { return Y < 16 ? 0.125 : 0.5; }, 3},
      {0, 2, [](UINT, UINT) { return 0.5; }, 3},
      {1, 2, [](UINT X, UINT) { return X < 8 ? 0.25 : 1.0; }, 5},
      {2, 0, [](UINT, UINT) { return 0.75; }, 4},
      {2, 1, [](UINT, UINT) { return 0.75; }, 4},
      {2, 2, [](UINT, UINT) { return 0.75; }, 4},
  };
  std::vector<Plane> Depths(Reads.size()), Stencils(Reads.size());
  for (size_t I = 0; I < Reads.size() && SUCCEEDED(Result); ++I) {
    Result = Frame.read(Frame.Depth.Get(),
                        Frame.subresource(Reads[I].Mip, Reads[I].Slice, 0),
                        Depths[I]);
    if (SUCCEEDED(Result) && hasStencil(View))
      Result = Frame.read(Frame.Depth.Get(),
                          Frame.subresource(Reads[I].Mip, Reads[I].Slice, 1),
                          Stencils[I]);
  }
  if (SUCCEEDED(Result))
    Result = Frame.submit();
  if (FAILED(Result))
    return Result;
  HRESULT Status = S_OK;
  for (size_t I = 0; I < Reads.size(); ++I) {
    std::string Sub = Name + " mip " + std::to_string(Reads[I].Mip) +
                      " slice " + std::to_string(Reads[I].Slice);
    if (Depths[I].Width != (Size >> Reads[I].Mip)) {
      std::fprintf(stderr, "%s: readback width %u\n", Sub.c_str(),
                   Depths[I].Width);
      Status = E_FAIL;
      continue;
    }
    if (FAILED(compareDepth(Sub, Depths[I], Kind, Reads[I].Want)))
      Status = E_FAIL;
    UINT Want = Reads[I].Stencil;
    if (hasStencil(View) &&
        FAILED(
            compareStencil(Sub, Stencils[I], [&](UINT, UINT) { return Want; })))
      Status = E_FAIL;
  }
  return pass(Name, Status);
}

// ClearDepthStencilView with depth-only, stencil-only and combined flags,
// several rectangles and one rectangle partly outside the view.
HRESULT clearCase(Context &Ctx, DXGI_FORMAT Format) {
  std::string Name = std::string("depth clear ") + formatName(Format);
  DepthKind Kind = depthKind(Format);
  Frame Frame(Ctx);
  DepthResource DS;
  DS.Format = Format;
  HRESULT Result = Frame.begin(0, &DS);
  if (FAILED(Result))
    return Result;
  auto DSV = Frame.dsv(Format);
  const D3D12_RECT DepthRects[] = {{0, 0, 16, 16}, {16, 16, 32, 32}};
  const D3D12_RECT StencilRect{8, 0, 24, 32};
  const D3D12_RECT BothRects[] = {{0, 24, 8, 32}, {28, 28, 40, 40}};
  Frame.List->ClearDepthStencilView(DSV, clearFlags(Format), 1.0f, 0, 0,
                                    nullptr);
  Frame.List->ClearDepthStencilView(DSV, D3D12_CLEAR_FLAG_DEPTH, 0.25f, 0xff, 2,
                                    DepthRects);
  Frame.List->ClearDepthStencilView(DSV, D3D12_CLEAR_FLAG_STENCIL, 0.0f, 7, 1,
                                    &StencilRect);
  Frame.List->ClearDepthStencilView(DSV, clearFlags(Format), 0.75f, 200, 2,
                                    BothRects);
  Frame.transition(Frame.Depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
  Plane Depth, Stencil;
  Result = Frame.read(Frame.Depth.Get(), 0, Depth);
  if (SUCCEEDED(Result) && hasStencil(Format))
    Result = Frame.read(Frame.Depth.Get(), 1, Stencil);
  if (SUCCEEDED(Result))
    Result = Frame.submit();
  if (FAILED(Result))
    return Result;
  auto InBoth = [&](UINT X, UINT Y) {
    return inside(X, Y, 0, 24, 8, 32) || inside(X, Y, 28, 28, 40, 40);
  };
  HRESULT Status = compareDepth(Name, Depth, Kind, [&](UINT X, UINT Y) {
    if (InBoth(X, Y))
      return 0.75;
    if (inside(X, Y, 0, 0, 16, 16) || inside(X, Y, 16, 16, 32, 32))
      return 0.25;
    return 1.0;
  });
  if (hasStencil(Format) &&
      FAILED(compareStencil(Name, Stencil, [&](UINT X, UINT Y) {
        if (InBoth(X, Y))
          return 200u;
        return inside(X, Y, 8, 0, 24, 32) ? 7u : 0u;
      })))
    Status = E_FAIL;
  return pass(Name, Status);
}

// A read-only DSV tests depth while a pixel shader samples the same resource
// in DEPTH_READ | PIXEL_SHADER_RESOURCE.
HRESULT readOnlyCase(Context &Ctx, DXGI_FORMAT Resource, DXGI_FORMAT View,
                     DXGI_FORMAT SRV) {
  std::string Name = std::string("depth read-only ") + formatName(Resource);
  DepthKind Kind = depthKind(View);
  ComPtr<ID3D12PipelineState> Write, Read;
  PipelineShape Shape;
  Shape.DSV = View;
  HRESULT Result = createPipeline(Ctx, Shape, Write);
  Shape.PS = L"ReadOnlyPS";
  Shape.Root = Ctx.SRVRoot.Get();
  Shape.Depth = depthState(D3D12_COMPARISON_FUNC_LESS, false);
  if (hasStencil(View)) {
    // The stencil test reads the read-only stencil plane too.
    Shape.Depth.StencilEnable = TRUE;
    Shape.Depth.FrontFace.StencilFunc = D3D12_COMPARISON_FUNC_EQUAL;
    Shape.Depth.BackFace.StencilFunc = D3D12_COMPARISON_FUNC_EQUAL;
  }
  if (SUCCEEDED(Result))
    Result = createPipeline(Ctx, Shape, Read);
  Frame Frame(Ctx);
  DepthResource DS;
  DS.Format = Resource;
  if (SUCCEEDED(Result))
    Result = Frame.begin(2, &DS);
  if (FAILED(Result))
    return Result;
  auto DSV = Frame.dsv(View);
  D3D12_DSV_FLAGS Flags = D3D12_DSV_FLAG_READ_ONLY_DEPTH;
  if (hasStencil(View))
    Flags |= D3D12_DSV_FLAG_READ_ONLY_STENCIL;
  auto ReadOnly = Frame.dsv(View, 0, 0, 1, Flags);
  Frame.List->ClearDepthStencilView(DSV, clearFlags(View), 1.0f, 0, 0, nullptr);
  D3D12_RECT Bottom{0, 24, 32, 32};
  if (hasStencil(View))
    Frame.List->ClearDepthStencilView(DSV, D3D12_CLEAR_FLAG_STENCIL, 0, 9, 1,
                                      &Bottom);
  Frame.List->OMSetRenderTargets(1, &Frame.RTV[0], FALSE, &DSV);
  std::vector<Vertex> Left;
  rect(Left, 0, 0, 16, 32, 0.25f, Green);
  Result = Frame.draw(Write.Get(), Left);
  Frame.transition(Frame.Depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                   D3D12_RESOURCE_STATE_DEPTH_READ |
                       D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  Frame.List->OMSetRenderTargets(1, &Frame.RTV[1], FALSE, &ReadOnly);
  Frame.bindSRV(SRV, 0);
  std::vector<Vertex> Full;
  rect(Full, 0, 0, 32, 32, 0.5f, Color{0, 0.5f, 0.25f, 1});
  if (SUCCEEDED(Result))
    Result = Frame.draw(Read.Get(), Full);
  Frame.transition(Frame.Depth.Get(),
                   D3D12_RESOURCE_STATE_DEPTH_READ |
                       D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
  Plane Target, Depth;
  if (SUCCEEDED(Result))
    Result = Frame.readTarget(1, Target);
  if (SUCCEEDED(Result))
    Result = Frame.read(Frame.Depth.Get(), 0, Depth);
  if (SUCCEEDED(Result))
    Result = Frame.submit();
  if (FAILED(Result))
    return Result;
  // Stencil ref 0 passes EQUAL only outside the bottom rows.
  HRESULT Status = compareColor(Name, Target, [&](UINT X, UINT Y) {
    bool StencilPass = !hasStencil(View) || Y < 24;
    return X >= 16 && StencilPass ? Color{1, 0.5f, 0.25f, 1} : Black;
  });
  if (FAILED(compareDepth(Name, Depth, Kind, [](UINT X, UINT) {
        return X < 16 ? double(0.25f) : 1.0;
      })))
    Status = E_FAIL;
  return pass(Name, Status);
}

// UNORM quantization of rasterized and cleared depth: 64 one-pixel-wide
// columns whose exact products with 2^n - 1 have fractions in steps of 1/32,
// including exact ties.
HRESULT quantizationCase(Context &Ctx, DXGI_FORMAT Format, bool Clear) {
  std::string Name = std::string("depth quantization ") +
                     (Clear ? "clear " : "draw ") + formatName(Format);
  DepthKind Kind = depthKind(Format);
  double Scale = Kind == DepthKind::D16 ? 65535.0 : 16777215.0;
  ComPtr<ID3D12PipelineState> Pipeline;
  PipelineShape Shape;
  Shape.PS = nullptr;
  Shape.Target = false;
  Shape.DSV = Format;
  Shape.Depth = depthState(D3D12_COMPARISON_FUNC_ALWAYS);
  HRESULT Result = createPipeline(Ctx, Shape, Pipeline);
  Frame Frame(Ctx);
  DepthResource DS;
  DS.Format = Format;
  if (SUCCEEDED(Result))
    Result = Frame.begin(0, &DS);
  if (FAILED(Result))
    return Result;
  auto DSV = Frame.dsv(Format);
  Frame.List->ClearDepthStencilView(DSV, clearFlags(Format), 1.0f, 0, 0,
                                    nullptr);
  Frame.List->OMSetRenderTargets(0, nullptr, FALSE, &DSV);
  std::vector<Vertex> V;
  float Zs[2][Size];
  for (UINT Row = 0; Row < 2; ++Row)
    for (UINT X = 0; X < Size; ++X) {
      double Base = (Row ? Scale * 0.6 : 1000.0) + (Row * Size + X) * 37.0;
      float Z = Zs[Row][X] = float((Base + X / 32.0) / Scale);
      D3D12_RECT R{LONG(X), LONG(Row * 16), LONG(X + 1), LONG(Row * 16 + 16)};
      if (Clear)
        Frame.List->ClearDepthStencilView(DSV, D3D12_CLEAR_FLAG_DEPTH, Z, 0, 1,
                                          &R);
      else
        rect(V, float(R.left), float(R.top), float(R.right), float(R.bottom), Z,
             Black);
    }
  if (!Clear)
    Result = Frame.draw(Pipeline.Get(), V);
  Frame.transition(Frame.Depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
  Plane Depth;
  if (SUCCEEDED(Result))
    Result = Frame.read(Frame.Depth.Get(), 0, Depth);
  if (SUCCEEDED(Result))
    Result = Frame.submit();
  if (FAILED(Result))
    return Result;
  return pass(Name, compareDepth(Name, Depth, Kind, [&](UINT X, UINT Y) {
                return double(Zs[Y / 16][X]);
              }));
}
HRESULT exerciseDepth(Context &Ctx) {

  HRESULT Status = S_OK;
  for (const auto &F : FormatCases)
    if (FAILED(formatCase(Ctx, F)))
      Status = E_FAIL;
  for (DXGI_FORMAT Format :
       {DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_D24_UNORM_S8_UINT})
    for (bool Clear : {false, true})
      if (FAILED(quantizationCase(Ctx, Format, Clear)))
        Status = E_FAIL;
  if (FAILED(comparisonCases(Ctx)))
    Status = E_FAIL;
  if (FAILED(
          subresourceCase(Ctx, DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_D32_FLOAT)) ||
      FAILED(subresourceCase(Ctx, DXGI_FORMAT_R24G8_TYPELESS,
                             DXGI_FORMAT_D24_UNORM_S8_UINT)) ||
      FAILED(
          subresourceCase(Ctx, DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_D16_UNORM)))
    Status = E_FAIL;
  for (DXGI_FORMAT Format :
       {DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_D24_UNORM_S8_UINT,
        DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_D32_FLOAT_S8X24_UINT})
    if (FAILED(clearCase(Ctx, Format)))
      Status = E_FAIL;
  if (FAILED(readOnlyCase(Ctx, DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_D32_FLOAT,
                          DXGI_FORMAT_R32_FLOAT)) ||
      FAILED(readOnlyCase(Ctx, DXGI_FORMAT_R24G8_TYPELESS,
                          DXGI_FORMAT_D24_UNORM_S8_UINT,
                          DXGI_FORMAT_R24_UNORM_X8_TYPELESS)))
    Status = E_FAIL;
  return Status;
}

//===----------------------------------------------------------------------===//
// Stencil: operations, comparisons, masks, faces and the reference value.
//===----------------------------------------------------------------------===//

constexpr D3D12_STENCIL_OP StencilOps[] = {
    D3D12_STENCIL_OP_KEEP,     D3D12_STENCIL_OP_ZERO,
    D3D12_STENCIL_OP_REPLACE,  D3D12_STENCIL_OP_INCR_SAT,
    D3D12_STENCIL_OP_DECR_SAT, D3D12_STENCIL_OP_INVERT,
    D3D12_STENCIL_OP_INCR,     D3D12_STENCIL_OP_DECR};

UINT applyOp(D3D12_STENCIL_OP Op, UINT Value, UINT Ref, UINT WriteMask) {
  UINT New = Value;
  switch (Op) {
  case D3D12_STENCIL_OP_KEEP:
    break;
  case D3D12_STENCIL_OP_ZERO:
    New = 0;
    break;
  case D3D12_STENCIL_OP_REPLACE:
    New = Ref;
    break;
  case D3D12_STENCIL_OP_INCR_SAT:
    New = std::min(Value + 1, 255u);
    break;
  case D3D12_STENCIL_OP_DECR_SAT:
    New = Value ? Value - 1 : 0;
    break;
  case D3D12_STENCIL_OP_INVERT:
    New = ~Value;
    break;
  case D3D12_STENCIL_OP_INCR:
    New = Value + 1;
    break;
  case D3D12_STENCIL_OP_DECR:
    New = Value - 1;
    break;
  }
  return ((New & WriteMask) | (Value & ~WriteMask)) & 0xff;
}

bool compareFunc(D3D12_COMPARISON_FUNC Func, UINT A, UINT B) {
  switch (Func) {
  case D3D12_COMPARISON_FUNC_NEVER:
    return false;
  case D3D12_COMPARISON_FUNC_LESS:
    return A < B;
  case D3D12_COMPARISON_FUNC_EQUAL:
    return A == B;
  case D3D12_COMPARISON_FUNC_LESS_EQUAL:
    return A <= B;
  case D3D12_COMPARISON_FUNC_GREATER:
    return A > B;
  case D3D12_COMPARISON_FUNC_NOT_EQUAL:
    return A != B;
  case D3D12_COMPARISON_FUNC_GREATER_EQUAL:
    return A >= B;
  default:
    return true;
  }
}

D3D12_DEPTH_STENCIL_DESC
stencilState(D3D12_COMPARISON_FUNC Func, D3D12_STENCIL_OP Fail,
             D3D12_STENCIL_OP DepthFail, D3D12_STENCIL_OP Pass,
             D3D12_COMPARISON_FUNC DepthFunc, bool DepthEnable) {
  D3D12_DEPTH_STENCIL_DESC Desc = depthState(DepthFunc, false, DepthEnable);
  Desc.StencilEnable = TRUE;
  Desc.FrontFace = {Fail, DepthFail, Pass, Func};
  Desc.BackFace = Desc.FrontFace;
  return Desc;
}

// Rows start at 0x00, 0xFF, 0x5A and 0x81; eight 4-pixel columns each apply
// one stencil operation through the pass, stencil-fail or depth-fail slot.
HRESULT operationCase(Context &Ctx, DXGI_FORMAT Format, UINT Slot) {
  static const char *Slots[] = {"pass", "fail", "depth-fail"};
  std::string Name =
      std::string("stencil ops ") + Slots[Slot] + " " + formatName(Format);
  constexpr UINT Ref = 0x3C;
  constexpr UINT Rows[] = {0x00, 0xFF, 0x5A, 0x81};
  std::vector<ComPtr<ID3D12PipelineState>> Pipelines(std::size(StencilOps));
  HRESULT Result = S_OK;
  for (size_t I = 0; I < std::size(StencilOps) && SUCCEEDED(Result); ++I) {
    D3D12_STENCIL_OP Op = StencilOps[I], Keep = D3D12_STENCIL_OP_KEEP;
    PipelineShape Shape;
    Shape.DSV = Format;
    Shape.Depth = stencilState(
        Slot == 1 ? D3D12_COMPARISON_FUNC_NEVER : D3D12_COMPARISON_FUNC_ALWAYS,
        Slot == 1 ? Op : Keep, Slot == 2 ? Op : Keep, Slot == 0 ? Op : Keep,
        D3D12_COMPARISON_FUNC_NEVER, Slot == 2);
    Result = createPipeline(Ctx, Shape, Pipelines[I]);
  }
  Frame Frame(Ctx);
  DepthResource DS;
  DS.Format = Format;
  if (SUCCEEDED(Result))
    Result = Frame.begin(1, &DS);
  if (FAILED(Result))
    return Result;
  auto DSV = Frame.dsv(Format);
  for (UINT R = 0; R < 4; ++R) {
    D3D12_RECT Row{0, LONG(R * 8), LONG(Size), LONG(R * 8 + 8)};
    Frame.List->ClearDepthStencilView(
        DSV, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0.5f,
        UINT8(Rows[R]), 1, &Row);
  }
  Frame.List->OMSetRenderTargets(1, &Frame.RTV[0], FALSE, &DSV);
  Frame.List->OMSetStencilRef(Ref);
  for (size_t I = 0; I < std::size(StencilOps) && SUCCEEDED(Result); ++I) {
    std::vector<Vertex> V;
    rect(V, float(I * 4), 0, float(I * 4 + 4), 32, 0.25f, Green);
    Result = Frame.draw(Pipelines[I].Get(), V);
  }
  Frame.transition(Frame.Depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
  Plane Target, Stencil;
  if (SUCCEEDED(Result))
    Result = Frame.readTarget(0, Target);
  if (SUCCEEDED(Result))
    Result = Frame.read(Frame.Depth.Get(), 1, Stencil);
  if (SUCCEEDED(Result))
    Result = Frame.submit();
  if (FAILED(Result))
    return Result;
  HRESULT Status = compareColor(
      Name, Target, [&](UINT, UINT) { return Slot == 0 ? Green : Black; });
  if (FAILED(compareStencil(Name, Stencil, [&](UINT X, UINT Y) {
        return applyOp(StencilOps[X / 4], Rows[Y / 8], Ref, 0xff);
      })))
    Status = E_FAIL;
  return pass(Name, Status);
}

// Every stencil comparison against a stored 0x5A with references below,
// equal to and above it, and a read mask that makes 0x3A compare equal. The
// reference changes between draws through OMSetStencilRef.
HRESULT functionCase(Context &Ctx) {
  std::string Name = "stencil functions";
  constexpr D3D12_COMPARISON_FUNC Funcs[] = {
      D3D12_COMPARISON_FUNC_NEVER,         D3D12_COMPARISON_FUNC_LESS,
      D3D12_COMPARISON_FUNC_EQUAL,         D3D12_COMPARISON_FUNC_LESS_EQUAL,
      D3D12_COMPARISON_FUNC_GREATER,       D3D12_COMPARISON_FUNC_NOT_EQUAL,
      D3D12_COMPARISON_FUNC_GREATER_EQUAL, D3D12_COMPARISON_FUNC_ALWAYS};
  struct Row {
    UINT Ref, ReadMask;
  } Rows[] = {{0x3A, 0xff}, {0x5A, 0xff}, {0x7A, 0xff}, {0x3A, 0x0f}};
  constexpr UINT Stored = 0x5A;
  std::vector<ComPtr<ID3D12PipelineState>> Pipelines;
  HRESULT Result = S_OK;
  for (UINT Mask : {0xffu, 0x0fu})
    for (auto Func : Funcs) {
      PipelineShape Shape;
      Shape.DSV = DXGI_FORMAT_D24_UNORM_S8_UINT;
      Shape.Depth = stencilState(
          Func, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
          D3D12_STENCIL_OP_INCR_SAT, D3D12_COMPARISON_FUNC_ALWAYS, false);
      Shape.Depth.StencilReadMask = UINT8(Mask);
      Pipelines.emplace_back();
      if (SUCCEEDED(Result))
        Result = createPipeline(Ctx, Shape, Pipelines.back());
    }
  Frame Frame(Ctx);
  DepthResource DS;
  DS.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
  if (SUCCEEDED(Result))
    Result = Frame.begin(1, &DS);
  if (FAILED(Result))
    return Result;
  auto DSV = Frame.dsv(DS.Format);
  Frame.List->ClearDepthStencilView(
      DSV, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, Stored, 0,
      nullptr);
  Frame.List->OMSetRenderTargets(1, &Frame.RTV[0], FALSE, &DSV);
  for (UINT R = 0; R < 4 && SUCCEEDED(Result); ++R) {
    Frame.List->OMSetStencilRef(Rows[R].Ref);
    for (UINT F = 0; F < 8 && SUCCEEDED(Result); ++F) {
      std::vector<Vertex> V;
      rect(V, float(F * 4), float(R * 8), float(F * 4 + 4), float(R * 8 + 8),
           0.5f, Blue);
      Result = Frame.draw(
          Pipelines[(Rows[R].ReadMask == 0xff ? 0 : 8) + F].Get(), V);
    }
  }
  Frame.transition(Frame.Depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
  Plane Target, Stencil;
  if (SUCCEEDED(Result))
    Result = Frame.readTarget(0, Target);
  if (SUCCEEDED(Result))
    Result = Frame.read(Frame.Depth.Get(), 1, Stencil);
  if (SUCCEEDED(Result))
    Result = Frame.submit();
  if (FAILED(Result))
    return Result;
  // D3D compares (Ref & ReadMask) Func (Stored & ReadMask).
  auto Passes = [&](UINT X, UINT Y) {
    const Row &R = Rows[Y / 8];
    return compareFunc(Funcs[X / 4], R.Ref & R.ReadMask, Stored & R.ReadMask);
  };
  HRESULT Status = compareColor(Name, Target, [&](UINT X, UINT Y) {
    return Passes(X, Y) ? Blue : Black;
  });
  if (FAILED(compareStencil(Name, Stencil, [&](UINT X, UINT Y) {
        return Passes(X, Y) ? Stored + 1 : Stored;
      })))
    Status = E_FAIL;
  return pass(Name, Status);
}

// Write masks select the replaced bits; a disabled stencil test leaves the
// stored value alone even with stencil operations configured.
HRESULT maskCase(Context &Ctx) {
  std::string Name = "stencil write masks";
  struct Case {
    D3D12_STENCIL_OP Op;
    UINT WriteMask;
    bool Enable;
  } Cases[] = {{D3D12_STENCIL_OP_REPLACE, 0x0f, true},
               {D3D12_STENCIL_OP_INVERT, 0xf0, true},
               {D3D12_STENCIL_OP_INCR, 0x00, true},
               {D3D12_STENCIL_OP_ZERO, 0xff, false}};
  constexpr UINT Stored = 0x5A, Ref = 0xA5;
  std::vector<ComPtr<ID3D12PipelineState>> Pipelines(std::size(Cases));
  HRESULT Result = S_OK;
  for (size_t I = 0; I < std::size(Cases) && SUCCEEDED(Result); ++I) {
    PipelineShape Shape;
    Shape.DSV = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    Shape.Depth =
        stencilState(D3D12_COMPARISON_FUNC_ALWAYS, D3D12_STENCIL_OP_KEEP,
                     D3D12_STENCIL_OP_KEEP, Cases[I].Op,
                     D3D12_COMPARISON_FUNC_ALWAYS, false);
    Shape.Depth.StencilEnable = Cases[I].Enable;
    Shape.Depth.StencilWriteMask = UINT8(Cases[I].WriteMask);
    Result = createPipeline(Ctx, Shape, Pipelines[I]);
  }
  Frame Frame(Ctx);
  DepthResource DS;
  DS.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
  if (SUCCEEDED(Result))
    Result = Frame.begin(1, &DS);
  if (FAILED(Result))
    return Result;
  auto DSV = Frame.dsv(DS.Format);
  Frame.List->ClearDepthStencilView(
      DSV, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, Stored, 0,
      nullptr);
  Frame.List->OMSetRenderTargets(1, &Frame.RTV[0], FALSE, &DSV);
  Frame.List->OMSetStencilRef(Ref);
  for (size_t I = 0; I < std::size(Cases) && SUCCEEDED(Result); ++I) {
    std::vector<Vertex> V;
    rect(V, float(I * 8), 0, float(I * 8 + 8), 32, 0.5f, Green);
    Result = Frame.draw(Pipelines[I].Get(), V);
  }
  Frame.transition(Frame.Depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
  Plane Stencil;
  if (SUCCEEDED(Result))
    Result = Frame.read(Frame.Depth.Get(), 1, Stencil);
  if (SUCCEEDED(Result))
    Result = Frame.submit();
  if (FAILED(Result))
    return Result;
  return pass(Name, compareStencil(Name, Stencil, [&](UINT X, UINT) {
                const Case &C = Cases[X / 8];
                return C.Enable ? applyOp(C.Op, Stored, Ref, C.WriteMask)
                                : Stored;
              }));
}

// Front and back faces use their own stencil state with culling disabled,
// for both front-face windings.
HRESULT faceCase(Context &Ctx, bool CounterClockwise) {
  std::string Name = std::string("stencil faces ") +
                     (CounterClockwise ? "counter-clockwise" : "clockwise");
  ComPtr<ID3D12PipelineState> Pipeline;
  PipelineShape Shape;
  Shape.DSV = DXGI_FORMAT_D24_UNORM_S8_UINT;
  Shape.Raster.FrontCounterClockwise = CounterClockwise;
  Shape.Depth = depthState(D3D12_COMPARISON_FUNC_ALWAYS, false, false);
  Shape.Depth.StencilEnable = TRUE;
  Shape.Depth.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                           D3D12_STENCIL_OP_INCR_SAT,
                           D3D12_COMPARISON_FUNC_ALWAYS};
  // The back face fails where the stored value is below 0x20.
  Shape.Depth.BackFace = {D3D12_STENCIL_OP_INVERT, D3D12_STENCIL_OP_KEEP,
                          D3D12_STENCIL_OP_DECR_SAT,
                          D3D12_COMPARISON_FUNC_LESS_EQUAL};
  HRESULT Result = createPipeline(Ctx, Shape, Pipeline);
  Frame Frame(Ctx);
  DepthResource DS;
  DS.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
  if (SUCCEEDED(Result))
    Result = Frame.begin(1, &DS);
  if (FAILED(Result))
    return Result;
  auto DSV = Frame.dsv(DS.Format);
  Frame.List->ClearDepthStencilView(
      DSV, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0x10, 0,
      nullptr);
  D3D12_RECT Bottom{0, 16, 32, 32};
  Frame.List->ClearDepthStencilView(DSV, D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0x30,
                                    1, &Bottom);
  Frame.List->OMSetRenderTargets(1, &Frame.RTV[0], FALSE, &DSV);
  Frame.List->OMSetStencilRef(0x20);
  // Left: clockwise on screen; right: counter-clockwise.
  std::vector<Vertex> V;
  rect(V, 0, 0, 16, 32, 0.5f, Red);
  rect(V, 16, 0, 32, 32, 0.5f, Green, true);
  Result = Frame.draw(Pipeline.Get(), V);
  Frame.transition(Frame.Depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
  Plane Target, Stencil;
  if (SUCCEEDED(Result))
    Result = Frame.readTarget(0, Target);
  if (SUCCEEDED(Result))
    Result = Frame.read(Frame.Depth.Get(), 1, Stencil);
  if (SUCCEEDED(Result))
    Result = Frame.submit();
  if (FAILED(Result))
    return Result;
  auto Front = [&](UINT X) { return (X < 16) != CounterClockwise; };
  auto Stored = [](UINT Y) { return Y < 16 ? 0x10u : 0x30u; };
  auto BackPasses = [&](UINT Y) { return 0x20u <= Stored(Y); };
  HRESULT Status = compareColor(Name, Target, [&](UINT X, UINT Y) {
    if (!Front(X) && !BackPasses(Y))
      return Black;
    return X < 16 ? Red : Green;
  });
  if (FAILED(compareStencil(Name, Stencil, [&](UINT X, UINT Y) {
        if (Front(X))
          return std::min(Stored(Y) + 1, 255u);
        return BackPasses(Y) ? Stored(Y) - 1 : ~Stored(Y) & 0xff;
      })))
    Status = E_FAIL;
  return pass(Name, Status);
}

HRESULT exerciseStencil(Context &Ctx) {
  HRESULT Status = S_OK;
  for (DXGI_FORMAT Format :
       {DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_D32_FLOAT_S8X24_UINT})
    for (UINT Slot = 0; Slot < 3; ++Slot)
      if (FAILED(operationCase(Ctx, Format, Slot)))
        Status = E_FAIL;
  if (FAILED(functionCase(Ctx)))
    Status = E_FAIL;
  if (FAILED(maskCase(Ctx)))
    Status = E_FAIL;
  for (bool CounterClockwise : {false, true})
    if (FAILED(faceCase(Ctx, CounterClockwise)))
      Status = E_FAIL;
  return Status;
}

//===----------------------------------------------------------------------===//
// Depth bias, depth clip and depth clamp.
//===----------------------------------------------------------------------===//

// Depth bias units: stock WARP scales DepthBias by 2^-n for n-bit UNORM
// formats (the D3D11.3 functional spec says 1/(2^n - 1)) and, for D32, by
// 2^(exponent(max z) - 23) as the spec says.
double biasUnit(DepthKind Kind, double MaxZ) {
  switch (Kind) {
  case DepthKind::D16:
    return std::ldexp(1.0, -16);
  case DepthKind::D24:
    return std::ldexp(1.0, -24);
  case DepthKind::D32: {
    int Exponent;
    std::frexp(float(MaxZ), &Exponent);
    return std::ldexp(1.0, Exponent - 1 - 23);
  }
  }
  return 0;
}

HRESULT biasCase(Context &Ctx, DXGI_FORMAT Format) {
  DepthKind Kind = depthKind(Format);
  struct Case {
    const char *Name;
    INT Bias;
    float Clamp;
    float Slope;
    float ZL, ZR;
  } Cases[] = {
      {"constant", 1000, 0.0f, 0.0f, 0.5f, 0.5f},
      {"negative", -1000, 0.0f, 0.0f, 0.5f, 0.5f},
      {"slope", 0, 0.0f, 2.0f, 0.25f, 0.75f},
      {"clamp", 100000, 0.001f, 0.0f, 0.5f, 0.5f},
      {"negative clamp", -100000, -0.001f, 0.0f, 0.5f, 0.5f},
  };
  HRESULT Status = S_OK;
  for (const auto &C : Cases) {
    std::string Name =
        std::string("depth bias ") + C.Name + " " + formatName(Format);
    ComPtr<ID3D12PipelineState> Pipeline;
    PipelineShape Shape;
    Shape.PS = nullptr;
    Shape.Target = false;
    Shape.DSV = Format;
    Shape.Depth = depthState(D3D12_COMPARISON_FUNC_ALWAYS);
    Shape.Raster.DepthBias = C.Bias;
    Shape.Raster.DepthBiasClamp = C.Clamp;
    Shape.Raster.SlopeScaledDepthBias = C.Slope;
    HRESULT Result = createPipeline(Ctx, Shape, Pipeline);
    Frame Frame(Ctx);
    DepthResource DS;
    DS.Format = Format;
    if (SUCCEEDED(Result))
      Result = Frame.begin(0, &DS);
    if (FAILED(Result))
      return Result;
    auto DSV = Frame.dsv(Format);
    Frame.List->ClearDepthStencilView(DSV, clearFlags(Format), 1.0f, 0, 0,
                                      nullptr);
    Frame.List->OMSetRenderTargets(0, nullptr, FALSE, &DSV);
    std::vector<Vertex> V;
    rect(V, 0, 0, 32, 32, C.ZL, C.ZR, Black);
    Result = Frame.draw(Pipeline.Get(), V);
    Frame.transition(Frame.Depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                     D3D12_RESOURCE_STATE_COPY_SOURCE);
    Plane Depth;
    if (SUCCEEDED(Result))
      Result = Frame.read(Frame.Depth.Get(), 0, Depth);
    if (SUCCEEDED(Result))
      Result = Frame.submit();
    if (FAILED(Result))
      return Result;
    // Each triangle of the sloped rectangle has the same slope; the maximum
    // depth decides the D32 unit for the constant term only.
    double Slope = std::fabs(double(C.ZR) - C.ZL) / Size;
    double Bias =
        C.Bias * biasUnit(Kind, std::max(C.ZL, C.ZR)) + C.Slope * Slope;
    if (C.Clamp > 0)
      Bias = std::min<double>(Bias, C.Clamp);
    else if (C.Clamp < 0)
      Bias = std::max<double>(Bias, C.Clamp);
    // Interpolation rounding moves sloped UNORM results by one step at most.
    std::uint32_t Tolerance = C.ZL != C.ZR ? 1 : 0;
    HRESULT CaseStatus = compareDepth(
        Name, Depth, Kind,
        [&](UINT X, UINT) {
          double Z = C.ZL + (double(C.ZR) - C.ZL) * (X + 0.5) / Size;
          return double(float(float(Z) + float(Bias)));
        },
        Kind == DepthKind::D32 && C.ZL != C.ZR ? 2 : Tolerance);
    if (FAILED(pass(Name, CaseStatus)))
      Status = E_FAIL;
  }
  return Status;
}

// Depth clip and clamp against a [0.25, 0.75] viewport depth range. With
// clipping, rectangles outside clip-space [0, 1] vanish; without it they draw
// at the clamped viewport limits. Bias past the viewport range is clamped
// either way.
HRESULT clipCase(Context &Ctx, bool Clip) {
  std::string Name = std::string("depth ") + (Clip ? "clip" : "clamp");
  ComPtr<ID3D12PipelineState> Pipeline, Biased;
  PipelineShape Shape;
  Shape.DSV = DXGI_FORMAT_D32_FLOAT;
  Shape.Depth = depthState(D3D12_COMPARISON_FUNC_ALWAYS);
  Shape.Raster.DepthClipEnable = Clip;
  HRESULT Result = createPipeline(Ctx, Shape, Pipeline);
  Shape.Raster.DepthBias = 1000000;
  if (SUCCEEDED(Result))
    Result = createPipeline(Ctx, Shape, Biased);
  Frame Frame(Ctx);
  DepthResource DS;
  if (SUCCEEDED(Result))
    Result = Frame.begin(1, &DS);
  if (FAILED(Result))
    return Result;
  auto DSV = Frame.dsv(DXGI_FORMAT_D32_FLOAT);
  Frame.List->ClearDepthStencilView(DSV, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0,
                                    nullptr);
  Frame.List->OMSetRenderTargets(1, &Frame.RTV[0], FALSE, &DSV);
  Frame.viewport(0, 0, 32, 32, 0.25f, 0.75f);
  std::vector<Vertex> V;
  rect(V, 0, 0, 8, 32, 0.5f, Red);
  rect(V, 8, 0, 16, 32, 1.5f, Green);
  rect(V, 16, 0, 24, 32, -0.5f, Blue);
  Result = Frame.draw(Pipeline.Get(), V);
  std::vector<Vertex> Far;
  rect(Far, 24, 0, 32, 32, 1.0f, Red);
  if (SUCCEEDED(Result))
    Result = Frame.draw(Biased.Get(), Far);
  Frame.transition(Frame.Depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
  Plane Target, Depth;
  if (SUCCEEDED(Result))
    Result = Frame.readTarget(0, Target);
  if (SUCCEEDED(Result))
    Result = Frame.read(Frame.Depth.Get(), 0, Depth);
  if (SUCCEEDED(Result))
    Result = Frame.submit();
  if (FAILED(Result))
    return Result;
  HRESULT Status = compareColor(Name, Target, [&](UINT X, UINT) {
    switch (X / 8) {
    case 0:
    case 3:
      return Red;
    case 1:
      return Clip ? Black : Green;
    default:
      return Clip ? Black : Blue;
    }
  });
  if (FAILED(compareDepth(Name, Depth, DepthKind::D32, [&](UINT X, UINT) {
        switch (X / 8) {
        case 0:
          return 0.5;
        case 1:
          return Clip ? 1.0 : 0.75;
        case 2:
          return Clip ? 1.0 : 0.25;
        default:
          return 0.75;
        }
      })))
    Status = E_FAIL;
  return pass(Name, Status);
}

HRESULT exerciseDepthBias(Context &Ctx) {
  HRESULT Status = S_OK;
  for (DXGI_FORMAT Format :
       {DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_D24_UNORM_S8_UINT,
        DXGI_FORMAT_D32_FLOAT})
    if (FAILED(biasCase(Ctx, Format)))
      Status = E_FAIL;
  for (bool Clip : {true, false})
    if (FAILED(clipCase(Ctx, Clip)))
      Status = E_FAIL;
  return Status;
}

//===----------------------------------------------------------------------===//
// Pixel-shader depth output and early depth testing.
//===----------------------------------------------------------------------===//

// SV_Depth, SV_DepthGreaterEqual and SV_DepthLessEqual replace the
// interpolated depth for the test and the write; the shader depth comes from
// the vertex color's alpha. A depth-only pixel shader runs with no render
// target.
HRESULT outputCase(Context &Ctx, const wchar_t *PS, bool Target, float Z,
                   float Written, const char *What) {
  std::string Name = std::string("depth output ") + What;
  ComPtr<ID3D12PipelineState> Pipeline;
  PipelineShape Shape;
  Shape.PS = PS;
  Shape.Target = Target;
  HRESULT Result = createPipeline(Ctx, Shape, Pipeline);
  Frame Frame(Ctx);
  DepthResource DS;
  if (SUCCEEDED(Result))
    Result = Frame.begin(1, &DS);
  if (FAILED(Result))
    return Result;
  auto DSV = Frame.dsv(DXGI_FORMAT_D32_FLOAT);
  Frame.List->ClearDepthStencilView(DSV, D3D12_CLEAR_FLAG_DEPTH, 0.5f, 0, 0,
                                    nullptr);
  Frame.List->OMSetRenderTargets(Target ? 1 : 0,
                                 Target ? &Frame.RTV[0] : nullptr, FALSE, &DSV);
  // The left half writes below the stored 0.5 and passes LESS; the right
  // half writes above it and fails.
  std::vector<Vertex> V;
  rect(V, 0, 0, 16, 32, Z, Color{1, 0, 0, Written});
  rect(V, 16, 0, 32, 32, Z, Color{0, 0, 1, Written + 0.5f});
  Result = Frame.draw(Pipeline.Get(), V);
  Frame.transition(Frame.Depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
  Plane Color0, Depth;
  if (SUCCEEDED(Result))
    Result = Frame.readTarget(0, Color0);
  if (SUCCEEDED(Result))
    Result = Frame.read(Frame.Depth.Get(), 0, Depth);
  if (SUCCEEDED(Result))
    Result = Frame.submit();
  if (FAILED(Result))
    return Result;
  HRESULT Status = compareColor(Name, Color0, [&](UINT X, UINT) {
    return Target && X < 16 ? Color{1, 0, 0, 1} : Black;
  });
  if (FAILED(compareDepth(Name, Depth, DepthKind::D32, [&](UINT X, UINT) {
        return X < 16 ? double(Written) : 0.5;
      })))
    Status = E_FAIL;
  return pass(Name, Status);
}

// Shader depth outside the viewport depth range is clamped to it.
HRESULT outputClampCase(Context &Ctx) {
  std::string Name = "depth output clamp";
  ComPtr<ID3D12PipelineState> Pipeline;
  PipelineShape Shape;
  Shape.PS = L"DepthPS";
  Shape.Depth = depthState(D3D12_COMPARISON_FUNC_ALWAYS);
  HRESULT Result = createPipeline(Ctx, Shape, Pipeline);
  Frame Frame(Ctx);
  DepthResource DS;
  if (SUCCEEDED(Result))
    Result = Frame.begin(1, &DS);
  if (FAILED(Result))
    return Result;
  auto DSV = Frame.dsv(DXGI_FORMAT_D32_FLOAT);
  Frame.List->ClearDepthStencilView(DSV, D3D12_CLEAR_FLAG_DEPTH, 0.5f, 0, 0,
                                    nullptr);
  Frame.List->OMSetRenderTargets(1, &Frame.RTV[0], FALSE, &DSV);
  std::vector<Vertex> Full, Narrow;
  rect(Full, 0, 0, 8, 32, 0.5f, Color{1, 0, 0, 1.5f});
  rect(Full, 8, 0, 16, 32, 0.5f, Color{1, 0, 0, -0.5f});
  rect(Narrow, 16, 0, 24, 32, 0.5f, Color{1, 0, 0, 0.9f});
  rect(Narrow, 24, 0, 32, 32, 0.5f, Color{1, 0, 0, 0.1f});
  Result = Frame.draw(Pipeline.Get(), Full);
  Frame.viewport(0, 0, 32, 32, 0.25f, 0.75f);
  if (SUCCEEDED(Result))
    Result = Frame.draw(Pipeline.Get(), Narrow);
  Frame.transition(Frame.Depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
  Plane Depth;
  if (SUCCEEDED(Result))
    Result = Frame.read(Frame.Depth.Get(), 0, Depth);
  if (SUCCEEDED(Result))
    Result = Frame.submit();
  if (FAILED(Result))
    return Result;
  return pass(Name, compareDepth(Name, Depth, DepthKind::D32, [](UINT X, UINT) {
                constexpr double Want[] = {1.0, 0.0, 0.75, 0.25};
                return Want[X / 8];
              }));
}

// Pixel-shader UAV writes happen for depth-failing pixels unless the shader
// forces early depth testing.
HRESULT uavCase(Context &Ctx, bool Early) {
  std::string Name =
      std::string("depth output ") + (Early ? "early" : "late") + " UAV";
  ComPtr<ID3D12PipelineState> Pipeline;
  PipelineShape Shape;
  Shape.PS = Early ? L"EarlyUAVPS" : L"LateUAVPS";
  Shape.Root = Ctx.UAVRoot.Get();
  HRESULT Result = createPipeline(Ctx, Shape, Pipeline);
  ComPtr<ID3D12Resource> Marks;
  if (SUCCEEDED(Result))
    Result =
        check("Create marks",
              createBuffer(Ctx.Device, D3D12_HEAP_TYPE_DEFAULT, Size * Size * 4,
                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS, Marks,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
  Frame Frame(Ctx);
  DepthResource DS;
  if (SUCCEEDED(Result))
    Result = Frame.begin(1, &DS);
  ComPtr<ID3D12Resource> Readback;
  if (SUCCEEDED(Result))
    Result = check("Create marks readback",
                   createBuffer(Ctx.Device, D3D12_HEAP_TYPE_READBACK,
                                Size * Size * 4, D3D12_RESOURCE_STATE_COPY_DEST,
                                Readback));
  if (FAILED(Result))
    return Result;
  auto DSV = Frame.dsv(DXGI_FORMAT_D32_FLOAT);
  Frame.List->ClearDepthStencilView(DSV, D3D12_CLEAR_FLAG_DEPTH, 0.5f, 0, 0,
                                    nullptr);
  Frame.List->OMSetRenderTargets(1, &Frame.RTV[0], FALSE, &DSV);
  Frame.List->SetGraphicsRootSignature(Ctx.UAVRoot.Get());
  Frame.List->SetGraphicsRootUnorderedAccessView(0,
                                                 Marks->GetGPUVirtualAddress());
  // Buffers start zeroed; the left half passes LESS and the right fails.
  std::vector<Vertex> V;
  rect(V, 0, 0, 16, 32, 0.25f, Green);
  rect(V, 16, 0, 32, 32, 0.75f, Green);
  Result = Frame.draw(Pipeline.Get(), V);
  D3D12_RESOURCE_BARRIER Barrier{};
  Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  Barrier.Transition = {Marks.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_COPY_SOURCE};
  Frame.List->ResourceBarrier(1, &Barrier);
  Frame.List->CopyBufferRegion(Readback.Get(), 0, Marks.Get(), 0,
                               Size * Size * 4);
  Plane Target;
  if (SUCCEEDED(Result))
    Result = Frame.readTarget(0, Target);
  if (SUCCEEDED(Result))
    Result = Frame.submit();
  std::uint32_t *Bytes = nullptr;
  D3D12_RANGE Range{0, Size * Size * 4};
  if (SUCCEEDED(Result))
    Result = check("Map marks",
                   Readback->Map(0, &Range, reinterpret_cast<void **>(&Bytes)));
  if (FAILED(Result))
    return Result;
  unsigned Mismatches = 0;
  for (UINT Y = 0; Y < Size; ++Y)
    for (UINT X = 0; X < Size; ++X) {
      std::uint32_t Want = X < 16 || !Early ? 1 : 0, Got = Bytes[Y * Size + X];
      if (Want != Got && ++Mismatches <= 8)
        std::fprintf(stderr, "%s mark (%u,%u): got %u expected %u\n",
                     Name.c_str(), X, Y, Got, Want);
    }
  D3D12_RANGE Written{0, 0};
  Readback->Unmap(0, &Written);
  HRESULT Status = Mismatches ? E_FAIL : S_OK;
  if (FAILED(compareColor(Name, Target,
                          [](UINT X, UINT) { return X < 16 ? Green : Black; })))
    Status = E_FAIL;
  return pass(Name, Status);
}

HRESULT exerciseDepthOutput(Context &Ctx) {
  HRESULT Status = S_OK;
  struct Case {
    const wchar_t *PS;
    bool Target;
    float Z, Written;
    const char *Name;
  } Cases[] = {
      {L"DepthPS", true, 0.9f, 0.25f, "SV_Depth"},
      {L"GreaterEqualPS", true, 0.125f, 0.375f, "SV_DepthGreaterEqual"},
      {L"LessEqualPS", true, 0.875f, 0.125f, "SV_DepthLessEqual"},
      {L"DepthOnlyPS", false, 0.9f, 0.3f, "depth-only"},
  };
  for (const auto &C : Cases)
    if (FAILED(outputCase(Ctx, C.PS, C.Target, C.Z, C.Written, C.Name)))
      Status = E_FAIL;
  if (FAILED(outputClampCase(Ctx)))
    Status = E_FAIL;
  for (bool Early : {false, true})
    if (FAILED(uavCase(Ctx, Early)))
      Status = E_FAIL;
  return Status;
}
} // namespace

bool isGraphicsDepthMode(const wchar_t *Mode) {
  for (const wchar_t *Known :
       {L"depth", L"stencil", L"depth-bias", L"depth-output"})
    if (std::wcscmp(Mode, Known) == 0)
      return true;
  return false;
}

// --[reference-]graphics-pipeline {depth|stencil|depth-bias|depth-output}
// PREFIX, where PREFIX-<Entry>.dxil holds each GraphicsDepth.hlsl entry.
HRESULT exerciseGraphicsDepth(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                              const wchar_t *Mode, const wchar_t *Prefix) {
  Context Ctx;
  Ctx.Device = Device;
  Ctx.Queue = Queue;
  Ctx.Prefix = Prefix;
  HRESULT Result = createRoots(Ctx);
  if (FAILED(Result))
    return Result;
  if (std::wcscmp(Mode, L"depth") == 0)
    return exerciseDepth(Ctx);
  if (std::wcscmp(Mode, L"stencil") == 0)
    return exerciseStencil(Ctx);
  if (std::wcscmp(Mode, L"depth-bias") == 0)
    return exerciseDepthBias(Ctx);
  if (std::wcscmp(Mode, L"depth-output") == 0)
    return exerciseDepthOutput(Ctx);
  return E_INVALIDARG;
}
