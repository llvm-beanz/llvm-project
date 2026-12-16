//===- WarpGraphicsRasterProbe.cpp - Rasterizer probe cases ---------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Public-API checks of rasterizer state, rasterization rules, viewports and
// scissors, interpolation, system values, derivatives and clip distances,
// shared by the owned and stock WARP probes. Every expected value comes from
// an analytic model of D3D12 rasterization: 8-bit subpixel snapping with the
// top-left rule for triangles, the diamond-exit rule for aliased lines, and
// barycentric interpolation for attributes. Pixels whose outcome a model
// cannot decide robustly (centers within a tiny distance of an edge computed
// in floating point) are left unchecked.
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
#include <optional>
#include <random>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

bool isGraphicsRasterMode(const wchar_t *Mode);
HRESULT exerciseGraphicsRaster(ID3D12Device *Device, ID3D12CommandQueue *Queue,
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
using Expect = std::optional<Color>;
constexpr Color White{1, 1, 1, 1};

struct Vertex {
  float P[4];
  Color C;
  Color A;
  // Viewport and render-target slice, as floats the vertex shader converts.
  float I[2];
};

constexpr D3D12_INPUT_ELEMENT_DESC Elements[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0,
     D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16,
     D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"ATTR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 32,
     D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"INDEX", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 48,
     D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};

// A vertex at 32x32 viewport pixel coordinates (X, Y), scaled to clip-space
// w = W, with clip-space depth Z * W.
Vertex at(double X, double Y, const Color &C = White, const Color &A = {},
          float W = 1.0f, float Z = 0.5f) {
  Vertex V{};
  V.P[0] = float(X / 16.0 - 1.0) * W;
  V.P[1] = float(1.0 - Y / 16.0) * W;
  V.P[2] = Z * W;
  V.P[3] = W;
  V.C = C;
  V.A = A;
  return V;
}

// The full-viewport D3D viewport the probes use by default.
constexpr D3D12_VIEWPORT FullViewport{0, 0, Size, Size, 0, 1};

// Screen position of \p V through \p VP: clip position times 1/w times the
// viewport half-extent plus the viewport center, in single precision.
std::array<double, 2> screenOf(const Vertex &V,
                               const D3D12_VIEWPORT &VP = FullViewport) {
  float RHW = 1.0f / V.P[3];
  float ScaleX = VP.Width * 0.5f, ScaleY = -VP.Height * 0.5f;
  float OffsetX = VP.Width * 0.5f + VP.TopLeftX,
        OffsetY = VP.TopLeftY + VP.Height * 0.5f;
  float X = V.P[0] * RHW, Y = V.P[1] * RHW;
  X = X * ScaleX;
  Y = Y * ScaleY;
  return {double(X + OffsetX), double(Y + OffsetY)};
}

struct Fixed {
  std::int64_t X, Y;
};

// D3D snaps screen positions to 1/256 pixel, rounding half to even.
Fixed snap(const std::array<double, 2> &P) {
  return {std::int64_t(std::nearbyint(P[0] * 256.0)),
          std::int64_t(std::nearbyint(P[1] * 256.0))};
}

// Whether the triangle covers pixel (PX, PY) under the top-left rule, with
// exact integer edge functions of snapped vertices. Zero-area triangles
// cover nothing.
bool covers(std::array<Fixed, 3> V, int PX, int PY) {
  auto Edge = [](const Fixed &A, const Fixed &B, std::int64_t X,
                 std::int64_t Y) {
    return (B.X - A.X) * (Y - A.Y) - (B.Y - A.Y) * (X - A.X);
  };
  std::int64_t Area = Edge(V[0], V[1], V[2].X, V[2].Y);
  if (Area == 0)
    return false;
  if (Area < 0)
    std::swap(V[1], V[2]);
  std::int64_t X = std::int64_t(PX) * 256 + 128,
               Y = std::int64_t(PY) * 256 + 128;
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

bool covers(const Vertex &A, const Vertex &B, const Vertex &C, int PX, int PY,
            const D3D12_VIEWPORT &VP = FullViewport) {
  return covers(
      {snap(screenOf(A, VP)), snap(screenOf(B, VP)), snap(screenOf(C, VP))}, PX,
      PY);
}

// Homogeneous coverage of a clip-space triangle that may cross w = 0, with
// z = w / 2 so near clipping keeps exactly its w > 0 part: a pixel is
// covered when its NDC point is a positive combination of the three clip
// positions. Returns nullopt for pixels within 1/32 pixel of an edge.
std::optional<bool> homogeneousCovers(const std::array<Vertex, 3> &V, UINT PX,
                                      UINT PY) {
  auto At = [&](double SX, double SY) -> std::optional<bool> {
    double X = SX / 16.0 - 1.0, Y = 1.0 - SY / 16.0;
    double M[3][3];
    for (unsigned I = 0; I < 3; ++I) {
      M[0][I] = V[I].P[0];
      M[1][I] = V[I].P[1];
      M[2][I] = V[I].P[3];
    }
    auto Det = [](double A[3][3]) {
      return A[0][0] * (A[1][1] * A[2][2] - A[1][2] * A[2][1]) -
             A[0][1] * (A[1][0] * A[2][2] - A[1][2] * A[2][0]) +
             A[0][2] * (A[1][0] * A[2][1] - A[1][1] * A[2][0]);
    };
    double D = Det(M);
    if (D == 0)
      return false;
    double R[3] = {X, Y, 1.0};
    bool All = true;
    for (unsigned I = 0; I < 3; ++I) {
      double N[3][3];
      std::memcpy(N, M, sizeof(N));
      for (unsigned J = 0; J < 3; ++J)
        N[J][I] = R[J];
      All &= Det(N) / D > 0;
    }
    return All;
  };
  double CX = PX + 0.5, CY = PY + 0.5;
  constexpr double E = 1.0 / 32;
  auto Center = At(CX, CY);
  for (auto [DX, DY] : {std::pair{-E, 0.0}, std::pair{E, 0.0},
                        std::pair{0.0, -E}, std::pair{0.0, E}})
    if (At(CX + DX, CY + DY) != Center)
      return std::nullopt;
  return Center;
}

// Coverage of an aliased line from A to B, snapped to the subpixel grid, by
// the D3D10+ rule WARP implements. Each endpoint belongs to the pixel whose
// center is ceil(p) - 0.5 when it lies in that pixel's diamond. A start
// inside its diamond is extended to just behind that center and an end
// inside its diamond is cut to just short of it, along the major axis. A
// pixel is drawn when the adjusted segment crosses the diamond's vertical
// or horizontal axis strictly inside the diamond; bottom corners, and right
// corners of y-major lines, are inclusive. Evaluated with every comparison
// loosened and tightened by \p Slack; returns nullopt if those disagree.
std::optional<bool> lineCovers(std::array<double, 2> A, std::array<double, 2> B,
                               UINT PX, UINT PY) {
  auto Eval = [&](float Slack) {
    float X0 = float(snap(A).X) / 256.0f, Y0 = float(snap(A).Y) / 256.0f;
    float X1 = float(snap(B).X) / 256.0f, Y1 = float(snap(B).Y) / 256.0f;
    float DX = X1 - X0, DY = Y1 - Y0;
    bool XMajor = std::fabs(DX) >= std::fabs(DY);
    auto InDiamond = [&](float X, float Y, float CX, float CY) {
      float D = std::fabs(X - CX) + std::fabs(Y - CY);
      bool Inclusive = Y > CY || (Y == CY && !XMajor && X > CX);
      return Inclusive ? D <= 0.5f + Slack : D < 0.5f + Slack;
    };
    float C0X = std::ceil(X0) - 0.5f, C0Y = std::ceil(Y0) - 0.5f;
    float C1X = std::ceil(X1) - 0.5f, C1Y = std::ceil(Y1) - 0.5f;
    bool StartIn = InDiamond(X0, Y0, C0X, C0Y);
    bool EndIn = InDiamond(X1, Y1, C1X, C1Y);
    if (StartIn && EndIn && C0X == C1X && C0Y == C1Y)
      return false;
    constexpr float Step = 1.0f / 256.0f;
    float SX = X0, SY = Y0;
    auto Adjust = [&](float PX0, float PY0, float CX, float CY, bool Start) {
      float AX, AY;
      if (XMajor) {
        AX = (PX0 - CX) + (DX > 0 ? Step : -Step);
        AY = (DY / DX) * AX;
      } else {
        AY = (PY0 - CY) + (DY > 0 ? Step : -Step);
        AX = (DX / DY) * AY;
      }
      if (Start) {
        SX -= AX;
        SY -= AY;
        DX += AX;
        DY += AY;
      } else {
        DX -= AX;
        DY -= AY;
      }
    };
    if (StartIn)
      Adjust(SX, SY, C0X, C0Y, true);
    if (EndIn)
      Adjust(SX + DX, SY + DY, C1X, C1Y, false);
    float CX = PX + 0.5f, CY = PY + 0.5f;
    float H = 0.5f + Slack;
    float TX = (SX - CX) * (-1.0f / DX);
    if (TX >= -Slack && TX <= 1.0f + Slack) {
      float YD = SY - CY + DY * TX;
      if (YD > -H && YD < H)
        return true;
    }
    float TY = (SY - CY) * (-1.0f / DY);
    if (TY >= -Slack && TY <= 1.0f + Slack) {
      float XD = SX - CX + DX * TY;
      if (XD > -H && XD < H)
        return true;
    }
    return false;
  };
  bool Loose = Eval(1.0f / 512), Tight = Eval(-1.0f / 512);
  if (Loose != Tight)
    return std::nullopt;
  return Tight;
}

// One copied-back subresource with tightly packed rows.
struct Plane {
  std::vector<unsigned char> Bytes;
  UINT Width = 0, Height = 0;
  UINT64 RowBytes = 0;
  Color color(UINT X, UINT Y) const {
    Color Value{};
    std::memcpy(&Value, Bytes.data() + Y * RowBytes + X * sizeof(Color),
                sizeof(Color));
    return Value;
  }
};

using Oracle = std::function<Expect(UINT, UINT)>;

HRESULT compare(const std::string &Name, const Plane &Got, const Oracle &Want,
                float Tolerance = 1e-5f) {
  unsigned Mismatches = 0;
  for (UINT Y = 0; Y < Got.Height; ++Y)
    for (UINT X = 0; X < Got.Width; ++X) {
      Expect W = Want(X, Y);
      if (!W)
        continue;
      Color G = Got.color(X, Y);
      bool Same = true;
      for (unsigned C = 0; C < 4; ++C)
        Same &= std::fabs((*W)[C] - G[C]) <=
                Tolerance * std::max(1.0f, std::fabs((*W)[C]));
      if (!Same && ++Mismatches <= 8)
        std::fprintf(stderr,
                     "%s (%u,%u): got (%.6f %.6f %.6f %.6f) expected "
                     "(%.6f %.6f %.6f %.6f)\n",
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

HRESULT compareMarks(const std::string &Name,
                     const std::vector<std::uint32_t> &Got,
                     const std::function<std::optional<UINT>(UINT, UINT)> &W) {
  unsigned Mismatches = 0;
  for (UINT Y = 0; Y < Size; ++Y)
    for (UINT X = 0; X < Size; ++X) {
      auto Want = W(X, Y);
      if (Want && *Want != Got[Y * Size + X] && ++Mismatches <= 8)
        std::fprintf(stderr, "%s mark (%u,%u): got %u expected %u\n",
                     Name.c_str(), X, Y, Got[Y * Size + X], *Want);
    }
  if (Mismatches) {
    std::fprintf(stderr, "%s: %u mismatched marks\n", Name.c_str(), Mismatches);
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
  return check("Wait for raster queue", Result);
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
  // Input layout only; input layout plus one pixel root UAV at u0.
  ComPtr<ID3D12RootSignature> Root, UAVRoot;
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

HRESULT createRoots(Context &Ctx) {
  auto Create = [&](const D3D12_ROOT_SIGNATURE_DESC &Desc,
                    ComPtr<ID3D12RootSignature> &Root) {
    ComPtr<ID3DBlob> Blob, Error;
    HRESULT Result =
        check("Serialize raster root",
              D3D12SerializeRootSignature(&Desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                          &Blob, &Error));
    if (FAILED(Result))
      return Result;
    return check("Create raster root",
                 Ctx.Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                                 Blob->GetBufferSize(),
                                                 IID_PPV_ARGS(&Root)));
  };
  D3D12_ROOT_SIGNATURE_DESC Desc{};
  Desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
  HRESULT Result = Create(Desc, Ctx.Root);
  D3D12_ROOT_PARAMETER UAV{};
  UAV.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  UAV.Descriptor = {0, 0};
  UAV.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  Desc.NumParameters = 1;
  Desc.pParameters = &UAV;
  if (SUCCEEDED(Result))
    Result = Create(Desc, Ctx.UAVRoot);
  return Result;
}

D3D12_RASTERIZER_DESC rasterState() {
  D3D12_RASTERIZER_DESC Desc{};
  Desc.FillMode = D3D12_FILL_MODE_SOLID;
  Desc.CullMode = D3D12_CULL_MODE_NONE;
  Desc.DepthClipEnable = TRUE;
  return Desc;
}

struct Shape {
  const wchar_t *VS = L"ClipVS";
  const wchar_t *PS = L"ColorPS";
  D3D12_PRIMITIVE_TOPOLOGY_TYPE Type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  D3D12_RASTERIZER_DESC Raster = rasterState();
  // Additive blending counts coverage in every channel.
  bool Additive = false;
  // No render target: the pixel shader only writes the root UAV.
  bool Target = true;
  bool UAV = false;
  D3D12_INDEX_BUFFER_STRIP_CUT_VALUE Cut =
      D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
};

HRESULT createPipeline(Context &Ctx, const Shape &S,
                       ComPtr<ID3D12PipelineState> &Pipeline) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc{};
  Desc.pRootSignature = S.UAV ? Ctx.UAVRoot.Get() : Ctx.Root.Get();
  HRESULT Result = Ctx.shader(S.VS, Desc.VS);
  if (SUCCEEDED(Result))
    Result = Ctx.shader(S.PS, Desc.PS);
  if (FAILED(Result))
    return Result;
  auto &Blend = Desc.BlendState.RenderTarget[0];
  Blend.BlendEnable = S.Additive;
  Blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  Blend.SrcBlend = Blend.SrcBlendAlpha = D3D12_BLEND_ONE;
  Blend.DestBlend = Blend.DestBlendAlpha =
      S.Additive ? D3D12_BLEND_ONE : D3D12_BLEND_ZERO;
  Blend.BlendOp = Blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
  Blend.LogicOp = D3D12_LOGIC_OP_NOOP;
  Desc.SampleMask = UINT_MAX;
  Desc.RasterizerState = S.Raster;
  Desc.DepthStencilState.DepthEnable = FALSE;
  Desc.InputLayout = {Elements, UINT(std::size(Elements))};
  Desc.IBStripCutValue = S.Cut;
  Desc.PrimitiveTopologyType = S.Type;
  Desc.NumRenderTargets = S.Target ? 1 : 0;
  Desc.RTVFormats[0] =
      S.Target ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_UNKNOWN;
  Desc.SampleDesc.Count = 1;
  return check(
      "Create raster pipeline",
      Ctx.Device->CreateGraphicsPipelineState(&Desc, IID_PPV_ARGS(&Pipeline)));
}

// One recorded command list: an optional R32G32B32A32_FLOAT render target
// with \p Layers array slices, an optional UAV counter buffer of one word
// per pixel, uploads and readbacks.
class Frame {
public:
  explicit Frame(Context &Ctx) : Ctx(Ctx) {}

  HRESULT begin(bool Target = true, UINT Layers = 1, bool Marks = false,
                const Color &Clear = {0, 0, 0, 0}) {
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
    if (SUCCEEDED(Result) && Target) {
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
        if (Layers > 1) {
          View.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
          View.Texture2DArray = {0, 0, Layers, 0};
        } else {
          View.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        }
        Device->CreateRenderTargetView(Target_.Get(), &View, RTV);
        List->ClearRenderTargetView(RTV, Clear.data(), 0, nullptr);
        List->OMSetRenderTargets(1, &RTV, FALSE, nullptr);
      }
    }
    if (SUCCEEDED(Result) && Marks) {
      Result =
          check("Create marks",
                createBuffer(Device, D3D12_HEAP_TYPE_DEFAULT, Size * Size * 4,
                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS, Marks_,
                             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
    }
    if (FAILED(Result))
      return Result;
    if (!Target)
      List->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
    if (Marks) {
      List->SetGraphicsRootSignature(Ctx.UAVRoot.Get());
      List->SetGraphicsRootUnorderedAccessView(0,
                                               Marks_->GetGPUVirtualAddress());
    } else {
      List->SetGraphicsRootSignature(Ctx.Root.Get());
    }
    viewport(FullViewport);
    return S_OK;
  }

  void viewport(const D3D12_VIEWPORT &VP,
                const D3D12_RECT &Scissor = {0, 0, LONG(Size), LONG(Size)}) {
    List->RSSetViewports(1, &VP);
    List->RSSetScissorRects(1, &Scissor);
  }

  void viewports(const std::vector<D3D12_VIEWPORT> &VPs,
                 const std::vector<D3D12_RECT> &Scissors) {
    List->RSSetViewports(UINT(VPs.size()), VPs.data());
    List->RSSetScissorRects(UINT(Scissors.size()), Scissors.data());
  }

  HRESULT draw(ID3D12PipelineState *Pipeline, D3D_PRIMITIVE_TOPOLOGY Topology,
               const std::vector<Vertex> &Vertices,
               const std::vector<std::uint32_t> *Indices = nullptr,
               UINT Instances = 1) {
    ComPtr<ID3D12Resource> Upload;
    UINT64 VertexBytes = Vertices.size() * sizeof(Vertex);
    UINT64 IndexBytes = Indices ? Indices->size() * 4 : 0;
    HRESULT Result =
        check("Create vertex upload",
              createBuffer(Ctx.Device, D3D12_HEAP_TYPE_UPLOAD,
                           std::max<UINT64>(VertexBytes + IndexBytes, 4),
                           D3D12_RESOURCE_STATE_GENERIC_READ, Upload));
    void *Mapped = nullptr;
    D3D12_RANGE Empty{0, 0};
    if (SUCCEEDED(Result))
      Result = check("Map vertex upload", Upload->Map(0, &Empty, &Mapped));
    if (FAILED(Result))
      return Result;
    if (VertexBytes)
      std::memcpy(Mapped, Vertices.data(), size_t(VertexBytes));
    if (IndexBytes)
      std::memcpy(static_cast<unsigned char *>(Mapped) + VertexBytes,
                  Indices->data(), size_t(IndexBytes));
    Upload->Unmap(0, nullptr);
    D3D12_VERTEX_BUFFER_VIEW View{Upload->GetGPUVirtualAddress(),
                                  UINT(std::max<UINT64>(VertexBytes, 4)),
                                  sizeof(Vertex)};
    List->SetPipelineState(Pipeline);
    List->IASetPrimitiveTopology(Topology);
    List->IASetVertexBuffers(0, 1, &View);
    if (Indices) {
      D3D12_INDEX_BUFFER_VIEW IB{Upload->GetGPUVirtualAddress() + VertexBytes,
                                 UINT(IndexBytes), DXGI_FORMAT_R32_UINT};
      List->IASetIndexBuffer(&IB);
      List->DrawIndexedInstanced(UINT(Indices->size()), Instances, 0, 0, 0);
    } else {
      List->DrawInstanced(UINT(Vertices.size()), Instances, 0, 0);
    }
    Keep.push_back(Upload);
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
    Readback Entry;
    UINT64 Total = 0;
    Ctx.Device->GetCopyableFootprints(&Desc, Layer, 1, 0, &Entry.Footprint,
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
    D3D12_TEXTURE_COPY_LOCATION Src{Target_.Get(),
                                    D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    Src.SubresourceIndex = Layer;
    List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
    Entry.Out = &Out;
    Reads.push_back(std::move(Entry));
    return S_OK;
  }

  // Records a copy of the UAV counters; filled by submit().
  HRESULT readMarks(std::vector<std::uint32_t> &Out) {
    HRESULT Result = check(
        "Create marks readback",
        createBuffer(Ctx.Device, D3D12_HEAP_TYPE_READBACK, Size * Size * 4,
                     D3D12_RESOURCE_STATE_COPY_DEST, MarksReadback));
    if (FAILED(Result))
      return Result;
    transition(Marks_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
    List->CopyBufferRegion(MarksReadback.Get(), 0, Marks_.Get(), 0,
                           Size * Size * 4);
    MarksOut = &Out;
    return S_OK;
  }

  HRESULT submit() {
    HRESULT Result = check("Close raster list", List->Close());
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
    if (SUCCEEDED(Result) && MarksOut) {
      std::uint32_t *Words = nullptr;
      Result = check(
          "Map marks",
          MarksReadback->Map(0, nullptr, reinterpret_cast<void **>(&Words)));
      if (SUCCEEDED(Result)) {
        MarksOut->assign(Words, Words + Size * Size);
        D3D12_RANGE Written{0, 0};
        MarksReadback->Unmap(0, &Written);
      }
    }
    return Result;
  }

  Context &Ctx;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  ComPtr<ID3D12DescriptorHeap> RTVs;
  ComPtr<ID3D12Resource> Target_, Marks_, MarksReadback;
  D3D12_CPU_DESCRIPTOR_HANDLE RTV{};
  std::vector<ComPtr<ID3D12Resource>> Keep;

private:
  void transition(ID3D12Resource *Resource, D3D12_RESOURCE_STATES Before,
                  D3D12_RESOURCE_STATES After) {
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Transition = {Resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          Before, After};
    List->ResourceBarrier(1, &Barrier);
  }

  struct Readback {
    ComPtr<ID3D12Resource> Buffer;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT Footprint{};
    UINT Rows = 0;
    UINT64 RowBytes = 0;
    Plane *Out = nullptr;
  };
  std::vector<Readback> Reads;
  std::vector<std::uint32_t> *MarksOut = nullptr;
  bool Transitioned = false;
};

// Draws \p Vertices once with \p S and reads back the target.
HRESULT render(Context &Ctx, const Shape &S, D3D_PRIMITIVE_TOPOLOGY Topology,
               const std::vector<Vertex> &Vertices, Plane &Out,
               const std::vector<std::uint32_t> *Indices = nullptr) {
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createPipeline(Ctx, S, Pipeline);
  Frame F(Ctx);
  if (SUCCEEDED(Result))
    Result = F.begin();
  if (SUCCEEDED(Result))
    Result = F.draw(Pipeline.Get(), Topology, Vertices, Indices);
  if (SUCCEEDED(Result))
    Result = F.readTarget(0, Out);
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}

Shape additive(const wchar_t *PS = L"ColorPS") {
  Shape S;
  S.PS = PS;
  S.Additive = true;
  return S;
}

// The coverage count of a triangle list under the top-left rule.
Oracle countOracle(const std::vector<Vertex> &V,
                   const D3D12_VIEWPORT &VP = FullViewport) {
  std::vector<std::array<Fixed, 3>> Tris;
  for (size_t I = 0; I + 2 < V.size(); I += 3)
    Tris.push_back({snap(screenOf(V[I], VP)), snap(screenOf(V[I + 1], VP)),
                    snap(screenOf(V[I + 2], VP))});
  return [Tris](UINT X, UINT Y) -> Expect {
    float N = 0;
    for (const auto &T : Tris)
      N += covers(T, int(X), int(Y));
    return Color{N, N, N, N};
  };
}

double randomCoordinate(std::mt19937 &Rng) {
  // Pixel corners and centers exercise the tie rules; other positions land
  // anywhere on the subpixel grid. Positions stay inside the viewport, where
  // no clipping rounds them before the tie rules apply.
  int Whole = int(Rng() % 32);
  int Fraction;
  switch (Rng() % 4) {
  case 0:
    Fraction = 0;
    break;
  case 1:
    Fraction = 128;
    break;
  default:
    Fraction = int(Rng() % 256);
    break;
  }
  return Whole + Fraction / 256.0;
}

// Triangles with vertices on the subpixel grid, many with edges through pixel
// centers, counted additively against the top-left rule.
HRESULT topLeftCase(Context &Ctx) {
  std::mt19937 Rng(1234);
  std::vector<Vertex> V;
  for (unsigned I = 0; I < 64; ++I) {
    double X0 = randomCoordinate(Rng), Y0 = randomCoordinate(Rng);
    // Small triangles keep the overlap count low.
    auto Near = [&](double C) {
      return std::clamp(C + int(Rng() % 13) - 6 + (Rng() % 3) * 0.5, 0.0, 32.0);
    };
    V.push_back(at(X0, Y0));
    V.push_back(at(Near(X0), Near(Y0)));
    V.push_back(at(Near(X0), Near(Y0)));
  }
  Plane Out;
  HRESULT Result =
      render(Ctx, additive(), D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, V, Out);
  if (SUCCEEDED(Result))
    Result = compare("top-left rule", Out, countOracle(V));
  return pass("raster top-left rule", Result);
}

// A jittered mesh sharing every interior edge covers each pixel inside it
// exactly once.
HRESULT watertightCase(Context &Ctx) {
  std::mt19937 Rng(99);
  constexpr unsigned N = 7;
  std::array<std::array<std::array<double, 2>, N>, N> Grid;
  for (unsigned J = 0; J < N; ++J)
    for (unsigned I = 0; I < N; ++I) {
      double JX = (I == 0 || I == N - 1) ? 0 : int(Rng() % 257) - 128;
      double JY = (J == 0 || J == N - 1) ? 0 : int(Rng() % 257) - 128;
      Grid[J][I] = {2.5 + I * 4.5 + JX / 256.0, 2.5 + J * 4.5 + JY / 256.0};
    }
  std::vector<Vertex> V;
  for (unsigned J = 0; J + 1 < N; ++J)
    for (unsigned I = 0; I + 1 < N; ++I) {
      auto P = [&](unsigned A, unsigned B) {
        return at(Grid[B][A][0], Grid[B][A][1]);
      };
      // Alternate the diagonal so both orientations share edges.
      if ((I + J) % 2) {
        V.insert(V.end(), {P(I, J), P(I + 1, J), P(I + 1, J + 1)});
        V.insert(V.end(), {P(I, J), P(I + 1, J + 1), P(I, J + 1)});
      } else {
        V.insert(V.end(), {P(I, J), P(I + 1, J), P(I, J + 1)});
        V.insert(V.end(), {P(I + 1, J + 1), P(I, J + 1), P(I + 1, J)});
      }
    }
  Plane Out;
  HRESULT Result =
      render(Ctx, additive(), D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, V, Out);
  Oracle Count = countOracle(V);
  if (SUCCEEDED(Result))
    Result = compare("watertight mesh", Out, [&](UINT X, UINT Y) -> Expect {
      Expect C = Count(X, Y);
      // The mesh is watertight: no pixel is covered twice.
      if ((*C)[0] > 1)
        return Color{-1, -1, -1, -1};
      return C;
    });
  return pass("raster watertight mesh", Result);
}

// Zero-area triangles and triangles with a NaN or infinite position draw
// nothing; an ordinary triangle in the same draw still renders.
HRESULT degenerateCase(Context &Ctx) {
  const float NaN = std::numeric_limits<float>::quiet_NaN();
  const float Inf = std::numeric_limits<float>::infinity();
  std::vector<Vertex> V = {// Collinear through pixel centers.
                           at(2.5, 2.5), at(10.5, 10.5), at(20.5, 20.5),
                           // Repeated vertex.
                           at(5.5, 20.5), at(25.5, 28.5), at(5.5, 20.5),
                           // All three vertices equal.
                           at(16.5, 16.5), at(16.5, 16.5), at(16.5, 16.5)};
  for (float Bad : {NaN, Inf, -Inf}) {
    for (unsigned C : {0u, 1u, 3u}) {
      Vertex A = at(-8, -8), B = at(40, -8), D = at(-8, 40);
      B.P[C] = Bad;
      V.insert(V.end(), {A, B, D});
    }
  }
  std::vector<Vertex> Good = {at(1, 1), at(4, 1), at(1, 4)};
  V.insert(V.end(), Good.begin(), Good.end());
  Plane Out;
  HRESULT Result =
      render(Ctx, additive(), D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, V, Out);
  if (SUCCEEDED(Result))
    Result = compare("degenerate triangles", Out, countOracle(Good));
  return pass("raster degenerate and non-finite triangles", Result);
}

// Points are one pixel: the 1x1 square around the position under the
// top-left rule.
HRESULT pointCase(Context &Ctx) {
  std::mt19937 Rng(7);
  std::vector<Vertex> V;
  std::vector<Vertex> Squares;
  for (unsigned I = 0; I < 48; ++I) {
    double X = randomCoordinate(Rng), Y = randomCoordinate(Rng);
    V.push_back(at(X, Y));
    Vertex TL = at(X - 0.5, Y - 0.5), TR = at(X + 0.5, Y - 0.5),
           BL = at(X - 0.5, Y + 0.5), BR = at(X + 0.5, Y + 0.5);
    Squares.insert(Squares.end(), {TL, TR, BL, TR, BR, BL});
  }
  Shape S = additive();
  S.Type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
  Plane Out;
  HRESULT Result = render(Ctx, S, D3D_PRIMITIVE_TOPOLOGY_POINTLIST, V, Out);
  if (SUCCEEDED(Result))
    Result = compare("points", Out, countOracle(Squares));
  return pass("raster points", Result);
}

// Triangles crossing w = 0 keep only their w > 0 part after near clipping;
// triangles entirely behind the eye draw nothing.
HRESULT homogeneousCase(Context &Ctx) {
  auto Clip = [](float X, float Y, float W) {
    Vertex V{};
    V.P[0] = X;
    V.P[1] = Y;
    V.P[2] = 0.5f * W;
    V.P[3] = W;
    V.C = White;
    return V;
  };
  std::vector<std::array<Vertex, 3>> Tris = {
      {Clip(-0.6f, -0.7f, 1.0f), Clip(0.8f, -0.4f, 1.5f),
       Clip(0.3f, 0.9f, -0.5f)},
      {Clip(0.2f, 0.3f, -1.0f), Clip(-0.9f, 0.6f, 0.75f),
       Clip(0.5f, -0.8f, 2.0f)},
      {Clip(0.1f, 0.2f, -1.0f), Clip(-0.4f, 0.6f, -0.5f),
       Clip(0.5f, -0.3f, -2.0f)},
  };
  std::vector<Vertex> V;
  for (const auto &T : Tris)
    V.insert(V.end(), T.begin(), T.end());
  Plane Out;
  HRESULT Result =
      render(Ctx, additive(), D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, V, Out);
  if (SUCCEEDED(Result))
    Result =
        compare("homogeneous clipping", Out, [&](UINT X, UINT Y) -> Expect {
          float N = 0;
          for (const auto &T : Tris) {
            auto C = homogeneousCovers(T, X, Y);
            if (!C)
              return std::nullopt;
            N += *C;
          }
          return Color{N, N, N, N};
        });
  return pass("raster w < 0 clipping", Result);
}

// Triangles reaching far outside the viewport, including past any guard
// band, rasterize the same as their visible part.
HRESULT largeCase(Context &Ctx) {
  std::vector<std::array<Vertex, 3>> Tris = {
      {at(-3000, -2000), at(5000, -1000), at(-1000, 7000)},
      {at(-1e6, 33.0 - 1e6), at(1e6, 1e6 - 37.0), at(-1e6, 1e6)},
      {at(1e7, -1e7), at(3e7, 2e7), at(-2e7, 3e7)},
  };
  std::vector<Vertex> V;
  for (const auto &T : Tris)
    V.insert(V.end(), T.begin(), T.end());
  Plane Out;
  HRESULT Result =
      render(Ctx, additive(), D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, V, Out);
  if (SUCCEEDED(Result))
    Result = compare("large triangles", Out, [&](UINT X, UINT Y) -> Expect {
      float N = 0;
      for (const auto &T : Tris) {
        auto C = homogeneousCovers(T, X, Y);
        if (!C)
          return std::nullopt;
        N += *C;
      }
      return Color{N, N, N, N};
    });
  return pass("raster large triangles", Result);
}

HRESULT exerciseRasterRules(Context &Ctx) {
  HRESULT Status = S_OK;
  for (auto *Case : {topLeftCase, watertightCase, degenerateCase, pointCase,
                     homogeneousCase, largeCase})
    if (FAILED(Case(Ctx)))
      Status = E_FAIL;
  return Status;
}

// Screen-space coverage of a triangle's wireframe: each edge is an aliased
// line from its first to its second vertex, in API vertex order.
std::optional<float> wireCount(const std::array<std::array<double, 2>, 3> &P,
                               UINT X, UINT Y) {
  float N = 0;
  for (unsigned I = 0; I < 3; ++I) {
    auto C = lineCovers(P[I], P[(I + 1) % 3], X, Y);
    if (!C)
      return std::nullopt;
    N += *C;
  }
  return N;
}

// Every cull mode and winding convention, solid and wireframe, with facing
// and primitive ID read back.
HRESULT cullFillCase(Context &Ctx, D3D12_FILL_MODE Fill, D3D12_CULL_MODE Cull,
                     bool CounterClockwise) {
  std::string Name =
      std::string(Fill == D3D12_FILL_MODE_WIREFRAME ? "wireframe" : "solid") +
      (Cull == D3D12_CULL_MODE_NONE    ? " cull-none"
       : Cull == D3D12_CULL_MODE_FRONT ? " cull-front"
                                       : " cull-back") +
      (CounterClockwise ? " front-ccw" : " front-cw");
  // Clockwise and counterclockwise on screen, with axis-aligned, diagonal
  // and general edges.
  std::vector<std::array<std::array<double, 2>, 3>> Tris = {
      {{{2.5, 2.5}, {13.5, 2.5}, {2.5, 13.5}}},
      {{{17.5, 2.5}, {17.5, 13.5}, {29.5, 2.5}}},
      {{{3.5, 18.5}, {14.5, 21.5}, {6.5, 29.5}}},
      {{{18.5, 17.5}, {22.5, 30.5}, {29.5, 19.5}}},
  };
  std::vector<Vertex> V;
  for (const auto &T : Tris)
    for (const auto &P : T)
      V.push_back(at(P[0], P[1]));
  Shape S = additive(L"FacePS");
  S.Raster.FillMode = Fill;
  S.Raster.CullMode = Cull;
  S.Raster.FrontCounterClockwise = CounterClockwise;
  Plane Out;
  HRESULT Result = render(Ctx, S, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, V, Out);
  if (FAILED(Result))
    return Result;
  Result = compare(Name, Out, [&](UINT X, UINT Y) -> Expect {
    Color Sum{0, 0, 0, 0};
    for (unsigned I = 0; I < Tris.size(); ++I) {
      const auto &T = Tris[I];
      double Area = (T[1][0] - T[0][0]) * (T[2][1] - T[0][1]) -
                    (T[1][1] - T[0][1]) * (T[2][0] - T[0][0]);
      bool Clockwise = Area > 0;
      bool Front = Clockwise != CounterClockwise;
      if ((Cull == D3D12_CULL_MODE_FRONT && Front) ||
          (Cull == D3D12_CULL_MODE_BACK && !Front))
        continue;
      float N;
      if (Fill == D3D12_FILL_MODE_WIREFRAME) {
        auto C = wireCount(T, X, Y);
        if (!C)
          return std::nullopt;
        N = *C;
      } else {
        N = covers(V[I * 3], V[I * 3 + 1], V[I * 3 + 2], int(X), int(Y));
      }
      Sum[0] += Front ? N : 0;
      Sum[1] += N * I;
      Sum[3] += N;
    }
    return Sum;
  });
  return pass("cull-fill " + Name, Result);
}

HRESULT exerciseCullFill(Context &Ctx) {
  HRESULT Status = S_OK;
  for (auto Fill : {D3D12_FILL_MODE_SOLID, D3D12_FILL_MODE_WIREFRAME})
    for (auto Cull :
         {D3D12_CULL_MODE_NONE, D3D12_CULL_MODE_FRONT, D3D12_CULL_MODE_BACK})
      for (bool CCW : {false, true})
        if (FAILED(cullFillCase(Ctx, Fill, Cull, CCW)))
          Status = E_FAIL;
  return Status;
}

// Random segments on the subpixel grid whose diamond-exit coverage is
// unambiguous.
std::vector<std::array<std::array<double, 2>, 2>>
randomSegments(std::mt19937 &Rng, unsigned Count) {
  std::vector<std::array<std::array<double, 2>, 2>> Out;
  while (Out.size() < Count) {
    std::array<std::array<double, 2>, 2> S;
    for (auto &P : S)
      P = {(Rng() % (34 * 256)) / 256.0 - 1.0,
           (Rng() % (34 * 256)) / 256.0 - 1.0};
    bool Clear = true;
    for (UINT Y = 0; Y < Size && Clear; ++Y)
      for (UINT X = 0; X < Size && Clear; ++X)
        Clear = lineCovers(S[0], S[1], X, Y).has_value();
    if (Clear)
      Out.push_back(S);
  }
  return Out;
}

HRESULT aliasedLineCase(Context &Ctx, bool Strip) {
  std::mt19937 Rng(Strip ? 77 : 55);
  std::vector<std::array<std::array<double, 2>, 2>> Segments;
  std::vector<Vertex> V;
  if (Strip) {
    // A strip shares each interior vertex between two segments.
    for (unsigned Attempt = 0; Segments.size() < 12; ++Attempt) {
      auto Next = randomSegments(Rng, 1)[0];
      if (!Segments.empty()) {
        Next[0] = Segments.back()[1];
        bool Clear = true;
        for (UINT Y = 0; Y < Size && Clear; ++Y)
          for (UINT X = 0; X < Size && Clear; ++X)
            Clear = lineCovers(Next[0], Next[1], X, Y).has_value();
        if (!Clear)
          continue;
      }
      Segments.push_back(Next);
    }
    V.push_back(at(Segments[0][0][0], Segments[0][0][1]));
    for (const auto &S : Segments)
      V.push_back(at(S[1][0], S[1][1]));
  } else {
    Segments = randomSegments(Rng, 24);
    for (const auto &S : Segments)
      for (const auto &P : S)
        V.push_back(at(P[0], P[1]));
  }
  Shape S = additive();
  S.Type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
  Plane Out;
  HRESULT Result = render(Ctx, S,
                          Strip ? D3D_PRIMITIVE_TOPOLOGY_LINESTRIP
                                : D3D_PRIMITIVE_TOPOLOGY_LINELIST,
                          V, Out);
  std::string Name = Strip ? "aliased line strip" : "aliased line list";
  if (SUCCEEDED(Result))
    Result = compare(Name, Out, [&](UINT X, UINT Y) -> Expect {
      float N = 0;
      for (const auto &Seg : Segments)
        N += *lineCovers(Seg[0], Seg[1], X, Y);
      return Color{N, N, N, N};
    });
  return pass("lines " + Name, Result);
}

// Wide line modes rasterize a rectangle around the segment as two triangles:
// corners offset by the half-width perpendicular, rounded to the subpixel
// grid. Alpha-antialiased lines are four pixels wide and scale the first
// target's alpha by a tent of the distance to the line.
struct WideLine {
  std::array<Fixed, 4> Corner;
  double A, B, C; // Normalized distance plane.
};

WideLine wideLine(std::array<double, 2> P0, std::array<double, 2> P1,
                  float HalfWidth) {
  Fixed F0 = snap(P0), F1 = snap(P1);
  float PerpX = float(F1.Y - F0.Y) / 256.0f,
        PerpY = -float(F1.X - F0.X) / 256.0f;
  float Length = std::sqrt(PerpX * PerpX + PerpY * PerpY);
  float Scale = HalfWidth / Length;
  std::int64_t FX = std::int64_t(std::nearbyint(PerpX * Scale * 256.0f));
  std::int64_t FY = std::int64_t(std::nearbyint(PerpY * Scale * 256.0f));
  WideLine L;
  L.Corner = {Fixed{F0.X - FX, F0.Y - FY}, Fixed{F0.X + FX, F0.Y + FY},
              Fixed{F1.X + FX, F1.Y + FY}, Fixed{F1.X - FX, F1.Y - FY}};
  double DY = (F1.Y - F0.Y) / 256.0, DX = (F1.X - F0.X) / 256.0;
  double Norm = 1.0 / std::sqrt(DX * DX + DY * DY);
  L.A = DY * Norm;
  L.B = -DX * Norm;
  L.C = (F0.Y / 256.0 * DX - F0.X / 256.0 * DY) * Norm;
  return L;
}

bool wideCovers(const WideLine &L, int X, int Y) {
  return covers({L.Corner[0], L.Corner[1], L.Corner[2]}, X, Y) ||
         covers({L.Corner[0], L.Corner[2], L.Corner[3]}, X, Y);
}

float lineAlpha(const WideLine &L, UINT X, UINT Y) {
  double D = std::fabs(L.A * (X + 0.5) + L.B * (Y + 0.5) + L.C);
  return float(std::clamp((1.5 - D) * 0.45, 0.0, 1.0));
}

HRESULT wideLineCase(Context &Ctx, bool Antialiased, bool Wireframe) {
  std::string Name = std::string(Antialiased ? "alpha-antialiased"
                                             : "multisample quadrilateral") +
                     (Wireframe ? " wireframe" : " lines");
  std::mt19937 Rng(Antialiased ? 11 : 13);
  std::vector<std::array<std::array<double, 2>, 2>> Segments;
  std::vector<Vertex> V;
  const Color C{1.0f, 0.5f, 0.25f, 0.75f};
  Shape S = additive();
  S.Raster.AntialiasedLineEnable = Antialiased;
  S.Raster.MultisampleEnable = !Antialiased;
  D3D_PRIMITIVE_TOPOLOGY Topology;
  if (Wireframe) {
    std::array<std::array<double, 2>, 3> T = {
        {{4.25, 5.5}, {27.75, 9.125}, {11.5, 26.375}}};
    for (unsigned I = 0; I < 3; ++I) {
      Segments.push_back({T[I], T[(I + 1) % 3]});
      V.push_back(at(T[I][0], T[I][1], C));
    }
    S.Raster.FillMode = D3D12_FILL_MODE_WIREFRAME;
    Topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
  } else {
    // Horizontal, vertical, diagonal and general segments.
    Segments = {{{{2.25, 3.25}, {20.25, 3.25}}},
                {{{28.75, 2.0}, {28.75, 18.5}}},
                {{{4.0, 8.0}, {16.0, 20.0}}}};
    auto Random = randomSegments(Rng, 3);
    Segments.insert(Segments.end(), Random.begin(), Random.end());
    for (const auto &Seg : Segments)
      for (const auto &P : Seg)
        V.push_back(at(P[0], P[1], C));
    S.Type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
    Topology = D3D_PRIMITIVE_TOPOLOGY_LINELIST;
  }
  std::vector<WideLine> Lines;
  for (const auto &Seg : Segments)
    Lines.push_back(wideLine(Seg[0], Seg[1], Antialiased ? 2.0f : 0.7f));
  Plane Out;
  HRESULT Result = render(Ctx, S, Topology, V, Out);
  if (SUCCEEDED(Result))
    Result = compare(
        Name, Out,
        [&](UINT X, UINT Y) -> Expect {
          Color Sum{0, 0, 0, 0};
          for (const auto &L : Lines) {
            if (!wideCovers(L, int(X), int(Y)))
              continue;
            Sum[0] += C[0];
            Sum[1] += C[1];
            Sum[2] += C[2];
            Sum[3] += C[3] * (Antialiased ? lineAlpha(L, X, Y) : 1.0f);
          }
          return Sum;
        },
        2e-4f);
  return pass("lines " + Name, Result);
}

// Pipelines without render targets still rasterize for their UAV writes,
// with ForcedSampleCount 0 or 1 at one sample per pixel.
HRESULT uavOnlyCase(Context &Ctx, UINT Forced) {
  std::string Name = "UAV-only forced sample count " + std::to_string(Forced);
  Shape S;
  S.PS = L"CountOnlyPS";
  S.Target = false;
  S.UAV = true;
  S.Raster.ForcedSampleCount = Forced;
  std::vector<Vertex> V = {at(1.25, 2.5),  at(30.5, 6.75), at(9.0, 29.5),
                           at(20.5, 20.5), at(31.0, 31.0), at(16.0, 31.5)};
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createPipeline(Ctx, S, Pipeline);
  Frame F(Ctx);
  if (SUCCEEDED(Result))
    Result = F.begin(/*Target=*/false, 1, /*Marks=*/true);
  if (SUCCEEDED(Result))
    Result = F.draw(Pipeline.Get(), D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, V);
  std::vector<std::uint32_t> Marks;
  if (SUCCEEDED(Result))
    Result = F.readMarks(Marks);
  if (SUCCEEDED(Result))
    Result = F.submit();
  Oracle Count = countOracle(V);
  if (SUCCEEDED(Result))
    Result = compareMarks(Name, Marks, [&](UINT X, UINT Y) {
      return std::optional<UINT>(UINT((*Count(X, Y))[0]));
    });
  return pass("lines " + Name, Result);
}

HRESULT exerciseLines(Context &Ctx) {
  HRESULT Status = S_OK;
  for (bool Strip : {false, true})
    if (FAILED(aliasedLineCase(Ctx, Strip)))
      Status = E_FAIL;
  for (bool AA : {true, false})
    for (bool Wire : {false, true})
      if (FAILED(wideLineCase(Ctx, AA, Wire)))
        Status = E_FAIL;
  for (UINT Forced : {0u, 1u})
    if (FAILED(uavOnlyCase(Ctx, Forced)))
      Status = E_FAIL;
  return Status;
}

// A vertex at clip-space (X, Y) with w = 1, selecting viewport \p VP and
// render-target slice \p Layer.
Vertex ndc(float X, float Y, const Color &C = White, UINT VP = 0,
           UINT Layer = 0, float Z = 0.5f) {
  Vertex V{};
  V.P[0] = X;
  V.P[1] = Y;
  V.P[2] = Z;
  V.P[3] = 1.0f;
  V.C = C;
  V.I[0] = float(VP);
  V.I[1] = float(Layer);
  return V;
}

// Two triangles covering clip space [-E, E] x [-E, E].
void quad(std::vector<Vertex> &V, float E, const Color &C, UINT VP = 0,
          UINT Layer = 0) {
  Vertex A = ndc(-E, E, C, VP, Layer), B = ndc(E, E, C, VP, Layer),
         D = ndc(-E, -E, C, VP, Layer), F = ndc(E, -E, C, VP, Layer);
  V.insert(V.end(), {A, B, D, B, F, D});
}

// Whether pixel (X, Y) lies in the rasterizer's clip rectangle for \p VP:
// the viewport extent floored to whole pixels, within the target.
bool inViewport(const D3D12_VIEWPORT &VP, UINT X, UINT Y) {
  return int(X) >= int(std::floor(VP.TopLeftX)) &&
         int(X) < int(std::floor(VP.TopLeftX + VP.Width)) &&
         int(Y) >= int(std::floor(VP.TopLeftY)) &&
         int(Y) < int(std::floor(VP.TopLeftY + VP.Height));
}

bool inRect(const D3D12_RECT &R, UINT X, UINT Y) {
  return LONG(X) >= R.left && LONG(X) < R.right && LONG(Y) >= R.top &&
         LONG(Y) < R.bottom;
}

// Coverage of a snapped triangle, undecided within 1/64 pixel of an edge.
std::optional<bool> robustCovers(const std::array<Fixed, 3> &T, int PX,
                                 int PY) {
  double X = PX * 256.0 + 128, Y = PY * 256.0 + 128;
  for (unsigned I = 0; I < 3; ++I) {
    const Fixed &A = T[I], &B = T[(I + 1) % 3];
    double DX = double(B.X - A.X), DY = double(B.Y - A.Y);
    double Length = std::sqrt(DX * DX + DY * DY);
    if (Length == 0)
      continue;
    double E = DX * (Y - A.Y) - DY * (X - A.X);
    if (std::fabs(E / Length) < 256.0 / 64)
      return std::nullopt;
  }
  return covers(T, PX, PY);
}

std::vector<D3D12_VIEWPORT> tileViewports() {
  std::vector<D3D12_VIEWPORT> VPs;
  for (UINT I = 0; I < 16; ++I)
    VPs.push_back({FLOAT(I % 4 * 8), FLOAT(I / 4 * 8), 8, 8, 0, 1});
  return VPs;
}

// Sixteen viewports, one 8x8 tile each, selected per vertex by
// SV_ViewportArrayIndex in a single draw. Quads overreaching their viewport
// are clipped to it; with scissors, each tile is cut to its own rectangle.
HRESULT viewportArrayCase(Context &Ctx, bool Scissored) {
  std::string Name =
      Scissored ? "viewport array with scissors" : "viewport array clipping";
  std::vector<D3D12_VIEWPORT> VPs = tileViewports();
  std::vector<D3D12_RECT> Scissors;
  for (UINT I = 0; I < 16; ++I) {
    LONG X = LONG(I % 4 * 8), Y = LONG(I / 4 * 8);
    if (Scissored)
      Scissors.push_back({X + LONG(1 + I % 3), Y + LONG(1 + I / 8),
                          X + LONG(8 - I % 2), Y + LONG(7 - I % 4)});
    else
      Scissors.push_back({0, 0, LONG(Size), LONG(Size)});
  }
  // One draw per viewport, in reverse order: the WARP release this probe
  // was written against transforms a batch of vertices through the first
  // vertex's viewport, so a draw keeps a single index.
  std::vector<std::vector<Vertex>> Quads(16);
  for (UINT I = 0; I < 16; ++I)
    quad(Quads[I], Scissored ? 1.0f : 1.75f, Color{I / 16.0f, 0.5f, 0, 0}, I);
  Shape S;
  S.VS = L"IndexVS";
  S.PS = L"IndexPS";
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createPipeline(Ctx, S, Pipeline);
  Frame F(Ctx);
  if (SUCCEEDED(Result))
    Result = F.begin();
  if (SUCCEEDED(Result))
    F.viewports(VPs, Scissors);
  for (UINT I = 16; I-- > 0 && SUCCEEDED(Result);)
    Result =
        F.draw(Pipeline.Get(), D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, Quads[I]);
  Plane Out;
  if (SUCCEEDED(Result))
    Result = F.readTarget(0, Out);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (SUCCEEDED(Result))
    Result = compare(Name, Out, [&](UINT X, UINT Y) -> Expect {
      UINT I = Y / 8 * 4 + X / 8;
      if (!inRect(Scissors[I], X, Y))
        return Color{0, 0, 0, 0};
      return Color{I / 16.0f, 0.5f, float(I), 0};
    });
  return pass("viewports " + Name, Result);
}

// Viewport indices past the array: the position transform uses the last
// viewport, while the clip rectangle and scissor fall back to viewport 0.
// Indices below 16 past the set count select an empty clip rectangle.
HRESULT viewportIndexRangeCase(Context &Ctx) {
  std::vector<D3D12_VIEWPORT> VPs(16, D3D12_VIEWPORT{0, 0, 4, 4, 0, 1});
  VPs[0] = FullViewport;
  VPs[15] = {8, 4, 16, 20, 0, 1};
  std::vector<D3D12_RECT> Scissors(16, D3D12_RECT{0, 0, 0, 0});
  Scissors[0] = {2, 0, LONG(Size), 22};
  std::vector<Vertex> V;
  quad(V, 1.0f, Color{0.25f, 0.5f, 0, 0}, 20);
  std::vector<Vertex> Unset;
  quad(Unset, 1.0f, Color{1, 1, 1, 1}, 3);
  Shape S;
  S.VS = L"IndexVS";
  S.PS = L"IndexPS";
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createPipeline(Ctx, S, Pipeline);
  Frame F(Ctx);
  if (SUCCEEDED(Result))
    Result = F.begin();
  if (SUCCEEDED(Result)) {
    F.viewports(VPs, Scissors);
    Result = F.draw(Pipeline.Get(), D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, V);
  }
  if (SUCCEEDED(Result)) {
    // Only three viewports set: index 3 has no clip rectangle.
    F.viewports({VPs[0], VPs[0], VPs[0]},
                {Scissors[0], Scissors[0], Scissors[0]});
    Result = F.draw(Pipeline.Get(), D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, Unset);
  }
  Plane Out;
  if (SUCCEEDED(Result))
    Result = F.readTarget(0, Out);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (SUCCEEDED(Result))
    Result =
        compare("viewport index range", Out, [&](UINT X, UINT Y) -> Expect {
          if (inViewport(VPs[15], X, Y) && inRect(Scissors[0], X, Y))
            return Color{0.25f, 0.5f, 20.0f, 0};
          return Color{0, 0, 0, 0};
        });
  return pass("viewports index range", Result);
}

// SV_RenderTargetArrayIndex from the vertex shader selects the slice of a
// four-slice target; indices past the view's array size render to slice 0.
HRESULT layerCase(Context &Ctx) {
  std::vector<Vertex> V;
  for (UINT L = 0; L < 4; ++L)
    quad(V, 1.0f, Color{(L + 1) / 8.0f, 0.25f, 0, 0}, 0, L);
  // Left half, past the array.
  std::vector<Vertex> Past;
  quad(Past, 1.0f, Color{0.875f, 0.75f, 0, 0}, 0, 9);
  for (auto &P : Past)
    P.P[0] = std::min(P.P[0], 0.0f);
  V.insert(V.end(), Past.begin(), Past.end());
  Shape S;
  S.VS = L"IndexVS";
  S.PS = L"IndexPS";
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createPipeline(Ctx, S, Pipeline);
  Frame F(Ctx);
  if (SUCCEEDED(Result))
    Result = F.begin(true, 4);
  if (SUCCEEDED(Result))
    Result = F.draw(Pipeline.Get(), D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, V);
  std::array<Plane, 4> Out;
  for (UINT L = 0; L < 4 && SUCCEEDED(Result); ++L)
    Result = F.readTarget(L, Out[L]);
  if (SUCCEEDED(Result))
    Result = F.submit();
  for (UINT L = 0; L < 4 && SUCCEEDED(Result); ++L)
    Result = compare("render-target slice " + std::to_string(L), Out[L],
                     [&](UINT X, UINT) -> Expect {
                       if (L == 0 && X < 16)
                         return Color{0.875f, 0.75f, 0, 9};
                       return Color{(L + 1) / 8.0f, 0.25f, 0, float(L)};
                     });
  return pass("viewports render-target array index", Result);
}

// Fractional, negative and oversized viewports map clip space through the
// unrounded transform, clip to the viewport and then to its floored
// rectangle; reversed
// depth ranges map z from MinDepth to MaxDepth.
HRESULT viewportShapeCase(Context &Ctx, const D3D12_VIEWPORT &VP,
                          const std::string &Name) {
  std::mt19937 Rng(unsigned(VP.TopLeftX * 64 + VP.Width));
  std::vector<Vertex> V;
  std::vector<std::array<Fixed, 3>> Tris;
  auto R = [&] { return (int(Rng() % 2049) - 1024) / 640.0f; };
  for (unsigned I = 0; I < 8; ++I) {
    Vertex A = ndc(R(), R()), B = ndc(R(), R()), C = ndc(R(), R());
    for (Vertex *P : {&A, &B, &C})
      P->P[2] = (Rng() % 257) / 256.0f;
    V.insert(V.end(), {A, B, C});
    Tris.push_back(
        {snap(screenOf(A, VP)), snap(screenOf(B, VP)), snap(screenOf(C, VP))});
  }
  Shape S = additive(L"PositionPS");
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createPipeline(Ctx, S, Pipeline);
  Frame F(Ctx);
  if (SUCCEEDED(Result))
    Result = F.begin();
  Plane Out;
  if (SUCCEEDED(Result)) {
    F.viewport(VP);
    Result = F.draw(Pipeline.Get(), D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, V);
  }
  if (SUCCEEDED(Result))
    Result = F.readTarget(0, Out);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (SUCCEEDED(Result))
    Result = compare(
        "viewport " + Name, Out,
        [&](UINT X, UINT Y) -> Expect {
          // Clipping to the viewport keeps centers inside it, within the
          // floored rectangle.
          double CX = X + 0.5, CY = Y + 0.5;
          for (double D : {CX - VP.TopLeftX, VP.TopLeftX + VP.Width - CX,
                           CY - VP.TopLeftY, VP.TopLeftY + VP.Height - CY})
            if (std::fabs(D) < 1.0 / 64)
              return std::nullopt;
          if (!inViewport(VP, X, Y) || CX < VP.TopLeftX ||
              CX > VP.TopLeftX + VP.Width || CY < VP.TopLeftY ||
              CY > VP.TopLeftY + VP.Height)
            return Color{0, 0, 0, 0};
          Color Sum{0, 0, 0, 0};
          for (size_t T = 0; T < Tris.size(); ++T) {
            auto C = robustCovers(Tris[T], int(X), int(Y));
            if (!C)
              return std::nullopt;
            if (!*C)
              continue;
            // Screen-space barycentrics of the unsnapped positions.
            std::array<std::array<double, 2>, 3> P;
            for (unsigned K = 0; K < 3; ++K)
              P[K] = screenOf(V[T * 3 + K], VP);
            double PX = X + 0.5, PY = Y + 0.5;
            auto Cross = [](const std::array<double, 2> &A,
                            const std::array<double, 2> &B, double X,
                            double Y) {
              return (B[0] - A[0]) * (Y - A[1]) - (B[1] - A[1]) * (X - A[0]);
            };
            double Area = Cross(P[0], P[1], P[2][0], P[2][1]);
            double B0 = Cross(P[1], P[2], PX, PY) / Area,
                   B1 = Cross(P[2], P[0], PX, PY) / Area;
            double Z = B0 * V[T * 3].P[2] + B1 * V[T * 3 + 1].P[2] +
                       (1 - B0 - B1) * V[T * 3 + 2].P[2];
            Sum[0] += float(PX);
            Sum[1] += float(PY);
            Sum[2] += float(VP.MinDepth + Z * (VP.MaxDepth - VP.MinDepth));
            Sum[3] += 1;
          }
          return Sum;
        },
        1e-3f);
  return pass("viewports " + Name, Result);
}

// D3D12 always scissors: an empty scissor rectangle draws nothing.
HRESULT emptyScissorCase(Context &Ctx) {
  std::vector<Vertex> V;
  quad(V, 1.0f, White);
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createPipeline(Ctx, Shape{}, Pipeline);
  Frame F(Ctx);
  if (SUCCEEDED(Result))
    Result = F.begin();
  if (SUCCEEDED(Result)) {
    F.viewport(FullViewport, D3D12_RECT{8, 8, 8, 24});
    Result = F.draw(Pipeline.Get(), D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, V);
  }
  if (SUCCEEDED(Result)) {
    F.viewport(FullViewport, D3D12_RECT{20, 4, 12, 8});
    Result = F.draw(Pipeline.Get(), D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, V);
  }
  Plane Out;
  if (SUCCEEDED(Result))
    Result = F.readTarget(0, Out);
  if (SUCCEEDED(Result))
    Result = F.submit();
  if (SUCCEEDED(Result))
    Result = compare("empty scissor", Out,
                     [](UINT, UINT) -> Expect { return Color{0, 0, 0, 0}; });
  return pass("viewports empty scissor", Result);
}

// The viewport and render-target array index option matches the shader
// support: any shader feeding the rasterizer may write both.
HRESULT viewportOptionCase(Context &Ctx) {
  D3D12_FEATURE_DATA_D3D12_OPTIONS Options{};
  HRESULT Result =
      check("CheckFeatureSupport OPTIONS",
            Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS,
                                            &Options, sizeof(Options)));
  if (SUCCEEDED(Result) &&
      !Options
           .VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation) {
    std::fprintf(stderr, "VPAndRTArrayIndexFromAnyShaderFeedingRasterizer "
                         "not reported\n");
    Result = E_FAIL;
  }
  return pass("viewports VPAndRTArrayIndexFromAnyShaderFeedingRasterizer",
              Result);
}

HRESULT exerciseViewports(Context &Ctx) {
  HRESULT Status = S_OK;
  auto Run = [&](HRESULT Result) {
    if (FAILED(Result))
      Status = E_FAIL;
  };
  Run(viewportOptionCase(Ctx));
  Run(viewportArrayCase(Ctx, false));
  Run(viewportArrayCase(Ctx, true));
  Run(viewportIndexRangeCase(Ctx));
  Run(layerCase(Ctx));
  Run(viewportShapeCase(Ctx, {3.75f, 2.25f, 20.5f, 17.625f, 0, 1},
                        "fractional origin"));
  Run(viewportShapeCase(Ctx, {-10.5f, -6.25f, 40, 30, 0.25f, 0.75f},
                        "negative origin"));
  Run(viewportShapeCase(Ctx, {-16, -24, 64, 80, 0, 1}, "larger than target"));
  Run(viewportShapeCase(Ctx, {0, 0, 32, 32, 0.75f, 0.125f},
                        "reversed depth range"));
  Run(emptyScissorCase(Ctx));
  return Status;
}

using Screen = std::array<double, 2>;

// Screen-space barycentrics of pixel (X, Y)'s center in the triangle with
// unsnapped screen positions \p P.
std::array<double, 3> barycentrics(const std::array<Screen, 3> &P, UINT X,
                                   UINT Y) {
  auto Cross = [](const Screen &A, const Screen &B, double X, double Y) {
    return (B[0] - A[0]) * (Y - A[1]) - (B[1] - A[1]) * (X - A[0]);
  };
  double PX = X + 0.5, PY = Y + 0.5;
  double Area = Cross(P[0], P[1], P[2][0], P[2][1]);
  double B0 = Cross(P[1], P[2], PX, PY) / Area,
         B1 = Cross(P[2], P[0], PX, PY) / Area;
  return {B0, B1, 1 - B0 - B1};
}

// Renders \p V as a triangle list with \p S and checks each pixel against
// \p Value for the last triangle covering it, or the clear color.
HRESULT
triangleValues(Context &Ctx, const Shape &S, const std::vector<Vertex> &V,
               const std::string &Name,
               const std::function<Color(size_t, const std::array<double, 3> &,
                                         UINT, UINT)> &Value,
               float Tolerance) {
  Plane Out;
  HRESULT Result = render(Ctx, S, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, V, Out);
  if (SUCCEEDED(Result))
    Result = compare(
        Name, Out,
        [&](UINT X, UINT Y) -> Expect {
          Expect Want = Color{0, 0, 0, 0};
          for (size_t T = 0; T * 3 + 2 < V.size(); ++T) {
            std::array<Screen, 3> P{screenOf(V[T * 3]), screenOf(V[T * 3 + 1]),
                                    screenOf(V[T * 3 + 2])};
            auto C = robustCovers({snap(P[0]), snap(P[1]), snap(P[2])}, int(X),
                                  int(Y));
            if (!C)
              return std::nullopt;
            if (*C)
              Want = Value(T, barycentrics(P, X, Y), X, Y);
          }
          return Want;
        },
        Tolerance);
  return Result;
}

// Triangles with different clip-space w per vertex.
std::vector<Vertex> perspectiveTriangles() {
  std::mt19937 Rng(4321);
  std::vector<Vertex> V;
  const std::array<std::array<Screen, 3>, 3> Tris = {{
      {{{1.3, 1.6}, {30.7, 3.2}, {4.1, 29.9}}},
      {{{30.9, 5.4}, {29.2, 31.1}, {6.6, 30.6}}},
      {{{12.2, 11.1}, {21.9, 12.8}, {15.4, 22.3}}},
  }};
  for (const auto &T : Tris)
    for (const auto &P : T) {
      float W = 0.5f + (Rng() % 11) * 0.25f;
      Color A;
      for (float &Channel : A)
        Channel = float(int(Rng() % 2001) - 1000) / 250.0f;
      Color C{float(V.size()), float(Rng() % 7), 0.5f, 1.0f};
      V.push_back(at(P[0], P[1], C, A, W, (Rng() % 257) / 256.0f));
    }
  return V;
}

// Perspective-correct weights from screen barycentrics.
std::array<double, 3> perspective(const std::array<double, 3> &B,
                                  const Vertex *V) {
  double Sum = 0;
  std::array<double, 3> P;
  for (unsigned I = 0; I < 3; ++I)
    Sum += P[I] = B[I] / V[I].P[3];
  for (double &Weight : P)
    Weight /= Sum;
  return P;
}

Color mix(const std::array<double, 3> &B, const Color &A, const Color &C,
          const Color &D) {
  Color Out;
  for (unsigned I = 0; I < 4; ++I)
    Out[I] = float(B[0] * A[I] + B[1] * C[I] + B[2] * D[I]);
  return Out;
}

// Each interpolation mode at one sample per pixel: linear, centroid and
// sample are perspective-correct at the pixel center, noperspective is
// screen-linear and nointerpolation takes the provoking (first) vertex.
HRESULT interpolationModeCase(Context &Ctx, const wchar_t *PS,
                              const std::string &Name) {
  std::vector<Vertex> V = perspectiveTriangles();
  Shape S;
  S.VS = L"InterpVS";
  S.PS = PS;
  bool Flat = Name == "nointerpolation";
  bool NoPersp = Name == "noperspective";
  HRESULT Result = triangleValues(
      Ctx, S, V, Name,
      [&](size_t T, const std::array<double, 3> &B, UINT, UINT) {
        const Vertex *P = &V[T * 3];
        if (Flat)
          return P[0].C;
        return mix(NoPersp ? B : perspective(B, P), P[0].A, P[1].A, P[2].A);
      },
      2e-3f);
  return pass("interpolation " + Name, Result);
}

// SV_Position: the pixel center, the screen-linear depth and the
// perspective-correct clip-space w.
HRESULT positionCase(Context &Ctx) {
  std::vector<Vertex> V = perspectiveTriangles();
  Shape S;
  S.PS = L"PositionPS";
  HRESULT Result = triangleValues(
      Ctx, S, V, "SV_Position",
      [&](size_t T, const std::array<double, 3> &B, UINT X, UINT Y) {
        const Vertex *P = &V[T * 3];
        double Z = 0, RW = 0;
        for (unsigned I = 0; I < 3; ++I) {
          Z += B[I] * P[I].P[2] / P[I].P[3];
          RW += B[I] / P[I].P[3];
        }
        return Color{X + 0.5f, Y + 0.5f, float(Z), float(1 / RW)};
      },
      2e-3f);
  return pass("interpolation SV_Position", Result);
}

// One primitive as assembled: its vertices in rasterization order and its
// provoking vertex.
struct Primitive {
  std::vector<UINT> Vertices;
  UINT Provoking;
};

// Draws \p Topology twice, reading the provoking vertex's flat color and
// then facing and SV_PrimitiveID, against the assembled primitives \p Prims
// with the last-drawn primitive winning each pixel.
HRESULT topologyCase(Context &Ctx, const std::string &Name,
                     D3D_PRIMITIVE_TOPOLOGY Topology,
                     D3D12_PRIMITIVE_TOPOLOGY_TYPE Type,
                     const std::vector<Vertex> &V,
                     const std::vector<Primitive> &Prims,
                     const std::vector<std::uint32_t> *Indices = nullptr) {
  std::vector<Screen> P;
  for (const auto &Vert : V)
    P.push_back(screenOf(Vert));
  // Which primitive last covers each pixel, or nullopt when undecided.
  auto Winner = [&](UINT X, UINT Y) -> std::optional<int> {
    int Last = -1;
    for (size_t I = 0; I < Prims.size(); ++I) {
      const auto &Ix = Prims[I].Vertices;
      std::optional<bool> C;
      if (Ix.size() == 3)
        C = robustCovers({snap(P[Ix[0]]), snap(P[Ix[1]]), snap(P[Ix[2]])},
                         int(X), int(Y));
      else if (Ix.size() == 2)
        C = lineCovers(P[Ix[0]], P[Ix[1]], X, Y);
      else
        C = covers({snap({P[Ix[0]][0] - 0.5, P[Ix[0]][1] - 0.5}),
                    snap({P[Ix[0]][0] + 0.5, P[Ix[0]][1] - 0.5}),
                    snap({P[Ix[0]][0] - 0.5, P[Ix[0]][1] + 0.5})},
                   int(X), int(Y)) ||
            covers({snap({P[Ix[0]][0] + 0.5, P[Ix[0]][1] - 0.5}),
                    snap({P[Ix[0]][0] + 0.5, P[Ix[0]][1] + 0.5}),
                    snap({P[Ix[0]][0] - 0.5, P[Ix[0]][1] + 0.5})},
                   int(X), int(Y));
      if (!C)
        return std::nullopt;
      if (*C)
        Last = int(I);
    }
    return Last;
  };
  HRESULT Status = S_OK;
  for (const wchar_t *PS : {L"FlatPS", L"FacePS"}) {
    bool Face = std::wcscmp(PS, L"FacePS") == 0;
    Shape S;
    // FacePS reads COLOR, which ClipVS writes.
    S.VS = Face ? L"ClipVS" : L"InterpVS";
    S.PS = PS;
    S.Type = Type;
    if (Indices)
      S.Cut = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF;
    ComPtr<ID3D12PipelineState> Pipeline;
    HRESULT Result = createPipeline(Ctx, S, Pipeline);
    Frame F(Ctx);
    if (SUCCEEDED(Result))
      Result = F.begin();
    if (SUCCEEDED(Result))
      Result = F.draw(Pipeline.Get(), Topology, V, Indices);
    Plane Out;
    if (SUCCEEDED(Result))
      Result = F.readTarget(0, Out);
    if (SUCCEEDED(Result))
      Result = F.submit();
    std::string Check =
        Name + (Face ? " facing and primitive ID" : " provoking vertex");
    if (SUCCEEDED(Result))
      Result = compare(Check, Out, [&](UINT X, UINT Y) -> Expect {
        auto W = Winner(X, Y);
        if (!W)
          return std::nullopt;
        if (*W < 0)
          return Color{0, 0, 0, 0};
        const Primitive &Prim = Prims[size_t(*W)];
        if (!Face)
          return V[Prim.Provoking].C;
        bool Front = true;
        if (Prim.Vertices.size() == 3) {
          const Screen &A = P[Prim.Vertices[0]], &B = P[Prim.Vertices[1]],
                       &C = P[Prim.Vertices[2]];
          double Area =
              (B[0] - A[0]) * (C[1] - A[1]) - (B[1] - A[1]) * (C[0] - A[0]);
          Front = Area > 0;
        }
        return Color{Front ? 1.0f : 0.0f, float(*W), 0, 1};
      });
    if (FAILED(pass("interpolation " + Check, Result)))
      Status = E_FAIL;
  }
  return Status;
}

// A zigzag of vertices along x, alternating between two rows, colored by
// vertex number.
std::vector<Vertex> zigzag(unsigned Count, double Top, double Bottom,
                           bool StartLow = false) {
  std::vector<Vertex> V;
  for (unsigned K = 0; K < Count; ++K) {
    bool Low = (K % 2 == 1) != StartLow;
    V.push_back(at(1.3 + K * 29.4 / (Count - 1), Low ? Bottom : Top,
                   Color{float(K), K * 0.5f, 0.25f, 1.0f}));
  }
  return V;
}

HRESULT exerciseTopologies(Context &Ctx) {
  HRESULT Status = S_OK;
  auto Run = [&](HRESULT Result) {
    if (FAILED(Result))
      Status = E_FAIL;
  };
  constexpr auto Tri = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  constexpr auto Line = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
  {
    // Two triangles per row, alternating windings.
    std::vector<Vertex> V = zigzag(6, 2.3, 13.7);
    std::vector<Vertex> Low = zigzag(6, 17.6, 30.2, true);
    V.insert(V.end(), Low.begin(), Low.end());
    std::vector<Primitive> Prims;
    for (UINT I = 0; I + 2 < V.size(); I += 3)
      Prims.push_back({{I, I + 1, I + 2}, I});
    Run(topologyCase(Ctx, "triangle list", D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST,
                     Tri, V, Prims));
  }
  {
    std::vector<Vertex> V = zigzag(9, 4.4, 27.1);
    std::vector<Primitive> Prims;
    for (UINT I = 0; I + 2 < V.size(); ++I)
      Prims.push_back({I % 2 ? std::vector<UINT>{I + 1, I, I + 2}
                             : std::vector<UINT>{I, I + 1, I + 2},
                       I});
    Run(topologyCase(Ctx, "triangle strip",
                     D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP, Tri, V, Prims));
  }
  {
    // Indexed strips separated by a cut: primitive IDs keep counting.
    std::vector<Vertex> V = zigzag(7, 2.2, 13.9);
    std::vector<Vertex> Low = zigzag(6, 17.3, 29.8, true);
    V.insert(V.end(), Low.begin(), Low.end());
    std::vector<std::uint32_t> Indices;
    for (UINT I = 0; I < 7; ++I)
      Indices.push_back(I);
    Indices.push_back(0xFFFFFFFFu);
    for (UINT I = 7; I < 13; ++I)
      Indices.push_back(I);
    std::vector<Primitive> Prims;
    for (UINT Base : {0u, 7u}) {
      UINT N = Base ? 6 : 7;
      for (UINT I = 0; I + 2 < N; ++I)
        Prims.push_back(
            {I % 2 ? std::vector<UINT>{Base + I + 1, Base + I, Base + I + 2}
                   : std::vector<UINT>{Base + I, Base + I + 1, Base + I + 2},
             Base + I});
    }
    Run(topologyCase(Ctx, "indexed triangle strip with cut",
                     D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP, Tri, V, Prims,
                     &Indices));
  }
  {
    // Adjacent vertices sit far outside the target and are ignored.
    std::vector<Vertex> Main = zigzag(6, 3.1, 28.4);
    std::vector<Vertex> V;
    std::vector<Primitive> Prims;
    for (UINT T = 0; T < 2; ++T) {
      UINT Base = UINT(V.size());
      for (UINT K = 0; K < 3; ++K) {
        V.push_back(Main[T * 3 + K]);
        V.push_back(at(-50.0 - K, -40.0, Color{-1, -1, -1, 1}));
      }
      Prims.push_back({{Base, Base + 2, Base + 4}, Base});
    }
    Run(topologyCase(Ctx, "triangle list with adjacency",
                     D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ, Tri, V, Prims));
  }
  {
    std::vector<Vertex> Main = zigzag(7, 3.6, 27.7);
    std::vector<Vertex> V;
    for (const auto &M : Main) {
      V.push_back(M);
      V.push_back(at(-60.0, -30.0, Color{-1, -1, -1, 1}));
    }
    std::vector<Primitive> Prims;
    for (UINT I = 0; 2 * I + 4 < V.size(); ++I)
      Prims.push_back({I % 2 ? std::vector<UINT>{2 * I + 2, 2 * I, 2 * I + 4}
                             : std::vector<UINT>{2 * I, 2 * I + 2, 2 * I + 4},
                       2 * I});
    Run(topologyCase(Ctx, "triangle strip with adjacency",
                     D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ, Tri, V, Prims));
  }
  std::mt19937 Rng(2024);
  auto Segments = randomSegments(Rng, 8);
  {
    std::vector<Vertex> V;
    std::vector<Primitive> Prims;
    for (const auto &S : Segments) {
      UINT Base = UINT(V.size());
      for (const auto &P : S)
        V.push_back(at(P[0], P[1], Color{float(V.size()), 1, 0.25f, 1}));
      Prims.push_back({{Base, Base + 1}, Base});
    }
    Run(topologyCase(Ctx, "line list", D3D_PRIMITIVE_TOPOLOGY_LINELIST, Line, V,
                     Prims));
    std::vector<Vertex> Adj;
    std::vector<Primitive> AdjPrims;
    for (UINT I = 0; I < V.size(); I += 2) {
      UINT Base = UINT(Adj.size());
      Adj.push_back(at(-70, 5, Color{-1, -1, -1, 1}));
      Adj.push_back(V[I]);
      Adj.push_back(V[I + 1]);
      Adj.push_back(at(90, 5, Color{-1, -1, -1, 1}));
      AdjPrims.push_back({{Base + 1, Base + 2}, Base + 1});
    }
    Run(topologyCase(Ctx, "line list with adjacency",
                     D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ, Line, Adj, AdjPrims));
  }
  {
    std::vector<Vertex> V = zigzag(7, 3.7, 26.2);
    std::vector<Primitive> Prims;
    for (UINT I = 0; I + 1 < V.size(); ++I)
      Prims.push_back({{I, I + 1}, I});
    Run(topologyCase(Ctx, "line strip", D3D_PRIMITIVE_TOPOLOGY_LINESTRIP, Line,
                     V, Prims));
    std::vector<Vertex> Adj = V;
    Adj.insert(Adj.begin(), at(-70, 5, Color{-1, -1, -1, 1}));
    Adj.push_back(at(90, 5, Color{-1, -1, -1, 1}));
    std::vector<Primitive> AdjPrims;
    for (UINT I = 1; I + 2 < Adj.size(); ++I)
      AdjPrims.push_back({{I, I + 1}, I});
    Run(topologyCase(Ctx, "line strip with adjacency",
                     D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ, Line, Adj,
                     AdjPrims));
  }
  {
    std::vector<Vertex> V;
    std::vector<Primitive> Prims;
    for (UINT I = 0; I < 40; ++I) {
      double X = 1 + (Rng() % 30) + (Rng() % 256) / 256.0,
             Y = 1 + (Rng() % 30) + (Rng() % 256) / 256.0;
      V.push_back(at(X, Y, Color{float(I), 2, 0.25f, 1}));
      Prims.push_back({{I}, I});
    }
    Run(topologyCase(Ctx, "point list", D3D_PRIMITIVE_TOPOLOGY_POINTLIST,
                     D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT, V, Prims));
  }
  return Status;
}

HRESULT exerciseInterpolation(Context &Ctx) {
  HRESULT Status = S_OK;
  auto Run = [&](HRESULT Result) {
    if (FAILED(Result))
      Status = E_FAIL;
  };
  Run(interpolationModeCase(Ctx, L"LinearPS", "linear"));
  Run(interpolationModeCase(Ctx, L"CentroidPS", "centroid"));
  Run(interpolationModeCase(Ctx, L"SamplePS", "sample"));
  Run(interpolationModeCase(Ctx, L"NoPerspPS", "noperspective"));
  Run(interpolationModeCase(Ctx, L"FlatPS", "nointerpolation"));
  Run(positionCase(Ctx));
  Run(exerciseTopologies(Ctx));
  return Status;
}

float poly(float X, float Y) { return X * X + 2.0f * Y * Y + X * Y; }

// Expected derivative-shader output at pixel (X, Y): differences of poly
// across the 2x2 quad, fine within the pixel's own row and column, coarse
// from the quad's top-left pixel.
Color polyDerivatives(UINT X, UINT Y, bool Fine) {
  auto F = [](UINT X, UINT Y) { return poly(X + 0.5f, Y + 0.5f); };
  UINT QX = X & ~1u, QY = Y & ~1u;
  UINT RowY = Fine ? Y : QY, ColX = Fine ? X : QX;
  return {F(QX + 1, RowY) - F(QX, RowY), F(ColX, QY + 1) - F(ColX, QY), F(X, Y),
          1};
}

// Coarse and fine derivatives of a function of SV_Position, over a full
// target and over a triangle whose edges leave quads partially covered:
// helper lanes supply the uncovered neighbors.
HRESULT positionDerivativeCase(Context &Ctx, bool Fine, bool Partial) {
  std::string Name = std::string(Fine ? "fine" : "coarse") +
                     (Partial ? " derivatives at edges" : " derivatives");
  std::vector<Vertex> V;
  if (Partial)
    V = {at(3.3, 1.7), at(29.6, 9.2), at(9.1, 30.4)};
  else
    quad(V, 1.0f, White);
  Shape S;
  S.PS = Fine ? L"FinePS" : L"CoarsePS";
  HRESULT Result = triangleValues(
      Ctx, S, V, Name,
      [&](size_t, const std::array<double, 3> &, UINT X, UINT Y) {
        return polyDerivatives(X, Y, Fine);
      },
      1e-6f);
  return pass("derivatives " + Name, Result);
}

// Derivatives of noperspective attributes that are linear in screen
// position are the plane's gradients, inside and at the triangle's edges.
HRESULT attributeDerivativeCase(Context &Ctx) {
  auto Vert = [](double X, double Y) {
    return at(X, Y, White,
              Color{float(0.25 * X + 0.5 * Y), float(2 * X - Y), 0, 0});
  };
  std::vector<Vertex> V = {Vert(2.2, 2.9), Vert(30.1, 5.6), Vert(6.4, 29.3)};
  Shape S;
  S.VS = L"InterpVS";
  S.PS = L"AttrDerivPS";
  HRESULT Result = triangleValues(
      Ctx, S, V, "attribute derivatives",
      [](size_t, const std::array<double, 3> &, UINT, UINT) {
        return Color{0.25f, 0.5f, 2.0f, -1.0f};
      },
      1e-3f);
  return pass("derivatives attribute gradients", Result);
}

// Discarding one pixel of every quad leaves it unwritten, while the other
// three still read its values for their derivatives.
HRESULT discardCase(Context &Ctx) {
  std::vector<Vertex> V;
  quad(V, 1.0f, White);
  Shape S;
  S.PS = L"DiscardPS";
  HRESULT Result = triangleValues(
      Ctx, S, V, "discard",
      [](size_t, const std::array<double, 3> &, UINT X, UINT Y) {
        if ((X & 1) && (Y & 1))
          return Color{0, 0, 0, 0};
        return polyDerivatives(X, Y, true);
      },
      1e-6f);
  return pass("derivatives discard in part of a quad", Result);
}

// Helper lanes never write memory: a UAV counter sees exactly the covered
// pixels of triangles that leave quads partially covered.
HRESULT helperWriteCase(Context &Ctx) {
  std::vector<Vertex> V = {at(3.3, 1.7),   at(29.6, 9.2),  at(9.1, 30.4),
                           at(30.7, 14.1), at(28.2, 30.9), at(17.6, 22.5)};
  Shape S;
  S.PS = L"CountPS";
  S.UAV = true;
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = createPipeline(Ctx, S, Pipeline);
  Frame F(Ctx);
  if (SUCCEEDED(Result))
    Result = F.begin(true, 1, /*Marks=*/true);
  if (SUCCEEDED(Result))
    Result = F.draw(Pipeline.Get(), D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, V);
  std::vector<std::uint32_t> Marks;
  if (SUCCEEDED(Result))
    Result = F.readMarks(Marks);
  if (SUCCEEDED(Result))
    Result = F.submit();
  Oracle Count = countOracle(V);
  if (SUCCEEDED(Result))
    Result = compareMarks("helper lanes", Marks, [&](UINT X, UINT Y) {
      return std::optional<UINT>(UINT((*Count(X, Y))[0]));
    });
  return pass("derivatives helper lanes do not write", Result);
}

// WaveIsHelperLane is false in covered pixels and true in their helpers,
// which fine derivatives of the flag reveal.
HRESULT isHelperCase(Context &Ctx) {
  // The fixture needs shader model 6.6; a device reporting less refuses it.
  D3D12_FEATURE_DATA_SHADER_MODEL Model{D3D_SHADER_MODEL_6_6};
  if (FAILED(Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &Model,
                                             sizeof(Model))) ||
      Model.HighestShaderModel < D3D_SHADER_MODEL_6_6) {
    std::printf("Graphics derivatives WaveIsHelperLane SKIP (shader model "
                "6.6 not reported)\n");
    return S_OK;
  }
  std::vector<Vertex> V = {at(3.3, 1.7), at(29.6, 9.2), at(9.1, 30.4)};
  std::array<Fixed, 3> T{snap(screenOf(V[0])), snap(screenOf(V[1])),
                         snap(screenOf(V[2]))};
  Shape S;
  S.PS = L"Helper66PS";
  Plane Out;
  HRESULT Result = render(Ctx, S, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, V, Out);
  if (SUCCEEDED(Result))
    Result = compare("WaveIsHelperLane", Out, [&](UINT X, UINT Y) -> Expect {
      auto Helper = [&](UINT X, UINT Y) -> std::optional<float> {
        auto C = robustCovers(T, int(X), int(Y));
        if (!C)
          return std::nullopt;
        return *C ? 0.0f : 1.0f;
      };
      auto Self = Helper(X, Y);
      if (!Self)
        return std::nullopt;
      if (*Self)
        return Color{0, 0, 0, 0};
      UINT QX = X & ~1u, QY = Y & ~1u;
      auto L = Helper(QX, Y), R = Helper(QX + 1, Y), Up = Helper(X, QY),
           Down = Helper(X, QY + 1);
      if (!L || !R || !Up || !Down)
        return std::nullopt;
      return Color{*R - *L, *Down - *Up, 0, 1};
    });
  return pass("derivatives WaveIsHelperLane", Result);
}

HRESULT exerciseDerivatives(Context &Ctx) {
  HRESULT Status = S_OK;
  auto Run = [&](HRESULT Result) {
    if (FAILED(Result))
      Status = E_FAIL;
  };
  for (bool Fine : {false, true})
    for (bool Partial : {false, true})
      Run(positionDerivativeCase(Ctx, Fine, Partial));
  Run(attributeDerivativeCase(Ctx));
  Run(discardCase(Ctx));
  Run(helperWriteCase(Ctx));
  Run(isHelperCase(Ctx));
  return Status;
}

// A linear function of screen position for one clip or cull distance.
struct Distance {
  double A, B, C;
  double at(double X, double Y) const { return A * X + B * Y + C; }
};

// Vertices carry distances 0-3 in ATTR and 4-7 in COLOR, evaluated from
// \p D at their screen positions.
std::vector<Vertex>
distanceTriangles(const std::vector<std::array<Screen, 3>> &Tris,
                  const std::vector<std::array<Distance, 8>> &D) {
  std::vector<Vertex> V;
  for (size_t T = 0; T < Tris.size(); ++T)
    for (const auto &P : Tris[T]) {
      Color A, C;
      for (unsigned K = 0; K < 4; ++K) {
        A[K] = float(D[T][K].at(P[0], P[1]));
        C[K] = float(D[T][K + 4].at(P[0], P[1]));
      }
      V.push_back(at(P[0], P[1], C, A));
    }
  return V;
}

// Eight clip distances cut each triangle to where all are non-negative;
// the pixel shader reads the interpolated first four.
HRESULT clipDistanceCase(Context &Ctx, bool Read) {
  std::string Name =
      Read ? "clip distances read in the pixel shader" : "eight clip distances";
  std::vector<std::array<Screen, 3>> Tris = {
      {{{1.2, 1.4}, {30.8, 2.1}, {2.3, 30.6}}},
      {{{31.1, 4.2}, {30.4, 31.3}, {5.7, 30.9}}}};
  std::mt19937 Rng(31);
  std::vector<std::array<Distance, 8>> D(Tris.size());
  for (auto &Set : D)
    for (auto &Dist : Set) {
      // Lines through the target at assorted angles, mostly keeping the
      // larger part.
      double Angle = (Rng() % 360) * 3.14159265358979 / 180;
      double A = std::cos(Angle), B = std::sin(Angle);
      double PX = 4 + Rng() % 24, PY = 4 + Rng() % 24;
      Dist = {A, B, -(A * PX + B * PY) + 6.0 + (Rng() % 7)};
    }
  std::vector<Vertex> V = distanceTriangles(Tris, D);
  Shape S;
  S.VS = L"Clip8VS";
  S.PS = Read ? L"ClipReadPS" : L"WhitePS";
  Plane Out;
  HRESULT Result = render(Ctx, S, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, V, Out);
  if (SUCCEEDED(Result))
    Result = compare(
        Name, Out,
        [&](UINT X, UINT Y) -> Expect {
          Expect Want = Color{0, 0, 0, 0};
          double PX = X + 0.5, PY = Y + 0.5;
          for (size_t T = 0; T < Tris.size(); ++T) {
            auto C = robustCovers(
                {snap(Tris[T][0]), snap(Tris[T][1]), snap(Tris[T][2])}, int(X),
                int(Y));
            if (!C)
              return std::nullopt;
            if (!*C)
              continue;
            bool Kept = true;
            for (unsigned K = 0; K < 8; ++K) {
              double Value = D[T][K].at(PX, PY);
              if (std::fabs(Value) < 1.0 / 64)
                return std::nullopt;
              Kept &= Value > 0;
            }
            if (!Kept)
              continue;
            Color Value = White;
            if (Read)
              for (unsigned K = 0; K < 4; ++K)
                Value[K] = float(D[T][K].at(PX, PY));
            Want = Value;
          }
          return Want;
        },
        2e-3f);
  return pass("clip-distance " + Name, Result);
}

// Cull distances reject a whole triangle when any one distance is negative
// at all three vertices and never clip; \p Mixed pairs four clip with four
// cull distances.
HRESULT cullDistanceCase(Context &Ctx, bool Mixed) {
  std::string Name =
      Mixed ? "four clip and four cull distances" : "eight cull distances";
  std::vector<std::array<Screen, 3>> Tris;
  for (unsigned J = 0; J < 3; ++J)
    for (unsigned I = 0; I < 3; ++I) {
      double X = 1.3 + I * 10.4, Y = 1.6 + J * 10.2;
      Tris.push_back({{{X, Y}, {X + 9.1, Y + 0.7}, {X + 0.4, Y + 8.9}}});
    }
  // Per triangle: which distance is negative at every vertex, if any.
  // Distances otherwise straddle zero across the triangle or touch it.
  std::vector<std::array<Distance, 8>> D(Tris.size());
  std::vector<bool> Culled(Tris.size());
  for (size_t T = 0; T < Tris.size(); ++T) {
    const auto &P = Tris[T];
    double CX = (P[0][0] + P[1][0] + P[2][0]) / 3,
           CY = (P[0][1] + P[1][1] + P[2][1]) / 3;
    for (unsigned K = 0; K < 8; ++K) {
      bool Clip = Mixed && K < 4;
      // Clip distances stay positive across the triangle so only culling
      // removes pixels.
      if (Clip)
        D[T][K] = {0, 0, 1.0 + K};
      else if (T % 3 == 0)
        D[T][K] = {0.5, -0.25, -(0.5 * CX - 0.25 * CY)}; // Straddles zero.
      else
        D[T][K] = {0, 0, T % 3 == 1 ? 0.0 : 2.0}; // Zero or positive.
    }
    // Some triangles are negative in one cull distance at every vertex.
    if (T % 4 == 1) {
      unsigned K = Mixed ? 4 + T % 4 : T % 8;
      D[T][K] = {0, 0, -0.5};
      Culled[T] = true;
    }
  }
  std::vector<Vertex> V = distanceTriangles(Tris, D);
  Shape S;
  S.VS = Mixed ? L"MixedVS" : L"Cull8VS";
  S.PS = L"WhitePS";
  HRESULT Result = triangleValues(
      Ctx, S, V, Name,
      [&](size_t T, const std::array<double, 3> &, UINT, UINT) {
        return Culled[T] ? Color{0, 0, 0, 0} : White;
      },
      0);
  return pass("clip-distance " + Name, Result);
}

HRESULT exerciseClipDistance(Context &Ctx) {
  HRESULT Status = S_OK;
  auto Run = [&](HRESULT Result) {
    if (FAILED(Result))
      Status = E_FAIL;
  };
  Run(clipDistanceCase(Ctx, false));
  Run(clipDistanceCase(Ctx, true));
  Run(cullDistanceCase(Ctx, false));
  Run(cullDistanceCase(Ctx, true));
  return Status;
}
} // namespace

bool isGraphicsRasterMode(const wchar_t *Mode) {
  for (const wchar_t *Known :
       {L"raster-rules", L"cull-fill", L"lines", L"viewports", L"interpolation",
        L"derivatives", L"clip-distance"})
    if (std::wcscmp(Mode, Known) == 0)
      return true;
  return false;
}

// --[reference-]graphics-pipeline MODE PREFIX, where PREFIX-<Entry>.dxil holds
// each GraphicsRaster.hlsl entry.
HRESULT exerciseGraphicsRaster(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                               const wchar_t *Mode, const wchar_t *Prefix) {
  Context Ctx;
  Ctx.Device = Device;
  Ctx.Queue = Queue;
  Ctx.Prefix = Prefix;
  HRESULT Result = createRoots(Ctx);
  if (FAILED(Result))
    return Result;
  if (std::wcscmp(Mode, L"raster-rules") == 0)
    return exerciseRasterRules(Ctx);
  if (std::wcscmp(Mode, L"cull-fill") == 0)
    return exerciseCullFill(Ctx);
  if (std::wcscmp(Mode, L"lines") == 0)
    return exerciseLines(Ctx);
  if (std::wcscmp(Mode, L"viewports") == 0)
    return exerciseViewports(Ctx);
  if (std::wcscmp(Mode, L"interpolation") == 0)
    return exerciseInterpolation(Ctx);
  if (std::wcscmp(Mode, L"derivatives") == 0)
    return exerciseDerivatives(Ctx);
  if (std::wcscmp(Mode, L"clip-distance") == 0)
    return exerciseClipDistance(Ctx);
  return E_INVALIDARG;
}
