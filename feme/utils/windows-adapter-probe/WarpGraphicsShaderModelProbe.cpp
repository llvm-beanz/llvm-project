//===- WarpGraphicsShaderModelProbe.cpp - Shader model 6.1 to 6.5 probe ---===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Public-API checks of the operations shader models 6.1 to 6.5 add, shared by
// the owned and stock WARP probes: SV_ViewID, SV_Barycentrics and
// GetAttributeAtVertex, native 16-bit and minimum-precision arithmetic, the
// denorm modes, 64-bit integers and doubles, dot4add and dot2add, WaveMatch
// and WaveMultiPrefix. The shaders in GraphicsShaderModel.hlsl write their
// results to a raw buffer and the expected values come from an analytic
// model. The refusal mode checks that FeMe refuses mesh, amplification, DXR,
// inline ray tracing and sampler feedback cleanly, which stock accepts.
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

bool isGraphicsShaderModelMode(const wchar_t *Mode);
HRESULT exerciseGraphicsShaderModel(ID3D12Device *Device,
                                    ID3D12CommandQueue *Queue,
                                    const wchar_t *Mode, const wchar_t *Prefix);

namespace {
using Bytes = std::vector<std::uint8_t>;

// The raw buffer every fixture reads its inputs from and writes to.
constexpr UINT BufferBytes = 4096;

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

template <typename T> void put(Bytes &B, size_t Offset, T Value) {
  std::memcpy(B.data() + Offset, &Value, sizeof(T));
}

template <typename T> T get(const Bytes &B, size_t Offset) {
  T Value;
  std::memcpy(&Value, B.data() + Offset, sizeof(T));
  return Value;
}

template <typename To, typename From> To bitCast(From Value) {
  static_assert(sizeof(To) == sizeof(From));
  To Out;
  std::memcpy(&Out, &Value, sizeof(To));
  return Out;
}

std::uint32_t bits(float Value) { return bitCast<std::uint32_t>(Value); }

float fromBits(std::uint32_t Value) { return bitCast<float>(Value); }

/// IEEE binary16 from a float, rounding to nearest even.
std::uint16_t toHalf(float Value) {
  std::uint32_t F = bits(Value);
  std::uint16_t Sign = std::uint16_t((F >> 16) & 0x8000);
  std::uint32_t Abs = F & 0x7fffffff;
  if (Abs >= 0x7f800000)
    return Sign | (Abs > 0x7f800000 ? 0x7e00 : 0x7c00);
  if (Abs >= 0x477ff000)
    return Sign | 0x7c00;
  if (Abs < 0x38800000) {
    // Subnormal half: shift the full significand into place.
    if (Abs < 0x33000000)
      return Sign;
    std::uint32_t Exp = Abs >> 23;
    std::uint32_t Mant = (Abs & 0x7fffff) | 0x800000;
    std::uint32_t Shift = 126 - Exp;
    std::uint32_t Half = Mant >> Shift;
    std::uint32_t Rem = Mant & ((1u << Shift) - 1);
    std::uint32_t Mid = 1u << (Shift - 1);
    if (Rem > Mid || (Rem == Mid && (Half & 1)))
      ++Half;
    return Sign | std::uint16_t(Half);
  }
  std::uint32_t Half = ((Abs - 0x38000000) >> 13);
  std::uint32_t Rem = Abs & 0x1fff;
  if (Rem > 0x1000 || (Rem == 0x1000 && (Half & 1)))
    ++Half;
  return Sign | std::uint16_t(Half);
}

float fromHalf(std::uint16_t H) {
  std::uint32_t Sign = std::uint32_t(H & 0x8000) << 16;
  std::uint32_t Exp = (H >> 10) & 0x1f, Mant = H & 0x3ff;
  if (Exp == 0x1f)
    return fromBits(Sign | 0x7f800000 | (Mant << 13));
  if (Exp == 0)
    return (H & 0x8000 ? -1.0f : 1.0f) * std::ldexp(float(Mant), -24);
  return fromBits(Sign | ((Exp + 112) << 23) | (Mant << 13));
}

HRESULT createBuffer(ID3D12Device *Device, D3D12_HEAP_TYPE Heap, UINT64 Size,
                     D3D12_RESOURCE_STATES State, D3D12_RESOURCE_FLAGS Flags,
                     ComPtr<ID3D12Resource> &Out) {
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
  return check("Create buffer", Device->CreateCommittedResource(
                                    &Properties, D3D12_HEAP_FLAG_NONE, &Desc,
                                    State, nullptr, IID_PPV_ARGS(&Out)));
}

HRESULT upload(ID3D12Device *Device, const void *Data, size_t Size,
               ComPtr<ID3D12Resource> &Out) {
  HRESULT Result = createBuffer(Device, D3D12_HEAP_TYPE_UPLOAD, Size,
                                D3D12_RESOURCE_STATE_GENERIC_READ,
                                D3D12_RESOURCE_FLAG_NONE, Out);
  void *Mapped = nullptr;
  D3D12_RANGE Empty{0, 0};
  if (SUCCEEDED(Result))
    Result = check("Map upload", Out->Map(0, &Empty, &Mapped));
  if (FAILED(Result))
    return Result;
  std::memcpy(Mapped, Data, Size);
  Out->Unmap(0, nullptr);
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
  if (SUCCEEDED(Result) && WaitForSingleObject(Event, 120000) != WAIT_OBJECT_0)
    Result = E_FAIL;
  CloseHandle(Event);
  if (SUCCEEDED(Result) && Fence->GetCompletedValue() != 1)
    Result = E_FAIL;
  return check("Wait for shader-model queue", Result);
}

struct Context {
  ID3D12Device *Device = nullptr;
  ID3D12CommandQueue *Queue = nullptr;
  std::wstring Prefix;
  std::deque<Bytes> Blobs;
  // One root UAV at u0, visible to every stage.
  ComPtr<ID3D12RootSignature> Root;

