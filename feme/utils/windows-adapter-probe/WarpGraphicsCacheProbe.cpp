//===- WarpGraphicsCacheProbe.cpp - Cached PSOs and pipeline libraries ----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Public-API checks of cached pipeline-state blobs and pipeline libraries,
// shared by the owned and stock WARP probes. The D3D12 runtime owns the blob
// and library formats; stock WARP stores no driver data in them, so every
// pipeline loaded from a blob or library is recreated from the application's
// descriptor. Each case draws one rectangle or fills one buffer and compares
// it with an image or word list derived from the inputs alone, in this
// process and in a child process that reloads the serialized blobs.
//
//===----------------------------------------------------------------------===//

#include <windows.h>

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <deque>
#include <functional>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

bool isGraphicsCacheMode(const wchar_t *Mode);
HRESULT exerciseGraphicsCache(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                              const wchar_t *Mode, const wchar_t *Prefix);

namespace {
constexpr UINT Size = 32;
constexpr UINT ReadPitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
constexpr UINT Words = 64;
constexpr std::uint32_t Black = 0xff000000u, Red = 0xff0000ffu,
                        Green = 0xff00ff00u;
// The drawn rectangle, in target pixels.
constexpr UINT X0 = 4, Y0 = 8, X1 = 20, Y1 = 24;

enum : UINT { ColorParam, OutputParam };

HRESULT check(const char *What, HRESULT Result) {
  if (FAILED(Result))
    std::fprintf(stderr, "%s failed: 0x%08lx\n", What,
                 static_cast<unsigned long>(Result));
  return Result;
}

/// Fails unless \p Result is exactly \p Want.
HRESULT expect(const char *What, HRESULT Result, HRESULT Want) {
  if (Result == Want)
    return S_OK;
  std::fprintf(stderr, "%s: got 0x%08lx want 0x%08lx\n", What,
               static_cast<unsigned long>(Result),
               static_cast<unsigned long>(Want));
  return E_FAIL;
}

HRESULT pass(const char *Name, HRESULT Result) {
  if (SUCCEEDED(Result))
    std::printf("Graphics cache %s PASS\n", Name);
  else
    std::fprintf(stderr, "Graphics cache %s FAIL\n", Name);
  return Result;
}

bool sameObject(IUnknown *A, IUnknown *B) {
  ComPtr<IUnknown> UA, UB;
  return A && B && SUCCEEDED(A->QueryInterface(IID_PPV_ARGS(&UA))) &&
         SUCCEEDED(B->QueryInterface(IID_PPV_ARGS(&UB))) && UA == UB;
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
  return check("Create buffer", Device->CreateCommittedResource(
                                    &Properties, D3D12_HEAP_FLAG_NONE, &Desc,
                                    State, nullptr, IID_PPV_ARGS(&Out)));
}

HRESULT waitForQueue(ID3D12Device *Device, ID3D12CommandQueue *Queue) {
  ComPtr<ID3D12Fence> Fence;
  HRESULT Result =
      check("CreateFence", Device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                               IID_PPV_ARGS(&Fence)));
  if (SUCCEEDED(Result))
    Result = check("Signal", Queue->Signal(Fence.Get(), 1));
  if (FAILED(Result))
    return Result;
  HANDLE Event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!Event)
    return check("CreateEvent", HRESULT_FROM_WIN32(GetLastError()));
  Result = Fence->SetEventOnCompletion(1, Event);
  if (SUCCEEDED(Result) && WaitForSingleObject(Event, 120000) != WAIT_OBJECT_0)
    Result = E_FAIL;
  CloseHandle(Event);
  if (SUCCEEDED(Result) && Fence->GetCompletedValue() != 1)
    Result = E_FAIL;
  return check("Wait for cache queue", Result);
}

HRESULT readFile(const std::wstring &Path, std::vector<unsigned char> &Out) {
  FILE *Input = nullptr;
  if (_wfopen_s(&Input, Path.c_str(), L"rb") || !Input) {
    std::fprintf(stderr, "Open %ls failed\n", Path.c_str());
    return E_FAIL;
  }
  Out.clear();
  unsigned char Chunk[4096];
  size_t Read;
  while ((Read = std::fread(Chunk, 1, sizeof(Chunk), Input)) != 0)
    Out.insert(Out.end(), Chunk, Chunk + Read);
  std::fclose(Input);
  return Out.empty() ? check("Read file", E_FAIL) : S_OK;
}

HRESULT writeFile(const std::wstring &Path, const void *Data, size_t Bytes) {
  FILE *Output = nullptr;
  if (_wfopen_s(&Output, Path.c_str(), L"wb") || !Output) {
    std::fprintf(stderr, "Create %ls failed\n", Path.c_str());
    return E_FAIL;
  }
  bool Good = std::fwrite(Data, 1, Bytes, Output) == Bytes;
  Good &= std::fclose(Output) == 0;
  return Good ? S_OK : check("Write file", E_FAIL);
}

