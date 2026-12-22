//===- WarpGraphicsPipelineProbe.cpp - Graphics pipeline probe cases ------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Public-API checks of primitive topologies, index-buffer strip cuts, vertex
// numbering, vertex-to-pixel stage linkage and graphics resource bindings,
// shared by the owned and stock WARP probes. Every expected image comes from an
// analytic model of D3D rasterization, so the same oracle runs against both
// drivers.
//
//===----------------------------------------------------------------------===//

#include <windows.h>

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

using Microsoft::WRL::ComPtr;

HRESULT exerciseGraphicsPipeline(ID3D12Device *Device, const wchar_t *Mode,
                                 const wchar_t *Prefix);
bool isGraphicsDepthMode(const wchar_t *Mode);
HRESULT exerciseGraphicsDepth(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                              const wchar_t *Mode, const wchar_t *Prefix);
bool isGraphicsBlendMode(const wchar_t *Mode);
HRESULT exerciseGraphicsBlend(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                              const wchar_t *Mode, const wchar_t *Prefix);
bool isGraphicsRasterMode(const wchar_t *Mode);
HRESULT exerciseGraphicsRaster(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                               const wchar_t *Mode, const wchar_t *Prefix);
bool isGraphicsMSAAMode(const wchar_t *Mode);
HRESULT exerciseGraphicsMSAA(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                             const wchar_t *Mode, const wchar_t *Prefix);
bool isGraphicsGeometryMode(const wchar_t *Mode);
HRESULT exerciseGraphicsGeometry(ID3D12Device *Device,
                                 ID3D12CommandQueue *Queue, const wchar_t *Mode,
                                 const wchar_t *Prefix);
bool isGraphicsTessellationMode(const wchar_t *Mode);
HRESULT exerciseGraphicsTessellation(ID3D12Device *Device,
                                     ID3D12CommandQueue *Queue,
                                     const wchar_t *Mode,
                                     const wchar_t *Prefix);
bool isGraphicsQueryMode(const wchar_t *Mode);
HRESULT exerciseGraphicsQuery(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                              const wchar_t *Mode, const wchar_t *Prefix);
bool isGraphicsIndirectMode(const wchar_t *Mode);
HRESULT exerciseGraphicsIndirect(ID3D12Device *Device,
                                 ID3D12CommandQueue *Queue, const wchar_t *Mode,
                                 const wchar_t *Prefix);
bool isGraphicsCacheMode(const wchar_t *Mode);
bool isGraphicsInputMode(const wchar_t *Mode);
HRESULT exerciseGraphicsInput(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                              const wchar_t *Mode, const wchar_t *Prefix);
HRESULT exerciseGraphicsCache(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                              const wchar_t *Mode, const wchar_t *Prefix);
bool isGraphicsCorpusMode(const wchar_t *Mode);
HRESULT exerciseGraphicsCorpus(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                               const wchar_t *Mode, const wchar_t *Prefix);
bool isGraphicsShaderModelMode(const wchar_t *Mode);
bool isGraphicsRasterFeaturesMode(const wchar_t *Mode);
bool isGraphicsTiledMode(const wchar_t *Mode);
bool isGraphicsMeshMode(const wchar_t *Mode);
bool isGraphicsBarrierMode(const wchar_t *Mode);
bool isGraphicsPresentMode(const wchar_t *Mode);
HRESULT exerciseGraphicsPresent(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                                const wchar_t *Mode, const wchar_t *Prefix);
HRESULT exerciseGraphicsBarrier(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                                const wchar_t *Mode, const wchar_t *Prefix);
bool isGraphicsFeedbackMode(const wchar_t *Mode);
HRESULT exerciseGraphicsFeedback(ID3D12Device *Device,
                                 ID3D12CommandQueue *Queue, const wchar_t *Mode,
                                 const wchar_t *Prefix);
HRESULT exerciseGraphicsMesh(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                             const wchar_t *Mode, const wchar_t *Prefix);
HRESULT exerciseGraphicsTiled(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                              const wchar_t *Mode, const wchar_t *Prefix);
HRESULT exerciseGraphicsRasterFeatures(ID3D12Device *Device,
                                       ID3D12CommandQueue *Queue,
                                       const wchar_t *Mode,
                                       const wchar_t *Prefix);
HRESULT exerciseGraphicsShaderModel(ID3D12Device *Device,
                                    ID3D12CommandQueue *Queue,
                                    const wchar_t *Mode, const wchar_t *Prefix);
bool isGraphicsSM66Mode(const wchar_t *Mode);
HRESULT exerciseGraphicsSM66(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                             const wchar_t *Mode, const wchar_t *Prefix);
bool isGraphicsSM67Mode(const wchar_t *Mode);
HRESULT exerciseGraphicsSM67(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                             const wchar_t *Mode, const wchar_t *Prefix);
bool isGraphicsRaytracingASMode(const wchar_t *Mode);
HRESULT exerciseGraphicsRaytracingAS(ID3D12Device *Device,
                                     ID3D12CommandQueue *Queue,
                                     const wchar_t *Mode,
                                     const wchar_t *Prefix);
bool isGraphicsSM68Mode(const wchar_t *Mode);
bool isGraphicsWorkGraphMode(const wchar_t *Mode);
HRESULT exerciseGraphicsWorkGraph(ID3D12Device *Device,
                                  ID3D12CommandQueue *Queue,
                                  const wchar_t *Mode, const wchar_t *Prefix);
HRESULT exerciseGraphicsSM68(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                             const wchar_t *Mode, const wchar_t *Prefix);
bool isGraphicsSM610Mode(const wchar_t *Mode);
HRESULT exerciseGraphicsSM610(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                              const wchar_t *Mode, const wchar_t *Prefix);