  HRESULT shader(const wchar_t *Entry, D3D12_SHADER_BYTECODE &Out) {
    std::wstring Path = Prefix + L"-" + Entry + L".dxil";
    FILE *Input = nullptr;
    if (_wfopen_s(&Input, Path.c_str(), L"rb") || !Input) {
      std::fprintf(stderr, "Open %ls failed\n", Path.c_str());
      return E_FAIL;
    }
    Bytes Data;
    unsigned char Buffer[4096];
    size_t Read;
    while ((Read = std::fread(Buffer, 1, sizeof(Buffer), Input)) != 0)
      Data.insert(Data.end(), Buffer, Buffer + Read);
    std::fclose(Input);
    if (Data.empty())
      return check("Read shader", E_FAIL);
    Blobs.push_back(std::move(Data));
    Out = {Blobs.back().data(), Blobs.back().size()};
    return S_OK;
  }

  HRESULT root(const D3D12_ROOT_SIGNATURE_DESC &Desc,
               ComPtr<ID3D12RootSignature> &Out) {
    ComPtr<ID3DBlob> Blob, Error;
    HRESULT Result =
        check("Serialize shader-model root",
              D3D12SerializeRootSignature(&Desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                          &Blob, &Error));
    if (FAILED(Result))
      return Result;
    return check("Create shader-model root",
                 Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                             Blob->GetBufferSize(),
                                             IID_PPV_ARGS(&Out)));
  }

  HRESULT init() {
    D3D12_ROOT_PARAMETER Param{};
    Param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    Param.Descriptor = {0, 0};
    Param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC Desc{1, &Param};
    Desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    return root(Desc, Root);
  }

