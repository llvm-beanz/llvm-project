//===- WarpGraphicsBarrierProbe.cpp - Enhanced barrier probes -------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Public-API checks of the enhanced barriers in group B of the W6 acceptance
// list, shared by the owned and stock WARP probes. Each case records
// ID3D12GraphicsCommandList7::Barrier groups between shader writes, copies,
// clears and reads, and compares the read-back data with the values its
// commands must leave behind, computed here.
//
//===----------------------------------------------------------------------===//

#include <windows.h>

#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;

bool isGraphicsBarrierMode(const wchar_t *Mode);
HRESULT exerciseGraphicsBarrier(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                                const wchar_t *Mode, const wchar_t *Prefix);

namespace {
HRESULT check(const char *What, HRESULT Result) {
  if (FAILED(Result))
    std::fprintf(stderr, "%s failed: 0x%08lx\n", What,
                 static_cast<unsigned long>(Result));
  return Result;
}

using List7 = ID3D12GraphicsCommandList7;
using Record = std::function<void(List7 *)>;
// The value a case expects at texel (X, Y) of subresource Sub.
using Pattern = std::function<std::uint32_t(UINT Sub, UINT X, UINT Y)>;

constexpr D3D12_BARRIER_SUBRESOURCE_RANGE AllSubresources{0xffffffffu, 0, 0,
                                                          0,           0, 0};
constexpr auto UAVFlag = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
constexpr auto RTFlag = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

D3D12_RESOURCE_DESC1
bufferDesc(UINT64 Bytes,
           D3D12_RESOURCE_FLAGS Flags = D3D12_RESOURCE_FLAG_NONE) {
  D3D12_RESOURCE_DESC1 Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Desc.Width = Bytes;
  Desc.Height = 1;
  Desc.DepthOrArraySize = 1;
  Desc.MipLevels = 1;
  Desc.SampleDesc.Count = 1;
  Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  Desc.Flags = Flags;
  return Desc;
}

D3D12_RESOURCE_DESC1
textureDesc(UINT W, UINT H, UINT16 Layers = 1, UINT16 Mips = 1,
            D3D12_RESOURCE_FLAGS Flags = D3D12_RESOURCE_FLAG_NONE,
            DXGI_FORMAT Format = DXGI_FORMAT_R32_UINT) {
  D3D12_RESOURCE_DESC1 Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  Desc.Width = W;
  Desc.Height = H;
  Desc.DepthOrArraySize = Layers;
  Desc.MipLevels = Mips;
  Desc.Format = Format;
  Desc.SampleDesc.Count = 1;
  Desc.Flags = Flags;
  return Desc;
}

D3D12_RESOURCE_DESC legacyDesc(const D3D12_RESOURCE_DESC1 &Desc) {
  D3D12_RESOURCE_DESC Legacy{};
  std::memcpy(&Legacy, &Desc, sizeof(Legacy));
  return Legacy;
}

D3D12_TEXTURE_BARRIER
texture(ID3D12Resource *Resource, D3D12_BARRIER_SYNC SyncBefore,
        D3D12_BARRIER_SYNC SyncAfter, D3D12_BARRIER_ACCESS AccessBefore,
        D3D12_BARRIER_ACCESS AccessAfter, D3D12_BARRIER_LAYOUT Before,
        D3D12_BARRIER_LAYOUT After,
        D3D12_BARRIER_SUBRESOURCE_RANGE Range = AllSubresources,
        D3D12_TEXTURE_BARRIER_FLAGS Flags = D3D12_TEXTURE_BARRIER_FLAG_NONE) {
  return {SyncBefore, SyncAfter, AccessBefore, AccessAfter, Before,
          After,      Resource,  Range,        Flags};
}

// Subresource Index alone, in the NumMipLevels-zero form.
D3D12_BARRIER_SUBRESOURCE_RANGE index(UINT Index) {
  return {Index, 0, 0, 0, 0, 0};
}

D3D12_BARRIER_SUBRESOURCE_RANGE range(UINT FirstMip, UINT Mips, UINT FirstSlice,
                                      UINT Slices) {
  return {FirstMip, Mips, FirstSlice, Slices, 0, 1};
}

void barrier(List7 *List, std::initializer_list<D3D12_TEXTURE_BARRIER> Group) {
  D3D12_BARRIER_GROUP G{D3D12_BARRIER_TYPE_TEXTURE, UINT32(Group.size())};
  G.pTextureBarriers = Group.begin();
  List->Barrier(1, &G);
}

void barrier(List7 *List, ID3D12Resource *Buffer, D3D12_BARRIER_SYNC SyncBefore,
             D3D12_BARRIER_SYNC SyncAfter, D3D12_BARRIER_ACCESS AccessBefore,
             D3D12_BARRIER_ACCESS AccessAfter) {
  D3D12_BUFFER_BARRIER B{SyncBefore, SyncAfter, AccessBefore, AccessAfter,
                         Buffer,     0,         UINT64_MAX};
  D3D12_BARRIER_GROUP G{D3D12_BARRIER_TYPE_BUFFER, 1};
  G.pBufferBarriers = &B;
  List->Barrier(1, &G);
}

void global(List7 *List, D3D12_BARRIER_SYNC SyncBefore,
            D3D12_BARRIER_SYNC SyncAfter, D3D12_BARRIER_ACCESS AccessBefore,
            D3D12_BARRIER_ACCESS AccessAfter) {
  D3D12_GLOBAL_BARRIER B{SyncBefore, SyncAfter, AccessBefore, AccessAfter};
  D3D12_BARRIER_GROUP G{D3D12_BARRIER_TYPE_GLOBAL, 1};
  G.pGlobalBarriers = &B;
  List->Barrier(1, &G);
}

void legacy(List7 *List, ID3D12Resource *Resource, D3D12_RESOURCE_STATES Before,
            D3D12_RESOURCE_STATES After) {
  D3D12_RESOURCE_BARRIER Barrier{};
  Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  Barrier.Transition = {Resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        Before, After};
  List->ResourceBarrier(1, &Barrier);
}

// The common barrier shapes. Sync and access NONE / NO_ACCESS before a
// barrier say no earlier command touched the resource.
constexpr auto SyncNone = D3D12_BARRIER_SYNC_NONE;
constexpr auto SyncCompute = D3D12_BARRIER_SYNC_COMPUTE_SHADING;
constexpr auto SyncCopy = D3D12_BARRIER_SYNC_COPY;
constexpr auto SyncSplit = D3D12_BARRIER_SYNC_SPLIT;
constexpr auto NoAccess = D3D12_BARRIER_ACCESS_NO_ACCESS;
constexpr auto UAVAccess = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
constexpr auto ReadAccess = D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
constexpr auto DestAccess = D3D12_BARRIER_ACCESS_COPY_DEST;
constexpr auto SourceAccess = D3D12_BARRIER_ACCESS_COPY_SOURCE;

struct Texture {
  ComPtr<ID3D12Resource> Resource;
  std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> Layouts;
  ComPtr<ID3D12Resource> Upload, Readback;
  ID3D12Resource *get() const { return Resource.Get(); }
};

struct Context {
  ID3D12Device *Device = nullptr;
  ComPtr<ID3D12Device10> Device10;
  ID3D12CommandQueue *Direct = nullptr;
  ComPtr<ID3D12CommandQueue> Compute, Copy;
  std::wstring Prefix;
  std::deque<std::vector<unsigned char>> Blobs;
  ComPtr<ID3D12RootSignature> Root;
  ComPtr<ID3D12PipelineState> Fill, Read, Step;
  ComPtr<ID3D12DescriptorHeap> Views, Targets, Depths;
  ComPtr<ID3D12Resource> Scratch;
  UINT ViewSize = 0, NextView = 0;
  // Lists and allocators of submitted, not yet waited-for work.
  std::vector<ComPtr<ID3D12CommandAllocator>> PendingAllocators;
  std::vector<ComPtr<List7>> PendingLists;

  HRESULT shader(const wchar_t *Entry, ComPtr<ID3D12PipelineState> &Out) {
    std::wstring Path = Prefix + L"-" + Entry + L".dxil";
    FILE *Input = nullptr;
    if (_wfopen_s(&Input, Path.c_str(), L"rb") || !Input) {
      std::fprintf(stderr, "Open %ls failed\n", Path.c_str());
      return E_FAIL;
    }
    std::vector<unsigned char> Bytes;
    unsigned char Buffer[4096];
    size_t Count;
    while ((Count = std::fread(Buffer, 1, sizeof(Buffer), Input)) != 0)
      Bytes.insert(Bytes.end(), Buffer, Buffer + Count);
    std::fclose(Input);
    Blobs.push_back(std::move(Bytes));
    D3D12_COMPUTE_PIPELINE_STATE_DESC Desc{};
    Desc.pRootSignature = Root.Get();
    Desc.CS = {Blobs.back().data(), Blobs.back().size()};
    return check("CreateComputePipelineState",
                 Device->CreateComputePipelineState(&Desc, IID_PPV_ARGS(&Out)));
  }

