//===- WarpGraphicsInputProbe.cpp - Graphics input assembly probe ---------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Public-API checks of input assembly shared by the owned and stock WARP
// probes: every vertex-buffer format decoded exactly, instance step rates,
// slots mixing per-vertex and per-instance elements, and unbounded
// descriptor tables in graphics stages. The vertex shaders in
// GraphicsInput.hlsl stream out what they fetched, and the expected values
// come from a model of the D3D conversion rules.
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
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

bool isGraphicsInputMode(const wchar_t *Mode);
HRESULT exerciseGraphicsInput(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                              const wchar_t *Mode, const wchar_t *Prefix);

namespace {
constexpr std::uint8_t Sentinel = 0xcd;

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
  return check("Wait for input queue", Result);
}

struct Context {
  ID3D12Device *Device = nullptr;
  ID3D12CommandQueue *Queue = nullptr;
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

  HRESULT root(const D3D12_ROOT_SIGNATURE_DESC &Desc,
               ComPtr<ID3D12RootSignature> &Out) {
    ComPtr<ID3DBlob> Blob, Error;
    HRESULT Result =
        check("Serialize input root",
              D3D12SerializeRootSignature(&Desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                          &Blob, &Error));
    if (FAILED(Result))
      return Result;
    return check("Create input root",
                 Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                             Blob->GetBufferSize(),
                                             IID_PPV_ARGS(&Out)));
  }
};

/// One direct command list whose upload buffers and readbacks live until
/// submit() maps the readbacks.
class Frame {
public:
  explicit Frame(Context &Ctx) : Ctx(Ctx) {}

  ID3D12GraphicsCommandList *operator->() const { return List.Get(); }

  HRESULT begin(ID3D12RootSignature *Root) {
    HRESULT Result =
        check("CreateCommandAllocator",
              Ctx.Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                 IID_PPV_ARGS(&Allocator)));
    if (SUCCEEDED(Result))
      Result = check("CreateCommandList",
                     Ctx.Device->CreateCommandList(
                         0, D3D12_COMMAND_LIST_TYPE_DIRECT, Allocator.Get(),
                         nullptr, IID_PPV_ARGS(&List)));
    if (FAILED(Result))
      return Result;
    List->SetGraphicsRootSignature(Root);
    return S_OK;
  }

  /// An upload-heap buffer holding \p Bytes.
  HRESULT upload(const std::vector<std::uint8_t> &Bytes,
                 ComPtr<ID3D12Resource> &Out) {
    HRESULT Result =
        createBuffer(Ctx.Device, D3D12_HEAP_TYPE_UPLOAD, Bytes.size(),
                     D3D12_RESOURCE_STATE_GENERIC_READ, Out);
    void *Mapped = nullptr;
    D3D12_RANGE Empty{0, 0};
    if (SUCCEEDED(Result))
      Result = check("Map upload", Out->Map(0, &Empty, &Mapped));
    if (FAILED(Result))
      return Result;
    if (!Bytes.empty())
      std::memcpy(Mapped, Bytes.data(), Bytes.size());
    Out->Unmap(0, nullptr);
    Keep.push_back(Out);
    return S_OK;
  }

  /// Binds a stream-output buffer of \p Bytes sentinel bytes in slot 0,
  /// with its filled size after the data, and reads both back on submit.
  HRESULT streamOutput(UINT64 Bytes, std::vector<std::uint8_t> &Out) {
    std::vector<std::uint8_t> Initial(size_t(Bytes) + 4, Sentinel);
    std::memset(Initial.data() + Bytes, 0, 4);
    ComPtr<ID3D12Resource> Source, Buffer;
    HRESULT Result = upload(Initial, Source);
    if (SUCCEEDED(Result))
      Result = createBuffer(Ctx.Device, D3D12_HEAP_TYPE_DEFAULT, Initial.size(),
                            D3D12_RESOURCE_STATE_COPY_DEST, Buffer);
    if (FAILED(Result))
      return Result;
    List->CopyBufferRegion(Buffer.Get(), 0, Source.Get(), 0, Initial.size());
    transition(Buffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_STREAM_OUT);
    D3D12_STREAM_OUTPUT_BUFFER_VIEW View{Buffer->GetGPUVirtualAddress(), Bytes,
                                         Buffer->GetGPUVirtualAddress() +
                                             Bytes};
    List->SOSetTargets(0, 1, &View);
    Keep.push_back(Buffer);
    return readBuffer(Buffer.Get(), D3D12_RESOURCE_STATE_STREAM_OUT,
                      Initial.size(), Out);
  }

  /// Records a copy of \p Bytes bytes of \p Resource, currently in \p State,
  /// filled by submit(). Later commands must not use \p Resource.
  HRESULT readBuffer(ID3D12Resource *Resource, D3D12_RESOURCE_STATES State,
                     UINT64 Bytes, std::vector<std::uint8_t> &Out) {
    ComPtr<ID3D12Resource> Readback;
    HRESULT Result = createBuffer(Ctx.Device, D3D12_HEAP_TYPE_READBACK, Bytes,
                                  D3D12_RESOURCE_STATE_COPY_DEST, Readback);
    if (FAILED(Result))
      return Result;
    Pending.push_back({Resource, State, Readback, Bytes, &Out});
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

  void keep(ComPtr<ID3D12Resource> Resource) { Keep.push_back(Resource); }

  HRESULT submit() {
    for (auto &Read : Pending) {
      transition(Read.Source, Read.State, D3D12_RESOURCE_STATE_COPY_SOURCE);
      List->CopyBufferRegion(Read.Readback.Get(), 0, Read.Source, 0,
                             Read.Bytes);
    }
    HRESULT Result = check("Close input list", List->Close());
    if (FAILED(Result))
      return Result;
    ID3D12CommandList *Lists[] = {List.Get()};
    Ctx.Queue->ExecuteCommandLists(1, Lists);
    Result = waitForQueue(Ctx.Device, Ctx.Queue);
    if (SUCCEEDED(Result))
      Result = check("Device health", Ctx.Device->GetDeviceRemovedReason());
    for (auto &Read : Pending) {
      if (FAILED(Result))
        break;
      void *Mapped = nullptr;
      D3D12_RANGE Range{0, size_t(Read.Bytes)};
      Result = check("Map readback", Read.Readback->Map(0, &Range, &Mapped));
      if (FAILED(Result))
        break;
      auto *Bytes = static_cast<const std::uint8_t *>(Mapped);
      Read.Out->assign(Bytes, Bytes + Read.Bytes);
      D3D12_RANGE Written{0, 0};
      Read.Readback->Unmap(0, &Written);
    }
    return Result;
  }

private:
  struct Read {
    ID3D12Resource *Source;
    D3D12_RESOURCE_STATES State;
    ComPtr<ID3D12Resource> Readback;
    UINT64 Bytes;
    std::vector<std::uint8_t> *Out;
  };
  Context &Ctx;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  std::vector<ComPtr<ID3D12Resource>> Keep;
  std::vector<Read> Pending;
};