  HRESULT compute(const wchar_t *Entry, ComPtr<ID3D12PipelineState> &Out) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC Desc{};
    Desc.pRootSignature = Root.Get();
    HRESULT Result = shader(Entry, Desc.CS);
    if (FAILED(Result))
      return Result;
    return check("Create compute pipeline",
                 Device->CreateComputePipelineState(&Desc, IID_PPV_ARGS(&Out)));
  }

  /// A triangle pipeline with no render targets; the pixel shader writes the
  /// raw buffer.
  HRESULT graphics(const wchar_t *VS, const wchar_t *PS,
                   ComPtr<ID3D12PipelineState> &Out) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc{};
    Desc.pRootSignature = Root.Get();
    HRESULT Result = shader(VS, Desc.VS);
    if (SUCCEEDED(Result))
      Result = shader(PS, Desc.PS);
    if (FAILED(Result))
      return Result;
    Desc.SampleMask = UINT_MAX;
    Desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    Desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    Desc.RasterizerState.DepthClipEnable = TRUE;
    Desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    Desc.SampleDesc.Count = 1;
    return check(
        "Create graphics pipeline",
        Device->CreateGraphicsPipelineState(&Desc, IID_PPV_ARGS(&Out)));
  }

  /// Runs \p Record on a list whose root UAV is a buffer holding \p In, and
  /// reads the buffer back into \p Out.
  HRESULT run(const Bytes &In,
              const std::function<void(ID3D12GraphicsCommandList *)> &Record,
              Bytes &Out) {
    Bytes Initial(BufferBytes, 0);
    std::copy(In.begin(), In.end(), Initial.begin());
    ComPtr<ID3D12Resource> Source, Buffer, Readback;
    ComPtr<ID3D12CommandAllocator> Allocator;
    ComPtr<ID3D12GraphicsCommandList> List;
    HRESULT Result = upload(Device, Initial.data(), Initial.size(), Source);
    if (SUCCEEDED(Result))
      Result = createBuffer(Device, D3D12_HEAP_TYPE_DEFAULT, BufferBytes,
                            D3D12_RESOURCE_STATE_COPY_DEST,
                            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, Buffer);
    if (SUCCEEDED(Result))
      Result = createBuffer(Device, D3D12_HEAP_TYPE_READBACK, BufferBytes,
                            D3D12_RESOURCE_STATE_COPY_DEST,
                            D3D12_RESOURCE_FLAG_NONE, Readback);
    if (SUCCEEDED(Result))
      Result =
          check("CreateCommandAllocator",
                Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                               IID_PPV_ARGS(&Allocator)));
    if (SUCCEEDED(Result))
      Result = check("CreateCommandList",
                     Device->CreateCommandList(
                         0, D3D12_COMMAND_LIST_TYPE_DIRECT, Allocator.Get(),
                         nullptr, IID_PPV_ARGS(&List)));
    if (FAILED(Result))
      return Result;
    List->CopyBufferRegion(Buffer.Get(), 0, Source.Get(), 0, BufferBytes);
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Transition = {Buffer.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          D3D12_RESOURCE_STATE_COPY_DEST,
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    List->ResourceBarrier(1, &Barrier);
    List->SetComputeRootSignature(Root.Get());
    List->SetComputeRootUnorderedAccessView(0, Buffer->GetGPUVirtualAddress());
    List->SetGraphicsRootSignature(Root.Get());
    List->SetGraphicsRootUnorderedAccessView(0, Buffer->GetGPUVirtualAddress());
    Record(List.Get());
    Barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    Barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    List->ResourceBarrier(1, &Barrier);
    List->CopyBufferRegion(Readback.Get(), 0, Buffer.Get(), 0, BufferBytes);
    Result = check("Close shader-model list", List->Close());
    if (FAILED(Result))
      return Result;
    ID3D12CommandList *Lists[] = {List.Get()};
    Queue->ExecuteCommandLists(1, Lists);
    Result = waitForQueue(Device, Queue);
    if (SUCCEEDED(Result))
      Result = check("Device health", Device->GetDeviceRemovedReason());
    void *Mapped = nullptr;
    D3D12_RANGE Range{0, BufferBytes};
    if (SUCCEEDED(Result))
      Result = check("Map readback", Readback->Map(0, &Range, &Mapped));
    if (FAILED(Result))
      return Result;
    auto *Data = static_cast<const std::uint8_t *>(Mapped);
    Out.assign(Data, Data + BufferBytes);
    D3D12_RANGE Written{0, 0};
    Readback->Unmap(0, &Written);
    return S_OK;
  }

  HRESULT dispatch(const wchar_t *Entry, const Bytes &In, Bytes &Out) {
    ComPtr<ID3D12PipelineState> Pipeline;
    HRESULT Result = compute(Entry, Pipeline);
    if (FAILED(Result))
      return Result;
    return run(
        In,
        [&](ID3D12GraphicsCommandList *List) {
          List->SetPipelineState(Pipeline.Get());
          List->Dispatch(1, 1, 1);
        },
        Out);
  }

  /// Draws \p Indices with \p Topology over a \p Size by \p Size viewport.
  HRESULT draw(const wchar_t *VS, const wchar_t *PS,
               D3D_PRIMITIVE_TOPOLOGY Topology,
               const std::vector<std::uint16_t> &Indices, UINT Size,
               Bytes &Out) {
    ComPtr<ID3D12PipelineState> Pipeline;
    ComPtr<ID3D12Resource> IndexBuffer;
    HRESULT Result = graphics(VS, PS, Pipeline);
    if (SUCCEEDED(Result))
      Result = upload(Device, Indices.data(), Indices.size() * 2, IndexBuffer);
    if (FAILED(Result))
      return Result;
    return run(
        {},
        [&](ID3D12GraphicsCommandList *List) {
          D3D12_VIEWPORT Viewport{0, 0, float(Size), float(Size), 0, 1};
          D3D12_RECT Scissor{0, 0, LONG(Size), LONG(Size)};
          D3D12_INDEX_BUFFER_VIEW View{IndexBuffer->GetGPUVirtualAddress(),
                                       UINT(Indices.size() * 2),
                                       DXGI_FORMAT_R16_UINT};
          List->RSSetViewports(1, &Viewport);
          List->RSSetScissorRects(1, &Scissor);
          List->IASetIndexBuffer(&View);
          List->IASetPrimitiveTopology(Topology);
          List->SetPipelineState(Pipeline.Get());
          List->DrawIndexedInstanced(UINT(Indices.size()), 1, 0, 0, 0);
        },
        Out);
  }
};

/// Compares words of \p Got at \p Offset with \p Want, reporting the first
/// few mismatches.
struct Checker {
  std::string Name;
  unsigned Mismatches = 0;

  void word(const Bytes &Got, size_t Offset, std::uint32_t Want,
            const char *What) {
    std::uint32_t Value = get<std::uint32_t>(Got, Offset);
    if (Value != Want && Mismatches++ < 12)
      std::fprintf(stderr, "%s %s at %zu: got 0x%08x want 0x%08x\n",
                   Name.c_str(), What, Offset, Value, Want);
  }
  void wide(const Bytes &Got, size_t Offset, std::uint64_t Want,
            const char *What) {
    std::uint64_t Value = get<std::uint64_t>(Got, Offset);
    if (Value != Want && Mismatches++ < 12)
      std::fprintf(stderr, "%s %s at %zu: got 0x%016llx want 0x%016llx\n",
                   Name.c_str(), What, Offset,
                   static_cast<unsigned long long>(Value),
                   static_cast<unsigned long long>(Want));
  }
  void half(const Bytes &Got, size_t Offset, float Want, const char *What) {
    std::uint16_t Value = get<std::uint16_t>(Got, Offset);
    if (Value != toHalf(Want) && Mismatches++ < 12)
      std::fprintf(stderr, "%s %s at %zu: got half 0x%04x want 0x%04x\n",
                   Name.c_str(), What, Offset, Value, toHalf(Want));
  }
  /// Either of two acceptable answers; prints which one the driver chose.
  void either(const Bytes &Got, size_t Offset, std::uint32_t A, std::uint32_t B,
              const char *What) {
    std::uint32_t Value = get<std::uint32_t>(Got, Offset);
    if (Value != A && Value != B && Mismatches++ < 12)
      std::fprintf(stderr, "%s %s at %zu: got 0x%08x want 0x%08x or 0x%08x\n",
                   Name.c_str(), What, Offset, Value, A, B);
    else
      std::printf("%s %s: 0x%08x\n", Name.c_str(), What, Value);
  }
  HRESULT result() { return pass(Name, Mismatches ? E_FAIL : S_OK); }
};