  HRESULT init() {
    HRESULT Result = check("Query ID3D12Device10",
                           Device->QueryInterface(IID_PPV_ARGS(&Device10)));
    D3D12_FEATURE_DATA_D3D12_OPTIONS12 O12{};
    if (SUCCEEDED(Result))
      Result = check("OPTIONS12",
                     Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12,
                                                 &O12, sizeof(O12)));
    if (SUCCEEDED(Result) && !O12.EnhancedBarriersSupported)
      Result = check("EnhancedBarriersSupported", E_NOTIMPL);
    D3D12_COMMAND_QUEUE_DESC ComputeDesc{D3D12_COMMAND_LIST_TYPE_COMPUTE};
    D3D12_COMMAND_QUEUE_DESC CopyDesc{D3D12_COMMAND_LIST_TYPE_COPY};
    if (SUCCEEDED(Result))
      Result = check(
          "CreateCommandQueue compute",
          Device->CreateCommandQueue(&ComputeDesc, IID_PPV_ARGS(&Compute)));
    if (SUCCEEDED(Result))
      Result =
          check("CreateCommandQueue copy",
                Device->CreateCommandQueue(&CopyDesc, IID_PPV_ARGS(&Copy)));
    D3D12_DESCRIPTOR_RANGE Ranges[2] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 0, 1}};
    D3D12_ROOT_PARAMETER Params[3]{};
    Params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    Params[0].Constants = {0, 0, 4};
    Params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    Params[1].Descriptor = {0, 0};
    Params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    Params[2].DescriptorTable = {2, Ranges};
    D3D12_ROOT_SIGNATURE_DESC RootDesc{3, Params};
    ComPtr<ID3DBlob> Blob, Error;
    if (SUCCEEDED(Result))
      Result =
          check("Serialize barrier root",
                D3D12SerializeRootSignature(
                    &RootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &Blob, &Error));
    if (SUCCEEDED(Result))
      Result = check("CreateRootSignature",
                     Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                                 Blob->GetBufferSize(),
                                                 IID_PPV_ARGS(&Root)));
    if (SUCCEEDED(Result))
      Result = shader(L"FillCS", Fill);
    if (SUCCEEDED(Result))
      Result = shader(L"ReadCS", Read);
    if (SUCCEEDED(Result))
      Result = shader(L"StepCS", Step);
    D3D12_DESCRIPTOR_HEAP_DESC HeapDescs[3] = {
        {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 256,
         D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE},
        {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 16},
        {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 4}};
    ComPtr<ID3D12DescriptorHeap> *Heaps[3] = {&Views, &Targets, &Depths};
    for (int I = 0; I < 3 && SUCCEEDED(Result); ++I)
      Result = check(
          "CreateDescriptorHeap",
          Device->CreateDescriptorHeap(
              &HeapDescs[I], IID_PPV_ARGS(Heaps[I]->ReleaseAndGetAddressOf())));
    if (SUCCEEDED(Result))
      Result = committed(bufferDesc(4096, UAVFlag),
                         D3D12_BARRIER_LAYOUT_UNDEFINED, Scratch);
    ViewSize = Device->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return Result;
  }

  HRESULT committed(const D3D12_RESOURCE_DESC1 &Desc,
                    D3D12_BARRIER_LAYOUT Layout, ComPtr<ID3D12Resource> &Out,
                    D3D12_HEAP_TYPE Type = D3D12_HEAP_TYPE_DEFAULT) {
    D3D12_HEAP_PROPERTIES Properties{Type};
    return check("CreateCommittedResource3",
                 Device10->CreateCommittedResource3(
                     &Properties, D3D12_HEAP_FLAG_NONE, &Desc, Layout, nullptr,
                     nullptr, 0, nullptr, IID_PPV_ARGS(&Out)));
  }

  HRESULT legacyCommitted(const D3D12_RESOURCE_DESC1 &Desc,
                          D3D12_RESOURCE_STATES State,
                          ComPtr<ID3D12Resource> &Out,
                          D3D12_HEAP_TYPE Type = D3D12_HEAP_TYPE_DEFAULT) {
    D3D12_HEAP_PROPERTIES Properties{Type};
    D3D12_RESOURCE_DESC Legacy = legacyDesc(Desc);
    return check("CreateCommittedResource",
                 Device->CreateCommittedResource(
                     &Properties, D3D12_HEAP_FLAG_NONE, &Legacy, State, nullptr,
                     IID_PPV_ARGS(&Out)));
  }

  // Upload and readback buffers covering every subresource of T, with the
  // upload staged from P.
  HRESULT stage(Texture &T, const Pattern &P) {
    D3D12_RESOURCE_DESC Desc = T.Resource->GetDesc();
    UINT Count = Desc.MipLevels * Desc.DepthOrArraySize;
    T.Layouts.resize(Count);
    UINT64 Total = 0;
    Device->GetCopyableFootprints(&Desc, 0, Count, 0, T.Layouts.data(), nullptr,
                                  nullptr, &Total);
    HRESULT Result =
        legacyCommitted(bufferDesc(Total), D3D12_RESOURCE_STATE_GENERIC_READ,
                        T.Upload, D3D12_HEAP_TYPE_UPLOAD);
    if (SUCCEEDED(Result))
      Result =
          legacyCommitted(bufferDesc(Total), D3D12_RESOURCE_STATE_COPY_DEST,
                          T.Readback, D3D12_HEAP_TYPE_READBACK);
    unsigned char *Mapped = nullptr;
    if (SUCCEEDED(Result))
      Result =
          check("Map upload",
                T.Upload->Map(0, nullptr, reinterpret_cast<void **>(&Mapped)));
    if (FAILED(Result))
      return Result;
    for (UINT Sub = 0; Sub < Count; ++Sub) {
      const auto &L = T.Layouts[Sub];
      for (UINT Y = 0; Y < L.Footprint.Height; ++Y)
        for (UINT X = 0; X < L.Footprint.Width; ++X) {
          std::uint32_t Value = P(Sub, X, Y);
          std::memcpy(Mapped + L.Offset + UINT64(Y) * L.Footprint.RowPitch +
                          X * 4,
                      &Value, 4);
        }
    }
    T.Upload->Unmap(0, nullptr);
    return S_OK;
  }

  void copyIn(List7 *List, Texture &T, UINT Sub) {
    D3D12_TEXTURE_COPY_LOCATION Dst{T.get(),
                                    D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    Dst.SubresourceIndex = Sub;
    D3D12_TEXTURE_COPY_LOCATION Src{T.Upload.Get(),
                                    D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    Src.PlacedFootprint = T.Layouts[Sub];
    List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
  }

  void copyOut(List7 *List, Texture &T, UINT Sub) {
    D3D12_TEXTURE_COPY_LOCATION Dst{T.Readback.Get(),
                                    D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    Dst.PlacedFootprint = T.Layouts[Sub];
    D3D12_TEXTURE_COPY_LOCATION Src{T.get(),
                                    D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    Src.SubresourceIndex = Sub;
    List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
  }

  // Compares subresource Sub of T's readback with P.
  HRESULT verify(const char *Case, Texture &T, UINT Sub, const Pattern &P) {
    unsigned char *Mapped = nullptr;
    HRESULT Result =
        check("Map readback",
              T.Readback->Map(0, nullptr, reinterpret_cast<void **>(&Mapped)));
    if (FAILED(Result))
      return Result;
    const auto &L = T.Layouts[Sub];
    for (UINT Y = 0; Y < L.Footprint.Height && SUCCEEDED(Result); ++Y)
      for (UINT X = 0; X < L.Footprint.Width; ++X) {
        std::uint32_t Got;
        std::memcpy(
            &Got, Mapped + L.Offset + UINT64(Y) * L.Footprint.RowPitch + X * 4,
            4);
        std::uint32_t Want = P(Sub, X, Y);
        if (Got != Want) {
          std::fprintf(stderr,
                       "%s: subresource %u texel (%u, %u) is 0x%08x, want "
                       "0x%08x\n",
                       Case, Sub, X, Y, Got, Want);
          Result = E_FAIL;
          break;
        }
      }
    D3D12_RANGE None{0, 0};
    T.Readback->Unmap(0, &None);
    return Result;
  }

  HRESULT upload(const std::vector<std::uint32_t> &Values,
                 ComPtr<ID3D12Resource> &Out) {
    HRESULT Result = legacyCommitted(bufferDesc(Values.size() * 4),
                                     D3D12_RESOURCE_STATE_GENERIC_READ, Out,
                                     D3D12_HEAP_TYPE_UPLOAD);
    void *Mapped = nullptr;
    if (SUCCEEDED(Result))
      Result = check("Map upload", Out->Map(0, nullptr, &Mapped));
    if (FAILED(Result))
      return Result;
    std::memcpy(Mapped, Values.data(), Values.size() * 4);
    Out->Unmap(0, nullptr);
    return S_OK;
  }

  HRESULT readback(UINT Count, ComPtr<ID3D12Resource> &Out) {
    return legacyCommitted(bufferDesc(UINT64(Count) * 4),
                           D3D12_RESOURCE_STATE_COPY_DEST, Out,
                           D3D12_HEAP_TYPE_READBACK);
  }

  HRESULT verify(const char *Case, ID3D12Resource *Readback, UINT Count,
                 const std::function<std::uint32_t(UINT)> &Want) {
    std::uint32_t *Mapped = nullptr;
    HRESULT Result =
        check("Map readback",
              Readback->Map(0, nullptr, reinterpret_cast<void **>(&Mapped)));
    if (FAILED(Result))
      return Result;
    for (UINT I = 0; I < Count; ++I)
      if (Mapped[I] != Want(I)) {
        std::fprintf(stderr, "%s: element %u is 0x%08x, want 0x%08x\n", Case, I,
                     Mapped[I], Want(I));
        Result = E_FAIL;
        break;
      }
    D3D12_RANGE None{0, 0};
    Readback->Unmap(0, &None);
    return Result;
  }

  HRESULT wait(ID3D12CommandQueue *Queue) {
    ComPtr<ID3D12Fence> Fence;
    HRESULT Result =
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Fence));
    if (SUCCEEDED(Result))
      Result = Queue->Signal(Fence.Get(), 1);
    HANDLE Event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!Event)
      return check("CreateEvent", HRESULT_FROM_WIN32(GetLastError()));
    if (SUCCEEDED(Result))
      Result = Fence->SetEventOnCompletion(1, Event);
    if (SUCCEEDED(Result) && WaitForSingleObject(Event, 60000) != WAIT_OBJECT_0)
      Result = E_FAIL;
    CloseHandle(Event);
    if (SUCCEEDED(Result))
      Result = Device->GetDeviceRemovedReason();
    PendingLists.clear();
    PendingAllocators.clear();
    return check("Wait for barrier queue", Result);
  }

  // Records each of Lists into its own command list and submits them in
  // one ExecuteCommandLists call, without waiting.
  HRESULT submit(ID3D12CommandQueue *Queue,
                 std::initializer_list<Record> Lists) {
    D3D12_COMMAND_LIST_TYPE Type = Queue->GetDesc().Type;
    std::vector<ID3D12CommandList *> Submitted;
    for (const Record &R : Lists) {
      ComPtr<ID3D12CommandAllocator> Allocator;
      ComPtr<List7> List;
      HRESULT Result =
          Device->CreateCommandAllocator(Type, IID_PPV_ARGS(&Allocator));
      if (SUCCEEDED(Result))
        Result = Device->CreateCommandList(0, Type, Allocator.Get(), nullptr,
                                           IID_PPV_ARGS(&List));
      if (FAILED(Result))
        return check("Create barrier command list", Result);
      if (Type != D3D12_COMMAND_LIST_TYPE_COPY) {
        ID3D12DescriptorHeap *Heaps[] = {Views.Get()};
        List->SetDescriptorHeaps(1, Heaps);
        List->SetComputeRootSignature(Root.Get());
      }
      R(List.Get());
      Result = List->Close();
      if (FAILED(Result))
        return check("Close barrier command list", Result);
      Submitted.push_back(List.Get());
      PendingAllocators.push_back(Allocator);
      PendingLists.push_back(List);
    }
    Queue->ExecuteCommandLists(UINT(Submitted.size()), Submitted.data());
    return S_OK;
  }

  HRESULT run(ID3D12CommandQueue *Queue, std::initializer_list<Record> Lists) {
    HRESULT Result = submit(Queue, Lists);
    return SUCCEEDED(Result) ? wait(Queue) : Result;
  }

  // A table of an SRV of mip Mip of Src at t0 and a UAV of mip Mip of Dst at
  // u1; a null resource leaves a null view.
  D3D12_GPU_DESCRIPTOR_HANDLE table(ID3D12Resource *Src, ID3D12Resource *Dst,
                                    UINT Mip) {
    UINT Slot = NextView;
    NextView = (NextView + 2) % 256;
    auto CPU = Views->GetCPUDescriptorHandleForHeapStart();
    CPU.ptr += SIZE_T(Slot) * ViewSize;
    D3D12_SHADER_RESOURCE_VIEW_DESC SRV{};
    SRV.Format = DXGI_FORMAT_R32_UINT;
    SRV.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    SRV.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    SRV.Texture2DArray = {
        Mip, 1, 0, Src ? UINT(Src->GetDesc().DepthOrArraySize) : 1u, 0, 0.0f};
    Device->CreateShaderResourceView(Src, &SRV, CPU);
    CPU.ptr += ViewSize;
    D3D12_UNORDERED_ACCESS_VIEW_DESC UAV{};
    UAV.Format = DXGI_FORMAT_R32_UINT;
    UAV.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
    UAV.Texture2DArray = {Mip, 0,
                          Dst ? UINT(Dst->GetDesc().DepthOrArraySize) : 1u, 0};
    Device->CreateUnorderedAccessView(Dst, nullptr, &UAV, CPU);
    auto GPU = Views->GetGPUDescriptorHandleForHeapStart();
    GPU.ptr += UINT64(Slot) * ViewSize;
    return GPU;
  }

  void bind(List7 *List, ID3D12PipelineState *Pipeline,
            D3D12_GPU_DESCRIPTOR_HANDLE Table, ID3D12Resource *Out,
            std::initializer_list<UINT> Constants) {
    List->SetPipelineState(Pipeline);
    List->SetComputeRoot32BitConstants(0, UINT(Constants.size()),
                                       Constants.begin(), 0);
    List->SetComputeRootUnorderedAccessView(
        1, (Out ? Out : Scratch.Get())->GetGPUVirtualAddress());
    List->SetComputeRootDescriptorTable(2, Table);
  }

  // Seed + y * Width + x into slice Slice of mip Mip of Tex.
  void fill(List7 *List, ID3D12Resource *Tex, UINT Mip, UINT Slice, UINT Seed) {
    D3D12_RESOURCE_DESC Desc = Tex->GetDesc();
    UINT W = UINT(Desc.Width) >> Mip, H = Desc.Height >> Mip;
    bind(List, Fill.Get(), table(nullptr, Tex, Mip), nullptr, {Seed, Slice});
    List->Dispatch((W + 7) / 8, (H + 7) / 8, 1);
  }

  // Slice Slice of mip Mip of Tex into Out from element Offset.
  void read(List7 *List, ID3D12Resource *Tex, UINT Mip, UINT Slice,
            ID3D12Resource *Out, UINT Offset = 0) {
    D3D12_RESOURCE_DESC Desc = Tex->GetDesc();
    UINT W = UINT(Desc.Width) >> Mip, H = Desc.Height >> Mip;
    bind(List, Read.Get(), table(Tex, nullptr, Mip), Out, {0, Slice, Offset});
    List->Dispatch((W + 7) / 8, (H + 7) / 8, 1);
  }

  void step(List7 *List, ID3D12Resource *Out, UINT Seed, UINT Count) {
    bind(List, Step.Get(), table(nullptr, nullptr, 0), Out,
         {Seed, 0, 0, Count});
    List->Dispatch((Count + 63) / 64, 1, 1);
  }

  D3D12_CPU_DESCRIPTOR_HANDLE target(ID3D12Resource *Tex, UINT Mip, UINT Slot) {
    auto CPU = Targets->GetCPUDescriptorHandleForHeapStart();
    CPU.ptr += SIZE_T(Slot) * Device->GetDescriptorHandleIncrementSize(
                                  D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_RENDER_TARGET_VIEW_DESC Desc{};
    Desc.Format = Tex->GetDesc().Format;
    Desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    Desc.Texture2D.MipSlice = Mip;
    Device->CreateRenderTargetView(Tex, &Desc, CPU);
    return CPU;
  }
};

std::uint32_t texel(UINT Seed, UINT X, UINT Y, UINT W) {
  return Seed + Y * W + X;
}

// RGBA8 UNORM bytes of (0.2, 0.4, 0.6, 1.0) and (1.0, 0.6, 0.2, 0.4).
constexpr float ClearA[4] = {0.2f, 0.4f, 0.6f, 1.0f};
constexpr std::uint32_t PackedA = 51u | 102u << 8 | 153u << 16 | 255u << 24;
constexpr float ClearB[4] = {1.0f, 0.6f, 0.2f, 0.4f};
constexpr std::uint32_t PackedB = 255u | 153u << 8 | 51u << 16 | 102u << 24;

HRESULT pass(const char *Case, HRESULT Result, Context &Ctx) {
  if (SUCCEEDED(Result))
    Result = check("Device health", Ctx.Device->GetDeviceRemovedReason());
  if (FAILED(Result))
    return check(Case, Result);
  std::printf("Graphics %s PASS\n", Case);
  return S_OK;
}

//===----------------------------------------------------------------------===//
// enhanced-barriers: W6 row B2, the barrier groups themselves.
//===----------------------------------------------------------------------===//

// An 8x8, two-mip, three-slice array texture: every subresource written by
// FillCS, the first two slices overwritten by copies after a mip-and-slice
// range barrier, mip 0 of slice 2 rewritten after a UAV-to-UAV barrier, and
// each subresource reached through range, index and all-subresource forms.
// A last pass rewrites slice 0 and reads it back through an SRV.
HRESULT barrierRanges(Context &Ctx) {
  Texture T;
  HRESULT Result =
      Ctx.committed(textureDesc(8, 8, 3, 2, UAVFlag),
                    D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS, T.Resource);
  // Subresource S is mip S % 2 of slice S / 2.
  auto Filled = [](UINT Sub, UINT X, UINT Y) {
    return texel(1000 + 100 * (Sub % 2) + 10 * (Sub / 2), X, Y, 8 >> (Sub % 2));
  };
  auto Copied = [](UINT Sub, UINT X, UINT Y) {
    return texel(9000 + 64 * Sub, X, Y, 8 >> (Sub % 2));
  };
  auto Final = [&](UINT Sub, UINT X, UINT Y) {
    if (Sub < 4)
      return Copied(Sub, X, Y);
    return Sub == 4 ? texel(5000, X, Y, 8) : Filled(Sub, X, Y);
  };
  ComPtr<ID3D12Resource> Out, Back;
  if (SUCCEEDED(Result))
    Result = Ctx.stage(T, Copied);
  if (SUCCEEDED(Result))
    Result = Ctx.committed(bufferDesc(256, UAVFlag),
                           D3D12_BARRIER_LAYOUT_UNDEFINED, Out);
  if (SUCCEEDED(Result))
    Result = Ctx.readback(64, Back);
  if (SUCCEEDED(Result))
    Result = Ctx.run(
        Ctx.Direct, {[&](List7 *L) {
          for (UINT Slice = 0; Slice < 3; ++Slice)
            for (UINT Mip = 0; Mip < 2; ++Mip)
              Ctx.fill(L, T.get(), Mip, Slice, 1000 + 100 * Mip + 10 * Slice);
          barrier(L,
                  {texture(T.get(), SyncCompute, SyncCopy, UAVAccess,
                           DestAccess, D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS,
                           D3D12_BARRIER_LAYOUT_COPY_DEST, range(0, 2, 0, 2))});
          for (UINT Sub = 0; Sub < 4; ++Sub)
            Ctx.copyIn(L, T, Sub);
          barrier(L, {texture(T.get(), SyncCompute, SyncCompute, UAVAccess,
                              UAVAccess, D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS,
                              D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS,
                              range(0, 1, 2, 1))});
          Ctx.fill(L, T.get(), 0, 2, 5000);
          barrier(L,
                  {texture(T.get(), SyncCopy, SyncCopy, DestAccess,
                           SourceAccess, D3D12_BARRIER_LAYOUT_COPY_DEST,
                           D3D12_BARRIER_LAYOUT_COPY_SOURCE, range(0, 2, 0, 2)),
                   texture(T.get(), SyncCompute, SyncCopy, UAVAccess,
                           SourceAccess, D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS,
                           D3D12_BARRIER_LAYOUT_COPY_SOURCE, index(4)),
                   texture(T.get(), SyncCompute, SyncCopy, UAVAccess,
                           SourceAccess, D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS,
                           D3D12_BARRIER_LAYOUT_COPY_SOURCE, index(5))});
          for (UINT Sub = 0; Sub < 6; ++Sub)
            Ctx.copyOut(L, T, Sub);
          barrier(L, {texture(T.get(), SyncCopy, SyncCompute, SourceAccess,
                              UAVAccess, D3D12_BARRIER_LAYOUT_COPY_SOURCE,
                              D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS)});
          Ctx.fill(L, T.get(), 0, 0, 7000);
          barrier(L, {texture(T.get(), SyncCompute, SyncCompute, UAVAccess,
                              ReadAccess, D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS,
                              D3D12_BARRIER_LAYOUT_SHADER_RESOURCE)});
          Ctx.read(L, T.get(), 0, 0, Out.Get());
          barrier(L, Out.Get(), SyncCompute, SyncCopy, UAVAccess, SourceAccess);
          L->CopyBufferRegion(Back.Get(), 0, Out.Get(), 0, 256);
        }});
  for (UINT Sub = 0; Sub < 6 && SUCCEEDED(Result); ++Sub)
    Result = Ctx.verify("barrier-ranges", T, Sub, Final);
  if (SUCCEEDED(Result))
    Result = Ctx.verify("barrier-ranges srv", Back.Get(), 64,
                        [](UINT I) { return 7000 + I; });
  return pass("barrier-ranges", Result, Ctx);
}

// A buffer stepped three times through buffer, global and legacy UAV
// barriers: v = i, then v = v * 3 + seed + i for seeds 1, 2 and 3.
HRESULT barrierBuffers(Context &Ctx, ID3D12CommandQueue *Queue,
                       const char *Case) {
  constexpr UINT Count = 100;
  std::vector<std::uint32_t> Initial(Count);
  for (UINT I = 0; I < Count; ++I)
    Initial[I] = I;
  ComPtr<ID3D12Resource> Up, Chain, Back;
  HRESULT Result = Ctx.upload(Initial, Up);
  if (SUCCEEDED(Result))
    Result = Ctx.committed(bufferDesc(Count * 4, UAVFlag),
                           D3D12_BARRIER_LAYOUT_UNDEFINED, Chain);
  if (SUCCEEDED(Result))
    Result = Ctx.readback(Count, Back);
  if (SUCCEEDED(Result))
    Result = Ctx.run(
        Queue, {[&](List7 *L) {
          L->CopyBufferRegion(Chain.Get(), 0, Up.Get(), 0, Count * 4);
          barrier(L, Chain.Get(), SyncCopy, SyncCompute, DestAccess, UAVAccess);
          Ctx.step(L, Chain.Get(), 1, Count);
          global(L, SyncCompute, SyncCompute, UAVAccess, UAVAccess);
          Ctx.step(L, Chain.Get(), 2, Count);
          D3D12_RESOURCE_BARRIER UAV{D3D12_RESOURCE_BARRIER_TYPE_UAV};
          UAV.UAV.pResource = Chain.Get();
          L->ResourceBarrier(1, &UAV);
          Ctx.step(L, Chain.Get(), 3, Count);
          barrier(L, Chain.Get(), SyncCompute, SyncCopy, UAVAccess,
                  SourceAccess);
          L->CopyBufferRegion(Back.Get(), 0, Chain.Get(), 0, Count * 4);
        }});
  if (SUCCEEDED(Result))
    Result = Ctx.verify(Case, Back.Get(), Count, [](UINT I) {
      std::uint32_t V = I;
      for (UINT Seed = 1; Seed <= 3; ++Seed)
        V = V * 3 + Seed + I;
      return V;
    });
  return pass(Case, Result, Ctx);
}

// Mip 1 of a render target discarded from UNDEFINED and mip 0 moved from
// COMMON, each cleared to its own color.
HRESULT barrierDiscard(Context &Ctx) {
  Texture T;
  HRESULT Result =
      Ctx.committed(textureDesc(8, 8, 1, 2, RTFlag, DXGI_FORMAT_R8G8B8A8_UNORM),
                    D3D12_BARRIER_LAYOUT_COMMON, T.Resource);
  if (SUCCEEDED(Result))
    Result = Ctx.stage(T, [](UINT, UINT, UINT) { return 0u; });
  if (SUCCEEDED(Result))
    Result = Ctx.run(
        Ctx.Direct, {[&](List7 *L) {
          auto RT = D3D12_BARRIER_SYNC_RENDER_TARGET;
          auto RTAccess = D3D12_BARRIER_ACCESS_RENDER_TARGET;
          barrier(
              L, {texture(T.get(), SyncNone, RT, NoAccess, RTAccess,
                          D3D12_BARRIER_LAYOUT_UNDEFINED,
                          D3D12_BARRIER_LAYOUT_RENDER_TARGET, range(1, 1, 0, 1),
                          D3D12_TEXTURE_BARRIER_FLAG_DISCARD),
                  texture(T.get(), SyncNone, RT, NoAccess, RTAccess,
                          D3D12_BARRIER_LAYOUT_COMMON,
                          D3D12_BARRIER_LAYOUT_RENDER_TARGET, index(0))});
          L->ClearRenderTargetView(Ctx.target(T.get(), 0, 0), ClearA, 0,
                                   nullptr);
          L->ClearRenderTargetView(Ctx.target(T.get(), 1, 1), ClearB, 0,
                                   nullptr);
          barrier(L, {texture(T.get(), RT, SyncCopy, RTAccess, SourceAccess,
                              D3D12_BARRIER_LAYOUT_RENDER_TARGET,
                              D3D12_BARRIER_LAYOUT_COPY_SOURCE)});
          Ctx.copyOut(L, T, 0);
          Ctx.copyOut(L, T, 1);
        }});
  for (UINT Sub = 0; Sub < 2 && SUCCEEDED(Result); ++Sub)
    Result = Ctx.verify("barrier-discard", T, Sub, [](UINT S, UINT, UINT) {
      return S ? PackedB : PackedA;
    });
  return pass("barrier-discard", Result, Ctx);
}

// A legacy-created texture moved by legacy barriers to COMMON, read through
// enhanced barriers in the next submission, and copied out after legacy
// barriers again.
HRESULT barrierLegacyMix(Context &Ctx) {
  Texture T;
  HRESULT Result = Ctx.legacyCommitted(
      textureDesc(8, 8), D3D12_RESOURCE_STATE_COPY_DEST, T.Resource);
  auto P = [](UINT, UINT X, UINT Y) { return texel(300, X, Y, 8); };
  ComPtr<ID3D12Resource> Out, Back;
  if (SUCCEEDED(Result))
    Result = Ctx.stage(T, P);
  if (SUCCEEDED(Result))
    Result = Ctx.committed(bufferDesc(256, UAVFlag),
                           D3D12_BARRIER_LAYOUT_UNDEFINED, Out);
  if (SUCCEEDED(Result))
    Result = Ctx.readback(64, Back);
  if (SUCCEEDED(Result))
    Result = Ctx.run(Ctx.Direct, {[&](List7 *L) {
                       Ctx.copyIn(L, T, 0);
                       legacy(L, T.get(), D3D12_RESOURCE_STATE_COPY_DEST,
                              D3D12_RESOURCE_STATE_COMMON);
                     }});
  if (SUCCEEDED(Result))
    Result = Ctx.run(
        Ctx.Direct, {[&](List7 *L) {
          barrier(L, {texture(T.get(), SyncNone, SyncCompute, NoAccess,
                              ReadAccess, D3D12_BARRIER_LAYOUT_COMMON,
                              D3D12_BARRIER_LAYOUT_SHADER_RESOURCE)});
          Ctx.read(L, T.get(), 0, 0, Out.Get());
          barrier(L, Out.Get(), SyncCompute, SyncCopy, UAVAccess, SourceAccess);
          L->CopyBufferRegion(Back.Get(), 0, Out.Get(), 0, 256);
          barrier(L, {texture(T.get(), SyncCompute, SyncNone, ReadAccess,
                              NoAccess, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE,
                              D3D12_BARRIER_LAYOUT_COMMON)});
        }});
  if (SUCCEEDED(Result))
    Result = Ctx.run(Ctx.Direct, {[&](List7 *L) {
                       legacy(L, T.get(), D3D12_RESOURCE_STATE_COMMON,
                              D3D12_RESOURCE_STATE_COPY_SOURCE);
                       Ctx.copyOut(L, T, 0);
                       legacy(L, T.get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                              D3D12_RESOURCE_STATE_COMMON);
                     }});
  if (SUCCEEDED(Result))
    Result = Ctx.verify("barrier-legacy-mix", T, 0, P);
  if (SUCCEEDED(Result))
    Result = Ctx.verify("barrier-legacy-mix srv", Back.Get(), 64,
                        [](UINT I) { return 300 + I; });
  return pass("barrier-legacy-mix", Result, Ctx);
}

HRESULT exerciseBarriers(Context &Ctx) {
  HRESULT Result = barrierRanges(Ctx);
  if (SUCCEEDED(Result))
    Result = barrierBuffers(Ctx, Ctx.Direct, "barrier-buffers");
  if (SUCCEEDED(Result))
    Result = barrierDiscard(Ctx);
  if (SUCCEEDED(Result))
    Result = barrierLegacyMix(Ctx);
  return Result;
}

//===----------------------------------------------------------------------===//
// enhanced-layouts: W6 row B3, resources created in a layout.
//===----------------------------------------------------------------------===//

// Copies P into the only subresource of T, which starts in layout From, and
// back out through a COPY_DEST-to-COPY_SOURCE barrier.
HRESULT roundTrip(Context &Ctx, const char *Case, Texture &T,
                  D3D12_BARRIER_LAYOUT From, const Pattern &P) {
  HRESULT Result = Ctx.stage(T, P);
  if (SUCCEEDED(Result))
    Result = Ctx.run(
        Ctx.Direct, {[&](List7 *L) {
          if (From != D3D12_BARRIER_LAYOUT_COPY_DEST)
            barrier(L,
                    {texture(T.get(), SyncNone, SyncCopy, NoAccess, DestAccess,
                             From, D3D12_BARRIER_LAYOUT_COPY_DEST)});
          Ctx.copyIn(L, T, 0);
          barrier(L, {texture(T.get(), SyncCopy, SyncCopy, DestAccess,
                              SourceAccess, D3D12_BARRIER_LAYOUT_COPY_DEST,
                              D3D12_BARRIER_LAYOUT_COPY_SOURCE)});
          Ctx.copyOut(L, T, 0);
        }});
  if (SUCCEEDED(Result))
    Result = Ctx.verify(Case, T, 0, P);
  return pass(Case, Result, Ctx);
}

HRESULT layoutInitial(Context &Ctx) {
  struct {
    const char *Case;
    D3D12_BARRIER_LAYOUT Layout;
  } Layouts[] = {
      {"layout-common", D3D12_BARRIER_LAYOUT_COMMON},
      {"layout-copy-dest", D3D12_BARRIER_LAYOUT_COPY_DEST},
      {"layout-copy-source", D3D12_BARRIER_LAYOUT_COPY_SOURCE},
      {"layout-shader-resource", D3D12_BARRIER_LAYOUT_SHADER_RESOURCE},
      {"layout-generic-read", D3D12_BARRIER_LAYOUT_GENERIC_READ},
      {"layout-unordered-access", D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS},
      {"layout-render-target", D3D12_BARRIER_LAYOUT_RENDER_TARGET},
      {"layout-direct-queue-common", D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COMMON},
      {"layout-direct-queue-generic-read",
       D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_GENERIC_READ},
  };
  HRESULT Result = S_OK;
  UINT Seed = 100;
  for (const auto &Entry : Layouts) {
    Texture T;
    Result = Ctx.committed(textureDesc(4, 4, 1, 1, UAVFlag | RTFlag),
                           Entry.Layout, T.Resource);
    if (SUCCEEDED(Result))
      Result = roundTrip(
          Ctx, Entry.Case, T, Entry.Layout,
          [Seed](UINT, UINT X, UINT Y) { return texel(Seed, X, Y, 4); });
    if (FAILED(Result))
      return Result;
    Seed += 100;
  }
  return Result;
}

// A COMMON texture copied into in one submission, copied out in the next and
// read by a shader in a third, with no barrier.
HRESULT layoutCommonLists(Context &Ctx, ID3D12CommandQueue *Queue,
                          D3D12_BARRIER_LAYOUT Layout, const char *Case) {
  Texture T;
  HRESULT Result = Ctx.committed(textureDesc(8, 8), Layout, T.Resource);
  auto P = [](UINT, UINT X, UINT Y) { return texel(1200, X, Y, 8); };
  ComPtr<ID3D12Resource> Out, Back;
  if (SUCCEEDED(Result))
    Result = Ctx.stage(T, P);
  if (SUCCEEDED(Result))
    Result = Ctx.committed(bufferDesc(256, UAVFlag),
                           D3D12_BARRIER_LAYOUT_UNDEFINED, Out);
  if (SUCCEEDED(Result))
    Result = Ctx.readback(64, Back);
  if (SUCCEEDED(Result))
    Result = Ctx.run(Queue, {[&](List7 *L) { Ctx.copyIn(L, T, 0); }});
  if (SUCCEEDED(Result))
    Result = Ctx.run(Queue, {[&](List7 *L) { Ctx.copyOut(L, T, 0); }});
  if (SUCCEEDED(Result))
    Result = Ctx.run(Queue, {[&](List7 *L) {
                       Ctx.read(L, T.get(), 0, 0, Out.Get());
                       barrier(L, Out.Get(), SyncCompute, SyncCopy, UAVAccess,
                               SourceAccess);
                       L->CopyBufferRegion(Back.Get(), 0, Out.Get(), 0, 256);
                     }});
  if (SUCCEEDED(Result))
    Result = Ctx.verify(Case, T, 0, P);
  if (SUCCEEDED(Result))
    Result = Ctx.verify(Case, Back.Get(), 64, [](UINT I) { return 1200 + I; });
  return pass(Case, Result, Ctx);
}

// Resources used in their initial layout before any barrier: a UAV written,
// a render target and a depth buffer cleared.
HRESULT layoutDirectUse(Context &Ctx) {
  Texture UAV, RT, Depth;
  HRESULT Result =
      Ctx.committed(textureDesc(8, 8, 1, 1, UAVFlag),
                    D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS, UAV.Resource);
  if (SUCCEEDED(Result))
    Result = Ctx.committed(
        textureDesc(4, 4, 1, 1, RTFlag, DXGI_FORMAT_R8G8B8A8_UNORM),
        D3D12_BARRIER_LAYOUT_RENDER_TARGET, RT.Resource);
  if (SUCCEEDED(Result))
    Result = Ctx.committed(
        textureDesc(4, 4, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                    DXGI_FORMAT_D32_FLOAT),
        D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE, Depth.Resource);
  auto Zero = [](UINT, UINT, UINT) { return 0u; };
  for (Texture *T : {&UAV, &RT, &Depth})
    if (SUCCEEDED(Result))
      Result = Ctx.stage(*T, Zero);
  D3D12_CPU_DESCRIPTOR_HANDLE DSV{};
  if (SUCCEEDED(Result)) {
    DSV = Ctx.Depths->GetCPUDescriptorHandleForHeapStart();
    Ctx.Device->CreateDepthStencilView(Depth.get(), nullptr, DSV);
  }
  if (SUCCEEDED(Result))
    Result = Ctx.run(
        Ctx.Direct, {[&](List7 *L) {
          Ctx.fill(L, UAV.get(), 0, 0, 2000);
          L->ClearRenderTargetView(Ctx.target(RT.get(), 0, 2), ClearA, 0,
                                   nullptr);
          L->ClearDepthStencilView(DSV, D3D12_CLEAR_FLAG_DEPTH, 0.5f, 0, 0,
                                   nullptr);
          barrier(
              L,
              {texture(UAV.get(), SyncCompute, SyncCopy, UAVAccess,
                       SourceAccess, D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS,
                       D3D12_BARRIER_LAYOUT_COPY_SOURCE),
               texture(RT.get(), D3D12_BARRIER_SYNC_RENDER_TARGET, SyncCopy,
                       D3D12_BARRIER_ACCESS_RENDER_TARGET, SourceAccess,
                       D3D12_BARRIER_LAYOUT_RENDER_TARGET,
                       D3D12_BARRIER_LAYOUT_COPY_SOURCE),
               texture(Depth.get(), D3D12_BARRIER_SYNC_DEPTH_STENCIL, SyncCopy,
                       D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE, SourceAccess,
                       D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE,
                       D3D12_BARRIER_LAYOUT_COPY_SOURCE)});
          Ctx.copyOut(L, UAV, 0);
          Ctx.copyOut(L, RT, 0);
          Ctx.copyOut(L, Depth, 0);
        }});
  if (SUCCEEDED(Result))
    Result =
        Ctx.verify("layout-direct-use uav", UAV, 0,
                   [](UINT, UINT X, UINT Y) { return texel(2000, X, Y, 8); });
  if (SUCCEEDED(Result))
    Result = Ctx.verify("layout-direct-use rt", RT, 0,
                        [](UINT, UINT, UINT) { return PackedA; });
  if (SUCCEEDED(Result))
    Result = Ctx.verify("layout-direct-use depth", Depth, 0,
                        [](UINT, UINT, UINT) { return 0x3f000000u; });
  return pass("layout-direct-use", Result, Ctx);
}

HRESULT layoutPlacedReserved(Context &Ctx) {
  ComPtr<ID3D12Heap> Heap;
  D3D12_HEAP_DESC HeapDesc{};
  HeapDesc.SizeInBytes = 2 * 65536;
  HeapDesc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
  HeapDesc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
  HRESULT Result = check(
      "CreateHeap", Ctx.Device->CreateHeap(&HeapDesc, IID_PPV_ARGS(&Heap)));
  Texture Placed, Reserved;
  auto PlacedDesc = textureDesc(8, 8);
  if (SUCCEEDED(Result))
    Result =
        check("CreatePlacedResource2",
              Ctx.Device10->CreatePlacedResource2(
                  Heap.Get(), 0, &PlacedDesc, D3D12_BARRIER_LAYOUT_COPY_DEST,
                  nullptr, 0, nullptr, IID_PPV_ARGS(&Placed.Resource)));
  if (SUCCEEDED(Result))
    Result =
        roundTrip(Ctx, "layout-placed", Placed, D3D12_BARRIER_LAYOUT_COPY_DEST,
                  [](UINT, UINT X, UINT Y) { return texel(1500, X, Y, 8); });
  // 128x128 R32 is exactly one standard 64 KiB tile.
  auto ReservedDesc = legacyDesc(textureDesc(128, 128));
  ReservedDesc.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
  if (SUCCEEDED(Result))
    Result = check("CreateReservedResource2",
                   Ctx.Device10->CreateReservedResource2(
                       &ReservedDesc, D3D12_BARRIER_LAYOUT_COMMON, nullptr,
                       nullptr, 0, nullptr, IID_PPV_ARGS(&Reserved.Resource)));
  if (SUCCEEDED(Result)) {
    D3D12_TILED_RESOURCE_COORDINATE Coord{0, 0, 0, 0};
    D3D12_TILE_REGION_SIZE Size{1, FALSE, 0, 0, 0};
    D3D12_TILE_RANGE_FLAGS Flags = D3D12_TILE_RANGE_FLAG_NONE;
    UINT Offset = 1, Count = 1;
    Ctx.Direct->UpdateTileMappings(Reserved.get(), 1, &Coord, &Size, Heap.Get(),
                                   1, &Flags, &Offset, &Count,
                                   D3D12_TILE_MAPPING_FLAG_NONE);
    Result =
        roundTrip(Ctx, "layout-reserved", Reserved, D3D12_BARRIER_LAYOUT_COMMON,
                  [](UINT, UINT X, UINT Y) { return texel(1600, X, Y, 128); });
  }
  return Result;
}

// A buffer, whose layout is UNDEFINED, copied through a buffer barrier.
HRESULT layoutBuffer(Context &Ctx) {
  constexpr UINT Count = 64;
  std::vector<std::uint32_t> Values(Count);
  for (UINT I = 0; I < Count; ++I)
    Values[I] = 0xb0000000u + I;
  ComPtr<ID3D12Resource> Up, Buffer, Back;
  HRESULT Result = Ctx.upload(Values, Up);
  if (SUCCEEDED(Result))
    Result = Ctx.committed(bufferDesc(Count * 4),
                           D3D12_BARRIER_LAYOUT_UNDEFINED, Buffer);
  if (SUCCEEDED(Result))
    Result = Ctx.readback(Count, Back);
  if (SUCCEEDED(Result))
    Result = Ctx.run(
        Ctx.Direct, {[&](List7 *L) {
          L->CopyBufferRegion(Buffer.Get(), 0, Up.Get(), 0, Count * 4);
          barrier(L, Buffer.Get(), SyncCopy, SyncCopy, DestAccess,
                  SourceAccess);
          L->CopyBufferRegion(Back.Get(), 0, Buffer.Get(), 0, Count * 4);
        }});
  if (SUCCEEDED(Result))
    Result = Ctx.verify("layout-buffer", Back.Get(), Count,
                        [&](UINT I) { return Values[I]; });
  return pass("layout-buffer", Result, Ctx);
}

// Layout-created resources under legacy barriers, and a legacy-created one
// under enhanced barriers.
HRESULT layoutLegacy(Context &Ctx) {
  Texture Enhanced, Legacy;
  HRESULT Result = Ctx.committed(textureDesc(8, 8), D3D12_BARRIER_LAYOUT_COMMON,
                                 Enhanced.Resource);
  auto P = [](UINT, UINT X, UINT Y) { return texel(1700, X, Y, 8); };
  if (SUCCEEDED(Result))
    Result = Ctx.stage(Enhanced, P);
  if (SUCCEEDED(Result))
    Result =
        Ctx.run(Ctx.Direct, {[&](List7 *L) {
                  legacy(L, Enhanced.get(), D3D12_RESOURCE_STATE_COMMON,
                         D3D12_RESOURCE_STATE_COPY_DEST);
                  Ctx.copyIn(L, Enhanced, 0);
                  legacy(L, Enhanced.get(), D3D12_RESOURCE_STATE_COPY_DEST,
                         D3D12_RESOURCE_STATE_COPY_SOURCE);
                  Ctx.copyOut(L, Enhanced, 0);
                  legacy(L, Enhanced.get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                         D3D12_RESOURCE_STATE_COMMON);
                }});
  if (SUCCEEDED(Result))
    Result = Ctx.verify("layout-legacy-barriers", Enhanced, 0, P);
  Result = pass("layout-legacy-barriers", Result, Ctx);
  if (SUCCEEDED(Result))
    Result = Ctx.legacyCommitted(textureDesc(8, 8, 1, 1, UAVFlag),
                                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                 Legacy.Resource);
  if (SUCCEEDED(Result))
    Result = Ctx.stage(Legacy, P);
  if (SUCCEEDED(Result))
    Result =
        Ctx.run(Ctx.Direct, {[&](List7 *L) {
                  Ctx.fill(L, Legacy.get(), 0, 0, 1800);
                  barrier(L, {texture(Legacy.get(), SyncCompute, SyncCopy,
                                      UAVAccess, SourceAccess,
                                      D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS,
                                      D3D12_BARRIER_LAYOUT_COPY_SOURCE)});
                  Ctx.copyOut(L, Legacy, 0);
                }});
  if (SUCCEEDED(Result))
    Result =
        Ctx.verify("layout-legacy-created", Legacy, 0,
                   [](UINT, UINT X, UINT Y) { return texel(1800, X, Y, 8); });
  return pass("layout-legacy-created", Result, Ctx);
}

HRESULT exerciseLayouts(Context &Ctx) {
  HRESULT Result = layoutInitial(Ctx);
  if (SUCCEEDED(Result))
    Result = layoutCommonLists(Ctx, Ctx.Direct, D3D12_BARRIER_LAYOUT_COMMON,
                               "layout-common-lists");
  if (SUCCEEDED(Result))
    Result = layoutDirectUse(Ctx);
  if (SUCCEEDED(Result))
    Result = layoutPlacedReserved(Ctx);
  if (SUCCEEDED(Result))
    Result = layoutBuffer(Ctx);
  if (SUCCEEDED(Result))
    Result = layoutLegacy(Ctx);
  return Result;
}

//===----------------------------------------------------------------------===//
// enhanced-queues: W6 row B5, compute and copy queues, queue-specific
// layouts and split barriers.
//===----------------------------------------------------------------------===//

HRESULT queueCompute(Context &Ctx) {
  Texture T;
  HRESULT Result = Ctx.committed(
      textureDesc(8, 8, 1, 1, UAVFlag),
      D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS, T.Resource);
  if (SUCCEEDED(Result))
    Result = Ctx.stage(T, [](UINT, UINT, UINT) { return 0u; });
  if (SUCCEEDED(Result))
    Result = Ctx.run(
        Ctx.Compute.Get(), {[&](List7 *L) {
          Ctx.fill(L, T.get(), 0, 0, 3000);
          barrier(
              L,
              {texture(T.get(), SyncCompute, SyncCopy, UAVAccess, SourceAccess,
                       D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS,
                       D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COPY_SOURCE)});
          Ctx.copyOut(L, T, 0);
          barrier(L,
                  {texture(T.get(), SyncCopy, SyncNone, SourceAccess, NoAccess,
                           D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COPY_SOURCE,
                           D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COMMON)});
        }});
  if (SUCCEEDED(Result))
    Result = Ctx.verify("queue-compute", T, 0, [](UINT, UINT X, UINT Y) {
      return texel(3000, X, Y, 8);
    });
  Result = pass("queue-compute", Result, Ctx);
  if (SUCCEEDED(Result))
    Result = barrierBuffers(Ctx, Ctx.Compute.Get(), "queue-compute-buffers");
  if (SUCCEEDED(Result))
    Result = layoutCommonLists(Ctx, Ctx.Compute.Get(),
                               D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COMMON,
                               "queue-compute-common");
  return Result;
}

// Copy-queue barriers: global and buffer barriers between copies.
HRESULT queueCopy(Context &Ctx) {
  Texture T;
  HRESULT Result =
      Ctx.committed(textureDesc(8, 8), D3D12_BARRIER_LAYOUT_COMMON, T.Resource);
  auto P = [](UINT, UINT X, UINT Y) { return texel(3100, X, Y, 8); };
  constexpr UINT Count = 64;
  std::vector<std::uint32_t> Values(Count);
  for (UINT I = 0; I < Count; ++I)
    Values[I] = 0xc0000000u + I * 7;
  ComPtr<ID3D12Resource> Up, A, B, Back;
  if (SUCCEEDED(Result))
    Result = Ctx.stage(T, P);
  if (SUCCEEDED(Result))
    Result = Ctx.upload(Values, Up);
  if (SUCCEEDED(Result))
    Result =
        Ctx.committed(bufferDesc(Count * 4), D3D12_BARRIER_LAYOUT_UNDEFINED, A);
  if (SUCCEEDED(Result))
    Result =
        Ctx.committed(bufferDesc(Count * 4), D3D12_BARRIER_LAYOUT_UNDEFINED, B);
  if (SUCCEEDED(Result))
    Result = Ctx.readback(Count, Back);
  if (SUCCEEDED(Result))
    Result = Ctx.run(
        Ctx.Copy.Get(), {[&](List7 *L) {
          Ctx.copyIn(L, T, 0);
          global(L, SyncCopy, SyncCopy, DestAccess, SourceAccess);
          Ctx.copyOut(L, T, 0);
          L->CopyBufferRegion(A.Get(), 0, Up.Get(), 0, Count * 4);
          barrier(L, A.Get(), SyncCopy, SyncCopy, DestAccess, SourceAccess);
          L->CopyBufferRegion(B.Get(), 0, A.Get(), 0, Count * 4);
          barrier(L, B.Get(), SyncCopy, SyncCopy, DestAccess, SourceAccess);
          L->CopyBufferRegion(Back.Get(), 0, B.Get(), 0, Count * 4);
        }});
  if (SUCCEEDED(Result))
    Result = Ctx.verify("queue-copy", T, 0, P);
  if (SUCCEEDED(Result))
    Result = Ctx.verify("queue-copy buffers", Back.Get(), Count,
                        [&](UINT I) { return Values[I]; });
  return pass("queue-copy", Result, Ctx);
}

// Split barriers: a UAV-to-copy-source transition begun after a write and
// ended before a copy, with other work between, in one list or across two
// lists of one submission.
HRESULT queueSplit(Context &Ctx, bool AcrossLists, const char *Case) {
  Texture T, Other;
  HRESULT Result =
      Ctx.committed(textureDesc(8, 8, 1, 1, UAVFlag),
                    D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS, T.Resource);
  if (SUCCEEDED(Result))
    Result =
        Ctx.committed(textureDesc(8, 8, 1, 1, UAVFlag),
                      D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS, Other.Resource);
  auto Zero = [](UINT, UINT, UINT) { return 0u; };
  if (SUCCEEDED(Result))
    Result = Ctx.stage(T, Zero);
  if (SUCCEEDED(Result))
    Result = Ctx.stage(Other, Zero);
  auto Begin = [&](List7 *L) {
    Ctx.fill(L, T.get(), 0, 0, 4000);
    barrier(L, {texture(T.get(), SyncCompute, SyncSplit, UAVAccess,
                        SourceAccess, D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS,
                        D3D12_BARRIER_LAYOUT_COPY_SOURCE)});
    Ctx.fill(L, Other.get(), 0, 0, 4500);
  };
  auto End = [&](List7 *L) {
    barrier(L, {texture(T.get(), SyncSplit, SyncCopy, UAVAccess, SourceAccess,
                        D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS,
                        D3D12_BARRIER_LAYOUT_COPY_SOURCE),
                texture(Other.get(), SyncCompute, SyncCopy, UAVAccess,
                        SourceAccess, D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS,
                        D3D12_BARRIER_LAYOUT_COPY_SOURCE)});
    Ctx.copyOut(L, T, 0);
    Ctx.copyOut(L, Other, 0);
  };
  if (SUCCEEDED(Result))
    Result = AcrossLists ? Ctx.run(Ctx.Direct, {Begin, End})
                         : Ctx.run(Ctx.Direct, {[&](List7 *L) {
                                     Begin(L);
                                     End(L);
                                   }});
  if (SUCCEEDED(Result))
    Result = Ctx.verify(
        Case, T, 0, [](UINT, UINT X, UINT Y) { return texel(4000, X, Y, 8); });
  if (SUCCEEDED(Result))
    Result = Ctx.verify(Case, Other, 0, [](UINT, UINT X, UINT Y) {
      return texel(4500, X, Y, 8);
    });
  return pass(Case, Result, Ctx);
}

// A texture written on the direct queue, handed off in the shared COMMON
// layout, and read on the compute queue after a fence. The runtime refuses to
// close a list targeting DIRECT_QUEUE_GENERIC_READ_COMPUTE_QUEUE_ACCESSIBLE
// (E_INVALIDARG on both twins), so COMMON is the portable handoff.
HRESULT queueCross(Context &Ctx) {
  Texture T;
  HRESULT Result = Ctx.committed(
      textureDesc(8, 8, 1, 1, UAVFlag),
      D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS, T.Resource);
  ComPtr<ID3D12Resource> Out, Back;
  ComPtr<ID3D12Fence> Fence;
  if (SUCCEEDED(Result))
    Result = Ctx.committed(bufferDesc(256, UAVFlag),
                           D3D12_BARRIER_LAYOUT_UNDEFINED, Out);
  if (SUCCEEDED(Result))
    Result = Ctx.readback(64, Back);
  if (SUCCEEDED(Result))
    Result =
        check("CreateFence", Ctx.Device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                                     IID_PPV_ARGS(&Fence)));
  if (SUCCEEDED(Result))
    Result = Ctx.submit(
        Ctx.Direct, {[&](List7 *L) {
          Ctx.fill(L, T.get(), 0, 0, 5500);
          barrier(L,
                  {texture(T.get(), SyncCompute, SyncNone, UAVAccess, NoAccess,
                           D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS,
                           D3D12_BARRIER_LAYOUT_COMMON)});
        }});
  if (SUCCEEDED(Result))
    Result = check("Signal", Ctx.Direct->Signal(Fence.Get(), 1));
  if (SUCCEEDED(Result))
    Result = check("Wait", Ctx.Compute->Wait(Fence.Get(), 1));
  if (SUCCEEDED(Result))
    Result = Ctx.submit(Ctx.Compute.Get(), {[&](List7 *L) {
                          Ctx.read(L, T.get(), 0, 0, Out.Get());
                          barrier(L, Out.Get(), SyncCompute, SyncCopy,
                                  UAVAccess, SourceAccess);
                          L->CopyBufferRegion(Back.Get(), 0, Out.Get(), 0, 256);
                        }});
  if (SUCCEEDED(Result))
    Result = Ctx.wait(Ctx.Compute.Get());
  if (SUCCEEDED(Result))
    Result = Ctx.wait(Ctx.Direct);
  if (SUCCEEDED(Result))
    Result = Ctx.verify("queue-cross", Back.Get(), 64,
                        [](UINT I) { return 5500 + I; });
  return pass("queue-cross", Result, Ctx);
}

