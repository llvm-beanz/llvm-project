//===- WarpRaytracingASProbe.cpp - DXR acceleration structure probe -------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Public-API checks of DXR 1.1 acceleration structures (W5 rows A4 and B1 to
// B14), shared by the owned and stock WARP probes. Acceleration-structure
// contents are implementation-defined, so the oracles are relationships every
// driver satisfies: postbuild sizes fit the prebuild bound and agree between
// inline and emitted queries, copies preserve them, serialized headers name
// the structure's BLAS pointers and sizes, deserialized structures answer
// like their sources, and visualization decodes reproduce the inputs.
//
// rt-as-traverse is owned-only and white-box: FeMe's GPU addresses are host
// addresses, so it reads the built bytes back and traverses them with the
// engine's ray query (FeMeWarpRTTraceRay). End-to-end hits through RayQuery
// and DispatchRays come with the W5 shader slices.
//
// Every rt-* mode runs with FEME_WARP_EXPERIMENTAL_RAYTRACING=1.
//
//===----------------------------------------------------------------------===//

#include "../windows-adapter-bootstrap/WarpRayTracingABI.h"

#include <windows.h>

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

bool isGraphicsRaytracingASMode(const wchar_t *Mode);
HRESULT exerciseGraphicsRaytracingAS(ID3D12Device *Device,
                                     ID3D12CommandQueue *Queue,
                                     const wchar_t *Mode,
                                     const wchar_t *Prefix);