//===----------------------------------------------------------------------===//
// sm61-view-id
//===----------------------------------------------------------------------===//

HRESULT exerciseViewID(Context &Ctx) {
  Bytes Got;
  HRESULT Result =
      Ctx.draw(L"ViewVS", L"ViewPS", D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST,
               {0, 1, 2}, 4, Got);
  if (FAILED(Result))
    return pass("sm61-view-id", Result);
  Checker C{"sm61-view-id"};
  for (UINT I = 0; I < 16; ++I) {
    C.word(Got, I * 12, 1, "vertex SV_ViewID + 1");
    C.word(Got, I * 12 + 4, 1, "pixel SV_ViewID + 1");
    C.word(Got, I * 12 + 8, 7, "coverage");
  }
  return C.result();
}

//===----------------------------------------------------------------------===//
// sm61-barycentrics
//===----------------------------------------------------------------------===//

constexpr UINT BarySize = 8;
// Rasterizers snap vertices to 1/256 pixel, so barycentrics differ from the
// unsnapped model by a few 1e-4; a wrong vertex order is off by over 0.1.
constexpr double BaryTolerance = 1e-3;

struct ScreenVertex {
  double X, Y, W;
};

ScreenVertex baryVertex(UINT V) {
  const double Corners[4][2] = {{-1, 1}, {1, 1}, {-1, -0.9}, {1, -1}};
  return {(Corners[V][0] + 1) / 2 * BarySize,
          (1 - Corners[V][1]) / 2 * BarySize, 1 + 0.5 * V};
}

double edge(const ScreenVertex &A, const ScreenVertex &B, double X, double Y) {
  return (B.X - A.X) * (Y - A.Y) - (B.Y - A.Y) * (X - A.X);
}

/// Each triangle's vertices in the order D3D assembles them: odd strip
/// triangles swap their last two vertices, so the first vertex provokes.
HRESULT baryCase(Context &Ctx, const char *Topology, const wchar_t *PS,
                 bool Perspective) {
  bool Strip = std::strcmp(Topology, "strip") == 0;
  std::vector<std::uint16_t> Indices =
      Strip ? std::vector<std::uint16_t>{0, 1, 2, 3}
            : std::vector<std::uint16_t>{0, 1, 2, 2, 1, 3};
  std::vector<std::array<UINT, 3>> Triangles;
  if (Strip)
    Triangles = {{0, 1, 2}, {1, 3, 2}};
  else
    Triangles = {{0, 1, 2}, {2, 1, 3}};
  std::string Name = std::string("sm61-barycentrics ") + Topology +
                     (Perspective ? " perspective" : " linear");
  Bytes Got;
  HRESULT Result = Ctx.draw(L"BaryVS", PS,
                            Strip ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP
                                  : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST,
                            Indices, BarySize, Got);
  if (FAILED(Result))
    return pass(Name, Result);
  Checker C{Name};
  unsigned Checked = 0;
  for (UINT Y = 0; Y < BarySize; ++Y)
    for (UINT X = 0; X < BarySize; ++X) {
      size_t Offset = (Y * BarySize + X) * 32;
      double PX = X + 0.5, PY = Y + 0.5;
      const std::array<UINT, 3> *Covering = nullptr;
      std::array<double, 3> Lambda{};
      bool OnEdge = false;
      for (const auto &T : Triangles) {
        ScreenVertex V[3] = {baryVertex(T[0]), baryVertex(T[1]),
                             baryVertex(T[2])};
        double Area = edge(V[0], V[1], V[2].X, V[2].Y);
        std::array<double, 3> L = {edge(V[1], V[2], PX, PY) / Area,
                                   edge(V[2], V[0], PX, PY) / Area,
                                   edge(V[0], V[1], PX, PY) / Area};
        double Min = std::min({L[0], L[1], L[2]});
        if (std::fabs(Min) < 1e-6)
          OnEdge = true;
        else if (Min > 0) {
          Covering = &T;
          Lambda = L;
        }
      }
      if (OnEdge)
        continue;
      if (!Covering) {
        C.word(Got, Offset + 28, 0, "uncovered pixel");
        continue;
      }
      ++Checked;
      const auto &T = *Covering;
      C.word(Got, Offset + 28, 7, "coverage");
      C.word(Got, Offset, 10 + T[0], "nointerpolation (provoking) id");
      for (UINT K = 0; K < 3; ++K)
        C.word(Got, Offset + 4 + 4 * K, 10 + T[K], "GetAttributeAtVertex");
      std::array<double, 3> Want = Lambda;
      if (Perspective) {
        double Sum = 0;
        for (UINT K = 0; K < 3; ++K)
          Sum += Want[K] /= baryVertex(T[K]).W;
        for (double &B : Want)
          B /= Sum;
      }
      for (UINT K = 0; K < 3; ++K) {
        float B = fromBits(get<std::uint32_t>(Got, Offset + 16 + 4 * K));
        if (!(std::fabs(B - Want[K]) <= BaryTolerance) && C.Mismatches++ < 12)
          std::fprintf(stderr,
                       "%s pixel (%u, %u) barycentric %u: got %g "
                       "want %g\n",
                       Name.c_str(), X, Y, K, B, Want[K]);
      }
    }
  if (Checked < BarySize * BarySize / 2 && C.Mismatches++ < 12)
    std::fprintf(stderr, "%s: only %u pixels checked\n", Name.c_str(), Checked);
  return C.result();
}