// The direct-queue copy and shader-resource layouts.
HRESULT queueDirectLayouts(Context &Ctx) {
  Texture T;
  HRESULT Result =
      Ctx.committed(textureDesc(8, 8),
                    D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COPY_DEST, T.Resource);
  auto P = [](UINT, UINT X, UINT Y) { return texel(6000, X, Y, 8); };
  ComPtr<ID3D12Resource> Out, Back;
  if (SUCCEEDED(Result))
    Result = Ctx.stage(T, P);
  if (SUCCEEDED(Result))
    Result = Ctx.committed(bufferDesc(256, UAVFlag),
                           D3D12_BARRIER_LAYOUT_UNDEFINED, Out);
  if (SUCCEEDED(Result))
    Result = Ctx.readback(64, Back);
  if (SUCCEEDED(Result))
    Result = Ctx.run(
        Ctx.Direct, {[&](List7 *L) {
          Ctx.copyIn(L, T, 0);
          barrier(L, {texture(
                         T.get(), SyncCopy, SyncCompute, DestAccess, ReadAccess,
                         D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COPY_DEST,
                         D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_SHADER_RESOURCE)});
          Ctx.read(L, T.get(), 0, 0, Out.Get());
          barrier(L, {texture(T.get(), SyncCompute, SyncCopy, ReadAccess,
                              SourceAccess,
                              D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_SHADER_RESOURCE,
                              D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COPY_SOURCE)});
          Ctx.copyOut(L, T, 0);
          barrier(L, Out.Get(), SyncCompute, SyncCopy, UAVAccess, SourceAccess);
          L->CopyBufferRegion(Back.Get(), 0, Out.Get(), 0, 256);
        }});
  if (SUCCEEDED(Result))
    Result = Ctx.verify("queue-direct-layouts", T, 0, P);
  if (SUCCEEDED(Result))
    Result = Ctx.verify("queue-direct-layouts srv", Back.Get(), 64,
                        [](UINT I) { return 6000 + I; });
  return pass("queue-direct-layouts", Result, Ctx);
}