/// The root signature, shaders, geometry and descriptors every case shares.
struct Context {
  ID3D12Device *Device = nullptr;
  ID3D12CommandQueue *Queue = nullptr;
  std::wstring Prefix;
  ComPtr<ID3D12RootSignature> Root;
  ComPtr<ID3D12Resource> Geometry;
  D3D12_VERTEX_BUFFER_VIEW VertexView{};
  std::deque<std::vector<unsigned char>> Blobs;
  D3D12_SHADER_BYTECODE VS{}, PS{}, CS{};
  static constexpr D3D12_INPUT_ELEMENT_DESC Elements[] = {
      {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,
       D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};

  HRESULT shader(const wchar_t *Entry, D3D12_SHADER_BYTECODE &Out) {
    std::vector<unsigned char> Bytes;
    HRESULT Result = readFile(Prefix + L"-" + Entry + L".dxil", Bytes);
    if (FAILED(Result))
      return Result;
    Blobs.push_back(std::move(Bytes));
    Out = {Blobs.back().data(), Blobs.back().size()};
    return S_OK;
  }

  HRESULT init() {
    D3D12_ROOT_PARAMETER Params[2] = {};
    Params[ColorParam].ParameterType =
        D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    Params[ColorParam].Constants = {0, 0, 1};
    Params[OutputParam].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    Params[OutputParam].Descriptor = {0, 0};
    D3D12_ROOT_SIGNATURE_DESC Desc{
        2, Params, 0, nullptr,
        D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    ComPtr<ID3DBlob> Blob, Error;
    HRESULT Result =
        check("Serialize cache root",
              D3D12SerializeRootSignature(&Desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                          &Blob, &Error));
    if (SUCCEEDED(Result))
      Result = check("Create cache root",
                     Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                                 Blob->GetBufferSize(),
                                                 IID_PPV_ARGS(&Root)));
    if (SUCCEEDED(Result))
      Result = shader(L"QuadVS", VS);
    if (SUCCEEDED(Result))
      Result = shader(L"ColorPS", PS);
    if (SUCCEEDED(Result))
      Result = shader(L"FillCS", CS);
    if (FAILED(Result))
      return Result;
    const float Vertices[6][3] = {{X0, Y0, 0.5f}, {X1, Y0, 0.5f},
                                  {X0, Y1, 0.5f}, {X0, Y1, 0.5f},
                                  {X1, Y0, 0.5f}, {X1, Y1, 0.5f}};
    Result = createBuffer(Device, D3D12_HEAP_TYPE_UPLOAD, sizeof(Vertices),
                          D3D12_RESOURCE_STATE_GENERIC_READ, Geometry);
    void *Mapped = nullptr;
    D3D12_RANGE Empty{0, 0};
    if (SUCCEEDED(Result))
      Result = check("Map geometry", Geometry->Map(0, &Empty, &Mapped));
    if (FAILED(Result))
      return Result;
    std::memcpy(Mapped, Vertices, sizeof(Vertices));
    Geometry->Unmap(0, nullptr);
    VertexView = {Geometry->GetGPUVirtualAddress(), sizeof(Vertices),
                  sizeof(Vertices[0])};
    return S_OK;
  }

  D3D12_GRAPHICS_PIPELINE_STATE_DESC graphicsDesc() const {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc{};
    Desc.pRootSignature = Root.Get();
    Desc.VS = VS;
    Desc.PS = PS;
    auto &B = Desc.BlendState.RenderTarget[0];
    B.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    B.SrcBlend = B.SrcBlendAlpha = D3D12_BLEND_ONE;
    B.DestBlend = B.DestBlendAlpha = D3D12_BLEND_ZERO;
    B.BlendOp = B.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    B.LogicOp = D3D12_LOGIC_OP_NOOP;
    Desc.SampleMask = UINT_MAX;
    Desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    Desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    Desc.RasterizerState.DepthClipEnable = TRUE;
    Desc.InputLayout = {Elements, UINT(std::size(Elements))};
    Desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    Desc.NumRenderTargets = 1;
    Desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    Desc.SampleDesc.Count = 1;
    return Desc;
  }

  D3D12_COMPUTE_PIPELINE_STATE_DESC computeDesc() const {
    D3D12_COMPUTE_PIPELINE_STATE_DESC Desc{};
    Desc.pRootSignature = Root.Get();
    Desc.CS = CS;
    return Desc;
  }

  HRESULT list(ComPtr<ID3D12CommandAllocator> &Allocator,
               ComPtr<ID3D12GraphicsCommandList> &List) {
    HRESULT Result =
        check("CreateCommandAllocator",
              Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                             IID_PPV_ARGS(&Allocator)));
    if (SUCCEEDED(Result))
      Result = check("CreateCommandList",
                     Device->CreateCommandList(
                         0, D3D12_COMMAND_LIST_TYPE_DIRECT, Allocator.Get(),
                         nullptr, IID_PPV_ARGS(&List)));
    return Result;
  }