HRESULT exerciseBarycentrics(Context &Ctx) {
  HRESULT Result = S_OK;
  for (const char *Topology : {"list", "strip"})
    for (bool Perspective : {true, false})
      if (FAILED(baryCase(Ctx, Topology,
                          Perspective ? L"BaryPS" : L"BaryLinearPS",
                          Perspective)))
        Result = E_FAIL;
  return Result;
}

//===----------------------------------------------------------------------===//
// sm62-native16 and sm62-min-precision
//===----------------------------------------------------------------------===//

HRESULT exerciseNative16(Context &Ctx) {
  Bytes In(32);
  const float H[4] = {1.5f, -2.25f, 0.125f, 1024.0f};
  for (UINT K = 0; K < 4; ++K)
    put(In, 2 * K, toHalf(H[K]));
  put<std::int16_t>(In, 8, 30000);
  put<std::int16_t>(In, 10, 10000);
  put<std::uint16_t>(In, 12, 0x1234);
  put(In, 16, 3.14159f);
  put<std::uint32_t>(In, 20, 0x3555);
  Bytes Got;
  HRESULT Result = Ctx.dispatch(L"HalfCS", In, Got);
  if (FAILED(Result))
    return pass("sm62-native16", Result);
  Checker C{"sm62-native16"};
  // 1024 * 1024 overflows half, so (H * H) / H is infinity.
  const float Back[4] = {1.5f, -2.25f, 0.125f, INFINITY};
  const float Mad[4] = {1.75f, -0.125f, 1.0625f, 513.0f};
  for (UINT K = 0; K < 4; ++K) {
    C.half(Got, 256 + 2 * K, Back[K], "(h * h) / h");
    C.half(Got, 264 + 2 * K, Mad[K], "h * 0.5 + 1");
    C.half(Got, 288 + 2 * K, H[K] * float(K + 1), "per-lane half store");
  }
  C.word(Got, 272,
         std::uint16_t(std::int16_t(-25536)) |
             std::uint32_t(std::uint16_t(std::int16_t(24464))) << 16,
         "int16 wrap");
  C.word(Got, 276, 0x2340 | 1u << 16, "uint16 shift and compare");
  C.word(Got, 280, toHalf(3.14159f), "f32tof16");
  C.word(Got, 284, bits(fromHalf(0x3555)), "f16tof32");
  return C.result();
}

HRESULT exerciseMinPrecision(Context &Ctx) {
  Bytes In(32);
  const float A[4] = {1.5f, -2.25f, 0.125f, 3.0f};
  for (UINT K = 0; K < 4; ++K)
    put(In, 4 * K, A[K]);
  put<std::int32_t>(In, 16, 1000);
  put<std::int32_t>(In, 20, -7);
  put<std::uint32_t>(In, 24, 1000);
  put(In, 28, 1024.0f);
  Bytes Got;
  HRESULT Result = Ctx.dispatch(L"MinCS", In, Got);
  if (FAILED(Result))
    return pass("sm62-min-precision", Result);
  Checker C{"sm62-min-precision"};
  for (UINT K = 0; K < 4; ++K)
    C.word(Got, 256 + 4 * K, bits(A[K] * A[K] + A[K]), "a * a + a");
  C.word(Got, 272, 3000, "min16int multiply");
  C.word(Got, 276, std::uint32_t(-21), "min16int negative multiply");
  C.word(Got, 280, 250, "min16uint shift");
  // Minimum precision allows 16- or 32-bit evaluation.
  C.either(Got, 284, bits(1024.0f), bits(INFINITY),
           "(big * big) / big precision");
  return C.result();
}

//===----------------------------------------------------------------------===//
// sm62-denorm
//===----------------------------------------------------------------------===//

HRESULT exerciseDenorm(Context &Ctx) {
  Bytes In(8);
  constexpr std::uint32_t Denorm = 0x123;
  put(In, 0, Denorm);
  put(In, 4, 1.0f);
  const std::uint32_t Scaled = bits(fromBits(Denorm) * 65536.0f);
  HRESULT Result = S_OK;
  for (const wchar_t *Entry : {L"PreserveCS", L"FtzCS", L"AnyCS"}) {
    char Name[64];
    std::snprintf(Name, sizeof(Name), "sm62-denorm %ls", Entry);
    Bytes Got;
    HRESULT Run = Ctx.dispatch(Entry, In, Got);
    if (FAILED(Run)) {
      Result = pass(Name, Run);
      continue;
    }
    Checker C{Name};
    if (std::wcscmp(Entry, L"PreserveCS") == 0) {
      C.word(Got, 256, Denorm, "d * 1");
      C.word(Got, 260, 2 * Denorm, "d + d");
      C.word(Got, 264, Scaled, "d * 65536 * 1");
    } else {
      // Flushing is allowed but not required.
      C.either(Got, 256, Denorm, 0, "d * 1");
      C.either(Got, 260, 2 * Denorm, 0, "d + d");
      C.either(Got, 264, Scaled, 0, "d * 65536 * 1");
    }
    if (FAILED(C.result()))
      Result = E_FAIL;
  }
  return Result;
}