namespace {
constexpr UINT TargetSize = 32;
constexpr DXGI_FORMAT TargetFormat = DXGI_FORMAT_R32G32B32A32_FLOAT;

HRESULT check(const char *What, HRESULT Result) {
  if (FAILED(Result))
    std::fprintf(stderr, "%s failed: 0x%08lx\n", What,
                 static_cast<unsigned long>(Result));
  return Result;
}

using Color = std::array<float, 4>;

struct Image {
  std::vector<Color> Pixels{TargetSize * TargetSize};
  void set(LONG X, LONG Y, const Color &Value) {
    if (X >= 0 && Y >= 0 && X < LONG(TargetSize) && Y < LONG(TargetSize))
      Pixels[Y * TargetSize + X] = Value;
  }
};

struct Point {
  double X, Y;
};

double edge(const Point &A, const Point &B, double X, double Y) {
  return (B.X - A.X) * (Y - A.Y) - (B.Y - A.Y) * (X - A.X);
}

// D3D's top-left rule for a clockwise triangle in y-down target space.
bool isTopLeft(const Point &A, const Point &B) {
  return (A.Y == B.Y && B.X > A.X) || B.Y < A.Y;
}

// A solid triangle with culling disabled, in either winding.
void triangle(Image &Target, Point A, Point B, Point C, const Color &Value) {
  if (edge(A, B, C.X, C.Y) < 0)
    std::swap(B, C);
  for (LONG Y = 0; Y < LONG(TargetSize); ++Y)
    for (LONG X = 0; X < LONG(TargetSize); ++X) {
      double PX = X + 0.5, PY = Y + 0.5;
      auto Inside = [&](const Point &P, const Point &Q) {
        double E = edge(P, Q, PX, PY);
        return E > 0 || (E == 0 && isTopLeft(P, Q));
      };
      if (Inside(B, C) && Inside(C, A) && Inside(A, B))
        Target.set(X, Y, Value);
    }
}

// An aliased D3D line as stock WARP rasterizes it. Each endpoint belongs to
// the pixel whose center is at ceil(v) - 0.5. A start inside that pixel's
// diamond is moved just behind the center along the major axis and an end
// inside its diamond is moved just short of the center. A pixel is lit
// when the moved segment crosses the horizontal or vertical half-pixel
// span through its center inside the diamond (bottom corner inclusive,
// right corner inclusive for y-major lines).
void line(Image &Target, Point A, Point B, const Color &Value) {
  bool XMajor = std::fabs(B.X - A.X) >= std::fabs(B.Y - A.Y);
  auto Center = [](const Point &P) {
    return Point{std::ceil(P.X) - 0.5, std::ceil(P.Y) - 0.5};
  };
  auto InDiamond = [&](const Point &P, const Point &C) {
    double D = std::fabs(P.X - C.X) + std::fabs(P.Y - C.Y);
    bool Inclusive = P.Y > C.Y || (P.Y == C.Y && !XMajor && P.X > C.X);
    return Inclusive ? D <= 0.5 : D < 0.5;
  };
  Point CA = Center(A), CB = Center(B);
  bool AIn = InDiamond(A, CA), BIn = InDiamond(B, CB);
  if (AIn && BIn && CA.X == CB.X && CA.Y == CB.Y)
    return;
  const double Nudge = 1.0 / 256.0;
  // Moves P along the line so its major coordinate is Nudge before C in the
  // direction of travel.
  auto Move = [&](Point &P, const Point &C) {
    double DX = B.X - A.X, DY = B.Y - A.Y;
    if (XMajor) {
      double X = C.X - (DX > 0 ? Nudge : -Nudge);
      P = {X, P.Y + (X - P.X) * DY / DX};
    } else {
      double Y = C.Y - (DY > 0 ? Nudge : -Nudge);
      P = {P.X + (Y - P.Y) * DX / DY, Y};
    }
  };
  Point S = A, E = B;
  if (AIn)
    Move(S, CA);
  if (BIn)
    Move(E, CB);
  double DX = E.X - S.X, DY = E.Y - S.Y;
  for (LONG Y = 0; Y < LONG(TargetSize); ++Y)
    for (LONG X = 0; X < LONG(TargetSize); ++X) {
      double CX = X + 0.5, CY = Y + 0.5;
      bool Lit = false;
      if (DX != 0) {
        double T = (CX - S.X) / DX;
        double Off = S.Y + DY * T - CY;
        Lit |= T >= 0 && T <= 1 && Off > -0.5 && Off <= 0.5;
      }
      if (DY != 0) {
        double T = (CY - S.Y) / DY;
        double Off = S.X + DX * T - CX;
        Lit |=
            T >= 0 && T <= 1 && Off > -0.5 && (XMajor ? Off < 0.5 : Off <= 0.5);
      }
      if (Lit)
        Target.set(X, Y, Value);
    }
}

void point(Image &Target, Point P, const Color &Value) {
  Target.set(LONG(std::floor(P.X)), LONG(std::floor(P.Y)), Value);
}

HRESULT compare(const char *Name, const Image &Want, const Image &Got) {
  unsigned Mismatches = 0;
  for (UINT Y = 0; Y < TargetSize; ++Y)
    for (UINT X = 0; X < TargetSize; ++X) {
      const Color &W = Want.Pixels[Y * TargetSize + X];
      const Color &G = Got.Pixels[Y * TargetSize + X];
      bool Same = true;
      for (unsigned C = 0; C < 4; ++C)
        Same &= std::fabs(W[C] - G[C]) <= 1e-5f;
      if (Same)
        continue;
      if (++Mismatches <= 12)
        std::fprintf(stderr,
                     "%s pixel (%u,%u): got (%.4f %.4f %.4f %.4f) expected "
                     "(%.4f %.4f %.4f %.4f)\n",
                     Name, X, Y, G[0], G[1], G[2], G[3], W[0], W[1], W[2],
                     W[3]);
    }
  if (Mismatches) {
    std::fprintf(stderr, "%s: %u mismatched pixels\n", Name, Mismatches);
    return E_FAIL;
  }
  std::printf("Graphics %s PASS\n", Name);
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
  if (SUCCEEDED(Result) && WaitForSingleObject(Event, 60000) != WAIT_OBJECT_0)
    Result = E_FAIL;
  CloseHandle(Event);
  if (SUCCEEDED(Result) && Fence->GetCompletedValue() != 1)
    Result = E_FAIL;
  return check("Wait for graphics queue", Result);
}

HRESULT createBuffer(ID3D12Device *Device, D3D12_HEAP_TYPE Heap, UINT64 Size,
                     D3D12_RESOURCE_STATES State, ComPtr<ID3D12Resource> &Out,
                     D3D12_RESOURCE_FLAGS Flags = D3D12_RESOURCE_FLAG_NONE) {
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
  return Device->CreateCommittedResource(&Properties, D3D12_HEAP_FLAG_NONE,
                                         &Desc, State, nullptr,
                                         IID_PPV_ARGS(&Out));
}

struct Context {
  ID3D12Device *Device = nullptr;
  ComPtr<ID3D12CommandQueue> Queue;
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
};

struct PipelineShape {
  D3D12_SHADER_BYTECODE VS{}, PS{};
  const D3D12_INPUT_ELEMENT_DESC *Elements = nullptr;
  UINT ElementCount = 0;
  D3D12_PRIMITIVE_TOPOLOGY_TYPE Type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  D3D12_INDEX_BUFFER_STRIP_CUT_VALUE StripCut =
      D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
  ID3D12RootSignature *Root = nullptr;
};

HRESULT createPipeline(Context &Ctx, const PipelineShape &Shape,
                       ComPtr<ID3D12PipelineState> &Pipeline) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc{};
  Desc.pRootSignature = Shape.Root ? Shape.Root : Ctx.Root.Get();
  Desc.VS = Shape.VS;
  Desc.PS = Shape.PS;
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
  Desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
  Desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
  Desc.DepthStencilState.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
  Desc.DepthStencilState.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
  for (auto *Face :
       {&Desc.DepthStencilState.FrontFace, &Desc.DepthStencilState.BackFace}) {
    Face->StencilFailOp = D3D12_STENCIL_OP_KEEP;
    Face->StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
    Face->StencilPassOp = D3D12_STENCIL_OP_KEEP;
    Face->StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
  }
  Desc.InputLayout = {Shape.Elements, Shape.ElementCount};
  Desc.IBStripCutValue = Shape.StripCut;
  Desc.PrimitiveTopologyType = Shape.Type;
  Desc.NumRenderTargets = 1;
  Desc.RTVFormats[0] = TargetFormat;
  Desc.SampleDesc.Count = 1;
  return Ctx.Device->CreateGraphicsPipelineState(&Desc,
                                                 IID_PPV_ARGS(&Pipeline));
}

using Recorder =
    std::function<void(ID3D12GraphicsCommandList *, D3D12_GPU_VIRTUAL_ADDRESS)>;