/// A vertex-only point pipeline streaming each vertex's \p Entries out to
/// slot 0 with \p Stride bytes per vertex.
HRESULT streamPipeline(Context &Ctx, ID3D12RootSignature *Root,
                       const wchar_t *VS,
                       const std::vector<D3D12_INPUT_ELEMENT_DESC> &Elements,
                       const std::vector<D3D12_SO_DECLARATION_ENTRY> &Entries,
                       UINT Stride, ComPtr<ID3D12PipelineState> &Out) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc{};
  Desc.pRootSignature = Root;
  HRESULT Result = Ctx.shader(VS, Desc.VS);
  if (FAILED(Result))
    return Result;
  Desc.BlendState.RenderTarget[0].RenderTargetWriteMask =
      D3D12_COLOR_WRITE_ENABLE_ALL;
  Desc.SampleMask = UINT_MAX;
  Desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  Desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  Desc.RasterizerState.DepthClipEnable = TRUE;
  Desc.InputLayout = {Elements.data(), UINT(Elements.size())};
  Desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
  Desc.SampleDesc.Count = 1;
  Desc.StreamOutput.pSODeclaration = Entries.data();
  Desc.StreamOutput.NumEntries = UINT(Entries.size());
  Desc.StreamOutput.pBufferStrides = &Stride;
  Desc.StreamOutput.NumStrides = 1;
  Desc.StreamOutput.RasterizedStream = D3D12_SO_NO_RASTERIZED_STREAM;
  return check("Create input pipeline", Ctx.Device->CreateGraphicsPipelineState(
                                            &Desc, IID_PPV_ARGS(&Out)));
}

HRESULT streamRoot(Context &Ctx, ComPtr<ID3D12RootSignature> &Out) {
  D3D12_ROOT_SIGNATURE_DESC Desc{};
  Desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
               D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT;
  return Ctx.root(Desc, Out);
}

std::uint32_t word(const std::vector<std::uint8_t> &Bytes, size_t Offset) {
  std::uint32_t Value = 0;
  std::memcpy(&Value, Bytes.data() + Offset, 4);
  return Value;
}

std::uint32_t bits(float Value) {
  std::uint32_t Out;
  std::memcpy(&Out, &Value, 4);
  return Out;
}

float fromBits(std::uint32_t Value) {
  float Out;
  std::memcpy(&Out, &Value, 4);
  return Out;
}

//===----------------------------------------------------------------------===//
// Vertex formats
//===----------------------------------------------------------------------===//

enum class Kind { Unorm, Snorm, Uint, Sint, Float, Half, Float11, Float10 };
enum class Shader { Float, Uint, Int };

/// One channel: \p Bits bits at bit \p Shift of the little-endian element,
/// written to output component \p Dest.
struct Channel {
  UINT Shift, Bits;
  UINT Dest;
};

struct VertexFormat {
  DXGI_FORMAT Format;
  const char *Name;
  UINT Bytes;
  Kind K;
  std::vector<Channel> Channels;
};

Shader shaderOf(Kind K) {
  return K == Kind::Uint   ? Shader::Uint
         : K == Kind::Sint ? Shader::Int
                           : Shader::Float;
}

/// Channels of \p Count components of \p Bits bits each in RGBA order.
std::vector<Channel> rgba(UINT Count, UINT Bits) {
  std::vector<Channel> Out;
  for (UINT I = 0; I < Count; ++I)
    Out.push_back({I * Bits, Bits, I});
  return Out;
}