HRESULT exerciseQueues(Context &Ctx) {
  HRESULT Result = queueCompute(Ctx);
  if (SUCCEEDED(Result))
    Result = queueCopy(Ctx);
  if (SUCCEEDED(Result))
    Result = queueSplit(Ctx, false, "queue-split");
  if (SUCCEEDED(Result))
    Result = queueSplit(Ctx, true, "queue-split-lists");
  if (SUCCEEDED(Result))
    Result = queueCross(Ctx);
  if (SUCCEEDED(Result))
    Result = queueDirectLayouts(Ctx);
  return Result;
}

struct ModeEntry {
  const wchar_t *Name;
  HRESULT (*Run)(Context &);
};
constexpr ModeEntry Modes[] = {
    {L"enhanced-barriers", exerciseBarriers},
    {L"enhanced-layouts", exerciseLayouts},
    {L"enhanced-queues", exerciseQueues},
};
} // namespace

bool isGraphicsBarrierMode(const wchar_t *Mode) {
  for (const ModeEntry &M : Modes)
    if (std::wcscmp(Mode, M.Name) == 0)
      return true;
  return false;
}

// --[reference-]graphics-pipeline MODE PREFIX, where PREFIX-<Entry>.dxil
// holds each GraphicsEnhancedBarriers.hlsl entry.
HRESULT exerciseGraphicsBarrier(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                                const wchar_t *Mode, const wchar_t *Prefix) {
  Context Ctx;
  Ctx.Device = Device;
  Ctx.Direct = Queue;
  Ctx.Prefix = Prefix;
  HRESULT Result = Ctx.init();
  if (FAILED(Result))
    return Result;
  for (const ModeEntry &M : Modes)
    if (std::wcscmp(Mode, M.Name) == 0)
      return M.Run(Ctx);
  return E_INVALIDARG;
}
