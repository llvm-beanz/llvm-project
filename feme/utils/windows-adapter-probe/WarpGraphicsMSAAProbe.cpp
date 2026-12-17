//===- WarpGraphicsMSAAProbe.cpp - Multisampling probe cases --------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Public-API checks of multisampling, shared by the owned and stock WARP
// probes: per-sample coverage at the D3D standard sample positions, sample
// masks, SV_Coverage, alpha-to-coverage, sample-rate shading, centroid and
// EvaluateAttribute* interpolation, per-sample depth and stencil, resolves,
// multisample copies, forced sample counts, multisample lines,
// programmable sample positions and multisample format support. Every
// sample of a multisample texture is read back through a compute shader's
// Texture2DMS loads. Expected values come from analytic models: 8-bit
// subpixel snapping with the top-left rule evaluated at each sample
// position, and barycentric interpolation at the D3D evaluation point.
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
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

bool isGraphicsMSAAMode(const wchar_t *Mode);
HRESULT exerciseGraphicsMSAA(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                             const wchar_t *Mode, const wchar_t *Prefix);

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
constexpr Color White{1, 1, 1, 1};
// A channel the oracle does not check.
constexpr float Any = std::numeric_limits<float>::quiet_NaN();

struct Vertex {
  float P[4];
  Color C;
  Color A;
};

constexpr D3D12_INPUT_ELEMENT_DESC Elements[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0,
     D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16,
     D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"ATTR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 32,
     D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};

// A vertex at 32x32 viewport pixel coordinates (X, Y) with w = 1. ATTR
// defaults to the screen position, so interpolating it yields the point of
// evaluation.
Vertex at(double X, double Y, const Color &C = White, float Z = 0.5f) {
  Vertex V{};
  V.P[0] = float(X / 16.0 - 1.0);
  V.P[1] = float(1.0 - Y / 16.0);
  V.P[2] = Z;
  V.P[3] = 1.0f;
  V.C = C;
  V.A = {float(X), float(Y), 0.0f, 1.0f};
  return V;
}

std::vector<Vertex> fullscreen(const Color &C = White, float Z = 0.5f) {
  return {at(0, 0, C, Z),  at(32, 0, C, Z), at(0, 32, C, Z),
          at(0, 32, C, Z), at(32, 0, C, Z), at(32, 32, C, Z)};
}

// The screen position of a vertex through the full 32x32 viewport, in
// single precision like the rasterizer.
std::array<double, 2> screenOf(const Vertex &V) {
  float X = V.P[0] / V.P[3], Y = V.P[1] / V.P[3];
  return {double(X * 16.0f + 16.0f), double(Y * -16.0f + 16.0f)};
}

struct Fixed {
  std::int64_t X, Y;
};

Fixed snap(const std::array<double, 2> &P) {
  return {std::int64_t(std::nearbyint(P[0] * 256.0)),
          std::int64_t(std::nearbyint(P[1] * 256.0))};
}

using Triangle = std::array<Fixed, 3>;

Triangle snapped(const Vertex &A, const Vertex &B, const Vertex &C) {
  return {snap(screenOf(A)), snap(screenOf(B)), snap(screenOf(C))};
}

std::vector<Triangle> triangles(const std::vector<Vertex> &V) {
  std::vector<Triangle> Out;
  for (size_t I = 0; I + 2 < V.size(); I += 3)
    Out.push_back(snapped(V[I], V[I + 1], V[I + 2]));
  return Out;
}

// Whether the snapped triangle covers the point (X, Y), in 1/256 pixels,
// under the top-left rule. Zero-area triangles cover nothing.
bool coversPoint(Triangle V, std::int64_t X, std::int64_t Y) {
  auto Edge = [](const Fixed &A, const Fixed &B, std::int64_t X,
                 std::int64_t Y) {
    return (B.X - A.X) * (Y - A.Y) - (B.Y - A.Y) * (X - A.X);
  };
  std::int64_t Area = Edge(V[0], V[1], V[2].X, V[2].Y);
  if (Area == 0)
    return false;
  if (Area < 0)
    std::swap(V[1], V[2]);
  for (unsigned I = 0; I < 3; ++I) {
    const Fixed &A = V[I], &B = V[(I + 1) % 3];
    std::int64_t E = Edge(A, B, X, Y);
    std::int64_t DX = B.X - A.X, DY = B.Y - A.Y;
    bool TopLeft = (DY == 0 && DX > 0) || DY < 0;
    if (E < 0 || (E == 0 && !TopLeft))
      return false;
  }
  return true;
}

// Sample offsets from the pixel center in 1/16 pixels.
using Offset = std::array<int, 2>;
using Pattern = std::vector<Offset>;

Pattern standardPattern(UINT Count) {
  switch (Count) {
  case 1:
    return {{0, 0}};
  case 2:
    return {{4, 4}, {-4, -4}};
  case 4:
    return {{-2, -6}, {6, -2}, {-6, 2}, {2, 6}};
  case 8:
    return {{1, -3}, {-1, 3},  {5, 1}, {-3, -5},
            {-5, 5}, {-7, -1}, {3, 7}, {7, -7}};
  case 16:
    return {{1, 1},  {-1, -3}, {-3, 2}, {4, -1}, {-5, -2}, {2, 5},
            {5, 3},  {3, -5},  {-2, 6}, {0, -7}, {-4, -6}, {-6, 4},
            {-8, 0}, {7, -4},  {6, 7},  {-7, -8}};
  default:
    return {};
  }
}

// Per-pixel sample positions: one pattern for every pixel, or four for the
// pixels of each 2x2 quad in the order (0,0), (1,0), (0,1), (1,1).
struct Positions {
  std::vector<Pattern> Pixels;
  explicit Positions(Pattern P) : Pixels{std::move(P)} {}
  Positions(std::vector<Pattern> P) : Pixels(std::move(P)) {}
  const Pattern &at(UINT X, UINT Y) const {
    return Pixels.size() == 1 ? Pixels[0] : Pixels[(Y & 1) * 2 + (X & 1)];
  }
  UINT count() const { return UINT(Pixels[0].size()); }
  std::array<double, 2> point(UINT X, UINT Y, UINT S) const {
    const Offset &O = at(X, Y)[S];
    return {X + 0.5 + O[0] / 16.0, Y + 0.5 + O[1] / 16.0};
  }
};

bool coversSample(const Triangle &T, const Positions &P, UINT X, UINT Y,
                  UINT S) {
  const Offset &O = P.at(X, Y)[S];
  return coversPoint(T, std::int64_t(X) * 256 + 128 + O[0] * 16,
                     std::int64_t(Y) * 256 + 128 + O[1] * 16);
}

UINT coverageMask(const Triangle &T, const Positions &P, UINT X, UINT Y) {
  UINT Mask = 0;
  for (UINT S = 0; S < P.count(); ++S)
    Mask |= UINT(coversSample(T, P, X, Y, S)) << S;
  return Mask;
}

double randomCoordinate(std::mt19937 &Rng) {
  // Pixel centers, corners and sample rows exercise the tie rules.
  int Whole = int(Rng() % 32);
  int Fraction;
  switch (Rng() % 4) {
  case 0:
    Fraction = 0;
    break;
  case 1:
    Fraction = 128 + 16 * (int(Rng() % 17) - 8);
    break;
  default:
    Fraction = int(Rng() % 256);
    break;
  }
  return Whole + Fraction / 256.0;
}

std::vector<Vertex> randomTriangles(std::mt19937 &Rng, unsigned Count) {
  std::vector<Vertex> V;
  for (unsigned I = 0; I < Count * 3; ++I)
    V.push_back(at(randomCoordinate(Rng), randomCoordinate(Rng)));
  return V;
}

// Samples read back from a multisample texture: Values[(Y * 32 + X) * N + S].
struct Samples {
  std::vector<unsigned char> Bytes;
  UINT Count = 1;
  Color color(UINT X, UINT Y, UINT S) const {
    Color Value;
    std::memcpy(&Value, Bytes.data() + ((Y * Size + X) * Count + S) * 16, 16);
    return Value;
  }
  std::array<std::uint32_t, 4> uints(UINT X, UINT Y, UINT S) const {
    std::array<std::uint32_t, 4> Value;
    std::memcpy(&Value, Bytes.data() + ((Y * Size + X) * Count + S) * 16, 16);
    return Value;
  }
};

using SampleOracle = std::function<std::optional<Color>(UINT, UINT, UINT)>;

// Stock interpolates attributes in fixed point, within about 1/1024 of the
// exact plane value at the sample position.
constexpr float AttributeTolerance = 2e-3f;

bool same(const Color &Want, const Color &Got, float Tolerance) {
  for (unsigned C = 0; C < 4; ++C)
    if (!std::isnan(Want[C]) &&
        !(std::fabs(Want[C] - Got[C]) <=
          Tolerance * std::max(1.0f, std::fabs(Want[C]))))
      return false;
  return true;
}

HRESULT compareSamples(const std::string &Name, const Samples &Got,
                       const SampleOracle &Want, float Tolerance = 1e-5f) {
  unsigned Mismatches = 0;
  for (UINT Y = 0; Y < Size; ++Y)
    for (UINT X = 0; X < Size; ++X)
      for (UINT S = 0; S < Got.Count; ++S) {
        auto W = Want(X, Y, S);
        if (!W)
          continue;
        Color G = Got.color(X, Y, S);
        if (!same(*W, G, Tolerance) && ++Mismatches <= 8)
          std::fprintf(stderr,
                       "%s (%u,%u) sample %u: got (%.6f %.6f %.6f %.6f) "
                       "expected (%.6f %.6f %.6f %.6f)\n",
                       Name.c_str(), X, Y, S, G[0], G[1], G[2], G[3], (*W)[0],
                       (*W)[1], (*W)[2], (*W)[3]);
      }
  if (Mismatches) {
    std::fprintf(stderr, "%s: %u mismatched samples\n", Name.c_str(),
                 Mismatches);
    return E_FAIL;
  }
  return S_OK;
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
  return check("Wait for multisample queue", Result);
}

struct Context {
  ID3D12Device *Device = nullptr;
  ID3D12CommandQueue *Queue = nullptr;
  // Input layout with root UAV u0; descriptor table t0, root UAV u0 and one
  // root constant b0.
  ComPtr<ID3D12RootSignature> Root, DumpRoot;
  std::map<std::wstring, ComPtr<ID3D12PipelineState>> Dumps;
  std::wstring Prefix;
  std::deque<std::vector<unsigned char>> Blobs;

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

  HRESULT dumpPipeline(const wchar_t *Entry, ID3D12PipelineState *&Out) {
    auto &Slot = Dumps[Entry];
    if (!Slot) {
      D3D12_COMPUTE_PIPELINE_STATE_DESC Desc{};
      Desc.pRootSignature = DumpRoot.Get();
      HRESULT Result = shader(Entry, Desc.CS);
      if (SUCCEEDED(Result))
        Result = check(
            "Create dump pipeline",
            Device->CreateComputePipelineState(&Desc, IID_PPV_ARGS(&Slot)));
      if (FAILED(Result))
        return Result;
    }
    Out = Slot.Get();
    return S_OK;
  }
};

HRESULT createRoots(Context &Ctx) {
  auto Create = [&](const D3D12_ROOT_SIGNATURE_DESC &Desc,
                    ComPtr<ID3D12RootSignature> &Root) {
    ComPtr<ID3DBlob> Blob, Error;
    HRESULT Result =
        check("Serialize multisample root",
              D3D12SerializeRootSignature(&Desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                          &Blob, &Error));
    if (FAILED(Result))
      return Result;
    return check("Create multisample root",
                 Ctx.Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                                 Blob->GetBufferSize(),
                                                 IID_PPV_ARGS(&Root)));
  };
  D3D12_ROOT_PARAMETER UAV{};
  UAV.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  UAV.Descriptor = {0, 0};
  UAV.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  D3D12_ROOT_SIGNATURE_DESC Desc{};
  Desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
  Desc.NumParameters = 1;
  Desc.pParameters = &UAV;
  HRESULT Result = Create(Desc, Ctx.Root);
  D3D12_DESCRIPTOR_RANGE Range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
  D3D12_ROOT_PARAMETER Params[3]{};
  Params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  Params[0].DescriptorTable = {1, &Range};
  Params[1] = UAV;
  Params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  Params[2].Constants = {0, 0, 1};
  D3D12_ROOT_SIGNATURE_DESC DumpDesc{};
  DumpDesc.NumParameters = 3;
  DumpDesc.pParameters = Params;
  if (SUCCEEDED(Result))
    Result = Create(DumpDesc, Ctx.DumpRoot);
  return Result;
}

D3D12_RASTERIZER_DESC rasterState() {
  D3D12_RASTERIZER_DESC Desc{};
  Desc.FillMode = D3D12_FILL_MODE_SOLID;
  Desc.CullMode = D3D12_CULL_MODE_NONE;
  Desc.DepthClipEnable = TRUE;
  return Desc;
}

D3D12_DEPTH_STENCIL_DESC depthState() {
  D3D12_DEPTH_STENCIL_DESC Desc{};
  Desc.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
  Desc.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                    D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
  Desc.BackFace = Desc.FrontFace;
  return Desc;
}

struct Shape {
  const wchar_t *VS = L"PlainVS";
  const wchar_t *PS = L"ColorPS";
  // DXGI_FORMAT_UNKNOWN renders without a render target.
  DXGI_FORMAT Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
  UINT Samples = 4;
  UINT Quality = 0;
  UINT SampleMask = UINT_MAX;
  bool AlphaToCoverage = false;
  bool Additive = false;
  D3D12_PRIMITIVE_TOPOLOGY_TYPE Type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  D3D12_RASTERIZER_DESC Raster = rasterState();
  DXGI_FORMAT DepthFormat = DXGI_FORMAT_UNKNOWN;
  D3D12_DEPTH_STENCIL_DESC Depth = depthState();
};

HRESULT createPipeline(Context &Ctx, const Shape &S,
                       ComPtr<ID3D12PipelineState> &Pipeline) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc{};
  Desc.pRootSignature = Ctx.Root.Get();
  HRESULT Result = Ctx.shader(S.VS, Desc.VS);
  if (SUCCEEDED(Result))
    Result = Ctx.shader(S.PS, Desc.PS);
  if (FAILED(Result))
    return Result;
  Desc.BlendState.AlphaToCoverageEnable = S.AlphaToCoverage;
  auto &Blend = Desc.BlendState.RenderTarget[0];
  Blend.BlendEnable = S.Additive;
  Blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  Blend.SrcBlend = Blend.SrcBlendAlpha = D3D12_BLEND_ONE;
  Blend.DestBlend = Blend.DestBlendAlpha =
      S.Additive ? D3D12_BLEND_ONE : D3D12_BLEND_ZERO;
  Blend.BlendOp = Blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
  Blend.LogicOp = D3D12_LOGIC_OP_NOOP;
  Desc.SampleMask = S.SampleMask;
  Desc.RasterizerState = S.Raster;
  Desc.DepthStencilState = S.Depth;
  Desc.DSVFormat = S.DepthFormat;
  Desc.InputLayout = {Elements, UINT(std::size(Elements))};
  Desc.PrimitiveTopologyType = S.Type;
  Desc.NumRenderTargets = S.Format != DXGI_FORMAT_UNKNOWN;
  Desc.RTVFormats[0] = S.Format;
  Desc.SampleDesc = {S.Samples, S.Quality};
  return check(
      "Create multisample pipeline",
      Ctx.Device->CreateGraphicsPipelineState(&Desc, IID_PPV_ARGS(&Pipeline)));
}

// One recorded command list with its descriptor heaps, uploads and
// readbacks.
class Frame {
public:
  explicit Frame(Context &Ctx) : Ctx(Ctx) {}