/// Every format stock WARP reports IA_VERTEX_BUFFER support for.
std::vector<VertexFormat> vertexFormats() {
  std::vector<VertexFormat> Out;
  auto Plain = [&](DXGI_FORMAT Format, const char *Name, UINT Count, UINT Bits,
                   Kind K) {
    Out.push_back({Format, Name, Count * Bits / 8, K, rgba(Count, Bits)});
  };
#define FORMAT(Name) DXGI_FORMAT_##Name, #Name
  Plain(FORMAT(R32G32B32A32_FLOAT), 4, 32, Kind::Float);
  Plain(FORMAT(R32G32B32A32_UINT), 4, 32, Kind::Uint);
  Plain(FORMAT(R32G32B32A32_SINT), 4, 32, Kind::Sint);
  Plain(FORMAT(R32G32B32_FLOAT), 3, 32, Kind::Float);
  Plain(FORMAT(R32G32B32_UINT), 3, 32, Kind::Uint);
  Plain(FORMAT(R32G32B32_SINT), 3, 32, Kind::Sint);
  Plain(FORMAT(R16G16B16A16_FLOAT), 4, 16, Kind::Half);
  Plain(FORMAT(R16G16B16A16_UNORM), 4, 16, Kind::Unorm);
  Plain(FORMAT(R16G16B16A16_UINT), 4, 16, Kind::Uint);
  Plain(FORMAT(R16G16B16A16_SNORM), 4, 16, Kind::Snorm);
  Plain(FORMAT(R16G16B16A16_SINT), 4, 16, Kind::Sint);
  Plain(FORMAT(R32G32_FLOAT), 2, 32, Kind::Float);
  Plain(FORMAT(R32G32_UINT), 2, 32, Kind::Uint);
  Plain(FORMAT(R32G32_SINT), 2, 32, Kind::Sint);
  Out.push_back({FORMAT(R10G10B10A2_UNORM),
                 4,
                 Kind::Unorm,
                 {{0, 10, 0}, {10, 10, 1}, {20, 10, 2}, {30, 2, 3}}});
  Out.push_back({FORMAT(R10G10B10A2_UINT),
                 4,
                 Kind::Uint,
                 {{0, 10, 0}, {10, 10, 1}, {20, 10, 2}, {30, 2, 3}}});
  Out.push_back({FORMAT(R11G11B10_FLOAT),
                 4,
                 Kind::Float11,
                 {{0, 11, 0}, {11, 11, 1}, {22, 10, 2}}});
  Plain(FORMAT(R8G8B8A8_UNORM), 4, 8, Kind::Unorm);
  Plain(FORMAT(R8G8B8A8_UINT), 4, 8, Kind::Uint);
  Plain(FORMAT(R8G8B8A8_SNORM), 4, 8, Kind::Snorm);
  Plain(FORMAT(R8G8B8A8_SINT), 4, 8, Kind::Sint);
  Plain(FORMAT(R16G16_FLOAT), 2, 16, Kind::Half);
  Plain(FORMAT(R16G16_UNORM), 2, 16, Kind::Unorm);
  Plain(FORMAT(R16G16_UINT), 2, 16, Kind::Uint);
  Plain(FORMAT(R16G16_SNORM), 2, 16, Kind::Snorm);
  Plain(FORMAT(R16G16_SINT), 2, 16, Kind::Sint);
  Plain(FORMAT(R32_FLOAT), 1, 32, Kind::Float);
  Plain(FORMAT(R32_UINT), 1, 32, Kind::Uint);
  Plain(FORMAT(R32_SINT), 1, 32, Kind::Sint);
  Plain(FORMAT(R8G8_UNORM), 2, 8, Kind::Unorm);
  Plain(FORMAT(R8G8_UINT), 2, 8, Kind::Uint);
  Plain(FORMAT(R8G8_SNORM), 2, 8, Kind::Snorm);
  Plain(FORMAT(R8G8_SINT), 2, 8, Kind::Sint);
  Plain(FORMAT(R16_FLOAT), 1, 16, Kind::Half);
  Plain(FORMAT(R16_UNORM), 1, 16, Kind::Unorm);
  Plain(FORMAT(R16_UINT), 1, 16, Kind::Uint);
  Plain(FORMAT(R16_SNORM), 1, 16, Kind::Snorm);
  Plain(FORMAT(R16_SINT), 1, 16, Kind::Sint);
  Plain(FORMAT(R8_UNORM), 1, 8, Kind::Unorm);
  Plain(FORMAT(R8_UINT), 1, 8, Kind::Uint);
  Plain(FORMAT(R8_SNORM), 1, 8, Kind::Snorm);
  Plain(FORMAT(R8_SINT), 1, 8, Kind::Sint);
  Out.push_back({FORMAT(B8G8R8A8_UNORM),
                 4,
                 Kind::Unorm,
                 {{0, 8, 2}, {8, 8, 1}, {16, 8, 0}, {24, 8, 3}}});
  // The X channel is ignored, so alpha takes the missing-component default.
  Out.push_back({FORMAT(B8G8R8X8_UNORM),
                 4,
                 Kind::Unorm,
                 {{0, 8, 2}, {8, 8, 1}, {16, 8, 0}}});
  // Stock WARP reports vertex-buffer support for the 16-bit packed formats
  // but fetches every element of them as the missing-component default
  // (0, 0, 0, 1), whatever the data.
  for (auto [Format, Name] :
       {std::pair{DXGI_FORMAT_B5G6R5_UNORM, "B5G6R5_UNORM"},
        std::pair{DXGI_FORMAT_B5G5R5A1_UNORM, "B5G5R5A1_UNORM"},
        std::pair{DXGI_FORMAT_B4G4R4A4_UNORM, "B4G4R4A4_UNORM"},
        std::pair{DXGI_FORMAT_A4B4G4R4_UNORM, "A4B4G4R4_UNORM"}})
    Out.push_back({Format, Name, 2, Kind::Unorm, {}});
#undef FORMAT
  return Out;
}

std::uint32_t extract(const std::uint8_t *Element, UINT Shift, UINT Bits) {
  std::uint64_t Value = 0;
  for (UINT I = 0; I < Bits; ++I) {
    UINT Bit = Shift + I;
    Value |= std::uint64_t((Element[Bit / 8] >> (Bit % 8)) & 1) << I;
  }
  return std::uint32_t(Value);
}

