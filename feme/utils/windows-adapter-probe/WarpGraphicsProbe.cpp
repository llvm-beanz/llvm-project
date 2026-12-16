//===- WarpGraphicsProbe.cpp - Conventional graphics probe cases ----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Public-API graphics checks shared by the owned and stock WARP probes. The
// expected images come from an analytic model of D3D rasterization (pixel
// centers, top-left rule, back-face culling, scissor and viewport bounds), so
// the same oracle runs against both drivers.
//
//===----------------------------------------------------------------------===//

#include <windows.h>

#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

using Microsoft::WRL::ComPtr;

HRESULT
exerciseGraphicsFirstTriangle(ID3D12Device *Device,
                              const D3D12_SHADER_BYTECODE (&Shaders)[4]);
HRESULT exerciseGraphicsFormatSupport(ID3D12Device *Device);
HRESULT
compileGraphicsFirstTriangleDXBC(const wchar_t *Path,
                                 std::vector<unsigned char> (&Storage)[4],
                                 D3D12_SHADER_BYTECODE (&Shaders)[4]);

namespace {
constexpr UINT TargetWidth = 64;
constexpr UINT TargetHeight = 32;

HRESULT check(const char *What, HRESULT Result) {
  if (FAILED(Result))
    std::fprintf(stderr, "%s failed: 0x%08lx\n", What,
                 static_cast<unsigned long>(Result));
  return Result;
}

struct Vertex {
  float X, Y;
  UINT8 Color[4];
};
static_assert(sizeof(Vertex) == 12);

struct Instance {
  float X, Y, Z;
};

struct Extra {
  float Value[4];
};

using Color = std::array<double, 4>;

struct Image {
  std::vector<Color> Pixels;
  std::vector<bool> Interpolated;
  Image()
      : Pixels(TargetWidth * TargetHeight),
        Interpolated(TargetWidth * TargetHeight) {}
  void set(UINT X, UINT Y, const Color &Value, bool Smooth) {
    Pixels[Y * TargetWidth + X] = Value;
    Interpolated[Y * TargetWidth + X] = Smooth;
  }
};

struct Rect {
  LONG Left, Top, Right, Bottom;
};

struct ScreenVertex {
  double X, Y;
  Color Value;
};

double edge(const ScreenVertex &A, const ScreenVertex &B, double X, double Y) {
  return (B.X - A.X) * (Y - A.Y) - (B.Y - A.Y) * (X - A.X);
}

// D3D's top-left rule for a clockwise (in y-down render target space)
// triangle: a top edge runs rightward along a horizontal line and a left edge
// runs upward.
bool isTopLeft(const ScreenVertex &A, const ScreenVertex &B) {
  return (A.Y == B.Y && B.X > A.X) || B.Y < A.Y;
}

// Rasterize one triangle under the default rasterizer state: solid fill,
// clockwise front faces and back-face culling.
void rasterize(Image &Target, const std::array<ScreenVertex, 3> &V,
               const Rect &Bounds, bool Flat) {
  double Area = edge(V[0], V[1], V[2].X, V[2].Y);
  if (Area <= 0)
    return;
  for (LONG Y = Bounds.Top; Y < Bounds.Bottom; ++Y)
    for (LONG X = Bounds.Left; X < Bounds.Right; ++X) {
      double PX = X + 0.5, PY = Y + 0.5;
      double E0 = edge(V[1], V[2], PX, PY);
      double E1 = edge(V[2], V[0], PX, PY);
      double E2 = edge(V[0], V[1], PX, PY);
      auto Inside = [](double E, bool TopLeft) {
        return E > 0 || (E == 0 && TopLeft);
      };
      if (!Inside(E0, isTopLeft(V[1], V[2])) ||
          !Inside(E1, isTopLeft(V[2], V[0])) ||
          !Inside(E2, isTopLeft(V[0], V[1])))
        continue;
      Color Value = V[0].Value;
      if (!Flat)
        for (unsigned C = 0; C < 4; ++C)
          Value[C] =
              (E0 * V[0].Value[C] + E1 * V[1].Value[C] + E2 * V[2].Value[C]) /
              Area;
      Target.set(UINT(X), UINT(Y), Value, !Flat);
    }
}

Rect intersect(const Rect &A, const Rect &B) {
  return {std::max(A.Left, B.Left), std::max(A.Top, B.Top),
          std::min(A.Right, B.Right), std::min(A.Bottom, B.Bottom)};
}

constexpr Rect FullRect{0, 0, LONG(TargetWidth), LONG(TargetHeight)};
constexpr D3D12_VIEWPORT FullViewport{
    0, 0, float(TargetWidth), float(TargetHeight), 0, 1};
constexpr D3D12_VIEWPORT SmallViewport{48, 20, 16, 8, 0, 1};
constexpr Rect ScissorC{40, 0, LONG(TargetWidth), LONG(TargetHeight)};
constexpr float ClearColor[4] = {0.2f, 0.4f, 0.6f, 1.0f};
constexpr float RectColor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
constexpr D3D12_RECT ClearRects[] = {{56, 0, 64, 4}, {0, 28, 4, 32}};

// Vertex positions are expressed in full-viewport pixel coordinates; the
// vertex shader maps them to NDC for a 64x32 viewport.
constexpr Vertex Vertices[] = {
    // 0-2: skipped by StartVertexLocation.
    {0, 0, {255, 255, 255, 255}},
    {64, 0, {255, 255, 255, 255}},
    {0, 32, {255, 255, 255, 255}},
    // 3-5: clockwise, red; centers on the top and left edges are covered.
    {2.5f, 2.5f, {255, 0, 0, 255}},
    {14.5f, 2.5f, {255, 0, 0, 255}},
    {2.5f, 14.5f, {255, 0, 0, 255}},
    // 6-8: counter-clockwise, culled.
    {20.5f, 2.5f, {0, 255, 0, 255}},
    {20.5f, 10.5f, {0, 255, 0, 255}},
    {28.5f, 2.5f, {0, 255, 0, 255}},
    // 9-12: skipped by BaseVertexLocation.
    {0, 0, {255, 255, 255, 255}},
    {64, 0, {255, 255, 255, 255}},
    {0, 32, {255, 255, 255, 255}},
    {64, 32, {255, 255, 255, 255}},
    // 13-16: strip quad with a linear gradient.
    {16, 16, {0, 0, 0, 255}},
    {32, 16, {255, 0, 0, 255}},
    {16, 32, {0, 255, 0, 255}},
    {32, 32, {255, 255, 0, 255}},
    // 17-19: cyan through EXTRA, clipped by the viewport and scissor.
    {34.5f, 4.5f, {0, 0, 0, 255}},
    {94.5f, 4.5f, {0, 0, 0, 255}},
    {34.5f, 64.5f, {0, 0, 0, 255}},
    // 20-22: magenta through the small viewport.
    {0, 0, {255, 0, 255, 255}},
    {64, 0, {255, 0, 255, 255}},
    {0, 32, {255, 0, 255, 255}},
    // 23-25: non-indexed ID triangle.
    {16, 0, {0, 0, 0, 0}},
    {24, 0, {0, 0, 0, 0}},
    {16, 8, {0, 0, 0, 0}},
    // 26-28: indexed ID triangle.
    {24, 8, {0, 0, 0, 0}},
    {32, 8, {0, 0, 0, 0}},
    {24, 16, {0, 0, 0, 0}},
};
constexpr UINT VertexCount = UINT(std::size(Vertices));

constexpr Instance Instances[] = {
    {0, 0, 0.5f}, {0, 0, 0.5f}, {0, 16, 0.5f}, {100, 100, 0.5f}};

constexpr UINT16 Indices16[] = {7, 7, 0, 1, 2, 3, 8, 9, 10, 9};
constexpr UINT32 Indices32[] = {17, 18, 19};

// Like stock WARP, SV_VertexID excludes StartVertexLocation and, for indexed
// draws, is the fetched index without BaseVertexLocation; SV_InstanceID counts
// from zero regardless of StartInstanceLocation.
constexpr UINT FirstIdsVertex = 0;
constexpr UINT SecondIdsVertex = 8;

Color unorm(const UINT8 (&Value)[4]) {
  return {Value[0] / 255.0, Value[1] / 255.0, Value[2] / 255.0,
          Value[3] / 255.0};
}

ScreenVertex project(const Vertex &V, const Instance &I, const Extra &E,
                     UINT InstanceID, const D3D12_VIEWPORT &Viewport) {
  double PX = double(V.X) + I.X, PY = double(V.Y) + I.Y;
  double NX = PX / 32.0 - 1.0, NY = 1.0 - PY / 16.0;
  ScreenVertex Result;
  Result.X = Viewport.TopLeftX + (NX * 0.5 + 0.5) * Viewport.Width;
  Result.Y = Viewport.TopLeftY + (0.5 - NY * 0.5) * Viewport.Height;
  Result.Value = unorm(V.Color);
  for (unsigned C = 0; C < 4; ++C)
    Result.Value[C] += E.Value[C];
  Result.Value[1] += InstanceID;
  for (double &C : Result.Value)
    C = std::min(std::max(C, 0.0), 1.0);
  return Result;
}

Rect viewportRect(const D3D12_VIEWPORT &Viewport) {
  return {LONG(Viewport.TopLeftX), LONG(Viewport.TopLeftY),
          LONG(Viewport.TopLeftX + Viewport.Width),
          LONG(Viewport.TopLeftY + Viewport.Height)};
}

void fill(Image &Target, const Rect &Area, const float (&Value)[4]) {
  for (LONG Y = Area.Top; Y < Area.Bottom; ++Y)
    for (LONG X = Area.Left; X < Area.Right; ++X)
      Target.set(UINT(X), UINT(Y), {Value[0], Value[1], Value[2], Value[3]},
                 false);
}

void drawList(Image &Target, const UINT *VertexIndices, UINT Count,
              const Extra *Extras, UINT InstanceCount, UINT StartInstance,
              const D3D12_VIEWPORT &Viewport, const Rect &Scissor, bool Flat) {
  Rect Bounds = intersect(intersect(FullRect, Scissor), viewportRect(Viewport));
  for (UINT I = 0; I < InstanceCount; ++I)
    for (UINT T = 0; T + 2 < Count; T += 3) {
      std::array<ScreenVertex, 3> Tri;
      for (unsigned K = 0; K < 3; ++K) {
        UINT Index = VertexIndices[T + K];
        Tri[K] = project(Vertices[Index], Instances[StartInstance + I],
                         Extras[Index], I, Viewport);
      }
      rasterize(Target, Tri, Bounds, Flat);
    }
}

void idsTriangle(Image &Target, UINT First, UINT VertexID, UINT InstanceID) {
  std::array<ScreenVertex, 3> Tri;
  for (unsigned K = 0; K < 3; ++K) {
    const Vertex &V = Vertices[First + K];
    Tri[K] = {V.X, V.Y, {VertexID / 255.0, InstanceID / 255.0, 0.0, 1.0}};
  }
  rasterize(Target, Tri, FullRect, true);
}

Image expectedImage(const std::vector<Extra> &Extras) {
  Image Result;
  fill(Result, FullRect, ClearColor);
  for (const auto &R : ClearRects)
    fill(Result, {R.left, R.top, R.right, R.bottom}, RectColor);
  // Draw A: DrawInstanced(6, 2, 3, 1).
  const UINT ListA[] = {3, 4, 5, 6, 7, 8};
  drawList(Result, ListA, 6, Extras.data(), 2, 1, FullViewport, FullRect, true);
  // Draw B: strip DrawIndexedInstanced(4, 1, 2, 13, 0).
  const UINT StripB[] = {13, 14, 15, 15, 14, 16};
  drawList(Result, StripB, 6, Extras.data(), 1, 0, FullViewport, FullRect,
           false);
  // Draw C: 32-bit indexed list with a narrower scissor.
  const UINT ListC[] = {17, 18, 19};
  drawList(Result, ListC, 3, Extras.data(), 1, 0, FullViewport, ScissorC, true);
  // Draw D: DrawInstanced(3, 1, 20, 0) through the small viewport.
  const UINT ListD[] = {20, 21, 22};
  drawList(Result, ListD, 3, Extras.data(), 1, 0, SmallViewport, FullRect,
           true);
  // Draw E: system values from the provoking (first) vertex.
  idsTriangle(Result, 23, FirstIdsVertex, 0);
  idsTriangle(Result, 26, SecondIdsVertex, 1);
  return Result;
}

double halfToFloat(UINT16 Value) {
  int Exponent = (Value >> 10) & 0x1f;
  int Mantissa = Value & 0x3ff;
  double Sign = (Value & 0x8000) ? -1.0 : 1.0;
  if (Exponent == 0)
    return Sign * std::ldexp(Mantissa, -24);
  if (Exponent == 31)
    return Mantissa ? NAN : Sign * INFINITY;
  return Sign * std::ldexp(Mantissa + 1024, Exponent - 25);
}

struct TargetFormat {
  const char *Name;
  DXGI_FORMAT Format;
  UINT Bytes;
  bool NullDesc;
};

constexpr TargetFormat TargetFormats[] = {
    {"R8G8B8A8_UNORM", DXGI_FORMAT_R8G8B8A8_UNORM, 4, true},
    {"B8G8R8A8_UNORM", DXGI_FORMAT_B8G8R8A8_UNORM, 4, false},
    {"R16G16B16A16_FLOAT", DXGI_FORMAT_R16G16B16A16_FLOAT, 8, false},
    {"R32G32B32A32_FLOAT", DXGI_FORMAT_R32G32B32A32_FLOAT, 16, true}};

Color readTexel(const TargetFormat &Format, const unsigned char *Texel) {
  switch (Format.Format) {
  case DXGI_FORMAT_R8G8B8A8_UNORM:
    return {Texel[0] / 255.0, Texel[1] / 255.0, Texel[2] / 255.0,
            Texel[3] / 255.0};
  case DXGI_FORMAT_B8G8R8A8_UNORM:
    return {Texel[2] / 255.0, Texel[1] / 255.0, Texel[0] / 255.0,
            Texel[3] / 255.0};
  case DXGI_FORMAT_R16G16B16A16_FLOAT: {
    UINT16 Values[4];
    std::memcpy(Values, Texel, sizeof(Values));
    return {halfToFloat(Values[0]), halfToFloat(Values[1]),
            halfToFloat(Values[2]), halfToFloat(Values[3])};
  }
  default: {
    float Values[4];
    std::memcpy(Values, Texel, sizeof(Values));
    return {Values[0], Values[1], Values[2], Values[3]};
  }
  }
}

bool matches(const TargetFormat &Format, const Color &Want, const Color &Got,
             bool Interpolated) {
  for (unsigned C = 0; C < 4; ++C) {
    double Tolerance;
    if (Format.Bytes == 4)
      Tolerance = (Interpolated ? 1.01 : 0.51) / 255.0;
    else if (Format.Bytes == 8)
      Tolerance = Interpolated ? 2e-3 : 1e-3;
    else
      Tolerance = Interpolated ? 1e-4 : 1e-6;
    if (!(std::fabs(Want[C] - Got[C]) <= Tolerance))
      return false;
  }
  return true;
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
                     D3D12_RESOURCE_STATES State, ComPtr<ID3D12Resource> &Out) {
  D3D12_HEAP_PROPERTIES Properties{Heap};
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Desc.Width = Size;
  Desc.Height = 1;
  Desc.DepthOrArraySize = 1;
  Desc.MipLevels = 1;
  Desc.SampleDesc.Count = 1;
  Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  return Device->CreateCommittedResource(&Properties, D3D12_HEAP_FLAG_NONE,
                                         &Desc, State, nullptr,
                                         IID_PPV_ARGS(&Out));
}

HRESULT createPipeline(ID3D12Device *Device, ID3D12RootSignature *Root,
                       D3D12_SHADER_BYTECODE VS, D3D12_SHADER_BYTECODE PS,
                       const D3D12_INPUT_ELEMENT_DESC *Elements,
                       UINT ElementCount, DXGI_FORMAT Format,
                       ComPtr<ID3D12PipelineState> &Pipeline) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc{};
  Desc.pRootSignature = Root;
  Desc.VS = VS;
  Desc.PS = PS;
  Desc.BlendState.RenderTarget[0].RenderTargetWriteMask =
      D3D12_COLOR_WRITE_ENABLE_ALL;
  Desc.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_ONE;
  Desc.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_ZERO;
  Desc.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
  Desc.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
  Desc.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ZERO;
  Desc.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
  Desc.BlendState.RenderTarget[0].LogicOp = D3D12_LOGIC_OP_NOOP;
  Desc.SampleMask = UINT_MAX;
  Desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  Desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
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
  Desc.InputLayout = {Elements, ElementCount};
  Desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  Desc.NumRenderTargets = 1;
  Desc.RTVFormats[0] = Format;
  Desc.SampleDesc.Count = 1;
  return Device->CreateGraphicsPipelineState(&Desc, IID_PPV_ARGS(&Pipeline));
}