  /// Draws the rectangle with \p Pipeline in \p Color and checks the target.
  HRESULT draw(const char *Name, ID3D12PipelineState *Pipeline,
               std::uint32_t Color) {
    ComPtr<ID3D12CommandAllocator> Allocator;
    ComPtr<ID3D12GraphicsCommandList> List;
    ComPtr<ID3D12DescriptorHeap> RTVs;
    ComPtr<ID3D12Resource> Target, Readback;
    HRESULT Result = list(Allocator, List);
    D3D12_DESCRIPTOR_HEAP_DESC HeapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    if (SUCCEEDED(Result))
      Result =
          check("Create RTV heap",
                Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&RTVs)));
    D3D12_HEAP_PROPERTIES Default{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC Desc{};
    Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    Desc.Width = Desc.Height = Size;
    Desc.DepthOrArraySize = Desc.MipLevels = 1;
    Desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    Desc.SampleDesc.Count = 1;
    Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (SUCCEEDED(Result))
      Result = check("Create target", Device->CreateCommittedResource(
                                          &Default, D3D12_HEAP_FLAG_NONE, &Desc,
                                          D3D12_RESOURCE_STATE_RENDER_TARGET,
                                          nullptr, IID_PPV_ARGS(&Target)));
    if (SUCCEEDED(Result))
      Result = createBuffer(Device, D3D12_HEAP_TYPE_READBACK, ReadPitch * Size,
                            D3D12_RESOURCE_STATE_COPY_DEST, Readback);
    if (FAILED(Result))
      return Result;
    D3D12_CPU_DESCRIPTOR_HANDLE RTV =
        RTVs->GetCPUDescriptorHandleForHeapStart();
    Device->CreateRenderTargetView(Target.Get(), nullptr, RTV);
    const float Clear[4] = {0, 0, 0, 1};
    List->ClearRenderTargetView(RTV, Clear, 0, nullptr);
    List->OMSetRenderTargets(1, &RTV, FALSE, nullptr);
    D3D12_VIEWPORT VP{0, 0, Size, Size, 0, 1};
    D3D12_RECT Scissor{0, 0, LONG(Size), LONG(Size)};
    List->RSSetViewports(1, &VP);
    List->RSSetScissorRects(1, &Scissor);
    List->SetGraphicsRootSignature(Root.Get());
    List->SetGraphicsRoot32BitConstant(ColorParam, Color, 0);
    List->SetPipelineState(Pipeline);
    List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    List->IASetVertexBuffers(0, 1, &VertexView);
    List->DrawInstanced(6, 1, 0, 0);
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Transition.pResource = Target.Get();
    Barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    Barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    Barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    List->ResourceBarrier(1, &Barrier);
    D3D12_TEXTURE_COPY_LOCATION Dst{};
    Dst.pResource = Readback.Get();
    Dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    Dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, Size, Size, 1,
                                     ReadPitch};
    D3D12_TEXTURE_COPY_LOCATION Src{};
    Src.pResource = Target.Get();
    Src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
    Result = submit(List.Get());
    void *Mapped = nullptr;
    if (SUCCEEDED(Result))
      Result = check("Map target", Readback->Map(0, nullptr, &Mapped));
    if (FAILED(Result))
      return Result;
    unsigned Bad = 0;
    for (UINT Y = 0; Y < Size; ++Y)
      for (UINT X = 0; X < Size; ++X) {
        std::uint32_t Got;
        std::memcpy(&Got,
                    static_cast<const unsigned char *>(Mapped) + Y * ReadPitch +
                        X * 4,
                    4);
        std::uint32_t Want =
            X >= X0 && X < X1 && Y >= Y0 && Y < Y1 ? Color : Black;
        if (Got != Want && Bad++ < 8)
          std::fprintf(stderr, "%s: pixel (%u, %u) got 0x%08x want 0x%08x\n",
                       Name, X, Y, Got, Want);
      }
    Readback->Unmap(0, nullptr);
    return Bad ? E_FAIL : S_OK;
  }

  /// Dispatches \p Pipeline with \p Color and checks every written word.
  HRESULT dispatch(const char *Name, ID3D12PipelineState *Pipeline,
                   std::uint32_t Color) {
    ComPtr<ID3D12CommandAllocator> Allocator;
    ComPtr<ID3D12GraphicsCommandList> List;
    ComPtr<ID3D12Resource> Output, Readback;
    HRESULT Result = list(Allocator, List);
    if (SUCCEEDED(Result))
      Result = createBuffer(Device, D3D12_HEAP_TYPE_DEFAULT, Words * 4,
                            D3D12_RESOURCE_STATE_COMMON, Output,
                            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if (SUCCEEDED(Result))
      Result = createBuffer(Device, D3D12_HEAP_TYPE_READBACK, Words * 4,
                            D3D12_RESOURCE_STATE_COPY_DEST, Readback);
    if (FAILED(Result))
      return Result;
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Transition.pResource = Output.Get();
    Barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    Barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    Barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    List->ResourceBarrier(1, &Barrier);
    List->SetComputeRootSignature(Root.Get());
    List->SetComputeRoot32BitConstant(ColorParam, Color, 0);
    List->SetComputeRootUnorderedAccessView(OutputParam,
                                            Output->GetGPUVirtualAddress());
    List->SetPipelineState(Pipeline);
    List->Dispatch(1, 1, 1);
    Barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    Barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    List->ResourceBarrier(1, &Barrier);
    List->CopyBufferRegion(Readback.Get(), 0, Output.Get(), 0, Words * 4);
    Result = submit(List.Get());
    void *Mapped = nullptr;
    D3D12_RANGE Range{0, Words * 4};
    if (SUCCEEDED(Result))
      Result = check("Map output", Readback->Map(0, &Range, &Mapped));
    if (FAILED(Result))
      return Result;
    unsigned Bad = 0;
    for (UINT I = 0; I < Words; ++I) {
      std::uint32_t Got = static_cast<const std::uint32_t *>(Mapped)[I];
      std::uint32_t Want = I * 7 + Color;
      if (Got != Want && Bad++ < 8)
        std::fprintf(stderr, "%s: word %u got 0x%08x want 0x%08x\n", Name, I,
                     Got, Want);
    }
    Readback->Unmap(0, nullptr);
    return Bad ? E_FAIL : S_OK;
  }

  HRESULT submit(ID3D12GraphicsCommandList *List) {
    HRESULT Result = check("Close cache list", List->Close());
    if (FAILED(Result))
      return Result;
    ID3D12CommandList *Lists[] = {List};
    Queue->ExecuteCommandLists(1, Lists);
    return waitForQueue(Device, Queue);
  }

  HRESULT graphics(ComPtr<ID3D12PipelineState> &Out) {
    auto Desc = graphicsDesc();
    return check(
        "Create graphics pipeline",
        Device->CreateGraphicsPipelineState(&Desc, IID_PPV_ARGS(&Out)));
  }

  HRESULT compute(ComPtr<ID3D12PipelineState> &Out) {
    auto Desc = computeDesc();
    return check("Create compute pipeline",
                 Device->CreateComputePipelineState(&Desc, IID_PPV_ARGS(&Out)));
  }

  HRESULT fromBlob(const std::vector<unsigned char> &Blob, bool Compute,
                   ComPtr<ID3D12PipelineState> &Out) {
    if (Compute) {
      auto Desc = computeDesc();
      Desc.CachedPSO = {Blob.data(), Blob.size()};
      return Device->CreateComputePipelineState(&Desc, IID_PPV_ARGS(&Out));
    }
    auto Desc = graphicsDesc();
    Desc.CachedPSO = {Blob.data(), Blob.size()};
    return Device->CreateGraphicsPipelineState(&Desc, IID_PPV_ARGS(&Out));
  }
};