/// An unsigned float of \p MantissaBits mantissa bits and a 5-bit exponent,
/// or with \p Sign a half.
float smallFloat(std::uint32_t Value, UINT MantissaBits, bool Sign) {
  std::uint32_t Mantissa = Value & ((1u << MantissaBits) - 1);
  std::uint32_t Exponent = (Value >> MantissaBits) & 31;
  bool Negative = Sign && ((Value >> (MantissaBits + 5)) & 1);
  float Magnitude;
  if (Exponent == 31)
    Magnitude = Mantissa ? NAN : INFINITY;
  else if (!Exponent)
    Magnitude = std::ldexp(float(Mantissa), -14 - int(MantissaBits));
  else
    Magnitude = std::ldexp(float(Mantissa + (1u << MantissaBits)),
                           int(Exponent) - 15 - int(MantissaBits));
  return Negative ? -Magnitude : Magnitude;
}

std::array<std::uint32_t, 4> decode(const VertexFormat &F,
                                    const std::uint8_t *Element) {
  bool Integer = shaderOf(F.K) != Shader::Float;
  std::array<std::uint32_t, 4> Out = {0, 0, 0, Integer ? 1u : bits(1.0f)};
  for (const Channel &C : F.Channels) {
    std::uint32_t Raw = extract(Element, C.Shift, C.Bits);
    std::uint32_t &Value = Out[C.Dest];
    switch (F.K) {
    case Kind::Unorm:
      Value = bits(float(Raw) / float((1u << C.Bits) - 1));
      break;
    case Kind::Snorm: {
      std::int32_t Signed = std::int32_t(Raw << (32 - C.Bits)) >> (32 - C.Bits);
      // Stock WARP multiplies by the reciprocal rather than dividing, which
      // can differ from the correctly rounded quotient in the last place.
      float Scale = 1.0f / float((1u << (C.Bits - 1)) - 1);
      Value = bits(std::max(float(Signed) * Scale, -1.0f));
      break;
    }
    case Kind::Uint:
      Value = Raw;
      break;
    case Kind::Sint:
      Value = C.Bits == 32 ? Raw
                           : std::uint32_t(std::int32_t(Raw << (32 - C.Bits)) >>
                                           (32 - C.Bits));
      break;
    case Kind::Float:
      Value = Raw;
      break;
    case Kind::Half:
      Value = bits(smallFloat(Raw, 10, true));
      break;
    case Kind::Float11:
    case Kind::Float10:
      Value = bits(smallFloat(Raw, C.Bits - 5, false));
      break;
    }
  }
  return Out;
}

bool isNaN(std::uint32_t Bits) {
  return (Bits & 0x7f800000u) == 0x7f800000u && (Bits & 0x7fffffu);
}

constexpr UINT FormatVertices = 16;
constexpr UINT FormatStride = 16;

/// Test vertices: all-zero, all-one, sign-bit and maximum bytes, then
/// mixed patterns.
std::vector<std::uint8_t> formatVertices() {
  std::vector<std::uint8_t> Out(FormatVertices * FormatStride);
  const std::uint8_t Fixed[] = {0x00, 0xff, 0x80, 0x7f, 0x01, 0x81};
  std::uint32_t State = 0x12345678u;
  for (UINT V = 0; V < FormatVertices; ++V)
    for (UINT B = 0; B < FormatStride; ++B) {
      std::uint8_t &Byte = Out[V * FormatStride + B];
      if (V < std::size(Fixed)) {
        Byte = Fixed[V];
      } else if (V == std::size(Fixed)) {
        // 1.0 as a half, and 0x3c003c00 as a float.
        Byte = B & 1 ? 0x3c : 0x00;
      } else {
        State = State * 1664525u + 1013904223u;
        Byte = std::uint8_t(State >> 24);
      }
    }
  return Out;
}

HRESULT formatSupportCase(Context &Ctx,
                          const std::vector<VertexFormat> &Formats) {
  HRESULT Result = S_OK;
  for (UINT Format = 1; Format <= DXGI_FORMAT_A4B4G4R4_UNORM; ++Format) {
    D3D12_FEATURE_DATA_FORMAT_SUPPORT Support{DXGI_FORMAT(Format)};
    if (FAILED(Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,
                                               &Support, sizeof(Support))))
      Support.Support1 = D3D12_FORMAT_SUPPORT1_NONE;
    bool Got = Support.Support1 & D3D12_FORMAT_SUPPORT1_IA_VERTEX_BUFFER;
    bool Want =
        std::any_of(Formats.begin(), Formats.end(), [&](const VertexFormat &F) {
          return F.Format == DXGI_FORMAT(Format);
        });
    // The runtime withholds every A4B4G4R4 driver bit beyond sampling from
    // the owned driver (a DDI-version gate, see W2 b5), so it may be clear.
    if (Got != Want && !(Format == DXGI_FORMAT_A4B4G4R4_UNORM && !Got)) {
      std::fprintf(stderr, "format %u: IA_VERTEX_BUFFER got %d want %d\n",
                   Format, int(Got), int(Want));
      Result = E_FAIL;
    }
  }
  return pass("vertex-formats support", Result);
}