// Renders one scene into a cleared 32x32 float target. The upload buffer
// holds \p Upload; \p Record issues the scene's draws.
HRESULT render(Context &Ctx, ID3D12PipelineState *Pipeline,
               const std::vector<unsigned char> &Upload, const Recorder &Record,
               Image &Out) {
  ID3D12Device *Device = Ctx.Device;
  ComPtr<ID3D12Resource> UploadBuffer, Target, Readback;
  HRESULT Result = S_OK;
  D3D12_GPU_VIRTUAL_ADDRESS Base = 0;
  if (!Upload.empty()) {
    Result =
        check("Create upload buffer",
              createBuffer(Device, D3D12_HEAP_TYPE_UPLOAD, Upload.size(),
                           D3D12_RESOURCE_STATE_GENERIC_READ, UploadBuffer));
    void *Mapped = nullptr;
    D3D12_RANGE Empty{0, 0};
    if (SUCCEEDED(Result))
      Result =
          check("Map upload buffer", UploadBuffer->Map(0, &Empty, &Mapped));
    if (FAILED(Result))
      return Result;
    std::memcpy(Mapped, Upload.data(), Upload.size());
    UploadBuffer->Unmap(0, nullptr);
    Base = UploadBuffer->GetGPUVirtualAddress();
  }
  D3D12_HEAP_PROPERTIES Default{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC TargetDesc{};
  TargetDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  TargetDesc.Width = TargetSize;
  TargetDesc.Height = TargetSize;
  TargetDesc.DepthOrArraySize = 1;
  TargetDesc.MipLevels = 1;
  TargetDesc.Format = TargetFormat;
  TargetDesc.SampleDesc.Count = 1;
  TargetDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  Result = check("Create render target",
                 Device->CreateCommittedResource(
                     &Default, D3D12_HEAP_FLAG_NONE, &TargetDesc,
                     D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                     IID_PPV_ARGS(&Target)));
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT Footprint{};
  UINT64 ReadbackSize = 0;
  if (SUCCEEDED(Result)) {
    Device->GetCopyableFootprints(&TargetDesc, 0, 1, 0, &Footprint, nullptr,
                                  nullptr, &ReadbackSize);
    Result = check("Create readback buffer",
                   createBuffer(Device, D3D12_HEAP_TYPE_READBACK, ReadbackSize,
                                D3D12_RESOURCE_STATE_COPY_DEST, Readback));
  }
  ComPtr<ID3D12DescriptorHeap> Heap;
  if (SUCCEEDED(Result)) {
    D3D12_DESCRIPTOR_HEAP_DESC HeapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    Result =
        check("Create RTV heap",
              Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&Heap)));
  }
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  if (SUCCEEDED(Result))
    Result =
        check("CreateCommandAllocator",
              Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                             IID_PPV_ARGS(&Allocator)));
  if (SUCCEEDED(Result))
    Result = check("CreateCommandList",
                   Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                             Allocator.Get(), Pipeline,
                                             IID_PPV_ARGS(&List)));
  if (FAILED(Result))
    return Result;
  D3D12_CPU_DESCRIPTOR_HANDLE RTV = Heap->GetCPUDescriptorHandleForHeapStart();
  Device->CreateRenderTargetView(Target.Get(), nullptr, RTV);
  const float Clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  D3D12_VIEWPORT Viewport{0.0f, 0.0f, float(TargetSize), float(TargetSize),
                          0.0f, 1.0f};
  D3D12_RECT Scissor{0, 0, LONG(TargetSize), LONG(TargetSize)};
  List->SetGraphicsRootSignature(Ctx.Root.Get());
  List->ClearRenderTargetView(RTV, Clear, 0, nullptr);
  List->OMSetRenderTargets(1, &RTV, FALSE, nullptr);
  List->RSSetViewports(1, &Viewport);
  List->RSSetScissorRects(1, &Scissor);
  Record(List.Get(), Base);
  D3D12_RESOURCE_BARRIER Barrier{};
  Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  Barrier.Transition.pResource = Target.Get();
  Barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  Barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
  Barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
  List->ResourceBarrier(1, &Barrier);
  D3D12_TEXTURE_COPY_LOCATION Dst{Readback.Get(),
                                  D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  Dst.PlacedFootprint = Footprint;
  D3D12_TEXTURE_COPY_LOCATION Src{Target.Get(),
                                  D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  Src.SubresourceIndex = 0;
  List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
  Result = check("Close graphics list", List->Close());
  if (FAILED(Result))
    return Result;
  ID3D12CommandList *Lists[] = {List.Get()};
  Ctx.Queue->ExecuteCommandLists(1, Lists);
  Result = waitForQueue(Device, Ctx.Queue.Get());
  if (SUCCEEDED(Result))
    Result = check("Device health", Device->GetDeviceRemovedReason());
  unsigned char *Pixels = nullptr;
  D3D12_RANGE ReadRange{0, SIZE_T(ReadbackSize)};
  if (SUCCEEDED(Result))
    Result =
        check("Map readback",
              Readback->Map(0, &ReadRange, reinterpret_cast<void **>(&Pixels)));
  if (FAILED(Result))
    return Result;
  for (UINT Y = 0; Y < TargetSize; ++Y)
    std::memcpy(&Out.Pixels[Y * TargetSize],
                Pixels + Footprint.Offset + Y * Footprint.Footprint.RowPitch,
                TargetSize * sizeof(Color));
  D3D12_RANGE Written{0, 0};
  Readback->Unmap(0, &Written);
  return S_OK;
}

HRESULT renderAndCompare(Context &Ctx, const char *Name,
                         ID3D12PipelineState *Pipeline,
                         const std::vector<unsigned char> &Upload,
                         const Recorder &Record, const Image &Expected) {
  Image Got;
  HRESULT Result = render(Ctx, Pipeline, Upload, Record, Got);
  if (FAILED(Result)) {
    std::fprintf(stderr, "%s: render failed\n", Name);
    return Result;
  }
  return compare(Name, Expected, Got);
}

//===----------------------------------------------------------------------===//
// Topologies, strip cuts and vertex numbering
//===----------------------------------------------------------------------===//

// Positions are target pixel coordinates; GraphicsTopologies.hlsl maps them
// to clip space for the full-target viewport.
struct Vertex {
  float X, Y;
  Color C;
};
static_assert(sizeof(Vertex) == 24);

constexpr UINT VertexTotal = 65536;
constexpr UINT64 VertexBytes = UINT64(VertexTotal) * sizeof(Vertex);
constexpr UINT64 InstanceOffset = VertexBytes;
constexpr UINT64 IndexOffset = VertexBytes + 256;
constexpr Color Red{1, 0, 0, 1}, Green{0, 1, 0, 1}, Blue{0, 0, 1, 1},
    Yellow{1, 1, 0, 1}, Cyan{0, 1, 1, 1}, Gray{0.5f, 0.5f, 0.5f, 1},
    Pale{0.25f, 0.75f, 0.25f, 1}, Orange{1, 0.5f, 0, 1}, Purple{0.5f, 0, 1, 1},
    Stray{1, 0, 1, 1};
// Adjacency vertices sit far outside the target, so any primitive that used
// one would cover a large visible area.
constexpr Point Far{1000.0, -1000.0};

struct TopologyScene {
  std::vector<Vertex> Vertices;
  std::vector<unsigned char> Indices;
  Image Expected;

  TopologyScene() : Vertices(VertexTotal) {
    // A stray reference to an unconfigured vertex draws a visible pixel.
    for (auto &V : Vertices)
      V = {0.5f, 31.5f, Stray};
    Vertices[0xffff] = {29.5f, 29.5f, Gray};
    Vertices[0xfffe] = {27.5f, 29.5f, Pale};
  }
  Point at(UINT I) const { return {Vertices[I].X, Vertices[I].Y}; }
  void put(UINT I, Point P, const Color &C) {
    Vertices[I] = {float(P.X), float(P.Y), C};
  }
  template <typename T> UINT indices(std::initializer_list<T> Values) {
    UINT Start = UINT(Indices.size() / sizeof(T));
    for (T Value : Values) {
      unsigned char Bytes[sizeof(T)];
      std::memcpy(Bytes, &Value, sizeof(T));
      Indices.insert(Indices.end(), Bytes, Bytes + sizeof(T));
    }
    return Start;
  }
  std::vector<unsigned char> upload(const std::vector<Point> &Instances = {}) {
    std::vector<unsigned char> Bytes(IndexOffset + Indices.size());
    std::memcpy(Bytes.data(), Vertices.data(), VertexBytes);
    for (size_t I = 0; I < Instances.size(); ++I) {
      float Offset[2] = {float(Instances[I].X), float(Instances[I].Y)};
      std::memcpy(Bytes.data() + InstanceOffset + I * sizeof(Offset), Offset,
                  sizeof(Offset));
    }
    std::memcpy(Bytes.data() + IndexOffset, Indices.data(), Indices.size());
    return Bytes;
  }
};

void bindVertices(ID3D12GraphicsCommandList *List,
                  D3D12_GPU_VIRTUAL_ADDRESS Base) {
  D3D12_VERTEX_BUFFER_VIEW Views[] = {
      {Base, UINT(VertexBytes), sizeof(Vertex)},
      {Base + InstanceOffset, 256, 2 * sizeof(float)}};
  List->IASetVertexBuffers(0, 2, Views);
}

void bindIndices(ID3D12GraphicsCommandList *List,
                 D3D12_GPU_VIRTUAL_ADDRESS Base, const TopologyScene &Scene,
                 DXGI_FORMAT Format) {
  D3D12_INDEX_BUFFER_VIEW View{Base + IndexOffset, UINT(Scene.Indices.size()),
                               Format};
  List->IASetIndexBuffer(&View);
}

struct TopologyPipelines {
  // [point, line, triangle][disabled, 0xFFFF, 0xFFFFFFFF]
  ComPtr<ID3D12PipelineState> Color[3][3];
  ComPtr<ID3D12PipelineState> Ids;
};

HRESULT createTopologyPipelines(Context &Ctx, TopologyPipelines &Out) {
  D3D12_SHADER_BYTECODE ColorVS{}, ColorPS{}, IdsVS{};
  HRESULT Result = Ctx.shader(L"ColorVS", ColorVS);
  if (SUCCEEDED(Result))
    Result = Ctx.shader(L"ColorPS", ColorPS);
  if (SUCCEEDED(Result))
    Result = Ctx.shader(L"IdsVS", IdsVS);
  if (FAILED(Result))
    return Result;
  static const D3D12_INPUT_ELEMENT_DESC ColorElements[] = {
      {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0,
       D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
      {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 8,
       D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
  static const D3D12_INPUT_ELEMENT_DESC IdsElements[] = {
      {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0,
       D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
      {"OFFSET", 0, DXGI_FORMAT_R32G32_FLOAT, 1, 0,
       D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1}};
  constexpr D3D12_PRIMITIVE_TOPOLOGY_TYPE Types[] = {
      D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT, D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE,
      D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE};
  constexpr D3D12_INDEX_BUFFER_STRIP_CUT_VALUE Cuts[] = {
      D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED,
      D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF,
      D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF};
  for (unsigned T = 0; T < 3; ++T)
    for (unsigned C = 0; C < 3; ++C) {
      PipelineShape Shape;
      Shape.VS = ColorVS;
      Shape.PS = ColorPS;
      Shape.Elements = ColorElements;
      Shape.ElementCount = 2;
      Shape.Type = Types[T];
      Shape.StripCut = Cuts[C];
      Result = check("CreateGraphicsPipelineState(topology)",
                     createPipeline(Ctx, Shape, Out.Color[T][C]));
      if (FAILED(Result))
        return Result;
    }
  PipelineShape Shape;
  Shape.VS = IdsVS;
  Shape.PS = ColorPS;
  Shape.Elements = IdsElements;
  Shape.ElementCount = 2;
  Shape.Type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
  return check("CreateGraphicsPipelineState(ids)",
               createPipeline(Ctx, Shape, Out.Ids));
}

enum { PointType, LineType, TriangleType };
enum { NoCut, Cut16, Cut32 };

// Point, line and triangle lists and strips without an index buffer. Flat
// colors come from each primitive's first (provoking) vertex.
HRESULT listScene(Context &Ctx, TopologyPipelines &P) {
  TopologyScene S;
  S.put(0, {1.5, 1.5}, Red);
  S.put(1, {3.5, 1.5}, Green);
  S.put(2, {5.5, 2.5}, Blue);
  for (UINT I = 0; I < 3; ++I)
    point(S.Expected, S.at(I), S.Vertices[I].C);
  // Rightward, upward and shallow (x-major) lines.
  S.put(3, {1.5, 5.5}, Yellow);
  S.put(4, {8.5, 5.5}, Red);
  S.put(5, {10.5, 12.5}, Cyan);
  S.put(6, {10.5, 6.5}, Red);
  S.put(7, {2.5, 14.6}, Orange);
  S.put(8, {14.5, 17.6}, Red);
  for (UINT I = 3; I < 9; I += 2)
    line(S.Expected, S.at(I), S.at(I + 1), S.Vertices[I].C);
  // A strip that turns twice; each joint pixel belongs to the next segment.
  S.put(9, {1.5, 20.5}, Green);
  S.put(10, {6.5, 20.5}, Purple);
  S.put(11, {6.5, 25.5}, Yellow);
  S.put(12, {2.5, 25.5}, Red);
  for (UINT I = 9; I < 12; ++I)
    line(S.Expected, S.at(I), S.at(I + 1), S.Vertices[I].C);
  S.put(13, {16, 1}, Blue);
  S.put(14, {24, 1}, Blue);
  S.put(15, {16, 9}, Blue);
  S.put(16, {24, 9}, Blue);
  triangle(S.Expected, S.at(13), S.at(14), S.at(15), Blue);
  triangle(S.Expected, S.at(14), S.at(15), S.at(16), Blue);
  S.put(17, {17, 12}, Yellow);
  S.put(18, {28, 12}, Red);
  S.put(19, {17, 22}, Red);
  triangle(S.Expected, S.at(17), S.at(18), S.at(19), Yellow);
  return renderAndCompare(
      Ctx, "topology lists", P.Color[PointType][NoCut].Get(), S.upload(),
      [&](ID3D12GraphicsCommandList *List, D3D12_GPU_VIRTUAL_ADDRESS Base) {
        bindVertices(List, Base);
        List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
        List->DrawInstanced(3, 1, 0, 0);
        List->SetPipelineState(P.Color[LineType][NoCut].Get());
        List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_LINELIST);
        List->DrawInstanced(6, 1, 3, 0);
        List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_LINESTRIP);
        List->DrawInstanced(4, 1, 9, 0);
        List->SetPipelineState(P.Color[TriangleType][NoCut].Get());
        List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        List->DrawInstanced(4, 1, 13, 0);
        List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        List->DrawInstanced(3, 1, 17, 0);
      },
      S.Expected);
}

// Without a geometry shader the adjacency vertices are ignored.
HRESULT adjacencyScene(Context &Ctx, TopologyPipelines &P) {
  TopologyScene S;
  S.put(32, Far, Stray);
  S.put(33, {1.5, 3.5}, Red);
  S.put(34, {12.5, 3.5}, Red);
  S.put(35, Far, Stray);
  line(S.Expected, S.at(33), S.at(34), Red);
  S.put(36, Far, Stray);
  S.put(37, {1.5, 8.5}, Green);
  S.put(38, {12.5, 8.5}, Green);
  S.put(39, {12.5, 14.5}, Green);
  S.put(40, Far, Stray);
  line(S.Expected, S.at(37), S.at(38), Green);
  line(S.Expected, S.at(38), S.at(39), Green);
  for (UINT I = 41; I < 47; ++I)
    S.put(I, Far, Stray);
  S.put(41, {16, 2}, Blue);
  S.put(43, {30, 2}, Blue);
  S.put(45, {16, 14}, Blue);
  triangle(S.Expected, S.at(41), S.at(43), S.at(45), Blue);
  for (UINT I = 47; I < 55; ++I)
    S.put(I, Far, Stray);
  S.put(47, {16, 18}, Cyan);
  S.put(49, {30, 18}, Cyan);
  S.put(51, {16, 30}, Cyan);
  S.put(53, {30, 30}, Cyan);
  triangle(S.Expected, S.at(47), S.at(49), S.at(51), Cyan);
  triangle(S.Expected, S.at(51), S.at(49), S.at(53), Cyan);
  return renderAndCompare(
      Ctx, "topology adjacency", P.Color[LineType][NoCut].Get(), S.upload(),
      [&](ID3D12GraphicsCommandList *List, D3D12_GPU_VIRTUAL_ADDRESS Base) {
        bindVertices(List, Base);
        List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ);
        List->DrawInstanced(4, 1, 32, 0);
        List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ);
        List->DrawInstanced(5, 1, 36, 0);
        List->SetPipelineState(P.Color[TriangleType][NoCut].Get());
        List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ);
        List->DrawInstanced(6, 1, 41, 0);
        List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ);
        List->DrawInstanced(8, 1, 47, 0);
      },
      S.Expected);
}

