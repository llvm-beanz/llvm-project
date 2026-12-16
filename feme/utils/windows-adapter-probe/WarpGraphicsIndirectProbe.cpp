//===- WarpGraphicsIndirectProbe.cpp - Indirect draws and bundles ---------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Public-API checks of ExecuteIndirect draws on a graphics root signature and
// of bundles recording graphics state, shared by the owned and stock WARP
// probes. Every case draws axis-aligned rectangles with even pixel corners,
// so each expected image, counter and query value is derived from the
// geometry alone.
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

bool isGraphicsIndirectMode(const wchar_t *Mode);
HRESULT exerciseGraphicsIndirect(ID3D12Device *Device,
                                 ID3D12CommandQueue *Queue, const wchar_t *Mode,
                                 const wchar_t *Prefix);

namespace {
constexpr UINT Size = 32;
constexpr UINT ReadPitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
constexpr std::uint32_t Red = 0xff0000ffu, Green = 0xff00ff00u,
                        Blue = 0xffff0000u, Black = 0xff000000u,
                        White = 0xffffffffu, Zero = 0;

// Root parameters of the shared graphics root signature.
enum : UINT {
  ColorParam,   // b0, one constant, all stages.
  ViewParam,    // b1 root CBV, pixel stage.
  SourceParam,  // t0 root SRV, pixel stage.
  CounterParam, // u0 root UAV, pixel stage.
  TableParam,   // t1 descriptor table, pixel stage.
  ShiftParam,   // b2, two constants, vertex stage.
};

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

struct Float3 {
  float X, Y, Z;
};
struct Float2 {
  float X, Y;
};

/// Two clockwise triangles covering [0, W) x [0, H).
void rect(std::vector<Float3> &V, float W, float H) {
  for (Float3 P : {Float3{0, 0, 0.5f}, Float3{W, 0, 0.5f}, Float3{0, H, 0.5f},
                   Float3{0, H, 0.5f}, Float3{W, 0, 0.5f}, Float3{W, H, 0.5f}})
    V.push_back(P);
}

/// The corners of [X0, X1) x [Y0, Y1) for the index list {0, 1, 2, 2, 1, 3}.
void corners(std::vector<Float3> &V, float X0, float Y0, float X1, float Y1) {
  for (Float3 P : {Float3{X0, Y0, 0.5f}, Float3{X1, Y0, 0.5f},
                   Float3{X0, Y1, 0.5f}, Float3{X1, Y1, 0.5f}})
    V.push_back(P);
}

// The shared vertex buffer: a 4x4 square at vertex 0, an 8x4 bar at vertex
// 6, an 8x8 square at vertex 12 and the corners of a 4x4 square at vertex
// 18. Instances add 0, (0, 8) and (12, 8).
constexpr UINT Small = 0, Bar = 6, Square = 12, Corners = 18;
constexpr Float2 Instances[] = {{0, 0}, {0, 8}, {12, 8}};
constexpr std::uint16_t QuadIndices[] = {0, 1, 2, 2, 1, 3};

/// Pixel-shader invocations stock WARP counts for a square of side 2K at
/// even coordinates (each triangle's span covers K(K+1)/2 whole quads).
std::uint64_t squareInvocations(std::uint64_t K) { return 4 * K * (K + 1); }

HRESULT createBuffer(ID3D12Device *Device, D3D12_HEAP_TYPE Heap, UINT64 Bytes,
                     D3D12_RESOURCE_STATES State, ComPtr<ID3D12Resource> &Out,
                     D3D12_RESOURCE_FLAGS Flags = D3D12_RESOURCE_FLAG_NONE) {
  D3D12_HEAP_PROPERTIES Properties{Heap};
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Desc.Width = std::max<UINT64>(Bytes, 4);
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

HRESULT uploadBuffer(ID3D12Device *Device, const void *Data, UINT64 Bytes,
                     ComPtr<ID3D12Resource> &Out) {
  HRESULT Result = createBuffer(Device, D3D12_HEAP_TYPE_UPLOAD, Bytes,
                                D3D12_RESOURCE_STATE_GENERIC_READ, Out);
  void *Mapped = nullptr;
  D3D12_RANGE Empty{0, 0};
  if (SUCCEEDED(Result))
    Result = check("Map upload", Out->Map(0, &Empty, &Mapped));
  if (FAILED(Result))
    return Result;
  std::memcpy(Mapped, Data, size_t(Bytes));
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
  return check("Wait for indirect queue", Result);
}

/// Device objects every case shares: the root signature, pipelines, the
/// geometry and a descriptor table naming a blue source word.
struct Context {
  ID3D12Device *Device = nullptr;
  ID3D12CommandQueue *Queue = nullptr;
  std::wstring Prefix;
  ComPtr<ID3D12RootSignature> Root;
  ComPtr<ID3D12PipelineState> Const, Cbv, Buffer, Table, Blend, Stencil;
  ComPtr<ID3D12Resource> Geometry, TableSource;
  ComPtr<ID3D12DescriptorHeap> Heap;
  D3D12_VERTEX_BUFFER_VIEW VertexViews[2] = {};
  D3D12_INDEX_BUFFER_VIEW IndexView = {};
  std::deque<std::vector<unsigned char>> Blobs;
  std::vector<ComPtr<ID3D12CommandAllocator>> Allocators;

  HRESULT shader(const wchar_t *Entry, D3D12_SHADER_BYTECODE &Out) {
    std::wstring Path = Prefix + L"-" + Entry + L".dxil";
    FILE *Input = nullptr;
    if (_wfopen_s(&Input, Path.c_str(), L"rb") || !Input) {
      std::fprintf(stderr, "Open %ls failed\n", Path.c_str());
      return E_FAIL;
    }
    std::vector<unsigned char> Bytes;
    unsigned char Chunk[4096];
    size_t Read;
    while ((Read = std::fread(Chunk, 1, sizeof(Chunk), Input)) != 0)
      Bytes.insert(Bytes.end(), Chunk, Chunk + Read);
    std::fclose(Input);
    if (Bytes.empty())
      return check("Read shader", E_FAIL);
    Blobs.push_back(std::move(Bytes));
    Out = {Blobs.back().data(), Blobs.back().size()};
    return S_OK;
  }

  enum class Kind { Plain, Blend, Stencil };

  HRESULT pipeline(const wchar_t *PS, Kind K,
                   ComPtr<ID3D12PipelineState> &Out) {
    static constexpr D3D12_INPUT_ELEMENT_DESC Elements[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,
         D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"OFFSET", 0, DXGI_FORMAT_R32G32_FLOAT, 1, 0,
         D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1}};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc{};
    Desc.pRootSignature = Root.Get();
    HRESULT Result = shader(L"MoveVS", Desc.VS);
    if (SUCCEEDED(Result))
      Result = shader(PS, Desc.PS);
    if (FAILED(Result))
      return Result;
    auto &B = Desc.BlendState.RenderTarget[0];
    B.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    B.SrcBlend = B.SrcBlendAlpha = D3D12_BLEND_ONE;
    B.DestBlend = B.DestBlendAlpha = D3D12_BLEND_ZERO;
    B.BlendOp = B.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    B.LogicOp = D3D12_LOGIC_OP_NOOP;
    if (K == Kind::Blend) {
      B.BlendEnable = TRUE;
      B.SrcBlend = B.SrcBlendAlpha = D3D12_BLEND_BLEND_FACTOR;
    }
    Desc.SampleMask = UINT_MAX;
    Desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    Desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    Desc.RasterizerState.DepthClipEnable = TRUE;
    Desc.InputLayout = {Elements, UINT(std::size(Elements))};
    Desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    Desc.NumRenderTargets = 1;
    Desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    if (K != Kind::Plain)
      Desc.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
    if (K == Kind::Stencil) {
      auto &D = Desc.DepthStencilState;
      D.StencilEnable = TRUE;
      D.StencilReadMask = D.StencilWriteMask = 0xff;
      D.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                     D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_EQUAL};
      D.BackFace = D.FrontFace;
    }
    Desc.SampleDesc.Count = 1;
    return check(
        "Create indirect pipeline",
        Device->CreateGraphicsPipelineState(&Desc, IID_PPV_ARGS(&Out)));
  }