HRESULT formatCase(Context &Ctx, ID3D12RootSignature *Root,
                   const VertexFormat &F) {
  std::string Name = std::string("vertex-formats ") + F.Name;
  static const wchar_t *Shaders[] = {L"FloatVS", L"UintVS", L"IntVS"};
  std::vector<D3D12_INPUT_ELEMENT_DESC> Elements = {
      {"ATTR", 0, F.Format, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA,
       0}};
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result =
      streamPipeline(Ctx, Root, Shaders[int(shaderOf(F.K))], Elements,
                     {{0, "VALUE", 0, 0, 4, 0}}, 16, Pipeline);
  Frame Fr(Ctx);
  std::vector<std::uint8_t> Got;
  auto Data = formatVertices();
  ComPtr<ID3D12Resource> Vertices;
  if (SUCCEEDED(Result))
    Result = Fr.begin(Root);
  if (SUCCEEDED(Result))
    Result = Fr.upload(Data, Vertices);
  if (SUCCEEDED(Result))
    Result = Fr.streamOutput(FormatVertices * 16, Got);
  if (FAILED(Result))
    return pass(Name, Result);
  D3D12_VERTEX_BUFFER_VIEW View{Vertices->GetGPUVirtualAddress(),
                                UINT(Data.size()), FormatStride};
  Fr->SetPipelineState(Pipeline.Get());
  Fr->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
  Fr->IASetVertexBuffers(0, 1, &View);
  Fr->DrawInstanced(FormatVertices, 1, 0, 0);
  Result = Fr.submit();
  if (FAILED(Result))
    return pass(Name, Result);
  unsigned Mismatches = 0;
  bool Floating = shaderOf(F.K) == Shader::Float;
  for (UINT V = 0; V < FormatVertices; ++V) {
    auto Want = decode(F, Data.data() + V * FormatStride);
    for (UINT C = 0; C < 4; ++C) {
      std::uint32_t Value = word(Got, (V * 4 + C) * 4);
      bool Same =
          Value == Want[C] || (Floating && isNaN(Value) && isNaN(Want[C]));
      if (!Same && Mismatches++ < 8)
        std::fprintf(stderr,
                     "%s vertex %u component %u: got 0x%08x (%g) want 0x%08x "
                     "(%g)\n",
                     Name.c_str(), V, C, Value, double(fromBits(Value)),
                     Want[C], double(fromBits(Want[C])));
    }
  }
  if (word(Got, FormatVertices * 16) != FormatVertices * 16) {
    std::fprintf(stderr, "%s filled size %u\n", Name.c_str(),
                 word(Got, FormatVertices * 16));
    ++Mismatches;
  }
  return pass(Name, Mismatches ? E_FAIL : S_OK);
}

HRESULT exerciseVertexFormats(Context &Ctx) {
  ComPtr<ID3D12RootSignature> Root;
  HRESULT Result = streamRoot(Ctx, Root);
  if (FAILED(Result))
    return Result;
  auto Formats = vertexFormats();
  Result = formatSupportCase(Ctx, Formats);
  for (const auto &F : Formats) {
    D3D12_FEATURE_DATA_FORMAT_SUPPORT Support{F.Format};
    if (FAILED(Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,
                                               &Support, sizeof(Support))) ||
        !(Support.Support1 & D3D12_FORMAT_SUPPORT1_IA_VERTEX_BUFFER)) {
      // Only the gated A4B4G4R4 gets here; the runtime rejects its layouts.
      std::printf("Graphics vertex-formats %s SKIP (not reported)\n", F.Name);
      continue;
    }
    if (FAILED(formatCase(Ctx, Root.Get(), F)))
      Result = E_FAIL;
  }
  return Result;
}

//===----------------------------------------------------------------------===//
// Instancing
//===----------------------------------------------------------------------===//

constexpr UINT InstanceSlots = 5;
constexpr UINT SlotWords = 64;
// Per-instance step rates of B, C and D in slots 1 to 3, and of E and F,
// which share slot 4.
constexpr UINT StepB = 1, StepC = 3, StepD = 0, StepEF = 2;

/// Word K of slot S holds 1000 S + K.
std::uint32_t slotWord(UINT Slot, UINT Index) { return 1000 * Slot + Index; }

struct InstancedDraw {
  const char *Name;
  UINT Count, Instances, Start;
  INT BaseVertex;
  UINT StartInstance;
  std::vector<std::uint32_t> Indices;
};

/// The per-instance element index D3D fetches for instance \p I.
UINT instanceIndex(const InstancedDraw &D, UINT I, UINT Step) {
  return D.StartInstance + (Step ? I / Step : 0);
}