void quad(TopologyScene &S, UINT First, double X, double Y, const Color &C) {
  S.put(First, {X, Y}, C);
  S.put(First + 1, {X + 6, Y}, C);
  S.put(First + 2, {X, Y + 6}, C);
  S.put(First + 3, {X + 6, Y + 6}, C);
  triangle(S.Expected, S.at(First), S.at(First + 1), S.at(First + 2), C);
  triangle(S.Expected, S.at(First + 1), S.at(First + 2), S.at(First + 3), C);
}

// 16-bit cuts at 0xFFFF in a strip, in a strip with a base vertex (the cut
// compares the fetched index, before the base vertex), and in a list (an
// incomplete primitive before a cut is dropped).
HRESULT triangleCutScene(Context &Ctx, TopologyPipelines &P) {
  TopologyScene S;
  quad(S, 64, 2, 2, Red);
  quad(S, 68, 12, 2, Green);
  UINT Strip = S.indices<UINT16>({64, 65, 66, 67, 0xffff, 68, 69, 70, 71});
  quad(S, 72, 2, 12, Blue);
  quad(S, 76, 12, 12, Yellow);
  UINT Based = S.indices<UINT16>({70, 71, 72, 73, 0xffff, 74, 75, 76, 77});
  S.put(80, {22, 2}, Orange);
  S.put(81, {30, 2}, Orange);
  S.put(82, {22, 10}, Orange);
  S.put(83, {30, 10}, Stray);
  S.put(84, {22, 14}, Purple);
  S.put(85, {30, 14}, Purple);
  S.put(86, {22, 22}, Purple);
  S.put(87, {30, 22}, Stray);
  triangle(S.Expected, S.at(80), S.at(81), S.at(82), Orange);
  triangle(S.Expected, S.at(84), S.at(85), S.at(86), Purple);
  UINT List16 = S.indices<UINT16>({80, 81, 82, 83, 0xffff, 84, 85, 86, 87});
  return renderAndCompare(
      Ctx, "topology triangle cuts", P.Color[TriangleType][Cut16].Get(),
      S.upload(),
      [&](ID3D12GraphicsCommandList *List, D3D12_GPU_VIRTUAL_ADDRESS Base) {
        bindVertices(List, Base);
        bindIndices(List, Base, S, DXGI_FORMAT_R16_UINT);
        List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        List->DrawIndexedInstanced(9, 1, Strip, 0, 0);
        List->DrawIndexedInstanced(9, 1, Based, 2, 0);
        List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        List->DrawIndexedInstanced(9, 1, List16, 0, 0);
      },
      S.Expected);
}

// A 32-bit 0xFFFFFFFF cut in a line strip.
HRESULT lineCutScene(Context &Ctx, TopologyPipelines &P) {
  TopologyScene S;
  S.put(88, {1.5, 1.5}, Red);
  S.put(89, {10.5, 1.5}, Green);
  S.put(90, {10.5, 8.5}, Stray);
  S.put(91, {14.5, 3.5}, Blue);
  S.put(92, {20.5, 3.5}, Stray);
  line(S.Expected, S.at(88), S.at(89), Red);
  line(S.Expected, S.at(89), S.at(90), Green);
  line(S.Expected, S.at(91), S.at(92), Blue);
  S.indices<UINT32>({88, 89, 90, 0xffffffffu, 91, 92});
  return renderAndCompare(
      Ctx, "topology line cut", P.Color[LineType][Cut32].Get(), S.upload(),
      [&](ID3D12GraphicsCommandList *List, D3D12_GPU_VIRTUAL_ADDRESS Base) {
        bindVertices(List, Base);
        bindIndices(List, Base, S, DXGI_FORMAT_R32_UINT);
        List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_LINESTRIP);
        List->DrawIndexedInstanced(6, 1, 0, 0, 0);
      },
      S.Expected);
}

// With cuts disabled, 0xFFFF is an ordinary 16-bit index.
HRESULT noCutScene(Context &Ctx, TopologyPipelines &P) {
  TopologyScene S;
  S.put(93, {1.5, 1.5}, Red);
  S.put(94, {8.5, 1.5}, Stray);
  S.put(95, {29.5, 24.5}, Stray);
  line(S.Expected, S.at(93), S.at(94), Red);
  line(S.Expected, S.at(0xffff), S.at(95), Gray);
  S.indices<UINT16>({93, 94, 0xffff, 95});
  return renderAndCompare(
      Ctx, "topology disabled cut", P.Color[LineType][NoCut].Get(), S.upload(),
      [&](ID3D12GraphicsCommandList *List, D3D12_GPU_VIRTUAL_ADDRESS Base) {
        bindVertices(List, Base);
        bindIndices(List, Base, S, DXGI_FORMAT_R16_UINT);
        List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_LINELIST);
        List->DrawIndexedInstanced(4, 1, 0, 0, 0);
      },
      S.Expected);
}

