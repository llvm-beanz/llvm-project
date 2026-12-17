//===- WarpGraphicsFeedbackProbe.cpp - Sampler feedback probes ------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Public-API checks of sampler feedback, group F of the W4 acceptance list,
// shared by the owned and stock WARP probes. Each mode writes a report of
// capabilities, creation results, allocation sizes, layouts and decoded
// feedback maps, and compares it with the report measured from stock WARP.
// The fixtures in GraphicsSamplerFeedback.hlsl write both feedback types.
//
//===----------------------------------------------------------------------===//

#include <windows.h>

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;

bool isGraphicsFeedbackMode(const wchar_t *Mode);
HRESULT exerciseGraphicsFeedback(ID3D12Device *Device,
                                 ID3D12CommandQueue *Queue, const wchar_t *Mode,
                                 const wchar_t *Prefix);

namespace {
constexpr UINT64 Tile = 65536;
constexpr auto MinMipFormat = DXGI_FORMAT_SAMPLER_FEEDBACK_MIN_MIP_OPAQUE;
constexpr auto UsedFormat = DXGI_FORMAT_SAMPLER_FEEDBACK_MIP_REGION_USED_OPAQUE;
constexpr auto UAV = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
constexpr auto T2 = D3D12_RESOURCE_DIMENSION_TEXTURE2D;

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

D3D12_RESOURCE_DESC1 bufferDesc(UINT64 Bytes) {
  D3D12_RESOURCE_DESC1 Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Desc.Width = Bytes;
  Desc.Height = 1;
  Desc.DepthOrArraySize = 1;
  Desc.MipLevels = 1;
  Desc.SampleDesc.Count = 1;
  Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  return Desc;
}

D3D12_RESOURCE_DESC1
textureDesc(DXGI_FORMAT Format, UINT64 W, UINT H, UINT16 Array, UINT16 Mips,
            D3D12_MIP_REGION Region = {},
            D3D12_RESOURCE_FLAGS Flags = D3D12_RESOURCE_FLAG_NONE) {
  D3D12_RESOURCE_DESC1 Desc{};
  Desc.Dimension = T2;
  Desc.Width = W;
  Desc.Height = H;
  Desc.DepthOrArraySize = Array;
  Desc.MipLevels = Mips;
  Desc.Format = Format;
  Desc.SampleDesc.Count = 1;
  Desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  Desc.Flags = Flags;
  Desc.SamplerFeedbackMipRegion = Region;
  return Desc;
}

D3D12_RESOURCE_DESC1 feedbackDesc(DXGI_FORMAT Format, UINT W, UINT H,
                                  UINT16 Array, UINT16 Mips, UINT RegionW,
                                  UINT RegionH) {
  return textureDesc(Format, W, H, Array, Mips, {RegionW, RegionH, 1}, UAV);
}

void transition(ID3D12GraphicsCommandList *List, ID3D12Resource *Resource,
                D3D12_RESOURCE_STATES Before, D3D12_RESOURCE_STATES After) {
  if (Before == After)
    return;
  D3D12_RESOURCE_BARRIER Barrier{};
  Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  Barrier.Transition = {Resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        Before, After};
  List->ResourceBarrier(1, &Barrier);
}

void uavBarrier(ID3D12GraphicsCommandList *List) {
  D3D12_RESOURCE_BARRIER Barrier{};
  Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  List->ResourceBarrier(1, &Barrier);
}

void aliasing(ID3D12GraphicsCommandList *List) {
  D3D12_RESOURCE_BARRIER Barrier{};
  Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
  List->ResourceBarrier(1, &Barrier);
}

struct Context {
  ID3D12Device *Device = nullptr;
  ComPtr<ID3D12Device8> Device8;
  ID3D12CommandQueue *Queue = nullptr;
  std::wstring Prefix;
  std::string Report;
  std::deque<std::vector<unsigned char>> Blobs;

  void line(const char *Format, ...) {
    char Buffer[2048];
    va_list Args;
    va_start(Args, Format);
    std::vsnprintf(Buffer, sizeof(Buffer), Format, Args);
    va_end(Args);
    Report += Buffer;
    Report += '\n';
  }

  // The device's state: "ok" or the removal reason.
  std::string health() {
    HRESULT Reason = Device->GetDeviceRemovedReason();
    if (Reason == S_OK)
      return "ok";
    char Text[32];
    std::snprintf(Text, sizeof(Text), "removed 0x%08lx",
                  static_cast<unsigned long>(Reason));
    return Text;
  }

  HRESULT wait() {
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
    return Result;
  }

  // Records and runs one direct command list; returns the result of Close
  // or of the wait.
  HRESULT run(const std::function<void(ID3D12GraphicsCommandList1 *)> &Record) {
    ComPtr<ID3D12CommandAllocator> Allocator;
    ComPtr<ID3D12GraphicsCommandList1> List;
    HRESULT Result = Device->CreateCommandAllocator(
        D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&Allocator));
    if (SUCCEEDED(Result))
      Result = Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                         Allocator.Get(), nullptr,
                                         IID_PPV_ARGS(&List));
    if (FAILED(Result))
      return check("Create feedback command list", Result);
    Record(List.Get());
    Result = List->Close();
    if (FAILED(Result))
      return Result;
    ID3D12CommandList *Lists[] = {List.Get()};
    Queue->ExecuteCommandLists(1, Lists);
    return wait();
  }

  HRESULT committed(D3D12_HEAP_TYPE Type, const D3D12_RESOURCE_DESC1 &Desc,
                    D3D12_RESOURCE_STATES State, ComPtr<ID3D12Resource> &Out) {
    D3D12_HEAP_PROPERTIES Properties{Type};
    return Device8->CreateCommittedResource2(&Properties, D3D12_HEAP_FLAG_NONE,
                                             &Desc, State, nullptr, nullptr,
                                             IID_PPV_ARGS(&Out));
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
    return check("Create readback",
                 committed(D3D12_HEAP_TYPE_READBACK, bufferDesc(Bytes),
                           D3D12_RESOURCE_STATE_COPY_DEST, Out));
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

  HRESULT heap(UINT64 Bytes, ComPtr<ID3D12Heap> &Out) {
    D3D12_HEAP_DESC Desc{};
    Desc.SizeInBytes = Bytes;
    Desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    Desc.Alignment = Tile;
    return check("CreateHeap", Device->CreateHeap(&Desc, IID_PPV_ARGS(&Out)));
  }
};

