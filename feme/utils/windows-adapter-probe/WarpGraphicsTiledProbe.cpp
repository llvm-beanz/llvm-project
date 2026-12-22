//===- WarpGraphicsTiledProbe.cpp - Tiled resource probes -----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Public-API checks of the tiled resources in group D of the W4 acceptance
// list, shared by the owned and stock WARP probes. Each mode writes a report
// of capabilities, tilings, allocation sizes, mapping results and stored byte
// layouts, and compares it with the report measured from stock WARP.
// Layout reports hash every byte of the heap that backs a texture.
//
//===----------------------------------------------------------------------===//

#include <windows.h>

#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;

bool isGraphicsTiledMode(const wchar_t *Mode);
HRESULT exerciseGraphicsTiled(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                              const wchar_t *Mode, const wchar_t *Prefix);

namespace {
constexpr UINT64 Tile = 65536;

HRESULT check(const char *What, HRESULT Result) {
  if (FAILED(Result))
    std::fprintf(stderr, "%s failed: 0x%08lx\n", What,
                 static_cast<unsigned long>(Result));
  return Result;
}

std::uint64_t fnv(const unsigned char *Data, size_t Size,
                  std::uint64_t Hash = 1469598103934665603ull) {
  for (size_t I = 0; I < Size; ++I)
    Hash = (Hash ^ Data[I]) * 1099511628211ull;
  return Hash;
}

D3D12_RESOURCE_DESC bufferDesc(UINT64 Bytes) {
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Desc.Width = Bytes;
  Desc.Height = 1;
  Desc.DepthOrArraySize = 1;
  Desc.MipLevels = 1;
  Desc.SampleDesc.Count = 1;
  Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  return Desc;
}

D3D12_RESOURCE_DESC
textureDesc(D3D12_RESOURCE_DIMENSION Dimension, DXGI_FORMAT Format, UINT64 W,
            UINT H, UINT16 D, UINT16 Mips, D3D12_TEXTURE_LAYOUT Layout,
            UINT Samples = 1,
            D3D12_RESOURCE_FLAGS Flags = D3D12_RESOURCE_FLAG_NONE) {
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = Dimension;
  Desc.Width = W;
  Desc.Height = H;
  Desc.DepthOrArraySize = D;
  Desc.MipLevels = Mips;
  Desc.Format = Format;
  Desc.SampleDesc.Count = Samples;
  Desc.Layout = Layout;
  Desc.Flags = Flags;
  return Desc;
}

constexpr auto T1 = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
constexpr auto T2 = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
constexpr auto T3 = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
constexpr auto Undefined = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
constexpr auto Standard = D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE;
constexpr auto RT = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
constexpr auto DS = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

struct Context {
  ID3D12Device *Device = nullptr;
  ID3D12CommandQueue *Queue = nullptr;
  std::wstring Prefix;
  // PREFIX is the HLSL source, compiled to DXBC with the shader model 5
  // profiles.
  bool Legacy = false;
  std::string Report;
  std::deque<std::vector<unsigned char>> Blobs;

  void line(const char *Format, ...) {
    char Buffer[1024];
    va_list Args;
    va_start(Args, Format);
    std::vsnprintf(Buffer, sizeof(Buffer), Format, Args);
    va_end(Args);
    Report += Buffer;
    Report += '\n';
  }

  HRESULT wait(ID3D12CommandQueue *On) {
    ComPtr<ID3D12Fence> Fence;
    HRESULT Result =
        Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Fence));
    if (SUCCEEDED(Result))
      Result = On->Signal(Fence.Get(), 1);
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
    return check("Wait for tiled queue", Result);
  }

  HRESULT run(const std::function<void(ID3D12GraphicsCommandList *)> &Record,
              ID3D12CommandQueue *On = nullptr,
              D3D12_COMMAND_LIST_TYPE Type = D3D12_COMMAND_LIST_TYPE_DIRECT) {
    if (!On)
      On = Queue;
    ComPtr<ID3D12CommandAllocator> Allocator;
    ComPtr<ID3D12GraphicsCommandList> List;
    HRESULT Result =
        Device->CreateCommandAllocator(Type, IID_PPV_ARGS(&Allocator));
    if (SUCCEEDED(Result))
      Result = Device->CreateCommandList(0, Type, Allocator.Get(), nullptr,
                                         IID_PPV_ARGS(&List));
    if (FAILED(Result))
      return check("Create tiled command list", Result);
    Record(List.Get());
    Result = List->Close();
    if (FAILED(Result))
      return check("Close tiled command list", Result);
    ID3D12CommandList *Lists[] = {List.Get()};
    On->ExecuteCommandLists(1, Lists);
    return wait(On);
  }

  HRESULT committed(D3D12_HEAP_TYPE Type, const D3D12_RESOURCE_DESC &Desc,
                    D3D12_RESOURCE_STATES State, ComPtr<ID3D12Resource> &Out) {
    D3D12_HEAP_PROPERTIES Properties{Type};
    return check("CreateCommittedResource",
                 Device->CreateCommittedResource(
                     &Properties, D3D12_HEAP_FLAG_NONE, &Desc, State, nullptr,
                     IID_PPV_ARGS(&Out)));
  }

  HRESULT upload(const void *Data, size_t Bytes, ComPtr<ID3D12Resource> &Out) {
    HRESULT Result = committed(D3D12_HEAP_TYPE_UPLOAD, bufferDesc(Bytes),
                               D3D12_RESOURCE_STATE_GENERIC_READ, Out);
    void *Mapped = nullptr;
    if (SUCCEEDED(Result))
      Result = Out->Map(0, nullptr, &Mapped);
    if (FAILED(Result))
      return check("Map upload", Result);
    std::memcpy(Mapped, Data, Bytes);
    Out->Unmap(0, nullptr);
    return S_OK;
  }

  HRESULT readback(UINT64 Bytes, ComPtr<ID3D12Resource> &Out) {
    return committed(D3D12_HEAP_TYPE_READBACK, bufferDesc(Bytes),
                     D3D12_RESOURCE_STATE_COPY_DEST, Out);
  }

  HRESULT read(ID3D12Resource *Buffer, UINT64 Bytes,
               std::vector<unsigned char> &Out) {
    void *Mapped = nullptr;
    D3D12_RANGE Range{0, SIZE_T(Bytes)};
    HRESULT Result = Buffer->Map(0, &Range, &Mapped);
    if (FAILED(Result))
      return check("Map readback", Result);
    Out.assign(static_cast<unsigned char *>(Mapped),
               static_cast<unsigned char *>(Mapped) + Bytes);
    D3D12_RANGE None{0, 0};
    Buffer->Unmap(0, &None);
    return S_OK;
  }

  HRESULT heap(UINT64 Bytes, ComPtr<ID3D12Heap> &Out,
               D3D12_HEAP_TYPE Type = D3D12_HEAP_TYPE_DEFAULT) {
    D3D12_HEAP_DESC Desc{};
    Desc.SizeInBytes = Bytes;
    Desc.Properties.Type = Type;
    Desc.Alignment = Tile;
    return check("CreateHeap", Device->CreateHeap(&Desc, IID_PPV_ARGS(&Out)));
  }

  // Maps Count tiles of Resource from Start onto Heap tiles from Offset, or
  // to null tiles when Heap is null.
  void map(ID3D12Resource *Resource, UINT Start, UINT Count, ID3D12Heap *Heap,
           UINT Offset, ID3D12CommandQueue *On = nullptr) {
    D3D12_TILED_RESOURCE_COORDINATE Coord{Start, 0, 0, 0};
    D3D12_TILE_REGION_SIZE Size{Count, FALSE, 0, 0, 0};
    D3D12_TILE_RANGE_FLAGS Flags =
        Heap ? D3D12_TILE_RANGE_FLAG_NONE : D3D12_TILE_RANGE_FLAG_NULL;
    (On ? On : Queue)
        ->UpdateTileMappings(Resource, 1, &Coord, &Size, Heap, 1, &Flags,
                             &Offset, &Count, D3D12_TILE_MAPPING_FLAG_NONE);
  }

  HRESULT reserved(const D3D12_RESOURCE_DESC &Desc, D3D12_RESOURCE_STATES State,
                   ComPtr<ID3D12Resource> &Out) {
    return Device->CreateReservedResource(&Desc, State, nullptr,
                                          IID_PPV_ARGS(&Out));
  }

  // Copies Bytes of Buffer to the CPU.
  HRESULT fetch(ID3D12Resource *Buffer, UINT64 Bytes,
                std::vector<unsigned char> &Out) {
    ComPtr<ID3D12Resource> Back;
    HRESULT Result = readback(Bytes, Back);
    if (SUCCEEDED(Result))
      Result = run([&](ID3D12GraphicsCommandList *List) {
        List->CopyBufferRegion(Back.Get(), 0, Buffer, 0, Bytes);
      });
    if (SUCCEEDED(Result))
      Result = read(Back.Get(), Bytes, Out);
    return Result;
  }
};

void transition(ID3D12GraphicsCommandList *List, ID3D12Resource *Resource,
                D3D12_RESOURCE_STATES Before, D3D12_RESOURCE_STATES After) {
  D3D12_RESOURCE_BARRIER Barrier{};
  Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  Barrier.Transition = {Resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        Before, After};
  List->ResourceBarrier(1, &Barrier);
}

void aliasing(ID3D12GraphicsCommandList *List) {
  D3D12_RESOURCE_BARRIER Barrier{};
  Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
  List->ResourceBarrier(1, &Barrier);
}

// Compares a mode's report with the one stock WARP produced.
HRESULT finish(const char *Name, const std::string &Got, const char *Want) {
  if (Got == Want) {
    std::printf("Graphics tiled %s PASS\n", Name);
    return S_OK;
  }
  std::fprintf(stderr,
               "tiled %s report differs from stock\n--- got\n%s--- stock\n%s",
               Name, Got.c_str(), Want);
  size_t Line = 1;
  for (size_t I = 0; I < Got.size() && I < std::strlen(Want); ++I) {
    if (Got[I] != Want[I]) {
      std::fprintf(stderr, "first difference on line %zu\n", Line);
      break;
    }
    Line += Got[I] == '\n';
  }
  return E_FAIL;
}

//===----------------------------------------------------------------------===//
// tiled-caps: D1, D6, D7, D8 capability bits and the TILED format set.
//===----------------------------------------------------------------------===//

const char *CapsReport =
    R"(TiledResourcesTier=3 StandardSwizzle64KB=1 ResourceHeapTier=2
MSAA64KBAlignedTexture=1
SRVOnlyTiledResourceTier3=1
TILED: 1 2 3 4 9 10 11 12 13 14 15 16 17 18 23 24 25 26 27 28 29 30 31 32 33 34 35 36 37 38 39 40 41 42 43 48 49 50 51 52 53 54 55 56 57 58 59 60 61 62 63 64 65 67 70 71 72 73 74 75 76 77 78 79 80 81 82 83 84 85 86 87 88 89 90 91 92 93 94 95 96 97 98 99 115
TILED count=85
)";

HRESULT exerciseCaps(Context &Ctx) {
  D3D12_FEATURE_DATA_D3D12_OPTIONS O{};
  HRESULT Result = Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS,
                                                   &O, sizeof(O));
  D3D12_FEATURE_DATA_D3D12_OPTIONS4 O4{};
  if (SUCCEEDED(Result))
    Result = Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS4, &O4,
                                             sizeof(O4));
  D3D12_FEATURE_DATA_D3D12_OPTIONS5 O5{};
  if (SUCCEEDED(Result))
    Result = Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &O5,
                                             sizeof(O5));
  if (FAILED(Result))
    return check("CheckFeatureSupport", Result);
  Ctx.line("TiledResourcesTier=%d StandardSwizzle64KB=%d ResourceHeapTier=%d",
           O.TiledResourcesTier, O.StandardSwizzle64KBSupported,
           O.ResourceHeapTier);
  Ctx.line("MSAA64KBAlignedTexture=%d", O4.MSAA64KBAlignedTextureSupported);
  Ctx.line("SRVOnlyTiledResourceTier3=%d", O5.SRVOnlyTiledResourceTier3);
  std::string Formats = "TILED:";
  int Count = 0;
  for (UINT F = 1; F <= 190; ++F) {
    D3D12_FEATURE_DATA_FORMAT_SUPPORT Support{DXGI_FORMAT(F)};
    if (SUCCEEDED(Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,
                                                  &Support, sizeof(Support))) &&
        (Support.Support2 & D3D12_FORMAT_SUPPORT2_TILED)) {
      Formats += " " + std::to_string(F);
      ++Count;
    }
  }
  Ctx.line("%s", Formats.c_str());
  Ctx.line("TILED count=%d", Count);
  // Tier 4 (from DDI 0117) is the only answer above stock's DDI 0110 tier 3.
  std::string Want = CapsReport;
  if (O.TiledResourcesTier == D3D12_TILED_RESOURCES_TIER_4)
    Want.replace(Want.find("Tier=3"), 6, "Tier=4");
  return finish("caps", Ctx.Report, Want.c_str());
}

//===----------------------------------------------------------------------===//
// tiled-resources: D2, D7, D8 reserved creation, tiling and allocation info.
//===----------------------------------------------------------------------===//

const char *ResourcesReport =
    R"(buffer 1MB: reserved=0x00000000 size=1048576 align=65536 tiles=16 packed=0/0/0/0 shape=65536x1x1 subresources=1 [16x1x1@0]
buffer 100000: reserved=0x00000000 size=131072 align=65536 tiles=2 packed=0/0/0/0 shape=65536x1x1 subresources=1 [2x1x1@0]
rgba8 512 mips: reserved=0x00000000 size=1835008 align=65536 tiles=28 packed=10/0/0/0 shape=128x128x1 subresources=10 [4x4x1@0] [2x2x1@16] [1x1x1@20] [1x1x1@21] [1x1x1@22] [1x1x1@23] [1x1x1@24] [1x1x1@25] [1x1x1@26] [1x1x1@27]
rgba8 300x200 mips: reserved=0x00000000 size=983040 align=65536 tiles=15 packed=9/0/0/0 shape=128x128x1 subresources=9 [3x2x1@0] [2x1x1@6] [1x1x1@8] [1x1x1@9] [1x1x1@10] [1x1x1@11] [1x1x1@12] [1x1x1@13] [1x1x1@14]
rgba8 256 array3 mips: reserved=0x80070057 size=18446744073709551615 align=65536
rgba8 256 array3: reserved=0x00000000 size=786432 align=65536 tiles=12 packed=1/0/0/0 shape=128x128x1 subresources=3 [2x2x1@0] [2x2x1@4] [2x2x1@8]
r8 512: reserved=0x00000000 size=262144 align=65536 tiles=4 packed=1/0/0/0 shape=256x256x1 subresources=1 [2x2x1@0]
rg8 512: reserved=0x00000000 size=524288 align=65536 tiles=8 packed=1/0/0/0 shape=256x128x1 subresources=1 [2x4x1@0]
rgba16 512: reserved=0x00000000 size=2097152 align=65536 tiles=32 packed=1/0/0/0 shape=128x64x1 subresources=1 [4x8x1@0]
rgba32 512: reserved=0x00000000 size=4194304 align=65536 tiles=64 packed=1/0/0/0 shape=64x64x1 subresources=1 [8x8x1@0]
bc1 1024: reserved=0x00000000 size=524288 align=65536 tiles=8 packed=1/0/0/0 shape=512x256x1 subresources=1 [2x4x1@0]
bc7 1024 mips: reserved=0x00000000 size=1900544 align=65536 tiles=29 packed=11/0/0/0 shape=256x256x1 subresources=11 [4x4x1@0] [2x2x1@16] [1x1x1@20] [1x1x1@21] [1x1x1@22] [1x1x1@23] [1x1x1@24] [1x1x1@25] [1x1x1@26] [1x1x1@27] [1x1x1@28]
rgb32 512: reserved=0x80070057 size=18446744073709551615 align=65536
d32 512: reserved=0x00000000 size=1048576 align=65536 tiles=16 packed=1/0/0/0 shape=128x128x1 subresources=1 [4x4x1@0]
d24s8 512: reserved=0x80070057 size=18446744073709551615 align=65536
1d rgba8 65536: reserved=0x80070057 size=18446744073709551615 align=65536
3d rgba8 64x64x32 mips: reserved=0x00000000 size=917504 align=65536 tiles=14 packed=7/0/0/0 shape=32x32x16 subresources=7 [2x2x2@0] [1x1x1@8] [1x1x1@9] [1x1x1@10] [1x1x1@11] [1x1x1@12] [1x1x1@13]
3d r8 128^3: reserved=0x00000000 size=2097152 align=65536 tiles=32 packed=1/0/0/0 shape=64x32x32 subresources=1 [2x4x4@0]
3d rgba32 64^3: reserved=0x00000000 size=4194304 align=65536 tiles=64 packed=1/0/0/0 shape=16x16x16 subresources=1 [4x4x4@0]
msaa2 rgba8 512 rt: reserved=0x80070057 size=18446744073709551615 align=65536
msaa4 rgba8 512 rt: reserved=0x00000000 size=4194304 align=65536 tiles=64 packed=1/0/0/0 shape=64x64x1 subresources=1 [8x8x1@0]
msaa8 rgba8 512 rt: reserved=0x80070057 size=18446744073709551615 align=65536
msaa16 rgba8 512 rt: reserved=0x80070057 size=18446744073709551615 align=65536
msaa4 d32 512: reserved=0x00000000 size=4194304 align=65536 tiles=64 packed=1/0/0/0 shape=64x64x1 subresources=1 [8x8x1@0]
rgba8 unknown layout: reserved=0x80070057 size=1048576 align=65536
rgba8 standard swizzle: reserved=0x80070057 size=1048576 align=65536
nv12: reserved=0x80070057 size=18446744073709551615 align=65536
2d 300x200 layout=0 samples=1 align=0: size=327680 align=65536
2d 300x200 layout=0 samples=1 align=4096: size=18446744073709551615 align=65536
2d 300x200 layout=0 samples=1 align=65536: size=327680 align=65536
2d 300x200 layout=0 samples=1 align=4194304: size=18446744073709551615 align=65536
2d 300x200 layout=0 samples=4 align=0: size=4194304 align=4194304
2d 300x200 layout=0 samples=4 align=4096: size=18446744073709551615 align=65536
2d 300x200 layout=0 samples=4 align=65536: size=983040 align=65536
2d 300x200 layout=0 samples=4 align=4194304: size=4194304 align=4194304
3d 64x64x32 layout=0: size=655360 align=65536
2d rgba32 64x64 layout=0: size=65536 align=65536
2d bc1 256 mips layout=0: size=65536 align=65536
2d r8 1000x3 array2 layout=0: size=65536 align=65536
2d d32 msaa4 256 layout=0: size=4194304 align=4194304
2d 300x200 layout=2 samples=1 align=0: size=983040 align=65536
2d 300x200 layout=2 samples=1 align=4096: size=18446744073709551615 align=65536
2d 300x200 layout=2 samples=1 align=65536: size=983040 align=65536
2d 300x200 layout=2 samples=1 align=4194304: size=18446744073709551615 align=65536
2d 300x200 layout=2 samples=4 align=0: size=1310720 align=65536
2d 300x200 layout=2 samples=4 align=4096: size=18446744073709551615 align=65536
2d 300x200 layout=2 samples=4 align=65536: size=1310720 align=65536
2d 300x200 layout=2 samples=4 align=4194304: size=18446744073709551615 align=65536
3d 64x64x32 layout=2: size=917504 align=65536
2d rgba32 64x64 layout=2: size=65536 align=65536
2d bc1 256 mips layout=2: size=589824 align=65536
2d r8 1000x3 array2 layout=2: size=18446744073709551615 align=65536
2d d32 msaa4 256 layout=2: size=1048576 align=65536
2d 300x200 layout=3 samples=1 align=0: size=983040 align=65536
2d 300x200 layout=3 samples=1 align=4096: size=18446744073709551615 align=65536
2d 300x200 layout=3 samples=1 align=65536: size=983040 align=65536
2d 300x200 layout=3 samples=1 align=4194304: size=18446744073709551615 align=65536
2d 300x200 layout=3 samples=4 align=0: size=18446744073709551615 align=65536
2d 300x200 layout=3 samples=4 align=4096: size=18446744073709551615 align=65536
2d 300x200 layout=3 samples=4 align=65536: size=18446744073709551615 align=65536
2d 300x200 layout=3 samples=4 align=4194304: size=18446744073709551615 align=65536
3d 64x64x32 layout=3: size=917504 align=65536
2d rgba32 64x64 layout=3: size=65536 align=65536
2d bc1 256 mips layout=3: size=589824 align=65536
2d r8 1000x3 array2 layout=3: size=1835008 align=65536
2d d32 msaa4 256 layout=3: size=18446744073709551615 align=65536
buffer 1000: size=65536 align=65536
placed msaa4 64KB layout=0: 0x00000000
placed msaa4 64KB layout=2: 0x00000000
)";