// Cut values that differ from the index width: a 0xFFFF cut also cuts
// 32-bit indices of 0xFFFF, and a 0xFFFFFFFF cut never matches a 16-bit
// index. Point lists drop the cut index itself.
HRESULT pointCutScene(Context &Ctx, TopologyPipelines &P) {
  TopologyScene S;
  S.put(96, {3.5, 3.5}, Red);
  S.put(97, {5.5, 3.5}, Green);
  S.put(98, {7.5, 3.5}, Blue);
  point(S.Expected, S.at(96), Red);
  point(S.Expected, S.at(97), Green);
  point(S.Expected, S.at(98), Blue);
  point(S.Expected, S.at(0xfffe), Pale);
  S.indices<UINT32>({96, 0xffff, 97});
  UINT Narrow = S.indices<UINT16>({99, 0xffff});
  return renderAndCompare(
      Ctx, "topology point cuts", P.Color[PointType][Cut16].Get(), S.upload(),
      [&](ID3D12GraphicsCommandList *List, D3D12_GPU_VIRTUAL_ADDRESS Base) {
        bindVertices(List, Base);
        List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
        bindIndices(List, Base, S, DXGI_FORMAT_R32_UINT);
        List->DrawIndexedInstanced(3, 1, 0, 0, 0);
        List->SetPipelineState(P.Color[PointType][Cut32].Get());
        bindIndices(List, Base, S, DXGI_FORMAT_R16_UINT);
        List->DrawIndexedInstanced(2, 1, Narrow, -1, 0);
      },
      S.Expected);
}

// A negative base vertex selects vertices below the fetched indices.
HRESULT negativeBaseScene(Context &Ctx, TopologyPipelines &P) {
  TopologyScene S;
  S.put(100, {4, 4}, Green);
  S.put(101, {20, 4}, Green);
  S.put(102, {4, 20}, Green);
  S.put(200, {10, 10}, Stray);
  S.put(201, {30, 10}, Stray);
  S.put(202, {10, 30}, Stray);
  triangle(S.Expected, S.at(100), S.at(101), S.at(102), Green);
  S.indices<UINT32>({7, 7, 200, 201, 202});
  return renderAndCompare(
      Ctx, "topology negative base vertex", P.Color[TriangleType][NoCut].Get(),
      S.upload(),
      [&](ID3D12GraphicsCommandList *List, D3D12_GPU_VIRTUAL_ADDRESS Base) {
        bindVertices(List, Base);
        bindIndices(List, Base, S, DXGI_FORMAT_R32_UINT);
        List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        List->DrawIndexedInstanced(3, 1, 2, -100, 0);
      },
      S.Expected);
}

// SV_VertexID excludes StartVertexLocation and BaseVertexLocation (it is the
// fetched index for indexed draws), and SV_InstanceID excludes
// StartInstanceLocation; per-instance data still starts at
// StartInstanceLocation.
HRESULT vertexIdScene(Context &Ctx, TopologyPipelines &P) {
  TopologyScene S;
  for (UINT I = 0; I < 3; ++I)
    S.put(110 + I, {1.5 + 2 * I, 1.5}, Stray);
  std::vector<Point> Instances = {{0, 20}, {0, 0}, {0, 2}};
  auto Id = [](UINT VertexID, UINT InstanceID) {
    return Color{VertexID / 255.0f, InstanceID / 255.0f, 0.0f, 1.0f};
  };
  for (UINT Instance = 0; Instance < 2; ++Instance)
    for (UINT I = 0; I < 3; ++I)
      point(S.Expected, {1.5 + 2 * I, 1.5 + Instances[1 + Instance].Y},
            Id(I, Instance));
  for (UINT I = 0; I < 3; ++I)
    point(S.Expected, {1.5 + 2 * I, 21.5}, Id(120 + I, 0));
  S.indices<UINT16>({120, 121, 122});
  return renderAndCompare(
      Ctx, "topology vertex numbering", P.Ids.Get(), S.upload(Instances),
      [&](ID3D12GraphicsCommandList *List, D3D12_GPU_VIRTUAL_ADDRESS Base) {
        bindVertices(List, Base);
        bindIndices(List, Base, S, DXGI_FORMAT_R16_UINT);
        List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
        List->DrawInstanced(3, 2, 110, 1);
        List->DrawIndexedInstanced(3, 1, 0, -10, 0);
      },
      S.Expected);
}

HRESULT exerciseTopologies(Context &Ctx) {
  TopologyPipelines P;
  HRESULT Result = createTopologyPipelines(Ctx, P);
  if (FAILED(Result))
    return Result;
  using Scene = HRESULT (*)(Context &, TopologyPipelines &);
  const Scene Scenes[] = {listScene,         adjacencyScene, triangleCutScene,
                          lineCutScene,      noCutScene,     pointCutScene,
                          negativeBaseScene, vertexIdScene};
  for (Scene Run : Scenes)
    if (FAILED(Run(Ctx, P)))
      Result = E_FAIL;
  return Result;
}

//===----------------------------------------------------------------------===//
// Vertex-to-pixel linkage
//===----------------------------------------------------------------------===//

Image uniform(const Color &Value) {
  Image Result;
  for (auto &Pixel : Result.Pixels)
    Pixel = Value;
  return Result;
}

HRESULT linkageCase(Context &Ctx, const char *Name, const wchar_t *VSName,
                    const wchar_t *PSName, const Image &Expected) {
  PipelineShape Shape;
  HRESULT Result = Ctx.shader(VSName, Shape.VS);
  if (SUCCEEDED(Result))
    Result = Ctx.shader(PSName, Shape.PS);
  ComPtr<ID3D12PipelineState> Pipeline;
  if (SUCCEEDED(Result))
    Result = check("CreateGraphicsPipelineState(linkage)",
                   createPipeline(Ctx, Shape, Pipeline));
  if (FAILED(Result))
    return Result;
  return renderAndCompare(
      Ctx, Name, Pipeline.Get(), {},
      [](ID3D12GraphicsCommandList *List, D3D12_GPU_VIRTUAL_ADDRESS) {
        List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        List->DrawInstanced(4, 1, 0, 0);
      },
      Expected);
}

HRESULT exerciseLinkage(Context &Ctx) {
  HRESULT Result = S_OK;
  auto Run = [&](HRESULT Case) {
    if (FAILED(Case))
      Result = E_FAIL;
  };
  // Trailing vertex outputs the pixel shader does not declare.
  Run(linkageCase(Ctx, "linkage trailing outputs", L"SubsetVS", L"SubsetPS",
                  uniform({0.25f, 0.5f, 0.75f, 0.125f})));
  // Rasterizer-generated inputs with no vertex outputs besides position.
  // The quad's two clockwise triangles meet on the anti-diagonal, which the
  // top-left rule assigns to the second.
  Image System;
  for (unsigned Primitive = 0; Primitive < 2; ++Primitive) {
    Image Coverage;
    Point A{0, 0}, B{32, 0}, C{0, 32}, D{32, 32};
    if (Primitive == 0)
      triangle(Coverage, A, B, C, {1, 1, 1, 1});
    else
      triangle(Coverage, B, C, D, {1, 1, 1, 1});
    for (UINT Y = 0; Y < TargetSize; ++Y)
      for (UINT X = 0; X < TargetSize; ++X)
        if (Coverage.Pixels[Y * TargetSize + X][3] != 0)
          System.set(
              LONG(X), LONG(Y),
              {(X + 0.5f) / 32.0f, (Y + 0.5f) / 32.0f, 1.0f, Primitive / 4.0f});
  }
  Run(linkageCase(Ctx, "linkage system values", L"PositionVS", L"SystemPS",
                  System));
  // The pixel shader reads only some components of each input.
  Run(linkageCase(Ctx, "linkage partial components", L"WideVS", L"NarrowPS",
                  uniform({0.625f, 0.375f, 0.4375f, 1.0f})));
  // The vertex shader packs two pairs in one register; the pixel shader
  // reads only the second, from the register's upper columns.
  Run(linkageCase(Ctx, "linkage packed components", L"PackedVS", L"PackedPS",
                  uniform({0.25f, 0.125f, 0.0f, 1.0f})));
  // A pixel input that no vertex output provides is rejected.
  PipelineShape Missing;
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Shaders = Ctx.shader(L"PositionVS", Missing.VS);
  if (SUCCEEDED(Shaders))
    Shaders = Ctx.shader(L"MissingPS", Missing.PS);
  if (FAILED(Shaders))
    return Shaders;
  HRESULT Created = createPipeline(Ctx, Missing, Pipeline);
  if (SUCCEEDED(Created)) {
    std::fprintf(stderr, "linkage missing input: pipeline was created\n");
    Result = E_FAIL;
  } else {
    std::printf("Graphics linkage missing input rejected (0x%08lx) PASS\n",
                static_cast<unsigned long>(Created));
  }
  return Result;
}