HRESULT cachedBlob(ID3D12PipelineState *Pipeline,
                   std::vector<unsigned char> &Out) {
  ComPtr<ID3DBlob> Blob;
  HRESULT Result = check("GetCachedBlob", Pipeline->GetCachedBlob(&Blob));
  if (FAILED(Result))
    return Result;
  auto *Bytes = static_cast<const unsigned char *>(Blob->GetBufferPointer());
  Out.assign(Bytes, Bytes + Blob->GetBufferSize());
  return Out.empty() ? check("Cached blob size", E_FAIL) : S_OK;
}

/// Finds \p Value in \p Blob, which must hold it exactly once.
size_t findOnce(const std::vector<unsigned char> &Blob, const void *Value,
                size_t Bytes) {
  size_t Found = SIZE_MAX;
  for (size_t I = 0; I + Bytes <= Blob.size(); ++I)
    if (std::memcmp(Blob.data() + I, Value, Bytes) == 0) {
      if (Found != SIZE_MAX)
        return SIZE_MAX;
      Found = I;
    }
  return Found;
}

/// The blob forgeries the runtime rejects before any driver call, with the
/// result it reports for each.
HRESULT rejectForgeries(
    const char *Name, const std::vector<unsigned char> &Blob,
    const std::function<HRESULT(const std::vector<unsigned char> &)> &Load) {
  struct Forgery {
    const char *What;
    std::vector<unsigned char> Bytes;
    HRESULT Want;
  };
  std::vector<Forgery> Cases;
  auto Flip = [&](const char *What, size_t Offset, HRESULT Want) {
    auto Bytes = Blob;
    Bytes[Offset] ^= 0x5a;
    Cases.push_back({What, std::move(Bytes), Want});
  };
  Flip("version GUID", 0, E_INVALIDARG);
  Flip("hashed payload", Blob.size() - 1, E_INVALIDARG);
  Cases.push_back({"4-byte truncation",
                   std::vector<unsigned char>(Blob.begin(), Blob.begin() + 4),
                   E_INVALIDARG});
  Cases.push_back({"1-byte truncation",
                   std::vector<unsigned char>(Blob.begin(), Blob.end() - 1),
                   E_INVALIDARG});
  // The adapter's PCI identity: WARP's vendor and device IDs.
  const UINT Ids[2] = {0x1414, 0x008c};
  size_t IdOffset = findOnce(Blob, Ids, sizeof(Ids));
  if (IdOffset == SIZE_MAX)
    return check("Locate adapter identity in blob", E_FAIL);
  Flip("adapter device ID", IdOffset + 4, D3D12_ERROR_ADAPTER_NOT_FOUND);
  HRESULT Result = S_OK;
  for (const auto &Case : Cases) {
    std::string What = std::string(Name) + " " + Case.What;
    if (FAILED(expect(What.c_str(), Load(Case.Bytes), Case.Want)))
      Result = E_FAIL;
  }
  return Result;
}