void tiling(Context &Ctx, const char *Name, const D3D12_RESOURCE_DESC &Desc) {
  ComPtr<ID3D12Resource> Resource;
  HRESULT Result = Ctx.reserved(Desc, D3D12_RESOURCE_STATE_COMMON, Resource);
  D3D12_RESOURCE_ALLOCATION_INFO Info =
      Ctx.Device->GetResourceAllocationInfo(0, 1, &Desc);
  std::string Text;
  char Buffer[256];
  std::snprintf(
      Buffer, sizeof(Buffer), "%s: reserved=0x%08lx size=%llu align=%llu", Name,
      static_cast<unsigned long>(Result), Info.SizeInBytes, Info.Alignment);
  Text = Buffer;
  if (SUCCEEDED(Result)) {
    UINT Tiles = 0, Count = 64;
    D3D12_PACKED_MIP_INFO Packed{};
    D3D12_TILE_SHAPE Shape{};
    D3D12_SUBRESOURCE_TILING Subresources[64]{};
    Ctx.Device->GetResourceTiling(Resource.Get(), &Tiles, &Packed, &Shape,
                                  &Count, 0, Subresources);
    std::snprintf(Buffer, sizeof(Buffer),
                  " tiles=%u packed=%u/%u/%u/%u shape=%ux%ux%u subresources=%u",
                  Tiles, Packed.NumStandardMips, Packed.NumPackedMips,
                  Packed.NumTilesForPackedMips,
                  Packed.StartTileIndexInOverallResource, Shape.WidthInTexels,
                  Shape.HeightInTexels, Shape.DepthInTexels, Count);
    Text += Buffer;
    for (UINT I = 0; I < Count && I < 12; ++I) {
      std::snprintf(Buffer, sizeof(Buffer), " [%ux%ux%u@%u]",
                    Subresources[I].WidthInTiles, Subresources[I].HeightInTiles,
                    Subresources[I].DepthInTiles,
                    Subresources[I].StartTileIndexInOverallResource);
      Text += Buffer;
    }
  }
  Ctx.line("%s", Text.c_str());
}

void allocation(Context &Ctx, const char *Name, D3D12_RESOURCE_DESC Desc) {
  D3D12_RESOURCE_ALLOCATION_INFO Info =
      Ctx.Device->GetResourceAllocationInfo(0, 1, &Desc);
  Ctx.line("%s: size=%llu align=%llu", Name, Info.SizeInBytes, Info.Alignment);
}