// Compares a mode's report with the one stock WARP produced.
HRESULT finish(Context &Ctx, const char *Name, const char *Want) {
  const std::string &Got = Ctx.Report;
  if (Got == Want) {
    std::printf("Graphics feedback %s PASS\n", Name);
    return S_OK;
  }
  std::fprintf(
      stderr, "feedback %s report differs from stock\n--- got\n%s--- stock\n%s",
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

// An R8_UINT image of every subresource of a decoded texture.
struct Decoded {
  D3D12_RESOURCE_DESC1 Desc{};
  std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> Footprints;
  UINT64 Total = 0;
  std::vector<unsigned char> Bytes;

  void layout(ID3D12Device8 *Device) {
    UINT Count = Desc.MipLevels * Desc.DepthOrArraySize;
    Footprints.resize(Count);
    Device->GetCopyableFootprints1(&Desc, 0, Count, 0, Footprints.data(),
                                   nullptr, nullptr, &Total);
  }
  UINT count() const { return UINT(Footprints.size()); }
  unsigned char at(UINT Sub, UINT X, UINT Y) const {
    const auto &F = Footprints[Sub];
    return Bytes[F.Offset + UINT64(Y) * F.Footprint.RowPitch + X];
  }
  // Subresource Sub as runs of equal texels in a row, "X,Y*N=VV" separated
  // by ';', leaving out texels equal to Skip (unless it is negative), or "-"
  // when nothing is left.
  std::string text(UINT Sub, int Skip = -1) const {
    std::string Out;
    const auto &F = Footprints[Sub].Footprint;
    for (UINT Y = 0; Y < F.Height; ++Y) {
      for (UINT X = 0; X < F.Width;) {
        unsigned char V = at(Sub, X, Y);
        UINT N = 1;
        while (X + N < F.Width && at(Sub, X + N, Y) == V)
          ++N;
        if (int(V) != Skip) {
          char Run[48];
          std::snprintf(Run, sizeof(Run), "%s%u,%u*%u=%02x",
                        Out.empty() ? "" : ";", X, Y, N, V);
          Out += Run;
        }
        X += N;
      }
    }
    return Out.empty() ? "-" : Out;
  }
};

// Copies every subresource of Texture, in COPY_SOURCE, into Back.
void copyOut(ID3D12GraphicsCommandList *List, ID3D12Resource *Texture,
             ID3D12Resource *Back, const Decoded &D) {
  for (UINT S = 0; S < D.count(); ++S) {
    D3D12_TEXTURE_COPY_LOCATION Dst{Back,
                                    D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    Dst.PlacedFootprint = D.Footprints[S];
    D3D12_TEXTURE_COPY_LOCATION Src{Texture,
                                    D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    Src.SubresourceIndex = S;
    List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
  }
}

// Fills every subresource of Texture, in COPY_DEST, from Upload laid out
// by D.
void copyIn(ID3D12GraphicsCommandList *List, ID3D12Resource *Texture,
            ID3D12Resource *Upload, const Decoded &D) {
  for (UINT S = 0; S < D.count(); ++S) {
    D3D12_TEXTURE_COPY_LOCATION Src{Upload,
                                    D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    Src.PlacedFootprint = D.Footprints[S];
    D3D12_TEXTURE_COPY_LOCATION Dst{Texture,
                                    D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    Dst.SubresourceIndex = S;
    List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
  }
}

// The R8_UINT texture a feedback map of Desc decodes to: one mip for MinMip
// and every mip for MipRegionUsed, each mip region of mip 0 one texel.
D3D12_RESOURCE_DESC1 decodedDesc(const D3D12_RESOURCE_DESC1 &Desc) {
  UINT RW = Desc.SamplerFeedbackMipRegion.Width;
  UINT RH = Desc.SamplerFeedbackMipRegion.Height;
  UINT W = UINT((Desc.Width + RW - 1) / RW), H = (Desc.Height + RH - 1) / RH;
  UINT16 Mips = Desc.Format == MinMipFormat ? 1 : Desc.MipLevels;
  // MipRegionUsed decodes to as many mips as the map, so pad the decoded
  // texture to hold them.
  W = std::max(W, 1u << (Mips - 1));
  H = std::max(H, 1u << (Mips - 1));
  return textureDesc(DXGI_FORMAT_R8_UINT, W, H, Desc.DepthOrArraySize, Mips);
}

//===----------------------------------------------------------------------===//
// feedback-caps: F1 capability and format bits.
//===----------------------------------------------------------------------===//

const char *CapsReport = R"(SamplerFeedbackTier=100
format 189: support=0x00000000 0x00001020 0x00008000
  info=0x00000000 planes=1
  samples=1: 0x00000000 levels=1
  samples=2: 0x00000000 levels=0
  samples=4: 0x00000000 levels=0
format 190: support=0x00000000 0x00001020 0x00008000
  info=0x00000000 planes=1
  samples=1: 0x00000000 levels=1
  samples=2: 0x00000000 levels=0
  samples=4: 0x00000000 levels=0
device ok
)";

HRESULT exerciseCaps(Context &Ctx) {
  D3D12_FEATURE_DATA_D3D12_OPTIONS7 O7{};
  HRESULT Result = Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7,
                                                   &O7, sizeof(O7));
  if (FAILED(Result))
    return check("CheckFeatureSupport OPTIONS7", Result);
  Ctx.line("SamplerFeedbackTier=%d", O7.SamplerFeedbackTier);
  for (DXGI_FORMAT Format : {MinMipFormat, UsedFormat}) {
    D3D12_FEATURE_DATA_FORMAT_SUPPORT Support{Format};
    Result = Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,
                                             &Support, sizeof(Support));
    Ctx.line("format %d: support=0x%08lx 0x%08x 0x%08x", Format,
             static_cast<unsigned long>(Result), Support.Support1,
             Support.Support2);
    D3D12_FEATURE_DATA_FORMAT_INFO Info{Format};
    Result = Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &Info,
                                             sizeof(Info));
    Ctx.line("  info=0x%08lx planes=%u", static_cast<unsigned long>(Result),
             Info.PlaneCount);
    for (UINT Samples : {1u, 2u, 4u}) {
      D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS Levels{Format, Samples};
      Result = Ctx.Device->CheckFeatureSupport(
          D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &Levels, sizeof(Levels));
      Ctx.line("  samples=%u: 0x%08lx levels=%u", Samples,
               static_cast<unsigned long>(Result), Levels.NumQualityLevels);
    }
  }
  Ctx.line("device %s", Ctx.health().c_str());
  return finish(Ctx, "caps", CapsReport);
}

//===----------------------------------------------------------------------===//
// feedback-resources: F2 creation, validation, allocation and layouts.
//===----------------------------------------------------------------------===//

const char *ResourcesReport =
    R"(minmip 64x64 r4x4: create=0x00000000 size=65536 align=65536
  desc 64x64x1 mips=7 format=189 region=4x4x1 layout=0
  footprints total=32257: [0 189 64x64 pitch=256 rows=64 64] [16384 189 32x32 pitch=256 rows=32 32] [24576 189 16x16 pitch=256 rows=16 16] [28672 189 8x8 pitch=256 rows=8 8] [30720 189 4x4 pitch=256 rows=4 4] [31744 189 2x2 pitch=256 rows=2 2] [32256 189 1x1 pitch=256 rows=1 1]
used 64x64 r4x4: create=0x00000000 size=65536 align=65536
  desc 64x64x1 mips=7 format=190 region=4x4x1 layout=0
  footprints total=32257: [0 190 64x64 pitch=256 rows=64 64] [16384 190 32x32 pitch=256 rows=32 32] [24576 190 16x16 pitch=256 rows=16 16] [28672 190 8x8 pitch=256 rows=8 8] [30720 190 4x4 pitch=256 rows=4 4] [31744 190 2x2 pitch=256 rows=2 2] [32256 190 1x1 pitch=256 rows=1 1]
minmip r8x8: create=0x00000000 size=65536 align=65536
  desc 64x64x1 mips=7 format=189 region=8x8x1 layout=0
  footprints total=32257: [0 189 64x64 pitch=256 rows=64 64] [16384 189 32x32 pitch=256 rows=32 32] [24576 189 16x16 pitch=256 rows=16 16] [28672 189 8x8 pitch=256 rows=8 8] [30720 189 4x4 pitch=256 rows=4 4] [31744 189 2x2 pitch=256 rows=2 2] [32256 189 1x1 pitch=256 rows=1 1]
minmip r16x4: create=0x00000000 size=65536 align=65536
  desc 64x64x1 mips=7 format=189 region=16x4x1 layout=0
  footprints total=32257: [0 189 64x64 pitch=256 rows=64 64] [16384 189 32x32 pitch=256 rows=32 32] [24576 189 16x16 pitch=256 rows=16 16] [28672 189 8x8 pitch=256 rows=8 8] [30720 189 4x4 pitch=256 rows=4 4] [31744 189 2x2 pitch=256 rows=2 2] [32256 189 1x1 pitch=256 rows=1 1]
minmip r32x32: create=0x00000000 size=65536 align=65536
  desc 64x64x1 mips=7 format=189 region=32x32x1 layout=0
  footprints total=32257: [0 189 64x64 pitch=256 rows=64 64] [16384 189 32x32 pitch=256 rows=32 32] [24576 189 16x16 pitch=256 rows=16 16] [28672 189 8x8 pitch=256 rows=8 8] [30720 189 4x4 pitch=256 rows=4 4] [31744 189 2x2 pitch=256 rows=2 2] [32256 189 1x1 pitch=256 rows=1 1]
minmip r64x64: create=0x80070057 size=18446744073709551615 align=65536
minmip r128x128: create=0x80070057 size=18446744073709551615 align=65536
minmip r2x2: create=0x80070057 size=18446744073709551615 align=65536
minmip r1x1: create=0x80070057 size=18446744073709551615 align=65536
minmip r3x4: create=0x80070057 size=18446744073709551615 align=65536
minmip r0x0: create=0x80070057 size=18446744073709551615 align=65536
minmip r4x4x2: create=0x80070057 size=18446744073709551615 align=65536
minmip r4x4x0: create=0x00000000 size=65536 align=65536
  desc 64x64x1 mips=7 format=189 region=4x4x0 layout=0
  footprints total=32257: [0 189 64x64 pitch=256 rows=64 64] [16384 189 32x32 pitch=256 rows=32 32] [24576 189 16x16 pitch=256 rows=16 16] [28672 189 8x8 pitch=256 rows=8 8] [30720 189 4x4 pitch=256 rows=4 4] [31744 189 2x2 pitch=256 rows=2 2] [32256 189 1x1 pitch=256 rows=1 1]
minmip 100x60 r8x8: create=0x00000000 size=65536 align=65536
  desc 100x60x1 mips=7 format=189 region=8x8x1 layout=0
  footprints total=30721: [0 189 100x60 pitch=256 rows=60 100] [15360 189 50x30 pitch=256 rows=30 50] [23040 189 25x15 pitch=256 rows=15 25] [27136 189 12x7 pitch=256 rows=7 12] [29184 189 6x3 pitch=256 rows=3 6] [30208 189 3x1 pitch=256 rows=1 3] [30720 189 1x1 pitch=256 rows=1 1]
minmip 4096x4096 r4x4: create=0x00000000 size=4194304 align=65536
  desc 4096x4096x1 mips=13 format=189 region=4x4x1 layout=0
  footprints total=22412801: [0 189 4096x4096 pitch=4096 rows=4096 4096] [16777216 189 2048x2048 pitch=2048 rows=2048 2048] [20971520 189 1024x1024 pitch=1024 rows=1024 1024] [22020096 189 512x512 pitch=512 rows=512 512] [22282240 189 256x256 pitch=256 rows=256 256] [22347776 189 128x128 pitch=256 rows=128 128] [22380544 189 64x64 pitch=256 rows=64 64] [22396928 189 32x32 pitch=256 rows=32 32]
minmip 4000x4000 r4x4: create=0x00000000 size=4063232 align=65536
  desc 4000x4000x1 mips=1 format=189 region=4x4x1 layout=0
  footprints total=16383904: [0 189 4000x4000 pitch=4096 rows=4000 4000]
used 4000x3000 r16x8 array 3: create=0x00000000 size=1179648 align=65536
  desc 4000x3000x3 mips=1 format=190 region=16x8x1 layout=0
  footprints total=36863904: [0 190 4000x3000 pitch=4096 rows=3000 4000] [12288000 190 4000x3000 pitch=4096 rows=3000 4000] [24576000 190 4000x3000 pitch=4096 rows=3000 4000]
minmip 520x520 r4x4 array 3: create=0x00000000 size=262144 align=65536
  desc 520x520x3 mips=1 format=189 region=4x4x1 layout=0
  footprints total=1197832: [0 189 520x520 pitch=768 rows=520 520] [399360 189 520x520 pitch=768 rows=520 520] [798720 189 520x520 pitch=768 rows=520 520]
minmip 16384x16384 r4x4: create=0x00000000 size=67108864 align=65536
  desc 16384x16384x1 mips=1 format=189 region=4x4x1 layout=0
  footprints total=268435456: [0 189 16384x16384 pitch=16384 rows=16384 16384]
used 100x60 r8x16: create=0x00000000 size=65536 align=65536
  desc 100x60x1 mips=7 format=190 region=8x16x1 layout=0
  footprints total=30721: [0 190 100x60 pitch=256 rows=60 100] [15360 190 50x30 pitch=256 rows=30 50] [23040 190 25x15 pitch=256 rows=15 25] [27136 190 12x7 pitch=256 rows=7 12] [29184 190 6x3 pitch=256 rows=3 6] [30208 190 3x1 pitch=256 rows=1 3] [30720 190 1x1 pitch=256 rows=1 1]
minmip array 6: create=0x00000000 size=65536 align=65536
  desc 64x64x6 mips=7 format=189 region=4x4x1 layout=0
  footprints total=196097: [0 189 64x64 pitch=256 rows=64 64] [16384 189 32x32 pitch=256 rows=32 32] [24576 189 16x16 pitch=256 rows=16 16] [28672 189 8x8 pitch=256 rows=8 8] [30720 189 4x4 pitch=256 rows=4 4] [31744 189 2x2 pitch=256 rows=2 2] [32256 189 1x1 pitch=256 rows=1 1] [32768 189 64x64 pitch=256 rows=64 64]
used array 6: create=0x00000000 size=65536 align=65536
  desc 64x64x6 mips=7 format=190 region=4x4x1 layout=0
  footprints total=196097: [0 190 64x64 pitch=256 rows=64 64] [16384 190 32x32 pitch=256 rows=32 32] [24576 190 16x16 pitch=256 rows=16 16] [28672 190 8x8 pitch=256 rows=8 8] [30720 190 4x4 pitch=256 rows=4 4] [31744 190 2x2 pitch=256 rows=2 2] [32256 190 1x1 pitch=256 rows=1 1] [32768 190 64x64 pitch=256 rows=64 64]
minmip mips 1: create=0x00000000 size=65536 align=65536
  desc 64x64x1 mips=1 format=189 region=4x4x1 layout=0
  footprints total=16192: [0 189 64x64 pitch=256 rows=64 64]
minmip mips 0: create=0x00000000 size=65536 align=65536
  desc 64x64x1 mips=7 format=189 region=4x4x1 layout=0
  footprints total=0:
minmip placed: create=0x00000000 size=65536 align=65536
  desc 64x64x1 mips=7 format=189 region=4x4x1 layout=0
  footprints total=32257: [0 189 64x64 pitch=256 rows=64 64] [16384 189 32x32 pitch=256 rows=32 32] [24576 189 16x16 pitch=256 rows=16 16] [28672 189 8x8 pitch=256 rows=8 8] [30720 189 4x4 pitch=256 rows=4 4] [31744 189 2x2 pitch=256 rows=2 2] [32256 189 1x1 pitch=256 rows=1 1]
used placed array: create=0x00000000 size=65536 align=65536
  desc 64x64x3 mips=7 format=190 region=8x8x1 layout=0
  footprints total=97793: [0 190 64x64 pitch=256 rows=64 64] [16384 190 32x32 pitch=256 rows=32 32] [24576 190 16x16 pitch=256 rows=16 16] [28672 190 8x8 pitch=256 rows=8 8] [30720 190 4x4 pitch=256 rows=4 4] [31744 190 2x2 pitch=256 rows=2 2] [32256 190 1x1 pitch=256 rows=1 1] [32768 190 64x64 pitch=256 rows=64 64]
minmip no uav: create=0x80070057 size=65536 align=65536
minmip render target: create=0x80070057 size=18446744073709551615 align=65536
minmip row major: create=0x80070057 size=65536 align=65536
minmip 64kb: create=0x80070057 size=18446744073709551615 align=65536
minmip msaa: create=0x80070057 size=18446744073709551615 align=65536
minmip 1d: create=0x80070057 size=18446744073709551615 align=65536
minmip 3d: create=0x80070057 size=18446744073709551615 align=65536
minmip without region: create=0x80070057 size=18446744073709551615 align=65536
rgba8 with region: create=0x80070057 size=18446744073709551615 align=65536
minmip reserved: create=0x80070057
device ok
)";

void describe(Context &Ctx, const char *Name, const D3D12_RESOURCE_DESC1 &Desc,
              bool Placed) {
  D3D12_RESOURCE_ALLOCATION_INFO1 Each{};
  D3D12_RESOURCE_ALLOCATION_INFO Info =
      Ctx.Device8->GetResourceAllocationInfo2(0, 1, &Desc, &Each);
  ComPtr<ID3D12Resource> Resource;
  HRESULT Result;
  ComPtr<ID3D12Heap> Heap;
  if (Placed) {
    Result = Ctx.heap(16 * Tile, Heap);
    if (SUCCEEDED(Result))
      Result = Ctx.Device8->CreatePlacedResource1(
          Heap.Get(), 0, &Desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
          IID_PPV_ARGS(&Resource));
  } else {
    Result = Ctx.committed(D3D12_HEAP_TYPE_DEFAULT, Desc,
                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS, Resource);
  }
  Ctx.line("%s: create=0x%08lx size=%llu align=%llu", Name,
           static_cast<unsigned long>(Result),
           static_cast<unsigned long long>(Info.SizeInBytes),
           static_cast<unsigned long long>(Info.Alignment));
  if (FAILED(Result))
    return;
  ComPtr<ID3D12Resource2> Resource2;
  if (SUCCEEDED(Resource.As(&Resource2))) {
    D3D12_RESOURCE_DESC1 Got = Resource2->GetDesc1();
    Ctx.line("  desc %llux%ux%u mips=%u format=%d region=%ux%ux%u layout=%d",
             static_cast<unsigned long long>(Got.Width), Got.Height,
             Got.DepthOrArraySize, Got.MipLevels, Got.Format,
             Got.SamplerFeedbackMipRegion.Width,
             Got.SamplerFeedbackMipRegion.Height,
             Got.SamplerFeedbackMipRegion.Depth, Got.Layout);
  }
  UINT Count = Desc.MipLevels * Desc.DepthOrArraySize;
  std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> Footprints(Count);
  std::vector<UINT> Rows(Count);
  std::vector<UINT64> RowBytes(Count);
  UINT64 Total = 0;
  Ctx.Device8->GetCopyableFootprints1(&Desc, 0, Count, 0, Footprints.data(),
                                      Rows.data(), RowBytes.data(), &Total);
  std::string Text = "  footprints total=" + std::to_string(Total) + ":";
  for (UINT S = 0; S < Count && S < 8; ++S) {
    const auto &F = Footprints[S];
    char Item[128];
    std::snprintf(Item, sizeof(Item), " [%llu %d %ux%u pitch=%u rows=%u %llu]",
                  static_cast<unsigned long long>(F.Offset), F.Footprint.Format,
                  F.Footprint.Width, F.Footprint.Height, F.Footprint.RowPitch,
                  Rows[S], static_cast<unsigned long long>(RowBytes[S]));
    Text += Item;
  }
  Ctx.line("%s", Text.c_str());
}

HRESULT exerciseResources(Context &Ctx) {
  struct Case {
    const char *Name;
    D3D12_RESOURCE_DESC1 Desc;
    bool Placed;
  };
  auto Feedback = [](DXGI_FORMAT Format, UINT W, UINT H, UINT16 Array,
                     UINT16 Mips, UINT RW, UINT RH, UINT RD = 1) {
    D3D12_RESOURCE_DESC1 Desc = feedbackDesc(Format, W, H, Array, Mips, RW, RH);
    Desc.SamplerFeedbackMipRegion.Depth = RD;
    return Desc;
  };
  std::vector<Case> Cases = {
      {"minmip 64x64 r4x4", Feedback(MinMipFormat, 64, 64, 1, 7, 4, 4), false},
      {"used 64x64 r4x4", Feedback(UsedFormat, 64, 64, 1, 7, 4, 4), false},
      {"minmip r8x8", Feedback(MinMipFormat, 64, 64, 1, 7, 8, 8), false},
      {"minmip r16x4", Feedback(MinMipFormat, 64, 64, 1, 7, 16, 4), false},
      {"minmip r32x32", Feedback(MinMipFormat, 64, 64, 1, 7, 32, 32), false},
      {"minmip r64x64", Feedback(MinMipFormat, 64, 64, 1, 7, 64, 64), false},
      {"minmip r128x128", Feedback(MinMipFormat, 64, 64, 1, 7, 128, 128),
       false},
      {"minmip r2x2", Feedback(MinMipFormat, 64, 64, 1, 7, 2, 2), false},
      {"minmip r1x1", Feedback(MinMipFormat, 64, 64, 1, 7, 1, 1), false},
      {"minmip r3x4", Feedback(MinMipFormat, 64, 64, 1, 7, 3, 4), false},
      {"minmip r0x0", Feedback(MinMipFormat, 64, 64, 1, 7, 0, 0), false},
      {"minmip r4x4x2", Feedback(MinMipFormat, 64, 64, 1, 7, 4, 4, 2), false},
      {"minmip r4x4x0", Feedback(MinMipFormat, 64, 64, 1, 7, 4, 4, 0), false},
      {"minmip 100x60 r8x8", Feedback(MinMipFormat, 100, 60, 1, 7, 8, 8),
       false},
      {"minmip 4096x4096 r4x4", Feedback(MinMipFormat, 4096, 4096, 1, 13, 4, 4),
       false},
      {"minmip 4000x4000 r4x4", Feedback(MinMipFormat, 4000, 4000, 1, 1, 4, 4),
       false},
      {"used 4000x3000 r16x8 array 3",
       Feedback(UsedFormat, 4000, 3000, 3, 1, 16, 8), false},
      {"minmip 520x520 r4x4 array 3",
       Feedback(MinMipFormat, 520, 520, 3, 1, 4, 4), false},
      {"minmip 16384x16384 r4x4",
       Feedback(MinMipFormat, 16384, 16384, 1, 1, 4, 4), false},
      {"used 100x60 r8x16", Feedback(UsedFormat, 100, 60, 1, 7, 8, 16), false},
      {"minmip array 6", Feedback(MinMipFormat, 64, 64, 6, 7, 4, 4), false},
      {"used array 6", Feedback(UsedFormat, 64, 64, 6, 7, 4, 4), false},
      {"minmip mips 1", Feedback(MinMipFormat, 64, 64, 1, 1, 4, 4), false},
      {"minmip mips 0", Feedback(MinMipFormat, 64, 64, 1, 0, 4, 4), false},
      {"minmip placed", Feedback(MinMipFormat, 64, 64, 1, 7, 4, 4), true},
      {"used placed array", Feedback(UsedFormat, 64, 64, 3, 7, 8, 8), true},
  };
  auto NoUAV = Feedback(MinMipFormat, 64, 64, 1, 7, 4, 4);
  NoUAV.Flags = D3D12_RESOURCE_FLAG_NONE;
  Cases.push_back({"minmip no uav", NoUAV, false});
  auto RT = Feedback(MinMipFormat, 64, 64, 1, 7, 4, 4);
  RT.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  Cases.push_back({"minmip render target", RT, false});
  auto RowMajor = Feedback(MinMipFormat, 64, 64, 1, 1, 4, 4);
  RowMajor.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  Cases.push_back({"minmip row major", RowMajor, false});
  auto Swizzle = Feedback(MinMipFormat, 64, 64, 1, 7, 4, 4);
  Swizzle.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
  Cases.push_back({"minmip 64kb", Swizzle, false});
  auto Msaa = Feedback(MinMipFormat, 64, 64, 1, 1, 4, 4);
  Msaa.SampleDesc.Count = 4;
  Cases.push_back({"minmip msaa", Msaa, false});
  auto Tex1D = Feedback(MinMipFormat, 64, 1, 1, 7, 4, 1);
  Tex1D.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
  Cases.push_back({"minmip 1d", Tex1D, false});
  auto Tex3D = Feedback(MinMipFormat, 64, 64, 4, 1, 4, 4);
  Tex3D.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
  Cases.push_back({"minmip 3d", Tex3D, false});
  auto NoRegion = textureDesc(MinMipFormat, 64, 64, 1, 7, {}, UAV);
  Cases.push_back({"minmip without region", NoRegion, false});
  auto Plain =
      textureDesc(DXGI_FORMAT_R8G8B8A8_UNORM, 64, 64, 1, 7, {4, 4, 1}, UAV);
  Cases.push_back({"rgba8 with region", Plain, false});
  for (const Case &C : Cases)
    describe(Ctx, C.Name, C.Desc, C.Placed);
  // A reserved feedback map; the reserved creation paths take no region.
  {
    D3D12_RESOURCE_DESC Desc{};
    Desc.Dimension = T2;
    Desc.Width = 64;
    Desc.Height = 64;
    Desc.DepthOrArraySize = 1;
    Desc.MipLevels = 7;
    Desc.Format = MinMipFormat;
    Desc.SampleDesc.Count = 1;
    Desc.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
    Desc.Flags = UAV;
    ComPtr<ID3D12Resource> Reserved;
    HRESULT Result = Ctx.Device->CreateReservedResource(
        &Desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
        IID_PPV_ARGS(&Reserved));
    Ctx.line("minmip reserved: create=0x%08lx",
             static_cast<unsigned long>(Result));
  }
  Ctx.line("device %s", Ctx.health().c_str());
  return finish(Ctx, "resources", ResourcesReport);
}

//===----------------------------------------------------------------------===//
// Shared state of the modes that write and decode feedback maps.
//===----------------------------------------------------------------------===//

D3D12_SAMPLER_DESC samplerDesc(
    D3D12_FILTER Filter,
    D3D12_TEXTURE_ADDRESS_MODE Address = D3D12_TEXTURE_ADDRESS_MODE_CLAMP) {
  D3D12_SAMPLER_DESC Desc{};
  Desc.Filter = Filter;
  Desc.AddressU = Desc.AddressV = Desc.AddressW = Address;
  Desc.MaxAnisotropy = 16;
  Desc.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
  Desc.MaxLOD = D3D12_FLOAT32_MAX;
  return Desc;
}

// Root constants b0, then a table of t0-t1 and u0-u3, then a table of s0.
struct Bench {
  Context &Ctx;
  ComPtr<ID3D12RootSignature> Root;
  ComPtr<ID3D12DescriptorHeap> Views, CpuViews, Samplers;
  UINT ViewSize = 0;

  explicit Bench(Context &Ctx) : Ctx(Ctx) {}

  HRESULT shader(const wchar_t *Entry, D3D12_SHADER_BYTECODE &Code) {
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

  HRESULT init() {
    D3D12_DESCRIPTOR_RANGE Ranges[3] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 4, 0, 0, 2},
        {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 0, 0, 0}};
    D3D12_ROOT_PARAMETER Params[3]{};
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
        check("Serialize feedback root",
              D3D12SerializeRootSignature(&Desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                          &Blob, &Error));
    if (SUCCEEDED(Result))
      Result = check("Create feedback root",
                     Ctx.Device->CreateRootSignature(
                         0, Blob->GetBufferPointer(), Blob->GetBufferSize(),
                         IID_PPV_ARGS(&Root)));
    D3D12_DESCRIPTOR_HEAP_DESC ViewDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 6,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    D3D12_DESCRIPTOR_HEAP_DESC CpuDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                                       6};
    D3D12_DESCRIPTOR_HEAP_DESC SamplerDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    if (SUCCEEDED(Result))
      Result = check("Create view heap", Ctx.Device->CreateDescriptorHeap(
                                             &ViewDesc, IID_PPV_ARGS(&Views)));
    if (SUCCEEDED(Result))
      Result = check(
          "Create CPU view heap",
          Ctx.Device->CreateDescriptorHeap(&CpuDesc, IID_PPV_ARGS(&CpuViews)));
    if (SUCCEEDED(Result))
      Result = check("Create sampler heap",
                     Ctx.Device->CreateDescriptorHeap(&SamplerDesc,
                                                      IID_PPV_ARGS(&Samplers)));
    if (FAILED(Result))
      return Result;
    ViewSize = Ctx.Device->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    for (UINT Slot = 0; Slot < 2; ++Slot)
      textureSRV(nullptr, Slot, Slot == 1);
    sampler(samplerDesc(D3D12_FILTER_MIN_MAG_MIP_POINT));
    return S_OK;
  }

  D3D12_CPU_DESCRIPTOR_HANDLE slot(UINT Index, bool Cpu = false) {
    auto Handle =
        (Cpu ? CpuViews : Views)->GetCPUDescriptorHandleForHeapStart();
    Handle.ptr += SIZE_T(Index) * ViewSize;
    return Handle;
  }
  D3D12_GPU_DESCRIPTOR_HANDLE gpuSlot(UINT Index) {
    auto Handle = Views->GetGPUDescriptorHandleForHeapStart();
    Handle.ptr += UINT64(Index) * ViewSize;
    return Handle;
  }

  void textureSRV(ID3D12Resource *Resource, UINT Slot, bool Array,
                  UINT MostDetailed = 0, float Clamp = 0) {
    D3D12_SHADER_RESOURCE_VIEW_DESC Desc{};
    Desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    Desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (Array) {
      Desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
      Desc.Texture2DArray.MostDetailedMip = MostDetailed;
      Desc.Texture2DArray.MipLevels = UINT(-1);
      Desc.Texture2DArray.ArraySize = Resource ? UINT(-1) : 1;
      Desc.Texture2DArray.ResourceMinLODClamp = Clamp;
      if (Resource)
        Desc.Texture2DArray.ArraySize = Resource->GetDesc().DepthOrArraySize;
    } else {
      Desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      Desc.Texture2D.MostDetailedMip = MostDetailed;
      Desc.Texture2D.MipLevels = UINT(-1);
      Desc.Texture2D.ResourceMinLODClamp = Clamp;
    }
    Ctx.Device->CreateShaderResourceView(Resource, &Desc, slot(Slot));
  }

  // Feedback UAV u<Slot> in both heaps.
  void feedbackUAV(ID3D12Resource *Paired, ID3D12Resource *Map, UINT Slot) {
    for (bool Cpu : {false, true})
      Ctx.Device8->CreateSamplerFeedbackUnorderedAccessView(
          Paired, Map, slot(2 + Slot, Cpu));
  }

  void sampler(const D3D12_SAMPLER_DESC &Desc) {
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

  // Clears u<Slot>, which holds Map, with ClearUnorderedAccessViewUint.
  void clear(ID3D12GraphicsCommandList *List, ID3D12Resource *Map, UINT Slot,
             const UINT (&Values)[4] = {0, 0, 0, 0},
             const D3D12_RECT *Rect = nullptr) {
    ID3D12DescriptorHeap *Heaps[] = {Views.Get(), Samplers.Get()};
    List->SetDescriptorHeaps(2, Heaps);
    List->ClearUnorderedAccessViewUint(gpuSlot(2 + Slot), slot(2 + Slot, true),
                                       Map, Values, Rect ? 1 : 0, Rect);
  }

  HRESULT compute(const wchar_t *Entry, ComPtr<ID3D12PipelineState> &State) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC Desc{};
    Desc.pRootSignature = Root.Get();
    HRESULT Result = shader(Entry, Desc.CS);
    if (SUCCEEDED(Result))
      Result =
          Ctx.Device->CreateComputePipelineState(&Desc, IID_PPV_ARGS(&State));
    return Result;
  }

  // A pipeline without render targets that runs VS and, unless null, PS.
  HRESULT graphics(const wchar_t *VS, const wchar_t *PS, bool Points,
                   ComPtr<ID3D12PipelineState> &State) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc{};
    Desc.pRootSignature = Root.Get();
    HRESULT Result = shader(VS, Desc.VS);
    if (SUCCEEDED(Result) && PS)
      Result = shader(PS, Desc.PS);
    if (FAILED(Result))
      return Result;
    Desc.SampleMask = UINT_MAX;
    Desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    Desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    Desc.RasterizerState.DepthClipEnable = TRUE;
    Desc.PrimitiveTopologyType = Points
                                     ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT
                                     : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    Desc.SampleDesc.Count = 1;
    return Ctx.Device->CreateGraphicsPipelineState(&Desc, IID_PPV_ARGS(&State));
  }
};