  HRESULT init() {
    D3D12_DESCRIPTOR_RANGE Range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1, 0, 0};
    D3D12_ROOT_PARAMETER Params[6] = {};
    Params[ColorParam].ParameterType =
        D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    Params[ColorParam].Constants = {0, 0, 1};
    Params[ColorParam].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    Params[ViewParam].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    Params[ViewParam].Descriptor = {1, 0};
    Params[ViewParam].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    Params[SourceParam].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    Params[SourceParam].Descriptor = {0, 0};
    Params[SourceParam].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    Params[CounterParam].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    Params[CounterParam].Descriptor = {0, 0};
    Params[CounterParam].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    Params[TableParam].ParameterType =
        D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    Params[TableParam].DescriptorTable = {1, &Range};
    Params[TableParam].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    Params[ShiftParam].ParameterType =
        D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    Params[ShiftParam].Constants = {2, 0, 2};
    Params[ShiftParam].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    D3D12_ROOT_SIGNATURE_DESC Desc{
        UINT(std::size(Params)), Params, 0, nullptr,
        D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    ComPtr<ID3DBlob> Blob, Error;
    HRESULT Result =
        check("Serialize indirect root",
              D3D12SerializeRootSignature(&Desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                          &Blob, &Error));
    if (SUCCEEDED(Result))
      Result = check("Create indirect root",
                     Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                                 Blob->GetBufferSize(),
                                                 IID_PPV_ARGS(&Root)));
    if (SUCCEEDED(Result))
      Result = pipeline(L"ConstPS", Kind::Plain, Const);
    if (SUCCEEDED(Result))
      Result = pipeline(L"CbvPS", Kind::Plain, Cbv);
    if (SUCCEEDED(Result))
      Result = pipeline(L"BufferPS", Kind::Plain, Buffer);
    if (SUCCEEDED(Result))
      Result = pipeline(L"TablePS", Kind::Plain, Table);
    if (SUCCEEDED(Result))
      Result = pipeline(L"ConstPS", Kind::Blend, Blend);
    if (SUCCEEDED(Result))
      Result = pipeline(L"ConstPS", Kind::Stencil, Stencil);
    if (FAILED(Result))
      return Result;

    std::vector<Float3> V;
    rect(V, 4, 4);
    rect(V, 8, 4);
    rect(V, 8, 8);
    corners(V, 0, 0, 4, 4);
    UINT VertexBytes = UINT(V.size() * sizeof(Float3));
    std::vector<unsigned char> Bytes(VertexBytes + sizeof(Instances) +
                                     sizeof(QuadIndices));
    std::memcpy(Bytes.data(), V.data(), VertexBytes);
    std::memcpy(Bytes.data() + VertexBytes, Instances, sizeof(Instances));
    std::memcpy(Bytes.data() + VertexBytes + sizeof(Instances), QuadIndices,
                sizeof(QuadIndices));
    Result = uploadBuffer(Device, Bytes.data(), Bytes.size(), Geometry);
    std::uint32_t TableColor = Blue;
    if (SUCCEEDED(Result))
      Result = uploadBuffer(Device, &TableColor, 4, TableSource);
    D3D12_DESCRIPTOR_HEAP_DESC HeapDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    if (SUCCEEDED(Result))
      Result =
          check("Create indirect heap",
                Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&Heap)));
    if (FAILED(Result))
      return Result;
    D3D12_SHADER_RESOURCE_VIEW_DESC View{};
    View.Format = DXGI_FORMAT_R32_TYPELESS;
    View.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    View.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    View.Buffer.NumElements = 1;
    View.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    Device->CreateShaderResourceView(
        TableSource.Get(), &View, Heap->GetCPUDescriptorHandleForHeapStart());
    D3D12_GPU_VIRTUAL_ADDRESS Base = Geometry->GetGPUVirtualAddress();
    VertexViews[0] = {Base, VertexBytes, sizeof(Float3)};
    VertexViews[1] = {Base + VertexBytes, sizeof(Instances), sizeof(Float2)};
    IndexView = {Base + VertexBytes + sizeof(Instances), sizeof(QuadIndices),
                 DXGI_FORMAT_R16_UINT};
    return S_OK;
  }

  /// Records a closed bundle.
  HRESULT bundle(const std::function<void(ID3D12GraphicsCommandList *)> &Body,
                 ComPtr<ID3D12GraphicsCommandList> &Out) {
    ComPtr<ID3D12CommandAllocator> Allocator;
    HRESULT Result =
        check("Create bundle allocator",
              Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_BUNDLE,
                                             IID_PPV_ARGS(&Allocator)));
    if (SUCCEEDED(Result))
      Result = check("Create bundle",
                     Device->CreateCommandList(
                         0, D3D12_COMMAND_LIST_TYPE_BUNDLE, Allocator.Get(),
                         nullptr, IID_PPV_ARGS(&Out)));
    if (FAILED(Result))
      return Result;
    Allocators.push_back(Allocator);
    Body(Out.Get());
    return check("Close bundle", Out->Close());
  }

  /// Binds the shared root signature, geometry and triangle-list topology.
  void bind(ID3D12GraphicsCommandList *List, ID3D12PipelineState *Pipeline) {
    List->SetGraphicsRootSignature(Root.Get());
    List->SetPipelineState(Pipeline);
    List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    List->IASetVertexBuffers(0, 2, VertexViews);
    List->IASetIndexBuffer(&IndexView);
  }
};

void color(ID3D12GraphicsCommandList *List, std::uint32_t C) {
  List->SetGraphicsRoot32BitConstant(ColorParam, C, 0);
}

void shift(ID3D12GraphicsCommandList *List, INT X, INT Y) {
  INT Values[2] = {X, Y};
  List->SetGraphicsRoot32BitConstants(ShiftParam, 2, Values, 0);
}

/// An expected target: black, with rectangles painted in order.
struct Image {
  std::vector<std::uint32_t> Pixels =
      std::vector<std::uint32_t>(Size * Size, Black);
  Image &fill(UINT X0, UINT Y0, UINT X1, UINT Y1, std::uint32_t C) {
    for (UINT Y = Y0; Y < Y1; ++Y)
      for (UINT X = X0; X < X1; ++X)
        Pixels[Y * Size + X] = C;
    return *this;
  }
};

/// One direct command list drawing into a 32x32 RGBA8 target, optionally with
/// a D24S8 target, with every readback mapped on submit.
class Frame {
public:
  explicit Frame(Context &Ctx) : Ctx(Ctx) {}

  ID3D12GraphicsCommandList *operator->() const { return List.Get(); }
  ID3D12GraphicsCommandList *list() const { return List.Get(); }