HRESULT renderFormat(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                     ID3D12RootSignature *Root,
                     const D3D12_SHADER_BYTECODE (&Shaders)[4],
                     const TargetFormat &Format) {
  const D3D12_INPUT_ELEMENT_DESC Elements[] = {
      {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0,
       D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
      {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, D3D12_APPEND_ALIGNED_ELEMENT,
       D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
      {"OFFSET", 0, DXGI_FORMAT_R32G32B32_FLOAT, 1, 0,
       D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1},
      {"EXTRA", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 2, 0,
       D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
  const D3D12_INPUT_ELEMENT_DESC IdsElements[] = {
      {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0,
       D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
  ComPtr<ID3D12PipelineState> Pipeline, IdsPipeline;
  HRESULT Result =
      check("CreateGraphicsPipelineState",
            createPipeline(Device, Root, Shaders[0], Shaders[1], Elements,
                           UINT(std::size(Elements)), Format.Format, Pipeline));
  if (SUCCEEDED(Result))
    Result = check("CreateGraphicsPipelineState(ids)",
                   createPipeline(Device, Root, Shaders[2], Shaders[3],
                                  IdsElements, 1, Format.Format, IdsPipeline));
  if (FAILED(Result))
    return Result;

  std::vector<Extra> Extras(VertexCount);
  for (UINT I = 17; I < 20; ++I)
    Extras[I] = {{0.0f, 1.0f, 1.0f, 0.0f}};
  constexpr UINT InstanceOffset = 1024, ExtraOffset = 2048,
                 Index16Offset = 3072, Index32Offset = 3328, UploadSize = 4096;
  ComPtr<ID3D12Resource> Upload, Target, Readback;
  Result = check("Create upload buffer",
                 createBuffer(Device, D3D12_HEAP_TYPE_UPLOAD, UploadSize,
                              D3D12_RESOURCE_STATE_GENERIC_READ, Upload));
  if (FAILED(Result))
    return Result;
  unsigned char *Mapped = nullptr;
  D3D12_RANGE Empty{0, 0};
  Result = check("Map upload buffer",
                 Upload->Map(0, &Empty, reinterpret_cast<void **>(&Mapped)));
  if (FAILED(Result))
    return Result;
  std::memcpy(Mapped, Vertices, sizeof(Vertices));
  std::memcpy(Mapped + InstanceOffset, Instances, sizeof(Instances));
  std::memcpy(Mapped + ExtraOffset, Extras.data(),
              Extras.size() * sizeof(Extra));
  std::memcpy(Mapped + Index16Offset, Indices16, sizeof(Indices16));
  std::memcpy(Mapped + Index32Offset, Indices32, sizeof(Indices32));
  Upload->Unmap(0, nullptr);

  D3D12_HEAP_PROPERTIES Default{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC TargetDesc{};
  TargetDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  TargetDesc.Width = TargetWidth;
  TargetDesc.Height = TargetHeight;
  TargetDesc.DepthOrArraySize = 1;
  TargetDesc.MipLevels = 1;
  TargetDesc.Format = Format.Format;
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
    D3D12_DESCRIPTOR_HEAP_DESC HeapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2};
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
                                             Allocator.Get(), Pipeline.Get(),
                                             IID_PPV_ARGS(&List)));
  if (FAILED(Result))
    return Result;

  // Slot 1 is the view the draws use; slot 0 holds a stale view that the
  // second creation must not disturb.
  D3D12_CPU_DESCRIPTOR_HANDLE RTV = Heap->GetCPUDescriptorHandleForHeapStart();
  RTV.ptr +=
      Device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  if (Format.NullDesc) {
    Device->CreateRenderTargetView(Target.Get(), nullptr, RTV);
  } else {
    D3D12_RENDER_TARGET_VIEW_DESC ViewDesc{};
    ViewDesc.Format = Format.Format;
    ViewDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    Device->CreateRenderTargetView(Target.Get(), &ViewDesc, RTV);
  }
  Device->CreateRenderTargetView(Target.Get(), nullptr,
                                 Heap->GetCPUDescriptorHandleForHeapStart());

  D3D12_GPU_VIRTUAL_ADDRESS Base = Upload->GetGPUVirtualAddress();
  D3D12_VERTEX_BUFFER_VIEW Buffers[] = {
      {Base, UINT(sizeof(Vertices)), sizeof(Vertex)},
      {Base + InstanceOffset, UINT(sizeof(Instances)), sizeof(Instance)},
      {Base + ExtraOffset, UINT(Extras.size() * sizeof(Extra)), sizeof(Extra)}};
  D3D12_INDEX_BUFFER_VIEW Index16{Base + Index16Offset, UINT(sizeof(Indices16)),
                                  DXGI_FORMAT_R16_UINT};
  D3D12_INDEX_BUFFER_VIEW Index32{Base + Index32Offset, UINT(sizeof(Indices32)),
                                  DXGI_FORMAT_R32_UINT};
  D3D12_RECT Full{0, 0, LONG(TargetWidth), LONG(TargetHeight)};
  D3D12_RECT Narrow{ScissorC.Left, ScissorC.Top, ScissorC.Right,
                    ScissorC.Bottom};

  List->SetGraphicsRootSignature(Root);
  List->ClearRenderTargetView(RTV, ClearColor, 0, nullptr);
  List->ClearRenderTargetView(RTV, RectColor, UINT(std::size(ClearRects)),
                              ClearRects);
  List->OMSetRenderTargets(1, &RTV, FALSE, nullptr);
  List->RSSetViewports(1, &FullViewport);
  List->RSSetScissorRects(1, &Full);
  List->IASetVertexBuffers(0, UINT(std::size(Buffers)), Buffers);
  List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  List->DrawInstanced(6, 2, 3, 1);
  List->IASetIndexBuffer(&Index16);
  List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
  List->DrawIndexedInstanced(4, 1, 2, 13, 0);
  List->IASetIndexBuffer(&Index32);
  List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  List->RSSetScissorRects(1, &Narrow);
  List->DrawIndexedInstanced(3, 1, 0, 0, 0);
  List->RSSetScissorRects(1, &Full);
  List->RSSetViewports(1, &SmallViewport);
  List->DrawInstanced(3, 1, 20, 0);
  List->RSSetViewports(1, &FullViewport);
  List->SetPipelineState(IdsPipeline.Get());
  List->DrawInstanced(3, 1, 23, 2);
  List->IASetIndexBuffer(&Index16);
  List->DrawIndexedInstanced(3, 2, 6, 18, 5);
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
  Queue->ExecuteCommandLists(1, Lists);
  Result = waitForQueue(Device, Queue);
  if (FAILED(Result))
    return Result;
  Result = check("Device health", Device->GetDeviceRemovedReason());
  if (FAILED(Result))
    return Result;

  unsigned char *Pixels = nullptr;
  D3D12_RANGE ReadRange{0, SIZE_T(ReadbackSize)};
  Result =
      check("Map readback",
            Readback->Map(0, &ReadRange, reinterpret_cast<void **>(&Pixels)));
  if (FAILED(Result))
    return Result;
  Image Expected = expectedImage(Extras);
  unsigned Mismatches = 0;
  for (UINT Y = 0; Y < TargetHeight; ++Y)
    for (UINT X = 0; X < TargetWidth; ++X) {
      Color Got = readTexel(Format, Pixels + Footprint.Offset +
                                        Y * Footprint.Footprint.RowPitch +
                                        X * Format.Bytes);
      const Color &Want = Expected.Pixels[Y * TargetWidth + X];
      if (matches(Format, Want, Got,
                  Expected.Interpolated[Y * TargetWidth + X]))
        continue;
      if (++Mismatches <= 16)
        std::fprintf(stderr,
                     "%s pixel (%u,%u): got (%.4f %.4f %.4f %.4f) expected "
                     "(%.4f %.4f %.4f %.4f)\n",
                     Format.Name, X, Y, Got[0], Got[1], Got[2], Got[3], Want[0],
                     Want[1], Want[2], Want[3]);
    }
  D3D12_RANGE Written{0, 0};
  Readback->Unmap(0, &Written);
  if (Mismatches) {
    std::fprintf(stderr, "%s: %u mismatched pixels\n", Format.Name, Mismatches);
    return E_FAIL;
  }
  std::printf("Graphics first triangle %s PASS\n", Format.Name);
  return S_OK;
}
} // namespace

HRESULT
exerciseGraphicsFirstTriangle(ID3D12Device *Device,
                              const D3D12_SHADER_BYTECODE (&Shaders)[4]) {
  D3D12_ROOT_SIGNATURE_DESC RootDesc{};
  RootDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
  ComPtr<ID3DBlob> Blob, Error;
  HRESULT Result =
      check("Serialize graphics root",
            D3D12SerializeRootSignature(&RootDesc, D3D_ROOT_SIGNATURE_VERSION_1,
                                        &Blob, &Error));
  ComPtr<ID3D12RootSignature> Root;
  if (SUCCEEDED(Result))
    Result = check("CreateRootSignature",
                   Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                               Blob->GetBufferSize(),
                                               IID_PPV_ARGS(&Root)));
  D3D12_COMMAND_QUEUE_DESC QueueDesc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  ComPtr<ID3D12CommandQueue> Queue;
  if (SUCCEEDED(Result))
    Result =
        check("CreateCommandQueue",
              Device->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&Queue)));
  if (FAILED(Result))
    return Result;
  UINT Passed = 0;
  for (const auto &Format : TargetFormats) {
    if (FAILED(renderFormat(Device, Queue.Get(), Root.Get(), Shaders, Format)))
      continue;
    ++Passed;
  }
  if (Passed != std::size(TargetFormats))
    return check("Graphics first triangle", E_FAIL);
  std::printf("Graphics first triangle: %u formats PASS\n", Passed);
  return S_OK;
}