namespace {
using Bytes = std::vector<std::uint8_t>;

constexpr UINT64 ASAlignment =
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT;
constexpr UINT64 SerializedHeaderSize = 56;
constexpr UINT64 VisualizationHeaderSize = 8;
constexpr UINT64 GeometryDescSize = sizeof(D3D12_RAYTRACING_GEOMETRY_DESC);
static_assert(GeometryDescSize == 56);
static_assert(sizeof(D3D12_RAYTRACING_INSTANCE_DESC) == 64);

HRESULT check(const char *What, HRESULT Result) {
  if (FAILED(Result))
    std::fprintf(stderr, "%s failed: 0x%08lx\n", What,
                 static_cast<unsigned long>(Result));
  return Result;
}

bool ownedDriver() {
  return GetModuleHandleW(L"feme_warp_runtime.dll") ||
         GetModuleHandleW(L"feme_warp_compiler.dll");
}

UINT64 alignUp(UINT64 Value, UINT64 Alignment) {
  return (Value + Alignment - 1) / Alignment * Alignment;
}

std::uint16_t halfBits(float Value) {
  if (Value == 0.0f)
    return 0;
  std::uint32_t Bits;
  std::memcpy(&Bits, &Value, 4);
  std::uint32_t Sign = (Bits >> 16) & 0x8000;
  std::int32_t Exponent = std::int32_t((Bits >> 23) & 0xFF) - 127 + 15;
  return std::uint16_t(Sign | (std::uint32_t(Exponent) << 10) |
                       ((Bits >> 13) & 0x3FF));
}

template <typename T> void append(Bytes &Out, T Value) {
  const auto *P = reinterpret_cast<const std::uint8_t *>(&Value);
  Out.insert(Out.end(), P, P + sizeof(T));
}

// The tier 1.1 vertex formats with their sizes and an encoder for positions
// in [0, 1].
struct VertexFormat {
  DXGI_FORMAT Format;
  const char *Name;
  UINT Size;
};
const VertexFormat VertexFormats[] = {
    {DXGI_FORMAT_R32G32_FLOAT, "R32G32_FLOAT", 8},
    {DXGI_FORMAT_R32G32B32_FLOAT, "R32G32B32_FLOAT", 12},
    {DXGI_FORMAT_R16G16_FLOAT, "R16G16_FLOAT", 4},
    {DXGI_FORMAT_R16G16B16A16_FLOAT, "R16G16B16A16_FLOAT", 8},
    {DXGI_FORMAT_R16G16_SNORM, "R16G16_SNORM", 4},
    {DXGI_FORMAT_R16G16B16A16_SNORM, "R16G16B16A16_SNORM", 8},
    {DXGI_FORMAT_R16G16B16A16_UNORM, "R16G16B16A16_UNORM", 8},
    {DXGI_FORMAT_R16G16_UNORM, "R16G16_UNORM", 4},
    {DXGI_FORMAT_R10G10B10A2_UNORM, "R10G10B10A2_UNORM", 4},
    {DXGI_FORMAT_R8G8B8A8_UNORM, "R8G8B8A8_UNORM", 4},
    {DXGI_FORMAT_R8G8_UNORM, "R8G8_UNORM", 2},
    {DXGI_FORMAT_R8G8B8A8_SNORM, "R8G8B8A8_SNORM", 4},
    {DXGI_FORMAT_R8G8_SNORM, "R8G8_SNORM", 2},
};

// Encode (X, Y, 0) in Format, padded to Stride.
void encodeVertex(Bytes &Out, DXGI_FORMAT Format, float X, float Y,
                  UINT Stride) {
  size_t Start = Out.size();
  auto U16 = [](float V) { return std::uint16_t(std::lround(V * 65535.0f)); };
  auto S16 = [](float V) { return std::int16_t(std::lround(V * 32767.0f)); };
  auto U8 = [](float V) { return std::uint8_t(std::lround(V * 255.0f)); };
  auto S8 = [](float V) { return std::int8_t(std::lround(V * 127.0f)); };
  switch (Format) {
  case DXGI_FORMAT_R32G32_FLOAT:
    append(Out, X), append(Out, Y);
    break;
  case DXGI_FORMAT_R32G32B32_FLOAT:
    append(Out, X), append(Out, Y), append(Out, 0.0f);
    break;
  case DXGI_FORMAT_R16G16_FLOAT:
    append(Out, halfBits(X)), append(Out, halfBits(Y));
    break;
  case DXGI_FORMAT_R16G16B16A16_FLOAT:
    append(Out, halfBits(X)), append(Out, halfBits(Y));
    append(Out, halfBits(0)), append(Out, halfBits(1));
    break;
  case DXGI_FORMAT_R16G16_SNORM:
    append(Out, S16(X)), append(Out, S16(Y));
    break;
  case DXGI_FORMAT_R16G16B16A16_SNORM:
    append(Out, S16(X)), append(Out, S16(Y)), append(Out, S16(0));
    append(Out, S16(1));
    break;
  case DXGI_FORMAT_R16G16B16A16_UNORM:
    append(Out, U16(X)), append(Out, U16(Y)), append(Out, U16(0));
    append(Out, U16(1));
    break;
  case DXGI_FORMAT_R16G16_UNORM:
    append(Out, U16(X)), append(Out, U16(Y));
    break;
  case DXGI_FORMAT_R10G10B10A2_UNORM: {
    std::uint32_t R = std::lround(X * 1023.0f), G = std::lround(Y * 1023.0f);
    append(Out, std::uint32_t(R | G << 10 | 3u << 30));
    break;
  }
  case DXGI_FORMAT_R8G8B8A8_UNORM:
    append(Out, U8(X)), append(Out, U8(Y)), append(Out, U8(0));
    append(Out, U8(1));
    break;
  case DXGI_FORMAT_R8G8_UNORM:
    append(Out, U8(X)), append(Out, U8(Y));
    break;
  case DXGI_FORMAT_R8G8B8A8_SNORM:
    append(Out, S8(X)), append(Out, S8(Y)), append(Out, S8(0));
    append(Out, S8(1));
    break;
  case DXGI_FORMAT_R8G8_SNORM:
    append(Out, S8(X)), append(Out, S8(Y));
    break;
  default:
    break;
  }
  Out.resize(Start + Stride);
}

// The unit quad in the z = 0 plane as two triangles: (0,0) (1,0) (0,1) and
// (1,0) (1,1) (0,1). A ray down +z at (0.25, 0.25) hits primitive 0 and at
// (0.75, 0.75) primitive 1, both at the origin's distance.
const float QuadTriangles[6][2] = {{0, 0}, {1, 0}, {0, 1},
                                   {1, 0}, {1, 1}, {0, 1}};
// The same quad indexed.
const float QuadVertices[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
const std::uint32_t QuadIndices[6] = {0, 1, 3, 1, 2, 3};

// Postbuild answers for one acceleration structure.
struct Postbuild {
  UINT64 Compacted = 0, Current = 0, Visualization = 0, Serialized = 0,
         Pointers = 0;
  bool operator==(const Postbuild &O) const {
    return Compacted == O.Compacted && Current == O.Current &&
           Visualization == O.Visualization && Serialized == O.Serialized &&
           Pointers == O.Pointers;
  }
};

struct AS {
  ComPtr<ID3D12Resource> Resource;
  UINT64 VA = 0, Size = 0;
  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO Prebuild{};
  Postbuild Info;
  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE Type{};
};

struct Probe {
  ComPtr<ID3D12Device5> Device;
  ID3D12CommandQueue *Queue = nullptr;
  ComPtr<ID3D12CommandQueue> ComputeQueue;
  ComPtr<ID3D12CommandAllocator> Allocator, ComputeAllocator;
  ComPtr<ID3D12GraphicsCommandList4> List, ComputeList;
  ID3D12GraphicsCommandList4 *Current = nullptr;
  ComPtr<ID3D12Fence> Fence;
  UINT64 FenceValue = 0;
  HRESULT Result = S_OK;
  bool Owned = false;
  std::string Case;
  std::deque<ComPtr<ID3D12Resource>> Keep;
  // Every buffer's GPU range, for the white-box resolver.
  std::vector<std::pair<UINT64, UINT64>> Ranges;
  ComPtr<ID3D12Resource> Postbuilds;
  UINT64 PostbuildVA = 0;

  void fail(const char *Format, ...) {
    va_list Args;
    va_start(Args, Format);
    std::fprintf(stderr, "%s: ", Case.c_str());
    std::vfprintf(stderr, Format, Args);
    std::fprintf(stderr, "\n");
    va_end(Args);
    Result = E_FAIL;
  }
  bool expect(bool Condition, const char *What) {
    if (!Condition)
      fail("%s", What);
    return Condition;
  }
  bool ok(const char *What, HRESULT Hr) {
    if (FAILED(Hr)) {
      fail("%s failed: 0x%08lx", What, static_cast<unsigned long>(Hr));
      return false;
    }
    return true;
  }

  HRESULT init(ID3D12Device *Base, ID3D12CommandQueue *Direct) {
    Owned = ownedDriver();
    Queue = Direct;
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 Options{};
    HRESULT Hr = Base->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5,
                                           &Options, sizeof(Options));
    if (FAILED(Hr) || Options.RaytracingTier < D3D12_RAYTRACING_TIER_1_1)
      return check("Ray tracing tier 1.1", E_FAIL);
    Hr = check("ID3D12Device5", Base->QueryInterface(IID_PPV_ARGS(&Device)));
    D3D12_COMMAND_QUEUE_DESC ComputeDesc{D3D12_COMMAND_LIST_TYPE_COMPUTE};
    if (SUCCEEDED(Hr))
      Hr = check("Compute queue",
                 Device->CreateCommandQueue(&ComputeDesc,
                                            IID_PPV_ARGS(&ComputeQueue)));
    if (SUCCEEDED(Hr))
      Hr = check("Allocator",
                 Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                IID_PPV_ARGS(&Allocator)));
    if (SUCCEEDED(Hr))
      Hr = check("Compute allocator", Device->CreateCommandAllocator(
                                          D3D12_COMMAND_LIST_TYPE_COMPUTE,
                                          IID_PPV_ARGS(&ComputeAllocator)));
    if (SUCCEEDED(Hr))
      Hr = check("List", Device->CreateCommandList(
                             0, D3D12_COMMAND_LIST_TYPE_DIRECT, Allocator.Get(),
                             nullptr, IID_PPV_ARGS(&List)));
    if (SUCCEEDED(Hr))
      Hr = check("List close", List->Close());
    if (SUCCEEDED(Hr))
      Hr = check("Compute list",
                 Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE,
                                           ComputeAllocator.Get(), nullptr,
                                           IID_PPV_ARGS(&ComputeList)));
    if (SUCCEEDED(Hr))
      Hr = check("Compute list close", ComputeList->Close());
    if (SUCCEEDED(Hr))
      Hr = check("Fence", Device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                              IID_PPV_ARGS(&Fence)));
    if (SUCCEEDED(Hr)) {
      Postbuilds = buffer(D3D12_HEAP_TYPE_DEFAULT, 4096,
                          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      Hr = Postbuilds ? S_OK : E_FAIL;
      if (Postbuilds)
        PostbuildVA = Postbuilds->GetGPUVirtualAddress();
    }
    return Hr;
  }

  ComPtr<ID3D12Resource> buffer(D3D12_HEAP_TYPE Heap, UINT64 Size,
                                D3D12_RESOURCE_FLAGS Flags,
                                D3D12_RESOURCE_STATES State) {
    D3D12_HEAP_PROPERTIES Properties{Heap};
    D3D12_RESOURCE_DESC Desc{};
    Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    Desc.Width = std::max<UINT64>(Size, ASAlignment);
    Desc.Height = 1;
    Desc.DepthOrArraySize = 1;
    Desc.MipLevels = 1;
    Desc.SampleDesc.Count = 1;
    Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    Desc.Flags = Flags;
    ComPtr<ID3D12Resource> Resource;
    if (!ok("CreateCommittedResource",
            Device->CreateCommittedResource(&Properties, D3D12_HEAP_FLAG_NONE,
                                            &Desc, State, nullptr,
                                            IID_PPV_ARGS(&Resource))))
      return nullptr;
    Keep.push_back(Resource);
    Ranges.push_back({Resource->GetGPUVirtualAddress(), Desc.Width});
    return Resource;
  }

  // An upload-heap copy of Data; returns its GPU address.
  UINT64 upload(const void *Data, UINT64 Size) {
    auto Resource =
        buffer(D3D12_HEAP_TYPE_UPLOAD, Size, D3D12_RESOURCE_FLAG_NONE,
               D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!Resource)
      return 0;
    void *Mapped = nullptr;
    if (!ok("Map upload", Resource->Map(0, nullptr, &Mapped)))
      return 0;
    std::memcpy(Mapped, Data, Size);
    Resource->Unmap(0, nullptr);
    return Resource->GetGPUVirtualAddress();
  }
  UINT64 upload(const Bytes &Data) { return upload(Data.data(), Data.size()); }

  AS allocateAS(UINT64 Size) {
    AS Out;
    Out.Size = alignUp(std::max<UINT64>(Size, ASAlignment), ASAlignment);
    Out.Resource =
        buffer(D3D12_HEAP_TYPE_DEFAULT, Out.Size,
               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
               D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
    if (Out.Resource)
      Out.VA = Out.Resource->GetGPUVirtualAddress();
    return Out;
  }

  ComPtr<ID3D12Resource> scratch(UINT64 Size) {
    return buffer(D3D12_HEAP_TYPE_DEFAULT, alignUp(Size + 1, ASAlignment),
                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  }

  void begin(bool Compute = false) {
    auto *Alloc = Compute ? ComputeAllocator.Get() : Allocator.Get();
    Current = Compute ? ComputeList.Get() : List.Get();
    ok("Allocator reset", Alloc->Reset());
    ok("List reset", Current->Reset(Alloc, nullptr));
  }

  bool submit() {
    bool Compute = Current == ComputeList.Get();
    if (!ok("List close", Current->Close()))
      return false;
    ID3D12CommandList *Lists[] = {Current};
    auto *Target = Compute ? ComputeQueue.Get() : Queue;
    Target->ExecuteCommandLists(1, Lists);
    ok("Signal", Target->Signal(Fence.Get(), ++FenceValue));
    HANDLE Event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!Event)
      return ok("CreateEvent", HRESULT_FROM_WIN32(GetLastError()));
    if (SUCCEEDED(Fence->SetEventOnCompletion(FenceValue, Event)))
      WaitForSingleObject(Event, INFINITE);
    CloseHandle(Event);
    return ok("Device health", Device->GetDeviceRemovedReason());
  }

  void uavBarrier(ID3D12Resource *Resource) {
    D3D12_RESOURCE_BARRIER Barrier{D3D12_RESOURCE_BARRIER_TYPE_UAV};
    Barrier.UAV.pResource = Resource;
    Current->ResourceBarrier(1, &Barrier);
  }

  void transition(ID3D12Resource *Resource, D3D12_RESOURCE_STATES Before,
                  D3D12_RESOURCE_STATES After) {
    D3D12_RESOURCE_BARRIER Barrier{D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
    Barrier.Transition.pResource = Resource;
    Barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    Barrier.Transition.StateBefore = Before;
    Barrier.Transition.StateAfter = After;
    Current->ResourceBarrier(1, &Barrier);
  }

  // Read Size bytes of a default-heap buffer in UNORDERED_ACCESS.
  Bytes readUAV(ID3D12Resource *Resource, UINT64 Size) {
    Bytes Out(Size);
    auto Readback =
        buffer(D3D12_HEAP_TYPE_READBACK, Size, D3D12_RESOURCE_FLAG_NONE,
               D3D12_RESOURCE_STATE_COPY_DEST);
    if (!Readback)
      return Out;
    begin();
    uavBarrier(Resource);
    transition(Resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
    Current->CopyBufferRegion(Readback.Get(), 0, Resource, 0, Size);
    transition(Resource, D3D12_RESOURCE_STATE_COPY_SOURCE,
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (!submit())
      return Out;
    void *Mapped = nullptr;
    D3D12_RANGE Range{0, SIZE_T(Size)};
    if (ok("Map readback", Readback->Map(0, &Range, &Mapped))) {
      std::memcpy(Out.data(), Mapped, Size);
      Readback->Unmap(0, nullptr);
    }
    return Out;
  }

  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO
  prebuild(const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS &In) {
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO Info{};
    Device->GetRaytracingAccelerationStructurePrebuildInfo(&In, &Info);
    return Info;
  }

  // The four postbuild descs at Offset: compacted, current, visualization
  // and serialization.
  static std::array<D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC,
                    4>
  postbuildDescs(UINT64 Base) {
    return {
        {{Base,
          D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE},
         {Base + 8,
          D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_CURRENT_SIZE},
         {Base + 16,
          D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_TOOLS_VISUALIZATION},
         {Base + 24,
          D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_SERIALIZATION}}};
  }
  static Postbuild parsePostbuild(const std::uint8_t *Data) {
    Postbuild P;
    std::memcpy(&P.Compacted, Data, 8);
    std::memcpy(&P.Current, Data + 8, 8);
    std::memcpy(&P.Visualization, Data + 16, 8);
    std::memcpy(&P.Serialized, Data + 24, 8);
    std::memcpy(&P.Pointers, Data + 32, 8);
    return P;
  }

  // Emit every postbuild type for Sources (two at most) into the postbuild
  // buffer and read them back.
  std::vector<Postbuild> emit(const std::vector<UINT64> &Sources) {
    begin();
    uavBarrier(nullptr);
    UINT Count = UINT(Sources.size());
    const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_TYPE Types[] = {
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE,
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_CURRENT_SIZE,
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_TOOLS_VISUALIZATION,
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_SERIALIZATION};
    // Type T writes its array at 512 * T + 256.
    for (UINT T = 0; T < 4; ++T) {
      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC Desc{
          PostbuildVA + 512 * T + 256, Types[T]};
      Current->EmitRaytracingAccelerationStructurePostbuildInfo(&Desc, Count,
                                                                Sources.data());
    }
    if (!submit())
      return {};
    Bytes Data = readUAV(Postbuilds.Get(), 2048);
    std::vector<Postbuild> Out(Count);
    for (UINT I = 0; I < Count; ++I) {
      std::memcpy(&Out[I].Compacted, &Data[256 + 8 * I], 8);
      std::memcpy(&Out[I].Current, &Data[768 + 8 * I], 8);
      std::memcpy(&Out[I].Visualization, &Data[1280 + 8 * I], 8);
      std::memcpy(&Out[I].Serialized, &Data[1792 + 16 * I], 8);
      std::memcpy(&Out[I].Pointers, &Data[1792 + 16 * I + 8], 8);
    }
    return Out;
  }

  Postbuild emitOne(UINT64 Source) {
    auto All = emit({Source});
    return All.empty() ? Postbuild{} : All[0];
  }

  // Check the relationships every driver's postbuild answers satisfy.
  void checkPostbuild(const AS &Structure, UINT64 Instances) {
    const Postbuild &P = Structure.Info;
    if (P.Current == 0 || P.Current > Structure.Size)
      fail("current size %llu outside (0, %llu]",
           static_cast<unsigned long long>(P.Current),
           static_cast<unsigned long long>(Structure.Size));
    if (P.Compacted == 0 || P.Compacted > P.Current)
      fail("compacted size %llu outside (0, current %llu]",
           static_cast<unsigned long long>(P.Compacted),
           static_cast<unsigned long long>(P.Current));
    if (Structure.Prebuild.ResultDataMaxSizeInBytes &&
        P.Current > Structure.Prebuild.ResultDataMaxSizeInBytes)
      fail("current size %llu above the prebuild bound %llu",
           static_cast<unsigned long long>(P.Current),
           static_cast<unsigned long long>(
               Structure.Prebuild.ResultDataMaxSizeInBytes));
    if (P.Pointers != Instances)
      fail("serialization names %llu BLAS pointers, expected %llu",
           static_cast<unsigned long long>(P.Pointers),
           static_cast<unsigned long long>(Instances));
    if (P.Serialized < SerializedHeaderSize + 8 * P.Pointers)
      fail("serialized size %llu below its header and pointers",
           static_cast<unsigned long long>(P.Serialized));
    if (P.Visualization < VisualizationHeaderSize)
      fail("visualization size %llu below its header",
           static_cast<unsigned long long>(P.Visualization));
  }

  // Build In into a fresh structure sized by its prebuild info, with every
  // postbuild type inline, then check the inline answers against emitted
  // ones and the postbuild relationships. Instances is the TLAS instance
  // count (zero for a BLAS).
  AS build(const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS &In,
           UINT64 Instances, bool Compute = false, bool Relations = true) {
    AS Out;
    auto Prebuild = prebuild(In);
    if (!Prebuild.ResultDataMaxSizeInBytes) {
      fail("prebuild reports no result size");
      return Out;
    }
    Out = allocateAS(Prebuild.ResultDataMaxSizeInBytes);
    Out.Prebuild = Prebuild;
    Out.Type = In.Type;
    auto Scratch = scratch(std::max(Prebuild.ScratchDataSizeInBytes,
                                    Prebuild.UpdateScratchDataSizeInBytes));
    if (!Out.Resource || !Scratch)
      return Out;
    begin(Compute);
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC Desc{};
    Desc.DestAccelerationStructureData = Out.VA;
    Desc.Inputs = In;
    Desc.ScratchAccelerationStructureData = Scratch->GetGPUVirtualAddress();
    auto Descs = postbuildDescs(PostbuildVA);
    Current->BuildRaytracingAccelerationStructure(&Desc, UINT(Descs.size()),
                                                  Descs.data());
    if (!submit())
      return Out;
    Bytes Inline = readUAV(Postbuilds.Get(), 48);
    Out.Info = emitOne(Out.VA);
    if (!(parsePostbuild(Inline.data()) == Out.Info))
      fail("inline postbuild info differs from the emitted info");
    if (Relations)
      checkPostbuild(Out, Instances);
    return Out;
  }

  void update(const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS &In,
              const AS &Source, const AS &Dest) {
    auto Scratch = scratch(Source.Prebuild.UpdateScratchDataSizeInBytes);
    if (!Scratch)
      return;
    begin();
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC Desc{};
    Desc.DestAccelerationStructureData = Dest.VA;
    Desc.Inputs = In;
    Desc.Inputs.Flags |=
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
    Desc.SourceAccelerationStructureData = Source.VA;
    Desc.ScratchAccelerationStructureData = Scratch->GetGPUVirtualAddress();
    Current->BuildRaytracingAccelerationStructure(&Desc, 0, nullptr);
    submit();
  }

  void copy(const AS &Dest, const AS &Source,
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE Mode) {
    begin();
    uavBarrier(nullptr);
    Current->CopyRaytracingAccelerationStructure(Dest.VA, Source.VA, Mode);
    submit();
  }
};

// Geometry builders.
D3D12_RAYTRACING_GEOMETRY_DESC
triangles(Probe &P, DXGI_FORMAT Format, UINT VertexSize, UINT Stride,
          DXGI_FORMAT IndexFormat = DXGI_FORMAT_UNKNOWN, UINT64 Transform = 0) {
  D3D12_RAYTRACING_GEOMETRY_DESC Desc{};
  Desc.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
  Desc.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
  auto &T = Desc.Triangles;
  T.VertexFormat = Format;
  T.Transform3x4 = Transform;
  Bytes Vertices;
  if (IndexFormat == DXGI_FORMAT_UNKNOWN) {
    for (const auto &V : QuadTriangles)
      encodeVertex(Vertices, Format, V[0], V[1], Stride);
    T.VertexCount = 6;
  } else {
    for (const auto &V : QuadVertices)
      encodeVertex(Vertices, Format, V[0], V[1], Stride);
    T.VertexCount = 4;
    Bytes Indices;
    for (std::uint32_t I : QuadIndices) {
      if (IndexFormat == DXGI_FORMAT_R16_UINT)
        append(Indices, std::uint16_t(I));
      else
        append(Indices, I);
    }
    T.IndexFormat = IndexFormat;
    T.IndexCount = 6;
    T.IndexBuffer = P.upload(Indices);
  }
  (void)VertexSize;
  T.VertexBuffer.StartAddress = P.upload(Vertices);
  T.VertexBuffer.StrideInBytes = Stride;
  return Desc;
}

D3D12_RAYTRACING_GEOMETRY_DESC aabbs(Probe &P, UINT Count, UINT Stride) {
  // Box I spans [2 + 2I, 3 + 2I] x [0, 1] x [0, 1].
  Bytes Data;
  for (UINT I = 0; I < Count; ++I) {
    D3D12_RAYTRACING_AABB Box{2.0f + 2 * I, 0, 0, 3.0f + 2 * I, 1, 1};
    append(Data, Box);
    Data.resize(Data.size() + Stride - sizeof(Box));
  }
  D3D12_RAYTRACING_GEOMETRY_DESC Desc{};
  Desc.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_PROCEDURAL_PRIMITIVE_AABBS;
  Desc.AABBs.AABBCount = Count;
  Desc.AABBs.AABBs.StartAddress = P.upload(Data);
  Desc.AABBs.AABBs.StrideInBytes = Stride;
  return Desc;
}

D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS
bottom(const D3D12_RAYTRACING_GEOMETRY_DESC *Descs, UINT Count,
       D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS Flags =
           D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE) {
  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS In{};
  In.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
  In.Flags = Flags;
  In.NumDescs = Count;
  In.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
  In.pGeometryDescs = Descs;
  return In;
}

D3D12_RAYTRACING_INSTANCE_DESC instance(UINT64 BLAS, UINT Id, float X,
                                        UINT Mask = 0xFF) {
  D3D12_RAYTRACING_INSTANCE_DESC Desc{};
  Desc.Transform[0][0] = Desc.Transform[1][1] = Desc.Transform[2][2] = 1;
  Desc.Transform[0][3] = X;
  Desc.InstanceID = Id;
  Desc.InstanceMask = Mask;
  Desc.AccelerationStructure = BLAS;
  return Desc;
}

D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS
top(UINT64 Instances, UINT Count,
    D3D12_ELEMENTS_LAYOUT Layout = D3D12_ELEMENTS_LAYOUT_ARRAY,
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS Flags =
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE) {
  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS In{};
  In.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
  In.Flags = Flags;
  In.NumDescs = Count;
  In.DescsLayout = Layout;
  In.InstanceDescs = Instances;
  return In;
}

void report(const char *What, std::initializer_list<const AS *> Structures) {
  std::printf("%s:", What);
  for (const AS *S : Structures)
    std::printf(
        " [prebuild %llu/%llu/%llu postbuild compacted %llu current "
        "%llu visualization %llu serialized %llu pointers %llu]",
        static_cast<unsigned long long>(S->Prebuild.ResultDataMaxSizeInBytes),
        static_cast<unsigned long long>(S->Prebuild.ScratchDataSizeInBytes),
        static_cast<unsigned long long>(
            S->Prebuild.UpdateScratchDataSizeInBytes),
        static_cast<unsigned long long>(S->Info.Compacted),
        static_cast<unsigned long long>(S->Info.Current),
        static_cast<unsigned long long>(S->Info.Visualization),
        static_cast<unsigned long long>(S->Info.Serialized),
        static_cast<unsigned long long>(S->Info.Pointers));
  std::printf("\n");
}

//===----------------------------------------------------------------------===//
// Scenes shared by the public and white-box modes.
//===----------------------------------------------------------------------===//

struct FormatScene {
  const char *Name;
  AS BLAS, TLAS;
};

// One BLAS and single-instance TLAS per vertex format and index format, plus
// a strided and a transformed variant (B2 to B5).
std::vector<FormatScene> buildFormatScenes(Probe &P) {
  std::vector<FormatScene> Out;
  auto Add = [&](const char *Name, const D3D12_RAYTRACING_GEOMETRY_DESC &G) {
    P.Case = Name;
    FormatScene S{Name};
    S.BLAS = P.build(bottom(&G, 1), 0);
    auto Instance = instance(S.BLAS.VA, 1, 0);
    S.TLAS = P.build(top(P.upload(&Instance, sizeof(Instance)), 1), 1);
    Out.push_back(S);
  };
  for (const auto &F : VertexFormats)
    Add(F.Name, triangles(P, F.Format, F.Size, F.Size));
  Add("R32G32B32_FLOAT stride 16",
      triangles(P, DXGI_FORMAT_R32G32B32_FLOAT, 12, 16));
  Add("R16 indices",
      triangles(P, DXGI_FORMAT_R32G32B32_FLOAT, 12, 12, DXGI_FORMAT_R16_UINT));
  Add("R32 indices",
      triangles(P, DXGI_FORMAT_R32G32B32_FLOAT, 12, 12, DXGI_FORMAT_R32_UINT));
  // Translate x by 10.
  const float Translate[12] = {1, 0, 0, 10, 0, 1, 0, 0, 0, 0, 1, 0};
  Add("transform",
      triangles(P, DXGI_FORMAT_R32G32B32_FLOAT, 12, 12, DXGI_FORMAT_R16_UINT,
                P.upload(Translate, sizeof(Translate))));
  return Out;
}

// Three instances: the quad (ID 7), the quad moved to x = 5 (ID 9, mask 2)
// and three AABBs (ID 11). Layout selects array or array of pointers, whose
// pointer array lists the descs in reverse.
struct InstanceScene {
  AS Quad, Boxes, TLAS;
  std::vector<UINT64> BLASPointers;
};

InstanceScene buildInstanceScene(Probe &P, D3D12_ELEMENTS_LAYOUT Layout,
                                 const char *Name) {
  InstanceScene S;
  P.Case = std::string(Name) + " quad BLAS";
  auto Quad = triangles(P, DXGI_FORMAT_R32G32B32_FLOAT, 12, 12);
  S.Quad = P.build(bottom(&Quad, 1), 0);
  P.Case = std::string(Name) + " AABB BLAS";
  auto Box = aabbs(P, 3, 32);
  S.Boxes = P.build(bottom(&Box, 1), 0);
  D3D12_RAYTRACING_INSTANCE_DESC Instances[] = {instance(S.Quad.VA, 7, 0),
                                                instance(S.Quad.VA, 9, 5, 2),
                                                instance(S.Boxes.VA, 11, 0)};
  S.BLASPointers = {S.Quad.VA, S.Quad.VA, S.Boxes.VA};
  UINT64 Address = P.upload(Instances, sizeof(Instances));
  if (Layout == D3D12_ELEMENTS_LAYOUT_ARRAY_OF_POINTERS) {
    UINT64 Pointers[] = {Address + 2 * sizeof(Instances[0]),
                         Address + sizeof(Instances[0]), Address};
    Address = P.upload(Pointers, sizeof(Pointers));
    std::reverse(S.BLASPointers.begin(), S.BLASPointers.end());
  }
  P.Case = std::string(Name) + " TLAS";
  S.TLAS = P.build(top(Address, 3, Layout), 3);
  return S;
}

//===----------------------------------------------------------------------===//
// rt-as-build: prebuild info, builds, flags and postbuild info.
//===----------------------------------------------------------------------===//

void exerciseBuilds(Probe &P) {
  auto Formats = buildFormatScenes(P);
  for (const auto &S : Formats)
    report(S.Name, {&S.BLAS, &S.TLAS});
  // Every build flag combination the tier allows (B4).
  const std::pair<D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS,
                  const char *>
      Flags[] = {
          {D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE,
           "allow update"},
          {D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION,
           "allow compaction"},
          {D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE,
           "prefer fast trace"},
          {D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD,
           "prefer fast build"},
          {D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_MINIMIZE_MEMORY,
           "minimize memory"},
          {D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION |
               D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE |
               D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE,
           "compaction, update and fast trace"}};
  auto Quad = triangles(P, DXGI_FORMAT_R32G32B32_FLOAT, 12, 12);
  for (const auto &[Flag, Name] : Flags) {
    P.Case = std::string("BLAS ") + Name;
    AS BLAS = P.build(bottom(&Quad, 1, Flag), 0);
    auto Instance = instance(BLAS.VA, 1, 0);
    P.Case = std::string("TLAS ") + Name;
    AS TLAS = P.build(top(P.upload(&Instance, sizeof(Instance)), 1,
                          D3D12_ELEMENTS_LAYOUT_ARRAY, Flag),
                      1);
    report(P.Case.c_str(), {&BLAS, &TLAS});
  }
  // Geometry flags, several geometries and mixed sizes (B2).
  P.Case = "geometry flags";
  D3D12_RAYTRACING_GEOMETRY_DESC Several[] = {
      triangles(P, DXGI_FORMAT_R32G32B32_FLOAT, 12, 12),
      triangles(P, DXGI_FORMAT_R16G16_FLOAT, 4, 4, DXGI_FORMAT_R32_UINT),
      triangles(P, DXGI_FORMAT_R8G8_SNORM, 2, 2, DXGI_FORMAT_R16_UINT)};
  Several[1].Flags =
      D3D12_RAYTRACING_GEOMETRY_FLAG_NO_DUPLICATE_ANYHIT_INVOCATION;
  Several[2].Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_NONE;
  AS Mixed = P.build(bottom(Several, 3), 0);
  report("three geometries", {&Mixed});
  // AABB geometry with a padded stride (B3), and several AABB geometries.
  P.Case = "AABBs";
  D3D12_RAYTRACING_GEOMETRY_DESC Boxes[] = {aabbs(P, 3, 32), aabbs(P, 1, 24)};
  Boxes[1].Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
  AS BoxBLAS = P.build(bottom(Boxes, 2), 0);
  report("AABBs", {&BoxBLAS});
  // Postbuild sizes grow with the primitive count (B1).
  P.Case = "prebuild growth";
  std::vector<float> Many;
  for (UINT I = 0; I < 3 * 256; ++I) {
    Many.push_back(float(I % 3 == 1) + float(I / 3));
    Many.push_back(float(I % 3 == 2));
    Many.push_back(0);
  }
  D3D12_RAYTRACING_GEOMETRY_DESC Large{};
  Large.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
  Large.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
  Large.Triangles.VertexCount = UINT(Many.size() / 3);
  Large.Triangles.VertexBuffer.StartAddress =
      P.upload(Many.data(), Many.size() * sizeof(float));
  Large.Triangles.VertexBuffer.StrideInBytes = 12;
  AS LargeBLAS = P.build(bottom(&Large, 1), 0);
  report("256 triangles", {&LargeBLAS, &Formats[1].BLAS});
  if (LargeBLAS.Prebuild.ResultDataMaxSizeInBytes <
          Formats[1].BLAS.Prebuild.ResultDataMaxSizeInBytes ||
      LargeBLAS.Info.Current <= Formats[1].BLAS.Info.Current)
    P.fail("256 triangles do not need more space than 2");
  // Prebuild info for counts alone: no addresses are read (B1).
  P.Case = "prebuild without data";
  D3D12_RAYTRACING_GEOMETRY_DESC Unbound = Large;
  Unbound.Triangles.VertexBuffer.StartAddress = 0;
  auto Info = P.prebuild(bottom(&Unbound, 1));
  P.expect(Info.ResultDataMaxSizeInBytes ==
               LargeBLAS.Prebuild.ResultDataMaxSizeInBytes,
           "prebuild info depends on vertex data");
  auto TopInfo = P.prebuild(top(0, 1000));
  P.expect(TopInfo.ResultDataMaxSizeInBytes > 0,
           "1000-instance prebuild reports no size");
  // Instance layouts (B6, B7) and an empty TLAS.
  for (auto Layout :
       {D3D12_ELEMENTS_LAYOUT_ARRAY, D3D12_ELEMENTS_LAYOUT_ARRAY_OF_POINTERS}) {
    const char *Name = Layout == D3D12_ELEMENTS_LAYOUT_ARRAY
                           ? "instance array"
                           : "instance pointers";
    auto S = buildInstanceScene(P, Layout, Name);
    report(Name, {&S.TLAS});
  }
  P.Case = "empty TLAS";
  AS Empty = P.build(top(0, 0), 0, false, false);
  report("empty TLAS", {&Empty});
  // Stock computes an empty TLAS's sizes in 32 bits and wraps: its current
  // and compacted sizes are 0xFFFFFFF0 and its serialized size is that plus
  // the 56-byte header. FeMe answers with its real (nonzero) size.
  if (!P.Owned && Empty.Info.Current == 0xFFFFFFF0ull &&
      Empty.Info.Compacted == 0xFFFFFFF0ull)
    std::printf("empty TLAS: stock deviation, sizes wrap to 0xFFFFFFF0\n");
  else
    P.checkPostbuild(Empty, 0);
  // A NaN instance transform builds (stock: the instance is inactive).
  P.Case = "NaN instance";
  auto NaN = instance(Formats[1].BLAS.VA, 3, 0);
  NaN.Transform[0][0] = std::numeric_limits<float>::quiet_NaN();
  AS NaNTLAS = P.build(top(P.upload(&NaN, sizeof(NaN)), 1), 1);
  report("NaN instance", {&NaNTLAS});
  // A build on the compute queue (B13).
  P.Case = "compute queue";
  AS ComputeBLAS = P.build(bottom(&Quad, 1), 0, true);
  P.expect(ComputeBLAS.Info == Formats[1].BLAS.Info,
           "compute-queue build answers differently");
  // Two sources in one emit place records consecutively (B9).
  P.Case = "emit array";
  auto Pair = P.emit({LargeBLAS.VA, Formats[1].BLAS.VA});
  if (Pair.size() != 2 || !(Pair[0] == LargeBLAS.Info) ||
      !(Pair[1] == Formats[1].BLAS.Info))
    P.fail("emitting two sources differs from emitting each");
}

//===----------------------------------------------------------------------===//
// rt-as-update: updates in place and into another structure (B8).
//===----------------------------------------------------------------------===//

// The quad lifted to z = Z.
D3D12_RAYTRACING_GEOMETRY_DESC liftedQuad(Probe &P, float Z) {
  std::vector<float> Vertices;
  for (const auto &V : QuadTriangles)
    Vertices.insert(Vertices.end(), {V[0], V[1], Z});
  D3D12_RAYTRACING_GEOMETRY_DESC Desc{};
  Desc.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
  Desc.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
  Desc.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
  Desc.Triangles.VertexCount = 6;
  Desc.Triangles.VertexBuffer.StartAddress =
      P.upload(Vertices.data(), Vertices.size() * sizeof(float));
  Desc.Triangles.VertexBuffer.StrideInBytes = 12;
  return Desc;
}

struct UpdateScene {
  AS InPlace, Source, Moved, TLASInPlace, TLASMoved, TLASSource;
};

UpdateScene buildUpdateScene(Probe &P) {
  UpdateScene S;
  constexpr auto Update =
      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
  auto Flat = liftedQuad(P, 0), Lifted = liftedQuad(P, 2);
  P.Case = "update in place";
  S.InPlace = P.build(bottom(&Flat, 1, Update), 0);
  Postbuild Before = S.InPlace.Info;
  P.update(bottom(&Lifted, 1, Update), S.InPlace, S.InPlace);
  S.InPlace.Info = P.emitOne(S.InPlace.VA);
  P.checkPostbuild(S.InPlace, 0);
  P.expect(S.InPlace.Info == Before, "an update changed the postbuild sizes");
  P.Case = "update into another structure";
  S.Source = P.build(bottom(&Flat, 1, Update), 0);
  S.Moved = P.allocateAS(S.Source.Prebuild.ResultDataMaxSizeInBytes);
  S.Moved.Prebuild = S.Source.Prebuild;
  P.update(bottom(&Lifted, 1, Update), S.Source, S.Moved);
  S.Moved.Info = P.emitOne(S.Moved.VA);
  P.checkPostbuild(S.Moved, 0);
  P.expect(S.Moved.Info == S.Source.Info,
           "an update's destination answers differently from its source");
  P.expect(P.emitOne(S.Source.VA) == S.Source.Info,
           "an update changed its source");
  // A TLAS update moves the instance to x = 3.
  P.Case = "TLAS update";
  auto Instance = instance(S.Source.VA, 5, 0);
  S.TLASInPlace = P.build(top(P.upload(&Instance, sizeof(Instance)), 1,
                              D3D12_ELEMENTS_LAYOUT_ARRAY, Update),
                          1);
  S.TLASSource = P.build(top(P.upload(&Instance, sizeof(Instance)), 1,
                             D3D12_ELEMENTS_LAYOUT_ARRAY, Update),
                         1);
  auto Moved = instance(S.Source.VA, 6, 3);
  auto MovedInputs = top(P.upload(&Moved, sizeof(Moved)), 1,
                         D3D12_ELEMENTS_LAYOUT_ARRAY, Update);
  P.update(MovedInputs, S.TLASInPlace, S.TLASInPlace);
  S.TLASMoved = P.allocateAS(S.TLASSource.Prebuild.ResultDataMaxSizeInBytes);
  S.TLASMoved.Prebuild = S.TLASSource.Prebuild;
  P.update(MovedInputs, S.TLASSource, S.TLASMoved);
  S.TLASMoved.Info = P.emitOne(S.TLASMoved.VA);
  P.checkPostbuild(S.TLASMoved, 1);
  P.expect(P.emitOne(S.TLASInPlace.VA) == S.TLASSource.Info,
           "a TLAS update changed the postbuild sizes");
  report("updates", {&S.InPlace, &S.Moved, &S.TLASMoved});
  return S;
}

//===----------------------------------------------------------------------===//
// rt-as-copy: clone, compact, serialize, deserialize, visualization decode
// and driver matching (A4, B10 to B12).
//===----------------------------------------------------------------------===//

struct SerializedHeader {
  D3D12_SERIALIZED_DATA_DRIVER_MATCHING_IDENTIFIER Identifier;
  UINT64 SerializedSize, DeserializedSize, Pointers;
};
static_assert(sizeof(SerializedHeader) == SerializedHeaderSize);

AS cloneInto(Probe &P, const AS &Source, UINT64 Size,
             D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE Mode) {
  AS Out = P.allocateAS(Size);
  Out.Prebuild = Source.Prebuild;
  Out.Type = Source.Type;
  P.copy(Out, Source, Mode);
  Out.Info = P.emitOne(Out.VA);
  return Out;
}

// Serialize Source into a UAV buffer and read it back.
Bytes serialize(Probe &P, const AS &Source) {
  auto Dest = P.buffer(D3D12_HEAP_TYPE_DEFAULT, Source.Info.Serialized,
                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  if (!Dest)
    return {};
  P.begin();
  P.uavBarrier(nullptr);
  P.Current->CopyRaytracingAccelerationStructure(
      Dest->GetGPUVirtualAddress(), Source.VA,
      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_SERIALIZE);
  if (!P.submit())
    return {};
  return P.readUAV(Dest.Get(), Source.Info.Serialized);
}

// Check a serialized structure's header against its postbuild answers and
// expected BLAS pointers, and return the header.
SerializedHeader checkSerialized(Probe &P, const AS &Source, const Bytes &Data,
                                 std::vector<UINT64> Pointers) {
  SerializedHeader Header{};
  if (Data.size() < sizeof(Header)) {
    P.fail("serialized data shorter than its header");
    return Header;
  }
  std::memcpy(&Header, Data.data(), sizeof(Header));
  if (Header.SerializedSize != Source.Info.Serialized)
    P.fail("serialized header size %llu, postbuild %llu",
           static_cast<unsigned long long>(Header.SerializedSize),
           static_cast<unsigned long long>(Source.Info.Serialized));
  if (Header.Pointers != Pointers.size())
    P.fail("serialized header names %llu BLAS pointers, expected %zu",
           static_cast<unsigned long long>(Header.Pointers), Pointers.size());
  if (Header.DeserializedSize == 0)
    P.fail("serialized header has no deserialized size");
  if (Header.Pointers == Pointers.size() &&
      Data.size() >= sizeof(Header) + 8 * Pointers.size()) {
    std::vector<UINT64> Got(Pointers.size());
    std::memcpy(Got.data(), Data.data() + sizeof(Header), 8 * Got.size());
    std::sort(Got.begin(), Got.end());
    std::sort(Pointers.begin(), Pointers.end());
    P.expect(Got == Pointers, "serialized BLAS pointers differ from the "
                              "instances' structures");
  }
  return Header;
}

AS deserialize(Probe &P, const Bytes &Data, const SerializedHeader &Header) {
  AS Out = P.allocateAS(Header.DeserializedSize);
  UINT64 Source = P.upload(Data);
  if (!Out.Resource || !Source)
    return Out;
  P.begin();
  P.Current->CopyRaytracingAccelerationStructure(
      Out.VA, Source,
      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_DESERIALIZE);
  if (P.submit())
    Out.Info = P.emitOne(Out.VA);
  return Out;
}

Bytes visualize(Probe &P, const AS &Source, UINT64 &Address) {
  auto Dest = P.buffer(D3D12_HEAP_TYPE_DEFAULT, Source.Info.Visualization,
                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  if (!Dest)
    return {};
  Address = Dest->GetGPUVirtualAddress();
  P.begin();
  P.uavBarrier(nullptr);
  P.Current->CopyRaytracingAccelerationStructure(
      Address, Source.VA,
      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_VISUALIZATION_DECODE_FOR_TOOLS);
  if (!P.submit())
    return {};
  return P.readUAV(Dest.Get(), Source.Info.Visualization);
}

using Triangle = std::array<float, 9>;

// The quad's triangles with each triangle's vertices rotated to start at the
// smallest, sorted.
std::vector<Triangle> canonical(std::vector<Triangle> Triangles) {
  for (auto &T : Triangles) {
    std::array<std::array<float, 3>, 3> V;
    for (UINT I = 0; I < 3; ++I)
      V[I] = {T[3 * I], T[3 * I + 1], T[3 * I + 2]};
    auto Min = std::min_element(V.begin(), V.end()) - V.begin();
    std::rotate(V.begin(), V.begin() + Min, V.end());
    for (UINT I = 0; I < 3; ++I)
      for (UINT C = 0; C < 3; ++C)
        T[3 * I + C] = V[I][C];
  }
  std::sort(Triangles.begin(), Triangles.end());
  return Triangles;
}

void checkBLASVisualization(Probe &P, const Bytes &Data, UINT64 Address,
                            const std::vector<Triangle> &Want) {
  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_TOOLS_VISUALIZATION_HEADER
  Header{};
  if (!P.expect(Data.size() >= sizeof(Header) + GeometryDescSize,
                "BLAS visualization shorter than one geometry"))
    return;
  std::memcpy(&Header, Data.data(), sizeof(Header));
  P.expect(Header.Type ==
               D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL,
           "BLAS visualization type");
  if (!P.expect(Header.NumDescs == 1, "BLAS visualization geometry count"))
    return;
  D3D12_RAYTRACING_GEOMETRY_DESC G;
  std::memcpy(&G, Data.data() + sizeof(Header), sizeof(G));
  if (!P.expect(G.Type == D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES &&
                    G.Triangles.VertexFormat == DXGI_FORMAT_R32G32B32_FLOAT &&
                    G.Triangles.Transform3x4 == 0,
                "BLAS visualization geometry form"))
    return;
  std::printf(
      "BLAS visualization: flags %u, %u vertices, %u indices (format "
      "%u), stride %llu\n",
      G.Flags, G.Triangles.VertexCount, G.Triangles.IndexCount,
      G.Triangles.IndexFormat,
      static_cast<unsigned long long>(G.Triangles.VertexBuffer.StrideInBytes));
  auto Offset = [&](UINT64 VA, UINT64 Size) -> const std::uint8_t * {
    if (VA < Address || VA - Address > Data.size() ||
        Size > Data.size() - (VA - Address))
      return nullptr;
    return Data.data() + (VA - Address);
  };
  UINT64 Stride = G.Triangles.VertexBuffer.StrideInBytes;
  UINT Count = G.Triangles.IndexFormat == DXGI_FORMAT_UNKNOWN
                   ? G.Triangles.VertexCount
                   : G.Triangles.IndexCount;
  const std::uint8_t *Vertices = Offset(
      G.Triangles.VertexBuffer.StartAddress,
      G.Triangles.VertexCount ? (G.Triangles.VertexCount - 1) * Stride + 12
                              : 0);
  const std::uint8_t *Indices =
      G.Triangles.IndexFormat == DXGI_FORMAT_UNKNOWN
          ? nullptr
          : Offset(
                G.Triangles.IndexBuffer,
                UINT64(Count) *
                    (G.Triangles.IndexFormat == DXGI_FORMAT_R16_UINT ? 2 : 4));
  if (!P.expect(Vertices && Count % 3 == 0 &&
                    (G.Triangles.IndexFormat == DXGI_FORMAT_UNKNOWN || Indices),
                "BLAS visualization buffers outside the decoded range"))
    return;
  std::vector<Triangle> Got(Count / 3);
  for (UINT I = 0; I < Count; ++I) {
    UINT Index = I;
    if (G.Triangles.IndexFormat == DXGI_FORMAT_R16_UINT)
      Index = reinterpret_cast<const std::uint16_t *>(Indices)[I];
    else if (G.Triangles.IndexFormat == DXGI_FORMAT_R32_UINT)
      Index = reinterpret_cast<const std::uint32_t *>(Indices)[I];
    if (Index >= G.Triangles.VertexCount) {
      P.fail("BLAS visualization index out of range");
      return;
    }
    std::memcpy(&Got[I / 3][3 * (I % 3)], Vertices + Index * Stride, 12);
  }
  P.expect(canonical(Got) == canonical(Want),
           "BLAS visualization triangles differ from the build inputs");
}

void checkTLASVisualization(
    Probe &P, const Bytes &Data,
    const std::vector<D3D12_RAYTRACING_INSTANCE_DESC> &Want) {
  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_TOOLS_VISUALIZATION_HEADER
  Header{};
  if (!P.expect(Data.size() >= sizeof(Header) + 64 * Want.size(),
                "TLAS visualization shorter than its instances"))
    return;
  std::memcpy(&Header, Data.data(), sizeof(Header));
  P.expect(Header.Type ==
               D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL,
           "TLAS visualization type");
  if (!P.expect(Header.NumDescs == Want.size(),
                "TLAS visualization instance count"))
    return;
  for (size_t I = 0; I < Want.size(); ++I) {
    D3D12_RAYTRACING_INSTANCE_DESC Got;
    std::memcpy(&Got, Data.data() + sizeof(Header) + 64 * I, sizeof(Got));
    if (std::memcmp(&Got, &Want[I], sizeof(Got)))
      P.fail("TLAS visualization instance %zu differs from its input", I);
  }
}

D3D12_DRIVER_MATCHING_IDENTIFIER_STATUS
matching(Probe &P, const D3D12_SERIALIZED_DATA_DRIVER_MATCHING_IDENTIFIER &Id) {
  return P.Device->CheckDriverMatchingIdentifier(
      D3D12_SERIALIZED_DATA_RAYTRACING_ACCELERATION_STRUCTURE, &Id);
}

void exerciseCopies(Probe &P) {
  // A BLAS with compaction allowed and a TLAS over it.
  P.Case = "copy BLAS";
  auto Quad = triangles(P, DXGI_FORMAT_R32G32B32_FLOAT, 12, 12);
  AS BLAS = P.build(
      bottom(
          &Quad, 1,
          D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION),
      0);
  std::vector<D3D12_RAYTRACING_INSTANCE_DESC> Instances = {
      instance(BLAS.VA, 1, 0), instance(BLAS.VA, 2, 4, 3)};
  P.Case = "copy TLAS";
  AS TLAS = P.build(
      top(P.upload(Instances.data(), Instances.size() * sizeof(Instances[0])),
          UINT(Instances.size()), D3D12_ELEMENTS_LAYOUT_ARRAY,
          D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION),
      Instances.size());
  report("copy sources", {&BLAS, &TLAS});
  // Clone (B10) and compact (B11) keep every postbuild answer; a compacted
  // copy fits in the compacted size.
  for (const AS *Source : {&BLAS, &TLAS}) {
    bool Top = Source == &TLAS;
    P.Case = Top ? "clone TLAS" : "clone BLAS";
    AS Clone =
        cloneInto(P, *Source, Source->Prebuild.ResultDataMaxSizeInBytes,
                  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_CLONE);
    P.expect(Clone.Info == Source->Info,
             "a clone answers differently from its source");
    P.Case = Top ? "compact TLAS" : "compact BLAS";
    AS Compact =
        cloneInto(P, *Source, Source->Info.Compacted,
                  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT);
    P.expect(Compact.Info.Compacted == Source->Info.Compacted,
             "compaction changed the compacted size");
    P.expect(Compact.Info.Current <= Source->Info.Compacted,
             "a compacted copy exceeds the compacted size");
    P.expect(Compact.Info.Serialized == Source->Info.Serialized &&
                 Compact.Info.Pointers == Source->Info.Pointers &&
                 Compact.Info.Visualization == Source->Info.Visualization,
             "compaction changed the serialized or visualized sizes");
    report(P.Case.c_str(), {&Clone, &Compact});
  }
  // Serialize and deserialize (B12) both levels.
  P.Case = "serialize BLAS";
  Bytes BLASData = serialize(P, BLAS);
  SerializedHeader BLASHeader = checkSerialized(P, BLAS, BLASData, {});
  P.Case = "serialize TLAS";
  Bytes TLASData = serialize(P, TLAS);
  SerializedHeader TLASHeader =
      checkSerialized(P, TLAS, TLASData, {BLAS.VA, BLAS.VA});
  std::printf("serialized headers: BLAS %llu bytes deserializes to %llu, TLAS "
              "%llu bytes deserializes to %llu with %llu pointers\n",
              static_cast<unsigned long long>(BLASHeader.SerializedSize),
              static_cast<unsigned long long>(BLASHeader.DeserializedSize),
              static_cast<unsigned long long>(TLASHeader.SerializedSize),
              static_cast<unsigned long long>(TLASHeader.DeserializedSize),
              static_cast<unsigned long long>(TLASHeader.Pointers));
  P.expect(std::memcmp(&BLASHeader.Identifier, &TLASHeader.Identifier,
                       sizeof(BLASHeader.Identifier)) == 0,
           "BLAS and TLAS carry different driver-matching identifiers");
  P.Case = "deserialize BLAS";
  AS BLASCopy = deserialize(P, BLASData, BLASHeader);
  P.expect(BLASCopy.Info == BLAS.Info,
           "a deserialized BLAS answers differently from its source");
  P.Case = "deserialize TLAS";
  AS TLASCopy = deserialize(P, TLASData, TLASHeader);
  P.expect(TLASCopy.Info == TLAS.Info,
           "a deserialized TLAS answers differently from its source");
  report("deserialized", {&BLASCopy, &TLASCopy});
  // Serializing a deserialized structure reproduces the stream.
  P.Case = "reserialize TLAS";
  Bytes Again = serialize(P, TLASCopy);
  P.expect(Again.size() == TLASData.size() &&
               std::memcmp(Again.data(), TLASData.data(), 56) == 0,
           "reserializing changed the header");
  // Driver matching (A4).
  P.Case = "driver matching";
  auto Own = matching(P, BLASHeader.Identifier);
  auto Other = BLASHeader.Identifier;
  Other.DriverOpaqueGUID.Data1 ^= 0x5a5a5a5a;
  auto Foreign = matching(P, Other);
  auto Version = BLASHeader.Identifier;
  Version.DriverOpaqueVersioningData[0] ^= 0xff;
  auto Versioned = matching(P, Version);
  std::printf("driver matching: own %d, other GUID %d, other version %d\n", Own,
              Foreign, Versioned);
  P.expect(Own == D3D12_DRIVER_MATCHING_IDENTIFIER_COMPATIBLE_WITH_DEVICE,
           "own identifier is not compatible");
  P.expect(Foreign == D3D12_DRIVER_MATCHING_IDENTIFIER_UNRECOGNIZED,
           "another driver's identifier is not unrecognized");
  P.expect(Versioned == D3D12_DRIVER_MATCHING_IDENTIFIER_INCOMPATIBLE_VERSION,
           "another version's identifier is not an incompatible version");
  // Visualization decode (B12).
  P.Case = "visualize BLAS";
  UINT64 Address = 0;
  Bytes Decoded = visualize(P, BLAS, Address);
  std::vector<Triangle> Want;
  for (UINT I = 0; I < 6; I += 3)
    Want.push_back({QuadTriangles[I][0], QuadTriangles[I][1], 0,
                    QuadTriangles[I + 1][0], QuadTriangles[I + 1][1], 0,
                    QuadTriangles[I + 2][0], QuadTriangles[I + 2][1], 0});
  checkBLASVisualization(P, Decoded, Address, Want);
  P.Case = "visualize indexed BLAS";
  auto Indexed =
      triangles(P, DXGI_FORMAT_R32G32B32_FLOAT, 12, 12, DXGI_FORMAT_R16_UINT);
  AS IndexedBLAS = P.build(bottom(&Indexed, 1), 0);
  Decoded = visualize(P, IndexedBLAS, Address);
  std::vector<Triangle> WantIndexed;
  for (UINT I = 0; I < 6; I += 3) {
    Triangle T;
    for (UINT V = 0; V < 3; ++V) {
      T[3 * V] = QuadVertices[QuadIndices[I + V]][0];
      T[3 * V + 1] = QuadVertices[QuadIndices[I + V]][1];
      T[3 * V + 2] = 0;
    }
    WantIndexed.push_back(T);
  }
  checkBLASVisualization(P, Decoded, Address, WantIndexed);
  P.Case = "visualize TLAS";
  Decoded = visualize(P, TLAS, Address);
  checkTLASVisualization(P, Decoded, Instances);
}

//===----------------------------------------------------------------------===//
// rt-as-views: views, root arguments and barriers (B13, B14).
//===----------------------------------------------------------------------===//

void exerciseViews(Probe &P) {
  P.Case = "view BLAS";
  auto Quad = triangles(P, DXGI_FORMAT_R32G32B32_FLOAT, 12, 12);
  AS BLAS = P.build(bottom(&Quad, 1), 0);
  auto Instance = instance(BLAS.VA, 1, 0);
  P.Case = "view TLAS";
  AS TLAS = P.build(top(P.upload(&Instance, sizeof(Instance)), 1), 1);
  P.Case = "AS SRV";
  D3D12_DESCRIPTOR_HEAP_DESC HeapDesc{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4,
      D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  ComPtr<ID3D12DescriptorHeap> Heap, Staging;
  if (!P.ok("CreateDescriptorHeap",
            P.Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&Heap))))
    return;
  // Copy sources must live in a CPU-only heap.
  HeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
  if (!P.ok("CreateDescriptorHeap",
            P.Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&Staging))))
    return;
  UINT Increment = P.Device->GetDescriptorHandleIncrementSize(
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  D3D12_SHADER_RESOURCE_VIEW_DESC View{};
  View.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
  View.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  View.RaytracingAccelerationStructure.Location = TLAS.VA;
  auto CPU = Heap->GetCPUDescriptorHandleForHeapStart();
  P.Device->CreateShaderResourceView(nullptr, &View, CPU);
  // A null location and a view copied to another slot.
  View.RaytracingAccelerationStructure.Location = 0;
  P.Device->CreateShaderResourceView(nullptr, &View, {CPU.ptr + Increment});
  auto StagingCPU = Staging->GetCPUDescriptorHandleForHeapStart();
  View.RaytracingAccelerationStructure.Location = TLAS.VA;
  P.Device->CreateShaderResourceView(nullptr, &View, StagingCPU);
  P.Device->CopyDescriptorsSimple(1, {CPU.ptr + 2 * Increment}, StagingCPU,
                                  D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  P.ok("Device health after AS views", P.Device->GetDeviceRemovedReason());
  // Root SRV and descriptor-table bindings of the structure.
  P.Case = "AS root arguments";
  D3D12_DESCRIPTOR_RANGE Range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1};
  D3D12_ROOT_PARAMETER Params[2] = {};
  Params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
  Params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  Params[1].DescriptorTable = {1, &Range};
  D3D12_ROOT_SIGNATURE_DESC RootDesc{2, Params};
  ComPtr<ID3DBlob> Blob, Error;
  ComPtr<ID3D12RootSignature> Root;
  if (!P.ok("Serialize root",
            D3D12SerializeRootSignature(&RootDesc, D3D_ROOT_SIGNATURE_VERSION_1,
                                        &Blob, &Error)) ||
      !P.ok("CreateRootSignature",
            P.Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                          Blob->GetBufferSize(),
                                          IID_PPV_ARGS(&Root))))
    return;
  for (bool Compute : {false, true}) {
    P.begin(Compute);
    ID3D12DescriptorHeap *Heaps[] = {Heap.Get()};
    P.Current->SetDescriptorHeaps(1, Heaps);
    P.Current->SetComputeRootSignature(Root.Get());
    P.Current->SetComputeRootShaderResourceView(0, TLAS.VA);
    P.Current->SetComputeRootDescriptorTable(
        1, Heap->GetGPUDescriptorHandleForHeapStart());
    if (!Compute) {
      P.Current->SetGraphicsRootSignature(Root.Get());
      P.Current->SetGraphicsRootShaderResourceView(0, TLAS.VA);
    }
    P.submit();
  }
  // Legacy UAV barriers on a structure and enhanced barriers between a
  // build and its readers (B14).
  P.Case = "AS barriers";
  ComPtr<ID3D12GraphicsCommandList7> List7;
  bool Enhanced = SUCCEEDED(P.List.As(&List7));
  D3D12_FEATURE_DATA_D3D12_OPTIONS12 Options12{};
  Enhanced =
      Enhanced &&
      SUCCEEDED(P.Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12,
                                              &Options12, sizeof(Options12))) &&
      Options12.EnhancedBarriersSupported;
  auto Scratch = P.scratch(BLAS.Prebuild.ScratchDataSizeInBytes);
  P.begin();
  P.uavBarrier(BLAS.Resource.Get());
  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC Desc{};
  Desc.DestAccelerationStructureData = BLAS.VA;
  Desc.Inputs = bottom(&Quad, 1);
  Desc.ScratchAccelerationStructureData = Scratch->GetGPUVirtualAddress();
  P.Current->BuildRaytracingAccelerationStructure(&Desc, 0, nullptr);
  P.uavBarrier(BLAS.Resource.Get());
  if (Enhanced) {
    D3D12_BUFFER_BARRIER Buffer{};
    Buffer.SyncBefore =
        D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE;
    Buffer.SyncAfter =
        D3D12_BARRIER_SYNC_COPY_RAYTRACING_ACCELERATION_STRUCTURE |
        D3D12_BARRIER_SYNC_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO;
    Buffer.AccessBefore =
        D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE;
    Buffer.AccessAfter =
        D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_READ;
    Buffer.pResource = BLAS.Resource.Get();
    Buffer.Size = UINT64_MAX;
    D3D12_GLOBAL_BARRIER Global{};
    Global.SyncBefore =
        D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE;
    Global.SyncAfter = D3D12_BARRIER_SYNC_ALL;
    Global.AccessBefore =
        D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE;
    Global.AccessAfter =
        D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_READ;
    D3D12_BARRIER_GROUP Groups[] = {{D3D12_BARRIER_TYPE_BUFFER, 1},
                                    {D3D12_BARRIER_TYPE_GLOBAL, 1}};
    Groups[0].pBufferBarriers = &Buffer;
    Groups[1].pGlobalBarriers = &Global;
    List7->Barrier(2, Groups);
  }
  P.submit();
  P.expect(P.emitOne(BLAS.VA) == BLAS.Info,
           "a rebuild behind barriers changed the structure");
  std::printf("AS views and barriers: enhanced barriers %s\n",
              Enhanced ? "exercised" : "unsupported");
}

//===----------------------------------------------------------------------===//
// rt-as-traverse: white-box traversal of the built bytes (owned only).
//===----------------------------------------------------------------------===//

using TraceRayFn = decltype(&FeMeWarpRTTraceRay);
using BlobInfoFn = decltype(&FeMeWarpRTGetBlobInfo);

struct WhiteBox {
  Probe &P;
  TraceRayFn Trace = nullptr;
  BlobInfoFn Info = nullptr;
  FeMeWarpRTResolver Resolver;

  static bool find(Probe &P, std::uint64_t Address, std::uint64_t &Extent) {
    for (const auto &[VA, Size] : P.Ranges)
      if (Address >= VA && Address - VA < Size) {
        Extent = VA + Size - Address;
        return true;
      }
    return false;
  }
  static std::int32_t resolve(void *Context, std::uint64_t Address,
                              const std::uint8_t **Data, std::uint64_t *Size) {
    if (!find(*static_cast<Probe *>(Context), Address, *Size))
      return 0;
    *Data = reinterpret_cast<const std::uint8_t *>(Address);
    return 1;
  }
  static std::int32_t read(void *Context, std::uint64_t Address, void *Out,
                           std::uint64_t Size) {
    std::uint64_t Extent = 0;
    if (!find(*static_cast<Probe *>(Context), Address, Extent) || Extent < Size)
      return 0;
    std::memcpy(Out, reinterpret_cast<const void *>(Address), Size);
    return 1;
  }

  explicit WhiteBox(Probe &P) : P(P) {
    HMODULE Module = GetModuleHandleW(L"feme_warp_runtime.dll");
    if (!Module)
      Module = GetModuleHandleW(L"feme_warp_compiler.dll");
    if (Module) {
      Trace = reinterpret_cast<TraceRayFn>(
          GetProcAddress(Module, "FeMeWarpRTTraceRay"));
      Info = reinterpret_cast<BlobInfoFn>(
          GetProcAddress(Module, "FeMeWarpRTGetBlobInfo"));
    }
    Resolver.Context = &P;
    Resolver.ResolveAccelerationStructure = resolve;
    Resolver.ReadMemory = read;
  }

  // Trace down +z from (X, Y, -1) through TLAS; FeMe GPU addresses are host
  // addresses.
  FeMeWarpRTHit trace(const AS &TLAS, float X, float Y, UINT Mask = 0xFF,
                      UINT Flags = 0) {
    FeMeWarpRTHit Hit{};
    std::uint64_t Extent = 0;
    if (!Trace || !find(P, TLAS.VA, Extent)) {
      P.fail("no white-box access to the structure");
      return Hit;
    }
    const float Ray[8] = {X, Y, -1, 0, 0, 0, 1, 100};
    P.ok("FeMeWarpRTTraceRay",
         Trace(reinterpret_cast<const std::uint8_t *>(TLAS.VA), Extent,
               &Resolver, Ray, Flags, Mask, &Hit));
    return Hit;
  }

  // Expect a hit of Status (1 triangle, 2 procedural) at T with InstanceId,
  // or a miss for Status 0. A procedural hit's T is chosen by its committer
  // (the bridge commits at the candidate T), so only triangle hits check T.
  void expectHit(const char *What, const FeMeWarpRTHit &Hit, UINT Status,
                 float T = 0, UINT InstanceId = 0, UINT Primitive = 0,
                 int InstanceIndex = -1) {
    bool Good = Hit.Status == Status;
    if (Good && Status)
      Good = (Status != 1 || std::fabs(Hit.T - T) < 1e-3f) &&
             Hit.InstanceId == InstanceId && Hit.PrimitiveIndex == Primitive &&
             (InstanceIndex < 0 || Hit.InstanceIndex == UINT(InstanceIndex));
    if (!Good)
      P.fail("%s: status %u T %g instance %u (index %u) primitive %u", What,
             Hit.Status, Hit.T, Hit.InstanceId, Hit.InstanceIndex,
             Hit.PrimitiveIndex);
  }
};

void exerciseTraversal(Probe &P) {
  WhiteBox W(P);
  if (!W.Trace || !W.Info) {
    P.Case = "white box";
    P.fail("the owned runtime does not export the ray tracing bridge");
    return;
  }
  // Every vertex and index format, a padded stride and a transform (B2-B5).
  for (const auto &S : buildFormatScenes(P)) {
    P.Case = std::string("traverse ") + S.Name;
    float X = std::strcmp(S.Name, "transform") == 0 ? 10.0f : 0.0f;
    W.expectHit("lower triangle", W.trace(S.TLAS, X + 0.25f, 0.25f), 1, 1, 1,
                0);
    W.expectHit("upper triangle", W.trace(S.TLAS, X + 0.75f, 0.75f), 1, 1, 1,
                1);
    W.expectHit("outside", W.trace(S.TLAS, X + 1.5f, 0.5f), 0);
    FeMeWarpRTBlobInfo Info{};
    std::uint64_t Extent = 0;
    WhiteBox::find(P, S.BLAS.VA, Extent);
    P.ok("blob info", W.Info(reinterpret_cast<const std::uint8_t *>(S.BLAS.VA),
                             Extent, &Info));
    P.expect(Info.UsedSize == S.BLAS.Info.Current && Info.TriangleCount == 2,
             "the blob disagrees with its postbuild answers");
  }
  // Instance arrays and arrays of pointers (B6, B7), masks and AABBs.
  for (auto Layout :
       {D3D12_ELEMENTS_LAYOUT_ARRAY, D3D12_ELEMENTS_LAYOUT_ARRAY_OF_POINTERS}) {
    bool Pointers = Layout == D3D12_ELEMENTS_LAYOUT_ARRAY_OF_POINTERS;
    auto S = buildInstanceScene(
        P, Layout, Pointers ? "instance pointers" : "instance array");
    P.Case =
        Pointers ? "traverse instance pointers" : "traverse instance array";
    W.expectHit("instance 7", W.trace(S.TLAS, 0.25f, 0.25f), 1, 1, 7, 0,
                Pointers ? 2 : 0);
    W.expectHit("instance 9", W.trace(S.TLAS, 5.75f, 0.75f), 1, 1, 9, 1,
                Pointers ? 1 : 1);
    W.expectHit("masked instance 9", W.trace(S.TLAS, 5.75f, 0.75f, 1), 0);
    W.expectHit("AABB 1", W.trace(S.TLAS, 4.5f, 0.5f), 2, 1, 11, 1,
                Pointers ? 0 : 2);
  }
  // A NaN instance transform makes the instance inactive.
  P.Case = "traverse NaN instance";
  auto Quad = triangles(P, DXGI_FORMAT_R32G32B32_FLOAT, 12, 12);
  AS BLAS = P.build(bottom(&Quad, 1), 0);
  D3D12_RAYTRACING_INSTANCE_DESC Instances[] = {instance(BLAS.VA, 3, 0),
                                                instance(BLAS.VA, 4, 2)};
  Instances[0].Transform[0][0] = std::numeric_limits<float>::quiet_NaN();
  AS TLAS = P.build(top(P.upload(Instances, sizeof(Instances)), 2), 2);
  W.expectHit("NaN instance", W.trace(TLAS, 0.25f, 0.25f), 0);
  W.expectHit("finite instance", W.trace(TLAS, 2.25f, 0.25f), 1, 1, 4, 0);
  // Updates move the geometry and instances (B8).
  auto U = buildUpdateScene(P);
  auto Wrap = [&](const AS &BLAS, float X) {
    auto Instance = instance(BLAS.VA, 1, X);
    return P.build(top(P.upload(&Instance, sizeof(Instance)), 1), 1);
  };
  P.Case = "traverse updates";
  W.expectHit("updated in place", W.trace(Wrap(U.InPlace, 0), 0.25f, 0.25f), 1,
              3, 1, 0);
  W.expectHit("update destination", W.trace(Wrap(U.Moved, 0), 0.25f, 0.25f), 1,
              3, 1, 0);
  W.expectHit("update source", W.trace(Wrap(U.Source, 0), 0.25f, 0.25f), 1, 1,
              1, 0);
  W.expectHit("TLAS updated in place", W.trace(U.TLASInPlace, 3.25f, 0.25f), 1,
              1, 6, 0);
  W.expectHit("TLAS update destination", W.trace(U.TLASMoved, 3.25f, 0.25f), 1,
              1, 6, 0);
  W.expectHit("TLAS update source", W.trace(U.TLASSource, 0.25f, 0.25f), 1, 1,
              5, 0);
  // Copies (B10 to B12): compacted, deserialized and retargeted structures
  // trace like their sources.
  P.Case = "traverse copies";
  AS Compact =
      cloneInto(P, TLAS, TLAS.Info.Compacted,
                D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT);
  W.expectHit("compacted", W.trace(Compact, 2.25f, 0.25f), 1, 1, 4, 0);
  Bytes Data = serialize(P, TLAS);
  SerializedHeader Header = checkSerialized(P, TLAS, Data, {BLAS.VA, BLAS.VA});
  AS Copy = deserialize(P, Data, Header);
  W.expectHit("deserialized", W.trace(Copy, 2.25f, 0.25f), 1, 1, 4, 0);
  // Retarget the second instance to the lifted quad through the pointer
  // list.
  if (Data.size() >= SerializedHeaderSize + 16) {
    std::memcpy(Data.data() + SerializedHeaderSize, &U.Moved.VA, 8);
    std::memcpy(Data.data() + SerializedHeaderSize + 8, &U.Moved.VA, 8);
    AS Retargeted = deserialize(P, Data, Header);
    W.expectHit("retargeted", W.trace(Retargeted, 2.25f, 0.25f), 1, 3, 4, 0);
  }
}

using Exercise = void (*)(Probe &);
struct ModeEntry {
  const wchar_t *Name;
  Exercise Run;
  bool OwnedOnly;
};
const ModeEntry Modes[] = {
    {L"rt-as-build", exerciseBuilds, false},
    {L"rt-as-update", [](Probe &P) { buildUpdateScene(P); }, false},
    {L"rt-as-copy", exerciseCopies, false},
    {L"rt-as-views", exerciseViews, false},
    {L"rt-as-traverse", exerciseTraversal, true},
};
} // namespace

bool isGraphicsRaytracingASMode(const wchar_t *Mode) {
  for (const auto &M : Modes)
    if (std::wcscmp(Mode, M.Name) == 0)
      return true;
  return false;
}

HRESULT exerciseGraphicsRaytracingAS(ID3D12Device *Device,
                                     ID3D12CommandQueue *Queue,
                                     const wchar_t *Mode,
                                     const wchar_t * /*Prefix*/) {
  Probe P;
  HRESULT Result = P.init(Device, Queue);
  if (FAILED(Result))
    return Result;
  for (const auto &M : Modes)
    if (std::wcscmp(Mode, M.Name) == 0) {
      if (M.OwnedOnly && !P.Owned)
        return check("Owned-only mode on stock WARP", E_INVALIDARG);
      M.Run(P);
    }
  return check("Ray tracing acceleration structures", P.Result);
}