  HRESULT begin(bool WithStencil = false, UINT8 ClearStencil = 0) {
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
    if (SUCCEEDED(Result))
      Result = texture(DXGI_FORMAT_R8G8B8A8_UNORM,
                       D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                       D3D12_RESOURCE_STATE_RENDER_TARGET, Target);
    if (SUCCEEDED(Result) && WithStencil)
      Result = texture(DXGI_FORMAT_D24_UNORM_S8_UINT,
                       D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                       D3D12_RESOURCE_STATE_DEPTH_WRITE, Depth);
    if (FAILED(Result))
      return Result;
    D3D12_CPU_DESCRIPTOR_HANDLE RTV =
        RTVs->GetCPUDescriptorHandleForHeapStart();
    D3D12_CPU_DESCRIPTOR_HANDLE DSV =
        DSVs->GetCPUDescriptorHandleForHeapStart();
    Device->CreateRenderTargetView(Target.Get(), nullptr, RTV);
    const float Clear[4] = {0, 0, 0, 1};
    List->ClearRenderTargetView(RTV, Clear, 0, nullptr);
    if (Depth) {
      Device->CreateDepthStencilView(Depth.Get(), nullptr, DSV);
      List->ClearDepthStencilView(
          DSV, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f,
          ClearStencil, 0, nullptr);
    }
    List->OMSetRenderTargets(1, &RTV, FALSE, Depth ? &DSV : nullptr);
    D3D12_VIEWPORT VP{0, 0, Size, Size, 0, 1};
    D3D12_RECT Scissor{0, 0, LONG(Size), LONG(Size)};
    List->RSSetViewports(1, &VP);
    List->RSSetScissorRects(1, &Scissor);
    ID3D12DescriptorHeap *Heaps[] = {Ctx.Heap.Get()};
    List->SetDescriptorHeaps(1, Heaps);
    List->SetGraphicsRootSignature(Ctx.Root.Get());
    List->SetGraphicsRootDescriptorTable(
        TableParam, Ctx.Heap->GetGPUDescriptorHandleForHeapStart());
    return S_OK;
  }