/// Runs \p Child in a second process on the blobs this process wrote.
HRESULT runChild(const wchar_t *ChildMode, const std::wstring &Prefix) {
  wchar_t Path[32768];
  DWORD Length = GetModuleFileNameW(nullptr, Path, ARRAYSIZE(Path));
  if (!Length || Length >= ARRAYSIZE(Path))
    return check("Locate cache child", E_FAIL);
  bool Reference =
      std::wcsstr(GetCommandLineW(), L"--reference-graphics-pipeline");
  std::wstring Command = L"\"" + std::wstring(Path, Length) + L"\" --" +
                         (Reference ? L"reference-" : L"") +
                         L"graphics-pipeline " + ChildMode + L" \"" + Prefix +
                         L"\"";
  STARTUPINFOW Startup{};
  Startup.cb = sizeof(Startup);
  PROCESS_INFORMATION Info{};
  std::fflush(stdout);
  std::fflush(stderr);
  if (!CreateProcessW(Path, Command.data(), nullptr, nullptr, FALSE, 0, nullptr,
                      nullptr, &Startup, &Info))
    return check("Launch cache child", HRESULT_FROM_WIN32(GetLastError()));
  CloseHandle(Info.hThread);
  DWORD Wait = WaitForSingleObject(Info.hProcess, 300000);
  DWORD Exit = 1;
  if (Wait != WAIT_OBJECT_0 || !GetExitCodeProcess(Info.hProcess, &Exit))
    Exit = 1;
  if (Wait == WAIT_TIMEOUT)
    TerminateProcess(Info.hProcess, 1);
  CloseHandle(Info.hProcess);
  if (Exit)
    std::fprintf(stderr, "Cache child %ls exited with 0x%08lx\n", ChildMode,
                 static_cast<unsigned long>(Exit));
  return Exit ? E_FAIL : S_OK;
}

// The owned and reference twins share a fixture prefix and may run
// concurrently, so each keeps its blobs in its own files.
std::wstring blobStem(const std::wstring &Prefix) {
  bool Reference =
      std::wcsstr(GetCommandLineW(), L"--reference-graphics-pipeline");
  return Prefix + (Reference ? L"-reference" : L"-owned");
}
std::wstring graphicsBlobPath(const std::wstring &Prefix) {
  return blobStem(Prefix) + L"-graphics.psocache";
}
std::wstring computeBlobPath(const std::wstring &Prefix) {
  return blobStem(Prefix) + L"-compute.psocache";
}
std::wstring libraryBlobPath(const std::wstring &Prefix) {
  return blobStem(Prefix) + L"-library.psolib";
}

HRESULT reportShaderCache(ID3D12Device *Device) {
  D3D12_FEATURE_DATA_SHADER_CACHE Cache{};
  HRESULT Result = check("CheckFeatureSupport SHADER_CACHE",
                         Device->CheckFeatureSupport(D3D12_FEATURE_SHADER_CACHE,
                                                     &Cache, sizeof(Cache)));
  if (FAILED(Result))
    return Result;
  std::printf("Shader cache support flags 0x%x\n", Cache.SupportFlags);
  // The runtime implements single-PSO blobs and libraries itself; neither an
  // automatic nor a driver-managed cache exists without driver support.
  const auto Required = D3D12_SHADER_CACHE_SUPPORT_SINGLE_PSO |
                        D3D12_SHADER_CACHE_SUPPORT_LIBRARY;
  const auto Absent = D3D12_SHADER_CACHE_SUPPORT_AUTOMATIC_INPROC_CACHE |
                      D3D12_SHADER_CACHE_SUPPORT_AUTOMATIC_DISK_CACHE |
                      D3D12_SHADER_CACHE_SUPPORT_DRIVER_MANAGED_CACHE;
  if ((Cache.SupportFlags & Required) != Required ||
      (Cache.SupportFlags & Absent))
    return check("Shader cache support flags", E_FAIL);
  return S_OK;
}