  HRESULT begin() {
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
    D3D12_DESCRIPTOR_HEAP_DESC RTVDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 8};
    D3D12_DESCRIPTOR_HEAP_DESC DSVDesc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 4};
    D3D12_DESCRIPTOR_HEAP_DESC SRVDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16,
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
    if (FAILED(Result))
      return Result;
    ID3D12DescriptorHeap *Heaps[] = {SRVs.Get()};
    List->SetDescriptorHeaps(1, Heaps);
    List->SetGraphicsRootSignature(Ctx.Root.Get());
    viewport();
    return S_OK;
  }

  void viewport(const D3D12_RECT &Scissor = {0, 0, LONG(Size), LONG(Size)}) {
    D3D12_VIEWPORT VP{0, 0, Size, Size, 0, 1};
    List->RSSetViewports(1, &VP);
    List->RSSetScissorRects(1, &Scissor);
  }

  HRESULT texture(DXGI_FORMAT Format, UINT Samples, D3D12_RESOURCE_FLAGS Flags,
                  D3D12_RESOURCE_STATES State, ComPtr<ID3D12Resource> &Out,
                  const D3D12_CLEAR_VALUE *Clear = nullptr, UINT Quality = 0) {
    D3D12_HEAP_PROPERTIES Default{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC Desc{};
    Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    Desc.Width = Size;
    Desc.Height = Size;
    Desc.DepthOrArraySize = 1;
    Desc.MipLevels = 1;
    Desc.Format = Format;
    Desc.SampleDesc = {Samples, Quality};
    Desc.Flags = Flags;
    HRESULT Result = check("Create multisample texture",
                           Ctx.Device->CreateCommittedResource(
                               &Default, D3D12_HEAP_FLAG_NONE, &Desc, State,
                               Clear, IID_PPV_ARGS(&Out)));
    if (SUCCEEDED(Result))
      Keep.push_back(Out);
    return Result;
  }

  // A render target of \p Samples samples, cleared to \p Clear and bound.
  HRESULT target(DXGI_FORMAT Format, UINT Samples, ComPtr<ID3D12Resource> &Out,
                 const Color &Clear = {0, 0, 0, 0},
                 const D3D12_CPU_DESCRIPTOR_HANDLE *DSV = nullptr) {
    HRESULT Result =
        texture(Format, Samples, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                D3D12_RESOURCE_STATE_RENDER_TARGET, Out);
    if (FAILED(Result))
      return Result;
    D3D12_CPU_DESCRIPTOR_HANDLE Handle = rtv(Out.Get(), Format, Samples);
    List->ClearRenderTargetView(Handle, Clear.data(), 0, nullptr);
    List->OMSetRenderTargets(1, &Handle, FALSE, DSV);
    return S_OK;
  }

  D3D12_CPU_DESCRIPTOR_HANDLE rtv(ID3D12Resource *Resource, DXGI_FORMAT Format,
                                  UINT Samples) {
    D3D12_CPU_DESCRIPTOR_HANDLE Handle =
        RTVs->GetCPUDescriptorHandleForHeapStart();
    Handle.ptr +=
        SIZE_T(NextRTV++) * Ctx.Device->GetDescriptorHandleIncrementSize(
                                D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_RENDER_TARGET_VIEW_DESC View{};
    View.Format = Format;
    View.ViewDimension = Samples > 1 ? D3D12_RTV_DIMENSION_TEXTURE2DMS
                                     : D3D12_RTV_DIMENSION_TEXTURE2D;
    Ctx.Device->CreateRenderTargetView(Resource, &View, Handle);
    return Handle;
  }

  D3D12_CPU_DESCRIPTOR_HANDLE dsv(ID3D12Resource *Resource, DXGI_FORMAT Format,
                                  UINT Samples) {
    D3D12_CPU_DESCRIPTOR_HANDLE Handle =
        DSVs->GetCPUDescriptorHandleForHeapStart();
    Handle.ptr +=
        SIZE_T(NextDSV++) * Ctx.Device->GetDescriptorHandleIncrementSize(
                                D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    D3D12_DEPTH_STENCIL_VIEW_DESC View{};
    View.Format = Format;
    View.ViewDimension = Samples > 1 ? D3D12_DSV_DIMENSION_TEXTURE2DMS
                                     : D3D12_DSV_DIMENSION_TEXTURE2D;
    Ctx.Device->CreateDepthStencilView(Resource, &View, Handle);
    return Handle;
  }

  void barrier(ID3D12Resource *Resource, D3D12_RESOURCE_STATES Before,
               D3D12_RESOURCE_STATES After) {
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Transition = {Resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          Before, After};
    List->ResourceBarrier(1, &Barrier);
  }

  HRESULT
  draw(ID3D12PipelineState *Pipeline, const std::vector<Vertex> &Vertices,
       D3D_PRIMITIVE_TOPOLOGY Topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST) {
    ComPtr<ID3D12Resource> Upload;
    UINT64 Bytes = Vertices.size() * sizeof(Vertex);
    HRESULT Result =
        check("Create vertex upload",
              createBuffer(Ctx.Device, D3D12_HEAP_TYPE_UPLOAD,
                           std::max<UINT64>(Bytes, 4),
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
    if (Pipeline)
      List->SetPipelineState(Pipeline);
    List->IASetPrimitiveTopology(Topology);
    List->IASetVertexBuffers(0, 1, &View);
    List->DrawInstanced(UINT(Vertices.size()), 1, 0, 0);
    Keep.push_back(Upload);
    return S_OK;
  }

  // Records a compute copy of every sample of \p Resource, which must be in
  // the non-pixel shader resource state, through \p Entry.
  HRESULT dump(ID3D12Resource *Resource, DXGI_FORMAT Format, UINT Count,
               Samples &Out, const wchar_t *Entry = L"DumpCS",
               UINT ArraySize = 0) {
    ID3D12PipelineState *Pipeline = nullptr;
    HRESULT Result = Ctx.dumpPipeline(Entry, Pipeline);
    UINT64 Bytes = UINT64(Size) * Size * Count * 16;
    ComPtr<ID3D12Resource> Buffer;
    if (SUCCEEDED(Result))
      Result = check("Create dump buffer",
                     createBuffer(Ctx.Device, D3D12_HEAP_TYPE_DEFAULT, Bytes,
                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS, Buffer,
                                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
    if (FAILED(Result))
      return Result;
    Keep.push_back(Buffer);
    UINT Increment = Ctx.Device->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE CPU =
        SRVs->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE GPU =
        SRVs->GetGPUDescriptorHandleForHeapStart();
    CPU.ptr += SIZE_T(NextSRV) * Increment;
    GPU.ptr += UINT64(NextSRV++) * Increment;
    D3D12_SHADER_RESOURCE_VIEW_DESC View{};
    View.Format = Format;
    View.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
    if (ArraySize) {
      View.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
      View.Texture2DMSArray.ArraySize = ArraySize;
    }
    View.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    Ctx.Device->CreateShaderResourceView(Resource, &View, CPU);
    List->SetComputeRootSignature(Ctx.DumpRoot.Get());
    List->SetPipelineState(Pipeline);
    List->SetComputeRootDescriptorTable(0, GPU);
    List->SetComputeRootUnorderedAccessView(1, Buffer->GetGPUVirtualAddress());
    List->SetComputeRoot32BitConstant(2, Count, 0);
    List->Dispatch(Size / 8, Size / 8, 1);
    barrier(Buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_COPY_SOURCE);
    Out.Count = Count;
    return readBuffer(Buffer.Get(), Bytes, Out.Bytes);
  }

  HRESULT readBuffer(ID3D12Resource *Source, UINT64 Bytes,
                     std::vector<unsigned char> &Out) {
    Readback Entry;
    HRESULT Result =
        check("Create readback",
              createBuffer(Ctx.Device, D3D12_HEAP_TYPE_READBACK, Bytes,
                           D3D12_RESOURCE_STATE_COPY_DEST, Entry.Buffer));
    if (FAILED(Result))
      return Result;
    List->CopyBufferRegion(Entry.Buffer.Get(), 0, Source, 0, Bytes);
    Entry.RowBytes = Bytes;
    Entry.Rows = 1;
    Entry.Footprint.Footprint.RowPitch = UINT(Bytes);
    Entry.Out = &Out;
    Reads.push_back(std::move(Entry));
    return S_OK;
  }

  // Records a copy of single-sample \p Source, in the copy-source state,
  // into tightly packed rows.
  HRESULT readTexture(ID3D12Resource *Source, std::vector<unsigned char> &Out) {
    D3D12_RESOURCE_DESC Desc = Source->GetDesc();
    Readback Entry;
    UINT64 Total = 0;
    Ctx.Device->GetCopyableFootprints(&Desc, 0, 1, 0, &Entry.Footprint,
                                      &Entry.Rows, &Entry.RowBytes, &Total);
    HRESULT Result =
        check("Create readback",
              createBuffer(Ctx.Device, D3D12_HEAP_TYPE_READBACK, Total,
                           D3D12_RESOURCE_STATE_COPY_DEST, Entry.Buffer));
    if (FAILED(Result))
      return Result;
    D3D12_TEXTURE_COPY_LOCATION Dst{Entry.Buffer.Get(),
                                    D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    Dst.PlacedFootprint = Entry.Footprint;
    D3D12_TEXTURE_COPY_LOCATION Src{Source,
                                    D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
    Entry.Out = &Out;
    Reads.push_back(std::move(Entry));
    return S_OK;
  }

  HRESULT submit() {
    HRESULT Result = check("Close multisample list", List->Close());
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
      Entry.Out->resize(size_t(Entry.RowBytes * Entry.Rows));
      for (UINT Y = 0; Y < Entry.Rows; ++Y)
        std::memcpy(Entry.Out->data() + Y * Entry.RowBytes,
                    Bytes + Entry.Footprint.Offset +
                        UINT64(Y) * Entry.Footprint.Footprint.RowPitch,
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
  std::vector<ComPtr<ID3D12Resource>> Keep;

private:
  struct Readback {
    ComPtr<ID3D12Resource> Buffer;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT Footprint{};
    UINT Rows = 0;
    UINT64 RowBytes = 0;
    std::vector<unsigned char> *Out = nullptr;
  };
  std::vector<Readback> Reads;
  UINT NextRTV = 0, NextDSV = 0, NextSRV = 0;
};

// Draws \p Vertices with \p S into a cleared R32G32B32A32_FLOAT target of
// S.Samples samples and reads every sample back.
HRESULT
render(Context &Ctx, const Shape &S, const std::vector<Vertex> &Vertices,
       Samples &Out, const Color &Clear = {0, 0, 0, 0},
       const std::function<HRESULT(Frame &)> &Setup = {},
       D3D_PRIMITIVE_TOPOLOGY Topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST) {
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createPipeline(Ctx, S, Pipeline);
  Frame F(Ctx);
  ComPtr<ID3D12Resource> Target;
  if (SUCCEEDED(Result))
    Result = F.begin();
  if (SUCCEEDED(Result))
    Result = F.target(S.Format, S.Samples, Target, Clear);
  if (SUCCEEDED(Result))
    F.List->SetPipelineState(Pipeline.Get());
  if (SUCCEEDED(Result) && Setup)
    Result = Setup(F);
  if (SUCCEEDED(Result))
    Result = F.draw(nullptr, Vertices, Topology);
  if (SUCCEEDED(Result)) {
    F.barrier(Target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
              D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Result = F.dump(Target.Get(), S.Format, S.Samples, Out);
  }
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}

std::string named(const char *Base, UINT Samples) {
  return std::string(Base) + " " + std::to_string(Samples) + "x";
}

// The number of triangles covering each enabled sample.
SampleOracle countOracle(const std::vector<Vertex> &V, const Positions &P,
                         UINT Mask = UINT_MAX) {
  auto Tris = triangles(V);
  return [Tris, P, Mask](UINT X, UINT Y, UINT S) -> std::optional<Color> {
    float N = 0;
    if ((Mask >> S) & 1)
      for (const auto &T : Tris)
        N += coversSample(T, P, X, Y, S);
    return Color{N, N, N, N};
  };
}

constexpr UINT AllCounts[] = {2, 4, 8, 16};

//===----------------------------------------------------------------------===//
// msaa-coverage
//===----------------------------------------------------------------------===//

// WARP's alpha-to-coverage dither in 1/256ths, indexed by
// [(y >> 1) & 3][(x >> 1) & 3][(y & 1) * 2 + (x & 1)]. Sample i survives
// when alpha exceeds (dither + 2i + 1) / 2N.
constexpr int Dither[4][4][4] = {{{-189, 3, 99, -93},
                                  {-141, 51, 147, -45},
                                  {-177, 15, 111, -81},
                                  {-129, 63, 159, -33}},
                                 {{-117, 75, 171, -21},
                                  {-165, 27, 123, -69},
                                  {-105, 87, 183, -9},
                                  {-153, 39, 135, -57}},
                                 {{-171, 21, 117, -75},
                                  {-123, 69, 165, -27},
                                  {-183, 9, 105, -87},
                                  {-135, 57, 153, -39}},
                                 {{-99, 93, 189, -3},
                                  {-147, 45, 141, -51},
                                  {-111, 81, 177, -15},
                                  {-159, 33, 129, -63}}};

UINT alphaCoverage(float Alpha, UINT N, UINT X, UINT Y) {
  double D = Dither[(Y >> 1) & 3][(X >> 1) & 3][(Y & 1) * 2 + (X & 1)] / 256.0;
  UINT Mask = 0;
  for (UINT S = 0; S < N; ++S)
    if (Alpha > (D + 2.0 * S + 1.0) / (2.0 * N))
      Mask |= 1u << S;
  return Mask;
}

HRESULT exerciseCoverage(Context &Ctx) {
  HRESULT Result = S_OK;
  for (UINT N : AllCounts) {
    Positions P(standardPattern(N));
    std::mt19937 Rng(N * 7919);
    auto V = randomTriangles(Rng, 12);
    for (UINT Mask : {UINT_MAX, 0xA5A5A5A5u}) {
      Shape S;
      S.Samples = N;
      S.Additive = true;
      S.SampleMask = Mask;
      Samples Got;
      Result = render(Ctx, S, V, Got);
      if (SUCCEEDED(Result))
        Result = compareSamples(
            named(Mask == UINT_MAX ? "coverage" : "coverage sample mask", N),
            Got, countOracle(V, P, Mask));
      if (FAILED(Result))
        return Result;
    }
  }
  pass("msaa per-sample coverage and sample mask", Result);

  // SV_Coverage input: each covered sample stores the pixel's coverage.
  for (UINT N : AllCounts) {
    Positions P(standardPattern(N));
    std::mt19937 Rng(N * 31);
    auto V = randomTriangles(Rng, 1);
    for (UINT Mask : {UINT_MAX, 0x5555u}) {
      Shape S;
      S.Samples = N;
      S.PS = L"CoverageInPS";
      S.SampleMask = Mask;
      Samples Got;
      Result = render(Ctx, S, V, Got);
      auto T = triangles(V)[0];
      UINT Enabled = Mask & ((1u << N) - 1);
      if (SUCCEEDED(Result))
        Result = compareSamples(
            named(Mask == UINT_MAX ? "coverage input" : "masked coverage input",
                  N),
            Got, [&](UINT X, UINT Y, UINT Sm) -> std::optional<Color> {
              UINT Covered = coverageMask(T, P, X, Y);
              // The input coverage excludes samples the sample mask disables.
              UINT Input = Covered & Enabled;
              if (!(Input >> Sm & 1))
                return Color{0, 0, 0, 0};
              return Color{float(Input), 0, 0, 1};
            });
      if (FAILED(Result))
        return Result;
    }
  }
  pass("msaa coverage input", Result);

  // SV_Coverage output masks the written samples.
  for (UINT N : AllCounts) {
    Positions P(standardPattern(N));
    std::mt19937 Rng(N * 131);
    auto V = randomTriangles(Rng, 1);
    UINT Written = 0x96696996u & ((1u << N) - 1);
    for (auto &Vtx : V)
      Vtx.A[0] = float(Written | (1u << N));
    Shape S;
    S.Samples = N;
    S.PS = L"CoverageOutPS";
    Samples Got;
    Result = render(Ctx, S, V, Got);
    auto T = triangles(V)[0];
    if (SUCCEEDED(Result))
      Result = compareSamples(
          named("coverage output", N), Got, [&](UINT X, UINT Y, UINT Sm) {
            bool On = (Written >> Sm & 1) && coversSample(T, P, X, Y, Sm);
            return std::optional<Color>(On ? White : Color{0, 0, 0, 0});
          });
    if (FAILED(Result))
      return Result;
  }
  pass("msaa coverage output", Result);

  // Alpha-to-coverage over a 4x4 grid of 8x8 tiles, one alpha per tile. No
  // alpha (2i + 1) / 32 ties a threshold: every dither is odd in 1/256ths.
  for (UINT N : AllCounts) {
    Shape S;
    S.Samples = N;
    S.AlphaToCoverage = true;
    ComPtr<ID3D12PipelineState> Pipeline;
    Result = createPipeline(Ctx, S, Pipeline);
    Frame F(Ctx);
    ComPtr<ID3D12Resource> Target;
    if (SUCCEEDED(Result))
      Result = F.begin();
    if (SUCCEEDED(Result))
      Result = F.target(S.Format, N, Target);
    auto AlphaOf = [](UINT X, UINT Y) {
      return float(2 * ((Y / 8) * 4 + X / 8) + 1) / 32.0f;
    };
    for (UINT Tile = 0; Tile < 16 && SUCCEEDED(Result); ++Tile) {
      LONG TX = LONG(Tile % 4) * 8, TY = LONG(Tile / 4) * 8;
      F.viewport({TX, TY, TX + 8, TY + 8});
      Result = F.draw(Pipeline.Get(),
                      fullscreen({1, 1, 1, AlphaOf(UINT(TX), UINT(TY))}));
    }
    Samples Got;
    if (SUCCEEDED(Result)) {
      F.barrier(Target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      Result = F.dump(Target.Get(), S.Format, N, Got);
    }
    if (SUCCEEDED(Result))
      Result = F.submit();
    if (SUCCEEDED(Result))
      Result =
          compareSamples(named("alpha to coverage", N), Got,
                         [&](UINT X, UINT Y, UINT Sm) -> std::optional<Color> {
                           float Alpha = AlphaOf(X, Y);
                           if (alphaCoverage(Alpha, N, X, Y) >> Sm & 1)
                             return Color{1, 1, 1, Alpha};
                           return Color{0, 0, 0, 0};
                         });
    if (FAILED(Result))
      return Result;
  }
  return pass("msaa alpha to coverage", Result);
}

//===----------------------------------------------------------------------===//
// msaa-shading
//===----------------------------------------------------------------------===//

// Barycentric interpolation of the screen-position attribute is the point
// itself, so each oracle names the D3D evaluation point.
Color pointColor(const std::array<double, 2> &P) {
  return {float(P[0]), float(P[1]), 0.0f, 1.0f};
}

HRESULT exerciseShading(Context &Ctx) {
  HRESULT Result = S_OK;
  constexpr Color Clear{-1, -1, -1, -1};
  for (UINT N : {2u, 4u, 8u, 16u}) {
    Positions P(standardPattern(N));
    // A sliver with every coverage pattern along its edges.
    std::vector<Vertex> V = {at(1.3, 2.1), at(30.7, 9.45), at(6.2, 29.8)};
    auto T = triangles(V)[0];
    auto Centered = [&](UINT X, UINT Y) {
      return std::array<double, 2>{X + 0.5, Y + 0.5};
    };
    auto Centroid = [&](UINT X, UINT Y) {
      UINT Mask = coverageMask(T, P, X, Y), All = (1u << N) - 1;
      if (Mask == All)
        return Centered(X, Y);
      UINT First = 0;
      while (!(Mask >> First & 1))
        ++First;
      return P.point(X, Y, First);
    };
    struct Case {
      const char *Name;
      const wchar_t *PS;
      const wchar_t *VS;
      std::function<std::optional<Color>(UINT, UINT, UINT)> Want;
    };
    std::vector<Case> Cases = {
        {"sample index", L"IndexPS", L"PlainVS",
         [&](UINT, UINT, UINT S) {
           return std::optional<Color>(Color{float(S), Any, Any, 1});
         }},
        {"sample interpolation", L"SamplePS", L"FullVS",
         [&](UINT X, UINT Y, UINT S) {
           return std::optional<Color>(pointColor(P.point(X, Y, S)));
         }},
        {"center interpolation", L"LinearPS", L"FullVS",
         [&](UINT X, UINT Y, UINT) {
           return std::optional<Color>(pointColor(Centered(X, Y)));
         }},
        {"centroid interpolation", L"CentroidPS", L"FullVS",
         [&](UINT X, UINT Y, UINT) {
           return std::optional<Color>(pointColor(Centroid(X, Y)));
         }},
        {"evaluate at sample", L"EvalSamplePS", L"PlainVS",
         [&](UINT X, UINT Y, UINT) {
           return std::optional<Color>(pointColor(P.point(X, Y, 1)));
         }},
        {"evaluate centroid", L"EvalCentroidPS", L"PlainVS",
         [&](UINT X, UINT Y, UINT) {
           return std::optional<Color>(pointColor(Centroid(X, Y)));
         }},
        {"evaluate snapped", L"EvalSnappedPS", L"PlainVS",
         [&](UINT X, UINT Y, UINT) {
           return std::optional<Color>(
               pointColor({X + 0.5 + 3 / 16.0, Y + 0.5 - 5 / 16.0}));
         }},
    };
    for (const auto &C : Cases) {
      Shape S;
      S.Samples = N;
      S.VS = C.VS;
      S.PS = C.PS;
      Samples Got;
      Result = render(Ctx, S, V, Got, Clear);
      if (SUCCEEDED(Result))
        Result = compareSamples(
            named(C.Name, N), Got,
            [&](UINT X, UINT Y, UINT Sm) -> std::optional<Color> {
              if (!coversSample(T, P, X, Y, Sm))
                return Clear;
              return C.Want(X, Y, Sm);
            },
            AttributeTolerance);
      if (FAILED(Result))
        return Result;
    }
  }
  return pass("msaa sample-rate shading and evaluation", Result);
}

//===----------------------------------------------------------------------===//
// msaa-resolve
//===----------------------------------------------------------------------===//

struct ResolveFormat {
  DXGI_FORMAT Format;
  UINT Bytes;
  const char *Name;
};

constexpr std::array<std::uint8_t, 4> SampleBytes[] = {
    {0x00, 0x40, 0xff, 0x10}, {0x7f, 0x41, 0x00, 0x20},
    {0xff, 0x3f, 0x80, 0x31}, {0x01, 0xc0, 0x81, 0x40},
    {0x10, 0x20, 0x30, 0x40}, {0x22, 0x44, 0x66, 0x88},
    {0xee, 0xdd, 0xcc, 0xbb}, {0x05, 0x0a, 0x0f, 0x14},
    {0x9a, 0x9b, 0x9c, 0x9d}, {0x3c, 0x5a, 0x78, 0x96},
    {0xfe, 0x01, 0xfd, 0x02}, {0x80, 0x80, 0x80, 0x80},
    {0x11, 0x33, 0x55, 0x77}, {0x60, 0x70, 0x90, 0xa0},
    {0xc3, 0xd2, 0xe1, 0xf0}, {0x0c, 0x0d, 0x0e, 0x0f}};
constexpr std::array<std::uint8_t, 4> TriangleBytes{0xb4, 0x2d, 0x5f, 0xe7};

Color unorm(const std::array<std::uint8_t, 4> &B) {
  return {B[0] / 255.0f, B[1] / 255.0f, B[2] / 255.0f, B[3] / 255.0f};
}

float halfToFloat(std::uint16_t H) {
  std::uint32_t Sign = (H >> 15) & 1, Exp = (H >> 10) & 31, Man = H & 1023;
  float V;
  if (Exp == 0)
    V = std::ldexp(float(Man), -24);
  else if (Exp == 31)
    V = Man ? std::numeric_limits<float>::quiet_NaN()
            : std::numeric_limits<float>::infinity();
  else
    V = std::ldexp(float(Man | 1024), int(Exp) - 25);
  return Sign ? -V : V;
}

// The texel value of \p Format at \p Bytes as floats.
Color decode(DXGI_FORMAT Format, const unsigned char *Bytes) {
  Color C{};
  switch (Format) {
  case DXGI_FORMAT_R32G32B32A32_FLOAT:
    std::memcpy(C.data(), Bytes, 16);
    break;
  case DXGI_FORMAT_R16G16B16A16_FLOAT:
    for (unsigned I = 0; I < 4; ++I) {
      std::uint16_t H;
      std::memcpy(&H, Bytes + I * 2, 2);
      C[I] = halfToFloat(H);
    }
    break;
  case DXGI_FORMAT_R9G9B9E5_SHAREDEXP: {
    std::uint32_t V;
    std::memcpy(&V, Bytes, 4);
    for (unsigned I = 0; I < 3; ++I)
      C[I] = std::ldexp(float((V >> (9 * I)) & 511), int(V >> 27) - 24);
    C[3] = 1.0f;
    break;
  }
  default:
    for (unsigned I = 0; I < 4; ++I)
      C[I] = float(Bytes[I]);
    break;
  }
  return C;
}

HRESULT exerciseResolve(Context &Ctx) {
  constexpr UINT N = 4;
  Positions P(standardPattern(N));
  std::vector<Vertex> Tri = {at(2.2, 3.1), at(29.6, 11.3), at(9.4, 28.7)};
  auto T = triangles(Tri)[0];
  // The per-sample colors: one per sample, then a triangle on top.
  auto SampleColor = [&](UINT X, UINT Y, UINT S) {
    return coversSample(T, P, X, Y, S) ? TriangleBytes : SampleBytes[S];
  };
  const ResolveFormat Formats[] = {
      {DXGI_FORMAT_R32G32B32A32_FLOAT, 16, "R32G32B32A32_FLOAT"},
      {DXGI_FORMAT_R16G16B16A16_FLOAT, 8, "R16G16B16A16_FLOAT"},
      {DXGI_FORMAT_R9G9B9E5_SHAREDEXP, 4, "R9G9B9E5_SHAREDEXP"},
      {DXGI_FORMAT_R8G8B8A8_UNORM, 4, "R8G8B8A8_UNORM"},
      {DXGI_FORMAT_B8G8R8A8_UNORM, 4, "B8G8R8A8_UNORM"},
      {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 4, "R8G8B8A8_UNORM_SRGB"}};
  HRESULT Result = S_OK;
  for (const auto &Fmt : Formats) {
    // R9G9B9E5 has no alpha (it reads 1) and rounds every channel to a
    // mantissa step of its largest one, 2^-9 for these colors.
    bool Shared = Fmt.Format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
    bool Float = Fmt.Format == DXGI_FORMAT_R32G32B32A32_FLOAT ||
                 Fmt.Format == DXGI_FORMAT_R16G16B16A16_FLOAT || Shared;
    bool SRGB = Fmt.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    bool BGRA = Fmt.Format == DXGI_FORMAT_B8G8R8A8_UNORM;
    // Floats store byte values divided by 255; sRGB stores linear colors
    // whose encodings are the bytes, so every format holds the same bytes.
    auto Linear = [&](const std::array<std::uint8_t, 4> &B) {
      Color C = unorm(B);
      if (SRGB)
        for (unsigned I = 0; I < 3; ++I)
          C[I] = C[I] <= 0.04045f ? C[I] / 12.92f
                                  : std::pow((C[I] + 0.055f) / 1.055f, 2.4f);
      if (BGRA)
        std::swap(C[0], C[2]);
      return C;
    };
    Shape S;
    S.Format = Fmt.Format;
    S.Samples = N;
    std::vector<ComPtr<ID3D12PipelineState>> Masked(N);
    ComPtr<ID3D12PipelineState> Full;
    for (UINT Sm = 0; Sm < N && SUCCEEDED(Result); ++Sm) {
      S.SampleMask = 1u << Sm;
      Result = createPipeline(Ctx, S, Masked[Sm]);
    }
    S.SampleMask = UINT_MAX;
    if (SUCCEEDED(Result))
      Result = createPipeline(Ctx, S, Full);
    Frame F(Ctx);
    ComPtr<ID3D12Resource> Source, Average, Region, Minimum, Maximum, Copy,
        Decompressed;
    if (SUCCEEDED(Result))
      Result = F.begin();
    if (SUCCEEDED(Result))
      Result = F.target(Fmt.Format, N, Source);
    for (UINT Sm = 0; Sm < N && SUCCEEDED(Result); ++Sm)
      Result = F.draw(Masked[Sm].Get(), fullscreen(Linear(SampleBytes[Sm])));
    if (SUCCEEDED(Result)) {
      auto Colored = Tri;
      for (auto &Vtx : Colored)
        Vtx.C = Linear(TriangleBytes);
      Result = F.draw(Full.Get(), Colored);
    }
    const Color RegionClear{0.25f, 0.5f, 0.75f, 1.0f};
    auto Single = [&](ComPtr<ID3D12Resource> &Out,
                      const Color &Clear = {0, 0, 0, 0}) {
      HRESULT R = F.target(Fmt.Format, 1, Out, Clear);
      if (SUCCEEDED(R))
        F.barrier(Out.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                  D3D12_RESOURCE_STATE_RESOLVE_DEST);
      return R;
    };
    if (SUCCEEDED(Result))
      Result = Single(Average);
    if (SUCCEEDED(Result))
      Result = Single(Region, RegionClear);
    if (SUCCEEDED(Result) && Float)
      Result = Single(Minimum);
    if (SUCCEEDED(Result) && Float)
      Result = Single(Maximum);
    ComPtr<ID3D12GraphicsCommandList1> List1;
    if (SUCCEEDED(Result))
      Result = check("Query command list 1", F.List.As(&List1));
    D3D12_RECT Rect{4, 6, 20, 18};
    constexpr UINT DstX = 8, DstY = 2;
    if (SUCCEEDED(Result)) {
      F.barrier(Source.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
      F.List->ResolveSubresource(Average.Get(), 0, Source.Get(), 0, Fmt.Format);
      List1->ResolveSubresourceRegion(Region.Get(), 0, DstX, DstY, Source.Get(),
                                      0, &Rect, Fmt.Format,
                                      D3D12_RESOLVE_MODE_AVERAGE);
      if (Float) {
        List1->ResolveSubresourceRegion(Minimum.Get(), 0, 0, 0, Source.Get(), 0,
                                        nullptr, Fmt.Format,
                                        D3D12_RESOLVE_MODE_MIN);
        List1->ResolveSubresourceRegion(Maximum.Get(), 0, 0, 0, Source.Get(), 0,
                                        nullptr, Fmt.Format,
                                        D3D12_RESOLVE_MODE_MAX);
      }
      // Multisample copies: CopyResource and a decompressing resolve.
      Result = F.texture(Fmt.Format, N, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                         D3D12_RESOURCE_STATE_COPY_DEST, Copy);
    }
    if (SUCCEEDED(Result))
      Result = F.texture(Fmt.Format, N, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                         D3D12_RESOURCE_STATE_RESOLVE_DEST, Decompressed);
    std::vector<unsigned char> AverageBytes, RegionBytes, MinBytes, MaxBytes;
    Samples SourceSamples, CopySamples, DecompressedSamples;
    if (SUCCEEDED(Result)) {
      List1->ResolveSubresourceRegion(Decompressed.Get(), 0, 0, 0, Source.Get(),
                                      0, nullptr, Fmt.Format,
                                      D3D12_RESOLVE_MODE_DECOMPRESS);
      F.barrier(Source.Get(), D3D12_RESOURCE_STATE_RESOLVE_SOURCE,
                D3D12_RESOURCE_STATE_COPY_SOURCE);
      F.List->CopyResource(Copy.Get(), Source.Get());
      F.barrier(Source.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      F.barrier(Copy.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      F.barrier(Decompressed.Get(), D3D12_RESOURCE_STATE_RESOLVE_DEST,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      for (auto *R :
           {Average.Get(), Region.Get(), Minimum.Get(), Maximum.Get()})
        if (R)
          F.barrier(R, D3D12_RESOURCE_STATE_RESOLVE_DEST,
                    D3D12_RESOURCE_STATE_COPY_SOURCE);
      Result = F.dump(Source.Get(), Fmt.Format, N, SourceSamples);
    }
    if (SUCCEEDED(Result))
      Result = F.dump(Copy.Get(), Fmt.Format, N, CopySamples);
    if (SUCCEEDED(Result))
      Result = F.dump(Decompressed.Get(), Fmt.Format, N, DecompressedSamples);
    if (SUCCEEDED(Result))
      Result = F.readTexture(Average.Get(), AverageBytes);
    if (SUCCEEDED(Result))
      Result = F.readTexture(Region.Get(), RegionBytes);
    if (SUCCEEDED(Result) && Float)
      Result = F.readTexture(Minimum.Get(), MinBytes);
    if (SUCCEEDED(Result) && Float)
      Result = F.readTexture(Maximum.Get(), MaxBytes);
    if (SUCCEEDED(Result))
      Result = F.submit();
    if (FAILED(Result))
      return Result;
    std::string Name = Fmt.Name;
    // The stored samples, as shader loads return them.
    auto Loaded = [&](UINT X, UINT Y, UINT Sm) {
      Color C = unorm(SampleColor(X, Y, Sm));
      if (BGRA)
        std::swap(C[0], C[2]);
      if (SRGB)
        C = Linear(SampleColor(X, Y, Sm));
      if (Shared)
        C[3] = 1.0f;
      return C;
    };
    float LoadTolerance = Fmt.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 1e-3f
                          : SRGB                                       ? 1e-3f
                          : Shared                                     ? 2e-3f
                                                                       : 1e-5f;
    Result = compareSamples(
        Name + " multisample source", SourceSamples,
        [&](UINT X, UINT Y, UINT Sm) {
          return std::optional<Color>(Loaded(X, Y, Sm));
        },
        LoadTolerance);
    if (SUCCEEDED(Result))
      Result = compareSamples(
          Name + " multisample CopyResource", CopySamples,
          [&](UINT X, UINT Y, UINT Sm) {
            return std::optional<Color>(SourceSamples.color(X, Y, Sm));
          },
          0.0f);
    if (SUCCEEDED(Result))
      Result = compareSamples(
          Name + " decompress resolve", DecompressedSamples,
          [&](UINT X, UINT Y, UINT Sm) {
            return std::optional<Color>(SourceSamples.color(X, Y, Sm));
          },
          0.0f);
    if (FAILED(Result))
      return Result;
    // Expected resolved texels in the stored representation: floats for
    // float formats and byte values for 8-bit formats.
    auto Stored = [&](UINT X, UINT Y, UINT Sm) {
      if (!Float) {
        auto B = SampleColor(X, Y, Sm);
        return Color{float(B[0]), float(B[1]), float(B[2]), float(B[3])};
      }
      return SourceSamples.color(X, Y, Sm);
    };
    // sRGB resolves average in linear space and re-encode the result.
    auto Encode = [](double L) {
      double E =
          L <= 0.0031308 ? 12.92 * L : 1.055 * std::pow(L, 1 / 2.4) - 0.055;
      return float(std::nearbyint(E * 255.0));
    };
    auto Reduce = [&](UINT X, UINT Y, int Mode) {
      Color Out{};
      if (SRGB && Mode == 3) {
        Color Sum{};
        for (UINT Sm = 0; Sm < N; ++Sm) {
          Color L = Linear(SampleColor(X, Y, Sm));
          for (unsigned Ch = 0; Ch < 4; ++Ch)
            Sum[Ch] += L[Ch];
        }
        for (unsigned Ch = 0; Ch < 3; ++Ch)
          Out[Ch] = Encode(Sum[Ch] / N);
        Out[3] = float(std::nearbyint(Sum[3] / N * 255.0));
        return Out;
      }
      for (unsigned Ch = 0; Ch < 4; ++Ch) {
        double Sum = 0, Lo = INFINITY, Hi = -INFINITY;
        for (UINT Sm = 0; Sm < N; ++Sm) {
          double V = Stored(X, Y, Sm)[Ch];
          Sum += V;
          Lo = std::min(Lo, V);
          Hi = std::max(Hi, V);
        }
        double V = Mode == 1 ? Lo : Mode == 2 ? Hi : Sum / N;
        if (!Float && Mode == 3)
          V = std::floor((Sum + N / 2) / N);
        Out[Ch] = float(V);
      }
      return Out;
    };
    auto Texel = [&](const std::vector<unsigned char> &Bytes, UINT X, UINT Y) {
      return decode(Fmt.Format, Bytes.data() + (Y * Size + X) * Fmt.Bytes);
    };
    float Tolerance = Fmt.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 1e-3f
                      : Shared                                     ? 2e-3f
                      : Float                                      ? 1e-6f
                                                                   : 0.0f;
    // sRGB encodes may round either way; allow one byte.
    auto Matches = [&](const Color &W, const Color &G) {
      if (!SRGB)
        return same(W, G, Tolerance);
      for (unsigned Ch = 0; Ch < 4; ++Ch)
        if (!(std::fabs(W[Ch] - G[Ch]) <= 1.0f))
          return false;
      return true;
    };
    auto Compare = [&](const std::string &What,
                       const std::vector<unsigned char> &Bytes,
                       const std::function<Color(UINT, UINT)> &Want) {
      unsigned Mismatches = 0;
      for (UINT Y = 0; Y < Size; ++Y)
        for (UINT X = 0; X < Size; ++X) {
          Color W = Want(X, Y), G = Texel(Bytes, X, Y);
          if (!Matches(W, G) && ++Mismatches <= 8)
            std::fprintf(stderr,
                         "%s (%u,%u): got (%.6f %.6f %.6f %.6f) expected "
                         "(%.6f %.6f %.6f %.6f)\n",
                         What.c_str(), X, Y, G[0], G[1], G[2], G[3], W[0], W[1],
                         W[2], W[3]);
        }
      if (Mismatches) {
        std::fprintf(stderr, "%s: %u mismatched texels\n", What.c_str(),
                     Mismatches);
        return E_FAIL;
      }
      return S_OK;
    };
    Result = Compare(Name + " average resolve", AverageBytes,
                     [&](UINT X, UINT Y) { return Reduce(X, Y, 3); });
    if (SUCCEEDED(Result)) {
      Color Cleared = RegionClear;
      if (!Float)
        for (auto &C : Cleared)
          C = std::nearbyint(C * 255.0f);
      if (SRGB)
        for (unsigned Ch = 0; Ch < 3; ++Ch)
          Cleared[Ch] = Encode(RegionClear[Ch]);
      if (BGRA)
        std::swap(Cleared[0], Cleared[2]);
      if (Shared)
        Cleared[3] = 1.0f;
      Result =
          Compare(Name + " region resolve", RegionBytes, [&](UINT X, UINT Y) {
            LONG SX = LONG(X) - LONG(DstX) + Rect.left,
                 SY = LONG(Y) - LONG(DstY) + Rect.top;
            if (X < DstX || Y < DstY || SX >= Rect.right || SY >= Rect.bottom)
              return Cleared;
            return Reduce(UINT(SX), UINT(SY), 3);
          });
    }
    if (SUCCEEDED(Result) && Float)
      Result = Compare(Name + " min resolve", MinBytes,
                       [&](UINT X, UINT Y) { return Reduce(X, Y, 1); });
    if (SUCCEEDED(Result) && Float)
      Result = Compare(Name + " max resolve", MaxBytes,
                       [&](UINT X, UINT Y) { return Reduce(X, Y, 2); });
    if (FAILED(Result))
      return Result;
    pass(Name + " multisample resolves and copies", Result);
  }
  return Result;
}

//===----------------------------------------------------------------------===//
// msaa-depth
//===----------------------------------------------------------------------===//

HRESULT exerciseDepth(Context &Ctx) {
  HRESULT Result = S_OK;
  for (UINT N : AllCounts) {
    Positions P(standardPattern(N));
    // A full-screen quad at depth 0.5, then a triangle whose depth crosses
    // it.
    constexpr Color Red{1, 0, 0, 1}, Green{0, 1, 0, 1};
    std::vector<Vertex> Slope = {at(1.5, 2.25, Green, 0.1f),
                                 at(30.25, 6.5, Green, 0.9f),
                                 at(12.75, 30.5, Green, 0.45f)};
    auto T = triangles(Slope)[0];
    // Depth is the plane through the snapped vertices.
    auto DepthAt = [&](std::array<double, 2> Pt) {
      double X[3], Y[3], Z[3];
      for (unsigned I = 0; I < 3; ++I) {
        X[I] = T[I].X / 256.0;
        Y[I] = T[I].Y / 256.0;
        Z[I] = Slope[I].P[2];
      }
      double Area =
          (X[1] - X[0]) * (Y[2] - Y[0]) - (X[2] - X[0]) * (Y[1] - Y[0]);
      double B1 =
          ((Pt[0] - X[0]) * (Y[2] - Y[0]) - (X[2] - X[0]) * (Pt[1] - Y[0])) /
          Area;
      double B2 =
          ((X[1] - X[0]) * (Pt[1] - Y[0]) - (Pt[0] - X[0]) * (Y[1] - Y[0])) /
          Area;
      return Z[0] + B1 * (Z[1] - Z[0]) + B2 * (Z[2] - Z[0]);
    };
    Shape S;
    S.Samples = N;
    S.PS = L"DepthPS";
    S.DepthFormat = DXGI_FORMAT_D32_FLOAT;
    S.Depth.DepthEnable = TRUE;
    S.Depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    S.Depth.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    ComPtr<ID3D12PipelineState> Pipeline;
    Result = createPipeline(Ctx, S, Pipeline);
    Frame F(Ctx);
    ComPtr<ID3D12Resource> Target, Depth;
    D3D12_CLEAR_VALUE Clear{DXGI_FORMAT_D32_FLOAT};
    Clear.DepthStencil.Depth = 1.0f;
    if (SUCCEEDED(Result))
      Result = F.begin();
    if (SUCCEEDED(Result))
      Result = F.texture(DXGI_FORMAT_R32_TYPELESS, N,
                         D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                         D3D12_RESOURCE_STATE_DEPTH_WRITE, Depth, &Clear);
    D3D12_CPU_DESCRIPTOR_HANDLE DSV{};
    if (SUCCEEDED(Result)) {
      DSV = F.dsv(Depth.Get(), DXGI_FORMAT_D32_FLOAT, N);
      F.List->ClearDepthStencilView(DSV, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0,
                                    nullptr);
      Result = F.target(S.Format, N, Target, {0, 0, 0, 0}, &DSV);
    }
    if (SUCCEEDED(Result))
      Result = F.draw(Pipeline.Get(), fullscreen(Red, 0.5f));
    if (SUCCEEDED(Result))
      Result = F.draw(Pipeline.Get(), Slope);
    Samples Colors, Depths;
    if (SUCCEEDED(Result)) {
      F.barrier(Target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      F.barrier(Depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      Result = F.dump(Target.Get(), S.Format, N, Colors);
    }
    if (SUCCEEDED(Result))
      Result =
          F.dump(Depth.Get(), DXGI_FORMAT_R32_FLOAT, N, Depths, L"DumpDepthCS");
    if (SUCCEEDED(Result))
      Result = F.submit();
    auto Front = [&](UINT X, UINT Y, UINT Sm) -> std::optional<bool> {
      if (!coversSample(T, P, X, Y, Sm))
        return false;
      double Z = DepthAt(P.point(X, Y, Sm));
      if (std::fabs(Z - 0.5) < 1e-4)
        return std::nullopt;
      return Z < 0.5;
    };
    if (SUCCEEDED(Result))
      Result = compareSamples(named("per-sample depth test", N), Colors,
                              [&](UINT X, UINT Y, UINT Sm) {
                                auto In = Front(X, Y, Sm);
                                if (!In)
                                  return std::optional<Color>();
                                return std::optional<Color>(*In ? Green : Red);
                              });
    if (SUCCEEDED(Result))
      Result = compareSamples(
          named("per-sample depth values", N), Depths,
          [&](UINT X, UINT Y, UINT Sm) {
            auto In = Front(X, Y, Sm);
            if (!In)
              return std::optional<Color>();
            float Z = *In ? float(DepthAt(P.point(X, Y, Sm))) : 0.5f;
            return std::optional<Color>(Color{Z, 0, 0, 0});
          },
          1e-5f);
    if (FAILED(Result))
      return Result;
  }
  pass("msaa per-sample depth", Result);

  // Per-sample stencil: a triangle replaces stencil, then a full-screen quad
  // draws where it equals the reference.
  for (UINT N : AllCounts) {
    Positions P(standardPattern(N));
    std::vector<Vertex> Mark = {at(3.3, 1.7), at(28.9, 14.2), at(7.6, 30.1)};
    auto T = triangles(Mark)[0];
    Shape S;
    S.Samples = N;
    S.DepthFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
    S.Depth.StencilEnable = TRUE;
    S.Depth.StencilReadMask = S.Depth.StencilWriteMask = 0xff;
    S.Depth.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                         D3D12_STENCIL_OP_REPLACE,
                         D3D12_COMPARISON_FUNC_ALWAYS};
    S.Depth.BackFace = S.Depth.FrontFace;
    ComPtr<ID3D12PipelineState> Replace, Equal;
    Result = createPipeline(Ctx, S, Replace);
    S.Depth.StencilWriteMask = 0;
    S.Depth.FrontFace.StencilFunc = D3D12_COMPARISON_FUNC_EQUAL;
    S.Depth.BackFace = S.Depth.FrontFace;
    if (SUCCEEDED(Result))
      Result = createPipeline(Ctx, S, Equal);
    Frame F(Ctx);
    ComPtr<ID3D12Resource> Target, Depth;
    D3D12_CLEAR_VALUE Clear{DXGI_FORMAT_D24_UNORM_S8_UINT};
    Clear.DepthStencil = {1.0f, 0};
    if (SUCCEEDED(Result))
      Result = F.begin();
    if (SUCCEEDED(Result))
      Result = F.texture(DXGI_FORMAT_D24_UNORM_S8_UINT, N,
                         D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                         D3D12_RESOURCE_STATE_DEPTH_WRITE, Depth, &Clear);
    D3D12_CPU_DESCRIPTOR_HANDLE DSV{};
    if (SUCCEEDED(Result)) {
      DSV = F.dsv(Depth.Get(), DXGI_FORMAT_D24_UNORM_S8_UINT, N);
      F.List->ClearDepthStencilView(
          DSV, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0,
          nullptr);
      Result = F.target(S.Format, N, Target, {0, 0, 0, 0}, &DSV);
    }
    if (SUCCEEDED(Result)) {
      F.List->OMSetStencilRef(1);
      for (auto &Vtx : Mark)
        Vtx.C = {0, 0, 1, 1};
      Result = F.draw(Replace.Get(), Mark);
    }
    if (SUCCEEDED(Result))
      Result = F.draw(Equal.Get(), fullscreen());
    Samples Colors;
    if (SUCCEEDED(Result)) {
      F.barrier(Target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      Result = F.dump(Target.Get(), S.Format, N, Colors);
    }
    if (SUCCEEDED(Result))
      Result = F.submit();
    if (SUCCEEDED(Result))
      Result = compareSamples(
          named("per-sample stencil", N), Colors, [&](UINT X, UINT Y, UINT Sm) {
            return std::optional<Color>(
                coversSample(T, P, X, Y, Sm) ? White : Color{0, 0, 0, 0});
          });
    if (FAILED(Result))
      return Result;
  }
  return pass("msaa per-sample stencil", Result);
}

//===----------------------------------------------------------------------===//
// msaa-forced
//===----------------------------------------------------------------------===//

// The quadrilateral of a multisample line: 1.4 pixels wide around the
// snapped endpoints, with its corner offsets snapped to the subpixel grid.
std::vector<Triangle> lineQuad(const Vertex &A, const Vertex &B) {
  Fixed P0 = snap(screenOf(A)), P1 = snap(screenOf(B));
  float PerpX = float(P1.Y - P0.Y) / 256.0f,
        PerpY = -float(P1.X - P0.X) / 256.0f;
  float Len = std::sqrt(PerpX * PerpX + PerpY * PerpY);
  float Scale = 0.7f / Len;
  std::int64_t FX = std::int64_t(std::nearbyint(PerpX * Scale * 256.0f)),
               FY = std::int64_t(std::nearbyint(PerpY * Scale * 256.0f));
  Fixed Q0{P0.X - FX, P0.Y - FY}, Q1{P0.X + FX, P0.Y + FY},
      Q2{P1.X + FX, P1.Y + FY}, Q3{P1.X - FX, P1.Y - FY};
  return {{Q0, Q1, Q2}, {Q0, Q2, Q3}};
}

HRESULT exerciseForced(Context &Ctx) {
  HRESULT Result = S_OK;
  // UAV-only rendering at a forced sample count: SV_Coverage reports the
  // forced pattern's coverage and the shader runs once per covered pixel.
  // The runtime admits ForcedSampleCount 16 only from feature level 11_1.
  D3D_FEATURE_LEVEL Requested[] = {D3D_FEATURE_LEVEL_11_0,
                                   D3D_FEATURE_LEVEL_11_1};
  D3D12_FEATURE_DATA_FEATURE_LEVELS Levels{};
  Levels.NumFeatureLevels = UINT(std::size(Requested));
  Levels.pFeatureLevelsRequested = Requested;
  Result = check("Query feature levels",
                 Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS,
                                                 &Levels, sizeof(Levels)));
  if (FAILED(Result))
    return Result;
  // Without outputs, the pipeline's own sample count rasterizes the same
  // way (OPTIONS19.SupportedSampleCountsWithNoOutputs).
  struct NoOutputRun {
    UINT N;
    bool Forced;
  };
  for (NoOutputRun Run : {NoOutputRun{1, true},
                          {4, true},
                          {8, true},
                          {16, true},
                          {2, false},
                          {4, false},
                          {8, false},
                          {16, false}}) {
    UINT N = Run.N;
    if (N == 16 && Levels.MaxSupportedFeatureLevel < D3D_FEATURE_LEVEL_11_1)
      continue;
    Positions P(standardPattern(N));
    std::mt19937 Rng(N * 977);
    auto V = randomTriangles(Rng, 6);
    auto Tris = triangles(V);
    Shape S;
    S.Format = DXGI_FORMAT_UNKNOWN;
    S.Samples = Run.Forced ? 1 : N;
    S.PS = L"CountPS";
    S.Raster.ForcedSampleCount = Run.Forced ? N : 0;
    ComPtr<ID3D12PipelineState> Pipeline;
    Result = createPipeline(Ctx, S, Pipeline);
    Frame F(Ctx);
    ComPtr<ID3D12Resource> Marks;
    std::vector<unsigned char> Bytes;
    if (SUCCEEDED(Result))
      Result = F.begin();
    if (SUCCEEDED(Result))
      Result = check("Create marks",
                     createBuffer(Ctx.Device, D3D12_HEAP_TYPE_DEFAULT,
                                  Size * Size * 8,
                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS, Marks,
                                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
    if (SUCCEEDED(Result)) {
      F.List->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
      F.List->SetGraphicsRootUnorderedAccessView(0,
                                                 Marks->GetGPUVirtualAddress());
      Result = F.draw(Pipeline.Get(), V);
    }
    if (SUCCEEDED(Result)) {
      F.barrier(Marks.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_COPY_SOURCE);
      Result = F.readBuffer(Marks.Get(), Size * Size * 8, Bytes);
    }
    if (SUCCEEDED(Result))
      Result = F.submit();
    if (FAILED(Result))
      return Result;
    unsigned Mismatches = 0;
    for (UINT Y = 0; Y < Size; ++Y)
      for (UINT X = 0; X < Size; ++X) {
        UINT Union = 0, Count = 0;
        for (const auto &T : Tris) {
          UINT Mask = coverageMask(T, P, X, Y);
          Union |= Mask;
          Count += Mask != 0;
        }
        std::uint32_t Got[2];
        std::memcpy(Got, Bytes.data() + (Y * Size + X) * 8, 8);
        if ((Got[0] != Union || Got[1] != Count) && ++Mismatches <= 8)
          std::fprintf(stderr,
                       "%s %ux (%u,%u): got coverage 0x%x count %u, "
                       "expected 0x%x count %u\n",
                       Run.Forced ? "forced" : "no-output", N, X, Y, Got[0],
                       Got[1], Union, Count);
      }
    if (Mismatches) {
      std::fprintf(stderr, "%s %ux: %u mismatched pixels\n",
                   Run.Forced ? "forced" : "no-output", N, Mismatches);
      return E_FAIL;
    }
  }
  pass("msaa forced sample count", Result);

  // Multisample lines are 1.4-pixel quadrilaterals covering individual
  // samples.
  for (UINT N : AllCounts) {
    Positions P(standardPattern(N));
    std::mt19937 Rng(N * 4051);
    std::vector<Vertex> V;
    for (unsigned I = 0; I < 12; ++I)
      V.push_back(at(randomCoordinate(Rng), randomCoordinate(Rng)));
    std::vector<Triangle> Quads;
    for (size_t I = 0; I + 1 < V.size(); I += 2) {
      auto Q = lineQuad(V[I], V[I + 1]);
      Quads.insert(Quads.end(), Q.begin(), Q.end());
    }
    Shape S;
    S.Samples = N;
    S.Additive = true;
    S.Type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
    S.Raster.MultisampleEnable = TRUE;
    Samples Got;
    Result = render(Ctx, S, V, Got, {0, 0, 0, 0}, {},
                    D3D_PRIMITIVE_TOPOLOGY_LINELIST);
    if (SUCCEEDED(Result))
      Result = compareSamples(named("multisample lines", N), Got,
                              [&](UINT X, UINT Y, UINT Sm) {
                                float C = 0;
                                for (size_t I = 0; I < Quads.size(); I += 2)
                                  C += coversSample(Quads[I], P, X, Y, Sm) ||
                                       coversSample(Quads[I + 1], P, X, Y, Sm);
                                return std::optional<Color>(Color{C, C, C, C});
                              });
    if (FAILED(Result))
      return Result;
    // Aliased lines cover whole pixels.
    S.Raster.MultisampleEnable = FALSE;
    Result = render(Ctx, S, V, Got, {0, 0, 0, 0}, {},
                    D3D_PRIMITIVE_TOPOLOGY_LINELIST);
    unsigned Mismatches = 0;
    for (UINT Y = 0; SUCCEEDED(Result) && Y < Size; ++Y)
      for (UINT X = 0; X < Size; ++X)
        for (UINT Sm = 1; Sm < N; ++Sm)
          if (!same(Got.color(X, Y, 0), Got.color(X, Y, Sm), 0.0f) &&
              ++Mismatches <= 8)
            std::fprintf(stderr, "aliased line %ux (%u,%u) sample %u differs\n",
                         N, X, Y, Sm);
    if (SUCCEEDED(Result) && Mismatches)
      Result = E_FAIL;
    if (FAILED(Result))
      return Result;
  }
  return pass("msaa lines", Result);
}

//===----------------------------------------------------------------------===//
// sample-positions
//===----------------------------------------------------------------------===//

// Axis-aligned rectangles inside the top seven rows, with edges on odd
// 1/32-pixel offsets so that no sample lies on an edge.
std::vector<Vertex> bandRectangles(std::mt19937 &Rng, unsigned Count) {
  std::uniform_int_distribution<int> Column(0, 32 * 16 - 1), Row(0, 7 * 16 - 1);
  auto Edge = [](int Sixteenths) { return (2 * Sixteenths + 1) / 32.0; };
  std::vector<Vertex> V;
  for (unsigned I = 0; I < Count; ++I) {
    int X0 = Column(Rng), X1 = Column(Rng), Y0 = Row(Rng), Y1 = Row(Rng);
    double L = Edge(std::min(X0, X1)), R = Edge(std::max(X0, X1)),
           T = Edge(std::min(Y0, Y1)), B = Edge(std::max(Y0, Y1));
    for (auto [X, Y] :
         {std::pair{L, T}, {R, T}, {L, B}, {L, B}, {R, T}, {R, B}})
      V.push_back(at(X, Y));
  }
  return V;
}

// Stock reports tier 2 but its programmable-pattern rasterizer is only exact
// for a one-pixel 4x pattern on small axis-aligned primitives in the top rows:
// it miscovers samples below the first rows, at other counts and for 2x2
// patterns, and removes the device for many such draws. The shared mode
// checks what stock renders exactly; \p Full checks every pattern on random
// triangles across the target, for FeMe alone.
HRESULT exerciseSamplePositions(Context &Ctx, bool Full) {
  D3D12_FEATURE_DATA_D3D12_OPTIONS2 Options{};
  HRESULT Result =
      check("Query options 2",
            Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS2,
                                            &Options, sizeof(Options)));
  if (FAILED(Result))
    return Result;
  if (Options.ProgrammableSamplePositionsTier !=
      D3D12_PROGRAMMABLE_SAMPLE_POSITIONS_TIER_2) {
    std::fprintf(stderr, "programmable sample positions tier %d\n",
                 int(Options.ProgrammableSamplePositionsTier));
    return E_FAIL;
  }
  struct Case {
    const char *Name;
    UINT Samples;
    std::vector<Pattern> Pixels;
    // Patterns of more than 16 positions are ignored, leaving the standard
    // pattern in place.
    bool Ignored = false;
  };
  // Stock sorts a one-pixel pattern by row and reorders sample indices
  // inconsistently between coverage and evaluation, so one-pixel patterns
  // here are already in row order.
  std::vector<Case> Cases = {
      {"one-pixel 4x", 4, {{{-5, -7}, {6, -3}, {-2, 4}, {3, 7}}}},
      {"quad 4x",
       4,
       {{{-8, -8}, {7, -8}, {-8, 7}, {7, 7}},
        {{0, 0}, {-3, 5}, {5, -3}, {-6, -6}},
        {{2, -4}, {-4, 2}, {6, 6}, {-1, -1}},
        {{-7, 3}, {3, -7}, {1, 1}, {4, 4}}}},
      {"one-pixel 2x", 2, {{{5, -2}, {-6, 1}}}},
      {"quad 2x",
       2,
       {{{-6, -6}, {5, 5}},
        {{4, -3}, {-4, 3}},
        {{0, -8}, {7, 7}},
        {{-3, 2}, {6, 4}}}},
      {"one-pixel 8x",
       8,
       {{{-3, -8},
         {6, -6},
         {-7, -4},
         {1, -2},
         {4, 0},
         {-5, 2},
         {2, 5},
         {-1, 7}}}},
      {"one-pixel 16x",
       16,
       {{{-8, -8},
         {0, -7},
         {-7, -6},
         {1, -5},
         {-6, -4},
         {2, -3},
         {-5, -2},
         {3, -1},
         {-4, 0},
         {4, 1},
         {-3, 2},
         {5, 3},
         {-2, 4},
         {6, 5},
         {-1, 6},
         {7, 7}}}},
      {"quad 8x",
       8,
       {{{1, 2},
         {3, 4},
         {5, 6},
         {7, -8},
         {-1, -2},
         {-3, -4},
         {-5, -6},
         {-7, 0}},
        {{0, 1}, {1, 0}, {2, 3}, {3, 2}, {-4, -5}, {-5, -4}, {6, -7}, {-7, 6}},
        {{-8, 7}, {7, -8}, {0, 0}, {4, -4}, {-4, 4}, {2, 2}, {-2, -2}, {5, 0}},
        {{3, 3},
         {-3, 3},
         {3, -3},
         {-3, -3},
         {6, 1},
         {1, 6},
         {-6, -1},
         {-1, -6}}},
       true},
  };
  for (const auto &C : Cases) {
    Positions P =
        C.Ignored ? Positions(standardPattern(C.Samples)) : Positions(C.Pixels);
    std::vector<D3D12_SAMPLE_POSITION> Raw;
    for (const auto &Px : C.Pixels)
      for (const auto &O : Px)
        Raw.push_back({INT8(O[0]), INT8(O[1])});
    auto SetPositions = [&](Frame &F) {
      ComPtr<ID3D12GraphicsCommandList1> List1;
      HRESULT R = check("Query command list 1", F.List.As(&List1));
      if (SUCCEEDED(R))
        List1->SetSamplePositions(C.Samples, UINT(C.Pixels.size()), Raw.data());
      return R;
    };
    if (!Full && !C.Ignored && (C.Samples != 4 || C.Pixels.size() != 1))
      continue;
    std::mt19937 Rng(C.Samples * 17 + UINT(C.Pixels.size()));
    auto V = Full ? randomTriangles(Rng, 10) : bandRectangles(Rng, 12);
    Shape S;
    S.Samples = C.Samples;
    S.Additive = true;
    Samples Got;
    Result = render(Ctx, S, V, Got, {0, 0, 0, 0}, SetPositions);
    if (SUCCEEDED(Result))
      Result = compareSamples(std::string("programmable coverage ") + C.Name,
                              Got, countOracle(V, P));
    if (FAILED(Result))
      return Result;
    // Sample-frequency attributes are evaluated at the programmed positions.
    double Bottom = Full ? 29.8 : 223 / 32.0;
    std::vector<Vertex> Band = {at(0, 1 / 32.0),  at(32, 1 / 32.0),
                                at(0, Bottom),    at(0, Bottom),
                                at(32, 1 / 32.0), at(32, Bottom)};
    auto Tris = triangles(Band);
    S.Additive = false;
    S.VS = L"FullVS";
    S.PS = L"SamplePS";
    constexpr Color Clear{-1, -1, -1, -1};
    Result = render(Ctx, S, Band, Got, Clear, SetPositions);
    if (SUCCEEDED(Result))
      Result = compareSamples(
          std::string("programmable sample interpolation ") + C.Name, Got,
          [&](UINT X, UINT Y, UINT Sm) -> std::optional<Color> {
            if (!coversSample(Tris[0], P, X, Y, Sm) &&
                !coversSample(Tris[1], P, X, Y, Sm))
              return Clear;
            return pointColor(P.point(X, Y, Sm));
          },
          AttributeTolerance);
    if (FAILED(Result))
      return Result;
  } // Clearing the positions restores the standard pattern.
  {
    std::mt19937 Rng(99);
    auto V = randomTriangles(Rng, 10);
    Shape S;
    S.Additive = true;
    Samples Got;
    Result = render(Ctx, S, V, Got, {0, 0, 0, 0}, [](Frame &F) {
      ComPtr<ID3D12GraphicsCommandList1> List1;
      HRESULT R = check("Query command list 1", F.List.As(&List1));
      if (SUCCEEDED(R)) {
        D3D12_SAMPLE_POSITION Odd[4] = {{-8, -8}, {-8, -8}, {-8, -8}, {-8, -8}};
        List1->SetSamplePositions(4, 1, Odd);
        List1->SetSamplePositions(0, 0, nullptr);
      }
      return R;
    });
    if (SUCCEEDED(Result))
      Result = compareSamples("programmable positions reset", Got,
                              countOracle(V, Positions(standardPattern(4))));
  }
  return pass("programmable sample positions", Result);
}

//===----------------------------------------------------------------------===//
// msaa-format-support
//===----------------------------------------------------------------------===//

HRESULT exerciseFormatSupport(Context &Ctx) {
  struct Expectation {
    DXGI_FORMAT Format;
    // Whether 2x-16x report one quality level.
    bool Multisample;
    // Expected MULTISAMPLE_RENDERTARGET, MULTISAMPLE_LOAD and
    // MULTISAMPLE_RESOLVE support bits.
    bool RenderTarget, Load, Resolve;
  };
  const Expectation Formats[] = {
      {DXGI_FORMAT_R8G8B8A8_UNORM, true, true, true, true},
      {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, true, true, true, true},
      {DXGI_FORMAT_B8G8R8A8_UNORM, true, true, true, true},
      {DXGI_FORMAT_R32G32B32A32_FLOAT, true, true, true, true},
      {DXGI_FORMAT_R32G32B32A32_UINT, true, true, true, false},
      {DXGI_FORMAT_R16G16B16A16_FLOAT, true, true, true, true},
      {DXGI_FORMAT_R32G32B32_FLOAT, true, true, true, true},
      {DXGI_FORMAT_R11G11B10_FLOAT, true, true, true, true},
      {DXGI_FORMAT_R32_FLOAT, true, true, true, true},
      {DXGI_FORMAT_R8_UINT, true, true, true, false},
      {DXGI_FORMAT_A8_UNORM, true, true, true, true},
      {DXGI_FORMAT_B5G6R5_UNORM, true, true, true, true},
      {DXGI_FORMAT_D32_FLOAT, true, true, false, false},
      {DXGI_FORMAT_D24_UNORM_S8_UINT, true, true, false, false},
      {DXGI_FORMAT_D16_UNORM, true, true, false, false},
      {DXGI_FORMAT_D32_FLOAT_S8X24_UINT, true, true, false, false},
      {DXGI_FORMAT_R8G8B8A8_TYPELESS, true, false, false, false},
      {DXGI_FORMAT_R32_TYPELESS, true, false, false, false},
      {DXGI_FORMAT_R24G8_TYPELESS, true, false, false, false},
      {DXGI_FORMAT_R24_UNORM_X8_TYPELESS, false, false, true, false},
      {DXGI_FORMAT_BC1_UNORM, false, false, false, false},
      // Exposed by the runtime once the device reports FL 11_1.
      {DXGI_FORMAT_R9G9B9E5_SHAREDEXP, true, true, true, true},
      {DXGI_FORMAT_R8G8_B8G8_UNORM, false, false, false, false},
  };
  HRESULT Result = S_OK;
  unsigned Mismatches = 0;
  for (const auto &E : Formats) {
    for (UINT Count : {1u, 2u, 4u, 8u, 16u, 32u}) {
      D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS Quality{
          E.Format, Count, D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE, 0};
      Result = Ctx.Device->CheckFeatureSupport(
          D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &Quality, sizeof(Quality));
      UINT Want = Count == 1 ? 1 : (E.Multisample && Count <= 16 ? 1 : 0);
      if (FAILED(Result) || Quality.NumQualityLevels != Want) {
        std::fprintf(stderr,
                     "format %d %ux: result 0x%08lx quality levels %u, "
                     "expected %u\n",
                     int(E.Format), Count, static_cast<unsigned long>(Result),
                     Quality.NumQualityLevels, Want);
        ++Mismatches;
      }
    }
    D3D12_FEATURE_DATA_FORMAT_SUPPORT Support{E.Format};
    Result = Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,
                                             &Support, sizeof(Support));
    bool RT = Support.Support1 & D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RENDERTARGET,
         Load = Support.Support1 & D3D12_FORMAT_SUPPORT1_MULTISAMPLE_LOAD,
         Resolve = Support.Support1 & D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RESOLVE;
    // Typeless and unsupported formats may fail the query.
    if (FAILED(Result))
      RT = Load = Resolve = false;
    if (RT != E.RenderTarget || Load != E.Load || Resolve != E.Resolve) {
      std::fprintf(stderr,
                   "format %d: support1 0x%08x (result 0x%08lx), expected "
                   "rt %d load %d resolve %d\n",
                   int(E.Format), unsigned(Support.Support1),
                   static_cast<unsigned long>(Result), E.RenderTarget, E.Load,
                   E.Resolve);
      ++Mismatches;
    }
  }
  if (Mismatches)
    return E_FAIL;
  pass("msaa quality levels and format support", S_OK);

  // Multisample resources of each sample count and the center pattern.
  for (UINT N : AllCounts)
    for (UINT Quality : {0u, UINT(D3D12_STANDARD_MULTISAMPLE_PATTERN),
                         UINT(D3D12_CENTER_MULTISAMPLE_PATTERN)}) {
      D3D12_HEAP_PROPERTIES Default{D3D12_HEAP_TYPE_DEFAULT};
      D3D12_RESOURCE_DESC Desc{};
      Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
      Desc.Width = Desc.Height = Size;
      Desc.DepthOrArraySize = Desc.MipLevels = 1;
      Desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      Desc.SampleDesc = {N, Quality};
      Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
      ComPtr<ID3D12Resource> Resource;
      Result = check("Create multisample render target",
                     Ctx.Device->CreateCommittedResource(
                         &Default, D3D12_HEAP_FLAG_NONE, &Desc,
                         D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                         IID_PPV_ARGS(&Resource)));
      if (FAILED(Result))
        return Result;
      D3D12_RESOURCE_ALLOCATION_INFO Info =
          Ctx.Device->GetResourceAllocationInfo(0, 1, &Desc);
      // Multisample textures place at the default MSAA alignment.
      if (Info.SizeInBytes == UINT64_MAX ||
          Info.SizeInBytes < UINT64(Size) * Size * 4 * N ||
          Info.Alignment != D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT) {
        std::fprintf(stderr, "%ux allocation size %llu alignment %llu\n", N,
                     static_cast<unsigned long long>(Info.SizeInBytes),
                     static_cast<unsigned long long>(Info.Alignment));
        return E_FAIL;
      }
    }
  // The center pattern renders every sample at the pixel center.
  for (UINT N : AllCounts) {
    std::mt19937 Rng(N + 5);
    auto V = randomTriangles(Rng, 10);
    Shape S;
    S.Samples = N;
    S.Quality = UINT(D3D12_CENTER_MULTISAMPLE_PATTERN);
    S.Additive = true;
    Samples Got;
    ComPtr<ID3D12PipelineState> Pipeline;
    Result = createPipeline(Ctx, S, Pipeline);
    Frame F(Ctx);
    ComPtr<ID3D12Resource> Target;
    if (SUCCEEDED(Result))
      Result = F.begin();
    if (SUCCEEDED(Result)) {
      D3D12_HEAP_PROPERTIES Default{D3D12_HEAP_TYPE_DEFAULT};
      D3D12_RESOURCE_DESC Desc{};
      Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
      Desc.Width = Desc.Height = Size;
      Desc.DepthOrArraySize = Desc.MipLevels = 1;
      Desc.Format = S.Format;
      Desc.SampleDesc = {N, S.Quality};
      Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
      Result = check("Create center-pattern target",
                     Ctx.Device->CreateCommittedResource(
                         &Default, D3D12_HEAP_FLAG_NONE, &Desc,
                         D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                         IID_PPV_ARGS(&Target)));
    }
    if (SUCCEEDED(Result)) {
      auto RTV = F.rtv(Target.Get(), S.Format, N);
      const float Zero[4] = {};
      F.List->ClearRenderTargetView(RTV, Zero, 0, nullptr);
      F.List->OMSetRenderTargets(1, &RTV, FALSE, nullptr);
      Result = F.draw(Pipeline.Get(), V);
    }
    if (SUCCEEDED(Result)) {
      F.barrier(Target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      Result = F.dump(Target.Get(), S.Format, N, Got);
    }
    if (SUCCEEDED(Result))
      Result = F.submit();
    if (SUCCEEDED(Result))
      Result = compareSamples(named("center pattern", N), Got,
                              countOracle(V, Positions(Pattern(N, {0, 0}))));
    if (FAILED(Result))
      return Result;
  }
  return pass("msaa resource creation and center pattern", Result);
}

// A shared multisample render target opened through its NT handle keeps
// every sample.
HRESULT exerciseShare(Context &Ctx) {
  HRESULT Result = S_OK;
  for (UINT N : {2u, 4u, 8u}) {
    Positions P(standardPattern(N));
    std::mt19937 Rng(N * 4099);
    auto V = randomTriangles(Rng, 12);
    Shape S;
    S.Samples = N;
    S.Additive = true;
    ComPtr<ID3D12PipelineState> Pipeline;
    Result = createPipeline(Ctx, S, Pipeline);
    D3D12_HEAP_PROPERTIES Default{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC Desc{};
    Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    Desc.Width = Desc.Height = Size;
    Desc.DepthOrArraySize = Desc.MipLevels = 1;
    Desc.Format = S.Format;
    Desc.SampleDesc.Count = N;
    Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ComPtr<ID3D12Resource> Exported, Imported;
    if (SUCCEEDED(Result))
      Result = check("Create shared multisample texture",
                     Ctx.Device->CreateCommittedResource(
                         &Default, D3D12_HEAP_FLAG_SHARED, &Desc,
                         D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                         IID_PPV_ARGS(&Exported)));
    HANDLE Handle = nullptr;
    if (SUCCEEDED(Result))
      Result =
          check("Create multisample shared handle",
                Ctx.Device->CreateSharedHandle(Exported.Get(), nullptr,
                                               GENERIC_ALL, nullptr, &Handle));
    if (SUCCEEDED(Result)) {
      Result =
          check("Open multisample shared handle",
                Ctx.Device->OpenSharedHandle(Handle, IID_PPV_ARGS(&Imported)));
      CloseHandle(Handle);
    }
    if (SUCCEEDED(Result)) {
      D3D12_RESOURCE_DESC Got = Imported->GetDesc();
      if (Got.SampleDesc.Count != N || Got.SampleDesc.Quality ||
          Got.Format != S.Format)
        Result = check("Imported multisample description", E_FAIL);
    }
    Samples Before, After;
    {
      Frame F(Ctx);
      if (SUCCEEDED(Result))
        Result = F.begin();
      if (SUCCEEDED(Result)) {
        D3D12_CPU_DESCRIPTOR_HANDLE RTV = F.rtv(Exported.Get(), S.Format, N);
        Color Clear{0, 0, 0, 0};
        F.List->ClearRenderTargetView(RTV, Clear.data(), 0, nullptr);
        F.List->OMSetRenderTargets(1, &RTV, FALSE, nullptr);
        Result = F.draw(Pipeline.Get(), V);
      }
      if (SUCCEEDED(Result)) {
        F.barrier(Exported.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Result = F.dump(Exported.Get(), S.Format, N, Before);
      }
      if (SUCCEEDED(Result))
        Result = F.submit();
    }
    {
      Frame F(Ctx);
      if (SUCCEEDED(Result))
        Result = F.begin();
      if (SUCCEEDED(Result)) {
        F.barrier(Imported.Get(), D3D12_RESOURCE_STATE_COMMON,
                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Result = F.dump(Imported.Get(), S.Format, N, After);
      }
      if (SUCCEEDED(Result))
        Result = F.submit();
    }
    if (SUCCEEDED(Result))
      Result = compareSamples(named("shared exporter", N), Before,
                              countOracle(V, P, UINT_MAX));
    if (SUCCEEDED(Result))
      Result = compareSamples(named("shared import", N), After,
                              countOracle(V, P, UINT_MAX));
    if (FAILED(Result))
      return Result;
  }
  return pass("msaa shared render target import", Result);
}

// msaa-share-to-{owned,reference} export shared multisample render targets
// and open them by name in a child process on the named driver, which runs
// msaa-share-import. Both sides check every sample against the coverage
// oracle, so the bytes must use the layout both drivers agree on.
struct ShareCase {
  DXGI_FORMAT Format;
  UINT Samples;
  D3D12_TEXTURE_LAYOUT Layout;
  const char *Name;
  // Two-slice arrays draw into slice 1 and clear slice 0 to ShareSlice0.
  UINT Layers = 1;
};

constexpr float ShareSlice0 = 0.25f;

constexpr ShareCase ShareCases[] = {
    {DXGI_FORMAT_R32G32B32A32_FLOAT, 2, D3D12_TEXTURE_LAYOUT_UNKNOWN,
     "rgba32f 2x"},
    {DXGI_FORMAT_R32G32B32A32_FLOAT, 4, D3D12_TEXTURE_LAYOUT_UNKNOWN,
     "rgba32f 4x"},
    {DXGI_FORMAT_R32G32B32A32_FLOAT, 8, D3D12_TEXTURE_LAYOUT_UNKNOWN,
     "rgba32f 8x"},
    {DXGI_FORMAT_R32G32B32A32_FLOAT, 16, D3D12_TEXTURE_LAYOUT_UNKNOWN,
     "rgba32f 16x"},
    {DXGI_FORMAT_R8G8B8A8_UNORM, 4, D3D12_TEXTURE_LAYOUT_UNKNOWN, "rgba8 4x"},
    {DXGI_FORMAT_R32_FLOAT, 8, D3D12_TEXTURE_LAYOUT_UNKNOWN, "r32f 8x"},
    {DXGI_FORMAT_R8_UNORM, 2, D3D12_TEXTURE_LAYOUT_UNKNOWN, "r8 2x"},
    {DXGI_FORMAT_R32G32B32A32_FLOAT, 4,
     D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE, "rgba32f 4x 64kb"},
    {DXGI_FORMAT_R32G32B32A32_FLOAT, 4, D3D12_TEXTURE_LAYOUT_UNKNOWN,
     "rgba32f 4x array", 2},
};

std::vector<Vertex> shareTriangles(UINT Case) {
  std::mt19937 Rng(Case * 7919 + 13);
  return randomTriangles(Rng, 12);
}

SampleOracle shareOracle(const ShareCase &C, UINT Case) {
  auto Count =
      countOracle(shareTriangles(Case), Positions(standardPattern(C.Samples)));
  bool Unorm = C.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
               C.Format == DXGI_FORMAT_R8_UNORM;
  bool Red =
      C.Format == DXGI_FORMAT_R32_FLOAT || C.Format == DXGI_FORMAT_R8_UNORM;
  return [=](UINT X, UINT Y, UINT E) -> std::optional<Color> {
    if (C.Layers > 1 && E < C.Samples)
      return Color{ShareSlice0, ShareSlice0, ShareSlice0, ShareSlice0};
    float N = (*Count(X, Y, E % C.Samples))[0];
    if (Unorm)
      N = std::min(N, 1.0f);
    if (Red)
      return Color{N, 0, 0, 1};
    return Color{N, N, N, N};
  };
}

std::wstring shareName(const std::wstring &Base, UINT Case) {
  return Base + L"-" + std::to_wstring(Case);
}

HRESULT dumpShared(Context &Ctx, ID3D12Resource *Resource, const ShareCase &C,
                   D3D12_RESOURCE_STATES State, Samples &Out) {
  Frame F(Ctx);
  HRESULT Result = F.begin();
  if (SUCCEEDED(Result)) {
    if (State != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
      F.barrier(Resource, State,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Result = C.Layers > 1 ? F.dump(Resource, C.Format, 2 * C.Samples, Out,
                                   L"DumpArrayCS", 2)
                          : F.dump(Resource, C.Format, C.Samples, Out);
  }
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}

HRESULT exerciseShareProcess(Context &Ctx, bool ReferenceChild) {
  wchar_t Base[96];
  swprintf_s(Base, L"Local\\FeMeWarpMSAAShare-%lu-%llu", GetCurrentProcessId(),
             GetTickCount64());
  std::vector<ComPtr<ID3D12Resource>> Exports;
  std::vector<HANDLE> Handles;
  HRESULT Result = S_OK;
  for (UINT I = 0; SUCCEEDED(Result) && I < std::size(ShareCases); ++I) {
    const ShareCase &C = ShareCases[I];
    Shape S;
    S.Format = C.Format;
    S.Samples = C.Samples;
    S.Additive = true;
    ComPtr<ID3D12PipelineState> Pipeline;
    Result = createPipeline(Ctx, S, Pipeline);
    D3D12_HEAP_PROPERTIES Default{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC Desc{};
    Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    Desc.Width = Desc.Height = Size;
    Desc.DepthOrArraySize = static_cast<UINT16>(C.Layers);
    Desc.MipLevels = 1;
    Desc.Format = C.Format;
    Desc.SampleDesc.Count = C.Samples;
    Desc.Layout = C.Layout;
    Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ComPtr<ID3D12Resource> Exported;
    if (SUCCEEDED(Result))
      Result = check("Create shared multisample export",
                     Ctx.Device->CreateCommittedResource(
                         &Default, D3D12_HEAP_FLAG_SHARED, &Desc,
                         D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                         IID_PPV_ARGS(&Exported)));
    Frame F(Ctx);
    if (SUCCEEDED(Result))
      Result = F.begin();
    if (SUCCEEDED(Result)) {
      D3D12_CPU_DESCRIPTOR_HANDLE RTV;
      Color Clear{0, 0, 0, 0};
      if (C.Layers > 1) {
        UINT Increment = Ctx.Device->GetDescriptorHandleIncrementSize(
            D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        D3D12_RENDER_TARGET_VIEW_DESC View{};
        View.Format = C.Format;
        View.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
        View.Texture2DMSArray.ArraySize = 1;
        D3D12_CPU_DESCRIPTOR_HANDLE Slice0 =
            F.RTVs->GetCPUDescriptorHandleForHeapStart();
        RTV = Slice0;
        RTV.ptr += Increment;
        Ctx.Device->CreateRenderTargetView(Exported.Get(), &View, Slice0);
        View.Texture2DMSArray.FirstArraySlice = 1;
        Ctx.Device->CreateRenderTargetView(Exported.Get(), &View, RTV);
        Color Fill{ShareSlice0, ShareSlice0, ShareSlice0, ShareSlice0};
        F.List->ClearRenderTargetView(Slice0, Fill.data(), 0, nullptr);
      } else {
        RTV = F.rtv(Exported.Get(), C.Format, C.Samples);
      }
      F.List->ClearRenderTargetView(RTV, Clear.data(), 0, nullptr);
      F.List->OMSetRenderTargets(1, &RTV, FALSE, nullptr);
      Result = F.draw(Pipeline.Get(), shareTriangles(I));
    }
    if (SUCCEEDED(Result)) {
      F.barrier(Exported.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                D3D12_RESOURCE_STATE_COMMON);
      Result = F.submit();
    }
    Samples Before;
    if (SUCCEEDED(Result))
      Result = dumpShared(Ctx, Exported.Get(), C, D3D12_RESOURCE_STATE_COMMON,
                          Before);
    if (SUCCEEDED(Result))
      Result = compareSamples(std::string("share exporter ") + C.Name, Before,
                              shareOracle(C, I));
    HANDLE Handle = nullptr;
    if (SUCCEEDED(Result))
      Result = check(
          "Create named multisample handle",
          Ctx.Device->CreateSharedHandle(Exported.Get(), nullptr, GENERIC_ALL,
                                         shareName(Base, I).c_str(), &Handle));
    if (SUCCEEDED(Result)) {
      Exports.push_back(Exported);
      Handles.push_back(Handle);
    }
  }
  if (SUCCEEDED(Result) &&
      !SetEnvironmentVariableW(L"FEME_WARP_MSAA_SHARE_NAME", Base))
    Result =
        check("Name multisample shares", HRESULT_FROM_WIN32(GetLastError()));
  wchar_t Path[32768];
  DWORD Length = GetModuleFileNameW(nullptr, Path, ARRAYSIZE(Path));
  if (SUCCEEDED(Result) && (!Length || Length >= ARRAYSIZE(Path)))
    Result = check("Locate multisample share child", E_FAIL);
  if (SUCCEEDED(Result)) {
    std::wstring Command = L"\"" + std::wstring(Path, Length) + L"\" --" +
                           (ReferenceChild ? L"reference-" : L"") +
                           L"graphics-pipeline msaa-share-import \"" +
                           Ctx.Prefix + L"\"";
    STARTUPINFOW Startup{};
    Startup.cb = sizeof(Startup);
    PROCESS_INFORMATION Info{};
    if (!CreateProcessW(Path, Command.data(), nullptr, nullptr, FALSE, 0,
                        nullptr, nullptr, &Startup, &Info)) {
      Result = check("Launch multisample share child",
                     HRESULT_FROM_WIN32(GetLastError()));
    } else {
      DWORD Exit = 1;
      if (WaitForSingleObject(Info.hProcess, 120000) != WAIT_OBJECT_0 ||
          !GetExitCodeProcess(Info.hProcess, &Exit) || Exit != 0)
        Result = check("Multisample share child", E_FAIL);
      CloseHandle(Info.hThread);
      CloseHandle(Info.hProcess);
    }
  }
  for (HANDLE Handle : Handles)
    CloseHandle(Handle);
  return pass(ReferenceChild ? "msaa shares opened by stock WARP"
                             : "msaa shares opened by FeMe",
              Result);
}

HRESULT exerciseShareImport(Context &Ctx) {
  wchar_t Base[96];
  DWORD Length =
      GetEnvironmentVariableW(L"FEME_WARP_MSAA_SHARE_NAME", Base, 96);
  if (!Length || Length >= 96)
    return check("Read multisample share name", E_INVALIDARG);
  HRESULT Result = S_OK;
  for (UINT I = 0; SUCCEEDED(Result) && I < std::size(ShareCases); ++I) {
    const ShareCase &C = ShareCases[I];
    HANDLE Handle = nullptr;
    Result = check("Open multisample share by name",
                   Ctx.Device->OpenSharedHandleByName(
                       shareName(Base, I).c_str(), GENERIC_ALL, &Handle));
    ComPtr<ID3D12Resource> Imported;
    if (SUCCEEDED(Result)) {
      Result = Ctx.Device->OpenSharedHandle(Handle, IID_PPV_ARGS(&Imported));
      CloseHandle(Handle);
      if (FAILED(Result)) {
        std::fprintf(
            stderr, "Import %s failed: 0x%08lx (device 0x%08lx)\n", C.Name,
            static_cast<unsigned long>(Result),
            static_cast<unsigned long>(Ctx.Device->GetDeviceRemovedReason()));
        return Result;
      }
    }
    if (SUCCEEDED(Result)) {
      D3D12_RESOURCE_DESC Got = Imported->GetDesc();
      std::printf("Imported %s: layout %d samples %u flags 0x%x\n", C.Name,
                  int(Got.Layout), Got.SampleDesc.Count, UINT(Got.Flags));
      if (Got.SampleDesc.Count != C.Samples || Got.Format != C.Format ||
          Got.Width != Size || Got.Height != Size ||
          Got.DepthOrArraySize != C.Layers)
        Result = check("Imported multisample share description", E_FAIL);
    }
    Samples After;
    if (SUCCEEDED(Result))
      Result = dumpShared(Ctx, Imported.Get(), C, D3D12_RESOURCE_STATE_COMMON,
                          After);
    if (SUCCEEDED(Result))
      Result = compareSamples(std::string("share import ") + C.Name, After,
                              shareOracle(C, I));
  }
  return pass("msaa share import", Result);
} // Sample positions and counts read through multisample views, and
// multisample array views.
HRESULT exerciseViews(Context &Ctx) {
  HRESULT Result = S_OK;
  for (UINT N : AllCounts) {
    Pattern Std = standardPattern(N);
    Frame F(Ctx);
    ComPtr<ID3D12Resource> Target;
    Samples Got;
    Result = F.begin();
    if (SUCCEEDED(Result))
      Result = F.target(DXGI_FORMAT_R32G32B32A32_FLOAT, N, Target);
    if (SUCCEEDED(Result)) {
      F.barrier(Target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      Result = F.dump(Target.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT, N, Got,
                      L"PositionsCS");
    }
    if (SUCCEEDED(Result))
      Result = F.submit();
    if (FAILED(Result))
      return Result;
    // The dump buffer holds N entries per pixel, so entry I is at pixel I/N.
    auto At = [&](UINT I) {
      return Got.color((I / N) % Size, I / N / Size, I % N);
    };
    Color Dims = At(0);
    if (Dims[0] != Size || Dims[1] != Size || Dims[2] != float(N)) {
      std::fprintf(stderr, "multisample GetDimensions %ux: (%f %f %f)\n", N,
                   Dims[0], Dims[1], Dims[2]);
      return check("multisample GetDimensions", E_FAIL);
    }
    for (UINT S = 0; S < N; ++S) {
      Color Pos = At(1 + S);
      if (Pos[0] != Std[S][0] / 16.0f || Pos[1] != Std[S][1] / 16.0f) {
        std::fprintf(stderr,
                     "GetSamplePosition %ux sample %u: (%f %f) expected (%f "
                     "%f)\n",
                     N, S, Pos[0], Pos[1], Std[S][0] / 16.0f,
                     Std[S][1] / 16.0f);
        return check("multisample GetSamplePosition", E_FAIL);
      }
    }
  }
  pass("msaa view sample positions and counts", Result);

  // A two-slice multisample array: a clear on slice 0 and per-sample
  // coverage counts on slice 1, read through a Texture2DMSArray view.
  for (UINT N : AllCounts) {
    Positions P(standardPattern(N));
    std::mt19937 Rng(N * 613);
    auto V = randomTriangles(Rng, 12);
    Shape S;
    S.Samples = N;
    S.Additive = true;
    ComPtr<ID3D12PipelineState> Pipeline;
    Result = createPipeline(Ctx, S, Pipeline);
    Frame F(Ctx);
    if (SUCCEEDED(Result))
      Result = F.begin();
    D3D12_HEAP_PROPERTIES Default{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC Desc{};
    Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    Desc.Width = Desc.Height = Size;
    Desc.DepthOrArraySize = 2;
    Desc.MipLevels = 1;
    Desc.Format = S.Format;
    Desc.SampleDesc.Count = N;
    Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ComPtr<ID3D12Resource> Array;
    if (SUCCEEDED(Result))
      Result = check("Create multisample array",
                     Ctx.Device->CreateCommittedResource(
                         &Default, D3D12_HEAP_FLAG_NONE, &Desc,
                         D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                         IID_PPV_ARGS(&Array)));
    const Color Slice0{0.25f, 0.5f, 0.75f, 1.0f};
    if (SUCCEEDED(Result)) {
      F.Keep.push_back(Array);
      D3D12_CPU_DESCRIPTOR_HANDLE Handles[2];
      for (UINT Slice = 0; Slice < 2; ++Slice) {
        Handles[Slice] = F.RTVs->GetCPUDescriptorHandleForHeapStart();
        Handles[Slice].ptr +=
            SIZE_T(6 + Slice) * Ctx.Device->GetDescriptorHandleIncrementSize(
                                    D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        D3D12_RENDER_TARGET_VIEW_DESC View{};
        View.Format = S.Format;
        View.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
        View.Texture2DMSArray = {Slice, 1};
        Ctx.Device->CreateRenderTargetView(Array.Get(), &View, Handles[Slice]);
      }
      Color Zero{0, 0, 0, 0};
      F.List->ClearRenderTargetView(Handles[0], Slice0.data(), 0, nullptr);
      F.List->ClearRenderTargetView(Handles[1], Zero.data(), 0, nullptr);
      F.List->OMSetRenderTargets(1, &Handles[1], FALSE, nullptr);
      Result = F.draw(Pipeline.Get(), V);
    }
    Samples Got;
    if (SUCCEEDED(Result)) {
      F.barrier(Array.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      Result = F.dump(Array.Get(), S.Format, 2 * N, Got, L"DumpArrayCS", 2);
    }
    if (SUCCEEDED(Result))
      Result = F.submit();
    auto Counts = countOracle(V, P, UINT_MAX);
    if (SUCCEEDED(Result))
      Result = compareSamples(named("multisample array view", N), Got,
                              [&](UINT X, UINT Y, UINT E) {
                                if (E < N)
                                  return std::optional<Color>(Slice0);
                                return Counts(X, Y, E - N);
                              });
    if (FAILED(Result))
      return Result;
  }
  return pass("msaa array views", Result);
}

//===----------------------------------------------------------------------===//
// msaa-target-positions
//===----------------------------------------------------------------------===//

// Draws a fullscreen quad with \p PS into an N-sample target of pattern
// \p Quality, optionally after setting a one-pixel programmable pattern, and
// reads every sample back.
HRESULT drawTargetPositions(Context &Ctx, UINT N, UINT Quality,
                            const wchar_t *PS,
                            D3D12_SAMPLE_POSITION *Programmable, Samples &Got) {
  Shape S;
  S.Samples = N;
  S.Quality = Quality;
  S.PS = PS;
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createPipeline(Ctx, S, Pipeline);
  Frame F(Ctx);
  ComPtr<ID3D12Resource> Target;
  if (SUCCEEDED(Result))
    Result = F.begin();
  if (SUCCEEDED(Result))
    Result =
        F.texture(S.Format, N, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                  D3D12_RESOURCE_STATE_RENDER_TARGET, Target, nullptr, Quality);
  if (SUCCEEDED(Result)) {
    D3D12_CPU_DESCRIPTOR_HANDLE RTV = F.rtv(Target.Get(), S.Format, N);
    F.List->OMSetRenderTargets(1, &RTV, FALSE, nullptr);
    if (Programmable) {
      ComPtr<ID3D12GraphicsCommandList1> List1;
      Result = check("Query ID3D12GraphicsCommandList1", F.List.As(&List1));
      if (SUCCEEDED(Result))
        List1->SetSamplePositions(N, 1, Programmable);
    }
  }
  if (SUCCEEDED(Result))
    Result = F.draw(Pipeline.Get(), fullscreen());
  if (SUCCEEDED(Result) && N > 1) {
    F.barrier(Target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
              D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Result = F.dump(Target.Get(), S.Format, N, Got);
  } else if (SUCCEEDED(Result)) {
    F.barrier(Target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
              D3D12_RESOURCE_STATE_COPY_SOURCE);
    Got.Count = 1;
    Result = F.readTexture(Target.Get(), Got.Bytes);
  }
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}

// Reads GetDimensions and GetSamplePosition through a view of an N-sample
// texture of pattern \p Quality, optionally after setting a programmable
// pattern, and checks them against \p Want.
HRESULT checkViewPositions(Context &Ctx, const std::string &Name, UINT N,
                           UINT Quality, D3D12_SAMPLE_POSITION *Programmable,
                           const Pattern &Want) {
  Frame F(Ctx);
  ComPtr<ID3D12Resource> Texture;
  Samples Got;
  HRESULT Result = F.begin();
  if (SUCCEEDED(Result))
    Result = F.texture(DXGI_FORMAT_R32G32B32A32_FLOAT, N,
                       D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, Texture,
                       nullptr, Quality);
  if (SUCCEEDED(Result) && Programmable) {
    ComPtr<ID3D12GraphicsCommandList1> List1;
    Result = check("Query ID3D12GraphicsCommandList1", F.List.As(&List1));
    if (SUCCEEDED(Result))
      List1->SetSamplePositions(N, 1, Programmable);
  }
  if (SUCCEEDED(Result))
    Result = F.dump(Texture.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT, N, Got,
                    L"PositionsCS");
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (FAILED(Result))
    return Result;
  auto At = [&](UINT I) {
    return Got.color((I / N) % Size, I / N / Size, I % N);
  };
  Color Dims = At(0);
  if (Dims[0] != Size || Dims[1] != Size || Dims[2] != float(N)) {
    std::fprintf(stderr, "%s GetDimensions: (%f %f %f)\n", Name.c_str(),
                 Dims[0], Dims[1], Dims[2]);
    return check(Name.c_str(), E_FAIL);
  }
  for (UINT S = 0; S < N; ++S) {
    Color Pos = At(1 + S);
    if (Pos[0] != Want[S][0] / 16.0f || Pos[1] != Want[S][1] / 16.0f) {
      std::fprintf(stderr, "%s sample %u: (%f %f) expected (%f %f)\n",
                   Name.c_str(), S, Pos[0], Pos[1], Want[S][0] / 16.0f,
                   Want[S][1] / 16.0f);
      return check(Name.c_str(), E_FAIL);
    }
  }
  return S_OK;
}

// GetRenderTargetSampleCount and GetRenderTargetSamplePosition (DXIL ops 77
// and 76) for the standard, center and programmable patterns, and
// GetSamplePosition (op 75) on center-pattern views and with programmable
// positions set. Stock reads (0, 0) for an index past the count, for every
// center-pattern sample, and the standard positions through a view whatever
// SetSamplePositions set. The programmable render-target check runs last:
// stock keeps returning the last programmable positions to later command
// lists even after their targets change.
HRESULT exerciseTargetPositions(Context &Ctx) {
  HRESULT Result = S_OK;
  for (UINT N : {1u, 2u, 4u, 8u, 16u}) {
    Pattern Std = standardPattern(N);
    Samples Got;
    Result = drawTargetPositions(Ctx, N, 0, L"TargetPositionPS", nullptr, Got);
    if (SUCCEEDED(Result))
      Result = compareSamples(
          named("render target sample positions", N), Got,
          [&](UINT, UINT, UINT S) {
            return std::optional<Color>(
                {Std[S][0] / 16.0f, Std[S][1] / 16.0f, float(N), 0});
          },
          0);
    if (FAILED(Result))
      return Result;
  }
  pass("msaa render target sample positions and counts", Result);

  const UINT Center = UINT(D3D12_CENTER_MULTISAMPLE_PATTERN);
  for (UINT N : AllCounts) {
    Samples Got;
    Result =
        drawTargetPositions(Ctx, N, Center, L"TargetCenterPS", nullptr, Got);
    if (SUCCEEDED(Result))
      Result = compareSamples(
          named("center render target sample positions", N), Got,
          [&](UINT, UINT, UINT) {
            return std::optional<Color>({0, 0, 0, float(N)});
          },
          0);
    if (SUCCEEDED(Result))
      Result = checkViewPositions(Ctx, named("center view sample positions", N),
                                  N, Center, nullptr, Pattern(N, {0, 0}));
    if (FAILED(Result))
      return Result;
  }
  pass("msaa center pattern sample positions", Result);

  D3D12_SAMPLE_POSITION Programmable[4] = {{-5, -7}, {6, -3}, {-2, 4}, {3, 7}};
  Result = checkViewPositions(Ctx, "programmable view sample positions", 4, 0,
                              Programmable, standardPattern(4));
  if (FAILED(Result))
    return Result;
  Samples Got;
  Result =
      drawTargetPositions(Ctx, 4, 0, L"TargetPositionPS", Programmable, Got);
  if (SUCCEEDED(Result))
    Result = compareSamples(
        "programmable render target sample positions", Got,
        [&](UINT, UINT, UINT S) {
          return std::optional<Color>(
              {Programmable[S].X / 16.0f, Programmable[S].Y / 16.0f, 4, 0});
        },
        0);
  return pass("msaa programmable sample positions", Result);
}

//===----------------------------------------------------------------------===//
// msaa-resolve-modes
//===----------------------------------------------------------------------===//

// Writes Codes[channel][sample] into the samples of a 4x \p Format target,
// resolves it with MIN, MAX and, for SNORM, AVERAGE, and checks every pixel
// of each result exactly. SNORM averages sum the decoded samples in float,
// scale by 1/4 and round the clamped result to nearest even.
HRESULT checkResolveModes(Context &Ctx, DXGI_FORMAT Format,
                          const int (&Codes)[4][4]) {
  bool Snorm = Format == DXGI_FORMAT_R8G8B8A8_SNORM ||
               Format == DXGI_FORMAT_R16G16B16A16_SNORM;
  bool Signed = Snorm || Format == DXGI_FORMAT_R32G32B32A32_SINT ||
                Format == DXGI_FORMAT_R8G8B8A8_SINT;
  UINT Bits = Format == DXGI_FORMAT_R32G32B32A32_UINT ||
                      Format == DXGI_FORMAT_R32G32B32A32_SINT
                  ? 32
              : Format == DXGI_FORMAT_R16G16B16A16_SNORM ? 16
                                                         : 8;
  float Scale = Bits == 8 ? 127.0f : 32767.0f;
  constexpr UINT N = 4;
  Shape S;
  S.Format = Format;
  S.Samples = N;
  S.PS = Snorm ? L"ColorPS" : Signed ? L"SintPS" : L"UintPS";
  std::vector<ComPtr<ID3D12PipelineState>> Masked(N);
  HRESULT Result = S_OK;
  for (UINT Sm = 0; Sm < N && SUCCEEDED(Result); ++Sm) {
    S.SampleMask = 1u << Sm;
    Result = createPipeline(Ctx, S, Masked[Sm]);
  }
  Frame F(Ctx);
  ComPtr<ID3D12Resource> Source;
  if (SUCCEEDED(Result))
    Result = F.begin();
  if (SUCCEEDED(Result))
    Result = F.target(Format, N, Source);
  for (UINT Sm = 0; Sm < N && SUCCEEDED(Result); ++Sm) {
    Color C;
    for (UINT Ch = 0; Ch < 4; ++Ch)
      C[Ch] = Snorm ? Codes[Ch][Sm] / Scale : float(Codes[Ch][Sm]);
    Result = F.draw(Masked[Sm].Get(), fullscreen(C));
  }
  std::vector<D3D12_RESOLVE_MODE> Modes = {D3D12_RESOLVE_MODE_MIN,
                                           D3D12_RESOLVE_MODE_MAX};
  if (Snorm)
    Modes.push_back(D3D12_RESOLVE_MODE_AVERAGE);
  std::vector<ComPtr<ID3D12Resource>> Out(Modes.size());
  std::vector<std::vector<unsigned char>> Bytes(Modes.size());
  ComPtr<ID3D12GraphicsCommandList1> List1;
  if (SUCCEEDED(Result))
    Result = check("Query ID3D12GraphicsCommandList1", F.List.As(&List1));
  if (SUCCEEDED(Result))
    F.barrier(Source.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
              D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
  for (size_t M = 0; M < Modes.size() && SUCCEEDED(Result); ++M) {
    Result = F.texture(Format, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                       D3D12_RESOURCE_STATE_RESOLVE_DEST, Out[M]);
    if (FAILED(Result))
      break;
    List1->ResolveSubresourceRegion(Out[M].Get(), 0, 0, 0, Source.Get(), 0,
                                    nullptr, Format, Modes[M]);
    F.barrier(Out[M].Get(), D3D12_RESOURCE_STATE_RESOLVE_DEST,
              D3D12_RESOURCE_STATE_COPY_SOURCE);
    Result = F.readTexture(Out[M].Get(), Bytes[M]);
  }
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (FAILED(Result))
    return Result;
  UINT TexelBytes = Bits / 2;
  for (size_t M = 0; M < Modes.size(); ++M)
    for (UINT Ch = 0; Ch < 4; ++Ch) {
      int Want = Codes[Ch][0];
      float Sum = 0;
      for (UINT Sm = 0; Sm < N; ++Sm) {
        int Code = Codes[Ch][Sm];
        Want = Modes[M] == D3D12_RESOLVE_MODE_MIN ? std::min(Want, Code)
                                                  : std::max(Want, Code);
        Sum += float(Code) * (1.0f / Scale);
      }
      if (Modes[M] == D3D12_RESOLVE_MODE_AVERAGE)
        Want = int(
            std::nearbyint(std::clamp(Sum * (1.0f / N), -1.0f, 1.0f) * Scale));
      for (UINT Px = 0; Px < Size * Size; ++Px) {
        const unsigned char *At =
            Bytes[M].data() + Px * TexelBytes + Ch * (Bits / 8);
        int Got = Bits == 32   ? *reinterpret_cast<const std::int32_t *>(At)
                  : Bits == 16 ? *reinterpret_cast<const std::int16_t *>(At)
                  : Signed     ? int(*reinterpret_cast<const std::int8_t *>(At))
                               : int(*At);
        if (Got != Want) {
          std::fprintf(stderr,
                       "resolve format %d mode %d pixel %u channel %u: got "
                       "%d expected %d\n",
                       int(Format), int(Modes[M]), Px, Ch, Got, Want);
          return check("multisample resolve mode", E_FAIL);
        }
      }
    }
  return S_OK;
}

// ResolveSubresourceRegion MIN and MAX on integer formats, and MIN, MAX and
// AVERAGE on SNORM formats, including codes whose averages round to even.
HRESULT exerciseResolveModes(Context &Ctx) {
  // Codes[channel][sample]; UINT formats take each code's magnitude.
  const int Integer[4][4] = {
      {5, -3, 90, 17}, {100, 50, -100, 0}, {2, 120, 3, 64}, {7, 7, 1, 127}};
  HRESULT Result = S_OK;
  for (DXGI_FORMAT Format :
       {DXGI_FORMAT_R32G32B32A32_UINT, DXGI_FORMAT_R32G32B32A32_SINT,
        DXGI_FORMAT_R8G8B8A8_UINT, DXGI_FORMAT_R8G8B8A8_SINT}) {
    int Codes[4][4];
    bool Unsigned = Format == DXGI_FORMAT_R32G32B32A32_UINT ||
                    Format == DXGI_FORMAT_R8G8B8A8_UINT;
    for (UINT Ch = 0; Ch < 4; ++Ch)
      for (UINT Sm = 0; Sm < 4; ++Sm)
        Codes[Ch][Sm] = Unsigned ? std::abs(Integer[Ch][Sm]) : Integer[Ch][Sm];
    Result = checkResolveModes(Ctx, Format, Codes);
    if (FAILED(Result))
      return Result;
  }
  pass("msaa integer min and max resolves", Result);
  const int Snorm[3][4][4] = {
      {{1, 1, 0, 0},
       {127, 127, 127, -123},
       {-1, -1, 0, 0},
       {-127, -127, -127, 123}},
      {{5, 0, 0, 1}, {50, 51, 0, 1}, {-5, 0, 0, -1}, {100, 100, 100, -90}},
      {{37, 0, 0, 37}, {-37, 0, 0, -37}, {99, 0, 0, 1}, {101, 100, 100, 101}}};
  for (DXGI_FORMAT Format :
       {DXGI_FORMAT_R8G8B8A8_SNORM, DXGI_FORMAT_R16G16B16A16_SNORM})
    for (const auto &Codes : Snorm) {
      Result = checkResolveModes(Ctx, Format, Codes);
      if (FAILED(Result))
        return Result;
    }
  return pass("msaa snorm resolves", Result);
}

//===----------------------------------------------------------------------===//
// msaa-copies
//===----------------------------------------------------------------------===//

// CopyTextureRegion without and with a whole-resource box, and
// CopyResource, between multisampled textures. Each copy reads back through
// its own command list.
HRESULT exerciseCopies(Context &Ctx) {
  HRESULT Result = S_OK;
  for (UINT N : AllCounts)
    for (int Kind = 0; Kind < 3; ++Kind) {
      Positions P(standardPattern(N));
      std::mt19937 Rng(N * 31 + Kind);
      auto V = randomTriangles(Rng, 8);
      Shape S;
      S.Samples = N;
      S.Additive = true;
      ComPtr<ID3D12PipelineState> Pipeline;
      Result = createPipeline(Ctx, S, Pipeline);
      Frame F(Ctx);
      ComPtr<ID3D12Resource> Source, Dest;
      if (SUCCEEDED(Result))
        Result = F.begin();
      if (SUCCEEDED(Result))
        Result = F.target(S.Format, N, Source);
      if (SUCCEEDED(Result))
        Result = F.draw(Pipeline.Get(), V);
      if (SUCCEEDED(Result))
        Result = F.texture(S.Format, N, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                           D3D12_RESOURCE_STATE_COPY_DEST, Dest);
      Samples Got;
      if (SUCCEEDED(Result)) {
        F.barrier(Source.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION Dst{
            Dest.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        D3D12_TEXTURE_COPY_LOCATION Src{
            Source.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        D3D12_BOX Box{0, 0, 0, Size, Size, 1};
        if (Kind == 2)
          F.List->CopyResource(Dest.Get(), Source.Get());
        else
          F.List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, Kind ? &Box : nullptr);
        F.barrier(Dest.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Result = F.dump(Dest.Get(), S.Format, N, Got);
      }
      if (SUCCEEDED(Result))
        Result = F.submit();
      static const char *const Names[] = {"multisample CopyTextureRegion",
                                          "multisample boxed CopyTextureRegion",
                                          "multisample CopyResource"};
      if (SUCCEEDED(Result))
        Result = compareSamples(named(Names[Kind], N), Got, countOracle(V, P));
      if (FAILED(Result))
        return Result;
    }
  return pass("msaa texture copies", Result);
}

//===----------------------------------------------------------------------===//
// video-render-targets
//===----------------------------------------------------------------------===//

// Render target views of NV12, P010 and P016 planes and of AYUV, which stock
// reports as RENDER_TARGET: each plane is cleared, then a triangle is drawn
// into its top-left corner at the plane's own resolution, and every byte is
// read back.
HRESULT exerciseVideoTargets(Context &Ctx) {
  const Color Clear{0.25f, 0.5f, 0.75f, 1.0f};
  const Color Ink{1, 0, 0.5f, 1};
  struct VideoFormat {
    DXGI_FORMAT Format;
    DXGI_FORMAT Planes[2];
    // The bytes of one cleared and one drawn texel of each plane.
    std::vector<unsigned char> Cleared[2], Drawn[2];
  };
  const VideoFormat Formats[] = {
      {DXGI_FORMAT_NV12,
       {DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8G8_UNORM},
       {{0x40}, {0x40, 0x80}},
       {{0xff}, {0xff, 0x00}}},
      {DXGI_FORMAT_P010,
       {DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16G16_UNORM},
       {{0x00, 0x40}, {0x00, 0x40, 0x00, 0x80}},
       {{0xff, 0xff}, {0xff, 0xff, 0x00, 0x00}}},
      {DXGI_FORMAT_P016,
       {DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16G16_UNORM},
       {{0x00, 0x40}, {0x00, 0x40, 0x00, 0x80}},
       {{0xff, 0xff}, {0xff, 0xff, 0x00, 0x00}}},
      {DXGI_FORMAT_AYUV,
       {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_UNKNOWN},
       {{0x40, 0x80, 0xbf, 0xff}, {}},
       {{0xff, 0x00, 0x80, 0xff}, {}}}};
  HRESULT Result = S_OK;
  for (const VideoFormat &V : Formats) {
    D3D12_FEATURE_DATA_FORMAT_SUPPORT Support{V.Format};
    Result = check("Video format support",
                   Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,
                                                   &Support, sizeof(Support)));
    if (SUCCEEDED(Result) &&
        !(Support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET)) {
      std::fprintf(stderr, "video format %d lacks RENDER_TARGET\n",
                   int(V.Format));
      Result = E_FAIL;
    }
    UINT PlaneCount = V.Planes[1] == DXGI_FORMAT_UNKNOWN ? 1 : 2;
    ComPtr<ID3D12PipelineState> Pipelines[2];
    for (UINT Plane = 0; Plane < PlaneCount && SUCCEEDED(Result); ++Plane) {
      Shape S;
      S.Format = V.Planes[Plane];
      S.Samples = 1;
      Result = createPipeline(Ctx, S, Pipelines[Plane]);
    }
    Frame F(Ctx);
    ComPtr<ID3D12Resource> Video;
    if (SUCCEEDED(Result))
      Result = F.begin();
    if (SUCCEEDED(Result))
      Result = F.texture(V.Format, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                         D3D12_RESOURCE_STATE_RENDER_TARGET, Video);
    for (UINT Plane = 0; Plane < PlaneCount && SUCCEEDED(Result); ++Plane) {
      D3D12_CPU_DESCRIPTOR_HANDLE Handle =
          F.RTVs->GetCPUDescriptorHandleForHeapStart();
      Handle.ptr +=
          SIZE_T(Plane) * Ctx.Device->GetDescriptorHandleIncrementSize(
                              D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
      D3D12_RENDER_TARGET_VIEW_DESC View{};
      View.Format = V.Planes[Plane];
      View.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
      View.Texture2D.PlaneSlice = Plane;
      Ctx.Device->CreateRenderTargetView(Video.Get(), &View, Handle);
      F.List->ClearRenderTargetView(Handle, Clear.data(), 0, nullptr);
      F.List->OMSetRenderTargets(1, &Handle, FALSE, nullptr);
      // The chroma plane has half the luma resolution, so a viewport of half
      // the size maps the same triangle onto its top-left corner.
      float Extent = Plane ? Size / 2.0f : float(Size);
      D3D12_VIEWPORT Viewport{0, 0, Extent, Extent, 0, 1};
      F.List->RSSetViewports(1, &Viewport);
      Result = F.draw(Pipelines[Plane].Get(),
                      {at(0, 0, Ink), at(16, 0, Ink), at(0, 16, Ink)});
    }
    if (FAILED(Result))
      return check("video render target", Result);
    F.barrier(Video.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
              D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_RESOURCE_DESC Desc = Video->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT Foot[2]{};
    UINT Rows[2];
    UINT64 RowBytes[2], Total = 0;
    Ctx.Device->GetCopyableFootprints(&Desc, 0, PlaneCount, 0, Foot, Rows,
                                      RowBytes, &Total);
    ComPtr<ID3D12Resource> Read;
    Result = check("Create video readback",
                   createBuffer(Ctx.Device, D3D12_HEAP_TYPE_READBACK, Total,
                                D3D12_RESOURCE_STATE_COPY_DEST, Read));
    if (FAILED(Result))
      return Result;
    for (UINT Plane = 0; Plane < PlaneCount; ++Plane) {
      D3D12_TEXTURE_COPY_LOCATION Dst{Read.Get(),
                                      D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      Dst.PlacedFootprint = Foot[Plane];
      D3D12_TEXTURE_COPY_LOCATION Src{
          Video.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      Src.SubresourceIndex = Plane;
      F.List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
    }
    Result = F.submit();
    unsigned char *Mapped = nullptr;
    if (SUCCEEDED(Result))
      Result = check("Map video readback",
                     Read->Map(0, nullptr, reinterpret_cast<void **>(&Mapped)));
    if (FAILED(Result))
      return Result;
    for (UINT Plane = 0; Plane < PlaneCount && SUCCEEDED(Result); ++Plane) {
      UINT TexelBytes = UINT(V.Cleared[Plane].size());
      // The drawn triangle covers the pixel centers strictly inside its
      // hypotenuse, which the top-left rule excludes.
      UINT Edge = Plane ? 8 : 16;
      for (UINT Y = 0; Y < Rows[Plane] && SUCCEEDED(Result); ++Y)
        for (UINT64 B = 0; B < RowBytes[Plane]; ++B) {
          UINT X = UINT(B / TexelBytes);
          const auto &Want =
              X + Y + 1 < Edge ? V.Drawn[Plane] : V.Cleared[Plane];
          unsigned char Got =
              Mapped[Foot[Plane].Offset +
                     UINT64(Y) * Foot[Plane].Footprint.RowPitch + B];
          if (Got != Want[B % TexelBytes]) {
            std::fprintf(stderr,
                         "video format %d plane %u row %u byte %llu: got "
                         "%02x expected %02x\n",
                         int(V.Format), Plane, Y,
                         static_cast<unsigned long long>(B), Got,
                         Want[B % TexelBytes]);
            Result = check("video render target", E_FAIL);
            break;
          }
        }
    }
    D3D12_RANGE Written{0, 0};
    Read->Unmap(0, &Written);
    if (FAILED(Result))
      return Result;
  }
  return pass("video render target clears and draws", Result);
}

struct ModeEntry {
  const wchar_t *Name;
  HRESULT (*Run)(Context &);
};

constexpr ModeEntry Modes[] = {
    {L"msaa-coverage", exerciseCoverage},
    {L"msaa-shading", exerciseShading},
    {L"msaa-resolve", exerciseResolve},
    {L"msaa-depth", exerciseDepth},
    {L"msaa-forced", exerciseForced},
    {L"sample-positions",
     [](Context &Ctx) { return exerciseSamplePositions(Ctx, false); }},
    {L"sample-positions-programmable",
     [](Context &Ctx) { return exerciseSamplePositions(Ctx, true); }},
    {L"msaa-format-support", exerciseFormatSupport},
    {L"msaa-share", exerciseShare},
    {L"msaa-share-to-owned",
     [](Context &Ctx) { return exerciseShareProcess(Ctx, false); }},
    {L"msaa-share-to-reference",
     [](Context &Ctx) { return exerciseShareProcess(Ctx, true); }},
    {L"msaa-share-import", exerciseShareImport},
    {L"msaa-views", exerciseViews},
    {L"msaa-target-positions", exerciseTargetPositions},
    {L"msaa-resolve-modes", exerciseResolveModes},
    {L"msaa-copies", exerciseCopies},
    {L"video-render-targets", exerciseVideoTargets},
};
} // namespace

bool isGraphicsMSAAMode(const wchar_t *Mode) {
  for (const auto &M : Modes)
    if (std::wcscmp(Mode, M.Name) == 0)
      return true;
  return false;
}

HRESULT exerciseGraphicsMSAA(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                             const wchar_t *Mode, const wchar_t *Prefix) {
  Context Ctx;
  Ctx.Device = Device;
  Ctx.Queue = Queue;
  Ctx.Prefix = Prefix;
  HRESULT Result = createRoots(Ctx);
  if (FAILED(Result))
    return Result;
  for (const auto &M : Modes)
    if (std::wcscmp(Mode, M.Name) == 0)
      return M.Run(Ctx);
  return E_INVALIDARG;
}