//===----------------------------------------------------------------------===//
// Graphics resource bindings
//===----------------------------------------------------------------------===//

HRESULT createRoot(Context &Ctx, const D3D12_ROOT_SIGNATURE_DESC &Desc,
                   ComPtr<ID3D12RootSignature> &Root) {
  ComPtr<ID3DBlob> Blob, Error;
  HRESULT Result =
      check("Serialize bindings root",
            D3D12SerializeRootSignature(&Desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                        &Blob, &Error));
  if (SUCCEEDED(Result))
    Result = check("CreateRootSignature(bindings)",
                   Ctx.Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                                   Blob->GetBufferSize(),
                                                   IID_PPV_ARGS(&Root)));
  return Result;
}

D3D12_ROOT_PARAMETER rootView(D3D12_ROOT_PARAMETER_TYPE Type, UINT Register,
                              D3D12_SHADER_VISIBILITY Visibility) {
  D3D12_ROOT_PARAMETER Parameter{Type};
  Parameter.Descriptor.ShaderRegister = Register;
  Parameter.ShaderVisibility = Visibility;
  return Parameter;
}

D3D12_ROOT_PARAMETER rootTable(const D3D12_DESCRIPTOR_RANGE &Range,
                               D3D12_SHADER_VISIBILITY Visibility) {
  D3D12_ROOT_PARAMETER Parameter{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE};
  Parameter.DescriptorTable = {1, &Range};
  Parameter.ShaderVisibility = Visibility;
  return Parameter;
}

D3D12_STATIC_SAMPLER_DESC pointSampler(UINT Register,
                                       D3D12_TEXTURE_ADDRESS_MODE Mode) {
  D3D12_STATIC_SAMPLER_DESC Sampler{D3D12_FILTER_MIN_MAG_MIP_POINT, Mode, Mode,
                                    Mode};
  Sampler.MaxAnisotropy = 1;
  Sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
  Sampler.MaxLOD = D3D12_FLOAT32_MAX;
  Sampler.ShaderRegister = Register;
  Sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  return Sampler;
}

HRESULT bindingPipeline(Context &Ctx, const wchar_t *VS, const wchar_t *PS,
                        ID3D12RootSignature *Root,
                        ComPtr<ID3D12PipelineState> &Pipeline,
                        bool Expected = true) {
  PipelineShape Shape;
  Shape.Root = Root;
  HRESULT Result = Ctx.shader(VS, Shape.VS);
  if (SUCCEEDED(Result))
    Result = Ctx.shader(PS, Shape.PS);
  if (FAILED(Result))
    return Result;
  Result = createPipeline(Ctx, Shape, Pipeline);
  return Expected ? check("CreateGraphicsPipelineState(bindings)", Result)
                  : Result;
}

// The texture has an 8x8 level 0 with texel (i, j) = (i / 8, j / 8, 0, 1)
// and a 4x4 level 1 with texel (i, j) = (i / 4, j / 4, 1, 1).
Color texel(UINT Level, UINT I, UINT J) {
  return Level ? Color{I / 4.0f, J / 4.0f, 1, 1}
               : Color{I / 8.0f, J / 8.0f, 0, 1};
}