HRESULT instancingCase(Context &Ctx, ID3D12RootSignature *Root,
                       ID3D12PipelineState *Pipeline, const InstancedDraw &D) {
  std::string Name = std::string("instancing ") + D.Name;
  Frame F(Ctx);
  std::vector<std::uint8_t> Got;
  UINT Records = D.Count * D.Instances;
  HRESULT Result = F.begin(Root);
  if (SUCCEEDED(Result))
    Result = F.streamOutput(UINT64(Records) * 32, Got);
  std::array<D3D12_VERTEX_BUFFER_VIEW, InstanceSlots> Views{};
  for (UINT Slot = 0; SUCCEEDED(Result) && Slot < InstanceSlots; ++Slot) {
    std::vector<std::uint8_t> Bytes(SlotWords * 4);
    for (UINT K = 0; K < SlotWords; ++K) {
      std::uint32_t Value = slotWord(Slot, K);
      std::memcpy(Bytes.data() + 4 * K, &Value, 4);
    }
    ComPtr<ID3D12Resource> Buffer;
    Result = F.upload(Bytes, Buffer);
    if (SUCCEEDED(Result))
      Views[Slot] = {Buffer->GetGPUVirtualAddress(), UINT(Bytes.size()),
                     Slot == 4 ? 8u : 4u};
  }
  ComPtr<ID3D12Resource> IndexBuffer;
  if (SUCCEEDED(Result) && !D.Indices.empty()) {
    std::vector<std::uint8_t> Bytes(D.Indices.size() * 4);
    std::memcpy(Bytes.data(), D.Indices.data(), Bytes.size());
    Result = F.upload(Bytes, IndexBuffer);
  }
  if (FAILED(Result))
    return pass(Name, Result);
  F->SetPipelineState(Pipeline);
  F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
  F->IASetVertexBuffers(0, InstanceSlots, Views.data());
  if (IndexBuffer) {
    D3D12_INDEX_BUFFER_VIEW View{IndexBuffer->GetGPUVirtualAddress(),
                                 UINT(D.Indices.size() * 4),
                                 DXGI_FORMAT_R32_UINT};
    F->IASetIndexBuffer(&View);
    F->DrawIndexedInstanced(D.Count, D.Instances, D.Start, D.BaseVertex,
                            D.StartInstance);
  } else {
    F->DrawInstanced(D.Count, D.Instances, D.Start, D.StartInstance);
  }
  Result = F.submit();
  if (FAILED(Result))
    return pass(Name, Result);
  unsigned Mismatches = 0;
  UINT Record = 0;
  for (UINT I = 0; I < D.Instances; ++I)
    for (UINT J = 0; J < D.Count; ++J, ++Record) {
      bool Indexed = !D.Indices.empty();
      // Stock WARP numbers non-indexed vertices from 0, not from the start
      // vertex, and indexed ones by their index without the base vertex.
      UINT Id = Indexed ? D.Indices[D.Start + J] : J;
      UINT Vertex = Indexed ? UINT(INT(Id) + D.BaseVertex) : D.Start + J;
      std::uint32_t Want[8] = {
          Id,
          I,
          slotWord(0, Vertex),
          slotWord(1, instanceIndex(D, I, StepB)),
          slotWord(2, instanceIndex(D, I, StepC)),
          slotWord(3, instanceIndex(D, I, StepD)),
          slotWord(4, 2 * instanceIndex(D, I, StepEF)),
          slotWord(4, 2 * instanceIndex(D, I, StepEF) + 1)};
      for (UINT C = 0; C < 8; ++C) {
        std::uint32_t Value = word(Got, (Record * 8 + C) * 4);
        if (Value != Want[C] && Mismatches++ < 8)
          std::fprintf(stderr,
                       "%s instance %u vertex %u word %u: got %u want %u\n",
                       Name.c_str(), I, J, C, Value, Want[C]);
      }
    }
  if (word(Got, Records * 32) != Records * 32) {
    std::fprintf(stderr, "%s filled size %u\n", Name.c_str(),
                 word(Got, Records * 32));
    ++Mismatches;
  }
  return pass(Name, Mismatches ? E_FAIL : S_OK);
}

HRESULT exerciseInstancing(Context &Ctx) {
  ComPtr<ID3D12RootSignature> Root;
  HRESULT Result = streamRoot(Ctx, Root);
  if (FAILED(Result))
    return Result;
  constexpr auto Vertex = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
  constexpr auto Instance = D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA;
  constexpr auto U32 = DXGI_FORMAT_R32_UINT;
  std::vector<D3D12_INPUT_ELEMENT_DESC> Elements = {
      {"A", 0, U32, 0, 0, Vertex, 0},
      {"B", 0, U32, 1, 0, Instance, StepB},
      {"C", 0, U32, 2, 0, Instance, StepC},
      {"D", 0, U32, 3, 0, Instance, StepD},
      {"E", 0, U32, 4, 0, Instance, StepEF},
      {"F", 0, U32, 4, 4, Instance, StepEF}};
  // The runtime rejects slots mixing classifications or step rates, and
  // per-vertex elements with a step rate.
  struct Slot4 {
    D3D12_INPUT_CLASSIFICATION E;
    UINT EStep;
    D3D12_INPUT_CLASSIFICATION F;
    UINT FStep;
  };
  const Slot4 Invalid[] = {{Instance, StepEF, Vertex, 0},
                           {Instance, StepEF, Instance, 1},
                           {Vertex, 1, Vertex, 1}};
  for (UINT K = 0; K < std::size(Invalid); ++K) {
    auto Layout = Elements;
    Layout[4].InputSlotClass = Invalid[K].E;
    Layout[4].InstanceDataStepRate = Invalid[K].EStep;
    Layout[5].InputSlotClass = Invalid[K].F;
    Layout[5].InstanceDataStepRate = Invalid[K].FStep;
    ComPtr<ID3D12PipelineState> Rejected;
    HRESULT Created = streamPipeline(
        Ctx, Root.Get(), L"InstanceVS", Layout,
        {{0, "IDS", 0, 0, 4, 0}, {0, "MORE", 0, 0, 4, 0}}, 32, Rejected);
    if (Created != E_INVALIDARG) {
      std::fprintf(stderr, "invalid layout %u: got 0x%08lx\n", K,
                   static_cast<unsigned long>(Created));
      Result = E_FAIL;
    }
  }
  pass("instancing invalid layouts", Result);
  ComPtr<ID3D12PipelineState> Pipeline;
  Result = streamPipeline(Ctx, Root.Get(), L"InstanceVS", Elements,
                          {{0, "IDS", 0, 0, 4, 0}, {0, "MORE", 0, 0, 4, 0}}, 32,
                          Pipeline);
  if (FAILED(Result))
    return pass("instancing pipeline", Result);
  const InstancedDraw Draws[] = {
      {"plain", 3, 7, 0, 0, 0, {}},
      {"offsets", 3, 7, 2, 0, 3, {}},
      {"indexed", 3, 5, 1, 2, 1, {9, 5, 0, 3}},
  };
  for (const auto &D : Draws)
    if (FAILED(instancingCase(Ctx, Root.Get(), Pipeline.Get(), D)))
      Result = E_FAIL;
  return Result;
}