//===----------------------------------------------------------------------===//
// sm60-int64-double
//===----------------------------------------------------------------------===//

HRESULT exerciseInt64Double(Context &Ctx) {
  constexpr std::uint64_t A = 0x0123456789abcdefull, B = 0x0000000100000003ull;
  constexpr std::int64_t S = -1000000000000ll;
  constexpr double X = 2.5, Y = -0.75;
  Bytes In(40);
  put(In, 0, A);
  put(In, 8, B);
  put(In, 16, S);
  put(In, 24, X);
  put(In, 32, Y);
  Bytes Got;
  HRESULT Result = Ctx.dispatch(L"WideCS", In, Got);
  if (FAILED(Result))
    return pass("sm60-int64-double", Result);
  auto D = [](double V) { return bitCast<std::uint64_t>(V); };
  UINT Ones = 0, High = 0;
  for (UINT K = 0; K < 64; ++K)
    if (A >> K & 1) {
      ++Ones;
      High = K;
    }
  Checker C{"sm60-int64-double"};
  C.wide(Got, 256, A + B, "a + b");
  C.wide(Got, 264, A * B, "a * b");
  C.wide(Got, 272, A >> 7, "a >> 7");
  C.wide(Got, 280, std::uint64_t(S >> 3), "s >> 3");
  C.wide(Got, 288, A / B, "a / b");
  C.wide(Got, 296, A % B, "a % b");
  C.word(Got, 304, Ones, "countbits");
  C.word(Got, 308, High, "firstbithigh");
  C.word(Got, 312, 2, "comparisons");
  C.word(Got, 316, 2, "int(x)");
  C.wide(Got, 320, D(X * Y + X), "x * y + x");
  C.wide(Got, 328, D(X / Y), "x / y");
  C.wide(Got, 336, D(std::fma(X, Y, X)), "fma");
  C.wide(Got, 344, D(double(S)), "double(s)");
  C.wide(Got, 352, D(Y), "min");
  C.wide(Got, 360, D(double(A)), "double(a)");
  C.wide(Got, 368, D(Y), "asuint");
  C.wide(Got, 376, std::uint64_t(-S), "int64(y) - s");
  C.wide(Got, 384, D(-Y), "asdouble");
  return C.result();
}

//===----------------------------------------------------------------------===//
// sm64-dot
//===----------------------------------------------------------------------===//

HRESULT exerciseDot(Context &Ctx) {
  const std::uint32_t A[4] = {0x01020304, 0xff7f8001, 0x80808080, 0x12345678};
  const std::uint32_t B[4] = {0x05060708, 0x02ff7f80, 0x7f7f7f7f, 0x9abcdef0};
  const std::int32_t Acc[4] = {10, -100, 0, 1 << 20};
  const float HA[4][2] = {{1.5f, 2}, {-0.5f, 4}, {3, 0.25f}, {100, -2}};
  const float HB[4][2] = {{2, 0.5f}, {8, -1}, {0.125f, 16}, {0.5f, 3}};
  Bytes In(80);
  for (UINT T = 0; T < 4; ++T) {
    put(In, T * 4, A[T]);
    put(In, 16 + T * 4, B[T]);
    put(In, 32 + T * 4, Acc[T]);
    for (UINT K = 0; K < 2; ++K) {
      put(In, 48 + T * 4 + K * 2, toHalf(HA[T][K]));
      put(In, 64 + T * 4 + K * 2, toHalf(HB[T][K]));
    }
  }
  Bytes Got;
  HRESULT Result = Ctx.dispatch(L"HalfDotCS", In, Got);
  if (FAILED(Result))
    return pass("sm64-dot", Result);
  Checker C{"sm64-dot"};
  for (UINT T = 0; T < 4; ++T) {
    std::int32_t Signed = Acc[T];
    std::uint32_t Unsigned = std::uint32_t(Acc[T]);
    for (UINT K = 0; K < 4; ++K) {
      std::uint8_t X = std::uint8_t(A[T] >> (8 * K));
      std::uint8_t Z = std::uint8_t(B[T] >> (8 * K));
      Signed += std::int32_t(std::int8_t(X)) * std::int8_t(Z);
      Unsigned += std::uint32_t(X) * Z;
    }
    C.word(Got, 256 + T * 4, std::uint32_t(Signed), "dot4add_i8packed");
    C.word(Got, 272 + T * 4, Unsigned, "dot4add_u8packed");
    C.word(Got, 288 + T * 4,
           bits(float(Acc[T]) + HA[T][0] * HB[T][0] + HA[T][1] * HB[T][1]),
           "dot2add");
  }
  return C.result();
}

//===----------------------------------------------------------------------===//
// sm65-wave-match
//===----------------------------------------------------------------------===//