HRESULT createTexture(Context &Ctx, ComPtr<ID3D12Resource> &Texture) {
  ID3D12Device *Device = Ctx.Device;
  D3D12_HEAP_PROPERTIES Default{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  Desc.Width = 8;
  Desc.Height = 8;
  Desc.DepthOrArraySize = 1;
  Desc.MipLevels = 2;
  Desc.Format = TargetFormat;
  Desc.SampleDesc.Count = 1;
  HRESULT Result = check(
      "Create bindings texture",
      Device->CreateCommittedResource(&Default, D3D12_HEAP_FLAG_NONE, &Desc,
                                      D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                      IID_PPV_ARGS(&Texture)));
  if (FAILED(Result))
    return Result;
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT Footprints[2];
  UINT64 Size = 0;
  Device->GetCopyableFootprints(&Desc, 0, 2, 0, Footprints, nullptr, nullptr,
                                &Size);
  ComPtr<ID3D12Resource> Upload;
  Result = check("Create texture upload",
                 createBuffer(Device, D3D12_HEAP_TYPE_UPLOAD, Size,
                              D3D12_RESOURCE_STATE_GENERIC_READ, Upload));
  unsigned char *Mapped = nullptr;
  if (SUCCEEDED(Result))
    Result = check("Map texture upload",
                   Upload->Map(0, nullptr, reinterpret_cast<void **>(&Mapped)));
  if (FAILED(Result))
    return Result;
  for (UINT Level = 0; Level < 2; ++Level) {
    const auto &Footprint = Footprints[Level];
    for (UINT J = 0; J < Footprint.Footprint.Height; ++J)
      for (UINT I = 0; I < Footprint.Footprint.Width; ++I) {
        Color Value = texel(Level, I, J);
        std::memcpy(Mapped + Footprint.Offset +
                        J * Footprint.Footprint.RowPitch + I * sizeof(Color),
                    &Value, sizeof(Color));
      }
  }
  Upload->Unmap(0, nullptr);
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  Result = check("CreateCommandAllocator(texture)",
                 Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                IID_PPV_ARGS(&Allocator)));
  if (SUCCEEDED(Result))
    Result = check("CreateCommandList(texture)",
                   Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                             Allocator.Get(), nullptr,
                                             IID_PPV_ARGS(&List)));
  if (FAILED(Result))
    return Result;
  for (UINT Level = 0; Level < 2; ++Level) {
    D3D12_TEXTURE_COPY_LOCATION Dst{Texture.Get(),
                                    D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    Dst.SubresourceIndex = Level;
    D3D12_TEXTURE_COPY_LOCATION Src{Upload.Get(),
                                    D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    Src.PlacedFootprint = Footprints[Level];
    List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
  }
  D3D12_RESOURCE_BARRIER Barrier{};
  Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  Barrier.Transition.pResource = Texture.Get();
  Barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  Barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
  Barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
  List->ResourceBarrier(1, &Barrier);
  Result = check("Close texture list", List->Close());
  if (FAILED(Result))
    return Result;
  ID3D12CommandList *Lists[] = {List.Get()};
  Ctx.Queue->ExecuteCommandLists(1, Lists);
  return waitForQueue(Device, Ctx.Queue.Get());
}

template <typename Fn> Image pattern(Fn &&Value) {
  Image Result;
  for (UINT Y = 0; Y < TargetSize; ++Y)
    for (UINT X = 0; X < TargetSize; ++X)
      Result.set(LONG(X), LONG(Y), Value(X, Y));
  return Result;
}

void drawQuad(ID3D12GraphicsCommandList *List) {
  List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
  List->DrawInstanced(4, 1, 0, 0);
}

// Root CBV and root constants share b0, visible to the vertex and pixel
// stages respectively, and a root SRV feeds the vertex shader.
HRESULT rootArgumentCases(Context &Ctx) {
  D3D12_ROOT_PARAMETER Parameters[3] = {
      rootView(D3D12_ROOT_PARAMETER_TYPE_CBV, 0,
               D3D12_SHADER_VISIBILITY_VERTEX),
      {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS},
      rootView(D3D12_ROOT_PARAMETER_TYPE_SRV, 1,
               D3D12_SHADER_VISIBILITY_VERTEX)};
  Parameters[1].Constants = {0, 0, 4};
  Parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  D3D12_ROOT_SIGNATURE_DESC Desc{3, Parameters};
  ComPtr<ID3D12RootSignature> Root;
  ComPtr<ID3D12PipelineState> Transform, Buffer;
  HRESULT Result = createRoot(Ctx, Desc, Root);
  if (SUCCEEDED(Result))
    Result = bindingPipeline(Ctx, L"TransformVS", L"ConstantPS", Root.Get(),
                             Transform);
  if (SUCCEEDED(Result))
    Result = bindingPipeline(Ctx, L"BufferVS", L"ColorPS", Root.Get(), Buffer);
  if (FAILED(Result))
    return Result;
  // The CBV maps the quad to clip x in [0, 0.5] and y in [-0.75, 0.25];
  // the SRV's second float4 is the vertex color.
  std::vector<unsigned char> Upload(512);
  const float ScaleOffset[4] = {0.25f, 0.5f, 0.25f, -0.25f};
  const Color Vertex{0.125f, 0.25f, 0.375f, 0.5f};
  std::memcpy(Upload.data(), ScaleOffset, sizeof(ScaleOffset));
  std::memcpy(Upload.data() + 256 + sizeof(Color), &Vertex, sizeof(Vertex));
  const Color Pixel{0.75f, 0.5f, 0.25f, 1.0f};
  Image Rect = pattern([&](UINT X, UINT Y) {
    return X >= 16 && X < 24 && Y >= 12 && Y < 28 ? Pixel : Color{};
  });
  HRESULT Status = S_OK;
  auto Run = [&](HRESULT Case) {
    if (FAILED(Case))
      Status = E_FAIL;
  };
  Run(renderAndCompare(
      Ctx, "bindings root CBV and constants", Transform.Get(), Upload,
      [&](ID3D12GraphicsCommandList *List, D3D12_GPU_VIRTUAL_ADDRESS Base) {
        List->SetGraphicsRootSignature(Root.Get());
        List->SetGraphicsRootConstantBufferView(0, Base);
        List->SetGraphicsRoot32BitConstants(1, 4, Pixel.data(), 0);
        drawQuad(List);
      },
      Rect));
  // Constants written one at a time replace the previous draw's values.
  Run(renderAndCompare(
      Ctx, "bindings root constant", Transform.Get(), Upload,
      [&](ID3D12GraphicsCommandList *List, D3D12_GPU_VIRTUAL_ADDRESS Base) {
        List->SetGraphicsRootSignature(Root.Get());
        List->SetGraphicsRootConstantBufferView(0, Base);
        List->SetGraphicsRoot32BitConstants(1, 4, Vertex.data(), 0);
        drawQuad(List);
        for (UINT I = 0; I < 4; ++I)
          List->SetGraphicsRoot32BitConstant(
              1, *reinterpret_cast<const UINT *>(&Pixel[I]), I);
        drawQuad(List);
      },
      Rect));
  Run(renderAndCompare(
      Ctx, "bindings root SRV", Buffer.Get(), Upload,
      [&](ID3D12GraphicsCommandList *List, D3D12_GPU_VIRTUAL_ADDRESS Base) {
        List->SetGraphicsRootSignature(Root.Get());
        List->SetGraphicsRootShaderResourceView(2, Base + 256);
        drawQuad(List);
      },
      uniform(Vertex)));
  return Status;
}

// A PIXEL-visible SRV table over a two-level texture, a static clamping
// sampler at s0 and a wrapping heap sampler at s1.
HRESULT textureCases(Context &Ctx) {
  D3D12_DESCRIPTOR_RANGE Textures{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0};
  D3D12_DESCRIPTOR_RANGE Samplers{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 1};
  D3D12_ROOT_PARAMETER Parameters[2] = {
      rootTable(Textures, D3D12_SHADER_VISIBILITY_PIXEL),
      rootTable(Samplers, D3D12_SHADER_VISIBILITY_PIXEL)};
  D3D12_STATIC_SAMPLER_DESC Static =
      pointSampler(0, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
  D3D12_ROOT_SIGNATURE_DESC Desc{2, Parameters, 1, &Static};
  ComPtr<ID3D12RootSignature> Root;
  ComPtr<ID3D12Resource> Texture;
  ComPtr<ID3D12DescriptorHeap> Views, SamplerHeap;
  HRESULT Result = createRoot(Ctx, Desc, Root);
  if (SUCCEEDED(Result))
    Result = createTexture(Ctx, Texture);
  D3D12_DESCRIPTOR_HEAP_DESC ViewDesc{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,
      D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  D3D12_DESCRIPTOR_HEAP_DESC SamplerDesc{
      D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1,
      D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  if (SUCCEEDED(Result))
    Result = check("Create SRV heap", Ctx.Device->CreateDescriptorHeap(
                                          &ViewDesc, IID_PPV_ARGS(&Views)));
  if (SUCCEEDED(Result))
    Result = check("Create sampler heap",
                   Ctx.Device->CreateDescriptorHeap(
                       &SamplerDesc, IID_PPV_ARGS(&SamplerHeap)));
  if (FAILED(Result))
    return Result;
  Ctx.Device->CreateShaderResourceView(
      Texture.Get(), nullptr, Views->GetCPUDescriptorHandleForHeapStart());
  D3D12_SAMPLER_DESC Wrap{
      D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_WRAP,
      D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_TEXTURE_ADDRESS_MODE_WRAP};
  Wrap.MaxAnisotropy = 1;
  Wrap.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
  Wrap.MaxLOD = D3D12_FLOAT32_MAX;
  Ctx.Device->CreateSampler(&Wrap,
                            SamplerHeap->GetCPUDescriptorHandleForHeapStart());
  auto Bind = [&](ID3D12GraphicsCommandList *List) {
    ID3D12DescriptorHeap *Heaps[] = {Views.Get(), SamplerHeap.Get()};
    List->SetDescriptorHeaps(2, Heaps);
    List->SetGraphicsRootSignature(Root.Get());
    List->SetGraphicsRootDescriptorTable(
        0, Views->GetGPUDescriptorHandleForHeapStart());
    List->SetGraphicsRootDescriptorTable(
        1, SamplerHeap->GetGPUDescriptorHandleForHeapStart());
    drawQuad(List);
  };
  HRESULT Status = S_OK;
  // Pixel (x, y) reads level-0 coordinates (x + 0.5) / 4 for Load,
  // (x + 0.5) / 2 for the samplers and level-1 coordinates (x + 0.5) / 4
  // for the implicit-derivative Sample, whose gradient selects level 1.
  struct Case {
    const char *Name;
    const wchar_t *PS;
    std::function<Color(UINT, UINT)> Expected;
  } Cases[] = {
      {"bindings texture Load", L"LoadPS",
       [](UINT X, UINT Y) { return texel(0, X / 4, Y / 4); }},
      {"bindings static sampler", L"StaticSamplePS",
       [](UINT X, UINT Y) {
         return texel(0, std::min(X / 2, 7u), std::min(Y / 2, 7u));
       }},
      {"bindings heap sampler", L"HeapSamplePS",
       [](UINT X, UINT Y) { return texel(0, X / 2 % 8, Y / 2 % 8); }},
      {"bindings implicit-derivative Sample", L"SamplePS",
       [](UINT X, UINT Y) {
         return texel(1, std::min(X, 3u), std::min(Y, 3u));
       }},
  };
  for (const auto &C : Cases) {
    ComPtr<ID3D12PipelineState> Pipeline;
    Result = bindingPipeline(Ctx, L"QuadVS", C.PS, Root.Get(), Pipeline);
    if (SUCCEEDED(Result))
      Result = renderAndCompare(
          Ctx, C.Name, Pipeline.Get(), {},
          [&](ID3D12GraphicsCommandList *List, D3D12_GPU_VIRTUAL_ADDRESS) {
            Bind(List);
          },
          pattern(C.Expected));
    if (FAILED(Result))
      Status = E_FAIL;
  }
  return Status;
}

// A PIXEL-visible root UAV receives one write per covered pixel.
HRESULT pixelWriteCase(Context &Ctx) {
  D3D12_ROOT_PARAMETER Parameter =
      rootView(D3D12_ROOT_PARAMETER_TYPE_UAV, 1, D3D12_SHADER_VISIBILITY_PIXEL);
  D3D12_ROOT_SIGNATURE_DESC Desc{1, &Parameter};
  constexpr UINT64 Bytes = TargetSize * TargetSize * sizeof(UINT);
  ComPtr<ID3D12RootSignature> Root;
  ComPtr<ID3D12PipelineState> Pipeline;
  ComPtr<ID3D12Resource> Written, Readback;
  HRESULT Result = createRoot(Ctx, Desc, Root);
  if (SUCCEEDED(Result))
    Result = bindingPipeline(Ctx, L"QuadVS", L"WritePS", Root.Get(), Pipeline);
  if (SUCCEEDED(Result))
    Result = check("Create UAV buffer",
                   createBuffer(Ctx.Device, D3D12_HEAP_TYPE_DEFAULT, Bytes,
                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, Written,
                                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
  if (SUCCEEDED(Result))
    Result = check("Create UAV readback",
                   createBuffer(Ctx.Device, D3D12_HEAP_TYPE_READBACK, Bytes,
                                D3D12_RESOURCE_STATE_COPY_DEST, Readback));
  if (FAILED(Result))
    return Result;
  Result = renderAndCompare(
      Ctx, "bindings pixel UAV target", Pipeline.Get(), {},
      [&](ID3D12GraphicsCommandList *List, D3D12_GPU_VIRTUAL_ADDRESS) {
        List->SetGraphicsRootSignature(Root.Get());
        List->SetGraphicsRootUnorderedAccessView(
            0, Written->GetGPUVirtualAddress());
        drawQuad(List);
        D3D12_RESOURCE_BARRIER Barrier{};
        Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        Barrier.Transition.pResource = Written.Get();
        Barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        Barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        List->ResourceBarrier(1, &Barrier);
        List->CopyBufferRegion(Readback.Get(), 0, Written.Get(), 0, Bytes);
      },
      uniform({1.0f, 0.5f, 0.25f, 1.0f}));
  if (FAILED(Result))
    return Result;
  const UINT *Values = nullptr;
  D3D12_RANGE Range{0, SIZE_T(Bytes)};
  Result =
      check("Map UAV readback", Readback->Map(0, &Range, (void **)&Values));
  if (FAILED(Result))
    return Result;
  unsigned Mismatches = 0;
  for (UINT Y = 0; Y < TargetSize; ++Y)
    for (UINT X = 0; X < TargetSize; ++X) {
      UINT Got = Values[Y * TargetSize + X], Want = X + 100 * Y;
      if (Got != Want && ++Mismatches <= 12)
        std::fprintf(stderr, "pixel UAV (%u,%u): got %u expected %u\n", X, Y,
                     Got, Want);
    }
  D3D12_RANGE Unwritten{0, 0};
  Readback->Unmap(0, &Unwritten);
  if (Mismatches) {
    std::fprintf(stderr, "bindings pixel UAV: %u mismatched values\n",
                 Mismatches);
    return E_FAIL;
  }
  std::printf("Graphics bindings pixel UAV PASS\n");
  return S_OK;
}

// Pipeline creation rejects a stage whose bindings the root signature does
// not make visible to it.
HRESULT rejectionCases(Context &Ctx) {
  D3D12_ROOT_PARAMETER Vertex = rootView(D3D12_ROOT_PARAMETER_TYPE_CBV, 0,
                                         D3D12_SHADER_VISIBILITY_VERTEX);
  D3D12_ROOT_PARAMETER All =
      rootView(D3D12_ROOT_PARAMETER_TYPE_CBV, 0, D3D12_SHADER_VISIBILITY_ALL);
  struct Case {
    const char *Name;
    D3D12_ROOT_SIGNATURE_DESC Desc;
  } Cases[] = {
      {"vertex-only visibility", {1, &Vertex}},
      {"pixel root access denied",
       {1, &All, 0, nullptr,
        D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS}},
  };
  HRESULT Status = S_OK;
  for (const auto &C : Cases) {
    ComPtr<ID3D12RootSignature> Root;
    ComPtr<ID3D12PipelineState> Pipeline;
    HRESULT Result = createRoot(Ctx, C.Desc, Root);
    if (FAILED(Result))
      return Result;
    Result = bindingPipeline(Ctx, L"TransformVS", L"ConstantPS", Root.Get(),
                             Pipeline, false);
    if (SUCCEEDED(Result)) {
      std::fprintf(stderr, "bindings %s: pipeline was created\n", C.Name);
      Status = E_FAIL;
      continue;
    }
    std::printf("Graphics bindings %s rejected (0x%08lx) PASS\n", C.Name,
                static_cast<unsigned long>(Result));
  }
  return Status;
}

HRESULT exerciseBindings(Context &Ctx) {
  HRESULT Result = S_OK;
  for (auto Case :
       {rootArgumentCases, textureCases, pixelWriteCase, rejectionCases})
    if (FAILED(Case(Ctx)))
      Result = E_FAIL;
  return Result;
}
} // namespace

// --[reference-]graphics-pipeline MODE PREFIX, where MODE is topologies,
// linkage or bindings and PREFIX-<Entry>.dxil holds each fixture entry point.
// MODE-sm65 and MODE-sm66 run MODE on fixtures compiled at shader model 6.5 or
// 6.6.
HRESULT exerciseGraphicsPipeline(ID3D12Device *Device, const wchar_t *Mode,
                                 const wchar_t *Prefix) {
  std::wstring BaseMode = Mode;
  for (std::wstring_view Suffix : {L"-sm65", L"-sm66"})
    if (BaseMode.size() > Suffix.size() &&
        BaseMode.compare(BaseMode.size() - Suffix.size(), Suffix.size(),
                         Suffix) == 0)
      BaseMode.resize(BaseMode.size() - Suffix.size());
  Mode = BaseMode.c_str();
  Context Ctx;
  Ctx.Device = Device;
  Ctx.Prefix = Prefix;
  D3D12_ROOT_SIGNATURE_DESC RootDesc{};
  RootDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
  ComPtr<ID3DBlob> Blob, Error;
  HRESULT Result =
      check("Serialize graphics root",
            D3D12SerializeRootSignature(&RootDesc, D3D_ROOT_SIGNATURE_VERSION_1,
                                        &Blob, &Error));
  if (SUCCEEDED(Result))
    Result = check("CreateRootSignature",
                   Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                               Blob->GetBufferSize(),
                                               IID_PPV_ARGS(&Ctx.Root)));
  D3D12_COMMAND_QUEUE_DESC QueueDesc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  if (SUCCEEDED(Result))
    Result =
        check("CreateCommandQueue",
              Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Ctx.Queue)));
  if (FAILED(Result))
    return Result;
  if (std::wcscmp(Mode, L"topologies") == 0)
    Result = exerciseTopologies(Ctx);
  else if (std::wcscmp(Mode, L"linkage") == 0)
    Result = exerciseLinkage(Ctx);
  else if (std::wcscmp(Mode, L"bindings") == 0)
    Result = exerciseBindings(Ctx);
  else if (isGraphicsDepthMode(Mode))
    Result = exerciseGraphicsDepth(Device, Ctx.Queue.Get(), Mode, Prefix);
  else if (isGraphicsBlendMode(Mode))
    Result = exerciseGraphicsBlend(Device, Ctx.Queue.Get(), Mode, Prefix);
  else if (isGraphicsRasterMode(Mode))
    Result = exerciseGraphicsRaster(Device, Ctx.Queue.Get(), Mode, Prefix);
  else if (isGraphicsMSAAMode(Mode))
    Result = exerciseGraphicsMSAA(Device, Ctx.Queue.Get(), Mode, Prefix);
  else if (isGraphicsGeometryMode(Mode))
    Result = exerciseGraphicsGeometry(Device, Ctx.Queue.Get(), Mode, Prefix);
  else if (isGraphicsTessellationMode(Mode))
    Result =
        exerciseGraphicsTessellation(Device, Ctx.Queue.Get(), Mode, Prefix);
  else if (isGraphicsQueryMode(Mode))
    Result = exerciseGraphicsQuery(Device, Ctx.Queue.Get(), Mode, Prefix);
  else if (isGraphicsIndirectMode(Mode))
    Result = exerciseGraphicsIndirect(Device, Ctx.Queue.Get(), Mode, Prefix);
  else if (isGraphicsCacheMode(Mode))
    Result = exerciseGraphicsCache(Device, Ctx.Queue.Get(), Mode, Prefix);
  else if (isGraphicsInputMode(Mode))
    Result = exerciseGraphicsInput(Device, Ctx.Queue.Get(), Mode, Prefix);
  else if (isGraphicsCorpusMode(Mode))
    Result = exerciseGraphicsCorpus(Device, Ctx.Queue.Get(), Mode, Prefix);
  else if (isGraphicsShaderModelMode(Mode))
    Result = exerciseGraphicsShaderModel(Device, Ctx.Queue.Get(), Mode, Prefix);
  else if (isGraphicsRasterFeaturesMode(Mode))
    Result =
        exerciseGraphicsRasterFeatures(Device, Ctx.Queue.Get(), Mode, Prefix);
  else if (isGraphicsTiledMode(Mode))
    Result = exerciseGraphicsTiled(Device, Ctx.Queue.Get(), Mode, Prefix);
  else if (isGraphicsMeshMode(Mode))
    Result = exerciseGraphicsMesh(Device, Ctx.Queue.Get(), Mode, Prefix);
  else if (isGraphicsFeedbackMode(Mode))
    Result = exerciseGraphicsFeedback(Device, Ctx.Queue.Get(), Mode, Prefix);
  else if (isGraphicsBarrierMode(Mode))
    Result = exerciseGraphicsBarrier(Device, Ctx.Queue.Get(), Mode, Prefix);
  else if (isGraphicsPresentMode(Mode))
    Result = exerciseGraphicsPresent(Device, Ctx.Queue.Get(), Mode, Prefix);
  else if (isGraphicsSM66Mode(Mode))
    Result = exerciseGraphicsSM66(Device, Ctx.Queue.Get(), Mode, Prefix);
  else if (isGraphicsSM67Mode(Mode))
    Result = exerciseGraphicsSM67(Device, Ctx.Queue.Get(), Mode, Prefix);
  else if (isGraphicsSM68Mode(Mode))
    Result = exerciseGraphicsSM68(Device, Ctx.Queue.Get(), Mode, Prefix);
  else if (isGraphicsSM610Mode(Mode))
    Result = exerciseGraphicsSM610(Device, Ctx.Queue.Get(), Mode, Prefix);
  else if (isGraphicsRaytracingASMode(Mode))
    Result =
        exerciseGraphicsRaytracingAS(Device, Ctx.Queue.Get(), Mode, Prefix);
  else if (isGraphicsWorkGraphMode(Mode))
    Result = exerciseGraphicsWorkGraph(Device, Ctx.Queue.Get(), Mode, Prefix);
  else
    Result = E_INVALIDARG;
  // The work-graph probe checks device health itself, because some of its
  // invalid-input modes expect FeMe to remove the device.
  if (SUCCEEDED(Result) && !isGraphicsWorkGraphMode(Mode))
    Result = check("Device health", Device->GetDeviceRemovedReason());
  if (FAILED(Result))
    return check("Graphics pipeline probe", Result);
  std::printf("Graphics pipeline %ls PASS\n", Mode);
  return S_OK;
}