// A paired texture and its MinMip and MipRegionUsed feedback maps in u0-u1
// (2D) or u2-u3 (arrays), with the textures they decode to.
struct Maps {
  ComPtr<ID3D12Resource> Paired, MinMip, Used, MinMipOut, UsedOut;
  D3D12_RESOURCE_DESC1 MinMipDesc{}, UsedDesc{};
  Decoded MinMipDecoded, UsedDecoded;
  // Where the MipRegionUsed results start in Back: placed footprints need
  // D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT.
  UINT64 UsedBase = 0;
  ComPtr<ID3D12Resource> Back;
  bool Array = false;

  HRESULT init(Bench &B, UINT W, UINT H, UINT16 Layers, UINT16 Mips, UINT RW,
               UINT RH, bool IsArray, bool Reserved = false) {
    Context &Ctx = B.Ctx;
    Array = IsArray;
    auto PairedDesc =
        textureDesc(DXGI_FORMAT_R8G8B8A8_UNORM, W, H, Layers, Mips);
    HRESULT Result;
    if (Reserved) {
      PairedDesc.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
      D3D12_RESOURCE_DESC Legacy{};
      std::memcpy(&Legacy, &PairedDesc, sizeof(Legacy));
      Result = Ctx.Device->CreateReservedResource(
          &Legacy, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, nullptr,
          IID_PPV_ARGS(&Paired));
    } else {
      Result = Ctx.committed(D3D12_HEAP_TYPE_DEFAULT, PairedDesc,
                             D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, Paired);
    }
    if (FAILED(Result))
      return check("Create paired texture", Result);
    MinMipDesc = feedbackDesc(MinMipFormat, W, H, Layers, Mips, RW, RH);
    UsedDesc = feedbackDesc(UsedFormat, W, H, Layers, Mips, RW, RH);
    Result = Ctx.committed(D3D12_HEAP_TYPE_DEFAULT, MinMipDesc,
                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS, MinMip);
    if (SUCCEEDED(Result))
      Result = Ctx.committed(D3D12_HEAP_TYPE_DEFAULT, UsedDesc,
                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS, Used);
    if (FAILED(Result))
      return check("Create feedback maps", Result);
    MinMipDecoded.Desc = decodedDesc(MinMipDesc);
    UsedDecoded.Desc = decodedDesc(UsedDesc);
    MinMipDecoded.layout(Ctx.Device8.Get());
    UsedDecoded.layout(Ctx.Device8.Get());
    UsedBase =
        (MinMipDecoded.Total + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) &
        ~UINT64(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
    Result = Ctx.committed(D3D12_HEAP_TYPE_DEFAULT, MinMipDecoded.Desc,
                           D3D12_RESOURCE_STATE_RESOLVE_DEST, MinMipOut);
    if (SUCCEEDED(Result))
      Result = Ctx.committed(D3D12_HEAP_TYPE_DEFAULT, UsedDecoded.Desc,
                             D3D12_RESOURCE_STATE_RESOLVE_DEST, UsedOut);
    if (SUCCEEDED(Result))
      Result = Ctx.readback(UsedBase + UsedDecoded.Total, Back);
    if (FAILED(Result))
      return check("Create decoded textures", Result);
    bind(B);
    return S_OK;
  }

  void bind(Bench &B) {
    B.textureSRV(Paired.Get(), Array ? 1 : 0, Array);
    B.feedbackUAV(Paired.Get(), MinMip.Get(), Array ? 2 : 0);
    B.feedbackUAV(Paired.Get(), Used.Get(), Array ? 3 : 1);
  }

  void clear(Bench &B, ID3D12GraphicsCommandList *List) {
    B.clear(List, MinMip.Get(), Array ? 2 : 0);
    B.clear(List, Used.Get(), Array ? 3 : 1);
    uavBarrier(List);
  }

  // Decodes both maps, which are in UNORDERED_ACCESS, and copies the
  // results to Back.
  void decode(ID3D12GraphicsCommandList1 *List) {
    uavBarrier(List);
    for (auto *Map : {MinMip.Get(), Used.Get()})
      transition(List, Map, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                 D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
    List->ResolveSubresourceRegion(
        MinMipOut.Get(), UINT_MAX, 0, 0, MinMip.Get(), UINT_MAX, nullptr,
        DXGI_FORMAT_R8_UINT, D3D12_RESOLVE_MODE_DECODE_SAMPLER_FEEDBACK);
    List->ResolveSubresourceRegion(UsedOut.Get(), UINT_MAX, 0, 0, Used.Get(),
                                   UINT_MAX, nullptr, DXGI_FORMAT_R8_UINT,
                                   D3D12_RESOLVE_MODE_DECODE_SAMPLER_FEEDBACK);
    for (auto *Map : {MinMip.Get(), Used.Get()})
      transition(List, Map, D3D12_RESOURCE_STATE_RESOLVE_SOURCE,
                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    for (auto *Out : {MinMipOut.Get(), UsedOut.Get()})
      transition(List, Out, D3D12_RESOURCE_STATE_RESOLVE_DEST,
                 D3D12_RESOURCE_STATE_COPY_SOURCE);
    copyOut(List, MinMipOut.Get(), Back.Get(), MinMipDecoded);
    Decoded Shifted = UsedDecoded;
    for (auto &F : Shifted.Footprints)
      F.Offset += UsedBase;
    copyOut(List, UsedOut.Get(), Back.Get(), Shifted);
    for (auto *Out : {MinMipOut.Get(), UsedOut.Get()})
      transition(List, Out, D3D12_RESOURCE_STATE_COPY_SOURCE,
                 D3D12_RESOURCE_STATE_RESOLVE_DEST);
  }

  HRESULT fetch(Context &Ctx) {
    std::vector<unsigned char> Bytes;
    HRESULT Result = Ctx.read(Back.Get(), UsedBase + UsedDecoded.Total, Bytes);
    if (FAILED(Result))
      return Result;
    MinMipDecoded.Bytes.assign(Bytes.begin(),
                               Bytes.begin() + MinMipDecoded.Total);
    UsedDecoded.Bytes.assign(Bytes.begin() + UsedBase, Bytes.end());
    return S_OK;
  }

  // Reports the decoded maps: MinMip per slice, then MipRegionUsed per
  // slice and mip.
  void report(Context &Ctx, const char *Name) {
    std::string Text = std::string(Name) + ":";
    UINT Layers = MinMipDesc.DepthOrArraySize;
    UINT Mips = UsedDecoded.Desc.MipLevels;
    for (UINT L = 0; L < Layers; ++L) {
      Text += (Layers > 1 ? " [" + std::to_string(L) + "]" : "") +
              " min=" + MinMipDecoded.text(L, 0xff) + " used=";
      for (UINT M = 0; M < Mips; ++M)
        Text += (M ? "," : "") + UsedDecoded.text(L * Mips + M, 0);
    }
    Ctx.line("%s", Text.c_str());
  }
};

std::uint32_t bitsOf(float Value) {
  std::uint32_t Bits;
  std::memcpy(&Bits, &Value, 4);
  return Bits;
}

// Root constants of GraphicsSamplerFeedback.hlsl.
std::array<std::uint32_t, 8> params(float U, float V, float Lod, UINT Slice = 0,
                                    float DXU = 0, float DXV = 0, float DYU = 0,
                                    float DYV = 0) {
  return {bitsOf(U),   bitsOf(V),   bitsOf(Lod), Slice,
          bitsOf(DXU), bitsOf(DXV), bitsOf(DYU), bitsOf(DYV)};
}

//===----------------------------------------------------------------------===//
// feedback-write: F3 shader writes in compute, vertex and pixel shaders.
//===----------------------------------------------------------------------===//

const char *WriteReport = R"(level centre: min=4,4*1=00 used=-,-,-,-,-,-
level corner: min=0,0*1=00 used=0,0*4=ff;0,1*4=ff;0,2*4=ff;0,3*4=ff,-,-,-,-,-
level edge: min=1,7*1=00 used=-,-,-,-,-,-
level before edge: min=0,4*1=00 used=-,-,-,-,-,-
level 1: min=2,4*1=01 used=-,-,-,-,-,-
level 2: min=2,4*1=02 used=-,-,2,4*1=ff,-,-,-
level 3: min=2,4*1=03 used=-,-,-,1,2*1=ff,-,-
level 5: min=2,4*1=05 used=-,-,-,-,-,0,0*1=ff
level 7: min=2,4*1=05 used=-,-,-,-,-,0,0*1=ff
level -1: min=2,4*1=00 used=-,-,-,-,-,-
level 1.4: min=2,4*1=01 used=-,-,-,-,-,-
level 1.5: min=2,4*1=02 used=-,-,2,4*1=ff,-,-,-
level 1.6: min=2,4*1=02 used=-,-,2,4*1=ff,-,-,-
bilinear edge: min=0,0*2=00;0,1*2=00 used=0,0*8=ff;0,1*8=ff;0,2*8=ff;0,3*8=ff;0,4*8=ff;0,5*8=ff;0,6*8=ff;0,7*8=ff,-,-,-,-,-
bilinear centre: min=1,1*2=00;1,2*2=00 used=4,4*4=ff;4,5*4=ff;4,6*4=ff;4,7*4=ff,-,-,-,-,-
bilinear quarter: min=0,0*2=00;0,1*2=00 used=0,0*8=ff;0,1*8=ff;0,2*8=ff;0,3*8=ff;0,4*8=ff;0,5*8=ff;0,6*8=ff;0,7*8=ff,-,-,-,-,-
bilinear mip 1: min=1,1*2=01;1,2*2=01 used=-,2,2*4=ff;2,3*4=ff;2,4*4=ff;2,5*4=ff,-,-,-,-
trilinear 1.5: min=1,4*2=01;1,5*2=01 used=-,-,1,4*2=ff;1,5*2=ff,-,-,-
trilinear 1.25: min=1,4*2=01;1,5*2=01 used=-,-,1,4*2=ff;1,5*2=ff,-,-,-
trilinear 5.5: min=1,4*2=05;1,5*2=05 used=-,-,-,-,-,0,0*1=ff
anisotropic: min=1,4*2=01;1,5*2=01 used=-,-,1,4*2=ff;1,5*2=ff,-,-,-
minimum: min=1,4*2=01;1,5*2=01 used=-,-,1,4*2=ff;1,5*2=ff,-,-,-
clamp outside: min=7,0*1=00 used=-,-,-,-,-,-
border outside: min=7,3*1=00;7,4*1=00 used=-,-,-,-,-,-
border edge: min=7,3*1=00;7,4*1=00 used=-,-,-,-,-,-
wrap edge: min=0,3*1=00;7,3*1=00;0,4*1=00;7,4*1=00 used=-,-,-,-,-,-
wrap outside: min=1,5*2=00;1,6*2=00 used=-,-,-,-,-,-
mirror outside: min=5,1*1=00 used=-,-,-,-,-,-
sampler bias: min=2,4*1=01 used=-,-,-,-,-,-
sampler lod range: min=2,4*1=02 used=-,-,2,4*1=ff,-,-,-
sampler lod range low: min=2,4*1=01 used=-,-,-,-,-,-
most detailed 1: min=2,4*1=00 used=-,-,-,-,-,-
most detailed 1 level 2: min=2,4*1=02 used=-,-,2,4*1=ff,-,-,-
view clamp: min=2,4*1=03 used=-,-,-,1,2*1=ff,-,-
grad 1: min=2,4*1=00 used=-,-,-,-,-,-
grad 4: min=2,4*1=02 used=-,-,2,4*1=ff,-,-,-
grad anisotropic: min=2,4*1=03 used=-,-,-,1,2*1=ff,-,-
grad anisotropic filter: min=0,4*7=00;0,5*7=00 used=-,-,-,-,-,-
grad trilinear: min=1,4*2=01;1,5*2=01 used=-,-,1,4*2=ff;1,5*2=ff,-,-,-
grad clamp: min=2,4*1=00 used=-,-,-,-,-,-
grad clamp low: min=2,4*1=03 used=-,-,-,1,2*1=ff,-,-
vertex level 2: min=6,1*1=02 used=-,-,6,1*1=ff,-,-,-
pixel level 0: min=0,0*8=00;0,1*8=00;0,2*8=00;0,3*8=00;0,4*8=00;0,5*8=00;0,6*8=00;0,7*8=00 used=0,0*8=ff;0,1*8=ff;0,2*8=ff;0,3*8=ff;0,4*8=ff;0,5*8=ff;0,6*8=ff;0,7*8=ff,-,-,-,-,-
pixel level 2: min=0,0*8=02;0,1*8=02;0,2*8=02;0,3*8=02;0,4*8=02;0,5*8=02;0,6*8=02;0,7*8=02 used=-,-,0,0*8=ff;0,1*8=ff;0,2*8=ff;0,3*8=ff;0,4*8=ff;0,5*8=ff;0,6*8=ff;0,7*8=ff,-,-,-
pixel partial: min=4,2*2=00;4,3*2=00 used=-,-,-,-,-,-
pixel anisotropic: min=0,0*8=01;0,1*8=01;0,2*8=01;0,3*8=01 used=-,0,0*8=ff;0,1*8=ff;0,2*8=ff;0,3*8=ff;0,4*8=ff;0,5*8=ff;0,6*8=ff;0,7*8=ff,-,-,-,-
pixel trilinear: min=0,0*7=00;0,1*7=00;0,2*7=00;0,3*7=00;0,4*7=00;0,5*7=00;0,6*7=00 used=0,0*8=ff;0,1*8=ff;0,2*8=ff;0,3*8=ff;0,4*8=ff;0,5*8=ff;0,6*8=ff;0,7*8=ff,0,0*8=ff;0,1*8=ff;0,2*8=ff;0,3*8=ff;0,4*8=ff;0,5*8=ff;0,6*8=ff;0,7*8=ff,-,-,-,-
pixel bias 1: min=0,0*4=01;0,1*4=01;0,2*4=01;0,3*4=01 used=-,0,0*8=ff;0,1*8=ff;0,2*8=ff;0,3*8=ff;0,4*8=ff;0,5*8=ff;0,6*8=ff;0,7*8=ff,-,-,-,-
pixel bias -1: min=0,0*8=01;0,1*8=01;0,2*8=01;0,3*8=01;0,4*8=01;0,5*8=01;0,6*8=01;0,7*8=01 used=-,0,0*8=ff;0,1*8=ff;0,2*8=ff;0,3*8=ff;0,4*8=ff;0,5*8=ff;0,6*8=ff;0,7*8=ff,-,-,-,-
pixel clamp: min=0,0*4=00;0,1*4=00;0,2*4=00;0,3*4=00 used=0,0*8=ff;0,1*8=ff;0,2*8=ff;0,3*8=ff;0,4*8=ff;0,5*8=ff;0,6*8=ff;0,7*8=ff,-,-,-,-,-
odd level 0: min=2,1*1=00 used=3,2*2=ff,-,-,-
odd level 0 edge: min=0,1*2=00;0,2*2=00 used=0,2*4=ff,-,-,-
odd level 1: min=4,2*1=01 used=-,3,2*1=ff,-,-
odd level 3: min=4,2*1=03 used=-,-,-,0,0*1=ff
odd pixel: min=0,0*3=00;0,1*3=00;0,2*3=00 used=0,0*5=ff;0,1*5=ff;0,2*5=ff,-,-,-
array slice 1: [0] min=- used=-,-,-,-,- [1] min=1,2*1=01 used=-,-,-,-,- [2] min=- used=-,-,-,-,-
array slice 2: [0] min=- used=-,-,-,-,- [1] min=- used=-,-,-,-,- [2] min=3,0*1=00 used=-,-,-,-,-
array slice 7: [0] min=- used=-,-,-,-,- [1] min=- used=-,-,-,-,- [2] min=3,0*1=00 used=-,-,-,-,-
array grad: [0] min=- used=-,-,-,-,- [1] min=2,2*1=01 used=-,-,-,-,- [2] min=- used=-,-,-,-,-
array pixel: [0] min=- used=-,-,-,-,- [1] min=- used=-,-,-,-,- [2] min=0,0*4=00;0,1*4=00;0,2*4=00;0,3*4=00 used=0,0*4=ff;0,1*4=ff;0,2*4=ff;0,3*4=ff,-,-,-,-
device ok
)";

constexpr auto Point = D3D12_FILTER_MIN_MAG_MIP_POINT;
constexpr auto Bilinear = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
constexpr auto Trilinear = D3D12_FILTER_MIN_MAG_MIP_LINEAR;

struct WriteCase {
  const char *Name;
  const wchar_t *Entry;
  D3D12_SAMPLER_DESC Sampler;
  std::array<std::uint32_t, 8> Constants;
  // Pixel-shader cases draw a Viewport x Viewport triangle.
  UINT Viewport = 0;
  // SRV MostDetailedMip and ResourceMinLODClamp of the paired texture.
  UINT MostDetailed = 0;
  float Clamp = 0;
};

HRESULT runWrites(Context &Ctx, Bench &B, Maps &M,
                  const std::vector<WriteCase> &Cases) {
  for (const WriteCase &C : Cases) {
    bool Compute = std::wcsstr(C.Entry, L"CS") != nullptr;
    bool Vertex = std::wcscmp(C.Entry, L"LevelVS") == 0;
    ComPtr<ID3D12PipelineState> Pipeline;
    HRESULT Result =
        Compute ? B.compute(C.Entry, Pipeline)
                : B.graphics(Vertex ? L"LevelVS" : L"QuadVS",
                             Vertex ? nullptr : C.Entry, Vertex, Pipeline);
    if (FAILED(Result)) {
      Ctx.line("%s: pipeline=0x%08lx", C.Name,
               static_cast<unsigned long>(Result));
      continue;
    }
    B.sampler(C.Sampler);
    B.textureSRV(M.Paired.Get(), M.Array ? 1 : 0, M.Array, C.MostDetailed,
                 C.Clamp);
    Result = Ctx.run([&](ID3D12GraphicsCommandList1 *List) {
      M.clear(B, List);
      B.bind(List, Compute, C.Constants);
      List->SetPipelineState(Pipeline.Get());
      if (Compute) {
        List->Dispatch(1, 1, 1);
      } else {
        float Size = float(Vertex ? 1 : C.Viewport);
        D3D12_VIEWPORT Viewport{0, 0, Size, Size, 0, 1};
        D3D12_RECT Scissor{0, 0, LONG(Size), LONG(Size)};
        List->RSSetViewports(1, &Viewport);
        List->RSSetScissorRects(1, &Scissor);
        List->IASetPrimitiveTopology(Vertex
                                         ? D3D_PRIMITIVE_TOPOLOGY_POINTLIST
                                         : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        List->DrawInstanced(Vertex ? 1 : 3, 1, 0, 0);
      }
      M.decode(List);
    });
    if (SUCCEEDED(Result))
      Result = M.fetch(Ctx);
    if (FAILED(Result)) {
      Ctx.line("%s: run=0x%08lx device %s", C.Name,
               static_cast<unsigned long>(Result), Ctx.health().c_str());
      return S_OK;
    }
    M.report(Ctx, C.Name);
  }
  return S_OK;
}

HRESULT exerciseWrite(Context &Ctx) {
  Bench B(Ctx);
  HRESULT Result = B.init();
  if (FAILED(Result))
    return Result;
  // A 32x32 texture with six mips and 4x4 mip regions: 8x8 regions.
  Maps M;
  Result = M.init(B, 32, 32, 1, 6, 4, 4, false);
  if (FAILED(Result))
    return Result;
  const float T = 1.0f / 32;
  auto P = samplerDesc(Point);
  auto L = samplerDesc(Bilinear);
  auto TL = samplerDesc(Trilinear);
  auto Aniso = samplerDesc(D3D12_FILTER_ANISOTROPIC);
  auto Border = samplerDesc(Bilinear, D3D12_TEXTURE_ADDRESS_MODE_BORDER);
  auto Wrap = samplerDesc(Bilinear, D3D12_TEXTURE_ADDRESS_MODE_WRAP);
  auto Mirror = samplerDesc(Point, D3D12_TEXTURE_ADDRESS_MODE_MIRROR);
  auto Biased = samplerDesc(Point);
  Biased.MipLODBias = 1;
  auto Limited = samplerDesc(Point);
  Limited.MinLOD = 1;
  Limited.MaxLOD = 2;
  auto Minimum = samplerDesc(D3D12_FILTER_MINIMUM_MIN_MAG_MIP_LINEAR);
  std::vector<WriteCase> Cases = {
      {"level centre", L"LevelCS", P, params(0.5f, 0.5f, 0)},
      {"level corner", L"LevelCS", P, params(0.01f, 0.01f, 0)},
      {"level edge", L"LevelCS", P, params(4 * T, 0.99f, 0)},
      {"level before edge", L"LevelCS", P, params(3.99f * T, 0.5f, 0)},
      {"level 1", L"LevelCS", P, params(0.3f, 0.6f, 1)},
      {"level 2", L"LevelCS", P, params(0.3f, 0.6f, 2)},
      {"level 3", L"LevelCS", P, params(0.3f, 0.6f, 3)},
      {"level 5", L"LevelCS", P, params(0.3f, 0.6f, 5)},
      {"level 7", L"LevelCS", P, params(0.3f, 0.6f, 7)},
      {"level -1", L"LevelCS", P, params(0.3f, 0.6f, -1)},
      {"level 1.4", L"LevelCS", P, params(0.3f, 0.6f, 1.4f)},
      {"level 1.5", L"LevelCS", P, params(0.3f, 0.6f, 1.5f)},
      {"level 1.6", L"LevelCS", P, params(0.3f, 0.6f, 1.6f)},
      {"bilinear edge", L"LevelCS", L, params(4 * T, 4 * T, 0)},
      {"bilinear centre", L"LevelCS", L, params(6 * T, 6 * T, 0)},
      {"bilinear quarter", L"LevelCS", L, params(5 * T, 5 * T, 0)},
      {"bilinear mip 1", L"LevelCS", L, params(8 * T, 8 * T, 1)},
      {"trilinear 1.5", L"LevelCS", TL, params(0.3f, 0.6f, 1.5f)},
      {"trilinear 1.25", L"LevelCS", TL, params(0.3f, 0.6f, 1.25f)},
      {"trilinear 5.5", L"LevelCS", TL, params(0.3f, 0.6f, 5.5f)},
      {"anisotropic", L"LevelCS", Aniso, params(0.3f, 0.6f, 1.5f)},
      {"minimum", L"LevelCS", Minimum, params(0.3f, 0.6f, 1.5f)},
      {"clamp outside", L"LevelCS", P, params(1.5f, -0.5f, 0)},
      {"border outside", L"LevelCS", Border, params(1.01f, 0.5f, 0)},
      {"border edge", L"LevelCS", Border, params(1.0f, 0.5f, 0)},
      {"wrap edge", L"LevelCS", Wrap, params(1.0f, 0.5f, 0)},
      {"wrap outside", L"LevelCS", Wrap, params(1.3f, -0.2f, 0)},
      {"mirror outside", L"LevelCS", Mirror, params(1.3f, -0.2f, 0)},
      {"sampler bias", L"LevelCS", Biased, params(0.3f, 0.6f, 0)},
      {"sampler lod range", L"LevelCS", Limited, params(0.3f, 0.6f, 4)},
      {"sampler lod range low", L"LevelCS", Limited, params(0.3f, 0.6f, 0)},
      {"most detailed 1", L"LevelCS", P, params(0.3f, 0.6f, 0), 0, 1},
      {"most detailed 1 level 2", L"LevelCS", P, params(0.3f, 0.6f, 2), 0, 1},
      {"view clamp", L"LevelCS", P, params(0.3f, 0.6f, 0), 0, 0, 3},
      {"grad 1", L"GradCS", P, params(0.3f, 0.6f, 0, 0, T, 0, 0, T)},
      {"grad 4", L"GradCS", P, params(0.3f, 0.6f, 0, 0, 4 * T, 0, 0, 4 * T)},
      {"grad anisotropic", L"GradCS", P,
       params(0.3f, 0.6f, 0, 0, 8 * T, 0, 0, T)},
      {"grad anisotropic filter", L"GradCS", Aniso,
       params(0.3f, 0.6f, 0, 0, 8 * T, 0, 0, T)},
      {"grad trilinear", L"GradCS", TL,
       params(0.3f, 0.6f, 0, 0, 3 * T, 0, 0, 3 * T)},
      {"grad clamp", L"GradClampCS", P, params(0.3f, 0.6f, 2, 0, T, 0, 0, T)},
      {"grad clamp low", L"GradClampCS", P,
       params(0.3f, 0.6f, 1, 0, 8 * T, 0, 0, 8 * T)},
      {"vertex level 2", L"LevelVS", P, params(0.8f, 0.2f, 2)},
      {"pixel level 0", L"ImplicitPS", P, params(0, 0, 0, 0, T, 0, 0, T), 32},
      {"pixel level 2", L"ImplicitPS", P,
       params(0, 0, 0, 0, 4 * T, 0, 0, 4 * T), 8},
      {"pixel partial", L"ImplicitPS", P, params(0.5f, 0.25f, 0, 0, T, 0, 0, T),
       8},
      {"pixel anisotropic", L"ImplicitPS", P,
       params(0, 0, 0, 0, 2 * T, 0, 0, T), 16},
      {"pixel trilinear", L"ImplicitPS", TL,
       params(0, 0, 0, 0, 1.5f * T, 0, 0, 1.5f * T), 16},
      {"pixel bias 1", L"BiasPS", P, params(0, 0, 1, 0, T, 0, 0, T), 16},
      {"pixel bias -1", L"BiasPS", P, params(0, 0, -1, 0, 4 * T, 0, 0, 4 * T),
       8},
      {"pixel clamp", L"ClampPS", P, params(0, 0, 3, 0, T, 0, 0, T), 16},
  };
  Result = runWrites(Ctx, B, M, Cases);
  // Coarser regions over a non-power-of-two texture: 40x24 texels in 8x8
  // regions make 5x3 regions.
  Maps Odd;
  if (SUCCEEDED(Result))
    Result = Odd.init(B, 40, 24, 1, 4, 8, 8, false);
  const float U = 1.0f / 40, V = 1.0f / 24;
  std::vector<WriteCase> OddCases = {
      {"odd level 0", L"LevelCS", P, params(0.5f, 0.5f, 0)},
      {"odd level 0 edge", L"LevelCS", L, params(8 * U, 16 * V, 0)},
      {"odd level 1", L"LevelCS", P, params(0.9f, 0.9f, 1)},
      {"odd level 3", L"LevelCS", P, params(0.9f, 0.9f, 3)},
      {"odd pixel", L"ImplicitPS", P, params(0, 0, 0, 0, U, 0, 0, V), 24},
  };
  if (SUCCEEDED(Result))
    Result = runWrites(Ctx, B, Odd, OddCases);
  // Texture arrays: three slices of 16x16 texels in 4x4 regions.
  Maps Layers;
  if (SUCCEEDED(Result))
    Result = Layers.init(B, 16, 16, 3, 5, 4, 4, true);
  const float S = 1.0f / 16;
  std::vector<WriteCase> ArrayCases = {
      {"array slice 1", L"ArrayLevelCS", P, params(0.3f, 0.6f, 1, 1)},
      {"array slice 2", L"ArrayLevelCS", P, params(0.9f, 0.1f, 0, 2)},
      {"array slice 7", L"ArrayLevelCS", P, params(0.9f, 0.1f, 0, 7)},
      {"array grad", L"ArrayGradCS", P,
       params(0.5f, 0.5f, 0, 1, 2 * S, 0, 0, 2 * S)},
      {"array pixel", L"ArrayPS", P, params(0, 0, 0, 2, S, 0, 0, S), 16},
  };
  if (SUCCEEDED(Result))
    Result = runWrites(Ctx, B, Layers, ArrayCases);
  if (FAILED(Result))
    return Result;
  Ctx.line("device %s", Ctx.health().c_str());
  return finish(Ctx, "write", WriteReport);
}

//===----------------------------------------------------------------------===//
// feedback-resolve: F4 decode and encode.
//===----------------------------------------------------------------------===//

const char *ResolveReport =
    R"(valid: [0] min=0,0*1=00;1,0*1=01;2,0*1=02;3,0*1=03;4,0*1=04;5,0*1=05;7,0*1=00;0,1*1=02;1,1*1=03;2,1*1=04;3,1*1=05;5,1*1=00;6,1*1=01;7,1*1=02;0,2*1=04;1,2*1=05;3,2*1=00;4,2*1=01;5,2*1=02;6,2*1=03;7,2*1=04;1,3*1=00;2,3*1=01;3,3*1=02;4,3*1=03;5,3*1=04;6,3*1=05;0,4*1=01;1,4*1=02;2,4*1=03;3,4*1=04;4,4*1=05;6,4*1=00;7,4*1=01;0,5*1=03;1,5*1=04;2,5*1=05;4,5*1=00;5,5*1=01;6,5*1=02;7,5*1=03;0,6*1=05;2,6*1=00;3,6*1=01;4,6*1=02;5,6*1=03;6,6*1=04;7,6*1=05;0,7*1=00;1,7*1=01;2,7*1=02;3,7*1=03;4,7*1=04;5,7*1=05;7,7*1=00 used=0,0*8=ff;0,1*8=ff;0,2*8=ff;0,3*8=ff,0,0*8=ff;0,1*8=ff;0,6*8=ff;0,7*8=ff,0,2*8=ff;0,5*8=ff,0,0*4=ff;0,3*4=ff,0,1*2=ff,- [1] min=0,0*1=03;1,0*1=04;2,0*1=05;4,0*1=00;5,0*1=01;6,0*1=02;7,0*1=03;0,1*1=05;2,1*1=00;3,1*1=01;4,1*1=02;5,1*1=03;6,1*1=04;7,1*1=05;0,2*1=00;1,2*1=01;2,2*1=02;3,2*1=03;4,2*1=04;5,2*1=05;7,2*1=00;0,3*1=02;1,3*1=03;2,3*1=04;3,3*1=05;5,3*1=00;6,3*1=01;7,3*1=02;0,4*1=04;1,4*1=05;3,4*1=00;4,4*1=01;5,4*1=02;6,4*1=03;7,4*1=04;1,5*1=00;2,5*1=01;3,5*1=02;4,5*1=03;5,5*1=04;6,5*1=05;0,6*1=01;1,6*1=02;2,6*1=03;3,6*1=04;4,6*1=05;6,6*1=00;7,6*1=01;0,7*1=03;1,7*1=04;2,7*1=05;4,7*1=00;5,7*1=01;6,7*1=02;7,7*1=03 used=0,4*8=ff;0,5*8=ff;0,6*8=ff;0,7*8=ff,0,4*8=ff;0,5*8=ff,0,0*8=ff;0,3*8=ff;0,6*8=ff,0,1*4=ff,-,0,0*1=ff
out of range: [0] min=0,0*1=06;1,0*1=07;2,0*1=1f;3,0*1=00;4,0*1=08;5,0*1=00;6,0*1=1e;0,1*1=00;1,1*1=0d;2,1*1=06;3,1*1=07;4,1*1=1f;5,1*1=00;6,1*1=08;7,1*1=00;0,2*1=1e;2,2*1=00;3,2*1=0d;4,2*1=06;5,2*1=07;6,2*1=1f;7,2*1=00;0,3*1=08;1,3*1=00;2,3*1=1e;4,3*1=00;5,3*1=0d;6,3*1=06;7,3*1=07;0,4*1=1f;1,4*1=00;2,4*1=08;3,4*1=00;4,4*1=1e;6,4*1=00;7,4*1=0d;0,5*1=06;1,5*1=07;2,5*1=1f;3,5*1=00;4,5*1=08;5,5*1=00;6,5*1=1e;0,6*1=00;1,6*1=0d;2,6*1=06;3,6*1=07;4,6*1=1f;5,6*1=00;6,6*1=08;7,6*1=00;0,7*1=1e;2,7*1=00;3,7*1=0d;4,7*1=06;5,7*1=07;6,7*1=1f;7,7*1=00 used=0,0*8=ff;0,1*8=ff;0,2*8=ff;0,3*8=ff;0,4*8=ff;0,5*8=ff;0,6*8=ff;0,7*8=ff,0,0*2=ff;4,0*4=ff;0,1*2=ff;4,1*4=ff;2,2*6=ff;2,3*6=ff;0,4*8=ff;0,5*8=ff;0,6*8=ff;0,7*8=ff,0,0*3=ff;4,0*4=ff;0,1*2=ff;3,1*5=ff;0,2*1=ff;2,2*6=ff;1,3*6=ff;0,4*6=ff;7,4*1=ff;0,5*5=ff;6,5*2=ff;0,6*4=ff;5,6*3=ff;0,7*3=ff;4,7*4=ff,0,0*2=ff;3,0*1=ff;0,1*1=ff;2,1*2=ff;1,2*3=ff;0,3*4=ff,0,0*1=ff;1,1*1=ff,- [1] min=0,0*1=07;1,0*1=1f;2,0*1=00;3,0*1=08;4,0*1=00;5,0*1=1e;7,0*1=00;0,1*1=0d;1,1*1=06;2,1*1=07;3,1*1=1f;4,1*1=00;5,1*1=08;6,1*1=00;7,1*1=1e;1,2*1=00;2,2*1=0d;3,2*1=06;4,2*1=07;5,2*1=1f;6,2*1=00;7,2*1=08;0,3*1=00;1,3*1=1e;3,3*1=00;4,3*1=0d;5,3*1=06;6,3*1=07;7,3*1=1f;0,4*1=00;1,4*1=08;2,4*1=00;3,4*1=1e;5,4*1=00;6,4*1=0d;7,4*1=06;0,5*1=07;1,5*1=1f;2,5*1=00;3,5*1=08;4,5*1=00;5,5*1=1e;7,5*1=00;0,6*1=0d;1,6*1=06;2,6*1=07;3,6*1=1f;4,6*1=00;5,6*1=08;6,6*1=00;7,6*1=1e;1,7*1=00;2,7*1=0d;3,7*1=06;4,7*1=07;5,7*1=1f;6,7*1=00;7,7*1=08 used=4,0*4=ff;4,1*4=ff;4,2*4=ff;4,3*4=ff;0,4*8=ff;0,5*8=ff;0,6*8=ff;0,7*8=ff,0,0*8=ff;0,1*8=ff;0,2*8=ff;0,3*8=ff;0,4*6=ff;0,5*6=ff;0,6*4=ff;6,6*2=ff;0,7*4=ff;6,7*2=ff,0,0*4=ff;5,0*3=ff;0,1*3=ff;4,1*4=ff;0,2*2=ff;3,2*5=ff;0,3*1=ff;2,3*6=ff;1,4*6=ff;0,5*6=ff;7,5*1=ff;0,6*5=ff;6,6*2=ff;0,7*4=ff;5,7*3=ff,0,0*3=ff;0,1*2=ff;3,1*1=ff;0,2*1=ff;2,2*2=ff;1,3*3=ff,0,0*2=ff;0,1*1=ff,0,0*1=ff
decode minmip slice 1: - 0,0*1=03;1,0*1=04;2,0*1=05;3,0*1=ff;4,0*1=00;5,0*1=01;6,0*1=02;7,0*1=03;0,1*1=05;1,1*1=ff;2,1*1=00;3,1*1=01;4,1*1=02;5,1*1=03;6,1*1=04;7,1*1=05;0,2*1=00;1,2*1=01;2,2*1=02;3,2*1=03;4,2*1=04;5,2*1=05;6,2*1=ff;7,2*1=00;0,3*1=02;1,3*1=03;2,3*1=04;3,3*1=05;4,3*1=ff;5,3*1=00;6,3*1=01;7,3*1=02;0,4*1=04;1,4*1=05;2,4*1=ff;3,4*1=00;4,4*1=01;5,4*1=02;6,4*1=03;7,4*1=04;0,5*1=ff;1,5*1=00;2,5*1=01;3,5*1=02;4,5*1=03;5,5*1=04;6,5*1=05;7,5*1=ff;0,6*1=01;1,6*1=02;2,6*1=03;3,6*1=04;4,6*1=05;5,6*1=ff;6,6*1=00;7,6*1=01;0,7*1=03;1,7*1=04;2,7*1=05;3,7*1=ff;4,7*1=00;5,7*1=01;6,7*1=02;7,7*1=03
decode used mip 0 slice 1: - - - - - - 0,0*8=00;0,1*8=00;0,2*8=00;0,3*8=00;0,4*8=ff;0,5*8=ff;0,6*8=ff;0,7*8=ff - - - - -
decode used mip 2: - - 0,0*8=00;0,1*8=00;0,2*8=ff;0,3*8=00;0,4*8=00;0,5*8=ff;0,6*8=00;0,7*8=00 - - - - - - - - -
decode used mip 5 slice 1: - - - - - - - - - - - 0,0*1=ff
decode minmip rect: 1,2*1=04;2,2*1=05;3,2*1=ff;4,2*1=00;1,3*1=ff;2,3*1=00;3,3*1=01;4,3*1=02;1,4*1=01;2,4*1=02;3,4*1=03;4,4*1=04 -
decode minmip offset: 3,3*1=00;4,3*1=01;5,3*1=02;6,3*1=03;7,3*1=04;0,4*1=05;1,4*1=ff;2,4*1=00;3,4*1=02;4,4*1=03;5,4*1=04;6,4*1=05;7,4*1=ff;0,5*1=00;1,5*1=01;2,5*1=02;3,5*1=04;4,5*1=05;5,5*1=ff;6,5*1=00;7,5*1=01;0,6*1=02;1,6*1=03;2,6*1=04;3,6*1=ff;4,6*1=00;5,6*1=01;6,6*1=02;7,6*1=03;0,7*1=04;1,7*1=05;2,7*1=ff;3,7*1=01;4,7*1=02;5,7*1=03;6,7*1=04;7,7*1=05 0,0*1=ff;1,0*1=00;2,0*1=01;3,0*1=03;4,0*1=04;5,0*1=05;6,0*1=ff;7,0*1=00;0,1*1=01;1,1*1=02;2,1*1=03;3,1*1=05;4,1*1=ff;5,1*1=00;6,1*1=01;7,1*1=02;0,2*1=03;1,2*1=04;2,2*1=05;3,2*1=00;4,2*1=01;5,2*1=02;6,2*1=03;7,2*1=04;0,3*1=05;1,3*1=ff;2,3*1=00
decode used rect mip 1: - 1,0*2=00;1,1*2=00 - - - - - - - - - -
encode minmip rect: [0] min=1,2*1=04;2,2*1=05;4,2*1=00;2,3*1=00;3,3*1=01;4,3*1=02;1,4*1=01;2,4*1=02;3,4*1=03;4,4*1=04 used=8,0*24=77;8,1*24=77;8,2*24=77;8,3*24=77;8,4*24=77;8,5*24=77;8,6*24=77;8,7*24=77;0,8*32=77;0,9*32=77;0,10*32=77;0,11*32=77;0,12*32=77;0,13*32=77;0,14*32=77;0,15*32=77;0,16*32=77;0,17*32=77;0,18*32=77;0,19*32=77;0,20*32=77;0,21*32=77;0,22*32=77;0,23*32=77;0,24*32=77;0,25*32=77;0,26*32=77;0,27*32=77;0,28*32=77;0,29*32=77;0,30*32=77;0,31*32=77,8,0*8=77;8,1*8=77;8,2*8=77;8,3*8=77;8,4*8=77;8,5*8=77;8,6*8=77;8,7*8=77;0,8*16=77;0,9*16=77;0,10*16=77;0,11*16=77;0,12*16=77;0,13*16=77;0,14*16=77;0,15*16=77,-,-,-,- [1] min=- used=8,0*24=77;8,1*24=77;8,2*24=77;8,3*24=77;8,4*24=77;8,5*24=77;8,6*24=77;8,7*24=77;0,8*32=77;0,9*32=77;0,10*32=77;0,11*32=77;0,12*32=77;0,13*32=77;0,14*32=77;0,15*32=77;0,16*32=77;0,17*32=77;0,18*32=77;0,19*32=77;0,20*32=77;0,21*32=77;0,22*32=77;0,23*32=77;0,24*32=77;0,25*32=77;0,26*32=77;0,27*32=77;0,28*32=77;0,29*32=77;0,30*32=77;0,31*32=77,8,0*8=77;8,1*8=77;8,2*8=77;8,3*8=77;8,4*8=77;8,5*8=77;8,6*8=77;8,7*8=77;0,8*16=77;0,9*16=77;0,10*16=77;0,11*16=77;0,12*16=77;0,13*16=77;0,14*16=77;0,15*16=77,-,-,-,-
encode minmip slice 1: [0] min=- used=8,0*24=77;8,1*24=77;8,2*24=77;8,3*24=77;8,4*24=77;8,5*24=77;8,6*24=77;8,7*24=77;0,8*32=77;0,9*32=77;0,10*32=77;0,11*32=77;0,12*32=77;0,13*32=77;0,14*32=77;0,15*32=77;0,16*32=77;0,17*32=77;0,18*32=77;0,19*32=77;0,20*32=77;0,21*32=77;0,22*32=77;0,23*32=77;0,24*32=77;0,25*32=77;0,26*32=77;0,27*32=77;0,28*32=77;0,29*32=77;0,30*32=77;0,31*32=77,8,0*8=77;8,1*8=77;8,2*8=77;8,3*8=77;8,4*8=77;8,5*8=77;8,6*8=77;8,7*8=77;0,8*16=77;0,9*16=77;0,10*16=77;0,11*16=77;0,12*16=77;0,13*16=77;0,14*16=77;0,15*16=77,-,-,-,- [1] min=0,0*1=03;1,0*1=04;2,0*1=05;4,0*1=00;5,0*1=01;6,0*1=02;7,0*1=03;0,1*1=05;2,1*1=00;3,1*1=01;4,1*1=02;5,1*1=03;6,1*1=04;7,1*1=05;0,2*1=00;1,2*1=01;2,2*1=02;3,2*1=03;4,2*1=04;5,2*1=05;7,2*1=00;0,3*1=02;1,3*1=03;2,3*1=04;3,3*1=05;5,3*1=00;6,3*1=01;7,3*1=02;0,4*1=04;1,4*1=05;3,4*1=00;4,4*1=01;5,4*1=02;6,4*1=03;7,4*1=04;1,5*1=00;2,5*1=01;3,5*1=02;4,5*1=03;5,5*1=04;6,5*1=05;0,6*1=01;1,6*1=02;2,6*1=03;3,6*1=04;4,6*1=05;6,6*1=00;7,6*1=01;0,7*1=03;1,7*1=04;2,7*1=05;4,7*1=00;5,7*1=01;6,7*1=02;7,7*1=03 used=8,0*24=77;8,1*24=77;8,2*24=77;8,3*24=77;8,4*24=77;8,5*24=77;8,6*24=77;8,7*24=77;0,8*32=77;0,9*32=77;0,10*32=77;0,11*32=77;0,12*32=77;0,13*32=77;0,14*32=77;0,15*32=77;0,16*32=77;0,17*32=77;0,18*32=77;0,19*32=77;0,20*32=77;0,21*32=77;0,22*32=77;0,23*32=77;0,24*32=77;0,25*32=77;0,26*32=77;0,27*32=77;0,28*32=77;0,29*32=77;0,30*32=77;0,31*32=77,8,0*8=77;8,1*8=77;8,2*8=77;8,3*8=77;8,4*8=77;8,5*8=77;8,6*8=77;8,7*8=77;0,8*16=77;0,9*16=77;0,10*16=77;0,11*16=77;0,12*16=77;0,13*16=77;0,14*16=77;0,15*16=77,-,-,-,-
encode used mip 1 rect: [0] min=- used=-,2,2*2=ff;2,3*2=ff,-,-,-,- [1] min=- used=-,-,-,-,-,-
encode used mip 3: [0] min=- used=-,-,-,0,0*4=ff;0,3*4=ff,-,- [1] min=- used=-,-,-,-,-,-
device ok
)";

// Uploads Pattern(sub, x, y) into every subresource of Texture, which is in
// From, then leaves it in To.
HRESULT fillDecoded(Context &Ctx, ID3D12Resource *Texture, const Decoded &D,
                    D3D12_RESOURCE_STATES From, D3D12_RESOURCE_STATES To,
                    const std::function<unsigned char(UINT, UINT, UINT)> &Of) {
  std::vector<unsigned char> Bytes(static_cast<size_t>(D.Total));
  for (UINT S = 0; S < D.count(); ++S) {
    const auto &F = D.Footprints[S];
    for (UINT Y = 0; Y < F.Footprint.Height; ++Y)
      for (UINT X = 0; X < F.Footprint.Width; ++X)
        Bytes[F.Offset + UINT64(Y) * F.Footprint.RowPitch + X] = Of(S, X, Y);
  }
  ComPtr<ID3D12Resource> Upload;
  HRESULT Result = Ctx.upload(Bytes.data(), Bytes.size(), Upload);
  if (SUCCEEDED(Result))
    Result = Ctx.run([&](ID3D12GraphicsCommandList1 *List) {
      transition(List, Texture, From, D3D12_RESOURCE_STATE_COPY_DEST);
      copyIn(List, Texture, Upload.Get(), D);
      transition(List, Texture, D3D12_RESOURCE_STATE_COPY_DEST, To);
    });
  return Result;
}

// Encodes Source, an R8_UINT texture in COPY_SOURCE laid out like the
// decoded texture of Map, into Map, which is in UNORDERED_ACCESS.
void encode(ID3D12GraphicsCommandList1 *List, ID3D12Resource *Map,
            ID3D12Resource *Source, UINT Sub = UINT_MAX, UINT X = 0, UINT Y = 0,
            D3D12_RECT *Rect = nullptr) {
  transition(List, Map, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
             D3D12_RESOURCE_STATE_RESOLVE_DEST);
  transition(List, Source, D3D12_RESOURCE_STATE_COPY_SOURCE,
             D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
  List->ResolveSubresourceRegion(Map, Sub, X, Y, Source, Sub, Rect,
                                 DXGI_FORMAT_R8_UINT,
                                 D3D12_RESOLVE_MODE_ENCODE_SAMPLER_FEEDBACK);
  transition(List, Source, D3D12_RESOURCE_STATE_RESOLVE_SOURCE,
             D3D12_RESOURCE_STATE_COPY_SOURCE);
  transition(List, Map, D3D12_RESOURCE_STATE_RESOLVE_DEST,
             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
}

HRESULT exerciseResolve(Context &Ctx) {
  Bench B(Ctx);
  HRESULT Result = B.init();
  if (FAILED(Result))
    return Result;
  // Two slices of 32x32 texels with six mips in 4x4 regions.
  Maps M;
  Result = M.init(B, 32, 32, 2, 6, 4, 4, true);
  if (FAILED(Result))
    return Result;
  // Encoding sources laid out like the decoded textures.
  ComPtr<ID3D12Resource> MinMipSource, UsedSource;
  Result = Ctx.committed(D3D12_HEAP_TYPE_DEFAULT, M.MinMipDecoded.Desc,
                         D3D12_RESOURCE_STATE_COPY_SOURCE, MinMipSource);
  if (SUCCEEDED(Result))
    Result = Ctx.committed(D3D12_HEAP_TYPE_DEFAULT, M.UsedDecoded.Desc,
                           D3D12_RESOURCE_STATE_COPY_SOURCE, UsedSource);
  if (FAILED(Result))
    return check("Create encoding sources", Result);
  struct Pattern {
    const char *Name;
    std::function<unsigned char(UINT, UINT, UINT)> MinMip, Used;
  };
  const UINT Mips = M.UsedDecoded.Desc.MipLevels;
  std::vector<Pattern> Patterns = {
      {"valid",
       [](UINT S, UINT X, UINT Y) -> unsigned char {
         UINT V = (X + 2 * Y + 3 * S) % 7;
         return V == 6 ? 0xff : (unsigned char)V;
       },
       [&](UINT S, UINT X, UINT Y) -> unsigned char {
         UINT Mip = S % Mips;
         return ((X * 3 + Y * 5 + Mip + S / Mips) % 3) ? 0 : 0xff;
       }},
      {"out of range",
       [](UINT S, UINT X, UINT Y) -> unsigned char {
         static const unsigned char Values[] = {6,    7,    31,   32, 40,
                                                0x80, 0xfe, 0xff, 0,  13};
         return Values[(X + Y * 8 + S) % 10];
       },
       [](UINT S, UINT X, UINT Y) -> unsigned char {
         static const unsigned char Values[] = {1, 0x80, 0xfe, 0x7f,
                                                2, 0,    0xff};
         return Values[(X + Y * 8 + S) % 7];
       }},
  };
  for (const Pattern &Pat : Patterns) {
    Result = fillDecoded(Ctx, MinMipSource.Get(), M.MinMipDecoded,
                         D3D12_RESOURCE_STATE_COPY_SOURCE,
                         D3D12_RESOURCE_STATE_COPY_SOURCE, Pat.MinMip);
    if (SUCCEEDED(Result))
      Result = fillDecoded(Ctx, UsedSource.Get(), M.UsedDecoded,
                           D3D12_RESOURCE_STATE_COPY_SOURCE,
                           D3D12_RESOURCE_STATE_COPY_SOURCE, Pat.Used);
    if (SUCCEEDED(Result))
      Result = Ctx.run([&](ID3D12GraphicsCommandList1 *List) {
        M.clear(B, List);
        encode(List, M.MinMip.Get(), MinMipSource.Get());
        encode(List, M.Used.Get(), UsedSource.Get());
        M.decode(List);
      });
    if (SUCCEEDED(Result))
      Result = M.fetch(Ctx);
    if (FAILED(Result)) {
      Ctx.line("%s: 0x%08lx device %s", Pat.Name,
               static_cast<unsigned long>(Result), Ctx.health().c_str());
      return finish(Ctx, "resolve", ResolveReport);
    }
    M.report(Ctx, Pat.Name);
  }
  // Single subresources and rectangles: encode the valid pattern, then
  // decode one subresource or region over a texture filled with 0x77, left
  // out of the report.
  Result = fillDecoded(Ctx, MinMipSource.Get(), M.MinMipDecoded,
                       D3D12_RESOURCE_STATE_COPY_SOURCE,
                       D3D12_RESOURCE_STATE_COPY_SOURCE, Patterns[0].MinMip);
  if (SUCCEEDED(Result))
    Result = fillDecoded(Ctx, UsedSource.Get(), M.UsedDecoded,
                         D3D12_RESOURCE_STATE_COPY_SOURCE,
                         D3D12_RESOURCE_STATE_COPY_SOURCE, Patterns[0].Used);
  if (FAILED(Result))
    return Result;
  struct Region {
    const char *Name;
    bool Used;
    UINT Sub;
    UINT X, Y;
    D3D12_RECT Rect;
    bool HasRect;
    bool Encode;
  };
  const Region Regions[] = {
      {"decode minmip slice 1", false, 1, 0, 0, {}, false, false},
      {"decode used mip 0 slice 1", true, Mips, 0, 0, {}, false, false},
      {"decode used mip 2", true, 2, 0, 0, {}, false, false},
      {"decode used mip 5 slice 1", true, Mips + 5, 0, 0, {}, false, false},
      {"decode minmip rect", false, 0, 1, 2, {2, 1, 6, 4}, true, false},
      {"decode minmip offset", false, 0, 3, 3, {}, false, false},
      {"decode used rect mip 1", true, 1, 1, 0, {0, 1, 2, 3}, true, false},
      {"encode minmip rect", false, 0, 1, 2, {2, 1, 6, 4}, true, true},
      {"encode minmip slice 1", false, 1, 0, 0, {}, false, true},
      {"encode used mip 1 rect", true, 1, 1, 1, {0, 0, 2, 2}, true, true},
      {"encode used mip 3", true, 3, 0, 0, {}, false, true},
  };
  for (const Region &R : Regions) {
    ID3D12Resource *Map = R.Used ? M.Used.Get() : M.MinMip.Get();
    ID3D12Resource *Out = R.Used ? M.UsedOut.Get() : M.MinMipOut.Get();
    ID3D12Resource *Source = R.Used ? UsedSource.Get() : MinMipSource.Get();
    const Decoded &D = R.Used ? M.UsedDecoded : M.MinMipDecoded;
    Result = fillDecoded(
        Ctx, Out, D, D3D12_RESOURCE_STATE_RESOLVE_DEST,
        D3D12_RESOURCE_STATE_RESOLVE_DEST,
        [&](UINT, UINT, UINT) -> unsigned char { return R.Encode ? 0 : 0x77; });
    D3D12_RECT Rect = R.Rect;
    Result = Ctx.run([&](ID3D12GraphicsCommandList1 *List) {
      M.clear(B, List);
      if (R.Encode) {
        encode(List, Map, Source, R.Sub, R.X, R.Y, R.HasRect ? &Rect : nullptr);
        M.decode(List);
        return;
      }
      encode(List, M.MinMip.Get(), MinMipSource.Get());
      encode(List, M.Used.Get(), UsedSource.Get());
      uavBarrier(List);
      transition(List, Map, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                 D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
      List->ResolveSubresourceRegion(
          Out, R.Sub, R.X, R.Y, Map, R.Sub, R.HasRect ? &Rect : nullptr,
          DXGI_FORMAT_R8_UINT, D3D12_RESOLVE_MODE_DECODE_SAMPLER_FEEDBACK);
      transition(List, Map, D3D12_RESOURCE_STATE_RESOLVE_SOURCE,
                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      transition(List, Out, D3D12_RESOURCE_STATE_RESOLVE_DEST,
                 D3D12_RESOURCE_STATE_COPY_SOURCE);
      Decoded Target = D;
      if (R.Used)
        for (auto &F : Target.Footprints)
          F.Offset += M.UsedBase;
      copyOut(List, Out, M.Back.Get(), Target);
      transition(List, Out, D3D12_RESOURCE_STATE_COPY_SOURCE,
                 D3D12_RESOURCE_STATE_RESOLVE_DEST);
    });
    if (SUCCEEDED(Result))
      Result = M.fetch(Ctx);
    if (FAILED(Result)) {
      Ctx.line("%s: 0x%08lx device %s", R.Name,
               static_cast<unsigned long>(Result), Ctx.health().c_str());
      return finish(Ctx, "resolve", ResolveReport);
    }
    if (R.Encode) {
      M.report(Ctx, R.Name);
      continue;
    }
    std::string Text = std::string(R.Name) + ":";
    for (UINT S = 0; S < D.count(); ++S)
      Text += " " + D.text(S, 0x77);
    Ctx.line("%s", Text.c_str());
  }
  Ctx.line("device %s", Ctx.health().c_str());
  return finish(Ctx, "resolve", ResolveReport);
}

//===----------------------------------------------------------------------===//
// feedback-clear: F5 clears and copies of feedback maps.
//===----------------------------------------------------------------------===//

const char *ClearReport =
    R"(encoded: min=0,0*1=00;1,0*1=01;2,0*1=02;3,0*1=03;4,0*1=04;5,0*1=05;6,0*1=00;7,0*1=01;0,1*1=01;1,1*1=02;2,1*1=03;3,1*1=04;4,1*1=05;5,1*1=00;6,1*1=01;7,1*1=02;0,2*1=02;1,2*1=03;2,2*1=04;3,2*1=05;4,2*1=00;5,2*1=01;6,2*1=02;7,2*1=03;0,3*1=03;1,3*1=04;2,3*1=05;3,3*1=00;4,3*1=01;5,3*1=02;6,3*1=03;7,3*1=04;0,4*1=04;1,4*1=05;2,4*1=00;3,4*1=01;4,4*1=02;5,4*1=03;6,4*1=04;7,4*1=05;0,5*1=05;1,5*1=00;2,5*1=01;3,5*1=02;4,5*1=03;5,5*1=04;6,5*1=05;7,5*1=00;0,6*1=00;1,6*1=01;2,6*1=02;3,6*1=03;4,6*1=04;5,6*1=05;6,6*1=00;7,6*1=01;0,7*1=01;1,7*1=02;2,7*1=03;3,7*1=04;4,7*1=05;5,7*1=00;6,7*1=01;7,7*1=02 used=-,0,0*8=ff;0,1*8=ff;0,2*8=ff;0,3*8=ff;0,4*8=ff;0,5*8=ff;0,6*8=ff;0,7*8=ff,1,0*1=ff;3,0*1=ff;5,0*1=ff;7,0*1=ff;0,1*1=ff;2,1*1=ff;4,1*1=ff;6,1*1=ff;1,2*1=ff;3,2*1=ff;5,2*1=ff;7,2*1=ff;0,3*1=ff;2,3*1=ff;4,3*1=ff;6,3*1=ff;1,4*1=ff;3,4*1=ff;5,4*1=ff;7,4*1=ff;0,5*1=ff;2,5*1=ff;4,5*1=ff;6,5*1=ff;1,6*1=ff;3,6*1=ff;5,6*1=ff;7,6*1=ff;0,7*1=ff;2,7*1=ff;4,7*1=ff;6,7*1=ff,0,0*1=ff;2,0*1=ff;1,1*1=ff;3,1*1=ff;0,2*1=ff;2,2*1=ff;1,3*1=ff;3,3*1=ff,1,0*1=ff;0,1*1=ff,0,0*1=ff
clear uint 5: min=- used=-,-,-,-,-,-
clear uint rect: min=- used=-,-,-,-,-,-
copy resource: min=0,0*1=00;1,0*1=01;2,0*1=02;3,0*1=03;0,1*1=01;1,1*1=02;2,1*1=03;3,1*1=04;0,2*1=02;1,2*1=03;2,2*1=04;3,2*1=05;0,3*1=03;1,3*1=04;2,3*1=05;3,3*1=00;0,4*1=04;1,4*1=05;2,4*1=00;3,4*1=01;0,5*1=05;1,5*1=00;2,5*1=01;3,5*1=02;0,6*1=00;1,6*1=01;2,6*1=02;3,6*1=03;0,7*1=01;1,7*1=02;2,7*1=03;3,7*1=04 used=-,0,0*8=ff;0,1*8=ff;0,2*8=ff;0,3*8=ff;0,4*8=ff;0,5*8=ff;0,6*8=ff;0,7*8=ff,1,0*1=ff;3,0*1=ff;0,1*1=ff;2,1*1=ff;1,2*1=ff;3,2*1=ff;0,3*1=ff;2,3*1=ff;1,4*1=ff;3,4*1=ff;0,5*1=ff;2,5*1=ff;1,6*1=ff;3,6*1=ff;0,7*1=ff;2,7*1=ff,0,0*1=ff;1,1*1=ff;0,2*1=ff;1,3*1=ff,0,1*1=ff,0,0*1=ff
copy texture region: min=0,0*1=00;1,0*1=01;2,0*1=02;3,0*1=03;0,1*1=01;1,1*1=02;2,1*1=03;3,1*1=04;0,2*1=02;1,2*1=03;2,2*1=04;3,2*1=05;0,3*1=03;1,3*1=04;2,3*1=05;3,3*1=00;0,4*1=04;1,4*1=05;2,4*1=00;3,4*1=01;0,5*1=05;1,5*1=00;2,5*1=01;3,5*1=02;0,6*1=00;1,6*1=01;2,6*1=02;3,6*1=03;0,7*1=01;1,7*1=02;2,7*1=03;3,7*1=04 used=-,0,0*8=ff;0,1*8=ff;0,2*8=ff;0,3*8=ff;0,4*8=ff;0,5*8=ff;0,6*8=ff;0,7*8=ff,1,0*1=ff;3,0*1=ff;0,1*1=ff;2,1*1=ff;1,2*1=ff;3,2*1=ff;0,3*1=ff;2,3*1=ff;1,4*1=ff;3,4*1=ff;0,5*1=ff;2,5*1=ff;1,6*1=ff;3,6*1=ff;0,7*1=ff;2,7*1=ff,0,0*1=ff;1,1*1=ff;0,2*1=ff;1,3*1=ff,0,1*1=ff,0,0*1=ff
copy 64x16 r4x4: min=0,0*1=00;1,0*1=01;2,0*1=02;3,0*1=03;0,1*1=03;1,1*1=04;2,1*1=05;3,1*1=00;0,2*1=00;1,2*1=01;2,2*1=02;3,2*1=03;0,3*1=03;1,3*1=04;2,3*1=05;3,3*1=00 used=-
copy 40x24 r8x8: min=0,0*1=00;1,0*1=01;2,0*1=02;3,0*1=03;0,1*1=03;1,1*1=04;2,1*1=05;3,1*1=00;0,2*1=00;1,2*1=01;2,2*1=02;3,2*1=03 used=-
copy 128x8 r4x4: min=0,0*1=00;1,0*1=01;2,0*1=02;3,0*1=03;0,1*1=03;1,1*1=04;2,1*1=05;3,1*1=00 used=-
copy 8x12 r4x4: min=0,0*1=00;1,0*1=01;0,1*1=03;1,1*1=04;0,2*1=00;1,2*1=01 used=-
copy 16x16 r4x4 array 2: [0] min=0,0*1=00;1,0*1=01;2,0*1=02;3,0*1=03;0,1*1=03;1,1*1=04;2,1*1=05;3,1*1=00;0,2*1=00;1,2*1=01;2,2*1=02;3,2*1=03;0,3*1=03;1,3*1=04;2,3*1=05;3,3*1=00 used=- [1] min=0,0*1=01;1,0*1=02;2,0*1=03;3,0*1=04;0,1*1=04;1,1*1=05;2,1*1=00;3,1*1=01;0,2*1=01;1,2*1=02;2,2*1=03;3,2*1=04;0,3*1=04;1,3*1=05;2,3*1=00;3,3*1=01 used=-
device ok
)";

HRESULT exerciseClear(Context &Ctx) {
  Bench B(Ctx);
  HRESULT Result = B.init();
  if (FAILED(Result))
    return Result;
  Maps M, Copy;
  Result = M.init(B, 32, 32, 1, 6, 4, 4, false);
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12Resource> MinMipSource, UsedSource;
  Result = Ctx.committed(D3D12_HEAP_TYPE_DEFAULT, M.MinMipDecoded.Desc,
                         D3D12_RESOURCE_STATE_COPY_SOURCE, MinMipSource);
  if (SUCCEEDED(Result))
    Result = Ctx.committed(D3D12_HEAP_TYPE_DEFAULT, M.UsedDecoded.Desc,
                           D3D12_RESOURCE_STATE_COPY_SOURCE, UsedSource);
  if (SUCCEEDED(Result))
    Result = fillDecoded(Ctx, MinMipSource.Get(), M.MinMipDecoded,
                         D3D12_RESOURCE_STATE_COPY_SOURCE,
                         D3D12_RESOURCE_STATE_COPY_SOURCE,
                         [](UINT, UINT X, UINT Y) -> unsigned char {
                           return (unsigned char)((X + Y) % 6);
                         });
  if (SUCCEEDED(Result))
    Result = fillDecoded(Ctx, UsedSource.Get(), M.UsedDecoded,
                         D3D12_RESOURCE_STATE_COPY_SOURCE,
                         D3D12_RESOURCE_STATE_COPY_SOURCE,
                         [](UINT S, UINT X, UINT Y) -> unsigned char {
                           return (X + Y + S) % 2 ? 0xff : 0;
                         });
  if (FAILED(Result))
    return Result;
  // Each case encodes the patterns, then runs Op on the maps.
  struct Case {
    const char *Name;
    std::function<void(ID3D12GraphicsCommandList1 *)> Op;
  };
  D3D12_RECT Rect{1, 1, 3, 3};
  std::vector<Case> Cases = {
      {"encoded", [](ID3D12GraphicsCommandList1 *) {}},
      {"clear uint 5",
       [&](ID3D12GraphicsCommandList1 *List) {
         const UINT Values[4] = {5, 5, 5, 5};
         B.clear(List, M.MinMip.Get(), 0, Values);
         B.clear(List, M.Used.Get(), 1, Values);
       }},
      {"clear uint rect",
       [&](ID3D12GraphicsCommandList1 *List) {
         const UINT Values[4] = {0xffffffff, 1, 2, 3};
         B.clear(List, M.MinMip.Get(), 0, Values, &Rect);
         B.clear(List, M.Used.Get(), 1, Values, &Rect);
       }},
  };
  for (const Case &C : Cases) {
    Result = Ctx.run([&](ID3D12GraphicsCommandList1 *List) {
      M.clear(B, List);
      encode(List, M.MinMip.Get(), MinMipSource.Get());
      encode(List, M.Used.Get(), UsedSource.Get());
      uavBarrier(List);
      C.Op(List);
      M.decode(List);
    });
    if (SUCCEEDED(Result))
      Result = M.fetch(Ctx);
    if (FAILED(Result)) {
      Ctx.line("%s: 0x%08lx device %s", C.Name,
               static_cast<unsigned long>(Result), Ctx.health().c_str());
      return finish(Ctx, "clear", ClearReport);
    }
    M.report(Ctx, C.Name);
  }
  // Copies from encoded maps into a second pair of maps.
  Result = Copy.init(B, 32, 32, 1, 6, 4, 4, false);
  if (FAILED(Result))
    return Result;
  M.bind(B);
  struct CopyCase {
    const char *Name;
    bool Region;
  };
  for (const CopyCase &C : {CopyCase{"copy resource", false},
                            CopyCase{"copy texture region", true}}) {
    Result = Ctx.run([&](ID3D12GraphicsCommandList1 *List) {
      M.clear(B, List);
      encode(List, M.MinMip.Get(), MinMipSource.Get());
      encode(List, M.Used.Get(), UsedSource.Get());
      for (auto Pair : {std::make_pair(M.MinMip.Get(), Copy.MinMip.Get()),
                        std::make_pair(M.Used.Get(), Copy.Used.Get())}) {
        transition(List, Pair.first, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition(List, Pair.second, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        if (C.Region) {
          D3D12_TEXTURE_COPY_LOCATION Dst{
              Pair.second, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
          D3D12_TEXTURE_COPY_LOCATION Src{
              Pair.first, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
          List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
        } else {
          List->CopyResource(Pair.second, Pair.first);
        }
        transition(List, Pair.first, D3D12_RESOURCE_STATE_COPY_SOURCE,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        transition(List, Pair.second, D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      }
      Copy.decode(List);
    });
    if (SUCCEEDED(Result))
      Result = Copy.fetch(Ctx);
    if (FAILED(Result)) {
      Ctx.line("%s: 0x%08lx device %s", C.Name,
               static_cast<unsigned long>(Result), Ctx.health().c_str());
      return finish(Ctx, "clear", ClearReport);
    }
    Copy.report(Ctx, C.Name);
  }
  // CopyResource over other map shapes, each encoded with distinct MinMip
  // values.
  struct Shape {
    const char *Name;
    UINT W, H;
    UINT16 Layers;
    UINT RW, RH;
  };
  for (const Shape &S : {Shape{"copy 64x16 r4x4", 64, 16, 1, 4, 4},
                         Shape{"copy 40x24 r8x8", 40, 24, 1, 8, 8},
                         Shape{"copy 128x8 r4x4", 128, 8, 1, 4, 4},
                         Shape{"copy 8x12 r4x4", 8, 12, 1, 4, 4},
                         Shape{"copy 16x16 r4x4 array 2", 16, 16, 2, 4, 4}}) {
    Maps From, To;
    Result = From.init(B, S.W, S.H, S.Layers, 1, S.RW, S.RH, S.Layers > 1);
    if (SUCCEEDED(Result))
      Result = To.init(B, S.W, S.H, S.Layers, 1, S.RW, S.RH, S.Layers > 1);
    ComPtr<ID3D12Resource> Source;
    if (SUCCEEDED(Result))
      Result = Ctx.committed(D3D12_HEAP_TYPE_DEFAULT, From.MinMipDecoded.Desc,
                             D3D12_RESOURCE_STATE_COPY_SOURCE, Source);
    if (SUCCEEDED(Result))
      Result = fillDecoded(Ctx, Source.Get(), From.MinMipDecoded,
                           D3D12_RESOURCE_STATE_COPY_SOURCE,
                           D3D12_RESOURCE_STATE_COPY_SOURCE,
                           [](UINT Sub, UINT X, UINT Y) -> unsigned char {
                             return (unsigned char)((X + 3 * Y + Sub) % 6);
                           });
    if (SUCCEEDED(Result))
      Result = Ctx.run([&](ID3D12GraphicsCommandList1 *List) {
        // Clears read the descriptors as they are recorded.
        From.bind(B);
        From.clear(B, List);
        To.bind(B);
        To.clear(B, List);
        encode(List, From.MinMip.Get(), Source.Get());
        uavBarrier(List);
        transition(List, From.MinMip.Get(),
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition(List, To.MinMip.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        List->CopyResource(To.MinMip.Get(), From.MinMip.Get());
        transition(List, From.MinMip.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        transition(List, To.MinMip.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        To.decode(List);
      });
    if (SUCCEEDED(Result))
      Result = To.fetch(Ctx);
    if (FAILED(Result)) {
      Ctx.line("%s: 0x%08lx device %s", S.Name,
               static_cast<unsigned long>(Result), Ctx.health().c_str());
      return finish(Ctx, "clear", ClearReport);
    }
    To.report(Ctx, S.Name);
  }
  Ctx.line("device %s", Ctx.health().c_str());
  return finish(Ctx, "clear", ClearReport);
}

//===----------------------------------------------------------------------===//
// feedback-tiled: feedback paired with a reserved texture, and the stored
// layout of a placed feedback map.
//===----------------------------------------------------------------------===//

const char *TiledReport =
    R"(reserved mapped: min=0,0*1=00 used=0,0*16=ff;0,1*16=ff;0,2*16=ff;0,3*16=ff;0,4*16=ff;0,5*16=ff;0,6*16=ff;0,7*16=ff;0,8*16=ff;0,9*16=ff;0,10*16=ff;0,11*16=ff;0,12*16=ff;0,13*16=ff;0,14*16=ff;0,15*16=ff,-,-,-,-,-,-,-,-
reserved unmapped: min=14,14*1=00 used=-,-,-,-,-,-,-,-,-
reserved packed mip: min=14,14*1=07 used=-,-,-,-,-,-,-,1,1*1=ff,-
reserved pixel: min=0,0*16=02;0,1*16=02;0,2*16=02;0,3*16=02;0,4*16=02;0,5*16=02;0,6*16=02;0,7*16=02;0,8*16=02;0,9*16=02;0,10*16=02;0,11*16=02;0,12*16=02;0,13*16=02;0,14*16=02;0,15*16=02 used=-,-,0,0*16=ff;0,1*16=ff;0,2*16=ff;0,3*16=ff;0,4*16=ff;0,5*16=ff;0,6*16=ff;0,7*16=ff;0,8*16=ff;0,9*16=ff;0,10*16=ff;0,11*16=ff;0,12*16=ff;0,13*16=ff;0,14*16=ff;0,15*16=ff,-,-,-,-,-,-
reserved decoded tiles=1
reserved decoded tiles=9
reserved decoded: min=0,0*1=00 used=0,0*16=ff;0,1*16=ff;0,2*16=ff;0,3*16=ff;0,4*16=ff;0,5*16=ff;0,6*16=ff;0,7*16=ff;0,8*16=ff;0,9*16=ff;0,10*16=ff;0,11*16=ff;0,12*16=ff;0,13*16=ff;0,14*16=ff;0,15*16=ff,-,-,-,-,-,-,-,-
reserved decoded mip 2: min=4,9*1=02 used=-,-,-,-,-,-,-,-,-
layout 189: last=477 hash=059a104466afccd3 words: 1 2 4 8 0 8 0 1 2 4 2 4 8 0 1 0 1 2 4 8 4 8 0 1 2 1 2 4 8 0 8 0
layout 190: last=757 hash=ab6cb2b6f13af543 words: 9 8 8 9 e e d c 9 8 8 9 e e d c 9 8 8 9 e e d c 9 8 8 9 e e d c
device ok
)";

HRESULT exerciseTiled(Context &Ctx) {
  Bench B(Ctx);
  HRESULT Result = B.init();
  if (FAILED(Result))
    return Result;
  // A reserved 256x256 paired texture with only its first tile mapped.
  Maps M;
  Result = M.init(B, 256, 256, 1, 9, 16, 16, false, true);
  if (FAILED(Result))
    return Result;
  ComPtr<ID3D12Heap> Heap;
  Result = Ctx.heap(Tile, Heap);
  if (FAILED(Result))
    return Result;
  D3D12_TILED_RESOURCE_COORDINATE Coord{0, 0, 0, 0};
  D3D12_TILE_REGION_SIZE Size{1, FALSE, 0, 0, 0};
  UINT Offset = 0, Count = 1;
  D3D12_TILE_RANGE_FLAGS Flags = D3D12_TILE_RANGE_FLAG_NONE;
  Ctx.Queue->UpdateTileMappings(M.Paired.Get(), 1, &Coord, &Size, Heap.Get(), 1,
                                &Flags, &Offset, &Count,
                                D3D12_TILE_MAPPING_FLAG_NONE);
  auto P = samplerDesc(Point);
  std::vector<WriteCase> Cases = {
      {"reserved mapped", L"LevelCS", P, params(0.05f, 0.05f, 0)},
      {"reserved unmapped", L"LevelCS", P, params(0.9f, 0.9f, 0)},
      {"reserved packed mip", L"LevelCS", P, params(0.9f, 0.9f, 7)},
      {"reserved pixel", L"ImplicitPS", P,
       params(0, 0, 0, 0, 1.0f / 64, 0, 0, 1.0f / 64), 64},
  };
  Result = runWrites(Ctx, B, M, Cases);
  if (FAILED(Result))
    return Result;
  // Decode into reserved R8_UINT textures with every tile mapped.
  ComPtr<ID3D12Heap> DecodedHeap;
  Result = Ctx.heap(16 * Tile, DecodedHeap);
  if (FAILED(Result))
    return Result;
  UINT HeapTile = 0;
  for (auto [Out, Desc] :
       {std::pair{std::addressof(M.MinMipOut), M.MinMipDecoded.Desc},
        std::pair{std::addressof(M.UsedOut), M.UsedDecoded.Desc}}) {
    Desc.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
    D3D12_RESOURCE_DESC Legacy{};
    std::memcpy(&Legacy, &Desc, sizeof(Legacy));
    Out->Reset();
    Result = Ctx.Device->CreateReservedResource(
        &Legacy, D3D12_RESOURCE_STATE_RESOLVE_DEST, nullptr,
        IID_PPV_ARGS(Out->GetAddressOf()));
    if (FAILED(Result)) {
      Ctx.line("reserved decoded: create=0x%08lx device %s",
               static_cast<unsigned long>(Result), Ctx.health().c_str());
      return finish(Ctx, "tiled", TiledReport);
    }
    UINT Tiles = 0;
    Ctx.Device->GetResourceTiling(Out->Get(), &Tiles, nullptr, nullptr, nullptr,
                                  0, nullptr);
    Ctx.line("reserved decoded tiles=%u", Tiles);
    UINT First = HeapTile;
    HeapTile += Tiles;
    if (HeapTile > 16)
      return check("Reserved decoded tiles", E_FAIL);
    Ctx.Queue->UpdateTileMappings(Out->Get(), 1, nullptr, nullptr,
                                  DecodedHeap.Get(), 1, nullptr, &First, &Tiles,
                                  D3D12_TILE_MAPPING_FLAG_NONE);
  }
  Result = runWrites(
      Ctx, B, M,
      {{"reserved decoded", L"LevelCS", P, params(0.05f, 0.05f, 0)},
       {"reserved decoded mip 2", L"LevelCS", P, params(0.3f, 0.6f, 2)}});
  if (FAILED(Result))
    return Result;
  // The bytes of placed feedback maps, encoded from a pattern, read back
  // through a buffer aliasing the same heap.
  for (DXGI_FORMAT Format : {MinMipFormat, UsedFormat}) {
    // MinMip has five regions a row, to show the row pitch.
    auto Desc =
        feedbackDesc(Format, Format == MinMipFormat ? 40 : 64, 48, 2, 4, 8, 4);
    ComPtr<ID3D12Heap> Store;
    ComPtr<ID3D12Resource> Map, Alias, Source, Back;
    Result = Ctx.heap(Tile, Store);
    if (SUCCEEDED(Result))
      Result = Ctx.Device8->CreatePlacedResource1(
          Store.Get(), 0, &Desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
          IID_PPV_ARGS(&Map));
    auto AliasDesc = bufferDesc(Tile);
    if (SUCCEEDED(Result))
      Result = Ctx.Device8->CreatePlacedResource1(
          Store.Get(), 0, &AliasDesc, D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr,
          IID_PPV_ARGS(&Alias));
    if (FAILED(Result))
      return check("Place feedback layout", Result);
    Decoded D;
    D.Desc = decodedDesc(Desc);
    D.layout(Ctx.Device8.Get());
    Result = Ctx.committed(D3D12_HEAP_TYPE_DEFAULT, D.Desc,
                           D3D12_RESOURCE_STATE_COPY_SOURCE, Source);
    if (SUCCEEDED(Result))
      Result =
          fillDecoded(Ctx, Source.Get(), D, D3D12_RESOURCE_STATE_COPY_SOURCE,
                      D3D12_RESOURCE_STATE_COPY_SOURCE,
                      [&](UINT S, UINT X, UINT Y) -> unsigned char {
                        if (Format == MinMipFormat)
                          return (X + Y * 3 + S) % 5 == 4
                                     ? 0xff
                                     : (unsigned char)((X + Y * 3 + S) % 5);
                        return (X * 7 + Y * 3 + S) % 3 ? 0 : 0xff;
                      });
    std::vector<unsigned char> Zeros(Tile);
    ComPtr<ID3D12Resource> Zero;
    if (SUCCEEDED(Result))
      Result = Ctx.upload(Zeros.data(), Zeros.size(), Zero);
    if (SUCCEEDED(Result))
      Result = Ctx.readback(Tile, Back);
    if (FAILED(Result))
      return Result;
    D3D12_CPU_DESCRIPTOR_HANDLE Handle = B.slot(0, true);
    Result = Ctx.run([&](ID3D12GraphicsCommandList1 *List) {
      transition(List, Alias.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                 D3D12_RESOURCE_STATE_COPY_DEST);
      List->CopyBufferRegion(Alias.Get(), 0, Zero.Get(), 0, Tile);
      transition(List, Alias.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                 D3D12_RESOURCE_STATE_COPY_SOURCE);
      aliasing(List);
      encode(List, Map.Get(), Source.Get());
      aliasing(List);
      List->CopyBufferRegion(Back.Get(), 0, Alias.Get(), 0, Tile);
    });
    (void)Handle;
    std::vector<unsigned char> Bytes;
    if (SUCCEEDED(Result))
      Result = Ctx.read(Back.Get(), Tile, Bytes);
    if (FAILED(Result)) {
      Ctx.line("layout %d: 0x%08lx device %s", Format,
               static_cast<unsigned long>(Result), Ctx.health().c_str());
      return finish(Ctx, "tiled", TiledReport);
    }
    size_t Used = Bytes.size();
    while (Used && !Bytes[Used - 1])
      --Used;
    std::string Words;
    for (size_t I = 0; I < 32 && I * 4 < Bytes.size(); ++I) {
      std::uint32_t Word;
      std::memcpy(&Word, Bytes.data() + I * 4, 4);
      char Text[16];
      std::snprintf(Text, sizeof(Text), " %x", Word);
      Words += Text;
    }
    Ctx.line("layout %d: last=%zu hash=%016llx words:%s", Format, Used,
             static_cast<unsigned long long>(fnv(Bytes.data(), Bytes.size())),
             Words.c_str());
  }
  Ctx.line("device %s", Ctx.health().c_str());
  return finish(Ctx, "tiled", TiledReport);
}

using Exercise = HRESULT (*)(Context &);
struct ModeEntry {
  const wchar_t *Name;
  Exercise Run;
};
constexpr ModeEntry Modes[] = {
    {L"feedback-caps", exerciseCaps},
    {L"feedback-resources", exerciseResources},
    {L"feedback-write", exerciseWrite},
    {L"feedback-resolve", exerciseResolve},
    {L"feedback-clear", exerciseClear},
    {L"feedback-tiled", exerciseTiled},
};
} // namespace

bool isGraphicsFeedbackMode(const wchar_t *Mode) {
  for (const ModeEntry &M : Modes)
    if (std::wcscmp(Mode, M.Name) == 0)
      return true;
  return false;
}

// --[reference-]graphics-pipeline MODE PREFIX, where PREFIX-<Entry>.dxil
// holds each GraphicsSamplerFeedback.hlsl entry.
HRESULT exerciseGraphicsFeedback(ID3D12Device *Device,
                                 ID3D12CommandQueue *Queue, const wchar_t *Mode,
                                 const wchar_t *Prefix) {
  Context Ctx;
  Ctx.Device = Device;
  Ctx.Queue = Queue;
  Ctx.Prefix = Prefix;
  HRESULT Result = Device->QueryInterface(IID_PPV_ARGS(&Ctx.Device8));
  if (FAILED(Result))
    return check("Query ID3D12Device8", Result);
  for (const ModeEntry &M : Modes)
    if (std::wcscmp(Mode, M.Name) == 0)
      return M.Run(Ctx);
  return E_INVALIDARG;
}