HRESULT exerciseWaveMatch(Context &Ctx) {
  constexpr UINT Threads = 16, Width = 4;
  const std::uint32_t Keys[Threads] = {0, 1, 0, 2, 1, 1, 1, 1,
                                       2, 0, 1, 0, 3, 3, 2, 3};
  Bytes In(128);
  for (UINT T = 0; T < Threads; ++T) {
    put(In, T * 4, Keys[T]);
    put(In, 64 + T * 4, T + 1);
  }
  Bytes Got;
  HRESULT Result = Ctx.dispatch(L"WaveCS", In, Got);
  if (FAILED(Result))
    return pass("sm65-wave-match", Result);
  Checker C{"sm65-wave-match"};
  for (UINT T = 0; T < Threads; ++T) {
    size_t Base = 256 + T * 64;
    UINT First = T / Width * Width;
    // The partition of lanes in T's wave whose key matches, and of the
    // active lanes whose low value bits match.
    auto Mask = [&](auto &&Member) {
      std::uint32_t M = 0;
      for (UINT J = First; J < First + Width; ++J)
        if (Member(J))
          M |= 1u << (J - First);
      return M;
    };
    std::uint32_t Match = Mask([&](UINT J) { return Keys[J] == Keys[T]; });
    std::uint32_t Sum = 0, Product = 1, Odd = 0, And = ~0u, Or = 0, Xor = 0;
    for (UINT J = First; J < T; ++J)
      if (Match >> (J - First) & 1) {
        std::uint32_t V = J + 1;
        Sum += V;
        Product *= V;
        Odd += V & 1;
        And &= V;
        Or |= V;
        Xor ^= V;
      }
    C.word(Got, Base, Match, "WaveMatch");
    for (UINT K = 1; K < 4; ++K)
      C.word(Got, Base + 4 * K, 0, "WaveMatch upper words");
    C.word(Got, Base + 16, Sum, "WaveMultiPrefixSum");
    C.word(Got, Base + 20, Product, "WaveMultiPrefixProduct");
    C.word(Got, Base + 24, Odd, "WaveMultiPrefixCountBits");
    C.word(Got, Base + 28, And, "WaveMultiPrefixBitAnd");
    C.word(Got, Base + 32, Or, "WaveMultiPrefixBitOr");
    C.word(Got, Base + 36, Xor, "WaveMultiPrefixBitXor");
    C.word(Got, Base + 40, (T - First) | Width << 8, "lane index and count");
    C.word(Got, Base + 44, bits(float(Sum)), "float WaveMultiPrefixSum");
    if (Keys[T] == 2) {
      C.word(Got, Base + 48, 0, "inactive lane");
      C.word(Got, Base + 52, 0, "inactive lane");
      continue;
    }
    std::uint32_t Part = Mask(
        [&](UINT J) { return Keys[J] != 2 && ((J + 1) & 3) == ((T + 1) & 3); });
    std::uint32_t PartSum = 0;
    for (UINT J = First; J < T; ++J)
      if (Part >> (J - First) & 1)
        PartSum += J + 1;
    C.word(Got, Base + 48, Part, "divergent WaveMatch");
    C.word(Got, Base + 52, PartSum, "divergent WaveMultiPrefixSum");
  }
  return C.result();
}

//===----------------------------------------------------------------------===//
// sm65-refusals
//===----------------------------------------------------------------------===//

template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Kind, typename T>
struct alignas(void *) Subobject {
  D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type = Kind;
  T Value{};
};

/// Stock WARP accepts the feature; FeMe refuses it with a failure HRESULT and
/// leaves the device healthy.
HRESULT refusal(Context &Ctx, const char *What, HRESULT Created) {
  std::string Name = std::string("sm65-refusals ") + What;
  bool Owned = ownedDriver();
  std::printf("%s: 0x%08lx\n", Name.c_str(),
              static_cast<unsigned long>(Created));
  HRESULT Health = Ctx.Device->GetDeviceRemovedReason();
  if (FAILED(Health))
    return pass(Name, check("Device health", Health));
  if (Owned ? SUCCEEDED(Created) : FAILED(Created)) {
    std::fprintf(stderr, "%s: expected %s\n", Name.c_str(),
                 Owned ? "a refusal" : "success");
    return pass(Name, E_FAIL);
  }
  return pass(Name, S_OK);
}

HRESULT meshRefusal(Context &Ctx, bool Amplification) {
  ComPtr<ID3D12Device2> Device2;
  HRESULT Result = check("ID3D12Device2",
                         Ctx.Device->QueryInterface(IID_PPV_ARGS(&Device2)));
  struct alignas(void *) MeshStream {
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE,
              ID3D12RootSignature *>
        Root;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, D3D12_SHADER_BYTECODE> MS;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS, D3D12_SHADER_BYTECODE> AS;
  } Desc;
  Desc.Root.Value = Ctx.Root.Get();
  if (SUCCEEDED(Result))
    Result =
        Ctx.shader(Amplification ? L"PayloadMS" : L"MeshMS", Desc.MS.Value);
  if (SUCCEEDED(Result) && Amplification)
    Result = Ctx.shader(L"AmpAS", Desc.AS.Value);
  if (FAILED(Result))
    return Result;
  D3D12_PIPELINE_STATE_STREAM_DESC Stream{
      Amplification ? sizeof(Desc) : offsetof(MeshStream, AS), &Desc};
  ComPtr<ID3D12PipelineState> Pipeline;
  return refusal(
      Ctx, Amplification ? "amplification" : "mesh",
      Device2->CreatePipelineState(&Stream, IID_PPV_ARGS(&Pipeline)));
}