HRESULT exerciseCachedPSO(Context &Ctx) {
  HRESULT Result = pass("shader-cache-support", reportShaderCache(Ctx.Device));
  ComPtr<ID3D12PipelineState> Graphics, Compute;
  if (SUCCEEDED(Result))
    Result = Ctx.graphics(Graphics);
  if (SUCCEEDED(Result))
    Result = Ctx.compute(Compute);
  if (SUCCEEDED(Result))
    Result = pass("cached-pso-baseline",
                  SUCCEEDED(Ctx.draw("baseline draw", Graphics.Get(), Red)) &&
                          SUCCEEDED(Ctx.dispatch("baseline dispatch",
                                                 Compute.Get(), 0x100))
                      ? S_OK
                      : E_FAIL);
  std::vector<unsigned char> GraphicsBlob, ComputeBlob;
  if (SUCCEEDED(Result))
    Result = cachedBlob(Graphics.Get(), GraphicsBlob);
  if (SUCCEEDED(Result))
    Result = cachedBlob(Compute.Get(), ComputeBlob);
  if (FAILED(Result))
    return Result;
  std::printf("Cached blob sizes graphics=%zu compute=%zu\n",
              GraphicsBlob.size(), ComputeBlob.size());

  // A pipeline created from its own cached blob behaves as the original.
  {
    ComPtr<ID3D12PipelineState> G, C;
    HRESULT Step = check("Graphics from cached blob",
                         Ctx.fromBlob(GraphicsBlob, false, G));
    if (SUCCEEDED(Step))
      Step =
          check("Compute from cached blob", Ctx.fromBlob(ComputeBlob, true, C));
    if (SUCCEEDED(Step))
      Step = Ctx.draw("cached draw", G.Get(), Green);
    if (SUCCEEDED(Step))
      Step = Ctx.dispatch("cached dispatch", C.Get(), 0x200);
    // A pipeline created from a blob yields a blob that creates it again.
    std::vector<unsigned char> Again;
    if (SUCCEEDED(Step))
      Step = cachedBlob(G.Get(), Again);
    ComPtr<ID3D12PipelineState> G2;
    if (SUCCEEDED(Step))
      Step =
          check("Graphics from re-cached blob", Ctx.fromBlob(Again, false, G2));
    if (SUCCEEDED(Step))
      Step = Ctx.draw("re-cached draw", G2.Get(), Red);
    if (FAILED(pass("cached-pso-same-process", Step)))
      Result = E_FAIL;
  }

  // The blob must describe the same pipeline as the descriptor.
  {
    auto Desc = Ctx.graphicsDesc();
    Desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
    Desc.CachedPSO = {GraphicsBlob.data(), GraphicsBlob.size()};
    ComPtr<ID3D12PipelineState> Out;
    HRESULT Step = expect(
        "Mismatched graphics descriptor",
        Ctx.Device->CreateGraphicsPipelineState(&Desc, IID_PPV_ARGS(&Out)),
        E_INVALIDARG);
    auto CDesc = Ctx.computeDesc();
    CDesc.CachedPSO = {GraphicsBlob.data(), GraphicsBlob.size()};
    if (FAILED(expect(
            "Graphics blob for a compute pipeline",
            Ctx.Device->CreateComputePipelineState(&CDesc, IID_PPV_ARGS(&Out)),
            E_INVALIDARG)))
      Step = E_FAIL;
    if (FAILED(pass("cached-pso-mismatch", Step)))
      Result = E_FAIL;
  }

  // Forged and damaged blobs fail with the runtime's validation results.
  {
    HRESULT Step = rejectForgeries("Graphics", GraphicsBlob,
                                   [&](const std::vector<unsigned char> &B) {
                                     ComPtr<ID3D12PipelineState> Out;
                                     return Ctx.fromBlob(B, false, Out);
                                   });
    if (FAILED(rejectForgeries("Compute", ComputeBlob,
                               [&](const std::vector<unsigned char> &B) {
                                 ComPtr<ID3D12PipelineState> Out;
                                 return Ctx.fromBlob(B, true, Out);
                               })))
      Step = E_FAIL;
    if (FAILED(pass("cached-pso-forgeries", Step)))
      Result = E_FAIL;
  }

  // A second process and device recreate both pipelines from the blobs.
  {
    HRESULT Step = writeFile(graphicsBlobPath(Ctx.Prefix), GraphicsBlob.data(),
                             GraphicsBlob.size());
    if (SUCCEEDED(Step))
      Step = writeFile(computeBlobPath(Ctx.Prefix), ComputeBlob.data(),
                       ComputeBlob.size());
    if (SUCCEEDED(Step))
      Step = runChild(L"cached-pso-child", Ctx.Prefix);
    if (FAILED(pass("cached-pso-cross-process", Step)))
      Result = E_FAIL;
  }
  return Result;
}

HRESULT cachedPSOChild(Context &Ctx) {
  std::vector<unsigned char> GraphicsBlob, ComputeBlob;
  HRESULT Result = readFile(graphicsBlobPath(Ctx.Prefix), GraphicsBlob);
  if (SUCCEEDED(Result))
    Result = readFile(computeBlobPath(Ctx.Prefix), ComputeBlob);
  ComPtr<ID3D12PipelineState> G, C;
  if (SUCCEEDED(Result))
    Result = check("Child graphics from cached blob",
                   Ctx.fromBlob(GraphicsBlob, false, G));
  if (SUCCEEDED(Result))
    Result = check("Child compute from cached blob",
                   Ctx.fromBlob(ComputeBlob, true, C));
  if (SUCCEEDED(Result))
    Result = Ctx.draw("child cached draw", G.Get(), Green);
  if (SUCCEEDED(Result))
    Result = Ctx.dispatch("child cached dispatch", C.Get(), 0x300);
  return pass("cached-pso-child", Result);
}

HRESULT loadGraphics(Context &Ctx, ID3D12PipelineLibrary *Library,
                     const wchar_t *Name, ComPtr<ID3D12PipelineState> &Out) {
  auto Desc = Ctx.graphicsDesc();
  return Library->LoadGraphicsPipeline(Name, &Desc, IID_PPV_ARGS(&Out));
}

HRESULT loadCompute(Context &Ctx, ID3D12PipelineLibrary *Library,
                    const wchar_t *Name, ComPtr<ID3D12PipelineState> &Out) {
  auto Desc = Ctx.computeDesc();
  return Library->LoadComputePipeline(Name, &Desc, IID_PPV_ARGS(&Out));
}

/// A compute pipeline-state stream with only the root signature and CS.
struct alignas(void *) ComputeStream {
  D3D12_PIPELINE_STATE_SUBOBJECT_TYPE RootType =
      D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE;
  ID3D12RootSignature *Root;
  alignas(void *) D3D12_PIPELINE_STATE_SUBOBJECT_TYPE CSType =
      D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS;
  D3D12_SHADER_BYTECODE CS;

  explicit ComputeStream(const Context &Ctx)
      : Root(Ctx.Root.Get()), CS(Ctx.CS) {}
};