//===----------------------------------------------------------------------===//
// Unbounded descriptor tables
//===----------------------------------------------------------------------===//

constexpr UINT TableBuffers = 4;

/// Table entry K is a two-element buffer holding 10 K + 1 and 10 K + 2.
HRESULT tableHeap(Context &Ctx, Frame &F, ComPtr<ID3D12DescriptorHeap> &Heap) {
  std::vector<std::uint8_t> Bytes(TableBuffers * 8);
  for (UINT K = 0; K < TableBuffers; ++K)
    for (UINT E = 0; E < 2; ++E) {
      std::uint32_t Value = 10 * K + 1 + E;
      std::memcpy(Bytes.data() + 8 * K + 4 * E, &Value, 4);
    }
  ComPtr<ID3D12Resource> Buffer;
  HRESULT Result = F.upload(Bytes, Buffer);
  D3D12_DESCRIPTOR_HEAP_DESC Desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                                  TableBuffers,
                                  D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  if (SUCCEEDED(Result))
    Result =
        check("Create table heap",
              Ctx.Device->CreateDescriptorHeap(&Desc, IID_PPV_ARGS(&Heap)));
  if (FAILED(Result))
    return Result;
  UINT Increment = Ctx.Device->GetDescriptorHandleIncrementSize(
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  for (UINT K = 0; K < TableBuffers; ++K) {
    D3D12_SHADER_RESOURCE_VIEW_DESC View{};
    View.Format = DXGI_FORMAT_R32_UINT;
    View.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    View.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    View.Buffer.FirstElement = 2 * K;
    View.Buffer.NumElements = 2;
    D3D12_CPU_DESCRIPTOR_HANDLE Handle =
        Heap->GetCPUDescriptorHandleForHeapStart();
    Handle.ptr += SIZE_T(K) * Increment;
    Ctx.Device->CreateShaderResourceView(Buffer.Get(), &View, Handle);
  }
  ID3D12DescriptorHeap *Heaps[] = {Heap.Get()};
  F->SetDescriptorHeaps(1, Heaps);
  return S_OK;
}

HRESULT tableRoot(Context &Ctx, ComPtr<ID3D12RootSignature> &Out) {
  D3D12_DESCRIPTOR_RANGE Range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0, 1,
                               0};
  D3D12_ROOT_PARAMETER Param{};
  Param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  Param.DescriptorTable = {1, &Range};
  Param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  D3D12_ROOT_SIGNATURE_DESC Desc{1, &Param};
  Desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
               D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT;
  return Ctx.root(Desc, Out);
}

HRESULT vertexTableCase(Context &Ctx, ID3D12RootSignature *Root) {
  const std::string Name = "unbounded-tables vertex";
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result = streamPipeline(Ctx, Root, L"TableVS", {},
                                  {{0, "VALUE", 0, 0, 4, 0}}, 16, Pipeline);
  Frame F(Ctx);
  ComPtr<ID3D12DescriptorHeap> Heap;
  std::vector<std::uint8_t> Got;
  if (SUCCEEDED(Result))
    Result = F.begin(Root);
  if (SUCCEEDED(Result))
    Result = tableHeap(Ctx, F, Heap);
  if (SUCCEEDED(Result))
    Result = F.streamOutput(TableBuffers * 16, Got);
  if (FAILED(Result))
    return pass(Name, Result);
  F->SetGraphicsRootDescriptorTable(0,
                                    Heap->GetGPUDescriptorHandleForHeapStart());
  F->SetPipelineState(Pipeline.Get());
  F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
  F->DrawInstanced(TableBuffers, 1, 0, 0);
  Result = F.submit();
  if (FAILED(Result))
    return pass(Name, Result);
  unsigned Mismatches = 0;
  for (UINT K = 0; K < TableBuffers; ++K) {
    const std::uint32_t Want[4] = {10 * K + 1, 10 * K + 2, K, 0};
    for (UINT C = 0; C < 4; ++C)
      if (word(Got, (K * 4 + C) * 4) != Want[C] && Mismatches++ < 8)
        std::fprintf(stderr, "%s vertex %u word %u: got %u want %u\n",
                     Name.c_str(), K, C, word(Got, (K * 4 + C) * 4), Want[C]);
  }
  return pass(Name, Mismatches ? E_FAIL : S_OK);
}