HRESULT rayQueryRefusal(Context &Ctx) {
  D3D12_ROOT_PARAMETER Params[2]{};
  Params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  Params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
  D3D12_ROOT_SIGNATURE_DESC RootDesc{2, Params};
  ComPtr<ID3D12RootSignature> Root;
  D3D12_COMPUTE_PIPELINE_STATE_DESC Desc{};
  HRESULT Result = Ctx.root(RootDesc, Root);
  if (SUCCEEDED(Result))
    Result = Ctx.shader(L"RayQueryCS", Desc.CS);
  if (FAILED(Result))
    return Result;
  Desc.pRootSignature = Root.Get();
  ComPtr<ID3D12PipelineState> Pipeline;
  return refusal(
      Ctx, "inline ray tracing",
      Ctx.Device->CreateComputePipelineState(&Desc, IID_PPV_ARGS(&Pipeline)));
}

HRESULT feedbackRefusal(Context &Ctx) {
  D3D12_DESCRIPTOR_RANGE Ranges[2] = {
      {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 0, 0},
      {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1, 0, 0}};
  D3D12_ROOT_PARAMETER Params[2]{};
  for (UINT K = 0; K < 2; ++K) {
    Params[K].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    Params[K].DescriptorTable = {1, &Ranges[K]};
  }
  D3D12_STATIC_SAMPLER_DESC Sampler{};
  Sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
  Sampler.AddressU = Sampler.AddressV = Sampler.AddressW =
      D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  Sampler.MaxLOD = D3D12_FLOAT32_MAX;
  Sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  D3D12_ROOT_SIGNATURE_DESC RootDesc{2, Params, 1, &Sampler};
  ComPtr<ID3D12RootSignature> Root;
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc{};
  HRESULT Result = Ctx.root(RootDesc, Root);
  if (SUCCEEDED(Result))
    Result = Ctx.shader(L"BaryVS", Desc.VS);
  if (SUCCEEDED(Result))
    Result = Ctx.shader(L"FeedbackPS", Desc.PS);
  if (FAILED(Result))
    return Result;
  Desc.pRootSignature = Root.Get();
  Desc.SampleMask = UINT_MAX;
  Desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  Desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  Desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  Desc.SampleDesc.Count = 1;
  ComPtr<ID3D12PipelineState> Pipeline;
  return refusal(
      Ctx, "sampler feedback",
      Ctx.Device->CreateGraphicsPipelineState(&Desc, IID_PPV_ARGS(&Pipeline)));
}

HRESULT libraryRefusal(Context &Ctx) {
  ComPtr<ID3D12Device5> Device5;
  HRESULT Result = check("ID3D12Device5",
                         Ctx.Device->QueryInterface(IID_PPV_ARGS(&Device5)));
  D3D12_DXIL_LIBRARY_DESC Library{};
  if (SUCCEEDED(Result))
    Result = Ctx.shader(L"RayLIB", Library.DXILLibrary);
  if (FAILED(Result))
    return Result;
  D3D12_RAYTRACING_SHADER_CONFIG Shader{4, 8};
  D3D12_RAYTRACING_PIPELINE_CONFIG Pipeline{1};
  D3D12_GLOBAL_ROOT_SIGNATURE Global{Ctx.Root.Get()};
  D3D12_STATE_SUBOBJECT Subobjects[] = {
      {D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &Library},
      {D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &Shader},
      {D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &Pipeline},
      {D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &Global}};
  D3D12_STATE_OBJECT_DESC Desc{D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE,
                               UINT(std::size(Subobjects)), Subobjects};
  ComPtr<ID3D12StateObject> Object;
  return refusal(Ctx, "lib_6_3 ray generation",
                 Device5->CreateStateObject(&Desc, IID_PPV_ARGS(&Object)));
}

HRESULT exerciseRefusals(Context &Ctx) {
  HRESULT Result = S_OK;
  for (HRESULT Case :
       {meshRefusal(Ctx, false), meshRefusal(Ctx, true), rayQueryRefusal(Ctx),
        feedbackRefusal(Ctx), libraryRefusal(Ctx)})
    if (FAILED(Case))
      Result = E_FAIL;
  return Result;
}

struct ModeEntry {
  const wchar_t *Name;
  HRESULT (*Run)(Context &);
};

const ModeEntry Modes[] = {
    {L"sm61-view-id", exerciseViewID},
    {L"sm61-barycentrics", exerciseBarycentrics},
    {L"sm62-native16", exerciseNative16},
    {L"sm62-min-precision", exerciseMinPrecision},
    {L"sm62-denorm", exerciseDenorm},
    {L"sm60-int64-double", exerciseInt64Double},
    {L"sm64-dot", exerciseDot},
    {L"sm65-wave-match", exerciseWaveMatch},
    {L"sm65-refusals", exerciseRefusals},
};
} // namespace

bool isGraphicsShaderModelMode(const wchar_t *Mode) {
  for (const ModeEntry &M : Modes)
    if (std::wcscmp(Mode, M.Name) == 0)
      return true;
  return false;
}

HRESULT exerciseGraphicsShaderModel(ID3D12Device *Device,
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