/// Creates the compute pipeline through ID3D12Device2::CreatePipelineState.
HRESULT createComputeStream(Context &Ctx, ComPtr<ID3D12PipelineState> &Out) {
  ComPtr<ID3D12Device2> Device2;
  HRESULT Result = check("Query ID3D12Device2",
                         Ctx.Device->QueryInterface(IID_PPV_ARGS(&Device2)));
  if (FAILED(Result))
    return Result;
  ComputeStream Desc(Ctx);
  D3D12_PIPELINE_STATE_STREAM_DESC StreamDesc{sizeof(Desc), &Desc};
  return check("Create compute stream pipeline",
               Device2->CreatePipelineState(&StreamDesc, IID_PPV_ARGS(&Out)));
}

/// Loads \p Name through ID3D12PipelineLibrary1::LoadPipeline.
HRESULT loadComputeStream(Context &Ctx, ID3D12PipelineLibrary *Library,
                          const wchar_t *Name,
                          ComPtr<ID3D12PipelineState> &Out) {
  ComPtr<ID3D12PipelineLibrary1> Library1;
  HRESULT Result = check("Query ID3D12PipelineLibrary1",
                         Library->QueryInterface(IID_PPV_ARGS(&Library1)));
  if (FAILED(Result))
    return Result;
  ComputeStream Desc(Ctx);
  D3D12_PIPELINE_STATE_STREAM_DESC StreamDesc{sizeof(Desc), &Desc};
  return Library1->LoadPipeline(Name, &StreamDesc, IID_PPV_ARGS(&Out));
}

HRESULT serialize(ID3D12PipelineLibrary *Library,
                  std::vector<unsigned char> &Out) {
  SIZE_T Bytes = Library->GetSerializedSize();
  if (!Bytes)
    return check("Library serialized size", E_FAIL);
  Out.assign(Bytes, 0);
  HRESULT Result =
      expect("Serialize into a short buffer",
             Library->Serialize(Out.data(), Bytes - 1), E_INVALIDARG);
  if (SUCCEEDED(Result))
    Result = check("Serialize library", Library->Serialize(Out.data(), Bytes));
  return Result;
}

/// Loads both stored pipelines from a library rebuilt from \p Blob and checks
/// every load and use.
HRESULT reloadLibrary(Context &Ctx, ID3D12Device1 *Device1,
                      const std::vector<unsigned char> &Blob,
                      std::uint32_t Color) {
  ComPtr<ID3D12PipelineLibrary> Library;
  HRESULT Result = check("Create library from blob",
                         Device1->CreatePipelineLibrary(
                             Blob.data(), Blob.size(), IID_PPV_ARGS(&Library)));
  ComPtr<ID3D12PipelineState> G, G2, C, S, S2, Missing;
  if (SUCCEEDED(Result))
    Result = check("Load graphics",
                   loadGraphics(Ctx, Library.Get(), L"graphics", G));
  if (SUCCEEDED(Result))
    Result =
        check("Load compute", loadCompute(Ctx, Library.Get(), L"compute", C));
  if (SUCCEEDED(Result))
    Result = check("Reload graphics",
                   loadGraphics(Ctx, Library.Get(), L"graphics", G2));
  if (SUCCEEDED(Result))
    Result = check("Load compute stream",
                   loadComputeStream(Ctx, Library.Get(), L"stream", S));
  if (SUCCEEDED(Result))
    Result = check("Reload compute stream",
                   loadComputeStream(Ctx, Library.Get(), L"stream", S2));
  if (FAILED(Result))
    return Result;
  // The runtime creates a loaded pipeline once and returns it on every load.
  if (!sameObject(G.Get(), G2.Get()) || !sameObject(S.Get(), S2.Get()))
    Result = check("Repeated loads share one pipeline", E_FAIL);
  if (FAILED(expect("Load an unknown name",
                    loadGraphics(Ctx, Library.Get(), L"missing", Missing),
                    E_INVALIDARG)))
    Result = E_FAIL;
  auto Mismatch = Ctx.graphicsDesc();
  Mismatch.RasterizerState.CullMode = D3D12_CULL_MODE_FRONT;
  if (FAILED(expect("Load with a mismatched descriptor",
                    Library->LoadGraphicsPipeline(L"graphics", &Mismatch,
                                                  IID_PPV_ARGS(&Missing)),
                    E_INVALIDARG)))
    Result = E_FAIL;
  if (FAILED(expect("Load a graphics name as compute",
                    loadCompute(Ctx, Library.Get(), L"graphics", Missing),
                    E_INVALIDARG)))
    Result = E_FAIL;
  // Loaded pipelines outlive the library.
  Library.Reset();
  if (SUCCEEDED(Result))
    Result = Ctx.draw("library draw", G.Get(), Color);
  if (SUCCEEDED(Result))
    Result = Ctx.dispatch("library dispatch", C.Get(), Color);
  if (SUCCEEDED(Result))
    Result = Ctx.dispatch("library stream dispatch", S.Get(), Color + 1);
  return Result;
}