  HRESULT texture(DXGI_FORMAT Format, D3D12_RESOURCE_FLAGS Flags,
                  D3D12_RESOURCE_STATES State, ComPtr<ID3D12Resource> &Out) {
    D3D12_HEAP_PROPERTIES Default{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC Desc{};
    Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    Desc.Width = Size;
    Desc.Height = Size;
    Desc.DepthOrArraySize = 1;
    Desc.MipLevels = 1;
    Desc.Format = Format;
    Desc.SampleDesc.Count = 1;
    Desc.Flags = Flags;
    return check("Create texture", Ctx.Device->CreateCommittedResource(
                                       &Default, D3D12_HEAP_FLAG_NONE, &Desc,
                                       State, nullptr, IID_PPV_ARGS(&Out)));
  }

  /// An upload buffer holding \p Words, kept alive with the frame.
  HRESULT upload(const std::vector<std::uint32_t> &Words,
                 ID3D12Resource *&Out) {
    ComPtr<ID3D12Resource> Buffer;
    HRESULT Result = uploadBuffer(Ctx.Device, Words.data(),
                                  Words.size() * sizeof(std::uint32_t), Buffer);
    if (FAILED(Result))
      return Result;
    Keep.push_back(Buffer);
    Out = Buffer.Get();
    return S_OK;
  }

  /// A predication buffer holding \p Values, in the PREDICATION state.
  HRESULT predicate(const std::vector<std::uint64_t> &Values,
                    ID3D12Resource *&Out) {
    std::vector<std::uint32_t> Words(Values.size() * 2);
    std::memcpy(Words.data(), Values.data(), Words.size() * 4);
    ID3D12Resource *Source = nullptr;
    ComPtr<ID3D12Resource> Buffer;
    HRESULT Result = upload(Words, Source);
    if (SUCCEEDED(Result))
      Result =
          createBuffer(Ctx.Device, D3D12_HEAP_TYPE_DEFAULT, Words.size() * 4,
                       D3D12_RESOURCE_STATE_COPY_DEST, Buffer);
    if (FAILED(Result))
      return Result;
    List->CopyBufferRegion(Buffer.Get(), 0, Source, 0, Words.size() * 4);
    transition(Buffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_PREDICATION);
    Keep.push_back(Buffer);
    Out = Buffer.Get();
    return S_OK;
  }

  /// A zeroed default buffer in the UNORDERED_ACCESS state.
  HRESULT counter(UINT64 Bytes, ID3D12Resource *&Out) {
    ID3D12Resource *Source = nullptr;
    ComPtr<ID3D12Resource> Buffer;
    HRESULT Result =
        upload(std::vector<std::uint32_t>(size_t(Bytes / 4)), Source);
    if (SUCCEEDED(Result))
      Result = createBuffer(Ctx.Device, D3D12_HEAP_TYPE_DEFAULT, Bytes,
                            D3D12_RESOURCE_STATE_COPY_DEST, Buffer,
                            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if (FAILED(Result))
      return Result;
    List->CopyBufferRegion(Buffer.Get(), 0, Source, 0, Bytes);
    transition(Buffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Keep.push_back(Buffer);
    Out = Buffer.Get();
    return S_OK;
  }

  void transition(ID3D12Resource *Resource, D3D12_RESOURCE_STATES Before,
                  D3D12_RESOURCE_STATES After) {
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Transition.pResource = Resource;
    Barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    Barrier.Transition.StateBefore = Before;
    Barrier.Transition.StateAfter = After;
    List->ResourceBarrier(1, &Barrier);
  }

  /// Copies \p Bytes of \p Source, in COPY_SOURCE, into \p Out on submit.
  HRESULT readBuffer(ID3D12Resource *Source, UINT64 Bytes,
                     std::vector<std::uint8_t> &Out) {
    ComPtr<ID3D12Resource> Buffer;
    HRESULT Result = createBuffer(Ctx.Device, D3D12_HEAP_TYPE_READBACK, Bytes,
                                  D3D12_RESOURCE_STATE_COPY_DEST, Buffer);
    if (FAILED(Result))
      return Result;
    List->CopyBufferRegion(Buffer.Get(), 0, Source, 0, Bytes);
    Reads.push_back({Buffer, Bytes, &Out});
    return S_OK;
  }

  HRESULT resolve(ID3D12QueryHeap *Heap, D3D12_QUERY_TYPE Type, UINT Bytes,
                  std::vector<std::uint8_t> &Out) {
    ComPtr<ID3D12Resource> Buffer;
    HRESULT Result = createBuffer(Ctx.Device, D3D12_HEAP_TYPE_READBACK, Bytes,
                                  D3D12_RESOURCE_STATE_COPY_DEST, Buffer);
    if (FAILED(Result))
      return Result;
    List->ResolveQueryData(Heap, Type, 0, 1, Buffer.Get(), 0);
    Reads.push_back({Buffer, Bytes, &Out});
    return S_OK;
  }

  /// Closes, submits and waits, then maps every readback and the target.
  HRESULT submit(std::vector<std::uint32_t> &Pixels) {
    ComPtr<ID3D12Resource> Buffer;
    HRESULT Result =
        createBuffer(Ctx.Device, D3D12_HEAP_TYPE_READBACK, ReadPitch * Size,
                     D3D12_RESOURCE_STATE_COPY_DEST, Buffer);
    if (FAILED(Result))
      return Result;
    transition(Target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION Dst{};
    Dst.pResource = Buffer.Get();
    Dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    Dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, Size, Size, 1,
                                     ReadPitch};
    D3D12_TEXTURE_COPY_LOCATION Src{};
    Src.pResource = Target.Get();
    Src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
    Result = check("Close indirect list", List->Close());
    if (FAILED(Result))
      return Result;
    ID3D12CommandList *Lists[] = {List.Get()};
    Ctx.Queue->ExecuteCommandLists(1, Lists);
    Result = waitForQueue(Ctx.Device, Ctx.Queue);
    if (FAILED(Result))
      return Result;
    for (auto &Read : Reads) {
      void *Mapped = nullptr;
      D3D12_RANGE Range{0, size_t(Read.Bytes)};
      Result = check("Map readback", Read.Buffer->Map(0, &Range, &Mapped));
      if (FAILED(Result))
        return Result;
      auto *Bytes = static_cast<const std::uint8_t *>(Mapped);
      Read.Out->assign(Bytes, Bytes + Read.Bytes);
      Read.Buffer->Unmap(0, nullptr);
    }
    void *Mapped = nullptr;
    Result = check("Map target", Buffer->Map(0, nullptr, &Mapped));
    if (FAILED(Result))
      return Result;
    Pixels.resize(Size * Size);
    for (UINT Y = 0; Y < Size; ++Y)
      std::memcpy(Pixels.data() + Y * Size,
                  static_cast<const std::uint8_t *>(Mapped) + Y * ReadPitch,
                  Size * 4);
    Buffer->Unmap(0, nullptr);
    return S_OK;
  }

private:
  struct Read {
    ComPtr<ID3D12Resource> Buffer;
    UINT64 Bytes;
    std::vector<std::uint8_t> *Out;
  };
  Context &Ctx;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  ComPtr<ID3D12DescriptorHeap> RTVs, DSVs;
  ComPtr<ID3D12Resource> Target, Depth;
  std::vector<ComPtr<ID3D12Resource>> Keep;
  std::vector<Read> Reads;
};

HRESULT compareImage(const std::string &Name,
                     const std::vector<std::uint32_t> &Got, const Image &Want) {
  unsigned Bad = 0;
  for (UINT I = 0; I < Size * Size; ++I)
    if (Got[I] != Want.Pixels[I] && Bad++ < 8)
      std::fprintf(stderr, "%s: pixel (%u, %u) got 0x%08x want 0x%08x\n",
                   Name.c_str(), I % Size, I / Size, Got[I], Want.Pixels[I]);
  return Bad ? E_FAIL : S_OK;
}

HRESULT compareWords(const std::string &Name,
                     const std::vector<std::uint8_t> &Got,
                     const std::vector<std::uint64_t> &Want, UINT Width = 8) {
  bool Good = Got.size() == Want.size() * Width;
  for (size_t I = 0; Good && I < Want.size(); ++I) {
    std::uint64_t Word = 0;
    std::memcpy(&Word, Got.data() + I * Width, Width);
    Good = Word == Want[I];
  }
  if (!Good) {
    std::fprintf(stderr, "%s:", Name.c_str());
    for (size_t I = 0; I < Want.size(); ++I) {
      std::uint64_t Word = 0;
      if ((I + 1) * Width <= Got.size())
        std::memcpy(&Word, Got.data() + I * Width, Width);
      std::fprintf(stderr, " [%zu] got %llu want %llu", I,
                   (unsigned long long)Word, (unsigned long long)Want[I]);
    }
    std::fprintf(stderr, "\n");
  }
  return Good ? S_OK : E_FAIL;
}

/// Runs \p Body in a fresh frame and checks the target against \p Want.
HRESULT imageCase(Context &Ctx, const std::string &Name, const Image &Want,
                  const std::function<HRESULT(Frame &)> &Body,
                  bool WithStencil = false, UINT8 ClearStencil = 0) {
  Frame F(Ctx);
  std::vector<std::uint32_t> Pixels;
  HRESULT Result = F.begin(WithStencil, ClearStencil);
  if (SUCCEEDED(Result))
    Result = Body(F);
  if (SUCCEEDED(Result))
    Result = F.submit(Pixels);
  if (SUCCEEDED(Result))
    Result = compareImage(Name, Pixels, Want);
  return pass(Name, Result);
}

struct Statistics {
  std::uint64_t IAVertices = 0, IAPrimitives = 0, VSInvocations = 0,
                GSInvocations = 0, GSPrimitives = 0, CInvocations = 0,
                CPrimitives = 0, PSInvocations = 0, HSInvocations = 0,
                DSInvocations = 0, CSInvocations = 0;
};
static_assert(sizeof(Statistics) ==
              sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS));

/// Checks the occlusion count and pipeline statistics of \p Body, which
/// draws \p Vertices unindexed vertices as \p Prims unclipped triangles.
HRESULT queryCase(Context &Ctx, const std::string &Name, std::uint64_t Samples,
                  std::uint64_t Vertices, std::uint64_t PSInvocations,
                  const Image &Want,
                  const std::function<HRESULT(Frame &)> &Body) {
  Frame F(Ctx);
  ComPtr<ID3D12QueryHeap> Occlusion, Stats;
  D3D12_QUERY_HEAP_DESC OcclusionDesc{D3D12_QUERY_HEAP_TYPE_OCCLUSION, 1, 0};
  D3D12_QUERY_HEAP_DESC StatsDesc{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, 1,
                                  0};
  HRESULT Result = F.begin();
  if (SUCCEEDED(Result))
    Result = check(
        "CreateQueryHeap",
        Ctx.Device->CreateQueryHeap(&OcclusionDesc, IID_PPV_ARGS(&Occlusion)));
  if (SUCCEEDED(Result))
    Result =
        check("CreateQueryHeap",
              Ctx.Device->CreateQueryHeap(&StatsDesc, IID_PPV_ARGS(&Stats)));
  if (FAILED(Result))
    return pass(Name, Result);
  F->BeginQuery(Occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0);
  F->BeginQuery(Stats.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
  Result = Body(F);
  F->EndQuery(Stats.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
  F->EndQuery(Occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0);
  std::vector<std::uint8_t> Counted, Pipeline;
  std::vector<std::uint32_t> Pixels;
  if (SUCCEEDED(Result))
    Result = F.resolve(Occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, 8, Counted);
  if (SUCCEEDED(Result))
    Result = F.resolve(Stats.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS,
                       sizeof(Statistics), Pipeline);
  if (SUCCEEDED(Result))
    Result = F.submit(Pixels);
  Statistics S;
  S.IAVertices = S.VSInvocations = Vertices;
  S.IAPrimitives = S.CInvocations = S.CPrimitives = Vertices / 3;
  S.PSInvocations = PSInvocations;
  std::vector<std::uint64_t> WantStats(11);
  std::memcpy(WantStats.data(), &S, sizeof(S));
  if (SUCCEEDED(Result))
    Result = compareWords(Name + " occlusion", Counted, {Samples});
  if (SUCCEEDED(Result))
    Result = compareWords(Name + " statistics", Pipeline, WantStats);
  if (SUCCEEDED(Result))
    Result = compareImage(Name, Pixels, Want);
  return pass(Name, Result);
}

/// Appends a GPU virtual address as two argument-buffer words.
void address(std::vector<std::uint32_t> &Words, D3D12_GPU_VIRTUAL_ADDRESS A) {
  Words.push_back(std::uint32_t(A));
  Words.push_back(std::uint32_t(A >> 32));
}

HRESULT signature(Context &Ctx,
                  const std::vector<D3D12_INDIRECT_ARGUMENT_DESC> &Arguments,
                  UINT Stride, bool Root, ComPtr<ID3D12CommandSignature> &Out) {
  D3D12_COMMAND_SIGNATURE_DESC Desc{Stride, UINT(Arguments.size()),
                                    Arguments.data(), 0};
  return check("CreateCommandSignature",
               Ctx.Device->CreateCommandSignature(
                   &Desc, Root ? Ctx.Root.Get() : nullptr, IID_PPV_ARGS(&Out)));
}

D3D12_INDIRECT_ARGUMENT_DESC constantArgument(UINT Param, UINT Count) {
  D3D12_INDIRECT_ARGUMENT_DESC Desc{D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT};
  Desc.Constant = {Param, 0, Count};
  return Desc;
}

D3D12_INDIRECT_ARGUMENT_DESC viewArgument(D3D12_INDIRECT_ARGUMENT_TYPE Type,
                                          UINT Param) {
  D3D12_INDIRECT_ARGUMENT_DESC Desc{Type};
  Desc.ConstantBufferView.RootParameterIndex = Param;
  return Desc;
}

D3D12_INDIRECT_ARGUMENT_DESC vertexArgument(UINT Slot) {
  D3D12_INDIRECT_ARGUMENT_DESC Desc{
      D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW};
  Desc.VertexBuffer.Slot = Slot;
  return Desc;
}

constexpr D3D12_INDIRECT_ARGUMENT_DESC DrawArgument{
    D3D12_INDIRECT_ARGUMENT_TYPE_DRAW};
constexpr D3D12_INDIRECT_ARGUMENT_DESC IndexedArgument{
    D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED};
constexpr D3D12_INDIRECT_ARGUMENT_DESC IndexBufferArgument{
    D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW};
constexpr std::uint32_t Pad = 0xdeadbeefu;

// --- ExecuteIndirect draws. ---

/// Root constants and DRAW: a padded stride behind an argument-buffer
/// offset, count buffers that clamp below and above MaxCommandCount, zero
/// vertex and instance counts, and StartVertex/StartInstance.
HRESULT drawCase(Context &Ctx) {
  ComPtr<ID3D12CommandSignature> Signature;
  HRESULT Result = signature(Ctx,
                             {constantArgument(ColorParam, 1),
                              constantArgument(ShiftParam, 2), DrawArgument},
                             32, true, Signature);
  if (FAILED(Result))
    return pass("indirect draw", Result);
  // Each command: color, shift, {vertices, instances, start vertex, start
  // instance}, padding.
  std::vector<std::uint32_t> Arguments = {Pad, Pad, Pad, Pad};
  auto Command = [&](std::uint32_t C, INT X, INT Y, UINT Vertices, UINT Count,
                     UINT Start, UINT First) {
    for (std::uint32_t W : {C, std::uint32_t(X), std::uint32_t(Y), Vertices,
                            Count, Start, First, Pad})
      Arguments.push_back(W);
  };
  Command(Red, 2, 2, 6, 1, Small, 0);
  Command(Green, 10, 2, 6, 2, Bar, 1);
  Command(Blue, 0, 20, 6, 0, Small, 0);
  Command(Blue, 0, 24, 0, 1, Small, 0);
  Command(Blue, 20, 20, 6, 1, Square, 0);
  Command(Blue, 2, 20, 6, 1, Small, 0);
  Image Want;
  Want.fill(2, 2, 6, 6, Red)
      .fill(10, 10, 18, 14, Green)
      .fill(22, 10, 30, 14, Green)
      .fill(20, 20, 28, 28, Blue);
  return imageCase(Ctx, "indirect draw", Want, [&](Frame &F) {
    ID3D12Resource *Buffer = nullptr, *Counts = nullptr;
    HRESULT Result = F.upload(Arguments, Buffer);
    if (SUCCEEDED(Result))
      Result = F.upload({Pad, 4, 0, 7}, Counts);
    if (FAILED(Result))
      return Result;
    Ctx.bind(F.list(), Ctx.Const.Get());
    F->ExecuteIndirect(Signature.Get(), 5, Buffer, 16, Counts, 4);
    F->ExecuteIndirect(Signature.Get(), 1, Buffer, 16 + 5 * 32, Counts, 8);
    F->ExecuteIndirect(Signature.Get(), 1, Buffer, 16 + 4 * 32, Counts, 12);
    return S_OK;
  });
}

/// Vertex and index buffer views with a root CBV and DRAW_INDEXED: 16- and
/// 32-bit indices, StartIndex and positive and negative BaseVertex.
HRESULT indexedCase(Context &Ctx) {
  ComPtr<ID3D12CommandSignature> Signature;
  HRESULT Result =
      signature(Ctx,
                {vertexArgument(0), IndexBufferArgument,
                 viewArgument(D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW,
                              ViewParam),
                 IndexedArgument},
                64, true, Signature);
  if (FAILED(Result))
    return pass("indirect indexed", Result);
  // Vertices A: a decoy square, then the real one for BaseVertex 4. Vertices
  // B: the real square at 0, read through indices offset by BaseVertex -2.
  std::vector<Float3> A, B;
  corners(A, 24, 2, 30, 8);
  corners(A, 2, 18, 10, 26);
  corners(B, 14, 18, 22, 26);
  const std::uint16_t Short[] = {7, 7, 0, 1, 2, 2, 1, 3};
  const std::uint32_t Long[] = {2, 3, 4, 4, 3, 5};
  auto Words = [](const void *Data, size_t Bytes) {
    std::vector<std::uint32_t> W((Bytes + 3) / 4);
    std::memcpy(W.data(), Data, Bytes);
    return W;
  };
  std::vector<std::uint32_t> Views(128);
  Views[0] = Red;
  Views[64] = Blue;
  Image Want;
  Want.fill(2, 18, 10, 26, Red).fill(14, 18, 22, 26, Blue);
  return imageCase(Ctx, "indirect indexed", Want, [&](Frame &F) {
    ID3D12Resource *VA = nullptr, *VB = nullptr, *IA = nullptr, *IB = nullptr,
                   *CB = nullptr;
    HRESULT Result = F.upload(Words(A.data(), A.size() * sizeof(Float3)), VA);
    if (SUCCEEDED(Result))
      Result = F.upload(Words(B.data(), B.size() * sizeof(Float3)), VB);
    if (SUCCEEDED(Result))
      Result = F.upload(Words(Short, sizeof(Short)), IA);
    if (SUCCEEDED(Result))
      Result = F.upload(Words(Long, sizeof(Long)), IB);
    if (SUCCEEDED(Result))
      Result = F.upload(Views, CB);
    if (FAILED(Result))
      return Result;
    std::vector<std::uint32_t> Arguments;
    auto Command = [&](ID3D12Resource *V, UINT VBytes, ID3D12Resource *I,
                       UINT IBytes, DXGI_FORMAT Format, UINT64 View,
                       UINT StartIndex, INT BaseVertex) {
      address(Arguments, V->GetGPUVirtualAddress());
      Arguments.push_back(VBytes);
      Arguments.push_back(sizeof(Float3));
      address(Arguments, I->GetGPUVirtualAddress());
      Arguments.push_back(IBytes);
      Arguments.push_back(Format);
      address(Arguments, CB->GetGPUVirtualAddress() + View);
      for (std::uint32_t W :
           {6u, 1u, StartIndex, std::uint32_t(BaseVertex), 0u, Pad})
        Arguments.push_back(W);
    };
    Command(VA, UINT(A.size() * sizeof(Float3)), IA, sizeof(Short),
            DXGI_FORMAT_R16_UINT, 0, 2, 4);
    Command(VB, UINT(B.size() * sizeof(Float3)), IB, sizeof(Long),
            DXGI_FORMAT_R32_UINT, 256, 0, -2);
    ID3D12Resource *Arg = nullptr;
    Result = F.upload(Arguments, Arg);
    if (FAILED(Result))
      return Result;
    Ctx.bind(F.list(), Ctx.Cbv.Get());
    shift(F.list(), 0, 0);
    F->ExecuteIndirect(Signature.Get(), 2, Arg, 0, nullptr, 0);
    return S_OK;
  });
}

/// Root SRV and UAV arguments: each command reads its own color and counts
/// its shaded pixels into its own counter, at four-byte-aligned addresses.
HRESULT buffersCase(Context &Ctx) {
  ComPtr<ID3D12CommandSignature> Signature;
  HRESULT Result = signature(
      Ctx,
      {viewArgument(D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW,
                    SourceParam),
       viewArgument(D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW,
                    CounterParam),
       DrawArgument},
      32, true, Signature);
  if (FAILED(Result))
    return pass("indirect buffers", Result);
  std::vector<std::uint8_t> Counted;
  Image Want;
  Want.fill(2, 2, 10, 10, Red).fill(14, 10, 18, 14, Green);
  Result = imageCase(Ctx, "indirect buffers", Want, [&](Frame &F) {
    std::vector<std::uint32_t> Colors(128);
    Colors[1] = Red;
    Colors[65] = Green;
    ID3D12Resource *Source = nullptr, *Counter = nullptr, *Arg = nullptr;
    HRESULT Result = F.upload(Colors, Source);
    if (SUCCEEDED(Result))
      Result = F.counter(512, Counter);
    if (FAILED(Result))
      return Result;
    std::vector<std::uint32_t> Arguments;
    D3D12_GPU_VIRTUAL_ADDRESS S = Source->GetGPUVirtualAddress(),
                              C = Counter->GetGPUVirtualAddress();
    address(Arguments, S + 4);
    address(Arguments, C);
    for (std::uint32_t W : {6u, 1u, UINT(Square), 0u})
      Arguments.push_back(W);
    address(Arguments, S + 260);
    address(Arguments, C + 260);
    for (std::uint32_t W : {6u, 1u, UINT(Small), 2u})
      Arguments.push_back(W);
    Result = F.upload(Arguments, Arg);
    if (FAILED(Result))
      return Result;
    Ctx.bind(F.list(), Ctx.Buffer.Get());
    shift(F.list(), 2, 2);
    F->ExecuteIndirect(Signature.Get(), 2, Arg, 0, nullptr, 0);
    F.transition(Counter, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                 D3D12_RESOURCE_STATE_COPY_SOURCE);
    return F.readBuffer(Counter, 512, Counted);
  });
  if (FAILED(Result))
    return Result;
  std::vector<std::uint64_t> Want64(128);
  Want64[0] = 64;
  Want64[65] = 16;
  return pass("indirect buffer counters",
              compareWords("indirect buffer counters", Counted, Want64, 4));
}

/// State after ExecuteIndirect: the root constants and vertex buffer the
/// signature set are reset, while directly set state is inherited.
HRESULT postStateCase(Context &Ctx) {
  ComPtr<ID3D12CommandSignature> Colors, Vertices;
  HRESULT Result = signature(
      Ctx, {constantArgument(ColorParam, 1), DrawArgument}, 20, true, Colors);
  if (SUCCEEDED(Result))
    Result =
        signature(Ctx, {vertexArgument(0), DrawArgument}, 32, false, Vertices);
  if (FAILED(Result))
    return pass("indirect post-state", Result);
  Image Want;
  Want.fill(0, 0, 8, 8, Green).fill(16, 0, 24, 8, Zero).fill(0, 16, 8, 24, Red);
  return imageCase(Ctx, "indirect post-state", Want, [&](Frame &F) {
    ID3D12Resource *ColorArgs = nullptr, *VertexArgs = nullptr;
    HRESULT Result = F.upload({Green, 6, 1, UINT(Square), 0}, ColorArgs);
    if (FAILED(Result))
      return Result;
    D3D12_GPU_VIRTUAL_ADDRESS Squares =
        Ctx.VertexViews[0].BufferLocation + Square * sizeof(Float3);
    std::vector<std::uint32_t> Arguments;
    address(Arguments, Squares);
    Arguments.push_back(6 * sizeof(Float3));
    Arguments.push_back(sizeof(Float3));
    for (std::uint32_t W : {6u, 1u, 0u, 0u})
      Arguments.push_back(W);
    Result = F.upload(Arguments, VertexArgs);
    if (FAILED(Result))
      return Result;
    Ctx.bind(F.list(), Ctx.Const.Get());
    color(F.list(), Blue);
    shift(F.list(), 0, 0);
    F->ExecuteIndirect(Colors.Get(), 1, ColorArgs, 0, nullptr, 0);
    shift(F.list(), 16, 0);
    F->DrawInstanced(6, 1, Square, 0);
    color(F.list(), Red);
    shift(F.list(), 0, 16);
    F->ExecuteIndirect(Vertices.Get(), 1, VertexArgs, 0, nullptr, 0);
    shift(F.list(), 16, 16);
    F->DrawInstanced(6, 1, 0, 0);
    return S_OK;
  });
}

/// Predicated ExecuteIndirect: one skipped, one executed.
HRESULT predicationCase(Context &Ctx) {
  ComPtr<ID3D12CommandSignature> Signature;
  HRESULT Result =
      signature(Ctx, {constantArgument(ColorParam, 1), DrawArgument}, 20, true,
                Signature);
  if (FAILED(Result))
    return pass("indirect predication", Result);
  Image Want;
  Want.fill(16, 16, 24, 24, Red);
  return imageCase(Ctx, "indirect predication", Want, [&](Frame &F) {
    ID3D12Resource *Arg = nullptr, *Predicate = nullptr;
    HRESULT Result = F.upload(
        {Blue, 6, 1, UINT(Square), 0, Red, 6, 1, UINT(Square), 0}, Arg);
    if (SUCCEEDED(Result))
      Result = F.predicate({1, 0}, Predicate);
    if (FAILED(Result))
      return Result;
    Ctx.bind(F.list(), Ctx.Const.Get());
    shift(F.list(), 0, 0);
    F->SetPredication(Predicate, 8, D3D12_PREDICATION_OP_EQUAL_ZERO);
    F->ExecuteIndirect(Signature.Get(), 1, Arg, 0, nullptr, 0);
    F->SetPredication(Predicate, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    shift(F.list(), 16, 16);
    F->ExecuteIndirect(Signature.Get(), 1, Arg, 20, nullptr, 0);
    F->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    return S_OK;
  });
}

/// Occlusion and pipeline-statistics queries count every executed command
/// and nothing for zero-instance commands.
HRESULT indirectQueryCase(Context &Ctx) {
  ComPtr<ID3D12CommandSignature> Signature;
  HRESULT Result =
      signature(Ctx, {constantArgument(ColorParam, 1), DrawArgument}, 20, true,
                Signature);
  if (FAILED(Result))
    return pass("indirect queries", Result);
  Image Want;
  Want.fill(0, 0, 8, 8, Red).fill(0, 0, 4, 4, Green);
  return queryCase(
      Ctx, "indirect queries", 64 + 16, 12,
      squareInvocations(4) + squareInvocations(2), Want, [&](Frame &F) {
        ID3D12Resource *Arg = nullptr;
        HRESULT Result = F.upload({Red, 6, 1, UINT(Square), 0, Green, 6, 1,
                                   UINT(Small), 0, Blue, 6, 0, UINT(Small), 0},
                                  Arg);
        if (FAILED(Result))
          return Result;
        Ctx.bind(F.list(), Ctx.Const.Get());
        shift(F.list(), 0, 0);
        F->ExecuteIndirect(Signature.Get(), 3, Arg, 0, nullptr, 0);
        return S_OK;
      });
}

HRESULT exerciseExecuteIndirect(Context &Ctx) {
  HRESULT Result = S_OK;
  for (auto Case : {drawCase, indexedCase, buffersCase, postStateCase,
                    predicationCase, indirectQueryCase})
    if (FAILED(Case(Ctx)))
      Result = E_FAIL;
  return Result;
}

// --- Bundles. ---

/// A bundle sets its own pipeline, topology, buffers and root constants and
/// draws instanced and indexed.
HRESULT bundleRecordCase(Context &Ctx) {
  ComPtr<ID3D12GraphicsCommandList> Bundle;
  HRESULT Result = Ctx.bundle(
      [&](ID3D12GraphicsCommandList *B) {
        Ctx.bind(B, Ctx.Const.Get());
        color(B, Red);
        shift(B, 2, 2);
        B->DrawInstanced(6, 2, Bar, 1);
        color(B, Blue);
        shift(B, 20, 20);
        B->DrawIndexedInstanced(6, 1, 0, Corners, 0);
      },
      Bundle);
  if (FAILED(Result))
    return pass("bundle record", Result);
  Image Want;
  Want.fill(2, 10, 10, 14, Red)
      .fill(14, 10, 22, 14, Red)
      .fill(20, 20, 24, 24, Blue);
  return imageCase(Ctx, "bundle record", Want, [&](Frame &F) {
    F->ExecuteBundle(Bundle.Get());
    return S_OK;
  });
}

/// A bundle that sets the caller's root signature inherits its root
/// arguments, descriptor table and buffers, but not its pipeline or
/// topology.
HRESULT bundleInheritCase(Context &Ctx) {
  ComPtr<ID3D12GraphicsCommandList> Bundle;
  HRESULT Result = Ctx.bundle(
      [&](ID3D12GraphicsCommandList *B) {
        B->SetGraphicsRootSignature(Ctx.Root.Get());
        B->SetPipelineState(Ctx.Const.Get());
        B->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        B->DrawInstanced(6, 1, Square, 0);
        B->DrawIndexedInstanced(6, 1, 0, Corners, 1);
        B->SetPipelineState(Ctx.Table.Get());
        B->DrawInstanced(6, 1, Small, 2);
      },
      Bundle);
  if (FAILED(Result))
    return pass("bundle inherit", Result);
  Image Want;
  Want.fill(4, 4, 12, 12, Green)
      .fill(4, 12, 8, 16, Green)
      .fill(16, 12, 20, 16, Blue);
  return imageCase(Ctx, "bundle inherit", Want, [&](Frame &F) {
    Ctx.bind(F.list(), Ctx.Cbv.Get());
    F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
    color(F.list(), Green);
    shift(F.list(), 4, 4);
    F->ExecuteBundle(Bundle.Get());
    return S_OK;
  });
}

/// State a bundle sets remains set in the caller afterwards.
HRESULT bundleLeakCase(Context &Ctx) {
  ComPtr<ID3D12GraphicsCommandList> Bundle;
  HRESULT Result = Ctx.bundle(
      [&](ID3D12GraphicsCommandList *B) {
        Ctx.bind(B, Ctx.Const.Get());
        color(B, Blue);
        shift(B, 0, 0);
        B->DrawInstanced(6, 1, Square, 0);
      },
      Bundle);
  if (FAILED(Result))
    return pass("bundle leak", Result);
  Image Want;
  Want.fill(0, 0, 8, 8, Blue).fill(16, 0, 24, 8, Blue);
  return imageCase(Ctx, "bundle leak", Want, [&](Frame &F) {
    F->SetGraphicsRootSignature(Ctx.Root.Get());
    F->SetPipelineState(Ctx.Cbv.Get());
    F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
    F->ExecuteBundle(Bundle.Get());
    shift(F.list(), 16, 0);
    F->DrawInstanced(6, 1, Square, 0);
    return S_OK;
  });
}

/// One bundle executed repeatedly in one list, with different inherited
/// constants, and again in a second list recorded before either runs.
HRESULT bundleReuseCase(Context &Ctx) {
  ComPtr<ID3D12GraphicsCommandList> Bundle;
  HRESULT Result = Ctx.bundle(
      [&](ID3D12GraphicsCommandList *B) {
        B->SetGraphicsRootSignature(Ctx.Root.Get());
        B->SetPipelineState(Ctx.Const.Get());
        B->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        B->IASetVertexBuffers(0, 2, Ctx.VertexViews);
        B->DrawInstanced(6, 1, Small, 0);
      },
      Bundle);
  if (FAILED(Result))
    return pass("bundle reuse", Result);
  Frame First(Ctx), Second(Ctx);
  Result = First.begin();
  if (SUCCEEDED(Result))
    Result = Second.begin();
  if (FAILED(Result))
    return pass("bundle reuse", Result);
  color(First.list(), Red);
  shift(First.list(), 0, 0);
  First->ExecuteBundle(Bundle.Get());
  shift(First.list(), 8, 0);
  First->ExecuteBundle(Bundle.Get());
  color(Second.list(), Blue);
  shift(Second.list(), 0, 16);
  Second->ExecuteBundle(Bundle.Get());
  color(First.list(), Green);
  shift(First.list(), 16, 0);
  First->ExecuteBundle(Bundle.Get());
  std::vector<std::uint32_t> FirstPixels, SecondPixels;
  Result = First.submit(FirstPixels);
  if (SUCCEEDED(Result))
    Result = Second.submit(SecondPixels);
  Image FirstWant, SecondWant;
  FirstWant.fill(0, 0, 4, 4, Red)
      .fill(8, 0, 12, 4, Red)
      .fill(16, 0, 20, 4, Green);
  SecondWant.fill(0, 16, 4, 20, Blue);
  if (SUCCEEDED(Result))
    Result = compareImage("bundle reuse first", FirstPixels, FirstWant);
  if (SUCCEEDED(Result))
    Result = compareImage("bundle reuse second", SecondPixels, SecondWant);
  return pass("bundle reuse", Result);
}

/// A bundle sets the blend factor and stencil reference; both apply to its
/// draws and remain set in the caller.
HRESULT bundleOutputCase(Context &Ctx) {
  ComPtr<ID3D12GraphicsCommandList> Bundle;
  HRESULT Result = Ctx.bundle(
      [&](ID3D12GraphicsCommandList *B) {
        Ctx.bind(B, Ctx.Stencil.Get());
        B->OMSetStencilRef(3);
        color(B, Red);
        shift(B, 0, 8);
        B->DrawInstanced(6, 1, Square, 0);
        B->SetPipelineState(Ctx.Blend.Get());
        const float Factor[4] = {0, 1, 0, 1};
        B->OMSetBlendFactor(Factor);
        color(B, White);
        shift(B, 16, 0);
        B->DrawInstanced(6, 1, Square, 0);
      },
      Bundle);
  if (FAILED(Result))
    return pass("bundle output state", Result);
  Image Want;
  Want.fill(0, 8, 8, 16, Red)
      .fill(16, 0, 24, 8, Green)
      .fill(16, 16, 24, 24, Green)
      .fill(0, 24, 8, 32, Blue);
  return imageCase(
      Ctx, "bundle output state", Want,
      [&](Frame &F) {
        Ctx.bind(F.list(), Ctx.Stencil.Get());
        F->OMSetStencilRef(0);
        color(F.list(), Red);
        shift(F.list(), 0, 0);
        F->DrawInstanced(6, 1, Square, 0);
        F->ExecuteBundle(Bundle.Get());
        shift(F.list(), 16, 16);
        F->DrawInstanced(6, 1, Square, 0);
        F->SetPipelineState(Ctx.Stencil.Get());
        color(F.list(), Blue);
        shift(F.list(), 0, 24);
        F->DrawInstanced(6, 1, Square, 0);
        return S_OK;
      },
      true, 3);
}

/// ExecuteIndirect inside a bundle with a draw-only signature, limited by
/// MaxCommandCount and drawing with inherited root constants. Count buffers
/// and signatures that change bindings are invalid in a bundle, so Close
/// fails.
HRESULT bundleIndirectCase(Context &Ctx) {
  ComPtr<ID3D12CommandSignature> Draws, Colors;
  HRESULT Result = signature(Ctx, {DrawArgument}, 16, false, Draws);
  if (SUCCEEDED(Result))
    Result = signature(Ctx, {constantArgument(ColorParam, 1), DrawArgument}, 20,
                       true, Colors);
  ComPtr<ID3D12Resource> Arg, Counts;
  const std::uint32_t Arguments[] = {6, 1, UINT(Square), 0,
                                     6, 1, UINT(Small),  1};
  const std::uint32_t Count = 1;
  if (SUCCEEDED(Result))
    Result = uploadBuffer(Ctx.Device, Arguments, sizeof(Arguments), Arg);
  if (SUCCEEDED(Result))
    Result = uploadBuffer(Ctx.Device, &Count, sizeof(Count), Counts);
  ComPtr<ID3D12GraphicsCommandList> Bundle;
  if (SUCCEEDED(Result))
    Result = Ctx.bundle(
        [&](ID3D12GraphicsCommandList *B) {
          Ctx.bind(B, Ctx.Const.Get());
          B->ExecuteIndirect(Draws.Get(), 1, Arg.Get(), 0, nullptr, 0);
        },
        Bundle);
  auto Invalid = [&](const char *What, ID3D12CommandSignature *Signature,
                     ID3D12Resource *CountBuffer) {
    ComPtr<ID3D12CommandAllocator> Allocator;
    ComPtr<ID3D12GraphicsCommandList> B;
    HRESULT Result =
        check("Create bundle allocator",
              Ctx.Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_BUNDLE,
                                                 IID_PPV_ARGS(&Allocator)));
    if (SUCCEEDED(Result))
      Result = check("Create bundle",
                     Ctx.Device->CreateCommandList(
                         0, D3D12_COMMAND_LIST_TYPE_BUNDLE, Allocator.Get(),
                         nullptr, IID_PPV_ARGS(&B)));
    if (FAILED(Result))
      return Result;
    Ctx.bind(B.Get(), Ctx.Const.Get());
    B->ExecuteIndirect(Signature, 1, Arg.Get(), 0, CountBuffer, 0);
    HRESULT Closed = B->Close();
    if (Closed == E_INVALIDARG)
      return S_OK;
    std::fprintf(stderr, "Close of a bundle with %s: 0x%08lx\n", What,
                 static_cast<unsigned long>(Closed));
    return E_FAIL;
  };
  if (SUCCEEDED(Result))
    Result = Invalid("a count buffer", Draws.Get(), Counts.Get());
  if (SUCCEEDED(Result))
    Result = Invalid("root arguments", Colors.Get(), nullptr);
  if (FAILED(Result))
    return pass("bundle indirect", Result);
  Image Want;
  Want.fill(4, 4, 12, 12, Green).fill(20, 20, 24, 24, Green);
  return imageCase(Ctx, "bundle indirect", Want, [&](Frame &F) {
    color(F.list(), Green);
    shift(F.list(), 4, 4);
    F->ExecuteBundle(Bundle.Get());
    shift(F.list(), 20, 20);
    F->DrawInstanced(6, 1, Small, 0);
    return S_OK;
  });
}
ComPtr<ID3D12GraphicsCommandList> squaresBundle(Context &Ctx) {
  ComPtr<ID3D12GraphicsCommandList> Bundle;
  if (FAILED(Ctx.bundle(
          [&](ID3D12GraphicsCommandList *B) {
            Ctx.bind(B, Ctx.Const.Get());
            B->DrawInstanced(6, 1, Square, 0);
            B->DrawInstanced(6, 1, Small, 0);
          },
          Bundle)))
    return nullptr;
  return Bundle;
}

/// Queries around ExecuteBundle count the bundle's draws.
HRESULT bundleQueryCase(Context &Ctx) {
  ComPtr<ID3D12GraphicsCommandList> Bundle = squaresBundle(Ctx);
  if (!Bundle)
    return pass("bundle queries", E_FAIL);
  Image Want;
  Want.fill(0, 0, 8, 8, Red);
  return queryCase(Ctx, "bundle queries", 64 + 16, 12,
                   squareInvocations(4) + squareInvocations(2), Want,
                   [&](Frame &F) {
                     F->SetGraphicsRootSignature(Ctx.Root.Get());
                     color(F.list(), Red);
                     shift(F.list(), 0, 0);
                     F->ExecuteBundle(Bundle.Get());
                     return S_OK;
                   });
}

/// Predication set by the caller applies to the bundle's draws.
HRESULT bundlePredicationCase(Context &Ctx) {
  ComPtr<ID3D12GraphicsCommandList> Bundle = squaresBundle(Ctx);
  if (!Bundle)
    return pass("bundle predication", E_FAIL);
  Image Want;
  Want.fill(16, 16, 24, 24, Red);
  return imageCase(Ctx, "bundle predication", Want, [&](Frame &F) {
    ID3D12Resource *Predicate = nullptr;
    HRESULT Result = F.predicate({0, 1}, Predicate);
    if (FAILED(Result))
      return Result;
    color(F.list(), Red);
    shift(F.list(), 0, 0);
    F->SetPredication(Predicate, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    F->ExecuteBundle(Bundle.Get());
    F->SetPredication(Predicate, 8, D3D12_PREDICATION_OP_EQUAL_ZERO);
    shift(F.list(), 16, 16);
    F->ExecuteBundle(Bundle.Get());
    F->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    return S_OK;
  });
}

HRESULT exerciseBundles(Context &Ctx) {
  HRESULT Result = S_OK;
  for (auto Case : {bundleRecordCase, bundleInheritCase, bundleLeakCase,
                    bundleReuseCase, bundleOutputCase, bundleIndirectCase,
                    bundleQueryCase, bundlePredicationCase})
    if (FAILED(Case(Ctx)))
      Result = E_FAIL;
  return Result;
}
} // namespace

bool isGraphicsIndirectMode(const wchar_t *Mode) {
  return std::wcscmp(Mode, L"execute-indirect") == 0 ||
         std::wcscmp(Mode, L"bundles") == 0;
}

HRESULT exerciseGraphicsIndirect(ID3D12Device *Device,
                                 ID3D12CommandQueue *Queue, const wchar_t *Mode,
                                 const wchar_t *Prefix) {
  Context Ctx;
  Ctx.Device = Device;
  Ctx.Queue = Queue;
  Ctx.Prefix = Prefix;
  HRESULT Result = Ctx.init();
  if (FAILED(Result))
    return Result;
  if (std::wcscmp(Mode, L"execute-indirect") == 0)
    return exerciseExecuteIndirect(Ctx);
  return exerciseBundles(Ctx);
}