// Uploads a distinct pattern to every subresource of a fully mapped reserved
// RGBA8 256x256 array of three with all mips, copies it back and counts
// differing bytes.
HRESULT arrayMipsRoundTrip(Context &Ctx) {
  auto Desc =
      textureDesc(T2, DXGI_FORMAT_R8G8B8A8_UINT, 256, 256, 3, 0, Undefined);
  constexpr UINT Subresources = 27;
  ComPtr<ID3D12Resource> Texture;
  ComPtr<ID3D12Heap> Heap;
  HRESULT Result =
      check("Reserved array with mips",
            Ctx.reserved(Desc, D3D12_RESOURCE_STATE_COPY_DEST, Texture));
  if (SUCCEEDED(Result))
    Result = Ctx.heap(36 * Tile, Heap);
  if (FAILED(Result))
    return Result;
  Desc = Texture->GetDesc();
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT Footprints[Subresources];
  UINT Rows[Subresources];
  UINT64 RowBytes[Subresources], Total = 0;
  Ctx.Device->GetCopyableFootprints(&Desc, 0, Subresources, 0, Footprints, Rows,
                                    RowBytes, &Total);
  std::vector<unsigned char> Data(size_t(Total), 0);
  for (UINT S = 0; S < Subresources; ++S)
    for (UINT Y = 0; Y < Rows[S]; ++Y)
      for (UINT64 X = 0; X < RowBytes[S]; ++X)
        Data[size_t(Footprints[S].Offset +
                    UINT64(Y) * Footprints[S].Footprint.RowPitch + X)] =
            static_cast<unsigned char>(S * 37 + Y * 11 + X * 3 + 1);
  ComPtr<ID3D12Resource> Upload, Back;
  Result = Ctx.upload(Data.data(), Data.size(), Upload);
  if (SUCCEEDED(Result))
    Result = Ctx.readback(Total, Back);
  if (FAILED(Result))
    return Result;
  Ctx.map(Texture.Get(), 0, 36, Heap.Get(), 0);
  Result = Ctx.run([&](ID3D12GraphicsCommandList *List) {
    for (UINT S = 0; S < Subresources; ++S) {
      D3D12_TEXTURE_COPY_LOCATION Dst{
          Texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      Dst.SubresourceIndex = S;
      D3D12_TEXTURE_COPY_LOCATION Src{Upload.Get(),
                                      D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      Src.PlacedFootprint = Footprints[S];
      List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
    }
    transition(List, Texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
    for (UINT S = 0; S < Subresources; ++S) {
      D3D12_TEXTURE_COPY_LOCATION Dst{Back.Get(),
                                      D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      Dst.PlacedFootprint = Footprints[S];
      D3D12_TEXTURE_COPY_LOCATION Src{
          Texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      Src.SubresourceIndex = S;
      List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
    }
  });
  std::vector<unsigned char> Got;
  if (SUCCEEDED(Result))
    Result = Ctx.read(Back.Get(), Total, Got);
  if (FAILED(Result))
    return Result;
  UINT64 Mismatches = 0;
  for (UINT S = 0; S < Subresources; ++S)
    for (UINT Y = 0; Y < Rows[S]; ++Y)
      for (UINT64 X = 0; X < RowBytes[S]; ++X) {
        size_t At = size_t(Footprints[S].Offset +
                           UINT64(Y) * Footprints[S].Footprint.RowPitch + X);
        Mismatches += Got[At] != Data[At];
      }
  Ctx.line("rgba8 256 array3 mips round trip: subresources=%u mismatches=%llu",
           Subresources, Mismatches);
  return S_OK;
}

HRESULT exerciseResources(Context &Ctx) {
  auto RGBA8 = DXGI_FORMAT_R8G8B8A8_UNORM;
  tiling(Ctx, "buffer 1MB", bufferDesc(1 << 20));
  tiling(Ctx, "buffer 100000", bufferDesc(100000));
  tiling(Ctx, "rgba8 512 mips",
         textureDesc(T2, RGBA8, 512, 512, 1, 0, Undefined));
  tiling(Ctx, "rgba8 300x200 mips",
         textureDesc(T2, RGBA8, 300, 200, 1, 0, Undefined));
  tiling(Ctx, "rgba8 256 array3 mips",
         textureDesc(T2, RGBA8, 256, 256, 3, 0, Undefined));
  tiling(Ctx, "rgba8 256 array3",
         textureDesc(T2, RGBA8, 256, 256, 3, 1, Undefined));
  tiling(Ctx, "r8 512",
         textureDesc(T2, DXGI_FORMAT_R8_UNORM, 512, 512, 1, 1, Undefined));
  tiling(Ctx, "rg8 512",
         textureDesc(T2, DXGI_FORMAT_R8G8_UNORM, 512, 512, 1, 1, Undefined));
  tiling(Ctx, "rgba16 512",
         textureDesc(T2, DXGI_FORMAT_R16G16B16A16_FLOAT, 512, 512, 1, 1,
                     Undefined));
  tiling(Ctx, "rgba32 512",
         textureDesc(T2, DXGI_FORMAT_R32G32B32A32_FLOAT, 512, 512, 1, 1,
                     Undefined));
  tiling(Ctx, "bc1 1024",
         textureDesc(T2, DXGI_FORMAT_BC1_UNORM, 1024, 1024, 1, 1, Undefined));
  tiling(Ctx, "bc7 1024 mips",
         textureDesc(T2, DXGI_FORMAT_BC7_UNORM, 1024, 1024, 1, 0, Undefined));
  tiling(
      Ctx, "rgb32 512",
      textureDesc(T2, DXGI_FORMAT_R32G32B32_FLOAT, 512, 512, 1, 1, Undefined));
  tiling(
      Ctx, "d32 512",
      textureDesc(T2, DXGI_FORMAT_D32_FLOAT, 512, 512, 1, 1, Undefined, 1, DS));
  tiling(Ctx, "d24s8 512",
         textureDesc(T2, DXGI_FORMAT_D24_UNORM_S8_UINT, 512, 512, 1, 1,
                     Undefined, 1, DS));
  tiling(Ctx, "1d rgba8 65536",
         textureDesc(T1, RGBA8, 65536, 1, 1, 1, Undefined));
  tiling(Ctx, "3d rgba8 64x64x32 mips",
         textureDesc(T3, RGBA8, 64, 64, 32, 0, Undefined));
  tiling(Ctx, "3d r8 128^3",
         textureDesc(T3, DXGI_FORMAT_R8_UNORM, 128, 128, 128, 1, Undefined));
  tiling(Ctx, "3d rgba32 64^3",
         textureDesc(T3, DXGI_FORMAT_R32G32B32A32_FLOAT, 64, 64, 64, 1,
                     Undefined));
  for (UINT Samples : {2u, 4u, 8u, 16u}) {
    char Name[64];
    std::snprintf(Name, sizeof(Name), "msaa%u rgba8 512 rt", Samples);
    tiling(Ctx, Name,
           textureDesc(T2, RGBA8, 512, 512, 1, 1, Undefined, Samples, RT));
  }
  tiling(
      Ctx, "msaa4 d32 512",
      textureDesc(T2, DXGI_FORMAT_D32_FLOAT, 512, 512, 1, 1, Undefined, 4, DS));
  tiling(Ctx, "rgba8 unknown layout",
         textureDesc(T2, RGBA8, 512, 512, 1, 1, D3D12_TEXTURE_LAYOUT_UNKNOWN));
  tiling(Ctx, "rgba8 standard swizzle",
         textureDesc(T2, RGBA8, 512, 512, 1, 1, Standard));
  tiling(Ctx, "nv12",
         textureDesc(T2, DXGI_FORMAT_NV12, 512, 512, 1, 1, Undefined));
  for (auto Layout : {D3D12_TEXTURE_LAYOUT_UNKNOWN, Undefined, Standard}) {
    char Name[128];
    for (UINT Samples : {1u, 4u})
      for (UINT64 Alignment : {0ull, 4096ull, 65536ull, 4194304ull}) {
        auto Desc =
            textureDesc(T2, RGBA8, 300, 200, 1, Samples > 1 ? 1 : 0, Layout,
                        Samples, Samples > 1 ? RT : D3D12_RESOURCE_FLAG_NONE);
        Desc.Alignment = Alignment;
        std::snprintf(Name, sizeof(Name),
                      "2d 300x200 layout=%d samples=%u align=%llu", Layout,
                      Samples, Alignment);
        allocation(Ctx, Name, Desc);
      }
    std::snprintf(Name, sizeof(Name), "3d 64x64x32 layout=%d", Layout);
    allocation(Ctx, Name, textureDesc(T3, RGBA8, 64, 64, 32, 0, Layout));
    std::snprintf(Name, sizeof(Name), "2d rgba32 64x64 layout=%d", Layout);
    allocation(
        Ctx, Name,
        textureDesc(T2, DXGI_FORMAT_R32G32B32A32_FLOAT, 64, 64, 1, 1, Layout));
    std::snprintf(Name, sizeof(Name), "2d bc1 256 mips layout=%d", Layout);
    allocation(Ctx, Name,
               textureDesc(T2, DXGI_FORMAT_BC1_UNORM, 256, 256, 1, 0, Layout));
    std::snprintf(Name, sizeof(Name), "2d r8 1000x3 array2 layout=%d", Layout);
    allocation(Ctx, Name,
               textureDesc(T2, DXGI_FORMAT_R8_UNORM, 1000, 3, 2, 0, Layout));
    std::snprintf(Name, sizeof(Name), "2d d32 msaa4 256 layout=%d", Layout);
    allocation(
        Ctx, Name,
        textureDesc(T2, DXGI_FORMAT_D32_FLOAT, 256, 256, 1, 1, Layout, 4, DS));
  }
  allocation(Ctx, "buffer 1000", bufferDesc(1000));
  // Placed 64KB-aligned multisample textures in an ordinary heap (D7).
  ComPtr<ID3D12Heap> Heap;
  HRESULT Result = Ctx.heap(64 * Tile, Heap);
  if (FAILED(Result))
    return Result;
  for (auto Layout : {D3D12_TEXTURE_LAYOUT_UNKNOWN, Undefined}) {
    auto Desc = textureDesc(T2, RGBA8, 300, 200, 1, 1, Layout, 4, RT);
    Desc.Alignment = Tile;
    ComPtr<ID3D12Resource> Placed;
    D3D12_CLEAR_VALUE Clear{RGBA8};
    Result = Ctx.Device->CreatePlacedResource(
        Heap.Get(), Tile, &Desc, D3D12_RESOURCE_STATE_RENDER_TARGET, &Clear,
        IID_PPV_ARGS(&Placed));
    Ctx.line("placed msaa4 64KB layout=%d: 0x%08lx", Layout,
             static_cast<unsigned long>(Result));
  }
  D3D12_FEATURE_DATA_D3D12_OPTIONS O{};
  Result = check("CheckFeatureSupport",
                 Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS,
                                                 &O, sizeof(O)));
  if (FAILED(Result))
    return Result;
  std::string Want = ResourcesReport;
  if (O.TiledResourcesTier >= D3D12_TILED_RESOURCES_TIER_4) {
    // Tier 4 admits arrays whose mips are smaller than a tile; each mip of
    // each slice owns whole tiles.
    const std::string Undefined2 =
        "2d r8 1000x3 array2 layout=2: size=18446744073709551615 "
        "align=65536\n";
    Want.replace(Want.find(Undefined2), Undefined2.size(),
                 "2d r8 1000x3 array2 layout=2: size=1835008 align=65536\n");
    const std::string Refused = "rgba8 256 array3 mips: reserved=0x80070057 "
                                "size=18446744073709551615 align=65536\n";
    Want.replace(
        Want.find(Refused), Refused.size(),
        "rgba8 256 array3 mips: reserved=0x00000000 size=2359296 align=65536 "
        "tiles=36 packed=9/0/0/0 shape=128x128x1 subresources=27 [2x2x1@0] "
        "[1x1x1@4] [1x1x1@5] [1x1x1@6] [1x1x1@7] [1x1x1@8] [1x1x1@9] "
        "[1x1x1@10] [1x1x1@11] [2x2x1@12] [1x1x1@16] [1x1x1@17]\n");
    Result = arrayMipsRoundTrip(Ctx);
    if (FAILED(Result))
      return Result;
    Want += "rgba8 256 array3 mips round trip: subresources=27 mismatches=0\n";
  }
  return finish("resources", Ctx.Report, Want.c_str());
}

//===----------------------------------------------------------------------===//
// tiled-layout: D6 stored byte layouts of placed 64KB textures and of
// reserved textures, read through a buffer aliasing the same heap.
//===----------------------------------------------------------------------===//

const char *LayoutReport = R"(standard r8 256: create=0x00000000 size=65536
  bits: 1,0,0 2,0,0 4,0,0 8,0,0 0,1,0 0,2,0 0,4,0 0,8,0 0,16,0 16,0,0 0,32,0 32,0,0 0,64,0 64,0,0 0,128,0 128,0,0
  tiles: 0,0,0
  hash=74c92c76e7e3c383
standard r16 256x128: create=0x00000000 size=65536
  bits: 1,0,0 2,0,0 4,0,0 0,1,0 0,2,0 0,4,0 8,0,0 0,8,0 16,0,0 0,16,0 32,0,0 0,32,0 64,0,0 0,64,0 128,0,0
  tiles: 0,0,0
  hash=75975b6c57e78383
standard r32 128: create=0x00000000 size=65536
  bits: 1 2 100 200 400 4 800 8 1000 10 2000 20 4000 40
  tiles: 0
  hash=a51fbdff5b908783
standard rg32 128x64: create=0x00000000 size=65536
  bits: 1 100 200 2 4 400 8 800 10 1000 20 2000 40
  tiles: 0
  hash=2b53352869d4f383
standard rgba32 64: create=0x00000000 size=65536
  bits: 100 200 1 2 400 4 800 8 1000 10 2000 20
  tiles: 0
  hash=15cf1d9b62830183
standard r32 3d 32x32x16: create=0x00000000 size=65536
  bits: 1 2 100 200 10000 20000 400 4 40000 800 8 80000 1000 10
  tiles: 0
  hash=9b424afa23b2b483
standard r8 3d 64x32x32: create=0x00000000 size=65536
  bits: 1,0,0 2,0,0 4,0,0 8,0,0 0,1,0 0,2,0 0,0,1 0,0,2 0,0,4 0,4,0 0,0,8 0,8,0 16,0,0 0,0,16 0,16,0 32,0,0
  tiles: 0,0,0
  hash=0c8ca4a41a8e0383
standard r16 3d 32x32x32: create=0x00000000 size=65536
  bits: 1,0,0 2,0,0 4,0,0 0,1,0 0,2,0 0,0,1 0,0,2 0,0,4 0,4,0 0,0,8 0,8,0 8,0,0 0,0,16 0,16,0 16,0,0
  tiles: 0,0,0
  hash=2a24af41f95f0383
standard rg32 3d 32x16x16: create=0x00000000 size=65536
  bits: 1 100 200 10000 20000 2 4 40000 400 8 80000 800 10
  tiles: 0
  hash=075d2433809cda03
standard rgba32 3d 16x16x16: create=0x00000000 size=65536
  bits: 100 200 10000 20000 1 2 40000 400 4 80000 800 8
  tiles: 0
  hash=4c9b8cd1c2c31583
standard r32 300x200 mips: create=0x00000000 size=983040
  bits: 1 2 100 200 400 4 800 8 1000 10 2000 20 4000 40 80 100
  tiles: 0 80 100 8000 8080 8100 1000000 1000080 2000000 3000000 4000000 5000000 6000000 7000000 8000000
  hash=715886c1fbc0a1db
standard r32 128 array2 mips: create=0x00000000 size=1048576
  bits: 1 2 100 200 400 4 800 8 1000 10 2000 20 4000 40 1000000 2000000
  tiles: 0 1000000 2000000 3000000 4000000 5000000 6000000 7000000 8000000 9000000 a000000 b000000 c000000 d000000 e000000 f000000
  hash=21222e8c9ebd6653
standard r32 3d 40x20x20 mips: create=0x00000000 size=589824
  bits: 1 2 100 200 10000 20000 400 4 40000 800 8 80000 1000 10 20 100000
  tiles: 0 20 100000 100020 1000000 2000000 3000000 4000000 5000000
  hash=728baa16303def5c
undefined r32 256: create=0x00000000 size=262144
  bits: 1 2 4 8 10 20 40 100 200 400 800 1000 2000 4000 80 8000
  tiles: 0 80 8000 8080
  hash=f58f9fc172a15383
undefined r8 300x200 mips: create=0x00000000 size=655360
  bits: 1,0,0 2,0,0 4,0,0 8,0,0 16,0,0 32,0,0 64,0,0 128,0,0 0,1,0 0,2,0 0,4,0 0,8,0 0,16,0 0,32,0 0,64,0 0,128,0 0,0,0 0,0,32
  tiles: 0,0,0 0,0,0 0,0,32 0,0,64 0,0,96 0,0,128 0,0,160 0,0,192 0,0,224 0,0,0
  hash=2caf2ab21dfe4df2
undefined rgba32 3d 20x20x20: create=0x00000000 size=524288
  bits: 1 2 4 8 100 200 400 800 10000 20000 40000 80000 10 1000
  tiles: 0 10 1000 1010 100000 100010 101000 101010
  hash=0467707072e96ae3
reserved r32 300x200 mips: create=0x00000000 size=983040
  bits: 1 2 4 8 10 20 40 100 200 400 800 1000 2000 4000 80 100
  tiles: 0 80 100 8000 8080 8100 1000000 1000080 2000000 3000000 4000000 5000000 6000000 7000000 8000000 0
  hash=f57bf92a34c20bd3
reserved r8 3d 64x32x32: create=0x00000000 size=65536
  bits: 1,0,0 2,0,0 4,0,0 8,0,0 16,0,0 32,0,0 0,1,0 0,2,0 0,4,0 0,8,0 0,16,0 0,0,1 0,0,2 0,0,4 0,0,8 0,0,16 0,0,0 0,0,0
  tiles: 0,0,0 0,0,0 0,0,0 0,0,0 0,0,0 0,0,0 0,0,0 0,0,0 0,0,0 0,0,0 0,0,0 0,0,0 0,0,0 0,0,0 0,0,0 0,0,0
  hash=5777187700ec0383
reserved r32 3d 64x32x32: create=0x00000000 size=262144
  bits: 1 2 4 8 10 100 200 400 800 1000 10000 20000 40000 80000 20 100000
  tiles: 0 20 100000 100020 0 0 0 0 0 0 0 0 0 0 0 0
  hash=ee6c051c43848283
reserved r16 256 array2: create=0x00000000 size=262144
  bits: 1,0,0 2,0,0 4,0,0 8,0,0 16,0,0 32,0,0 64,0,0 128,0,0 0,1,0 0,2,0 0,4,0 0,8,0 0,16,0 0,32,0 0,64,0 0,128,0 0,0,32
  tiles: 0,0,0 0,128,0 0,0,32 0,128,32 0,0,0 0,0,0 0,0,0 0,0,0 0,0,0 0,0,0 0,0,0 0,0,0 0,0,0 0,0,0 0,0,0 0,0,0
  hash=d8432bf1ada90383
)";

// Fills every subresource of Texture with per-texel codes, then copies the
// heap bytes through an aliasing buffer and reports their hash and the
// texels at a few element positions.
HRESULT layout(Context &Ctx, const char *Name, D3D12_RESOURCE_DESC Desc,
               bool Reserved) {
  D3D12_RESOURCE_ALLOCATION_INFO Info =
      Ctx.Device->GetResourceAllocationInfo(0, 1, &Desc);
  UINT64 HeapBytes =
      Reserved ? 16 * Tile : (Info.SizeInBytes + Tile - 1) & ~(Tile - 1);
  ComPtr<ID3D12Heap> Heap;
  HRESULT Result = Ctx.heap(HeapBytes, Heap);
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12Resource> Texture, Alias;
  if (Reserved)
    Result = Ctx.reserved(Desc, D3D12_RESOURCE_STATE_COPY_DEST, Texture);
  else
    Result = Ctx.Device->CreatePlacedResource(Heap.Get(), 0, &Desc,
                                              D3D12_RESOURCE_STATE_COPY_DEST,
                                              nullptr, IID_PPV_ARGS(&Texture));
  Ctx.line("%s: create=0x%08lx size=%llu", Name,
           static_cast<unsigned long>(Result), Info.SizeInBytes);
  if (FAILED(Result))
    return S_OK;
  if (Reserved) {
    UINT Tiles = 0;
    Ctx.Device->GetResourceTiling(Texture.Get(), &Tiles, nullptr, nullptr,
                                  nullptr, 0, nullptr);
    Ctx.map(Texture.Get(), 0, std::min<UINT>(Tiles, 16), Heap.Get(), 0);
  }
  auto Buffer = bufferDesc(HeapBytes);
  Desc = Texture->GetDesc();
  Result = Ctx.Device->CreatePlacedResource(Heap.Get(), 0, &Buffer,
                                            D3D12_RESOURCE_STATE_COPY_SOURCE,
                                            nullptr, IID_PPV_ARGS(&Alias));
  if (FAILED(Result))
    return check("Place alias buffer", Result);
  UINT Subresources =
      Desc.MipLevels * (Desc.Dimension == T3 ? 1 : Desc.DepthOrArraySize);
  std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> Footprints(Subresources);
  std::vector<UINT> Rows(Subresources);
  std::vector<UINT64> RowBytes(Subresources);
  UINT64 Total = 0;
  Ctx.Device->GetCopyableFootprints(&Desc, 0, Subresources, 0,
                                    Footprints.data(), Rows.data(),
                                    RowBytes.data(), &Total);
  UINT Bpp = UINT(RowBytes[0] / Desc.Width);
  std::vector<unsigned char> Upload(Total);
  ComPtr<ID3D12Resource> Back;
  Result = Ctx.readback(HeapBytes, Back);
  if (FAILED(Result))
    return Result;
  // Stock WARP recycles heap memory, so zero the heap through the alias
  // first; bytes outside the texels then compare equal.
  {
    std::vector<unsigned char> Zeros(HeapBytes);
    ComPtr<ID3D12Resource> Zero;
    Result = Ctx.upload(Zeros.data(), Zeros.size(), Zero);
    if (SUCCEEDED(Result))
      Result = Ctx.run([&](ID3D12GraphicsCommandList *List) {
        transition(List, Alias.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        List->CopyBufferRegion(Alias.Get(), 0, Zero.Get(), 0, HeapBytes);
        transition(List, Alias.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
        aliasing(List);
      });
    if (FAILED(Result))
      return Result;
  }
  std::uint64_t Hash = 1469598103934665603ull;
  std::vector<std::vector<unsigned char>> Passes;
  // Narrow formats encode x, then y, then z with the subresource.
  int PassCount = Bpp >= 4 ? 1 : 3;
  for (int Pass = 0; Pass < PassCount; ++Pass) {
    for (UINT S = 0; S < Subresources; ++S) {
      const auto &F = Footprints[S].Footprint;
      for (UINT Z = 0; Z < F.Depth; ++Z)
        for (UINT Y = 0; Y < F.Height; ++Y)
          for (UINT X = 0; X < F.Width; ++X) {
            std::uint32_t Code = Bpp >= 4 ? (S << 24) | (Z << 16) | (Y << 8) | X
                                 : Pass == 0 ? X
                                 : Pass == 1 ? Y
                                             : Z | (S << 5);
            unsigned char *P = Upload.data() + Footprints[S].Offset +
                               (UINT64(Z) * Rows[S] + Y) * F.RowPitch +
                               UINT64(X) * Bpp;
            std::memset(P, 0, Bpp);
            std::memcpy(P, &Code, std::min(Bpp, 4u));
          }
    }
    ComPtr<ID3D12Resource> Source;
    Result = Ctx.upload(Upload.data(), Upload.size(), Source);
    if (SUCCEEDED(Result))
      Result = Ctx.run([&](ID3D12GraphicsCommandList *List) {
        if (Pass)
          transition(List, Texture.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                     D3D12_RESOURCE_STATE_COPY_DEST);
        for (UINT S = 0; S < Subresources; ++S) {
          D3D12_TEXTURE_COPY_LOCATION Dst{
              Texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
          Dst.SubresourceIndex = S;
          D3D12_TEXTURE_COPY_LOCATION Src{
              Source.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
          Src.PlacedFootprint = Footprints[S];
          List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
        }
        transition(List, Texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
        aliasing(List);
        List->CopyBufferRegion(Back.Get(), 0, Alias.Get(), 0, HeapBytes);
      });
    std::vector<unsigned char> Bytes;
    if (SUCCEEDED(Result))
      Result = Ctx.read(Back.Get(), HeapBytes, Bytes);
    if (FAILED(Result))
      return Result;
    Hash = fnv(Bytes.data(), Bytes.size(), Hash);
    Passes.push_back(std::move(Bytes));
  }
  auto Code = [&](UINT64 Element, int Pass) {
    std::uint32_t Value = 0;
    std::memcpy(&Value, Passes[Pass].data() + Element * Bpp, std::min(Bpp, 4u));
    return Value;
  };
  std::string Bits = "  bits:";
  for (UINT K = 0; (UINT64(1) << K) * Bpp < std::min(HeapBytes, 4 * Tile);
       ++K) {
    char Text[48];
    UINT64 Element = UINT64(1) << K;
    if (Bpp >= 4)
      std::snprintf(Text, sizeof(Text), " %x", Code(Element, 0));
    else
      std::snprintf(Text, sizeof(Text), " %u,%u,%u", Code(Element, 0),
                    Code(Element, 1), Code(Element, 2));
    Bits += Text;
  }
  Ctx.line("%s", Bits.c_str());
  std::string Tiles = "  tiles:";
  for (UINT64 Offset = 0; Offset < HeapBytes; Offset += Tile) {
    char Text[48];
    if (Bpp >= 4)
      std::snprintf(Text, sizeof(Text), " %x", Code(Offset / Bpp, 0));
    else
      std::snprintf(Text, sizeof(Text), " %u,%u,%u", Code(Offset / Bpp, 0),
                    Code(Offset / Bpp, 1), Code(Offset / Bpp, 2));
    Tiles += Text;
  }
  Ctx.line("%s", Tiles.c_str());
  Ctx.line("  hash=%016llx", static_cast<unsigned long long>(Hash));
  return S_OK;
}

HRESULT exerciseLayout(Context &Ctx) {
  struct Case {
    const char *Name;
    D3D12_RESOURCE_DESC Desc;
    bool Reserved;
  } Cases[] = {
      {"standard r8 256",
       textureDesc(T2, DXGI_FORMAT_R8_UINT, 256, 256, 1, 1, Standard), false},
      {"standard r16 256x128",
       textureDesc(T2, DXGI_FORMAT_R16_UINT, 256, 128, 1, 1, Standard), false},
      {"standard r32 128",
       textureDesc(T2, DXGI_FORMAT_R32_UINT, 128, 128, 1, 1, Standard), false},
      {"standard rg32 128x64",
       textureDesc(T2, DXGI_FORMAT_R32G32_UINT, 128, 64, 1, 1, Standard),
       false},
      {"standard rgba32 64",
       textureDesc(T2, DXGI_FORMAT_R32G32B32A32_UINT, 64, 64, 1, 1, Standard),
       false},
      {"standard r32 3d 32x32x16",
       textureDesc(T3, DXGI_FORMAT_R32_UINT, 32, 32, 16, 1, Standard), false},
      {"standard r8 3d 64x32x32",
       textureDesc(T3, DXGI_FORMAT_R8_UINT, 64, 32, 32, 1, Standard), false},
      {"standard r16 3d 32x32x32",
       textureDesc(T3, DXGI_FORMAT_R16_UINT, 32, 32, 32, 1, Standard), false},
      {"standard rg32 3d 32x16x16",
       textureDesc(T3, DXGI_FORMAT_R32G32_UINT, 32, 16, 16, 1, Standard),
       false},
      {"standard rgba32 3d 16x16x16",
       textureDesc(T3, DXGI_FORMAT_R32G32B32A32_UINT, 16, 16, 16, 1, Standard),
       false},
      {"standard r32 300x200 mips",
       textureDesc(T2, DXGI_FORMAT_R32_UINT, 300, 200, 1, 0, Standard), false},
      {"standard r32 128 array2 mips",
       textureDesc(T2, DXGI_FORMAT_R32_UINT, 128, 128, 2, 0, Standard), false},
      {"standard r32 3d 40x20x20 mips",
       textureDesc(T3, DXGI_FORMAT_R32_UINT, 40, 20, 20, 0, Standard), false},
      {"undefined r32 256",
       textureDesc(T2, DXGI_FORMAT_R32_UINT, 256, 256, 1, 1, Undefined), false},
      {"undefined r8 300x200 mips",
       textureDesc(T2, DXGI_FORMAT_R8_UINT, 300, 200, 1, 0, Undefined), false},
      {"undefined rgba32 3d 20x20x20",
       textureDesc(T3, DXGI_FORMAT_R32G32B32A32_UINT, 20, 20, 20, 1, Undefined),
       false},
      {"reserved r32 300x200 mips",
       textureDesc(T2, DXGI_FORMAT_R32_UINT, 300, 200, 1, 0, Undefined), true},
      {"reserved r8 3d 64x32x32",
       textureDesc(T3, DXGI_FORMAT_R8_UINT, 64, 32, 32, 1, Undefined), true},
      {"reserved r32 3d 64x32x32",
       textureDesc(T3, DXGI_FORMAT_R32_UINT, 64, 32, 32, 1, Undefined), true},
      {"reserved r16 256 array2",
       textureDesc(T2, DXGI_FORMAT_R16_UINT, 256, 256, 2, 1, Undefined), true},
  };
  for (const Case &C : Cases) {
    HRESULT Result = layout(Ctx, C.Name, C.Desc, C.Reserved);
    if (FAILED(Result))
      return Result;
  }
  return finish("layout", Ctx.Report, LayoutReport);
}

//===----------------------------------------------------------------------===//
// tiled-mappings: A4, D3, D5 queue tile mappings, null tiles, aliasing and
// heap lifetime, on reserved buffers.
//===----------------------------------------------------------------------===//

const char *MappingsReport = R"(A initial: 0 0 0 0 0 0 0 0
A half mapped: t0 t1 t2 t3 0 0 0 0
A ranges: 0 t1 t2 t3 t2 t2 0 0
A aliased write: 0 t41 t45 t43 t45 t45 t46 t47
B copied mappings: 0 0 t41 t45 t43 t45 t45 0
A after B write: 0 t2 t6 t4 t6 t6 t46 t47
A small heap: 0 t1 t5 t3 t5 t5 t6 t7
A after heap release: 0 t1 t5 t3 t5 t5 0 0
A compute queue: 0 0 0 0 0 0 0 t7
A copy queue: 0 0 0 0 0 0 0 t7
texture quadrants: 0 0 0 51400 hash=6ee1cc033386d983
)";

// Summarises each 64KB tile of Bytes: zero, the fill pattern with its tile
// of origin, or mixed.
void tiles(Context &Ctx, const char *Name,
           const std::vector<unsigned char> &Bytes) {
  std::string Text = std::string(Name) + ":";
  for (size_t Offset = 0; Offset < Bytes.size(); Offset += Tile) {
    std::vector<std::uint32_t> Words(Tile / 4);
    std::memcpy(Words.data(), Bytes.data() + Offset, Tile);
    char Item[32];
    if (std::all_of(Words.begin(), Words.end(),
                    [](std::uint32_t W) { return W == 0; })) {
      Text += " 0";
      continue;
    }
    std::uint32_t First = Words[0];
    bool Linear = true;
    for (size_t I = 0; I < Words.size() && Linear; ++I)
      Linear = Words[I] == First + I;
    if (Linear)
      std::snprintf(Item, sizeof(Item), " t%x", First / UINT(Tile / 4));
    else
      std::snprintf(Item, sizeof(Item), " ?%x", First);
    Text += Item;
  }
  Ctx.line("%s", Text.c_str());
}

HRESULT exerciseMappings(Context &Ctx) {
  constexpr UINT Count = 8;
  const UINT64 Bytes = Count * Tile;
  std::vector<std::uint32_t> Pattern(Bytes / 4), Other(Bytes / 4);
  for (size_t I = 0; I < Pattern.size(); ++I) {
    Pattern[I] = UINT(I);
    Other[I] = 0x100000u + UINT(I);
  }
  ComPtr<ID3D12Resource> Fill, OtherFill;
  HRESULT Result = Ctx.upload(Pattern.data(), Bytes, Fill);
  if (SUCCEEDED(Result))
    Result = Ctx.upload(Other.data(), Bytes, OtherFill);
  ComPtr<ID3D12Heap> Heap, Small;
  if (SUCCEEDED(Result))
    Result = Ctx.heap(Count * Tile, Heap);
  ComPtr<ID3D12Resource> A, B;
  if (SUCCEEDED(Result))
    Result = check("Reserve A", Ctx.reserved(bufferDesc(Bytes),
                                             D3D12_RESOURCE_STATE_COMMON, A));
  if (SUCCEEDED(Result))
    Result = check("Reserve B", Ctx.reserved(bufferDesc(Bytes),
                                             D3D12_RESOURCE_STATE_COMMON, B));
  if (FAILED(Result))
    return Result;
  auto fill = [&](ID3D12Resource *Target, ID3D12Resource *Source) {
    return Ctx.run([&](ID3D12GraphicsCommandList *List) {
      List->CopyBufferRegion(Target, 0, Source, 0, Bytes);
    });
  };
  auto report = [&](const char *Name, ID3D12Resource *Source) {
    std::vector<unsigned char> Data;
    HRESULT Status = Ctx.fetch(Source, Bytes, Data);
    if (SUCCEEDED(Status))
      tiles(Ctx, Name, Data);
    return Status;
  };
  // Unmapped tiles read zero and discard writes.
  Result = report("A initial", A.Get());
  Ctx.map(A.Get(), 0, 4, Heap.Get(), 0);
  if (SUCCEEDED(Result))
    Result = fill(A.Get(), Fill.Get());
  if (SUCCEEDED(Result))
    Result = report("A half mapped", A.Get());
  // NULL, SKIP and REUSE_SINGLE_TILE ranges in one call over regions.
  if (SUCCEEDED(Result)) {
    D3D12_TILED_RESOURCE_COORDINATE Coords[2] = {{0, 0, 0, 0}, {4, 0, 0, 0}};
    D3D12_TILE_REGION_SIZE Sizes[2] = {{2, FALSE, 0, 0, 0},
                                       {4, FALSE, 0, 0, 0}};
    D3D12_TILE_RANGE_FLAGS Flags[4] = {
        D3D12_TILE_RANGE_FLAG_NULL, D3D12_TILE_RANGE_FLAG_SKIP,
        D3D12_TILE_RANGE_FLAG_REUSE_SINGLE_TILE, D3D12_TILE_RANGE_FLAG_NONE};
    UINT Offsets[4] = {0, 0, 2, 5};
    UINT Counts[4] = {1, 1, 2, 2};
    Ctx.Queue->UpdateTileMappings(A.Get(), 2, Coords, Sizes, Heap.Get(), 4,
                                  Flags, Offsets, Counts,
                                  D3D12_TILE_MAPPING_FLAG_NONE);
    Result = report("A ranges", A.Get());
  }
  // A write through one alias is visible through the other.
  if (SUCCEEDED(Result))
    Result = fill(A.Get(), OtherFill.Get());
  if (SUCCEEDED(Result))
    Result = report("A aliased write", A.Get());
  // CopyTileMappings shares A's heap tiles with B.
  if (SUCCEEDED(Result)) {
    D3D12_TILED_RESOURCE_COORDINATE Dst{2, 0, 0, 0}, Src{1, 0, 0, 0};
    D3D12_TILE_REGION_SIZE Size{5, FALSE, 0, 0, 0};
    Ctx.Queue->CopyTileMappings(B.Get(), &Dst, A.Get(), &Src, &Size,
                                D3D12_TILE_MAPPING_FLAG_NONE);
    Result = report("B copied mappings", B.Get());
  }
  if (SUCCEEDED(Result))
    Result = fill(B.Get(), Fill.Get());
  if (SUCCEEDED(Result))
    Result = report("A after B write", A.Get());
  // A heap released while mapped leaves its tiles unusable but harmless;
  // remapping restores them.
  if (SUCCEEDED(Result))
    Result = Ctx.heap(2 * Tile, Small);
  if (SUCCEEDED(Result)) {
    Ctx.map(A.Get(), 6, 2, Small.Get(), 0);
    Result = fill(A.Get(), Fill.Get());
  }
  if (SUCCEEDED(Result))
    Result = report("A small heap", A.Get());
  if (SUCCEEDED(Result)) {
    Small.Reset();
    Result = Ctx.wait(Ctx.Queue);
  }
  if (SUCCEEDED(Result)) {
    Ctx.map(A.Get(), 6, 2, nullptr, 0);
    Result = report("A after heap release", A.Get());
  }
  // Mappings from compute and copy queues order with their own work.
  for (auto Type :
       {D3D12_COMMAND_LIST_TYPE_COMPUTE, D3D12_COMMAND_LIST_TYPE_COPY}) {
    if (FAILED(Result))
      break;
    D3D12_COMMAND_QUEUE_DESC Desc{Type};
    ComPtr<ID3D12CommandQueue> Side;
    Result = check("Create queue",
                   Ctx.Device->CreateCommandQueue(&Desc, IID_PPV_ARGS(&Side)));
    if (FAILED(Result))
      break;
    Ctx.map(A.Get(), 0, Count, nullptr, 0, Side.Get());
    Ctx.map(A.Get(), 7, 1, Heap.Get(), 3, Side.Get());
    Result = Ctx.run(
        [&](ID3D12GraphicsCommandList *List) {
          List->CopyBufferRegion(A.Get(), 0, Fill.Get(), 0, Bytes);
        },
        Side.Get(), Type);
    if (SUCCEEDED(Result))
      Result = report(Type == D3D12_COMMAND_LIST_TYPE_COPY ? "A copy queue"
                                                           : "A compute queue",
                      A.Get());
  }
  // A 2D reserved texture whose odd tiles stay unmapped.
  ComPtr<ID3D12Resource> Texture;
  auto Desc = textureDesc(T2, DXGI_FORMAT_R32_UINT, 256, 256, 1, 1, Undefined);
  if (SUCCEEDED(Result))
    Result = check("Reserve texture",
                   Ctx.reserved(Desc, D3D12_RESOURCE_STATE_COPY_DEST, Texture));
  if (SUCCEEDED(Result)) {
    D3D12_TILED_RESOURCE_COORDINATE Coord{1, 1, 0, 0};
    D3D12_TILE_REGION_SIZE Box{1, TRUE, 1, 1, 1};
    D3D12_TILE_RANGE_FLAGS Flag = D3D12_TILE_RANGE_FLAG_NONE;
    UINT Offset = 4, One = 1;
    Ctx.map(Texture.Get(), 0, 1, Heap.Get(), 0);
    Ctx.Queue->UpdateTileMappings(Texture.Get(), 1, &Coord, &Box, Heap.Get(), 1,
                                  &Flag, &Offset, &One,
                                  D3D12_TILE_MAPPING_FLAG_NONE);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT Footprint{};
    UINT64 Total = 0;
    Ctx.Device->GetCopyableFootprints(&Desc, 0, 1, 0, &Footprint, nullptr,
                                      nullptr, &Total);
    ComPtr<ID3D12Resource> Back;
    Result = Ctx.readback(Total, Back);
    if (SUCCEEDED(Result))
      Result = Ctx.run([&](ID3D12GraphicsCommandList *List) {
        D3D12_TEXTURE_COPY_LOCATION Dst{
            Texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        D3D12_TEXTURE_COPY_LOCATION Src{
            Fill.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        Src.PlacedFootprint = Footprint;
        List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
        transition(List, Texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION Out{
            Back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        Out.PlacedFootprint = Footprint;
        List->CopyTextureRegion(&Out, 0, 0, 0, &Dst, nullptr);
      });
    std::vector<unsigned char> Data;
    if (SUCCEEDED(Result))
      Result = Ctx.read(Back.Get(), Total, Data);
    if (SUCCEEDED(Result)) {
      std::string Text = "texture quadrants:";
      for (UINT Y : {0u, 200u})
        for (UINT X : {0u, 200u}) {
          std::uint32_t Value = 0;
          std::memcpy(&Value,
                      Data.data() + Y * Footprint.Footprint.RowPitch + X * 4,
                      4);
          Text += " " + std::to_string(Value);
        }
      Ctx.line("%s hash=%016llx", Text.c_str(),
               static_cast<unsigned long long>(fnv(Data.data(), Data.size())));
    }
  }
  if (FAILED(Result))
    return Result;
  return finish("mappings", Ctx.Report, MappingsReport);
}

//===----------------------------------------------------------------------===//
// tiled-copy-tiles: D4 CopyTiles in both directions with null tiles.
//===----------------------------------------------------------------------===//

const char *CopyTilesReport = R"(buffer: t400 t401 0 t403
r32 256: t400 t401 0 t403
  texels 1000101 1004282 0 100e448 hash=c14f3bbfee866d83
r8 3d 128x64x64: t400 t401 0 0
rgba32 msaa4 128: t400 t401 0 t403
)";

HRESULT exerciseCopyTiles(Context &Ctx) {
  ComPtr<ID3D12Heap> Heap;
  HRESULT Result = Ctx.heap(16 * Tile, Heap);
  if (FAILED(Result))
    return Result;
  struct Case {
    const char *Name;
    D3D12_RESOURCE_DESC Desc;
  } Cases[] = {
      {"buffer", bufferDesc(4 * Tile)},
      {"r32 256",
       textureDesc(T2, DXGI_FORMAT_R32_UINT, 256, 256, 1, 1, Undefined)},
      {"r8 3d 128x64x64",
       textureDesc(T3, DXGI_FORMAT_R8_UINT, 128, 64, 64, 1, Undefined)},
      {"rgba32 msaa4 128", textureDesc(T2, DXGI_FORMAT_R32G32B32A32_UINT, 128,
                                       128, 1, 1, Undefined, 4, RT)},
  };
  std::vector<std::uint32_t> Pattern(4 * Tile / 4);
  for (size_t I = 0; I < Pattern.size(); ++I)
    Pattern[I] = 0x01000000u + UINT(I);
  ComPtr<ID3D12Resource> Linear, Back;
  Result = Ctx.upload(Pattern.data(), 4 * Tile, Linear);
  if (SUCCEEDED(Result))
    Result = Ctx.readback(4 * Tile, Back);
  UINT HeapOffset = 0;
  for (const Case &C : Cases) {
    if (FAILED(Result))
      break;
    ComPtr<ID3D12Resource> Resource;
    Result = check(C.Name,
                   Ctx.reserved(C.Desc, D3D12_RESOURCE_STATE_COMMON, Resource));
    if (FAILED(Result))
      break;
    // Tile 0 and 1 mapped, tile 2 null, tile 3 mapped; the default buffer
    // stages linear data.
    Ctx.map(Resource.Get(), 0, 2, Heap.Get(), HeapOffset);
    Ctx.map(Resource.Get(), 3, 1, Heap.Get(), HeapOffset + 3);
    HeapOffset += 4;
    ComPtr<ID3D12Resource> Staging;
    Result = Ctx.committed(D3D12_HEAP_TYPE_DEFAULT, bufferDesc(4 * Tile),
                           D3D12_RESOURCE_STATE_COPY_DEST, Staging);
    if (FAILED(Result))
      break;
    D3D12_TILED_RESOURCE_COORDINATE Start{};
    D3D12_TILE_REGION_SIZE Size{4, FALSE, 0, 0, 0};
    if (C.Desc.Dimension == T3) {
      // A box of two tiles in x and two in z.
      Start = {0, 0, 0, 0};
      Size = {4, TRUE, 2, 1, 2};
    }
    Result = Ctx.run([&](ID3D12GraphicsCommandList *List) {
      List->CopyBufferRegion(Staging.Get(), 0, Linear.Get(), 0, 4 * Tile);
      transition(List, Staging.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                 D3D12_RESOURCE_STATE_COPY_SOURCE);
      transition(List, Resource.Get(), D3D12_RESOURCE_STATE_COMMON,
                 D3D12_RESOURCE_STATE_COPY_DEST);
      List->CopyTiles(
          Resource.Get(), &Start, &Size, Staging.Get(), 0,
          D3D12_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE);
      transition(List, Resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                 D3D12_RESOURCE_STATE_COPY_SOURCE);
      transition(List, Staging.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                 D3D12_RESOURCE_STATE_COPY_DEST);
      List->CopyTiles(
          Resource.Get(), &Start, &Size, Staging.Get(), 0,
          D3D12_TILE_COPY_FLAG_SWIZZLED_TILED_RESOURCE_TO_LINEAR_BUFFER);
      transition(List, Staging.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                 D3D12_RESOURCE_STATE_COPY_SOURCE);
      List->CopyBufferRegion(Back.Get(), 0, Staging.Get(), 0, 4 * Tile);
      transition(List, Resource.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                 D3D12_RESOURCE_STATE_COMMON);
    });
    std::vector<unsigned char> Data;
    if (SUCCEEDED(Result))
      Result = Ctx.read(Back.Get(), 4 * Tile, Data);
    if (FAILED(Result))
      break;
    tiles(Ctx, C.Name, Data);
    // Texel (1, 2) of the first subresource after a tile round trip, read
    // with an ordinary copy.
    if (C.Desc.Dimension == T2 && C.Desc.SampleDesc.Count == 1) {
      D3D12_PLACED_SUBRESOURCE_FOOTPRINT Footprint{};
      UINT64 Total = 0;
      Ctx.Device->GetCopyableFootprints(&C.Desc, 0, 1, 0, &Footprint, nullptr,
                                        nullptr, &Total);
      ComPtr<ID3D12Resource> TexelBack;
      Result = Ctx.readback(Total, TexelBack);
      if (SUCCEEDED(Result))
        Result = Ctx.run([&](ID3D12GraphicsCommandList *List) {
          transition(List, Resource.Get(), D3D12_RESOURCE_STATE_COMMON,
                     D3D12_RESOURCE_STATE_COPY_SOURCE);
          D3D12_TEXTURE_COPY_LOCATION Src{
              Resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
          D3D12_TEXTURE_COPY_LOCATION Dst{
              TexelBack.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
          Dst.PlacedFootprint = Footprint;
          List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
        });
      if (SUCCEEDED(Result))
        Result = Ctx.read(TexelBack.Get(), Total, Data);
      if (FAILED(Result))
        break;
      std::uint32_t Values[4] = {};
      UINT Points[4][2] = {{1, 2}, {130, 5}, {7, 129}, {200, 200}};
      for (int I = 0; I < 4; ++I)
        std::memcpy(&Values[I],
                    Data.data() + Points[I][1] * Footprint.Footprint.RowPitch +
                        Points[I][0] * 4,
                    4);
      Ctx.line("  texels %x %x %x %x hash=%016llx", Values[0], Values[1],
               Values[2], Values[3],
               static_cast<unsigned long long>(fnv(Data.data(), Data.size())));
    }
  }
  if (FAILED(Result))
    return Result;
  return finish("copy-tiles", Ctx.Report, CopyTilesReport);
}

//===----------------------------------------------------------------------===//
// tiled-swizzle: D6 CPU access to 64KB layouts through WriteToSubresource
// and ReadFromSubresource on a CPU-visible custom heap.
//===----------------------------------------------------------------------===//

const char *SwizzleReport = R"(standard r32 300x200 mips: create=0x00000000
  roundtrip=1 read=0024bac75942833b heap=a05d57d19aee0683 gpu=60a59712c96b8eeb
standard rgba8 3d 40x40x20: create=0x00000000
  roundtrip=1 read=bbbc19f5e1c84883 heap=e45d7215c0880bc3 gpu=e880bfb011dd6d03
standard r16 128 array2: create=0x00000000
  roundtrip=1 read=83421e710dd99783 heap=357bd783d416a383 gpu=83421e710dd99783
standard bc1 256: create=0x00000000
  roundtrip=1 read=edda9a1129c4cb83 heap=ebfd822d4e30b383 gpu=edda9a1129c4cb83
undefined r32 200x100: create=0x00000000
  roundtrip=1 read=7093d581afdedc03 heap=d58625ef72be3203 gpu=89b4a71a58ac4383
)";

HRESULT exerciseSwizzle(Context &Ctx) {
  struct Case {
    const char *Name;
    D3D12_RESOURCE_DESC Desc;
  } Cases[] = {
      {"standard r32 300x200 mips",
       textureDesc(T2, DXGI_FORMAT_R32_UINT, 300, 200, 1, 3, Standard)},
      {"standard rgba8 3d 40x40x20",
       textureDesc(T3, DXGI_FORMAT_R8G8B8A8_UINT, 40, 40, 20, 1, Standard)},
      {"standard r16 128 array2",
       textureDesc(T2, DXGI_FORMAT_R16_UINT, 128, 128, 2, 1, Standard)},
      {"standard bc1 256",
       textureDesc(T2, DXGI_FORMAT_BC1_UNORM, 256, 256, 1, 1, Standard)},
      {"undefined r32 200x100",
       textureDesc(T2, DXGI_FORMAT_R32_UINT, 200, 100, 1, 1, Undefined)},
  };
  for (const Case &C : Cases) {
    D3D12_RESOURCE_ALLOCATION_INFO Info =
        Ctx.Device->GetResourceAllocationInfo(0, 1, &C.Desc);
    D3D12_HEAP_DESC HeapDesc{};
    HeapDesc.SizeInBytes = (Info.SizeInBytes + Tile - 1) & ~(Tile - 1);
    HeapDesc.Properties.Type = D3D12_HEAP_TYPE_CUSTOM;
    HeapDesc.Properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
    HeapDesc.Properties.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
    HeapDesc.Alignment = Tile;
    ComPtr<ID3D12Heap> Heap;
    HRESULT Result =
        check("Create custom heap",
              Ctx.Device->CreateHeap(&HeapDesc, IID_PPV_ARGS(&Heap)));
    ComPtr<ID3D12Resource> Texture, Alias;
    if (SUCCEEDED(Result))
      Result = Ctx.Device->CreatePlacedResource(
          Heap.Get(), 0, &C.Desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
          IID_PPV_ARGS(&Texture));
    Ctx.line("%s: create=0x%08lx", C.Name, static_cast<unsigned long>(Result));
    if (FAILED(Result))
      continue;
    auto BufferDesc = bufferDesc(HeapDesc.SizeInBytes);
    Result = check("Place custom alias",
                   Ctx.Device->CreatePlacedResource(
                       Heap.Get(), 0, &BufferDesc, D3D12_RESOURCE_STATE_COMMON,
                       nullptr, IID_PPV_ARGS(&Alias)));
    // Stock WARP recycles heap memory; zero it so bytes outside the texels
    // compare equal.
    void *Mapped = nullptr;
    if (SUCCEEDED(Result))
      Result = check("Map custom alias", Alias->Map(0, nullptr, &Mapped));
    if (FAILED(Result))
      return Result;
    std::memset(Mapped, 0, HeapDesc.SizeInBytes);
    Alias->Unmap(0, nullptr);
    UINT Subresources = C.Desc.MipLevels *
                        (C.Desc.Dimension == T3 ? 1 : C.Desc.DepthOrArraySize);
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> Footprints(Subresources);
    std::vector<UINT> Rows(Subresources);
    std::vector<UINT64> RowBytes(Subresources);
    UINT64 Total = 0;
    Ctx.Device->GetCopyableFootprints(&C.Desc, 0, Subresources, 0,
                                      Footprints.data(), Rows.data(),
                                      RowBytes.data(), &Total);
    std::uint64_t ReadHash = 1469598103934665603ull;
    bool RoundTrip = true;
    for (UINT S = 0; S < Subresources && SUCCEEDED(Result); ++S) {
      const auto &F = Footprints[S].Footprint;
      UINT RowPitch = UINT(RowBytes[S]);
      UINT DepthPitch = RowPitch * Rows[S];
      std::vector<unsigned char> Data(UINT64(DepthPitch) * F.Depth);
      for (size_t I = 0; I < Data.size(); ++I)
        Data[I] =
            static_cast<unsigned char>((I * 7 + S * 13 + (I >> 8)) & 0xff);
      Result = check("Map texture", Texture->Map(S, nullptr, nullptr));
      if (SUCCEEDED(Result))
        Result = check("WriteToSubresource",
                       Texture->WriteToSubresource(S, nullptr, Data.data(),
                                                   RowPitch, DepthPitch));
      std::vector<unsigned char> Read(Data.size(), 0xcd);
      if (SUCCEEDED(Result))
        Result = check("ReadFromSubresource",
                       Texture->ReadFromSubresource(Read.data(), RowPitch,
                                                    DepthPitch, S, nullptr));
      Texture->Unmap(S, nullptr);
      RoundTrip = RoundTrip && Read == Data;
      ReadHash = fnv(Read.data(), Read.size(), ReadHash);
    }
    if (FAILED(Result))
      return Result;
    // The heap bytes, then every texel through an ordinary GPU copy.
    std::vector<unsigned char> HeapBytes, Texels;
    Result = Ctx.fetch(Alias.Get(), HeapDesc.SizeInBytes, HeapBytes);
    ComPtr<ID3D12Resource> Back;
    if (SUCCEEDED(Result))
      Result = Ctx.readback(Total, Back);
    if (SUCCEEDED(Result))
      Result = Ctx.run([&](ID3D12GraphicsCommandList *List) {
        aliasing(List);
        for (UINT S = 0; S < Subresources; ++S) {
          D3D12_TEXTURE_COPY_LOCATION Src{
              Texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
          Src.SubresourceIndex = S;
          D3D12_TEXTURE_COPY_LOCATION Dst{
              Back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
          Dst.PlacedFootprint = Footprints[S];
          List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
        }
      });
    if (SUCCEEDED(Result))
      Result = Ctx.read(Back.Get(), Total, Texels);
    if (FAILED(Result))
      return Result;
    Ctx.line(
        "  roundtrip=%d read=%016llx heap=%016llx gpu=%016llx",
        RoundTrip ? 1 : 0, static_cast<unsigned long long>(ReadHash),
        static_cast<unsigned long long>(
            fnv(HeapBytes.data(), HeapBytes.size())),
        static_cast<unsigned long long>(fnv(Texels.data(), Texels.size())));
  }
  return finish("swizzle", Ctx.Report, SwizzleReport);
}

//===----------------------------------------------------------------------===//
// tiled-msaa: D7 64KB multisample textures, reserved and placed, cleared
// and resolved; their stored layout is read through an aliasing buffer.
//===----------------------------------------------------------------------===//

const char *MsaaReport =
    R"(placed msaa4: create=0x00000000 size=262144 align=65536
  head: ff20df00 ff20df00 ff20df00 ff20df00 ff20df00 ff20df00 ff20df00 ff20df00 ff20df00 ffbf8040 ffbf8040 ffbf8040 ffbf8040 ffbf8040 ffbf8040 ffbf8040
  resolved=c902ece31123cc29 stored=6fac379b6708ebc3
reserved msaa4: create=0x00000000 size=262144 align=65536
  head: ff20df00 ff20df00 ff20df00 ff20df00 ff20df00 ff20df00 ff20df00 ff20df00 ff20df00 ffbf8040 ffbf8040 ffbf8040 ffbf8040 ffbf8040 ff20df00 ff20df00
  resolved=c902ece31123cc29 stored=d6f5e6071f94d7c3
msaa layout r8 x2 unknown: 4096,4096,4096,4096,4096,4096,4096,4096 hash=6267e8d054c0cb00
msaa layout r8 x2 unknown64kb: 64,64,64,64,64,64,64,64 hash=6267e8d054c0cb00
msaa layout r8 x2 undefined: -,-,-,-,-,-,-,- hash=f6905e9b7314b228
msaa layout r8 x4 unknown: 4096,4096,4096,4096,4096,4096,4096,4096 hash=dcb769d2e35d7328
msaa layout r8 x4 unknown64kb: 64,64,64,64,64,64,64,64 hash=dcb769d2e35d7328
msaa layout r8 x4 undefined: 64,-,64,-,64,-,64,- hash=c3d961c8a794c668
msaa layout r8 x8 unknown: 4096,4096,4096,4096,4096,4096,4096,4096 hash=f2bca8e8780651a8
msaa layout r8 x8 unknown64kb: 64,64,64,64,64,64,64,64 hash=f2bca8e8780651a8
msaa layout r8 x8 undefined: -,-,-,-,-,-,-,- hash=f6905e9b7314b228
msaa layout r8 x16 unknown: 4096,4096,4096,4096,4096,4096,4096,4096 hash=399c6e0b48750e28
msaa layout r8 x16 unknown64kb: 64,64,64,64,64,64,64,64 hash=399c6e0b48750e28
msaa layout r8 x16 undefined: -,-,-,-,-,-,-,- hash=f6905e9b7314b228
msaa layout r16 x2 unknown: 4096,4096,4096,4096,4096,4096,4096,4096 hash=5d995e3f3a10f100
msaa layout r16 x2 unknown64kb: 64,64,64,64,64,64,64,64 hash=5d995e3f3a10f100
msaa layout r16 x2 undefined: -,-,-,-,-,-,-,- hash=f6905e9b7314b228
msaa layout r16 x4 unknown: 4096,4096,4096,4096,4096,4096,4096,4096 hash=a055ae2e8ad7df68
msaa layout r16 x4 unknown64kb: 64,64,64,64,64,64,64,64 hash=a055ae2e8ad7df68
msaa layout r16 x4 undefined: 64,-,64,-,64,-,64,- hash=dc5b17be072e0ff8
msaa layout r16 x8 unknown: 4096,4096,4096,4096,4096,4096,4096,4096 hash=62334b3b9526c0e8
msaa layout r16 x8 unknown64kb: 64,64,64,64,64,64,64,64 hash=62334b3b9526c0e8
msaa layout r16 x8 undefined: -,-,-,-,-,-,-,- hash=f6905e9b7314b228
msaa layout r16 x16 unknown: 4096,4096,4096,4096,4096,4096,4096,4096 hash=a92181f0c9f9e668
msaa layout r16 x16 unknown64kb: 64,64,64,64,64,64,64,128 hash=a92181f0c9f9e668
msaa layout r16 x16 undefined: -,-,-,-,-,-,-,- hash=f6905e9b7314b228
msaa layout r32 x2 unknown: 4096,4096,4096,4096,4096,4096,4096,4096 hash=5d995e3f3a10f100
msaa layout r32 x2 unknown64kb: 64,64,64,64,64,64,64,64 hash=5d995e3f3a10f100
msaa layout r32 x2 undefined: -,-,-,-,-,-,-,- hash=f6905e9b7314b228
msaa layout r32 x4 unknown: 4096,4096,4096,4096,4096,4096,4096,4096 hash=a055ae2e8ad7df68
msaa layout r32 x4 unknown64kb: 64,64,64,64,64,64,64,64 hash=a055ae2e8ad7df68
msaa layout r32 x4 undefined: 64,-,64,-,64,-,128,- hash=dc5b17be072e0ff8
msaa layout r32 x8 unknown: 4096,4096,4096,4096,4096,4096,4096,4096 hash=62334b3b9526c0e8
msaa layout r32 x8 unknown64kb: 64,64,64,64,64,64,64,128 hash=62334b3b9526c0e8
msaa layout r32 x8 undefined: -,-,-,-,-,-,-,- hash=f6905e9b7314b228
msaa layout r32 x16 unknown: 4096,4096,4096,4096,4096,4096,4096,4096 hash=a92181f0c9f9e668
msaa layout r32 x16 unknown64kb: 64,64,64,64,64,64,64,192 hash=a92181f0c9f9e668
msaa layout r32 x16 undefined: -,-,-,-,-,-,-,- hash=f6905e9b7314b228
msaa layout rg32 x2 unknown: 4096,4096,4096,4096,4096,4096,4096,4096 hash=5d995e3f3a10f100
msaa layout rg32 x2 unknown64kb: 64,64,64,64,64,64,64,64 hash=5d995e3f3a10f100
msaa layout rg32 x2 undefined: -,-,-,-,-,-,-,- hash=f6905e9b7314b228
msaa layout rg32 x4 unknown: 4096,4096,4096,4096,4096,4096,4096,4096 hash=a055ae2e8ad7df68
msaa layout rg32 x4 unknown64kb: 64,64,64,64,64,64,64,128 hash=a055ae2e8ad7df68
msaa layout rg32 x4 undefined: 64,-,64,-,64,-,128,- hash=dc5b17be072e0ff8
msaa layout rg32 x8 unknown: 4096,4096,4096,4096,4096,4096,4096,4096 hash=62334b3b9526c0e8
msaa layout rg32 x8 unknown64kb: 64,64,64,64,64,64,64,192 hash=62334b3b9526c0e8
msaa layout rg32 x8 undefined: -,-,-,-,-,-,-,- hash=f6905e9b7314b228
msaa layout rg32 x16 unknown: 4096,4096,4096,4096,4096,4096,4096,4096 hash=a92181f0c9f9e668
msaa layout rg32 x16 unknown64kb: 64,64,64,64,64,64,128,384 hash=a92181f0c9f9e668
msaa layout rg32 x16 undefined: -,-,-,-,-,-,-,- hash=f6905e9b7314b228
msaa layout rgba32 x2 unknown: 4096,4096,4096,4096,4096,4096,4096,4096 hash=5d995e3f3a10f100
msaa layout rgba32 x2 unknown64kb: 64,64,64,64,64,64,64,128 hash=5d995e3f3a10f100
msaa layout rgba32 x2 undefined: -,-,-,-,-,-,-,- hash=f6905e9b7314b228
msaa layout rgba32 x4 unknown: 4096,4096,4096,4096,4096,4096,4096,4096 hash=a055ae2e8ad7df68
msaa layout rgba32 x4 unknown64kb: 64,64,64,64,64,64,64,192 hash=a055ae2e8ad7df68
msaa layout rgba32 x4 undefined: 64,-,64,-,128,-,256,- hash=dc5b17be072e0ff8
msaa layout rgba32 x8 unknown: 4096,4096,4096,4096,4096,4096,4096,4096 hash=62334b3b9526c0e8
msaa layout rgba32 x8 unknown64kb: 64,64,64,64,64,64,128,384 hash=62334b3b9526c0e8
msaa layout rgba32 x8 undefined: -,-,-,-,-,-,-,- hash=f6905e9b7314b228
msaa layout rgba32 x16 unknown: 4096,4096,4096,4096,4096,4096,4096,4096 hash=a92181f0c9f9e668
msaa layout rgba32 x16 unknown64kb: 64,64,64,64,64,128,256,768 hash=a92181f0c9f9e668
msaa layout rgba32 x16 undefined: -,-,-,-,-,-,-,- hash=f6905e9b7314b228
)";

HRESULT msaaLayouts(Context &Ctx);

HRESULT exerciseMsaa(Context &Ctx) {
  ComPtr<ID3D12DescriptorHeap> Targets;
  D3D12_DESCRIPTOR_HEAP_DESC TargetDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  HRESULT Result = check(
      "Create RTV heap",
      Ctx.Device->CreateDescriptorHeap(&TargetDesc, IID_PPV_ARGS(&Targets)));
  if (FAILED(Result))
    return Result;
  for (bool Reserved : {false, true}) {
    auto Desc = textureDesc(T2, DXGI_FORMAT_R8G8B8A8_UNORM, 128, 128, 1, 1,
                            Undefined, 4, RT);
    Desc.Alignment = Reserved ? 0 : Tile;
    D3D12_RESOURCE_ALLOCATION_INFO Info =
        Ctx.Device->GetResourceAllocationInfo(0, 1, &Desc);
    UINT64 HeapBytes = (Info.SizeInBytes + Tile - 1) & ~(Tile - 1);
    ComPtr<ID3D12Heap> Heap;
    Result = Ctx.heap(HeapBytes, Heap);
    ComPtr<ID3D12Resource> Texture, Alias, Resolved, Back, Raw;
    if (SUCCEEDED(Result)) {
      if (Reserved)
        Result =
            Ctx.reserved(Desc, D3D12_RESOURCE_STATE_RENDER_TARGET, Texture);
      else
        Result = Ctx.Device->CreatePlacedResource(
            Heap.Get(), 0, &Desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
            IID_PPV_ARGS(&Texture));
    }
    Ctx.line("%s msaa4: create=0x%08lx size=%llu align=%llu",
             Reserved ? "reserved" : "placed",
             static_cast<unsigned long>(Result), Info.SizeInBytes,
             Info.Alignment);
    if (FAILED(Result))
      return Result;
    if (Reserved)
      Ctx.map(Texture.Get(), 0, UINT(HeapBytes / Tile), Heap.Get(), 0);
    auto BufferDesc = bufferDesc(HeapBytes);
    Result = Ctx.Device->CreatePlacedResource(Heap.Get(), 0, &BufferDesc,
                                              D3D12_RESOURCE_STATE_COPY_SOURCE,
                                              nullptr, IID_PPV_ARGS(&Alias));
    auto Single = textureDesc(T2, DXGI_FORMAT_R8G8B8A8_UNORM, 128, 128, 1, 1,
                              D3D12_TEXTURE_LAYOUT_UNKNOWN);
    if (SUCCEEDED(Result))
      Result = Ctx.committed(D3D12_HEAP_TYPE_DEFAULT, Single,
                             D3D12_RESOURCE_STATE_RESOLVE_DEST, Resolved);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT Footprint{};
    UINT64 Total = 0;
    Ctx.Device->GetCopyableFootprints(&Single, 0, 1, 0, &Footprint, nullptr,
                                      nullptr, &Total);
    if (SUCCEEDED(Result))
      Result = Ctx.readback(Total, Back);
    if (SUCCEEDED(Result))
      Result = Ctx.readback(HeapBytes, Raw);
    if (FAILED(Result))
      return Result;
    auto Handle = Targets->GetCPUDescriptorHandleForHeapStart();
    Ctx.Device->CreateRenderTargetView(Texture.Get(), nullptr, Handle);
    Result = Ctx.run([&](ID3D12GraphicsCommandList *List) {
      const float Base[4] = {0.25f, 0.5f, 0.75f, 1.0f};
      List->ClearRenderTargetView(Handle, Base, 0, nullptr);
      // Rectangles give each region a distinct value.
      for (UINT I = 0; I < 6; ++I) {
        const float Color[4] = {float(I) / 8, float(7 - I) / 8, 0.125f, 1};
        D3D12_RECT Rect{LONG(I * 13), LONG(I * 7), LONG(I * 13 + 40),
                        LONG(I * 19 + 30)};
        List->ClearRenderTargetView(Handle, Color, 1, &Rect);
      }
      transition(List, Texture.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                 D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
      List->ResolveSubresource(Resolved.Get(), 0, Texture.Get(), 0,
                               DXGI_FORMAT_R8G8B8A8_UNORM);
      transition(List, Resolved.Get(), D3D12_RESOURCE_STATE_RESOLVE_DEST,
                 D3D12_RESOURCE_STATE_COPY_SOURCE);
      D3D12_TEXTURE_COPY_LOCATION Src{
          Resolved.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      D3D12_TEXTURE_COPY_LOCATION Dst{Back.Get(),
                                      D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      Dst.PlacedFootprint = Footprint;
      List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
      aliasing(List);
      List->CopyBufferRegion(Raw.Get(), 0, Alias.Get(), 0, HeapBytes);
    });
    std::vector<unsigned char> Texels, Bytes;
    if (SUCCEEDED(Result))
      Result = Ctx.read(Back.Get(), Total, Texels);
    if (SUCCEEDED(Result))
      Result = Ctx.read(Raw.Get(), HeapBytes, Bytes);
    if (FAILED(Result))
      return Result;
    // The stored layout's samples and pixels: offsets of the first bytes.
    std::string Head = "  head:";
    for (UINT I = 0; I < 16; ++I) {
      char Text[16];
      std::snprintf(
          Text, sizeof(Text), " %08x",
          *reinterpret_cast<const std::uint32_t *>(Bytes.data() + I * 4 * 37));
      Head += Text;
    }
    Ctx.line("%s", Head.c_str());
    Ctx.line("  resolved=%016llx stored=%016llx",
             static_cast<unsigned long long>(fnv(Texels.data(), Texels.size())),
             static_cast<unsigned long long>(fnv(Bytes.data(), Bytes.size())));
  }
  Result = msaaLayouts(Ctx);
  if (FAILED(Result))
    return Result;
  D3D12_FEATURE_DATA_D3D12_OPTIONS O{};
  Result = check("CheckFeatureSupport",
                 Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS,
                                                 &O, sizeof(O)));
  if (FAILED(Result))
    return Result;
  std::string Want = MsaaReport;
  if (O.TiledResourcesTier >= D3D12_TILED_RESOURCES_TIER_4) {
    // Tier 4 admits 4x multisample arrays in the undefined swizzle. Each
    // slice takes its single-slice size, and the element maps are those of
    // the unknown layout.
    const std::pair<const char *, const char *> Arrays[] = {
        {"msaa layout r8 x4 undefined: 64,-,64,-,64,-,64,- "
         "hash=c3d961c8a794c668",
         "msaa layout r8 x4 undefined: 64,192,64,192,64,192,64,192 "
         "hash=dcb769d2e35d7328"},
        {"msaa layout r16 x4 undefined: 64,-,64,-,64,-,64,- "
         "hash=dc5b17be072e0ff8",
         "msaa layout r16 x4 undefined: 64,192,64,192,64,192,64,192 "
         "hash=a055ae2e8ad7df68"},
        {"msaa layout r32 x4 undefined: 64,-,64,-,64,-,128,- "
         "hash=dc5b17be072e0ff8",
         "msaa layout r32 x4 undefined: 64,192,64,192,64,192,128,384 "
         "hash=a055ae2e8ad7df68"},
        {"msaa layout rg32 x4 undefined: 64,-,64,-,64,-,128,- "
         "hash=dc5b17be072e0ff8",
         "msaa layout rg32 x4 undefined: 64,192,64,192,64,192,128,384 "
         "hash=a055ae2e8ad7df68"},
        {"msaa layout rgba32 x4 undefined: 64,-,64,-,128,-,256,- "
         "hash=dc5b17be072e0ff8",
         "msaa layout rgba32 x4 undefined: 64,192,64,192,128,384,256,768 "
         "hash=a055ae2e8ad7df68"}};
    for (auto [Refused, Admitted] : Arrays)
      Want.replace(Want.find(Refused), std::strlen(Refused), Admitted);
  }
  return finish("msaa", Ctx.Report, Want.c_str());
}

//===----------------------------------------------------------------------===//
// tiled-shader: D5 residency feedback, MinLOD clamps and min/max reduction
// samplers through shaders reading and writing reserved resources.
//===----------------------------------------------------------------------===//

// The report records the status only for accesses whose tiles are all mapped;
// values are recorded everywhere. tiled-residency checks statuses that touch
// null tiles.
const char *ShaderReport = R"(buffer fill+read:
  tile0: values=6e8388ac23108783 mapped=16384/16384
  tile1: values=fe72814514a90383
  tile2: values=2c41d8ab6b178f83 mapped=16384/16384
  tile3: values=fe72814514a90383
texture write+load:
  tile(0,0): values=4dd71f0833e03183 mapped=16384/16384
  tile(1,0): values=6e3229ee66b0dd83 mapped=16384/16384
  tile(0,1): values=fe72814514a90383
  tile(1,1): values=bb63787f91056d83 mapped=16384/16384
  mip1: values=fe72814514a90383
volume copy+load:
  tile(0,0,0): values=2a659a5c13e4af83 mapped=16384/16384
  tile(1,0,0): values=fe72814514a90383
  tile(0,1,0): values=9255a30a8da49783 mapped=16384/16384
  tile(1,1,0): values=fe72814514a90383
  tile(0,0,1): values=57822d6f4518c983 mapped=16384/16384
  tile(1,0,1): values=fe72814514a90383
  tile(0,1,1): values=4912334c9a486d83 mapped=16384/16384
  tile(1,1,1): values=fe72814514a90383
mipped rgba8: tiles=12 standard=9 packed=0/0
sample level:
  lod 0.0: c0=3d808081,3f800000,00000000,3f800000/1 c7=3d808081,3f800000,00000000,3f800000/1 c63=00000000,00000000,00000000,00000000
  lod 1.0: c0=3e048485,3f63e3e4,3de0e0e1,3f800000/1 c7=3e048485,3f63e3e4,3de0e0e1,3f800000/1 c63=3e048485,3f63e3e4,3de0e0e1,3f800000/1
  lod 2.6: c0=3e868687,3f2babac,3ea8a8a9,3f800000/1 c7=3e868687,3f2babac,3ea8a8a9,3f800000/1 c63=3e868687,3f2babac,3ea8a8a9,3f800000/1
  lod 8.0: c0=3f189899,3df8f8f9,3f60e0e1,3f800000/1 c7=3f189899,3df8f8f9,3f60e0e1,3f800000/1 c63=3f189899,3df8f8f9,3f60e0e1,3f800000/1
clamps (red/green of pixel 0, status):
  plain: 0.329412 0.560784 1
  sample clamp 2: 0.329412 0.560784 1
  sample clamp 6: 0.462745 0.341176 1
  sample clamp 5.5: 0.462745 0.341176 1
  view clamp 6: 0.462745 0.341176 1
  view clamp 3: 0.329412 0.560784 1
  view mip 1 clamp 6: 0.462745 0.341176 1
  view clamp 6 sample clamp 7: 0.529412 0.231373 1
reduction samplers:
  minimum: 7dab23c886ba0a39
  maximum: 429aff746efe2209
  minimum point: 2e3c8fd9d6fb51b0
)";

// Root constants b0, then tables t0-t3, u0-u2 and s0.
struct Shaders {
  Context &Ctx;
  ComPtr<ID3D12RootSignature> Root;
  ComPtr<ID3D12DescriptorHeap> Views, Samplers;
  ComPtr<ID3D12Resource> Out;
  std::map<std::wstring, ComPtr<ID3D12PipelineState>> Pipelines;
  UINT ViewSize = 0;
  static constexpr UINT64 OutBytes = 1 << 20;

  explicit Shaders(Context &Ctx) : Ctx(Ctx) {}

  HRESULT shader(const wchar_t *Entry, D3D12_SHADER_BYTECODE &Code) {
    if (Ctx.Legacy)
      return compile(Entry, Code);
    std::wstring Path = Ctx.Prefix + L"-" + Entry + L".dxil";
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
    Ctx.Blobs.push_back(std::move(Bytes));
    Code = {Ctx.Blobs.back().data(), Ctx.Blobs.back().size()};
    return Code.BytecodeLength ? S_OK : check("Read shader", E_FAIL);
  }

  // Compiles compute entry Entry of the PREFIX source to DXBC.
  HRESULT compile(const wchar_t *Entry, D3D12_SHADER_BYTECODE &Code) {
    std::string Narrow;
    for (const wchar_t *C = Entry; *C; ++C)
      Narrow.push_back(char(*C));
    ComPtr<ID3DBlob> Blob, Errors;
    HRESULT Result =
        D3DCompileFromFile(Ctx.Prefix.c_str(), nullptr, nullptr, Narrow.c_str(),
                           "cs_5_0", 0, 0, &Blob, &Errors);
    if (FAILED(Result)) {
      if (Errors)
        std::fprintf(stderr, "%s\n",
                     static_cast<const char *>(Errors->GetBufferPointer()));
      return check("D3DCompileFromFile", Result);
    }
    auto *Bytes = static_cast<const unsigned char *>(Blob->GetBufferPointer());
    Ctx.Blobs.emplace_back(Bytes, Bytes + Blob->GetBufferSize());
    Code = {Ctx.Blobs.back().data(), Ctx.Blobs.back().size()};
    return S_OK;
  }

  HRESULT init() {
    D3D12_DESCRIPTOR_RANGE Ranges[3] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0, 0, 4},
        {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 0, 0, 0}};
    D3D12_ROOT_PARAMETER Params[4]{};
    Params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    Params[0].Constants = {0, 0, 8};
    Params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    Params[1].DescriptorTable = {2, Ranges};
    Params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    Params[2].DescriptorTable = {1, Ranges + 2};
    for (auto &Param : Params)
      Param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC Desc{3, Params};
    ComPtr<ID3DBlob> Blob, Error;
    HRESULT Result =
        check("Serialize tiled root",
              D3D12SerializeRootSignature(&Desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                          &Blob, &Error));
    if (SUCCEEDED(Result))
      Result = check("Create tiled root",
                     Ctx.Device->CreateRootSignature(
                         0, Blob->GetBufferPointer(), Blob->GetBufferSize(),
                         IID_PPV_ARGS(&Root)));
    D3D12_DESCRIPTOR_HEAP_DESC ViewDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 7,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    D3D12_DESCRIPTOR_HEAP_DESC SamplerDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    if (SUCCEEDED(Result))
      Result = check("Create view heap", Ctx.Device->CreateDescriptorHeap(
                                             &ViewDesc, IID_PPV_ARGS(&Views)));
    if (SUCCEEDED(Result))
      Result = check("Create sampler heap",
                     Ctx.Device->CreateDescriptorHeap(&SamplerDesc,
                                                      IID_PPV_ARGS(&Samplers)));
    if (FAILED(Result))
      return Result;
    ViewSize = Ctx.Device->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto Buffer = bufferDesc(OutBytes);
    Buffer.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    Result = Ctx.committed(D3D12_HEAP_TYPE_DEFAULT, Buffer,
                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS, Out);
    if (FAILED(Result))
      return Result;
    // Null views in every slot, then the output buffer at u1.
    rawSRV(nullptr, 0, 4);
    textureSRV(nullptr, 1, DXGI_FORMAT_R32_UINT);
    textureSRV(nullptr, 2, DXGI_FORMAT_R8G8B8A8_UNORM);
    volumeSRV(nullptr, 3);
    rawUAV(nullptr, 4, 4);
    rawUAV(Out.Get(), 5, OutBytes);
    textureUAV(nullptr, 6);
    sampler(D3D12_FILTER_MIN_MAG_MIP_POINT);
    return S_OK;
  }

  D3D12_CPU_DESCRIPTOR_HANDLE slot(UINT Index) {
    auto Handle = Views->GetCPUDescriptorHandleForHeapStart();
    Handle.ptr += SIZE_T(Index) * ViewSize;
    return Handle;
  }

  void rawSRV(ID3D12Resource *Resource, UINT Slot, UINT64 Bytes,
              UINT64 FirstByte = 0) {
    D3D12_SHADER_RESOURCE_VIEW_DESC Desc{};
    Desc.Format = DXGI_FORMAT_R32_TYPELESS;
    Desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    Desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    Desc.Buffer.FirstElement = FirstByte / 4;
    Desc.Buffer.NumElements = UINT(Bytes / 4);
    Desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    Ctx.Device->CreateShaderResourceView(Resource, &Desc, slot(Slot));
  }

  // A typed R32_UINT view when Stride is 0, else a structured one.
  void bufferSRV(ID3D12Resource *Resource, UINT Slot, UINT Elements,
                 UINT Stride) {
    D3D12_SHADER_RESOURCE_VIEW_DESC Desc{};
    Desc.Format = Stride ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_UINT;
    Desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    Desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    Desc.Buffer.NumElements = Elements;
    Desc.Buffer.StructureByteStride = Stride;
    Ctx.Device->CreateShaderResourceView(Resource, &Desc, slot(Slot));
  }

  void textureSRV(ID3D12Resource *Resource, UINT Slot, DXGI_FORMAT Format,
                  UINT MostDetailed = 0, float Clamp = 0) {
    D3D12_SHADER_RESOURCE_VIEW_DESC Desc{};
    Desc.Format = Format;
    Desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    Desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    Desc.Texture2D.MostDetailedMip = MostDetailed;
    Desc.Texture2D.MipLevels = UINT(-1);
    Desc.Texture2D.ResourceMinLODClamp = Clamp;
    Ctx.Device->CreateShaderResourceView(Resource, &Desc, slot(Slot));
  }

  void volumeSRV(ID3D12Resource *Resource, UINT Slot) {
    D3D12_SHADER_RESOURCE_VIEW_DESC Desc{};
    Desc.Format = DXGI_FORMAT_R32_UINT;
    Desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
    Desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    Desc.Texture3D.MipLevels = UINT(-1);
    Ctx.Device->CreateShaderResourceView(Resource, &Desc, slot(Slot));
  }

  void rawUAV(ID3D12Resource *Resource, UINT Slot, UINT64 Bytes) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC Desc{};
    Desc.Format = DXGI_FORMAT_R32_TYPELESS;
    Desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    Desc.Buffer.NumElements = UINT(Bytes / 4);
    Desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    Ctx.Device->CreateUnorderedAccessView(Resource, nullptr, &Desc, slot(Slot));
  }

  void textureUAV(ID3D12Resource *Resource, UINT Slot) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC Desc{};
    Desc.Format = DXGI_FORMAT_R32_UINT;
    Desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    Ctx.Device->CreateUnorderedAccessView(Resource, nullptr, &Desc, slot(Slot));
  }

  void sampler(D3D12_FILTER Filter, UINT Anisotropy = 1,
               D3D12_COMPARISON_FUNC Compare = D3D12_COMPARISON_FUNC_NEVER) {
    D3D12_SAMPLER_DESC Desc{};
    Desc.Filter = Filter;
    Desc.AddressU = Desc.AddressV = Desc.AddressW =
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    Desc.MaxAnisotropy = Anisotropy;
    Desc.ComparisonFunc = Compare;
    Desc.MaxLOD = D3D12_FLOAT32_MAX;
    Ctx.Device->CreateSampler(&Desc,
                              Samplers->GetCPUDescriptorHandleForHeapStart());
  }

  void bind(ID3D12GraphicsCommandList *List, bool Compute,
            const std::array<std::uint32_t, 8> &Constants) {
    ID3D12DescriptorHeap *Heaps[] = {Views.Get(), Samplers.Get()};
    List->SetDescriptorHeaps(2, Heaps);
    if (Compute) {
      List->SetComputeRootSignature(Root.Get());
      List->SetComputeRoot32BitConstants(0, 8, Constants.data(), 0);
      List->SetComputeRootDescriptorTable(
          1, Views->GetGPUDescriptorHandleForHeapStart());
      List->SetComputeRootDescriptorTable(
          2, Samplers->GetGPUDescriptorHandleForHeapStart());
    } else {
      List->SetGraphicsRootSignature(Root.Get());
      List->SetGraphicsRoot32BitConstants(0, 8, Constants.data(), 0);
      List->SetGraphicsRootDescriptorTable(
          1, Views->GetGPUDescriptorHandleForHeapStart());
      List->SetGraphicsRootDescriptorTable(
          2, Samplers->GetGPUDescriptorHandleForHeapStart());
    }
  }

  HRESULT compute(const wchar_t *Entry, ComPtr<ID3D12PipelineState> &State) {
    // Each entry compiles once; every dispatch shares the root signature.
    auto Cached = Pipelines.find(Entry);
    if (Cached != Pipelines.end()) {
      State = Cached->second;
      return S_OK;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC Desc{};
    Desc.pRootSignature = Root.Get();
    HRESULT Result = shader(Entry, Desc.CS);
    if (SUCCEEDED(Result))
      Result = check(
          "Create tiled compute pipeline",
          Ctx.Device->CreateComputePipelineState(&Desc, IID_PPV_ARGS(&State)));
    if (SUCCEEDED(Result))
      Pipelines.emplace(Entry, State);
    return Result;
  }

  // Runs Entry over Groups and copies the first Bytes of u1 back.
  HRESULT dispatch(const wchar_t *Entry, const std::array<UINT, 3> &Groups,
                   const std::array<std::uint32_t, 8> &Constants, UINT64 Bytes,
                   std::vector<unsigned char> &Got) {
    ComPtr<ID3D12PipelineState> Pipeline;
    ComPtr<ID3D12Resource> Back;
    HRESULT Result = compute(Entry, Pipeline);
    if (SUCCEEDED(Result))
      Result = Ctx.readback(Bytes, Back);
    if (SUCCEEDED(Result))
      Result = Ctx.run([&](ID3D12GraphicsCommandList *List) {
        bind(List, true, Constants);
        List->SetPipelineState(Pipeline.Get());
        List->Dispatch(Groups[0], Groups[1], Groups[2]);
        transition(List, Out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
        List->CopyBufferRegion(Back.Get(), 0, Out.Get(), 0, Bytes);
        transition(List, Out.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      });
    if (SUCCEEDED(Result))
      Result = Ctx.read(Back.Get(), Bytes, Got);
    return Result;
  }

  // Draws one full-target triangle with PS into a 16x16 RGBA32F target and
  // returns texel (0, 0).
  HRESULT draw(const wchar_t *PS, float Clamp, std::array<float, 4> &Got) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc{};
    Desc.pRootSignature = Root.Get();
    HRESULT Result = shader(L"QuadVS", Desc.VS);
    if (SUCCEEDED(Result))
      Result = shader(PS, Desc.PS);
    if (FAILED(Result))
      return Result;
    Desc.BlendState.RenderTarget[0].RenderTargetWriteMask =
        D3D12_COLOR_WRITE_ENABLE_ALL;
    Desc.SampleMask = UINT_MAX;
    Desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    Desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    Desc.RasterizerState.DepthClipEnable = TRUE;
    Desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    Desc.NumRenderTargets = 1;
    Desc.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
    Desc.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> Pipeline;
    ComPtr<ID3D12Resource> Target, Back;
    ComPtr<ID3D12DescriptorHeap> Targets;
    Result = check("Create tiled graphics pipeline",
                   Ctx.Device->CreateGraphicsPipelineState(
                       &Desc, IID_PPV_ARGS(&Pipeline)));
    auto TargetDesc = textureDesc(T2, DXGI_FORMAT_R32G32B32A32_FLOAT, 16, 16, 1,
                                  1, D3D12_TEXTURE_LAYOUT_UNKNOWN, 1, RT);
    if (SUCCEEDED(Result))
      Result = Ctx.committed(D3D12_HEAP_TYPE_DEFAULT, TargetDesc,
                             D3D12_RESOURCE_STATE_RENDER_TARGET, Target);
    D3D12_DESCRIPTOR_HEAP_DESC HeapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    if (SUCCEEDED(Result))
      Result = check("Create RTV heap", Ctx.Device->CreateDescriptorHeap(
                                            &HeapDesc, IID_PPV_ARGS(&Targets)));
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT Footprint{};
    UINT64 Total = 0;
    Ctx.Device->GetCopyableFootprints(&TargetDesc, 0, 1, 0, &Footprint, nullptr,
                                      nullptr, &Total);
    if (SUCCEEDED(Result))
      Result = Ctx.readback(Total, Back);
    if (FAILED(Result))
      return Result;
    auto Handle = Targets->GetCPUDescriptorHandleForHeapStart();
    Ctx.Device->CreateRenderTargetView(Target.Get(), nullptr, Handle);
    std::uint32_t Bits;
    std::memcpy(&Bits, &Clamp, 4);
    Result = Ctx.run([&](ID3D12GraphicsCommandList *List) {
      bind(List, false, {0, 0, 0, 0, 0, Bits, 0, 0});
      List->SetPipelineState(Pipeline.Get());
      List->OMSetRenderTargets(1, &Handle, FALSE, nullptr);
      D3D12_VIEWPORT Viewport{0, 0, 16, 16, 0, 1};
      D3D12_RECT Scissor{0, 0, 16, 16};
      List->RSSetViewports(1, &Viewport);
      List->RSSetScissorRects(1, &Scissor);
      List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      List->DrawInstanced(3, 1, 0, 0);
      transition(List, Target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                 D3D12_RESOURCE_STATE_COPY_SOURCE);
      D3D12_TEXTURE_COPY_LOCATION Dst{Back.Get(),
                                      D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      Dst.PlacedFootprint = Footprint;
      D3D12_TEXTURE_COPY_LOCATION Src{
          Target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
    });
    std::vector<unsigned char> Bytes;
    if (SUCCEEDED(Result))
      Result = Ctx.read(Back.Get(), 16, Bytes);
    if (SUCCEEDED(Result))
      std::memcpy(Got.data(), Bytes.data(), 16);
    return Result;
  }
};

// Uploads Texel(x, y, z) for every texel of subresource Sub of Resource,
// which is in COPY_DEST.
HRESULT
fillTexture(Context &Ctx, ID3D12Resource *Resource, UINT Sub,
            const std::function<std::uint32_t(UINT, UINT, UINT)> &Texel) {
  D3D12_RESOURCE_DESC Desc = Resource->GetDesc();
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT Footprint{};
  UINT Rows = 0;
  UINT64 RowBytes = 0, Total = 0;
  Ctx.Device->GetCopyableFootprints(&Desc, Sub, 1, 0, &Footprint, &Rows,
                                    &RowBytes, &Total);
  std::vector<unsigned char> Bytes(static_cast<size_t>(Total));
  const auto &F = Footprint.Footprint;
  for (UINT Z = 0; Z < F.Depth; ++Z)
    for (UINT Y = 0; Y < F.Height; ++Y)
      for (UINT X = 0; X < F.Width; ++X) {
        std::uint32_t Value = Texel(X, Y, Z);
        std::memcpy(Bytes.data() + (Z * F.Height + Y) * F.RowPitch + X * 4,
                    &Value, 4);
      }
  ComPtr<ID3D12Resource> Upload;
  HRESULT Result = Ctx.upload(Bytes.data(), Bytes.size(), Upload);
  if (SUCCEEDED(Result))
    Result = Ctx.run([&](ID3D12GraphicsCommandList *List) {
      D3D12_TEXTURE_COPY_LOCATION Src{Upload.Get(),
                                      D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      Src.PlacedFootprint = Footprint;
      D3D12_TEXTURE_COPY_LOCATION Dst{
          Resource, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      Dst.SubresourceIndex = Sub;
      List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
    });
  return Result;
}

// Maps one tile at (X, Y, Z) of subresource Sub onto Heap tile Offset.
void mapTile(Context &Ctx, ID3D12Resource *Resource, UINT Sub, UINT X, UINT Y,
             UINT Z, ID3D12Heap *Heap, UINT Offset) {
  D3D12_TILED_RESOURCE_COORDINATE Coord{X, Y, Z, Sub};
  D3D12_TILE_REGION_SIZE Size{1, FALSE, 0, 0, 0};
  UINT Count = 1;
  D3D12_TILE_RANGE_FLAGS Flags = D3D12_TILE_RANGE_FLAG_NONE;
  Ctx.Queue->UpdateTileMappings(Resource, 1, &Coord, &Size, Heap, 1, &Flags,
                                &Offset, &Count, D3D12_TILE_MAPPING_FLAG_NONE);
}

// Summarizes Count (value, status) pairs of Pairs whose index satisfies
// In: their hash and how many reported fully mapped.
void summarize(Context &Ctx, const char *Name,
               const std::vector<unsigned char> &Pairs, size_t Count,
               const std::function<bool(size_t)> &In, bool Mapped) {
  std::uint64_t Hash = 1469598103934665603ull;
  size_t Total = 0, Resident = 0;
  for (size_t I = 0; I < Count; ++I) {
    if (!In(I))
      continue;
    std::uint32_t Pair[2];
    std::memcpy(Pair, Pairs.data() + I * 8, 8);
    Hash = fnv(reinterpret_cast<const unsigned char *>(Pair), 4, Hash);
    ++Total;
    Resident += Pair[1];
  }
  if (Mapped)
    Ctx.line("  %s: values=%016llx mapped=%zu/%zu", Name,
             static_cast<unsigned long long>(Hash), Resident, Total);
  else
    Ctx.line("  %s: values=%016llx", Name,
             static_cast<unsigned long long>(Hash));
}

// Reads every sample of a placed multisample texture whose heap was filled
// with element indices, giving the element each sample is stored in.
HRESULT msaaLayout(Context &Ctx, Shaders &S, ID3D12RootSignature *Root,
                   ID3D12PipelineState *Pipeline, DXGI_FORMAT Format,
                   UINT Element, UINT W, UINT H, UINT16 Layers, UINT Samples,
                   D3D12_TEXTURE_LAYOUT Layout, UINT64 Alignment,
                   std::vector<std::uint32_t> &Map, UINT64 &Size) {
  auto Desc = textureDesc(T2, Format, W, H, Layers, 1, Layout, Samples, RT);
  Desc.Alignment = Alignment;
  D3D12_RESOURCE_ALLOCATION_INFO Info =
      Ctx.Device->GetResourceAllocationInfo(0, 1, &Desc);
  Size = Info.SizeInBytes;
  if (Info.SizeInBytes == UINT64(-1))
    return E_INVALIDARG;
  UINT64 HeapBytes = (Info.SizeInBytes + Tile - 1) & ~(Tile - 1);
  D3D12_HEAP_DESC HeapDesc{};
  HeapDesc.SizeInBytes = HeapBytes;
  HeapDesc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
  HeapDesc.Alignment = Info.Alignment;
  ComPtr<ID3D12Heap> Heap;
  ComPtr<ID3D12Resource> Texture, Alias, Fill, Out, Back;
  HRESULT Result =
      check("Create MSAA heap",
            Ctx.Device->CreateHeap(&HeapDesc, IID_PPV_ARGS(&Heap)));
  if (SUCCEEDED(Result))
    Result = check("Place MSAA texture",
                   Ctx.Device->CreatePlacedResource(
                       Heap.Get(), 0, &Desc,
                       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                       IID_PPV_ARGS(&Texture)));
  auto AliasDesc = bufferDesc(HeapBytes);
  if (SUCCEEDED(Result))
    Result =
        check("Place MSAA alias",
              Ctx.Device->CreatePlacedResource(Heap.Get(), 0, &AliasDesc,
                                               D3D12_RESOURCE_STATE_COPY_DEST,
                                               nullptr, IID_PPV_ARGS(&Alias)));
  std::vector<unsigned char> Pattern(HeapBytes);
  for (UINT64 I = 0; I < HeapBytes; I += 4) {
    std::uint32_t Word = Element == 2 ? std::uint32_t((I / 2) & 0xffff) |
                                            std::uint32_t((I / 2 + 1) << 16)
                                      : std::uint32_t(I / 4);
    if (Element == 1)
      Word = std::uint32_t(I & 0xff) | std::uint32_t(((I + 1) & 0xff) << 8) |
             std::uint32_t(((I + 2) & 0xff) << 16) |
             std::uint32_t(((I + 3) & 0xff) << 24);
    std::memcpy(Pattern.data() + I, &Word, 4);
  }
  UINT64 Count = UINT64(W) * H * Layers * Samples;
  auto OutDesc = bufferDesc(Count * 4);
  OutDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  if (SUCCEEDED(Result))
    Result = Ctx.upload(Pattern.data(), Pattern.size(), Fill);
  if (SUCCEEDED(Result))
    Result = Ctx.committed(D3D12_HEAP_TYPE_DEFAULT, OutDesc,
                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS, Out);
  if (SUCCEEDED(Result))
    Result = Ctx.readback(Count * 4, Back);
  if (FAILED(Result))
    return Result;
  D3D12_SHADER_RESOURCE_VIEW_DESC SRV{};
  SRV.Format = Format;
  SRV.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
  SRV.Texture2DMSArray.ArraySize = Layers;
  SRV.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  Ctx.Device->CreateShaderResourceView(Texture.Get(), &SRV, S.slot(0));
  D3D12_UNORDERED_ACCESS_VIEW_DESC UAV{};
  UAV.Format = DXGI_FORMAT_R32_TYPELESS;
  UAV.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  UAV.Buffer.NumElements = UINT(Count);
  UAV.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
  Ctx.Device->CreateUnorderedAccessView(Out.Get(), nullptr, &UAV, S.slot(1));
  Result = Ctx.run([&](ID3D12GraphicsCommandList *List) {
    List->CopyBufferRegion(Alias.Get(), 0, Fill.Get(), 0, HeapBytes);
    aliasing(List);
    ID3D12DescriptorHeap *Heaps[] = {S.Views.Get()};
    List->SetDescriptorHeaps(1, Heaps);
    List->SetComputeRootSignature(Root);
    const UINT Constants[3] = {W, H, Samples};
    List->SetComputeRoot32BitConstants(0, 3, Constants, 0);
    List->SetComputeRootDescriptorTable(
        1, S.Views->GetGPUDescriptorHandleForHeapStart());
    List->SetPipelineState(Pipeline);
    List->Dispatch((W + 7) / 8, (H + 7) / 8, Layers);
    transition(List, Out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
    List->CopyBufferRegion(Back.Get(), 0, Out.Get(), 0, Count * 4);
  });
  std::vector<unsigned char> Bytes;
  if (SUCCEEDED(Result))
    Result = Ctx.read(Back.Get(), Count * 4, Bytes);
  if (FAILED(Result))
    return Result;
  Map.resize(Count);
  for (UINT64 I = 0; I < Count; ++I) {
    std::uint32_t V;
    std::memcpy(&V, Bytes.data() + I * 4, 4);
    Map[I] = Element == 2   ? V & 0xffff
             : Element == 1 ? V & 0xff
                            : V * 4 / Element;
  }
  return S_OK;
}

HRESULT msaaLayouts(Context &Ctx) {
  Shaders S(Ctx);
  D3D12_DESCRIPTOR_RANGE Ranges[2] = {
      {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 1, 0},
      {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 1, 1}};
  D3D12_ROOT_PARAMETER Params[2]{};
  Params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  Params[0].Constants = {0, 1, 3};
  Params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  Params[1].DescriptorTable = {2, Ranges};
  D3D12_ROOT_SIGNATURE_DESC RootDesc{2, Params};
  ComPtr<ID3DBlob> Blob, Error;
  ComPtr<ID3D12RootSignature> Root;
  ComPtr<ID3D12PipelineState> Pipeline;
  HRESULT Result =
      check("Serialize MSAA root",
            D3D12SerializeRootSignature(&RootDesc, D3D_ROOT_SIGNATURE_VERSION_1,
                                        &Blob, &Error));
  if (SUCCEEDED(Result))
    Result = check("Create MSAA root",
                   Ctx.Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                                   Blob->GetBufferSize(),
                                                   IID_PPV_ARGS(&Root)));
  D3D12_DESCRIPTOR_HEAP_DESC ViewDesc{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2,
      D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  if (SUCCEEDED(Result))
    Result = check("Create MSAA views", Ctx.Device->CreateDescriptorHeap(
                                            &ViewDesc, IID_PPV_ARGS(&S.Views)));
  if (SUCCEEDED(Result))
    S.ViewSize = Ctx.Device->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  D3D12_COMPUTE_PIPELINE_STATE_DESC PipelineDesc{};
  PipelineDesc.pRootSignature = Root.Get();
  if (SUCCEEDED(Result))
    Result = S.shader(L"MsLoadCS", PipelineDesc.CS);
  if (SUCCEEDED(Result))
    Result = check("Create MSAA pipeline",
                   Ctx.Device->CreateComputePipelineState(
                       &PipelineDesc, IID_PPV_ARGS(&Pipeline)));
  if (FAILED(Result))
    return Result;
  struct Case {
    const char *Name;
    DXGI_FORMAT Format;
    UINT Element;
  };
  const Case Formats[] = {{"r8", DXGI_FORMAT_R8_UINT, 1},
                          {"r16", DXGI_FORMAT_R16_UINT, 2},
                          {"r32", DXGI_FORMAT_R32_UINT, 4},
                          {"rg32", DXGI_FORMAT_R32G32_UINT, 8},
                          {"rgba32", DXGI_FORMAT_R32G32B32A32_UINT, 16}};
  // One line per format, sample count and layout: each size's allocation
  // size in KB (or - when refused) and a hash of every element map.
  for (const Case &C : Formats)
    for (UINT Samples : {2u, 4u, 8u, 16u})
      for (auto [Name, Layout, Alignment] :
           {std::tuple{"unknown", D3D12_TEXTURE_LAYOUT_UNKNOWN, UINT64(0)},
            std::tuple{"unknown64kb", D3D12_TEXTURE_LAYOUT_UNKNOWN,
                       UINT64(Tile)},
            std::tuple{"undefined", Undefined, UINT64(0)}}) {
        std::string Sizes;
        std::uint64_t Hash = 0;
        for (auto [W, H] : {std::pair{1u, 1u}, std::pair{5u, 5u},
                            std::pair{37u, 3u}, std::pair{100u, 9u}})
          for (UINT16 Layers : {UINT16(1), UINT16(3)}) {
            std::vector<std::uint32_t> Map;
            UINT64 Size = 0;
            Result = msaaLayout(Ctx, S, Root.Get(), Pipeline.Get(), C.Format,
                                C.Element, W, H, Layers, Samples, Layout,
                                Alignment, Map, Size);
            if (!Sizes.empty())
              Sizes += ',';
            Sizes += SUCCEEDED(Result) ? std::to_string(Size / 1024) : "-";
            Hash = Hash * 0x100000001b3ull ^
                   fnv(reinterpret_cast<const unsigned char *>(Map.data()),
                       Map.size() * 4);
          }
        Ctx.line("msaa layout %s x%u %s: %s hash=%016llx", C.Name, Samples,
                 Name, Sizes.c_str(), static_cast<unsigned long long>(Hash));
      }
  return S_OK;
}

HRESULT exerciseShader(Context &Ctx) {
  Shaders S(Ctx);
  HRESULT Result = S.init();
  if (FAILED(Result))
    return Result;
  constexpr auto SRVState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
  constexpr auto UAVState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
  std::vector<unsigned char> Got;

  // A 4-tile buffer with tiles 0 and 2 mapped, written and read by shaders.
  {
    auto Desc = bufferDesc(4 * Tile);
    Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ComPtr<ID3D12Resource> Buffer;
    ComPtr<ID3D12Heap> Heap;
    Result = Ctx.reserved(Desc, UAVState, Buffer);
    if (SUCCEEDED(Result))
      Result = Ctx.heap(2 * Tile, Heap);
    if (FAILED(Result))
      return Result;
    Ctx.map(Buffer.Get(), 0, 1, Heap.Get(), 0);
    Ctx.map(Buffer.Get(), 2, 1, Heap.Get(), 1);
    S.rawUAV(Buffer.Get(), 4, 4 * Tile);
    constexpr UINT Words = UINT(4 * Tile / 4);
    Result = S.dispatch(L"FillCS", {Words / 64, 1, 1},
                        {0x1000, Words, 0, 0, 0, 0, 0, 0}, 4, Got);
    if (SUCCEEDED(Result))
      Result = Ctx.run([&](ID3D12GraphicsCommandList *List) {
        transition(List, Buffer.Get(), UAVState, SRVState);
      });
    S.rawUAV(nullptr, 4, 4);
    S.rawSRV(Buffer.Get(), 0, 4 * Tile);
    if (SUCCEEDED(Result))
      Result = S.dispatch(L"ReadCS", {Words / 64, 1, 1},
                          {0, Words, 0, 0, 0, 0, 0, 0}, Words * 8ull, Got);
    S.rawSRV(nullptr, 0, 4);
    if (FAILED(Result))
      return Result;
    Ctx.line("buffer fill+read:");
    for (UINT T = 0; T < 4; ++T) {
      char Name[16];
      std::snprintf(Name, sizeof(Name), "tile%u", T);
      summarize(
          Ctx, Name, Got, Words, [&](size_t I) { return I * 4 / Tile == T; },
          T % 2 == 0);
    }
  }

  // A 256x256 R32_UINT texture (2x2 tiles at mip 0) with tile (0, 1)
  // unmapped, written through a UAV and read back with Load.
  {
    auto Desc = textureDesc(T2, DXGI_FORMAT_R32_UINT, 256, 256, 1, 2, Undefined,
                            1, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    ComPtr<ID3D12Resource> Texture;
    ComPtr<ID3D12Heap> Heap;
    Result = Ctx.reserved(Desc, UAVState, Texture);
    if (SUCCEEDED(Result))
      Result = Ctx.heap(3 * Tile, Heap);
    if (FAILED(Result))
      return Result;
    mapTile(Ctx, Texture.Get(), 0, 0, 0, 0, Heap.Get(), 0);
    mapTile(Ctx, Texture.Get(), 0, 1, 0, 0, Heap.Get(), 1);
    mapTile(Ctx, Texture.Get(), 0, 1, 1, 0, Heap.Get(), 2);
    S.textureUAV(Texture.Get(), 6);
    Result = S.dispatch(L"TexWriteCS", {32, 32, 1},
                        {0x20000, 0, 256, 0, 0, 0, 256, 0}, 4, Got);
    if (SUCCEEDED(Result))
      Result = Ctx.run([&](ID3D12GraphicsCommandList *List) {
        transition(List, Texture.Get(), UAVState, SRVState);
      });
    S.textureUAV(nullptr, 6);
    S.textureSRV(Texture.Get(), 1, DXGI_FORMAT_R32_UINT);
    if (SUCCEEDED(Result))
      Result = S.dispatch(L"TexLoadCS", {32, 32, 1},
                          {0, 0, 256, 0, 0, 0, 256, 0}, 256 * 256 * 8, Got);
    if (FAILED(Result))
      return Result;
    Ctx.line("texture write+load:");
    for (UINT T = 0; T < 4; ++T) {
      char Name[16];
      std::snprintf(Name, sizeof(Name), "tile(%u,%u)", T % 2, T / 2);
      summarize(
          Ctx, Name, Got, 256 * 256,
          [&](size_t I) {
            return (I % 256) / 128 == T % 2 && I / 256 / 128 == T / 2;
          },
          T != 2);
    }
    // Mip 1 has no mapped tile.
    Result = S.dispatch(L"TexLoadCS", {16, 16, 1}, {0, 0, 128, 1, 0, 0, 128, 0},
                        128 * 128 * 8, Got);
    S.textureSRV(nullptr, 1, DXGI_FORMAT_R32_UINT);
    if (FAILED(Result))
      return Result;
    summarize(Ctx, "mip1", Got, 128 * 128, [](size_t) { return true; }, false);
  }

  // A 64x64x32 R32_UINT volume (2x2x2 tiles) with every other tile mapped,
  // filled by a copy and read with Load.
  {
    auto Desc = textureDesc(T3, DXGI_FORMAT_R32_UINT, 64, 64, 32, 1, Undefined);
    ComPtr<ID3D12Resource> Volume;
    ComPtr<ID3D12Heap> Heap;
    Result = Ctx.reserved(Desc, D3D12_RESOURCE_STATE_COPY_DEST, Volume);
    if (SUCCEEDED(Result))
      Result = Ctx.heap(4 * Tile, Heap);
    if (FAILED(Result))
      return Result;
    for (UINT T = 0; T < 8; T += 2)
      mapTile(Ctx, Volume.Get(), 0, T % 2, T / 2 % 2, T / 4, Heap.Get(), T / 2);
    Result = fillTexture(Ctx, Volume.Get(), 0, [](UINT X, UINT Y, UINT Z) {
      return 0x300000u + (Z << 12) + (Y << 6) + X;
    });
    if (SUCCEEDED(Result))
      Result = Ctx.run([&](ID3D12GraphicsCommandList *List) {
        transition(List, Volume.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   SRVState);
      });
    S.volumeSRV(Volume.Get(), 3);
    if (SUCCEEDED(Result))
      Result = S.dispatch(L"VolLoadCS", {16, 16, 8},
                          {0, 32, 64, 0, 0, 0, 64, 0}, 64 * 64 * 32 * 8, Got);
    S.volumeSRV(nullptr, 3);
    if (FAILED(Result))
      return Result;
    Ctx.line("volume copy+load:");
    for (UINT T = 0; T < 8; ++T) {
      char Name[24];
      std::snprintf(Name, sizeof(Name), "tile(%u,%u,%u)", T % 2, T / 2 % 2,
                    T / 4);
      summarize(
          Ctx, Name, Got, 64 * 64 * 32,
          [&](size_t I) {
            return (I % 64) / 32 == T % 2 && (I / 64 % 64) / 32 == T / 2 % 2 &&
                   I / 4096 / 16 == T / 4;
          },
          T % 2 == 0);
    }
  }

  // A 256x256 RGBA8 texture with 9 mips, one solid color per mip; tile
  // (1, 1) of mip 0 is unmapped. Sampled at several LODs.
  // The heap outlives every draw: D3D12 leaves access through tiles of a
  // destroyed heap undefined.
  ComPtr<ID3D12Resource> Mipped;
  ComPtr<ID3D12Heap> Heap;
  {
    auto Desc =
        textureDesc(T2, DXGI_FORMAT_R8G8B8A8_UNORM, 256, 256, 1, 9, Undefined);
    Result = Ctx.reserved(Desc, D3D12_RESOURCE_STATE_COPY_DEST, Mipped);
    UINT Total = 0;
    D3D12_PACKED_MIP_INFO Packed{};
    D3D12_TILE_SHAPE Shape{};
    D3D12_SUBRESOURCE_TILING Tilings[9]{};
    UINT Count = 9;
    if (SUCCEEDED(Result)) {
      Ctx.Device->GetResourceTiling(Mipped.Get(), &Total, &Packed, &Shape,
                                    &Count, 0, Tilings);
      Result = Ctx.heap(UINT64(Total) * Tile, Heap);
      Ctx.line("mipped rgba8: tiles=%u standard=%u packed=%u/%u", Total,
               Packed.NumStandardMips, Packed.NumPackedMips,
               Packed.NumTilesForPackedMips);
    }
    if (FAILED(Result))
      return Result;
    UINT Next = 0;
    for (UINT Mip = 0; Mip < Packed.NumStandardMips; ++Mip)
      for (UINT Y = 0; Y < Tilings[Mip].HeightInTiles; ++Y)
        for (UINT X = 0; X < Tilings[Mip].WidthInTiles; ++X)
          if (Mip || X != 1 || Y != 1)
            mapTile(Ctx, Mipped.Get(), Mip, X, Y, 0, Heap.Get(), Next++);
    for (UINT T = 0; T < Packed.NumTilesForPackedMips; ++T)
      mapTile(Ctx, Mipped.Get(), Packed.NumStandardMips, T, 0, 0, Heap.Get(),
              Next++);
    for (UINT Mip = 0; Mip < 9 && SUCCEEDED(Result); ++Mip)
      Result = fillTexture(Ctx, Mipped.Get(), Mip, [Mip](UINT, UINT, UINT) {
        return 0xff000000u | ((Mip * 0x1c) << 16) | ((255 - Mip * 0x1c) << 8) |
               (Mip * 0x11 + 0x10);
      });
    if (SUCCEEDED(Result))
      Result = Ctx.run([&](ID3D12GraphicsCommandList *List) {
        transition(List, Mipped.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   SRVState);
      });
    if (FAILED(Result))
      return Result;
    S.textureSRV(Mipped.Get(), 2, DXGI_FORMAT_R8G8B8A8_UNORM);
    Ctx.line("sample level:");
    for (float Lod : {0.0f, 1.0f, 2.6f, 8.0f}) {
      std::uint32_t LodBits;
      std::memcpy(&LodBits, &Lod, 4);
      Result = S.dispatch(L"SampleCS", {1, 1, 1},
                          {0, 0, 8, 0, LodBits, 0, 8, 0}, 64 * 20, Got);
      if (FAILED(Result))
        return Result;
      std::string Line;
      for (UINT Cell : {0u, 7u, 63u}) {
        std::uint32_t Rgba[4], Status;
        std::memcpy(Rgba, Got.data() + Cell * 20, 16);
        std::memcpy(&Status, Got.data() + Cell * 20 + 16, 4);
        char Text[96];
        // Cell 63 samples the unmapped mip 0 tile.
        bool Mapped = !(Lod < 0.5f && Cell == 63);
        std::snprintf(Text, sizeof(Text), " c%u=%08x,%08x,%08x,%08x", Cell,
                      Rgba[0], Rgba[1], Rgba[2], Rgba[3]);
        Line += Text;
        if (Mapped) {
          std::snprintf(Text, sizeof(Text), "/%u", Status);
          Line += Text;
        }
      }
      Ctx.line("  lod %.1f:%s", Lod, Line.c_str());
    }
  }

  // Implicit-LOD sampling of a 16x16 target from the 256x256 texture selects
  // mip 4, before any clamp.
  Ctx.line("clamps (red/green of pixel 0, status):");
  struct ClampCase {
    const char *Name;
    const wchar_t *PS;
    float Clamp;
    UINT MostDetailed;
    float ViewClamp;
  };
  const ClampCase Cases[] = {
      {"plain", L"PlainPS", 0, 0, 0},
      {"sample clamp 2", L"ClampPS", 2, 0, 0},
      {"sample clamp 6", L"ClampPS", 6, 0, 0},
      {"sample clamp 5.5", L"ClampPS", 5.5f, 0, 0},
      {"view clamp 6", L"PlainPS", 0, 0, 6},
      {"view clamp 3", L"PlainPS", 0, 0, 3},
      {"view mip 1 clamp 6", L"PlainPS", 0, 1, 6},
      {"view clamp 6 sample clamp 7", L"ClampPS", 7, 0, 6},
  };
  for (const ClampCase &Case : Cases) {
    S.textureSRV(Mipped.Get(), 2, DXGI_FORMAT_R8G8B8A8_UNORM, Case.MostDetailed,
                 Case.ViewClamp);
    std::array<float, 4> Pixel{};
    Result = S.draw(Case.PS, Case.Clamp, Pixel);
    if (FAILED(Result))
      return Result;
    Ctx.line("  %s: %.6f %.6f %g", Case.Name, Pixel[0], Pixel[1], Pixel[2]);
  }
  S.textureSRV(nullptr, 2, DXGI_FORMAT_R8G8B8A8_UNORM);

  // Min/max reduction filters over a 16x16 committed texture, sampled
  // between texel centers so every sample reduces four distinct texels.
  {
    auto Desc = textureDesc(T2, DXGI_FORMAT_R8G8B8A8_UNORM, 16, 16, 1, 1,
                            D3D12_TEXTURE_LAYOUT_UNKNOWN);
    ComPtr<ID3D12Resource> Texture;
    Result = Ctx.committed(D3D12_HEAP_TYPE_DEFAULT, Desc,
                           D3D12_RESOURCE_STATE_COPY_DEST, Texture);
    if (SUCCEEDED(Result))
      Result = fillTexture(Ctx, Texture.Get(), 0, [](UINT X, UINT Y, UINT) {
        return 0xff000000u | (((X ^ Y) * 13 & 255) << 16) |
               (((X * 5 + Y * 71) & 255) << 8) | ((X * 37 + Y * 11) & 255);
      });
    if (SUCCEEDED(Result))
      Result = Ctx.run([&](ID3D12GraphicsCommandList *List) {
        transition(List, Texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   SRVState);
      });
    if (FAILED(Result))
      return Result;
    S.textureSRV(Texture.Get(), 2, DXGI_FORMAT_R8G8B8A8_UNORM);
    Ctx.line("reduction samplers:");
    const std::pair<const char *, D3D12_FILTER> Filters[] = {
        {"minimum", D3D12_FILTER_MINIMUM_MIN_MAG_MIP_LINEAR},
        {"maximum", D3D12_FILTER_MAXIMUM_MIN_MAG_MIP_LINEAR},
        {"minimum point", D3D12_FILTER_MINIMUM_MIN_MAG_MIP_POINT}};
    for (const auto &[Name, Filter] : Filters) {
      S.sampler(Filter);
      Result = S.dispatch(L"SampleCS", {1, 1, 1}, {0, 0, 8, 0, 0, 0, 8, 0},
                          64 * 20, Got);
      if (FAILED(Result))
        return Result;
      Ctx.line("  %s: %016llx", Name,
               static_cast<unsigned long long>(fnv(Got.data(), Got.size())));
    }
    S.sampler(D3D12_FILTER_MIN_MAG_MIP_POINT);
  }
  return finish("shader", Ctx.Report, ShaderReport);
}

//===----------------------------------------------------------------------===//
// tiled-residency: D5 per-texel residency status of sample, gather, load and
// buffer loads touching mapped and null tiles.
//===----------------------------------------------------------------------===//

const char *ResidencyReport =
    R"(r32f 256 mips: tiles=12 standard=9 packed=0/0 shape=128x128
sample level point:
  inside: status=00000001 mapped=1
  null tile: status=00000000 mapped=0
  texel 127 center: status=00000001 mapped=1
  texel 127/128 edge: status=00000000 mapped=0
  texels 126/127: status=00000001 mapped=1
  vertical edge: status=00000001 mapped=1
  corner: status=00000001 mapped=1
  clamp high: status=00000000 mapped=0
  clamp low: status=00000001 mapped=1
  lod -2 null: status=00000000 mapped=0
  lod 0.5: status=00000001 mapped=1
  lod 1: status=00000001 mapped=1
  lod 1.25: status=00000001 mapped=1
  lod 1.5: status=00000000 mapped=0
  lod 2: status=00000000 mapped=0
  lod 2.75: status=00000001 mapped=1
  lod 3: status=00000001 mapped=1
  lod 20: status=00000001 mapped=1
  lod 0.5 null tile: status=00000001 mapped=1
sample level linear:
  inside: status=00000001 mapped=1
  null tile: status=00000000 mapped=0
  texel 127 center: status=00000001 mapped=1
  texel 127/128 edge: status=00000000 mapped=0
  texels 126/127: status=00000001 mapped=1
  vertical edge: status=00000001 mapped=1
  corner: status=00000000 mapped=0
  clamp high: status=00000000 mapped=0
  clamp low: status=00000001 mapped=1
  lod -2 null: status=00000000 mapped=0
  lod 0.5: status=00000001 mapped=1
  lod 1: status=00000001 mapped=1
  lod 1.25: status=00000000 mapped=0
  lod 1.5: status=00000000 mapped=0
  lod 2: status=00000000 mapped=0
  lod 2.75: status=00000000 mapped=0
  lod 3: status=00000001 mapped=1
  lod 20: status=00000001 mapped=1
  lod 0.5 null tile: status=00000000 mapped=0
sample level bilinear mip point:
  inside: status=00000001 mapped=1
  null tile: status=00000000 mapped=0
  texel 127 center: status=00000001 mapped=1
  texel 127/128 edge: status=00000000 mapped=0
  texels 126/127: status=00000001 mapped=1
  vertical edge: status=00000001 mapped=1
  corner: status=00000000 mapped=0
  clamp high: status=00000000 mapped=0
  clamp low: status=00000001 mapped=1
  lod -2 null: status=00000000 mapped=0
  lod 0.5: status=00000001 mapped=1
  lod 1: status=00000001 mapped=1
  lod 1.25: status=00000001 mapped=1
  lod 1.5: status=00000000 mapped=0
  lod 2: status=00000000 mapped=0
  lod 2.75: status=00000001 mapped=1
  lod 3: status=00000001 mapped=1
  lod 20: status=00000001 mapped=1
  lod 0.5 null tile: status=00000001 mapped=1
linear subtexel fractions:
  1/4096: status=00000001 mapped=1
  1/2048: status=00000001 mapped=1
  1/1024: status=00000001 mapped=1
  1/512: status=00000001 mapped=1
  3/1024: status=00000001 mapped=1
  1/256: status=00000000 mapped=0
  1/128: status=00000000 mapped=0
  1/64: status=00000000 mapped=0
  1/16: status=00000000 mapped=0
  255/256: status=00000000 mapped=0
  1023/1024: status=00000000 mapped=0
  511/512: status=00000000 mapped=0
  4095/4096: status=00000000 mapped=0
gather subtexel fractions:
  1/4096: status=00000001 mapped=1
  1/2048: status=00000001 mapped=1
  1/1024: status=00000001 mapped=1
  1/512: status=00000001 mapped=1
  3/1024: status=00000001 mapped=1
  1/256: status=00000000 mapped=0
  1/128: status=00000000 mapped=0
  1/64: status=00000000 mapped=0
  1/16: status=00000000 mapped=0
  255/256: status=00000000 mapped=0
  1023/1024: status=00000000 mapped=0
  511/512: status=00000000 mapped=0
  4095/4096: status=00000000 mapped=0
trilinear level fractions:
  1/4096: status=00000001 mapped=1
  1/2048: status=00000001 mapped=1
  1/1024: status=00000001 mapped=1
  1/512: status=00000001 mapped=1
  3/1024: status=00000000 mapped=0
  1/256: status=00000000 mapped=0
  1/128: status=00000000 mapped=0
  1/64: status=00000000 mapped=0
  1/16: status=00000000 mapped=0
  255/256: status=00000000 mapped=0
  1023/1024: status=00000000 mapped=0
  511/512: status=00000000 mapped=0
  4095/4096: status=00000000 mapped=0
trilinear level fractions past mip 2:
  1/4096: status=00000000 mapped=0
  1/2048: status=00000000 mapped=0
  1/1024: status=00000000 mapped=0
  1/512: status=00000000 mapped=0
  3/1024: status=00000000 mapped=0
  1/256: status=00000000 mapped=0
  1/128: status=00000000 mapped=0
  1/64: status=00000000 mapped=0
  1/16: status=00000000 mapped=0
  255/256: status=00000000 mapped=0
  1023/1024: status=00000001 mapped=1
  511/512: status=00000001 mapped=1
  4095/4096: status=00000001 mapped=1
sample level offset (-1, 2) linear:
  texels 127/128: status=00000001 mapped=1
  texels 128/129: status=00000000 mapped=0
  texels 128/129 at x 129.6: status=00000000 mapped=0
sample grad anisotropic:
  inside x8: status=00000001 mapped=1
  u 0.47 x8: status=00000001 mapped=1
  u 0.48 x8: status=00000001 mapped=1
  u 0.49 x8: status=00000000 mapped=0
  u 0.49 x16: status=00000000 mapped=0
  u 0.495 isotropic: status=00000001 mapped=1
  texel 127 center isotropic: status=00000001 mapped=1
  inside lod 1: status=00000001 mapped=1
  inside lod 1.5: status=00000000 mapped=0
  inside x4 lod 1.5: status=00000000 mapped=0
  magnified: status=00000001 mapped=1
gather:
  inside: status=00000001 mapped=1
  texels 127/128: status=00000000 mapped=0
  texels 126/127: status=00000001 mapped=1
  texel 127 center: status=00000001 mapped=1
  corner: status=00000000 mapped=0
  clamp high: status=00000000 mapped=0
  null tile: status=00000000 mapped=0
load:
  (10, 10) mip 0: status=00000001 mapped=1
  (200, 10) mip 0: status=00000000 mapped=0
  (10, 200) mip 0: status=00000001 mapped=1
  (200, 200) mip 0: status=00000001 mapped=1
  (10, 10) mip 1: status=00000001 mapped=1
  (100, 100) mip 1: status=00000001 mapped=1
  (10, 10) mip 2: status=00000000 mapped=0
  (10, 10) mip 3: status=00000001 mapped=1
  (0, 0) mip 8: status=00000001 mapped=1
  x 300 mip 0: status=00000001 mapped=1
  y 300 mip 0: status=00000001 mapped=1
  x 300 y 200 mip 0: status=00000001 mapped=1
  x -1 mip 0: status=00000001 mapped=1
  x 300 mip 2: status=00000000 mapped=0
  x 70 mip 2: status=00000000 mapped=0
  (10, 10) mip 9: status=00000001 mapped=1
  (200, 10) mip 9: status=00000000 mapped=0
  (200, 10) mip 30: status=00000000 mapped=0
load offset (1, 0):
  x 126: status=00000001 mapped=1
  x 127: status=00000000 mapped=0
  x 255: status=00000001 mapped=1
  x 254: status=00000000 mapped=0
sample cmp level zero linear:
  inside: status=00000001 mapped=1
  texels 127/128: status=00000000 mapped=0
  texels 126/127: status=00000001 mapped=1
  texel 127 center: status=00000001 mapped=1
  null tile: status=00000000 mapped=0
gather cmp:
  inside: status=00000001 mapped=1
  texels 127/128: status=00000000 mapped=0
  texels 126/127: status=00000001 mapped=1
  texel 127 center: status=00000001 mapped=1
  null tile: status=00000000 mapped=0
raw load:
  0: status=00000001 mapped=1
  65532: status=00000001 mapped=1
  65536: status=00000001 mapped=1
  131068: status=00000001 mapped=1
  131072: status=00000001 mapped=1
  196608: status=00000001 mapped=1
  262140: status=00000001 mapped=1
  262144 oob: status=00000001 mapped=1
  300000 oob: status=00000001 mapped=1
  0xfffffff0 oob: status=00000001 mapped=1
raw load4:
  0: status=00000001 mapped=1
  65528 spans 0/1: status=00000001 mapped=1
  131064 spans 1/2: status=00000001 mapped=1
  131072: status=00000001 mapped=1
  262136 spans end: status=00000001 mapped=1
  300000 oob: status=00000001 mapped=1
typed load:
  0: status=00000001 mapped=1
  16383: status=00000001 mapped=1
  16384: status=00000000 mapped=0
  32768: status=00000001 mapped=1
  49152: status=00000000 mapped=0
  65536 oob: status=00000001 mapped=1
  70000 oob: status=00000001 mapped=1
structured load:
  0: status=00000001 mapped=1
  8191: status=00000001 mapped=1
  8192: status=00000001 mapped=1
  16384: status=00000001 mapped=1
  24576: status=00000001 mapped=1
  40000 oob: status=00000001 mapped=1
raw load view at tile 1:
  0: status=00000001 mapped=1
  65536: status=00000001 mapped=1
  131072 oob: status=00000001 mapped=1
  200000 oob: status=00000001 mapped=1
committed sample:
  u 0.75: status=00000001 mapped=1
  lod 2: status=00000001 mapped=1
committed load:
  x 300: status=00000001 mapped=1
  mip 2: status=00000001 mapped=1
committed raw load:
  65536: status=00000001 mapped=1
  300000 oob: status=00000001 mapped=1
)";

// One residency case: a label and the four dwords GraphicsResidency.hlsl
// reads for it.
struct ResidencyCase {
  const char *Name;
  std::array<std::uint32_t, 4> Words;
};

std::uint32_t bits(float Value) {
  std::uint32_t Bits;
  std::memcpy(&Bits, &Value, 4);
  return Bits;
}

ResidencyCase sampleCase(const char *Name, float U, float V, float A,
                         float B = 0) {
  return {Name, {bits(U), bits(V), bits(A), bits(B)}};
}

ResidencyCase intCase(const char *Name, std::uint32_t X, std::uint32_t Y = 0,
                      std::uint32_t Z = 0) {
  return {Name, {X, Y, Z, 0}};
}

HRESULT exerciseResidency(Context &Ctx) {
  Shaders S(Ctx);
  HRESULT Result = S.init();
  if (FAILED(Result))
    return Result;
  constexpr auto SRVState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
  constexpr auto UAVState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

  // The cases live in u0.
  constexpr UINT64 CaseBytes = 64 * 16;
  ComPtr<ID3D12Resource> CaseBuffer;
  {
    auto Desc = bufferDesc(CaseBytes);
    Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    Result = Ctx.committed(D3D12_HEAP_TYPE_DEFAULT, Desc, UAVState, CaseBuffer);
    if (FAILED(Result))
      return Result;
    S.rawUAV(CaseBuffer.Get(), 4, CaseBytes);
  }
  // Runs every case through Op of Entry and reports status and fully mapped.
  auto Run = [&](const char *Title, const wchar_t *Entry, std::uint32_t Op,
                 const std::vector<ResidencyCase> &Cases) -> HRESULT {
    std::vector<std::uint32_t> Words;
    for (const ResidencyCase &Case : Cases)
      Words.insert(Words.end(), Case.Words.begin(), Case.Words.end());
    ComPtr<ID3D12Resource> Upload;
    HRESULT Result = Ctx.upload(Words.data(), Words.size() * 4, Upload);
    if (SUCCEEDED(Result))
      Result = Ctx.run([&](ID3D12GraphicsCommandList *List) {
        transition(List, CaseBuffer.Get(), UAVState,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        List->CopyBufferRegion(CaseBuffer.Get(), 0, Upload.Get(), 0,
                               Words.size() * 4);
        transition(List, CaseBuffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   UAVState);
      });
    std::vector<unsigned char> Got;
    UINT Count = UINT(Cases.size());
    if (SUCCEEDED(Result))
      Result = S.dispatch(Entry, {(Count + 63) / 64, 1, 1},
                          {Op, Count, 0, 0, 0, 0, 0, 0}, Count * 8ull, Got);
    if (FAILED(Result))
      return Result;
    Ctx.line("%s:", Title);
    for (UINT I = 0; I < Count; ++I) {
      std::uint32_t Pair[2];
      std::memcpy(Pair, Got.data() + I * 8, 8);
      Ctx.line("  %s: status=%08x mapped=%u", Cases[I].Name, Pair[0], Pair[1]);
    }
    return S_OK;
  };

  // A 256x256 R32_FLOAT texture with 9 mips: 2x2 128x128 tiles at mip 0
  // with tile (1, 0) null, mip 2 null, every other tile mapped.
  auto TexDesc =
      textureDesc(T2, DXGI_FORMAT_R32_FLOAT, 256, 256, 1, 9, Undefined);
  ComPtr<ID3D12Resource> Texture;
  ComPtr<ID3D12Heap> TexHeap;
  Result = Ctx.reserved(TexDesc, SRVState, Texture);
  if (FAILED(Result))
    return Result;
  {
    UINT Total = 0;
    D3D12_PACKED_MIP_INFO Packed{};
    D3D12_TILE_SHAPE Shape{};
    D3D12_SUBRESOURCE_TILING Tilings[9]{};
    UINT Count = 9;
    Ctx.Device->GetResourceTiling(Texture.Get(), &Total, &Packed, &Shape,
                                  &Count, 0, Tilings);
    Ctx.line("r32f 256 mips: tiles=%u standard=%u packed=%u/%u shape=%ux%u",
             Total, Packed.NumStandardMips, Packed.NumPackedMips,
             Packed.NumTilesForPackedMips, Shape.WidthInTexels,
             Shape.HeightInTexels);
    Result = Ctx.heap(UINT64(Total) * Tile, TexHeap);
    if (FAILED(Result))
      return Result;
    UINT Next = 0;
    for (UINT Mip = 0; Mip < Packed.NumStandardMips; ++Mip)
      for (UINT Y = 0; Y < Tilings[Mip].HeightInTiles; ++Y)
        for (UINT X = 0; X < Tilings[Mip].WidthInTiles; ++X)
          if (Mip != 2 && (Mip || X != 1 || Y != 0))
            mapTile(Ctx, Texture.Get(), Mip, X, Y, 0, TexHeap.Get(), Next++);
    for (UINT T = 0; T < Packed.NumTilesForPackedMips; ++T)
      mapTile(Ctx, Texture.Get(), Packed.NumStandardMips, T, 0, 0,
              TexHeap.Get(), Next++);
  }

  // A 4-tile buffer with tiles 0 and 2 mapped.
  ComPtr<ID3D12Resource> Buffer;
  ComPtr<ID3D12Heap> BufHeap;
  Result = Ctx.reserved(bufferDesc(4 * Tile), SRVState, Buffer);
  if (SUCCEEDED(Result))
    Result = Ctx.heap(2 * Tile, BufHeap);
  if (FAILED(Result))
    return Result;
  Ctx.map(Buffer.Get(), 0, 1, BufHeap.Get(), 0);
  Ctx.map(Buffer.Get(), 2, 1, BufHeap.Get(), 1);
  // Mapping updates complete before later work on the queue.
  Result = Ctx.run([](ID3D12GraphicsCommandList *) {});
  if (FAILED(Result))
    return Result;

  auto BindReserved = [&] {
    S.rawSRV(Buffer.Get(), 0, 4 * Tile);
    S.bufferSRV(Buffer.Get(), 1, UINT(Tile), 0);
    S.textureSRV(Texture.Get(), 2, DXGI_FORMAT_R32_FLOAT);
    S.bufferSRV(Buffer.Get(), 3, UINT(Tile / 2), 8);
  };
  BindReserved();

  constexpr float T = 1.0f / 256;
  const std::vector<ResidencyCase> SampleCases = {
      sampleCase("inside", 0.25f, 0.25f, 0),
      sampleCase("null tile", 0.75f, 0.25f, 0),
      sampleCase("texel 127 center", 127.5f * T, 0.25f, 0),
      sampleCase("texel 127/128 edge", 128 * T, 0.25f, 0),
      sampleCase("texels 126/127", 127.1f * T, 0.25f, 0),
      sampleCase("vertical edge", 0.25f, 128 * T, 0),
      sampleCase("corner", 128 * T, 128 * T, 0),
      sampleCase("clamp high", 1.25f, 0.25f, 0),
      sampleCase("clamp low", -0.25f, 0.75f, 0),
      sampleCase("lod -2 null", 0.75f, 0.25f, -2),
      sampleCase("lod 0.5", 0.25f, 0.25f, 0.5f),
      sampleCase("lod 1", 0.25f, 0.25f, 1),
      sampleCase("lod 1.25", 0.25f, 0.25f, 1.25f),
      sampleCase("lod 1.5", 0.25f, 0.25f, 1.5f),
      sampleCase("lod 2", 0.25f, 0.25f, 2),
      sampleCase("lod 2.75", 0.25f, 0.25f, 2.75f),
      sampleCase("lod 3", 0.25f, 0.25f, 3),
      sampleCase("lod 20", 0.75f, 0.25f, 20),
      sampleCase("lod 0.5 null tile", 0.75f, 0.25f, 0.5f),
  };
  const std::pair<const char *, D3D12_FILTER> Filters[] = {
      {"point", D3D12_FILTER_MIN_MAG_MIP_POINT},
      {"linear", D3D12_FILTER_MIN_MAG_MIP_LINEAR},
      {"bilinear mip point", D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT}};
  for (const auto &[Name, Filter] : Filters) {
    S.sampler(Filter);
    std::string Title = std::string("sample level ") + Name;
    Result = Run(Title.c_str(), L"ResidencyCS", 0, SampleCases);
    if (FAILED(Result))
      return Result;
  }
  // Fractions past texel 127's center, toward the null tile's texel 128.
  std::vector<ResidencyCase> Fractions;
  struct Fraction {
    const char *Name;
    float Value;
  };
  const Fraction Parts[] = {
      {"1/4096", 1.0f / 4096},       {"1/2048", 1.0f / 2048},
      {"1/1024", 1.0f / 1024},       {"1/512", 1.0f / 512},
      {"3/1024", 3.0f / 1024},       {"1/256", 1.0f / 256},
      {"1/128", 1.0f / 128},         {"1/64", 1.0f / 64},
      {"1/16", 1.0f / 16},           {"255/256", 255.0f / 256},
      {"1023/1024", 1023.0f / 1024}, {"511/512", 511.0f / 512},
      {"4095/4096", 4095.0f / 4096}};
  for (const Fraction &Part : Parts)
    Fractions.push_back(
        sampleCase(Part.Name, (127.5f + Part.Value) * T, 0.25f, 0));
  S.sampler(D3D12_FILTER_MIN_MAG_MIP_LINEAR);
  Result = Run("linear subtexel fractions", L"ResidencyCS", 0, Fractions);
  if (SUCCEEDED(Result))
    Result = Run("gather subtexel fractions", L"ResidencyCS", 2, Fractions);
  // Level fractions past mip 1, toward the null mip 2.
  std::vector<ResidencyCase> Levels;
  for (const Fraction &Part : Parts)
    Levels.push_back(sampleCase(Part.Name, 0.25f, 0.25f, 1 + Part.Value));
  if (SUCCEEDED(Result))
    Result = Run("trilinear level fractions", L"ResidencyCS", 0, Levels);
  // Level fractions past the null mip 2, toward mip 3.
  Levels.clear();
  for (const Fraction &Part : Parts)
    Levels.push_back(sampleCase(Part.Name, 0.25f, 0.25f, 2 + Part.Value));
  if (SUCCEEDED(Result))
    Result =
        Run("trilinear level fractions past mip 2", L"ResidencyCS", 0, Levels);
  if (FAILED(Result))
    return Result;
  Result = Run("sample level offset (-1, 2) linear", L"ResidencyCS", 5,
               {sampleCase("texels 127/128", 128.5f * T, 0.25f, 0),
                sampleCase("texels 128/129", 129.5f * T, 0.25f, 0),
                sampleCase("texels 128/129 at x 129.6", 129.6f * T, 0.25f, 0)});
  if (FAILED(Result))
    return Result;
  S.sampler(D3D12_FILTER_ANISOTROPIC, 16);
  Result =
      Run("sample grad anisotropic", L"ResidencyCS", 1,
          {sampleCase("inside x8", 0.25f, 0.25f, 8 * T, T),
           sampleCase("u 0.47 x8", 0.47f, 0.25f, 8 * T, T),
           sampleCase("u 0.48 x8", 0.48f, 0.25f, 8 * T, T),
           sampleCase("u 0.49 x8", 0.49f, 0.25f, 8 * T, T),
           sampleCase("u 0.49 x16", 0.49f, 0.25f, 16 * T, T),
           sampleCase("u 0.495 isotropic", 0.495f, 0.25f, T, T),
           sampleCase("texel 127 center isotropic", 127.5f * T, 0.25f, T, T),
           sampleCase("inside lod 1", 0.25f, 0.25f, 2 * T, 2 * T),
           sampleCase("inside lod 1.5", 0.25f, 0.25f, 2.83f * T, 2.83f * T),
           sampleCase("inside x4 lod 1.5", 0.25f, 0.25f, 11.3f * T, 2.83f * T),
           sampleCase("magnified", 0.25f, 0.25f, 0.5f * T, 0.5f * T)});
  if (FAILED(Result))
    return Result;
  S.sampler(D3D12_FILTER_MIN_MAG_MIP_POINT);
  Result = Run("gather", L"ResidencyCS", 2,
               {sampleCase("inside", 0.25f, 0.25f, 0),
                sampleCase("texels 127/128", 128 * T, 0.25f, 0),
                sampleCase("texels 126/127", 127 * T, 0.25f, 0),
                sampleCase("texel 127 center", 127.5f * T, 0.25f, 0),
                sampleCase("corner", 128 * T, 128 * T, 0),
                sampleCase("clamp high", 1.1f, 0.25f, 0),
                sampleCase("null tile", 0.75f, 0.25f, 0)});
  if (FAILED(Result))
    return Result;
  Result = Run(
      "load", L"ResidencyCS", 3,
      {intCase("(10, 10) mip 0", 10, 10, 0),
       intCase("(200, 10) mip 0", 200, 10, 0),
       intCase("(10, 200) mip 0", 10, 200, 0),
       intCase("(200, 200) mip 0", 200, 200, 0),
       intCase("(10, 10) mip 1", 10, 10, 1),
       intCase("(100, 100) mip 1", 100, 100, 1),
       intCase("(10, 10) mip 2", 10, 10, 2),
       intCase("(10, 10) mip 3", 10, 10, 3), intCase("(0, 0) mip 8", 0, 0, 8),
       intCase("x 300 mip 0", 300, 10, 0), intCase("y 300 mip 0", 10, 300, 0),
       intCase("x 300 y 200 mip 0", 300, 200, 0),
       intCase("x -1 mip 0", 0xffffffffu, 10, 0),
       intCase("x 300 mip 2", 300, 10, 2), intCase("x 70 mip 2", 70, 10, 2),
       intCase("(10, 10) mip 9", 10, 10, 9),
       intCase("(200, 10) mip 9", 200, 10, 9),
       intCase("(200, 10) mip 30", 200, 10, 30)});
  if (FAILED(Result))
    return Result;
  Result = Run("load offset (1, 0)", L"ResidencyCS", 4,
               {intCase("x 126", 126, 10, 0), intCase("x 127", 127, 10, 0),
                intCase("x 255", 255, 10, 0), intCase("x 254", 254, 10, 0)});
  if (FAILED(Result))
    return Result;
  S.sampler(D3D12_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR, 1,
            D3D12_COMPARISON_FUNC_LESS);
  const std::vector<ResidencyCase> CmpCases = {
      sampleCase("inside", 0.25f, 0.25f, 0),
      sampleCase("texels 127/128", 128 * T, 0.25f, 0),
      sampleCase("texels 126/127", 127.1f * T, 0.25f, 0),
      sampleCase("texel 127 center", 127.5f * T, 0.25f, 0),
      sampleCase("null tile", 0.75f, 0.25f, 0)};
  Result = Run("sample cmp level zero linear", L"ResidencyCmpCS", 0, CmpCases);
  if (SUCCEEDED(Result))
    Result = Run("gather cmp", L"ResidencyCmpCS", 1, CmpCases);
  if (FAILED(Result))
    return Result;

  Result =
      Run("raw load", L"ResidencyCS", 6,
          {intCase("0", 0), intCase("65532", 65532), intCase("65536", 65536),
           intCase("131068", 131068), intCase("131072", 131072),
           intCase("196608", 196608), intCase("262140", 262140),
           intCase("262144 oob", 262144), intCase("300000 oob", 300000),
           intCase("0xfffffff0 oob", 0xfffffff0u)});
  if (SUCCEEDED(Result))
    Result = Run(
        "raw load4", L"ResidencyCS", 7,
        {intCase("0", 0), intCase("65528 spans 0/1", 65528),
         intCase("131064 spans 1/2", 131064), intCase("131072", 131072),
         intCase("262136 spans end", 262136), intCase("300000 oob", 300000)});
  if (SUCCEEDED(Result))
    Result =
        Run("typed load", L"ResidencyCS", 8,
            {intCase("0", 0), intCase("16383", 16383), intCase("16384", 16384),
             intCase("32768", 32768), intCase("49152", 49152),
             intCase("65536 oob", 65536), intCase("70000 oob", 70000)});
  if (SUCCEEDED(Result))
    Result = Run("structured load", L"ResidencyCS", 9,
                 {intCase("0", 0), intCase("8191", 8191), intCase("8192", 8192),
                  intCase("16384", 16384), intCase("24576", 24576),
                  intCase("40000 oob", 40000)});
  if (FAILED(Result))
    return Result;
  // A raw view starting at the null tile 1 and covering tiles 1 and 2.
  S.rawSRV(Buffer.Get(), 0, 2 * Tile, Tile);
  Result = Run("raw load view at tile 1", L"ResidencyCS", 6,
               {intCase("0", 0), intCase("65536", 65536),
                intCase("131072 oob", 131072), intCase("200000 oob", 200000)});
  if (FAILED(Result))
    return Result;

  // Committed resources are always fully mapped.
  ComPtr<ID3D12Resource> Plain, PlainBuffer;
  Result = Ctx.committed(D3D12_HEAP_TYPE_DEFAULT,
                         textureDesc(T2, DXGI_FORMAT_R32_FLOAT, 256, 256, 1, 9,
                                     D3D12_TEXTURE_LAYOUT_UNKNOWN),
                         SRVState, Plain);
  if (SUCCEEDED(Result))
    Result = Ctx.committed(D3D12_HEAP_TYPE_DEFAULT, bufferDesc(4 * Tile),
                           SRVState, PlainBuffer);
  if (FAILED(Result))
    return Result;
  S.rawSRV(PlainBuffer.Get(), 0, 4 * Tile);
  S.bufferSRV(PlainBuffer.Get(), 1, UINT(Tile), 0);
  S.textureSRV(Plain.Get(), 2, DXGI_FORMAT_R32_FLOAT);
  S.bufferSRV(PlainBuffer.Get(), 3, UINT(Tile / 2), 8);
  S.sampler(D3D12_FILTER_MIN_MAG_MIP_LINEAR);
  Result = Run("committed sample", L"ResidencyCS", 0,
               {sampleCase("u 0.75", 0.75f, 0.25f, 0),
                sampleCase("lod 2", 0.25f, 0.25f, 2)});
  if (SUCCEEDED(Result))
    Result = Run("committed load", L"ResidencyCS", 3,
                 {intCase("x 300", 300, 10, 0), intCase("mip 2", 10, 10, 2)});
  if (SUCCEEDED(Result))
    Result = Run("committed raw load", L"ResidencyCS", 6,
                 {intCase("65536", 65536), intCase("300000 oob", 300000)});
  if (FAILED(Result))
    return Result;
  // DXBC reports a fully mapped status as all ones, DXIL as one.
  std::string Want = ResidencyReport;
  if (Ctx.Legacy)
    for (size_t At = 0;
         (At = Want.find("status=00000001", At)) != std::string::npos; At += 15)
      Want.replace(At, 15, "status=ffffffff");
  return finish("residency", Ctx.Report, Want.c_str());
}

using Exercise = HRESULT (*)(Context &);
struct ModeEntry {
  const wchar_t *Name;
  Exercise Run;
};
constexpr ModeEntry Modes[] = {
    {L"tiled-caps", exerciseCaps},
    {L"tiled-resources", exerciseResources},
    {L"tiled-layout", exerciseLayout},
    {L"tiled-mappings", exerciseMappings},
    {L"tiled-copy-tiles", exerciseCopyTiles},
    {L"tiled-swizzle", exerciseSwizzle},
    {L"tiled-msaa", exerciseMsaa},
    {L"tiled-shader", exerciseShader},
    {L"tiled-residency", exerciseResidency},
};
} // namespace

namespace {
// MODE without the -dxbc suffix, which only tiled-residency accepts.
std::wstring baseMode(const wchar_t *Mode, bool &Legacy) {
  std::wstring Name = Mode;
  Legacy = Name == L"tiled-residency-dxbc";
  if (Legacy)
    Name.resize(Name.size() - 5);
  return Name;
}
} // namespace

bool isGraphicsTiledMode(const wchar_t *Mode) {
  bool Legacy;
  std::wstring Name = baseMode(Mode, Legacy);
  for (const ModeEntry &M : Modes)
    if (Name == M.Name)
      return true;
  return false;
}

// --[reference-]graphics-pipeline MODE PREFIX, where PREFIX-<Entry>.dxil
// holds each GraphicsTiled.hlsl or GraphicsResidency.hlsl entry, or, for
// tiled-residency-dxbc, PREFIX is GraphicsResidency.hlsl itself.
HRESULT exerciseGraphicsTiled(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                              const wchar_t *Mode, const wchar_t *Prefix) {
  Context Ctx;
  Ctx.Device = Device;
  Ctx.Queue = Queue;
  Ctx.Prefix = Prefix;
  std::wstring Name = baseMode(Mode, Ctx.Legacy);
  for (const ModeEntry &M : Modes)
    if (Name == M.Name)
      return M.Run(Ctx);
  return E_INVALIDARG;
}