HRESULT exercisePipelineLibrary(Context &Ctx) {
  ComPtr<ID3D12Device1> Device1;
  HRESULT Result = check("Query ID3D12Device1",
                         Ctx.Device->QueryInterface(IID_PPV_ARGS(&Device1)));
  ComPtr<ID3D12PipelineState> Graphics, Compute, Stream;
  if (SUCCEEDED(Result))
    Result = Ctx.graphics(Graphics);
  if (SUCCEEDED(Result))
    Result = Ctx.compute(Compute);
  if (SUCCEEDED(Result))
    Result = createComputeStream(Ctx, Stream);
  ComPtr<ID3D12PipelineLibrary> Library;
  if (SUCCEEDED(Result))
    Result = check(
        "Create empty library",
        Device1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&Library)));
  if (FAILED(Result))
    return Result;

  // Storing and loading in the library that holds the pipelines.
  {
    HRESULT Step = check("Store graphics",
                         Library->StorePipeline(L"graphics", Graphics.Get()));
    if (SUCCEEDED(Step))
      Step = check("Store compute",
                   Library->StorePipeline(L"compute", Compute.Get()));
    if (SUCCEEDED(Step))
      Step = check("Store compute stream",
                   Library->StorePipeline(L"stream", Stream.Get()));
    if (SUCCEEDED(Step))
      Step = expect("Store a duplicate name",
                    Library->StorePipeline(L"graphics", Compute.Get()),
                    E_INVALIDARG);
    ComPtr<ID3D12PipelineState> G, C;
    if (SUCCEEDED(Step))
      Step = check("Load stored graphics",
                   loadGraphics(Ctx, Library.Get(), L"graphics", G));
    if (SUCCEEDED(Step))
      Step = check("Load stored compute",
                   loadCompute(Ctx, Library.Get(), L"compute", C));
    if (SUCCEEDED(Step) && (!sameObject(G.Get(), Graphics.Get()) ||
                            !sameObject(C.Get(), Compute.Get())))
      Step = check("Stored loads return the stored pipelines", E_FAIL);
    if (FAILED(pass("library-store", Step)))
      Result = E_FAIL;
  }

  std::vector<unsigned char> Blob;
  if (SUCCEEDED(Result))
    Result = pass("library-serialize", serialize(Library.Get(), Blob));
  if (FAILED(Result))
    return Result;
  std::printf("Library blob size %zu\n", Blob.size());
  if (FAILED(pass("library-reload",
                  reloadLibrary(Ctx, Device1.Get(), Blob, Green))))
    Result = E_FAIL;

  // An empty library round-trips to an empty library.
  {
    ComPtr<ID3D12PipelineLibrary> Empty, Reloaded;
    std::vector<unsigned char> EmptyBlob;
    ComPtr<ID3D12PipelineState> Missing;
    HRESULT Step =
        check("Create second empty library",
              Device1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&Empty)));
    if (SUCCEEDED(Step))
      Step = serialize(Empty.Get(), EmptyBlob);
    if (SUCCEEDED(Step))
      Step = check("Reload empty library",
                   Device1->CreatePipelineLibrary(EmptyBlob.data(),
                                                  EmptyBlob.size(),
                                                  IID_PPV_ARGS(&Reloaded)));
    if (SUCCEEDED(Step))
      Step = expect("Load from an empty library",
                    loadGraphics(Ctx, Reloaded.Get(), L"graphics", Missing),
                    E_INVALIDARG);
    if (FAILED(pass("library-empty", Step)))
      Result = E_FAIL;
  }

  if (FAILED(pass("library-forgeries",
                  rejectForgeries("Library", Blob,
                                  [&](const std::vector<unsigned char> &B) {
                                    ComPtr<ID3D12PipelineLibrary> Out;
                                    return Device1->CreatePipelineLibrary(
                                        B.data(), B.size(), IID_PPV_ARGS(&Out));
                                  }))))
    Result = E_FAIL;

  {
    HRESULT Step =
        writeFile(libraryBlobPath(Ctx.Prefix), Blob.data(), Blob.size());
    if (SUCCEEDED(Step))
      Step = runChild(L"pipeline-library-child", Ctx.Prefix);
    if (FAILED(pass("library-cross-process", Step)))
      Result = E_FAIL;
  }
  return Result;
}

HRESULT pipelineLibraryChild(Context &Ctx) {
  ComPtr<ID3D12Device1> Device1;
  std::vector<unsigned char> Blob;
  HRESULT Result = check("Query ID3D12Device1",
                         Ctx.Device->QueryInterface(IID_PPV_ARGS(&Device1)));
  if (SUCCEEDED(Result))
    Result = readFile(libraryBlobPath(Ctx.Prefix), Blob);
  if (SUCCEEDED(Result))
    Result = reloadLibrary(Ctx, Device1.Get(), Blob, Red);
  return pass("pipeline-library-child", Result);
}
} // namespace

bool isGraphicsCacheMode(const wchar_t *Mode) {
  for (const wchar_t *Name : {L"cached-pso", L"pipeline-library",
                              L"cached-pso-child", L"pipeline-library-child"})
    if (std::wcscmp(Mode, Name) == 0)
      return true;
  return false;
}

HRESULT exerciseGraphicsCache(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                              const wchar_t *Mode, const wchar_t *Prefix) {
  Context Ctx;
  Ctx.Device = Device;
  Ctx.Queue = Queue;
  Ctx.Prefix = Prefix;
  HRESULT Result = Ctx.init();
  if (FAILED(Result))
    return Result;
  if (std::wcscmp(Mode, L"cached-pso") == 0)
    return exerciseCachedPSO(Ctx);
  if (std::wcscmp(Mode, L"cached-pso-child") == 0)
    return cachedPSOChild(Ctx);
  if (std::wcscmp(Mode, L"pipeline-library") == 0)
    return exercisePipelineLibrary(Ctx);
  return pipelineLibraryChild(Ctx);
}