HRESULT
compileGraphicsFirstTriangleDXBC(const wchar_t *Path,
                                 std::vector<unsigned char> (&Storage)[4],
                                 D3D12_SHADER_BYTECODE (&Shaders)[4]) {
  constexpr const char *Entries[] = {"VSMain", "PSMain", "IdsVSMain",
                                     "IdsPSMain"};
  constexpr const char *Profiles[] = {"vs_5_0", "ps_5_0", "vs_5_0", "ps_5_0"};
  for (unsigned I = 0; I < 4; ++I) {
    ComPtr<ID3DBlob> Code, Errors;
    HRESULT Result = D3DCompileFromFile(Path, nullptr, nullptr, Entries[I],
                                        Profiles[I], 0, 0, &Code, &Errors);
    if (FAILED(Result)) {
      if (Errors)
        std::fprintf(stderr, "%s\n",
                     static_cast<const char *>(Errors->GetBufferPointer()));
      return check("D3DCompileFromFile", Result);
    }
    auto *Bytes = static_cast<const unsigned char *>(Code->GetBufferPointer());
    Storage[I].assign(Bytes, Bytes + Code->GetBufferSize());
    Shaders[I] = {Storage[I].data(), Storage[I].size()};
  }
  return S_OK;
}

HRESULT exerciseGraphicsFormatSupport(ID3D12Device *Device) {
  struct Case {
    DXGI_FORMAT Format;
    bool RenderTarget;
    bool VertexBuffer;
    bool IndexBuffer;
    bool DepthStencil;
  };
  // The formats the owned driver claims; stock WARP reports the same bits.
  // The DDI has no depth-stencil bit: the runtime derives the public one.
  constexpr Case Claimed[] = {
      {DXGI_FORMAT_R8G8B8A8_UNORM, true, true, false, false},
      {DXGI_FORMAT_B8G8R8A8_UNORM, true, false, false, false},
      {DXGI_FORMAT_R16G16B16A16_FLOAT, true, false, false, false},
      {DXGI_FORMAT_R32G32B32A32_FLOAT, true, true, false, false},
      {DXGI_FORMAT_R32G32B32_FLOAT, false, true, false, false},
      {DXGI_FORMAT_R32G32_FLOAT, false, true, false, false},
      {DXGI_FORMAT_R16_UINT, false, false, true, false},
      {DXGI_FORMAT_R32_UINT, false, false, true, false},
      {DXGI_FORMAT_D16_UNORM, false, false, false, true},
      {DXGI_FORMAT_D24_UNORM_S8_UINT, false, false, false, true},
      {DXGI_FORMAT_D32_FLOAT, false, false, false, true},
      {DXGI_FORMAT_D32_FLOAT_S8X24_UINT, false, false, false, true}};
  // Every render-target format, whether it blends, and whether it takes
  // output-merger logic ops; other formats report none of the three bits.
  // Video formats go unchecked here; the video-render-targets mode checks
  // the AYUV, NV12, P010 and P016 render targets on both drivers. The
  // runtime withholds every R9G9B9E5 and A4B4G4R4 driver bit beyond sampling
  // from the owned driver, so those two may also report none of the three.
  struct TargetCase {
    DXGI_FORMAT Format;
    bool Blendable;
    bool LogicOp;
  };
  constexpr TargetCase Targets[] = {
      {DXGI_FORMAT_R32G32B32A32_FLOAT, true, false},
      {DXGI_FORMAT_R32G32B32A32_UINT, false, true},
      {DXGI_FORMAT_R32G32B32A32_SINT, false, false},
      {DXGI_FORMAT_R32G32B32_FLOAT, true, false},
      {DXGI_FORMAT_R32G32B32_UINT, false, true},
      {DXGI_FORMAT_R32G32B32_SINT, false, false},
      {DXGI_FORMAT_R16G16B16A16_FLOAT, true, false},
      {DXGI_FORMAT_R16G16B16A16_UNORM, true, false},
      {DXGI_FORMAT_R16G16B16A16_UINT, false, true},
      {DXGI_FORMAT_R16G16B16A16_SNORM, true, false},
      {DXGI_FORMAT_R16G16B16A16_SINT, false, false},
      {DXGI_FORMAT_R32G32_FLOAT, true, false},
      {DXGI_FORMAT_R32G32_UINT, false, true},
      {DXGI_FORMAT_R32G32_SINT, false, false},
      {DXGI_FORMAT_R10G10B10A2_UNORM, true, false},
      {DXGI_FORMAT_R10G10B10A2_UINT, false, true},
      {DXGI_FORMAT_R11G11B10_FLOAT, true, false},
      {DXGI_FORMAT_R8G8B8A8_UNORM, true, false},
      {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, true, false},
      {DXGI_FORMAT_R8G8B8A8_UINT, false, true},
      {DXGI_FORMAT_R8G8B8A8_SNORM, true, false},
      {DXGI_FORMAT_R8G8B8A8_SINT, false, false},
      {DXGI_FORMAT_R16G16_FLOAT, true, false},
      {DXGI_FORMAT_R16G16_UNORM, true, false},
      {DXGI_FORMAT_R16G16_UINT, false, true},
      {DXGI_FORMAT_R16G16_SNORM, true, false},
      {DXGI_FORMAT_R16G16_SINT, false, false},
      {DXGI_FORMAT_R32_FLOAT, true, false},
      {DXGI_FORMAT_R32_UINT, false, true},
      {DXGI_FORMAT_R32_SINT, false, false},
      {DXGI_FORMAT_R8G8_UNORM, true, false},
      {DXGI_FORMAT_R8G8_UINT, false, true},
      {DXGI_FORMAT_R8G8_SNORM, true, false},
      {DXGI_FORMAT_R8G8_SINT, false, false},
      {DXGI_FORMAT_R16_FLOAT, true, false},
      {DXGI_FORMAT_R16_UNORM, true, false},
      {DXGI_FORMAT_R16_UINT, false, true},
      {DXGI_FORMAT_R16_SNORM, true, false},
      {DXGI_FORMAT_R16_SINT, false, false},
      {DXGI_FORMAT_R8_UNORM, true, false},
      {DXGI_FORMAT_R8_UINT, false, true},
      {DXGI_FORMAT_R8_SNORM, true, false},
      {DXGI_FORMAT_R8_SINT, false, false},
      {DXGI_FORMAT_A8_UNORM, true, false},
      {DXGI_FORMAT_R9G9B9E5_SHAREDEXP, true, false},
      {DXGI_FORMAT_B5G6R5_UNORM, true, false},
      {DXGI_FORMAT_B5G5R5A1_UNORM, true, false},
      {DXGI_FORMAT_B8G8R8A8_UNORM, true, false},
      {DXGI_FORMAT_B8G8R8X8_UNORM, true, false},
      {DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, true, false},
      {DXGI_FORMAT_B8G8R8X8_UNORM_SRGB, true, false},
      {DXGI_FORMAT_B4G4R4A4_UNORM, true, false},
      {DXGI_FORMAT_A4B4G4R4_UNORM, true, false}};
  auto Video = [](UINT Value) {
    return Value >= DXGI_FORMAT_AYUV && Value <= DXGI_FORMAT_P8;
  };
  HRESULT Result = S_OK;
  for (UINT Value = 1; Value <= DXGI_FORMAT_A4B4G4R4_UNORM; ++Value) {
    if (Value > DXGI_FORMAT_B4G4R4A4_UNORM &&
        Value != DXGI_FORMAT_A4B4G4R4_UNORM)
      continue;
    auto Format = static_cast<DXGI_FORMAT>(Value);
    D3D12_FEATURE_DATA_FORMAT_SUPPORT Support{Format};
    if (FAILED(Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,
                                           &Support, sizeof(Support))))
      Support.Support1 = D3D12_FORMAT_SUPPORT1_NONE;
    bool RT = Support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET;
    bool VB = Support.Support1 & D3D12_FORMAT_SUPPORT1_IA_VERTEX_BUFFER;
    bool IB = Support.Support1 & D3D12_FORMAT_SUPPORT1_IA_INDEX_BUFFER;
    bool DS = Support.Support1 & D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL;
    const Case *Found = nullptr;
    for (const auto &C : Claimed)
      if (C.Format == Format)
        Found = &C;
    Case Want = Found ? *Found : Case{Format, false, false, false, false};
    // The runtime ORs in feature-level-required bits whatever the driver
    // reports, so both drivers must report at least the claimed set;
    // WarpCompilerDDITests pins the owned driver bits exactly.
    bool Good = (!Want.RenderTarget || RT) && (!Want.VertexBuffer || VB) &&
                (!Want.IndexBuffer || IB) && DS == Want.DepthStencil;
    if (!Good) {
      std::fprintf(stderr,
                   "Format %u: render target %d vertex %d index %d depth %d, "
                   "expected %d %d %d %d\n",
                   Value, RT, VB, IB, DS, Want.RenderTarget, Want.VertexBuffer,
                   Want.IndexBuffer, Want.DepthStencil);
      Result = E_FAIL;
    }
    if (Video(Value))
      continue;
    const TargetCase *Target = nullptr;
    for (const auto &C : Targets)
      if (C.Format == Format)
        Target = &C;
    bool Blend = Support.Support1 & D3D12_FORMAT_SUPPORT1_BLENDABLE;
    bool Logic =
        Support.Support2 & D3D12_FORMAT_SUPPORT2_OUTPUT_MERGER_LOGIC_OP;
    bool Gated = Value == DXGI_FORMAT_R9G9B9E5_SHAREDEXP ||
                 Value == DXGI_FORMAT_A4B4G4R4_UNORM;
    if ((RT != bool(Target) || Blend != (Target && Target->Blendable) ||
         Logic != (Target && Target->LogicOp)) &&
        !(Gated && !RT && !Blend && !Logic)) {
      std::fprintf(stderr,
                   "Format %u: render target %d blendable %d logic op %d, "
                   "expected %d %d %d\n",
                   Value, RT, Blend, Logic, bool(Target),
                   Target && Target->Blendable, Target && Target->LogicOp);
      Result = E_FAIL;
    }
  }
  if (FAILED(Result))
    return check("Graphics format support", Result);
  std::printf("Graphics format support: %zu claimed formats and %zu render "
              "targets PASS\n",
              std::size(Claimed), std::size(Targets));
  return S_OK;
}