HRESULT pixelTableCase(Context &Ctx, ID3D12RootSignature *Root) {
  const std::string Name = "unbounded-tables pixel";
  constexpr DXGI_FORMAT Format = DXGI_FORMAT_R32G32B32A32_UINT;
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc{};
  Desc.pRootSignature = Root;
  HRESULT Result = Ctx.shader(L"FullVS", Desc.VS);
  if (SUCCEEDED(Result))
    Result = Ctx.shader(L"TablePS", Desc.PS);
  if (FAILED(Result))
    return pass(Name, Result);
  Desc.BlendState.RenderTarget[0].RenderTargetWriteMask =
      D3D12_COLOR_WRITE_ENABLE_ALL;
  Desc.SampleMask = UINT_MAX;
  Desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  Desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  Desc.RasterizerState.DepthClipEnable = TRUE;
  Desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  Desc.NumRenderTargets = 1;
  Desc.RTVFormats[0] = Format;
  Desc.SampleDesc.Count = 1;
  ComPtr<ID3D12PipelineState> Pipeline;
  Result = check(
      "Create table pixel pipeline",
      Ctx.Device->CreateGraphicsPipelineState(&Desc, IID_PPV_ARGS(&Pipeline)));
  ComPtr<ID3D12Resource> Target;
  ComPtr<ID3D12DescriptorHeap> RTVs;
  if (SUCCEEDED(Result)) {
    D3D12_HEAP_PROPERTIES Default{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC Texture{};
    Texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    Texture.Width = TableBuffers;
    Texture.Height = 1;
    Texture.DepthOrArraySize = 1;
    Texture.MipLevels = 1;
    Texture.Format = Format;
    Texture.SampleDesc.Count = 1;
    Texture.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    Result = check("Create table target",
                   Ctx.Device->CreateCommittedResource(
                       &Default, D3D12_HEAP_FLAG_NONE, &Texture,
                       D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                       IID_PPV_ARGS(&Target)));
  }
  D3D12_DESCRIPTOR_HEAP_DESC RTVDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  if (SUCCEEDED(Result))
    Result =
        check("Create RTV heap",
              Ctx.Device->CreateDescriptorHeap(&RTVDesc, IID_PPV_ARGS(&RTVs)));
  Frame F(Ctx);
  ComPtr<ID3D12DescriptorHeap> Heap;
  ComPtr<ID3D12Resource> Readback;
  if (SUCCEEDED(Result))
    Result = F.begin(Root);
  if (SUCCEEDED(Result))
    Result = tableHeap(Ctx, F, Heap);
  if (SUCCEEDED(Result))
    Result =
        createBuffer(Ctx.Device, D3D12_HEAP_TYPE_READBACK, TableBuffers * 16,
                     D3D12_RESOURCE_STATE_COPY_DEST, Readback);
  if (FAILED(Result))
    return pass(Name, Result);
  D3D12_CPU_DESCRIPTOR_HANDLE RTV = RTVs->GetCPUDescriptorHandleForHeapStart();
  Ctx.Device->CreateRenderTargetView(Target.Get(), nullptr, RTV);
  F->OMSetRenderTargets(1, &RTV, FALSE, nullptr);
  D3D12_VIEWPORT Viewport{0, 0, float(TableBuffers), 1, 0, 1};
  D3D12_RECT Scissor{0, 0, LONG(TableBuffers), 1};
  F->RSSetViewports(1, &Viewport);
  F->RSSetScissorRects(1, &Scissor);
  F->SetGraphicsRootDescriptorTable(0,
                                    Heap->GetGPUDescriptorHandleForHeapStart());
  F->SetPipelineState(Pipeline.Get());
  F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  F->DrawInstanced(3, 1, 0, 0);
  F.transition(Target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION Dst{Readback.Get(),
                                  D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  Dst.PlacedFootprint.Footprint = {Format, TableBuffers, 1, 1,
                                   D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
  D3D12_TEXTURE_COPY_LOCATION Src{Target.Get(),
                                  D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  F->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
  F.keep(Target);
  Result = F.submit();
  std::vector<std::uint8_t> Got(TableBuffers * 16);
  if (SUCCEEDED(Result)) {
    void *Mapped = nullptr;
    Result = check("Map table target", Readback->Map(0, nullptr, &Mapped));
    if (SUCCEEDED(Result)) {
      std::memcpy(Got.data(), Mapped, Got.size());
      Readback->Unmap(0, nullptr);
    }
  }
  if (FAILED(Result))
    return pass(Name, Result);
  unsigned Mismatches = 0;
  for (UINT K = 0; K < TableBuffers; ++K) {
    const std::uint32_t Want[4] = {10 * K + 1, 10 * K + 2, K, 7};
    for (UINT C = 0; C < 4; ++C)
      if (word(Got, (K * 4 + C) * 4) != Want[C] && Mismatches++ < 8)
        std::fprintf(stderr, "%s pixel %u word %u: got %u want %u\n",
                     Name.c_str(), K, C, word(Got, (K * 4 + C) * 4), Want[C]);
  }
  return pass(Name, Mismatches ? E_FAIL : S_OK);
}

HRESULT exerciseUnboundedTables(Context &Ctx) {
  ComPtr<ID3D12RootSignature> Root;
  HRESULT Result = tableRoot(Ctx, Root);
  if (FAILED(Result))
    return Result;
  if (FAILED(vertexTableCase(Ctx, Root.Get())))
    Result = E_FAIL;
  if (FAILED(pixelTableCase(Ctx, Root.Get())))
    Result = E_FAIL;
  return Result;
}
} // namespace

bool isGraphicsInputMode(const wchar_t *Mode) {
  for (const wchar_t *Name :
       {L"vertex-formats", L"instancing", L"unbounded-tables"})
    if (std::wcscmp(Mode, Name) == 0)
      return true;
  return false;
}

HRESULT exerciseGraphicsInput(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                              const wchar_t *Mode, const wchar_t *Prefix) {
  Context Ctx;
  Ctx.Device = Device;
  Ctx.Queue = Queue;
  Ctx.Prefix = Prefix;
  if (std::wcscmp(Mode, L"vertex-formats") == 0)
    return exerciseVertexFormats(Ctx);
  if (std::wcscmp(Mode, L"instancing") == 0)
    return exerciseInstancing(Ctx);
  return exerciseUnboundedTables(Ctx);
}
