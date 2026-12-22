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
// rt-corpus (row H2) renders RayTracingCorpus.hlsl's scene through a
// pipeline, compute and pixel inline queries, and compacted, deserialized
// and refit acceleration structures, and compares every image with a hash
// captured from stock WARP.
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
#include <tuple>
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
  std::wstring Prefix;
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

  // Offset places the structure that many bytes into its buffer.
  AS allocateAS(UINT64 Size, UINT64 Offset = 0) {
    AS Out;
    Out.Size = alignUp(std::max<UINT64>(Size, ASAlignment), ASAlignment);
    Out.Resource =
        buffer(D3D12_HEAP_TYPE_DEFAULT, Out.Size + Offset,
               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
               D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
    if (Out.Resource)
      Out.VA = Out.Resource->GetGPUVirtualAddress() + Offset;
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
           UINT64 Instances, bool Compute = false, bool Relations = true,
           UINT64 Offset = 0) {
    AS Out;
    auto Prebuild = prebuild(In);
    if (!Prebuild.ResultDataMaxSizeInBytes) {
      fail("prebuild reports no result size");
      return Out;
    }
    Out = allocateAS(Prebuild.ResultDataMaxSizeInBytes, Offset);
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

// Traces one ray down +z from (X, Y, -1) through a TLAS.
struct Tracer {
  Probe &P;
  explicit Tracer(Probe &P) : P(P) {}
  virtual ~Tracer() = default;
  virtual FeMeWarpRTHit trace(const AS &TLAS, float X, float Y,
                              UINT Mask = 0xFF, UINT Flags = 0) = 0;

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

struct WhiteBox final : Tracer {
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

  explicit WhiteBox(Probe &P) : Tracer(P) {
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
                      UINT Flags = 0) override {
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
};

// Trace every B-row scene with W; Box, when set, also checks the built
// bytes white-box.
void traverseScenes(Probe &P, Tracer &W, WhiteBox *Box) {
  // Every vertex and index format, a padded stride and a transform (B2-B5).
  for (const auto &S : buildFormatScenes(P)) {
    P.Case = std::string("traverse ") + S.Name;
    float X = std::strcmp(S.Name, "transform") == 0 ? 10.0f : 0.0f;
    W.expectHit("lower triangle", W.trace(S.TLAS, X + 0.25f, 0.25f), 1, 1, 1,
                0);
    W.expectHit("upper triangle", W.trace(S.TLAS, X + 0.75f, 0.75f), 1, 1, 1,
                1);
    W.expectHit("outside", W.trace(S.TLAS, X + 1.5f, 0.5f), 0);
    if (!Box)
      continue;
    FeMeWarpRTBlobInfo Info{};
    std::uint64_t Extent = 0;
    WhiteBox::find(P, S.BLAS.VA, Extent);
    P.ok("blob info",
         Box->Info(reinterpret_cast<const std::uint8_t *>(S.BLAS.VA), Extent,
                   &Info));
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
  // Stock bug: a BLAS updated into another structure traces as empty (the
  // TLAS case works), so stock is only held to the in-place results.
  if (P.Owned)
    W.expectHit("update destination", W.trace(Wrap(U.Moved, 0), 0.25f, 0.25f),
                1, 3, 1, 0);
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
    std::memcpy(Data.data() + SerializedHeaderSize, &U.InPlace.VA, 8);
    std::memcpy(Data.data() + SerializedHeaderSize + 8, &U.InPlace.VA, 8);
    AS Retargeted = deserialize(P, Data, Header);
    W.expectHit("retargeted", W.trace(Retargeted, 2.25f, 0.25f), 1, 3, 4, 0);
  }
}

void exerciseTraversal(Probe &P) {
  WhiteBox W(P);
  if (!W.Trace || !W.Info) {
    P.Case = "white box";
    P.fail("the owned runtime does not export the ray tracing bridge");
    return;
  }
  traverseScenes(P, W, &W);
}

//===----------------------------------------------------------------------===//
// rt-query-*: inline ray queries (F rows) through RayTracingQuery.hlsl.
//===----------------------------------------------------------------------===//

// RAY_FLAG and CANDIDATE/COMMITTED values from the HLSL ray tracing spec.
enum : UINT {
  ForceNonOpaque = 0x2,
  AcceptFirstHit = 0x4,
  CullBackFacing = 0x10,
  CullFrontFacing = 0x20,
  CullOpaque = 0x40,
  CullNonOpaque = 0x80,
  SkipTriangles = 0x100,
  SkipProcedural = 0x200,
  CandidateTriangle = 0,
  CandidateProcedural = 1,
};

// RayTracingQuery.hlsl's record, in uints.
enum QueryField : UINT {
  QStatus = 0,
  QT = 1,
  QInstanceId = 2,
  QInstanceIndex = 3,
  QPrimitive = 4,
  QGeometry = 5,
  QBary = 6,
  QFrontFace = 8,
  QContribution = 9,
  QCandidates = 10,
  QCandType = 11,
  QCandT = 12,
  QCandInstanceId = 13,
  QCandPrimitive = 14,
  QCandGeometry = 15,
  QCandInstanceIndex = 16,
  QCandFrontFace = 17,
  QCandNonOpaque = 18,
  QCandContribution = 19,
  QObjOrigin = 20,
  QObjDir = 23,
  QObjectToWorld = 26,
  QWorldToObject = 38,
  QCandObjOrigin = 50,
  QCandObjDir = 53,
  QCandObjectToWorld = 56,
  QCandWorldToObject = 68,
  QRayFlags = 80,
  QWorldOrigin = 81,
  QWorldDir = 84,
  QTMin = 87,
  QCandBary = 88,
  QueryRecordWords = 96,
};

// Runs one 1x1x1 TraceCS/TraceCullCS dispatch per ray. Root signature:
// root SRV t0, eight root constants b0, root UAV u0 and a table holding the
// AS SRV t1.
struct QueryTracer final : Tracer {
  enum Binding { Root, Table, Alternate };
  // Row F7: the stage that runs the trace.
  enum Stage { CSStage, VSStage, PSStage, MSStage, ASStage, StageCount };
  ComPtr<ID3D12RootSignature> Signature;
  ComPtr<ID3D12PipelineState> Pipelines[2];
  ComPtr<ID3D12PipelineState> GraphicsPipelines[StageCount];
  ComPtr<ID3D12DescriptorHeap> Heap;
  ComPtr<ID3D12Resource> Output, Zero;
  std::deque<std::vector<unsigned char>> Blobs;
  std::vector<std::uint32_t> Record;
  bool Ready = false;
  Binding Bind = Root;
  // Per-trace knobs.
  UINT Entry = 0, Mode = 0, Count = 0;
  Stage In = CSStage;
  float TMin = 0, TMax = 100;
  bool NullTable = false;
  static constexpr UINT ModeTable = 1, ModeAbort = 2, ModeSkipCommit = 4;

  bool shader(const wchar_t *Name, D3D12_SHADER_BYTECODE &Out) {
    std::wstring Path = P.Prefix + L"-" + Name + L".dxil";
    FILE *Input = nullptr;
    if (_wfopen_s(&Input, Path.c_str(), L"rb") || !Input) {
      P.fail("open %ls failed", Path.c_str());
      return false;
    }
    std::vector<unsigned char> Bytes;
    unsigned char Chunk[4096];
    size_t Read;
    while ((Read = std::fread(Chunk, 1, sizeof(Chunk), Input)) != 0)
      Bytes.insert(Bytes.end(), Chunk, Chunk + Read);
    std::fclose(Input);
    Blobs.push_back(std::move(Bytes));
    Out = {Blobs.back().data(), Blobs.back().size()};
    return !Blobs.back().empty();
  }

  explicit QueryTracer(Probe &P, Binding Bind = Root) : Tracer(P), Bind(Bind) {
    P.Case = "ray query setup";
    D3D12_DESCRIPTOR_RANGE Range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1, 0, 0};
    D3D12_ROOT_PARAMETER Params[4]{};
    Params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    Params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    Params[1].Constants.Num32BitValues = 8;
    Params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    Params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    Params[3].DescriptorTable.NumDescriptorRanges = 1;
    Params[3].DescriptorTable.pDescriptorRanges = &Range;
    D3D12_ROOT_SIGNATURE_DESC Desc{4, Params};
    ComPtr<ID3DBlob> Blob, Error;
    if (!P.ok("D3D12SerializeRootSignature",
              D3D12SerializeRootSignature(&Desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                          &Blob, &Error)) ||
        !P.ok("CreateRootSignature",
              P.Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                            Blob->GetBufferSize(),
                                            IID_PPV_ARGS(&Signature))))
      return;
    const wchar_t *Entries[] = {L"TraceCS", L"TraceCullCS"};
    for (UINT I = 0; I < 2; ++I) {
      D3D12_COMPUTE_PIPELINE_STATE_DESC Pipeline{Signature.Get()};
      if (!shader(Entries[I], Pipeline.CS) ||
          !P.ok("CreateComputePipelineState",
                P.Device->CreateComputePipelineState(
                    &Pipeline, IID_PPV_ARGS(&Pipelines[I]))))
        return;
    }
    D3D12_DESCRIPTOR_HEAP_DESC HeapDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    if (!P.ok("CreateDescriptorHeap",
              P.Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&Heap))))
      return;
    Output = P.buffer(D3D12_HEAP_TYPE_DEFAULT, QueryRecordWords * 4,
                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    std::vector<std::uint32_t> Zeros(QueryRecordWords);
    Zero =
        P.buffer(D3D12_HEAP_TYPE_UPLOAD, QueryRecordWords * 4,
                 D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
    void *Mapped = nullptr;
    if (!Output || !Zero || !P.ok("Map zeros", Zero->Map(0, nullptr, &Mapped)))
      return;
    std::memset(Mapped, 0, QueryRecordWords * 4);
    Zero->Unmap(0, nullptr);
    Ready = true;
  }

  // Build the graphics-stage pipelines (TraceVS, FullVS + TracePS, TraceMS,
  // TraceAS + EmptyMS). Nothing reaches a render target: the shaders only
  // write the record.
  bool graphics() {
    if (GraphicsPipelines[VSStage])
      return true;
    P.Case = "ray query graphics setup";
    D3D12_RASTERIZER_DESC Raster{};
    Raster.FillMode = D3D12_FILL_MODE_SOLID;
    Raster.CullMode = D3D12_CULL_MODE_NONE;
    Raster.DepthClipEnable = TRUE;
    DXGI_SAMPLE_DESC Sample{1, 0};
    for (Stage S : {VSStage, PSStage}) {
      D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc{};
      Desc.pRootSignature = Signature.Get();
      if (!shader(S == VSStage ? L"TraceVS" : L"FullVS", Desc.VS) ||
          (S == PSStage && !shader(L"TracePS", Desc.PS)))
        return false;
      Desc.SampleMask = UINT_MAX;
      Desc.RasterizerState = Raster;
      Desc.PrimitiveTopologyType = S == VSStage
                                       ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT
                                       : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
      Desc.SampleDesc = Sample;
      if (!P.ok("CreateGraphicsPipelineState",
                P.Device->CreateGraphicsPipelineState(
                    &Desc, IID_PPV_ARGS(&GraphicsPipelines[S]))))
        return false;
    }
    ComPtr<ID3D12Device2> Device2;
    if (!P.ok("ID3D12Device2", P.Device.As(&Device2)))
      return false;
    for (Stage S : {MSStage, ASStage}) {
      struct alignas(void *) RootSub {
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type =
            D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE;
        ID3D12RootSignature *Value;
      };
      struct alignas(void *) ShaderSub {
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type;
        D3D12_SHADER_BYTECODE Value;
      };
      struct alignas(void *) RasterSub {
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type =
            D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER;
        D3D12_RASTERIZER_DESC Value;
      };
      struct alignas(void *) DepthSub {
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type =
            D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL;
        D3D12_DEPTH_STENCIL_DESC Value{};
      };
      struct Stream {
        RootSub Root;
        ShaderSub AS;
        ShaderSub MS;
        RasterSub Raster;
        DepthSub Depth;
      } Desc{};
      Desc.Root.Value = Signature.Get();
      Desc.AS.Type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS;
      Desc.MS.Type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS;
      Desc.Raster.Value = Raster;
      if (S == ASStage ? !shader(L"TraceAS", Desc.AS.Value) ||
                             !shader(L"EmptyMS", Desc.MS.Value)
                       : !shader(L"TraceMS", Desc.MS.Value))
        return false;
      D3D12_PIPELINE_STATE_STREAM_DESC StreamDesc{sizeof(Desc), &Desc};
      if (!P.ok("CreatePipelineState (mesh)",
                Device2->CreatePipelineState(
                    &StreamDesc, IID_PPV_ARGS(&GraphicsPipelines[S]))))
        return false;
    }
    return true;
  }

  // Trace and return the raw record.
  const std::vector<std::uint32_t> &run(UINT64 Scene, float X, float Y,
                                        UINT Mask, UINT Flags) {
    Record.assign(QueryRecordWords, 0);
    if (!Ready)
      return Record;
    bool UseTable = Bind == Table || (Bind == Alternate && (Count & 1));
    bool Compute = Bind == Alternate && (Count & 2) && In == CSStage;
    ++Count;
    D3D12_SHADER_RESOURCE_VIEW_DESC View{};
    View.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
    View.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    View.RaytracingAccelerationStructure.Location = NullTable ? 0 : Scene;
    P.Device->CreateShaderResourceView(
        nullptr, &View, Heap->GetCPUDescriptorHandleForHeapStart());
    UINT Bits = Mode | (UseTable ? ModeTable : 0);
    std::uint32_t Constants[8] = {};
    std::memcpy(&Constants[0], &X, 4);
    std::memcpy(&Constants[1], &Y, 4);
    Constants[2] = Mask;
    Constants[3] = Flags;
    Constants[4] = Bits;
    std::memcpy(&Constants[5], &TMin, 4);
    std::memcpy(&Constants[6], &TMax, 4);
    P.begin(Compute);
    auto *L = P.Current;
    P.transition(Output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                 D3D12_RESOURCE_STATE_COPY_DEST);
    L->CopyBufferRegion(Output.Get(), 0, Zero.Get(), 0, QueryRecordWords * 4);
    P.transition(Output.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap *Heaps[] = {Heap.Get()};
    L->SetDescriptorHeaps(1, Heaps);
    if (In != CSStage) {
      L->SetGraphicsRootSignature(Signature.Get());
      L->SetPipelineState(GraphicsPipelines[In].Get());
      L->SetGraphicsRootShaderResourceView(0, Scene);
      L->SetGraphicsRoot32BitConstants(1, 8, Constants, 0);
      L->SetGraphicsRootUnorderedAccessView(2, Output->GetGPUVirtualAddress());
      L->SetGraphicsRootDescriptorTable(
          3, Heap->GetGPUDescriptorHandleForHeapStart());
      D3D12_VIEWPORT Viewport{0, 0, 1, 1, 0, 1};
      D3D12_RECT Scissor{0, 0, 1, 1};
      L->RSSetViewports(1, &Viewport);
      L->RSSetScissorRects(1, &Scissor);
      if (In == VSStage || In == PSStage) {
        L->IASetPrimitiveTopology(In == VSStage
                                      ? D3D_PRIMITIVE_TOPOLOGY_POINTLIST
                                      : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        L->DrawInstanced(In == VSStage ? 1 : 3, 1, 0, 0);
      } else {
        ComPtr<ID3D12GraphicsCommandList6> List6;
        if (P.ok("ID3D12GraphicsCommandList6",
                 L->QueryInterface(IID_PPV_ARGS(&List6))))
          List6->DispatchMesh(1, 1, 1);
      }
    } else {
      L->SetComputeRootSignature(Signature.Get());
      L->SetPipelineState(Pipelines[Entry].Get());
      L->SetComputeRootShaderResourceView(0, Scene);
      L->SetComputeRoot32BitConstants(1, 8, Constants, 0);
      L->SetComputeRootUnorderedAccessView(2, Output->GetGPUVirtualAddress());
      L->SetComputeRootDescriptorTable(
          3, Heap->GetGPUDescriptorHandleForHeapStart());
      L->Dispatch(1, 1, 1);
    }
    if (!P.submit())
      return Record;
    Bytes Data = P.readUAV(Output.Get(), QueryRecordWords * 4);
    std::memcpy(Record.data(), Data.data(), QueryRecordWords * 4);
    return Record;
  }

  FeMeWarpRTHit trace(const AS &TLAS, float X, float Y, UINT Mask = 0xFF,
                      UINT Flags = 0) override {
    const auto &R = run(TLAS.VA, X, Y, Mask, Flags);
    FeMeWarpRTHit Hit{};
    Hit.Status = R[QStatus];
    std::memcpy(&Hit.T, &R[QT], 4);
    std::memcpy(Hit.Barycentrics, &R[QBary], 8);
    Hit.FrontFace = R[QFrontFace];
    Hit.InstanceIndex = R[QInstanceIndex];
    Hit.InstanceId = R[QInstanceId];
    Hit.GeometryIndex = R[QGeometry];
    Hit.PrimitiveIndex = R[QPrimitive];
    return Hit;
  }
};

float wordFloat(std::uint32_t Word) {
  float F;
  std::memcpy(&F, &Word, 4);
  return F;
}

// Check Count floats of R from Index against Want.
void expectFloats(Probe &P, const char *What,
                  const std::vector<std::uint32_t> &R, UINT Index,
                  std::initializer_list<float> Want) {
  UINT I = Index;
  for (float W : Want) {
    float Got = wordFloat(R[I]);
    if (!(std::fabs(Got - W) < 1e-4f)) {
      P.fail("%s[%u]: got %g, want %g", What, I - Index, Got, W);
      return;
    }
    ++I;
  }
}

void expectWord(Probe &P, const char *What, const std::vector<std::uint32_t> &R,
                UINT Index, UINT Want) {
  if (R[Index] != Want)
    P.fail("%s: got %u (0x%x), want %u (0x%x)", What, R[Index], R[Index], Want,
           Want);
}

void exerciseQueryTraversal(Probe &P) {
  QueryTracer Q(P, QueryTracer::Alternate);
  if (Q.Ready)
    traverseScenes(P, Q, nullptr);
}

// Every RayQuery getter against an analytic scene: a BLAS of two quads
// (geometry 0 at z = 2, geometry 1 at z = 0) under an instance scaled by 2
// in x and moved to x = 10 (ID 9, index 1, contribution 3), next to the AABB
// BLAS (ID 11, index 0, contribution 5).
void exerciseQueryFields(Probe &P) {
  QueryTracer Q(P);
  if (!Q.Ready)
    return;
  P.Case = "query scene";
  D3D12_RAYTRACING_GEOMETRY_DESC Quads[] = {liftedQuad(P, 2), liftedQuad(P, 0)};
  AS QuadBLAS = P.build(bottom(Quads, 2), 0);
  auto Box = aabbs(P, 3, 32);
  AS BoxBLAS = P.build(bottom(&Box, 1), 0);
  D3D12_RAYTRACING_INSTANCE_DESC Instances[] = {instance(BoxBLAS.VA, 11, 0),
                                                instance(QuadBLAS.VA, 9, 10)};
  Instances[0].InstanceContributionToHitGroupIndex = 5;
  Instances[1].Transform[0][0] = 2;
  Instances[1].InstanceContributionToHitGroupIndex = 3;
  AS TLAS = P.build(top(P.upload(Instances, sizeof(Instances)), 2), 2);
  const float ObjectToWorld[12] = {2, 0, 0, 10, 0, 1, 0, 0, 0, 0, 1, 0};
  const float WorldToObject[12] = {0.5f, 0, 0, -5, 0, 1, 0, 0, 0, 0, 1, 0};
  const float Identity[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
  auto Matrix = [&](const char *What, const std::vector<std::uint32_t> &R,
                    UINT Index, const float *M) {
    expectFloats(P, What, R, Index,
                 {M[0], M[1], M[2], M[3], M[4], M[5], M[6], M[7], M[8], M[9],
                  M[10], M[11]});
  };
  // World (6.5, 0.75) is object (0.75, 0.75): the upper triangle of the
  // z = 0 quad, (1,0) (1,1) (0,1), at barycentrics (x + y - 1, 1 - x). Its
  // vertices wind counterclockwise looking down the ray, so it is back
  // facing.
  auto Committed = [&](const std::vector<std::uint32_t> &R) {
    expectWord(P, "committed status", R, QStatus, 1);
    expectFloats(P, "committed T", R, QT, {1});
    expectWord(P, "committed instance ID", R, QInstanceId, 9);
    expectWord(P, "committed instance index", R, QInstanceIndex, 1);
    expectWord(P, "committed primitive", R, QPrimitive, 1);
    expectWord(P, "committed geometry", R, QGeometry, 1);
    expectFloats(P, "committed barycentrics", R, QBary, {0.5f, 0.25f});
    expectWord(P, "committed front face", R, QFrontFace, 0);
    expectWord(P, "committed contribution", R, QContribution, 3);
    expectFloats(P, "committed object origin", R, QObjOrigin,
                 {0.75f, 0.75f, -1});
    expectFloats(P, "committed object direction", R, QObjDir, {0, 0, 1});
    Matrix("committed object to world", R, QObjectToWorld, ObjectToWorld);
    Matrix("committed world to object", R, QWorldToObject, WorldToObject);
  };
  auto Ray = [&](const std::vector<std::uint32_t> &R, float X, float Y,
                 UINT Flags) {
    expectWord(P, "ray flags", R, QRayFlags, Flags);
    expectFloats(P, "world origin", R, QWorldOrigin, {X, Y, -1});
    expectFloats(P, "world direction", R, QWorldDir, {0, 0, 1});
    expectFloats(P, "TMin", R, QTMin, {Q.TMin});
  };

  P.Case = "query opaque triangle";
  auto R = Q.run(TLAS.VA, 11.5f, 0.75f, 0xFF, 0);
  Committed(R);
  Ray(R, 11.5f, 0.75f, 0);
  expectWord(P, "candidates", R, QCandidates, 0);

  P.Case = "query table binding";
  Q.Bind = QueryTracer::Table;
  R = Q.run(TLAS.VA, 11.5f, 0.75f, 0xFF, 0);
  Committed(R);
  Q.Bind = QueryTracer::Root;

  // Row F7: graphics stages trace like compute, record word for word.
  if (Q.graphics()) {
    const std::pair<QueryTracer::Stage, const char *> Stages[] = {
        {QueryTracer::VSStage, "vertex"},
        {QueryTracer::PSStage, "pixel"},
        {QueryTracer::MSStage, "mesh"},
        {QueryTracer::ASStage, "amplification"}};
    for (UINT Flags : {0u, UINT(ForceNonOpaque)}) {
      auto Want = Q.run(TLAS.VA, 11.5f, 0.75f, 0xFF, Flags);
      for (const auto &[Stage, Name] : Stages) {
        P.Case = std::string("query ") + Name + " stage" +
                 (Flags ? " non-opaque" : "");
        Q.In = Stage;
        R = Q.run(TLAS.VA, 11.5f, 0.75f, 0xFF, Flags);
        Q.In = QueryTracer::CSStage;
        Committed(R);
        Ray(R, 11.5f, 0.75f, Flags);
        // Candidate order is unspecified (see below), so only a
        // record with at most one candidate compares word for word.
        if (Want[QCandidates] <= 1 && R[QCandidates] == Want[QCandidates])
          for (UINT I = 0; I < QueryRecordWords; ++I)
            if (R[I] != Want[I]) {
              P.fail("word %u: got 0x%x, compute 0x%x", I, R[I], Want[I]);
              break;
            }
      }
    }
  }

  // FORCE_NON_OPAQUE: both quads may become candidates. Candidate order is
  // unspecified: stock proposes both, FeMe proposes the nearer first and
  // then drops the farther one behind the committed T. The last candidate's
  // shared fields are checked, and its geometry must match its T.
  P.Case = "query non-opaque triangle";
  R = Q.run(TLAS.VA, 11.5f, 0.75f, 0xFF, ForceNonOpaque);
  Committed(R);
  Ray(R, 11.5f, 0.75f, ForceNonOpaque);
  if (R[QCandidates] != 1 && R[QCandidates] != 2)
    P.fail("candidates %u, expected 1 or 2", R[QCandidates]);
  expectWord(P, "candidate type", R, QCandType, CandidateTriangle);
  expectWord(P, "candidate instance ID", R, QCandInstanceId, 9);
  expectWord(P, "candidate instance index", R, QCandInstanceIndex, 1);
  expectWord(P, "candidate primitive", R, QCandPrimitive, 1);
  expectWord(P, "candidate contribution", R, QCandContribution, 3);
  expectWord(P, "candidate front face", R, QCandFrontFace, 0);
  expectFloats(P, "candidate barycentrics", R, QCandBary, {0.5f, 0.25f});
  expectFloats(P, "candidate object origin", R, QCandObjOrigin,
               {0.75f, 0.75f, -1});
  expectFloats(P, "candidate object direction", R, QCandObjDir, {0, 0, 1});
  Matrix("candidate object to world", R, QCandObjectToWorld, ObjectToWorld);
  Matrix("candidate world to object", R, QCandWorldToObject, WorldToObject);
  float CandT = wordFloat(R[QCandT]);
  UINT CandGeometry = R[QCandGeometry];
  if (!((CandGeometry == 1 && std::fabs(CandT - 1) < 1e-4f) ||
        (CandGeometry == 0 && std::fabs(CandT - 3) < 1e-4f)))
    P.fail("candidate geometry %u at T %g", CandGeometry, CandT);

  P.Case = "query uncommitted candidates";
  Q.Mode = QueryTracer::ModeSkipCommit;
  R = Q.run(TLAS.VA, 11.5f, 0.75f, 0xFF, ForceNonOpaque);
  expectWord(P, "status", R, QStatus, 0);
  expectWord(P, "candidates", R, QCandidates, 2);

  P.Case = "query abort";
  Q.Mode = QueryTracer::ModeAbort;
  R = Q.run(TLAS.VA, 11.5f, 0.75f, 0xFF, ForceNonOpaque);
  expectWord(P, "status", R, QStatus, 0);
  expectWord(P, "candidates", R, QCandidates, 1);
  Q.Mode = 0;

  P.Case = "query procedural";
  R = Q.run(TLAS.VA, 4.5f, 0.5f, 0xFF, 0);
  expectWord(P, "candidates", R, QCandidates, 1);
  expectWord(P, "candidate type", R, QCandType, CandidateProcedural);
  expectWord(P, "candidate non-opaque", R, QCandNonOpaque, 1);
  expectWord(P, "candidate instance ID", R, QCandInstanceId, 11);
  expectWord(P, "candidate instance index", R, QCandInstanceIndex, 0);
  expectWord(P, "candidate primitive", R, QCandPrimitive, 1);
  expectWord(P, "candidate geometry", R, QCandGeometry, 0);
  expectWord(P, "candidate contribution", R, QCandContribution, 5);
  expectFloats(P, "candidate object origin", R, QCandObjOrigin,
               {4.5f, 0.5f, -1});
  Matrix("candidate object to world", R, QCandObjectToWorld, Identity);
  expectWord(P, "status", R, QStatus, 2);
  expectFloats(P, "committed T", R, QT, {1});
  expectWord(P, "committed instance ID", R, QInstanceId, 11);
  expectWord(P, "committed primitive", R, QPrimitive, 1);
  expectWord(P, "committed contribution", R, QContribution, 5);
  Matrix("committed world to object", R, QWorldToObject, Identity);

  P.Case = "query forced-opaque procedural";
  R = Q.run(TLAS.VA, 4.5f, 0.5f, 0xFF, 0x1);
  expectWord(P, "candidate non-opaque", R, QCandNonOpaque, 0);

  // Dynamic flags, masks and the ray interval.
  struct Case {
    const char *Name;
    float X;
    UINT Mask, Flags, Status;
    float TMin = 0, TMax = 100;
  };
  const Case Cases[] = {
      {"cull back facing", 11.5f, 0xFF, CullBackFacing, 0},
      {"cull front facing", 11.5f, 0xFF, CullFrontFacing, 1},
      {"cull opaque", 11.5f, 0xFF, CullOpaque, 0},
      {"cull non-opaque", 11.5f, 0xFF, CullNonOpaque, 1},
      {"skip triangles", 11.5f, 0xFF, SkipTriangles, 0},
      {"skip procedural", 4.5f, 0xFF, SkipProcedural, 0},
      {"accept first hit", 11.5f, 0xFF, AcceptFirstHit, 1},
      {"mask miss", 11.5f, 0x0, 0, 0},
      {"TMin past the hit", 11.5f, 0xFF, 0, 1, 1.5f},
      {"TMax before the hit", 11.5f, 0xFF, 0, 0, 0, 0.5f},
  };
  for (const auto &C : Cases) {
    P.Case = std::string("query ") + C.Name;
    Q.TMin = C.TMin;
    Q.TMax = C.TMax;
    R = Q.run(TLAS.VA, C.X, 0.75f, C.Mask, C.Flags);
    expectWord(P, "status", R, QStatus, C.Status);
    expectWord(P, "ray flags", R, QRayFlags, C.Flags);
    expectFloats(P, "TMin", R, QTMin, {C.TMin});
    // Past TMin = 1.5 the z = 2 quad (T = 3) is the hit.
    if (C.TMin > 1 && C.Status)
      expectWord(P, "geometry", R, QGeometry, 0);
  }
  Q.TMin = 0;
  Q.TMax = 100;

  // Template flags (CULL_NON_OPAQUE | SKIP_PROCEDURAL_PRIMITIVES) join the
  // dynamic ones.
  P.Case = "query template flags";
  Q.Entry = 1;
  R = Q.run(TLAS.VA, 4.5f, 0.5f, 0xFF, 0);
  expectWord(P, "status", R, QStatus, 0);
  expectWord(P, "ray flags", R, QRayFlags, CullNonOpaque | SkipProcedural);
  R = Q.run(TLAS.VA, 11.5f, 0.75f, 0xFF, ForceNonOpaque);
  expectWord(P, "status", R, QStatus, 0);
  expectWord(P, "ray flags", R, QRayFlags,
             CullNonOpaque | SkipProcedural | ForceNonOpaque);
  R = Q.run(TLAS.VA, 11.5f, 0.75f, 0xFF, 0);
  expectWord(P, "status", R, QStatus, 1);
  Q.Entry = 0;

  // A null AS descriptor traces nothing. Stock removes the device here.
  if (!P.Owned)
    return;
  P.Case = "query null descriptor";
  Q.Bind = QueryTracer::Table;
  Q.NullTable = true;
  R = Q.run(TLAS.VA, 11.5f, 0.75f, 0xFF, 0);
  expectWord(P, "status", R, QStatus, 0);
  expectWord(P, "candidates", R, QCandidates, 0);
}

//===----------------------------------------------------------------------===//
// rt-pipeline-*: ray tracing pipelines (C, D, E and G rows) through
// RayTracingPipeline.hlsl.
//===----------------------------------------------------------------------===//

// RayTracingPipeline.hlsl's record words and modes.
enum PipelineField : UINT {
  RTag = 0,
  RAnyHits = 1,
  RDepth = 2,
  RCallable = 3,
  RT = 4,
  RInstanceId = 5,
  RInstanceIndex = 6,
  RPrimitive = 7,
  RGeometry = 8,
  RHitKind = 9,
  RAttr = 10,
  RRayFlags = 12,
  RWorldOrigin = 13,
  RWorldDir = 16,
  RObjOrigin = 19,
  RObjDir = 22,
  RTMin = 25,
  RObjectToWorld = 26,
  RWorldToObject = 38,
  RIndex = 50,
  RDims = 53,
  RObjectToWorld43 = 56,
  RWorldToObject43 = 57,
  RMissT = 58,
  RMissFlags = 59,
  RIntersections = 60,
  RAnyHitT = 61,
  RLocal = 62,
  RGen = 63,
  RecordWords = 64,
};
enum PipelineMode : UINT {
  ModeIgnore = 1,
  ModeAccept = 2,
  ModeCallGen = 4,
  ModeCallHit = 8,
  ModeCallMiss = 16,
  ModeCallCallable = 32,
};
enum : UINT {
  ForceOpaque = 0x1,
  SkipClosestHit = 0x8,
  TagHit = 1,
  TagHit2 = 2,
  TagProcHit = 3,
  TagMiss = 100,
  TagMiss2 = 101,
  HitKindBackFace = 0xFF,
};
constexpr UINT IdentifierSize = D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES;
constexpr UINT RecordStride = 64;
constexpr UINT MaxLaunch = 64;
// Each table owns 1 KiB of the table buffer: ray generation, miss, hit
// group, callable.
constexpr UINT TableSpan = 1024;

// RayTracingPipeline.hlsl's constant buffer b0.
struct RayParams {
  float X = 11.5f, Y = 0.75f, Step = 0;
  UINT Mask = 0xFF, Flags = 0, Contribution = 0, Multiplier = 1, MissIndex = 0;
  float TMin = 0, TMax = 100;
  UINT Mode = 0, Depth = 0;
};
static_assert(sizeof(RayParams) == 48);

// The subobjects of one state object; the list never reallocates, so
// associations can point into it.
struct Subobjects {
  std::deque<Bytes> Storage;
  std::deque<std::wstring> Names;
  std::deque<std::vector<D3D12_EXPORT_DESC>> ExportLists;
  std::deque<std::vector<LPCWSTR>> NameLists;
  std::vector<D3D12_STATE_SUBOBJECT> List;
  Subobjects() { List.reserve(64); }

  template <typename T>
  const D3D12_STATE_SUBOBJECT *add(D3D12_STATE_SUBOBJECT_TYPE Type,
                                   const T &Value) {
    if (List.size() == List.capacity())
      return nullptr;
    Storage.emplace_back(sizeof(T));
    std::memcpy(Storage.back().data(), &Value, sizeof(T));
    List.push_back({Type, Storage.back().data()});
    return &List.back();
  }
  LPCWSTR name(const wchar_t *Name) {
    if (!Name)
      return nullptr;
    Names.emplace_back(Name);
    return Names.back().c_str();
  }
  // Exports as {name, renamed-from or null}.
  using ExportList =
      std::initializer_list<std::pair<const wchar_t *, const wchar_t *>>;
  std::pair<UINT, D3D12_EXPORT_DESC *> exports(ExportList Exports) {
    ExportLists.emplace_back();
    for (auto [Name, From] : Exports)
      ExportLists.back().push_back(
          {name(Name), name(From), D3D12_EXPORT_FLAG_NONE});
    return {UINT(ExportLists.back().size()),
            ExportLists.back().empty() ? nullptr : ExportLists.back().data()};
  }
  void library(const D3D12_SHADER_BYTECODE &Code, ExportList Exports) {
    auto [Count, Descs] = exports(Exports);
    add(D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY,
        D3D12_DXIL_LIBRARY_DESC{Code, Count, Descs});
  }
  void collection(ID3D12StateObject *Existing, ExportList Exports = {}) {
    auto [Count, Descs] = exports(Exports);
    add(D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION,
        D3D12_EXISTING_COLLECTION_DESC{Existing, Count, Descs});
  }
  void hitGroup(const wchar_t *Name, D3D12_HIT_GROUP_TYPE Type,
                const wchar_t *AnyHit, const wchar_t *ClosestHit,
                const wchar_t *Intersection = nullptr) {
    add(D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP,
        D3D12_HIT_GROUP_DESC{name(Name), Type, name(AnyHit), name(ClosestHit),
                             name(Intersection)});
  }
  void configs(UINT Payload, UINT Attributes, UINT Depth,
               D3D12_RAYTRACING_PIPELINE_FLAGS Flags =
                   D3D12_RAYTRACING_PIPELINE_FLAG_NONE,
               bool Config1 = false) {
    add(D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG,
        D3D12_RAYTRACING_SHADER_CONFIG{Payload, Attributes});
    if (Config1)
      add(D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG1,
          D3D12_RAYTRACING_PIPELINE_CONFIG1{Depth, Flags});
    else
      add(D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG,
          D3D12_RAYTRACING_PIPELINE_CONFIG{Depth});
  }
  void global(ID3D12RootSignature *Root) {
    add(D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE,
        D3D12_GLOBAL_ROOT_SIGNATURE{Root});
  }
  void flags(D3D12_STATE_OBJECT_FLAGS Flags) {
    add(D3D12_STATE_SUBOBJECT_TYPE_STATE_OBJECT_CONFIG,
        D3D12_STATE_OBJECT_CONFIG{Flags});
  }
  void nodeMask(UINT Mask) {
    add(D3D12_STATE_SUBOBJECT_TYPE_NODE_MASK, D3D12_NODE_MASK{Mask});
  }
  const D3D12_STATE_SUBOBJECT *local(ID3D12RootSignature *Root) {
    return add(D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE,
               D3D12_LOCAL_ROOT_SIGNATURE{Root});
  }
  void associate(const D3D12_STATE_SUBOBJECT *Subobject,
                 std::initializer_list<const wchar_t *> Exports) {
    NameLists.emplace_back();
    for (const wchar_t *Name : Exports)
      NameLists.back().push_back(name(Name));
    add(D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION,
        D3D12_SUBOBJECT_TO_EXPORTS_ASSOCIATION{
            Subobject, UINT(NameLists.back().size()), NameLists.back().data()});
  }
  D3D12_STATE_OBJECT_DESC desc(D3D12_STATE_OBJECT_TYPE Type) const {
    return {Type, UINT(List.size()), List.data()};
  }
};

// One shader table: records of Stride holding an identifier (null gives an
// all-zero identifier) and optional local root arguments.
struct ShaderTable {
  std::vector<const void *> Ids;
  UINT Stride = RecordStride;
  std::vector<Bytes> Arguments;
};
struct ShaderTables {
  const void *RayGen = nullptr;
  Bytes RayGenArguments;
  ShaderTable Miss, Hit, Callable;
};

enum class ListKind { Direct, Compute, Bundle };

struct PipelineTracer {
  Probe &P;
  ComPtr<ID3D12Device7> Device7;
  ComPtr<ID3D12RootSignature> Global, Local;
  std::deque<Bytes> Blobs;
  D3D12_SHADER_BYTECODE Lib{}, Lib63{}, Paq{};
  ComPtr<ID3D12Resource> Output, Zero, Tables;
  std::uint8_t *TableData = nullptr;
  UINT64 TableVA = 0;
  ComPtr<ID3D12CommandAllocator> BundleAllocator;
  ComPtr<ID3D12GraphicsCommandList4> Bundle;
  AS QuadBLAS, BoxBLAS, TLAS;
  bool Ready = false;
  // Replaces DispatchRays when set (ExecuteIndirect, D4).
  std::function<void(ID3D12GraphicsCommandList4 *,
                     const D3D12_DISPATCH_RAYS_DESC &)>
      Dispatcher;

  bool shader(const wchar_t *Name, D3D12_SHADER_BYTECODE &Out) {
    std::wstring Path = P.Prefix + L"-" + Name + L".dxil";
    FILE *Input = nullptr;
    if (_wfopen_s(&Input, Path.c_str(), L"rb") || !Input) {
      P.fail("open %ls failed", Path.c_str());
      return false;
    }
    Bytes Data;
    unsigned char Chunk[4096];
    size_t Read;
    while ((Read = std::fread(Chunk, 1, sizeof(Chunk), Input)) != 0)
      Data.insert(Data.end(), Chunk, Chunk + Read);
    std::fclose(Input);
    Blobs.push_back(std::move(Data));
    Out = {Blobs.back().data(), Blobs.back().size()};
    return !Blobs.back().empty();
  }

  bool rootSignature(const D3D12_ROOT_SIGNATURE_DESC &Desc,
                     ComPtr<ID3D12RootSignature> &Out) {
    ComPtr<ID3DBlob> Blob, Error;
    return P.ok("D3D12SerializeRootSignature",
                D3D12SerializeRootSignature(&Desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                            &Blob, &Error)) &&
           P.ok("CreateRootSignature",
                P.Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                              Blob->GetBufferSize(),
                                              IID_PPV_ARGS(&Out)));
  }

  // The query-fields scene: the AABB BLAS (boxes at x in [2, 3], [4, 5]
  // and [6, 7]) as instance 0 (ID 11, contribution 0) and the two-quad BLAS
  // (geometry 0 at z = 2, geometry 1 at z = 0) scaled by 2 in x and moved
  // to x = 10 as instance 1 (ID 9, contribution 2).
  explicit PipelineTracer(Probe &P) : P(P) {
    P.Case = "pipeline setup";
    if (!P.ok("ID3D12Device7", P.Device.As(&Device7)))
      return;
    D3D12_ROOT_PARAMETER Params[3]{};
    Params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    Params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    Params[1].Constants.Num32BitValues = sizeof(RayParams) / 4;
    Params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    D3D12_ROOT_PARAMETER LocalParams[2]{};
    LocalParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    LocalParams[0].Constants.ShaderRegister = 1;
    LocalParams[0].Constants.Num32BitValues = 1;
    LocalParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    LocalParams[1].Descriptor.ShaderRegister = 1;
    if (!rootSignature({3, Params}, Global) ||
        !rootSignature({2, LocalParams, 0, nullptr,
                        D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE},
                       Local) ||
        !shader(L"Pipeline65LIB", Lib) || !shader(L"Pipeline63LIB", Lib63) ||
        !shader(L"Paq67LIB", Paq))
      return;
    if (!P.ok(
            "CreateCommandAllocator (bundle)",
            P.Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_BUNDLE,
                                             IID_PPV_ARGS(&BundleAllocator))) ||
        !P.ok("CreateCommandList (bundle)",
              P.Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_BUNDLE,
                                          BundleAllocator.Get(), nullptr,
                                          IID_PPV_ARGS(&Bundle))) ||
        !P.ok("Bundle close", Bundle->Close()))
      return;
    UINT64 OutputSize = MaxLaunch * RecordWords * 4;
    Output = P.buffer(D3D12_HEAP_TYPE_DEFAULT, OutputSize,
                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Zero =
        P.buffer(D3D12_HEAP_TYPE_UPLOAD, OutputSize, D3D12_RESOURCE_FLAG_NONE,
                 D3D12_RESOURCE_STATE_GENERIC_READ);
    Tables =
        P.buffer(D3D12_HEAP_TYPE_UPLOAD, 4 * TableSpan,
                 D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
    void *Mapped = nullptr;
    if (!Output || !Zero || !Tables ||
        !P.ok("Map zeros", Zero->Map(0, nullptr, &Mapped)))
      return;
    std::memset(Mapped, 0, OutputSize);
    Zero->Unmap(0, nullptr);
    if (!P.ok("Map tables", Tables->Map(0, nullptr, &Mapped)))
      return;
    TableData = static_cast<std::uint8_t *>(Mapped);
    TableVA = Tables->GetGPUVirtualAddress();

    P.Case = "pipeline scene";
    D3D12_RAYTRACING_GEOMETRY_DESC Quads[] = {liftedQuad(P, 2),
                                              liftedQuad(P, 0)};
    QuadBLAS = P.build(bottom(Quads, 2), 0);
    auto Boxes = aabbs(P, 3, 32);
    BoxBLAS = P.build(bottom(&Boxes, 1), 0);
    D3D12_RAYTRACING_INSTANCE_DESC Instances[] = {instance(BoxBLAS.VA, 11, 0),
                                                  instance(QuadBLAS.VA, 9, 10)};
    Instances[1].Transform[0][0] = 2;
    Instances[1].InstanceContributionToHitGroupIndex = 2;
    TLAS = P.build(top(P.upload(Instances, sizeof(Instances)), 2), 2);
    Ready = SUCCEEDED(P.Result);
  }

  ComPtr<ID3D12StateObject>
  create(const Subobjects &S, D3D12_STATE_OBJECT_TYPE Type =
                                  D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE) {
    auto Desc = S.desc(Type);
    ComPtr<ID3D12StateObject> Object;
    P.ok("CreateStateObject",
         Device7->CreateStateObject(&Desc, IID_PPV_ARGS(&Object)));
    return Object;
  }

  // Every shader of the standard library but the Local* ones, with the
  // four hit groups.
  void standard(Subobjects &S, const D3D12_SHADER_BYTECODE &Code) {
    S.library(Code, {{L"RayGen", nullptr},
                     {L"Hit", nullptr},
                     {L"Hit2", nullptr},
                     {L"ProcHit", nullptr},
                     {L"AnyCount", nullptr},
                     {L"BoxAny", nullptr},
                     {L"Box", nullptr},
                     {L"Miss", nullptr},
                     {L"Miss2", nullptr},
                     {L"Callable", nullptr},
                     {L"Callable2", nullptr}});
    S.hitGroup(L"TriGroup", D3D12_HIT_GROUP_TYPE_TRIANGLES, L"AnyCount",
               L"Hit");
    S.hitGroup(L"TriGroup2", D3D12_HIT_GROUP_TYPE_TRIANGLES, nullptr, L"Hit2");
    S.hitGroup(L"ProcGroup", D3D12_HIT_GROUP_TYPE_PROCEDURAL_PRIMITIVE,
               L"BoxAny", L"ProcHit", L"Box");
    S.hitGroup(L"ProcGroup2", D3D12_HIT_GROUP_TYPE_PROCEDURAL_PRIMITIVE,
               nullptr, L"ProcHit", L"Box");
  }

  ComPtr<ID3D12StateObject>
  standardPipeline(const D3D12_SHADER_BYTECODE &Code,
                   D3D12_RAYTRACING_PIPELINE_FLAGS Flags =
                       D3D12_RAYTRACING_PIPELINE_FLAG_NONE,
                   bool Config1 = false) {
    Subobjects S;
    standard(S, Code);
    S.configs(20, 8, 31, Flags, Config1);
    S.global(Global.Get());
    return create(S);
  }

  static const void *id(ID3D12StateObject *Object, const wchar_t *Name) {
    ComPtr<ID3D12StateObjectProperties> Properties;
    if (!Object || FAILED(Object->QueryInterface(IID_PPV_ARGS(&Properties))))
      return nullptr;
    return Properties->GetShaderIdentifier(Name);
  }

  // Ray generation RayGen; miss Miss, Miss2; hit groups ProcGroup,
  // ProcGroup2, TriGroup, TriGroup2; callable Callable, Callable2.
  static ShaderTables standardTables(ID3D12StateObject *Object) {
    ShaderTables T;
    T.RayGen = id(Object, L"RayGen");
    T.Miss.Ids = {id(Object, L"Miss"), id(Object, L"Miss2")};
    T.Hit.Ids = {id(Object, L"ProcGroup"), id(Object, L"ProcGroup2"),
                 id(Object, L"TriGroup"), id(Object, L"TriGroup2")};
    T.Callable.Ids = {id(Object, L"Callable"), id(Object, L"Callable2")};
    return T;
  }

  // Write T into the table buffer; returns the dispatch's table ranges.
  D3D12_DISPATCH_RAYS_DESC writeTables(const ShaderTables &T) {
    std::memset(TableData, 0, 4 * TableSpan);
    auto Record = [&](std::uint8_t *At, const void *Id, const Bytes &Args) {
      if (Id)
        std::memcpy(At, Id, IdentifierSize);
      if (!Args.empty())
        std::memcpy(At + IdentifierSize, Args.data(), Args.size());
    };
    D3D12_DISPATCH_RAYS_DESC Desc{};
    Record(TableData, T.RayGen, T.RayGenArguments);
    Desc.RayGenerationShaderRecord = {TableVA, RecordStride};
    D3D12_GPU_VIRTUAL_ADDRESS_RANGE_AND_STRIDE *Ranges[] = {
        &Desc.MissShaderTable, &Desc.HitGroupTable, &Desc.CallableShaderTable};
    const ShaderTable *Kinds[] = {&T.Miss, &T.Hit, &T.Callable};
    for (UINT I = 0; I < 3; ++I) {
      const auto &Table = *Kinds[I];
      UINT64 Offset = (I + 1) * TableSpan;
      UINT Step = std::max<UINT>(Table.Stride, IdentifierSize);
      for (size_t R = 0; R < Table.Ids.size(); ++R)
        Record(TableData + Offset + R * Step, Table.Ids[R],
               R < Table.Arguments.size() ? Table.Arguments[R] : Bytes());
      if (!Table.Ids.empty())
        *Ranges[I] = {TableVA + Offset,
                      Table.Stride ? Table.Stride * Table.Ids.size()
                                   : IdentifierSize,
                      Table.Stride};
    }
    return Desc;
  }

  void record(ID3D12GraphicsCommandList4 *L, ID3D12StateObject *Object,
              const RayParams &C, const D3D12_DISPATCH_RAYS_DESC &Desc) {
    L->SetComputeRootSignature(Global.Get());
    L->SetComputeRootShaderResourceView(0, TLAS.VA);
    L->SetComputeRoot32BitConstants(1, sizeof(C) / 4, &C, 0);
    L->SetComputeRootUnorderedAccessView(2, Output->GetGPUVirtualAddress());
    L->SetPipelineState1(Object);
    if (Dispatcher)
      Dispatcher(L, Desc);
    else
      L->DispatchRays(&Desc);
  }

  // Dispatch W x H x D rays; returns their records.
  std::vector<std::uint32_t> run(ID3D12StateObject *Object,
                                 const ShaderTables &T, const RayParams &C,
                                 UINT W = 1, UINT H = 1, UINT D = 1,
                                 ListKind Kind = ListKind::Direct) {
    UINT Count = W * H * D;
    UINT64 Size = UINT64(std::max(Count, 1u)) * RecordWords * 4;
    std::vector<std::uint32_t> Records(Size / 4, 0);
    if (!Ready || !Object || Count > MaxLaunch)
      return P.fail("pipeline not ready"), Records;
    auto Desc = writeTables(T);
    Desc.Width = W;
    Desc.Height = H;
    Desc.Depth = D;
    P.begin(Kind == ListKind::Compute);
    auto *L = P.Current;
    P.transition(Output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                 D3D12_RESOURCE_STATE_COPY_DEST);
    L->CopyBufferRegion(Output.Get(), 0, Zero.Get(), 0, Size);
    P.transition(Output.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (Kind == ListKind::Bundle) {
      P.ok("Bundle allocator reset", BundleAllocator->Reset());
      P.ok("Bundle reset", Bundle->Reset(BundleAllocator.Get(), nullptr));
      record(Bundle.Get(), Object, C, Desc);
      P.ok("Bundle close", Bundle->Close());
      L->SetComputeRootSignature(Global.Get());
      L->ExecuteBundle(Bundle.Get());
    } else {
      record(L, Object, C, Desc);
    }
    if (!P.submit())
      return Records;
    Bytes Data = P.readUAV(Output.Get(), Size);
    std::memcpy(Records.data(), Data.data(), Size);
    return Records;
  }
};

std::vector<std::uint32_t> recordAt(const std::vector<std::uint32_t> &R,
                                    UINT Index) {
  return {R.begin() + Index * RecordWords,
          R.begin() + (Index + 1) * RecordWords};
}

// The committed hit on the quad instance at world (11.5, 0.75): object
// (0.75, 0.75), the upper triangle of geometry 1 at T = 1 (see
// exerciseQueryFields).
void expectQuadHit(Probe &P, const std::vector<std::uint32_t> &R, UINT Tag,
                   UINT Flags, bool Geometry = true) {
  expectWord(P, "tag", R, RTag, Tag);
  expectFloats(P, "T", R, RT, {1});
  expectWord(P, "InstanceID", R, RInstanceId, 9);
  expectWord(P, "InstanceIndex", R, RInstanceIndex, 1);
  expectWord(P, "PrimitiveIndex", R, RPrimitive, 1);
  expectWord(P, "GeometryIndex", R, RGeometry, Geometry ? 1 : ~0u);
  expectWord(P, "HitKind", R, RHitKind, HitKindBackFace);
  expectFloats(P, "barycentrics", R, RAttr, {0.5f, 0.25f});
  expectWord(P, "RayFlags", R, RRayFlags, Flags);
  expectFloats(P, "WorldRayOrigin", R, RWorldOrigin, {11.5f, 0.75f, -1});
  expectFloats(P, "WorldRayDirection", R, RWorldDir, {0, 0, 1});
  expectFloats(P, "ObjectRayOrigin", R, RObjOrigin, {0.75f, 0.75f, -1});
  expectFloats(P, "ObjectRayDirection", R, RObjDir, {0, 0, 1});
  expectFloats(P, "RayTMin", R, RTMin, {0});
  expectFloats(P, "ObjectToWorld3x4", R, RObjectToWorld,
               {2, 0, 0, 10, 0, 1, 0, 0, 0, 0, 1, 0});
  expectFloats(P, "WorldToObject3x4", R, RWorldToObject,
               {0.5f, 0, 0, -5, 0, 1, 0, 0, 0, 0, 1, 0});
  expectFloats(P, "ObjectToWorld4x3[3][0]", R, RObjectToWorld43, {10});
  expectFloats(P, "WorldToObject4x3[3][0]", R, RWorldToObject43, {-5});
  expectWord(P, "ray generation", R, RGen, 0xFEED);
  expectWord(P, "DispatchRaysIndex.x", R, RIndex, 0);
  expectWord(P, "DispatchRaysDimensions.x", R, RDims, 1);
}

void expectMiss(Probe &P, const std::vector<std::uint32_t> &R, UINT Tag,
                float TMax = 100) {
  expectWord(P, "tag", R, RTag, Tag);
  expectFloats(P, "T", R, RT, {TMax});
  expectWord(P, "ray generation", R, RGen, 0xFEED);
}

// Rows D2, D3, E1 to E8 and G1: every stage's system values, hit group
// indexing, ray flags and hit control.
void exercisePipelineTrace(Probe &P) {
  PipelineTracer T(P);
  if (!T.Ready)
    return;
  P.Case = "pipeline create";
  auto Object = T.standardPipeline(T.Lib);
  if (!Object)
    return;
  auto Tables = PipelineTracer::standardTables(Object.Get());
  for (const void *Id : {Tables.RayGen, Tables.Miss.Ids[0], Tables.Hit.Ids[3],
                         Tables.Callable.Ids[0]})
    if (!Id)
      return P.fail("missing shader identifier");

  // Hit group index = contribution + multiplier * geometry + instance
  // contribution (2 for the quads): geometry 1 is record 3, TriGroup2.
  for (auto Kind : {ListKind::Direct, ListKind::Compute, ListKind::Bundle}) {
    P.Case = std::string("pipeline triangle hit (") +
             (Kind == ListKind::Direct    ? "direct"
              : Kind == ListKind::Compute ? "compute"
                                          : "bundle") +
             ")";
    RayParams C;
    auto R = T.run(Object.Get(), Tables, C, 1, 1, 1, Kind);
    expectQuadHit(P, R, TagHit2, 0);
    expectWord(P, "any-hit calls", R, RAnyHits, 0);
    expectWord(P, "depth", R, RDepth, 1);
  }

  struct IndexCase {
    const char *Name;
    UINT Contribution, Multiplier, Tag;
  };
  for (const IndexCase &Case : {IndexCase{"multiplier 0", 0, 0, TagHit},
                                IndexCase{"ray contribution", 1, 0, TagHit2},
                                IndexCase{"multiplier 2", 0, 2, TagHit2}}) {
    P.Case = std::string("pipeline hit group index ") + Case.Name;
    RayParams C;
    C.Contribution = Case.Contribution;
    C.Multiplier = Case.Multiplier;
    // Multiplier 2 puts geometry 1 at record 4, past the table: extend it.
    auto Extended = Tables;
    Extended.Hit.Ids.push_back(Tables.Hit.Ids[3]);
    auto R = T.run(Object.Get(), Extended, C);
    expectWord(P, "tag", R, RTag, Case.Tag);
    expectWord(P, "GeometryIndex", R, RGeometry, 1);
  }

  P.Case = "pipeline miss";
  RayParams C;
  C.X = -5;
  auto R = T.run(Object.Get(), Tables, C);
  expectMiss(P, R, TagMiss);
  expectFloats(P, "miss RayTCurrent", R, RMissT, {100});
  expectWord(P, "miss RayFlags", R, RMissFlags, 0);
  expectFloats(P, "miss WorldRayOrigin", R, RWorldOrigin, {-5, 0.75f, -1});
  expectFloats(P, "miss WorldRayDirection", R, RWorldDir, {0, 0, 1});

  P.Case = "pipeline miss index";
  C.MissIndex = 1;
  expectMiss(P, T.run(Object.Get(), Tables, C), TagMiss2);

  P.Case = "pipeline instance mask";
  C = {};
  C.Mask = 0;
  expectMiss(P, T.run(Object.Get(), Tables, C), TagMiss);

  // The intersection shader reports T = 2 (kind 9) and then T = 1 (kind 7).
  struct ProcCase {
    const char *Name;
    UINT Hit, Mode, Flags, AnyHits, Kind;
    float T, AnyT;
  };
  const ProcCase ProcCases[] = {
      {"procedural", 0, 0, 0, 2, 7, 1, 1},
      {"procedural without any-hit", 1, 0, 0, 0, 7, 1, 0},
      {"procedural IgnoreHit", 0, ModeIgnore, 0, 2, 9, 2, 1},
      {"procedural AcceptHitAndEndSearch", 0, ModeAccept, 0, 1, 9, 2, 2},
      {"procedural FORCE_OPAQUE", 0, 0, ForceOpaque, 0, 7, 1, 0},
  };
  for (const auto &Case : ProcCases) {
    P.Case = std::string("pipeline ") + Case.Name;
    C = {};
    C.X = 4.5f;
    C.Y = 0.5f;
    C.Contribution = Case.Hit;
    C.Mode = Case.Mode;
    C.Flags = Case.Flags;
    R = T.run(Object.Get(), Tables, C);
    expectWord(P, "tag", R, RTag, TagProcHit);
    expectFloats(P, "T", R, RT, {Case.T});
    expectWord(P, "HitKind", R, RHitKind, Case.Kind);
    expectWord(P, "any-hit calls", R, RAnyHits, Case.AnyHits);
    expectFloats(P, "any-hit RayTCurrent", R, RAnyHitT, {Case.AnyT});
    expectWord(P, "intersection calls", R, RIntersections, 1);
    expectWord(P, "InstanceID", R, RInstanceId, 11);
    expectWord(P, "InstanceIndex", R, RInstanceIndex, 0);
    expectWord(P, "PrimitiveIndex", R, RPrimitive, 1);
    expectWord(P, "GeometryIndex", R, RGeometry, 0);
    expectFloats(P, "attribute A", R, RAttr, {1.5f});
    expectWord(P, "attribute B", R, RAttr + 1, Case.Kind == 7 ? 1 : 2);
    expectWord(P, "RayFlags", R, RRayFlags, Case.Flags);
    expectFloats(P, "ObjectRayOrigin", R, RObjOrigin, {4.5f, 0.5f, -1});
    expectFloats(P, "ObjectToWorld3x4", R, RObjectToWorld,
                 {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0});
  }

  // Non-opaque quads through TriGroup (multiplier 0): candidate order is
  // unspecified, so FeMe may skip the farther quad behind a committed hit.
  P.Case = "pipeline triangle any-hit";
  C = {};
  C.Multiplier = 0;
  C.Flags = ForceNonOpaque;
  R = T.run(Object.Get(), Tables, C);
  expectQuadHit(P, R, TagHit, ForceNonOpaque);
  if (R[RAnyHits] != 1 && R[RAnyHits] != 2)
    P.fail("any-hit calls %u, expected 1 or 2", R[RAnyHits]);

  P.Case = "pipeline triangle IgnoreHit";
  C.Mode = ModeIgnore;
  R = T.run(Object.Get(), Tables, C);
  expectWord(P, "tag", R, RTag, TagHit);
  expectFloats(P, "T", R, RT, {3});
  expectWord(P, "GeometryIndex", R, RGeometry, 0);
  expectWord(P, "any-hit calls", R, RAnyHits, 2);

  P.Case = "pipeline triangle AcceptHitAndEndSearch";
  C.Mode = ModeAccept;
  R = T.run(Object.Get(), Tables, C);
  expectWord(P, "tag", R, RTag, TagHit);
  expectWord(P, "any-hit calls", R, RAnyHits, 1);
  float Accepted = wordFloat(R[RT]);
  if (!(std::fabs(Accepted - 1) < 1e-4f || std::fabs(Accepted - 3) < 1e-4f))
    P.fail("accepted T %g", Accepted);

  struct FlagCase {
    const char *Name;
    float X;
    UINT Flags, Tag, Multiplier = 1;
  };
  // ACCEPT_FIRST_HIT may commit either quad: multiplier 0 sends both to
  // TriGroup.
  const FlagCase FlagCases[] = {
      {"ACCEPT_FIRST_HIT_AND_END_SEARCH", 11.5f, AcceptFirstHit, TagHit, 0},
      {"SKIP_CLOSEST_HIT_SHADER", 11.5f, SkipClosestHit, 0},
      {"CULL_BACK_FACING_TRIANGLES", 11.5f, CullBackFacing, TagMiss},
      {"CULL_FRONT_FACING_TRIANGLES", 11.5f, CullFrontFacing, TagHit2},
      {"CULL_OPAQUE", 11.5f, CullOpaque, TagMiss},
      {"CULL_NON_OPAQUE", 11.5f, CullNonOpaque, TagHit2},
      {"SKIP_TRIANGLES", 11.5f, SkipTriangles, TagMiss},
      {"SKIP_PROCEDURAL_PRIMITIVES", 4.5f, SkipProcedural, TagMiss},
  };
  for (const auto &Case : FlagCases) {
    P.Case = std::string("pipeline ") + Case.Name;
    C = {};
    C.X = Case.X;
    C.Y = Case.X < 5 ? 0.5f : 0.75f;
    C.Flags = Case.Flags;
    C.Multiplier = Case.Multiplier;
    R = T.run(Object.Get(), Tables, C);
    expectWord(P, "tag", R, RTag, Case.Tag);
    if (Case.Tag == TagMiss)
      expectWord(P, "miss RayFlags", R, RMissFlags, Case.Flags);
    else if (Case.Tag)
      expectWord(P, "RayFlags", R, RRayFlags, Case.Flags);
    else
      expectFloats(P, "T", R, RT, {-1});
  }

  P.Case = "pipeline RayTMin past the hit";
  C = {};
  C.Multiplier = 0;
  C.TMin = 1.5f;
  R = T.run(Object.Get(), Tables, C);
  expectWord(P, "tag", R, RTag, TagHit);
  expectFloats(P, "T", R, RT, {3});
  expectFloats(P, "RayTMin", R, RTMin, {1.5f});
  expectWord(P, "GeometryIndex", R, RGeometry, 0);

  P.Case = "pipeline RayTCurrent before the hit";
  C = {};
  C.TMax = 0.5f;
  R = T.run(Object.Get(), Tables, C);
  expectMiss(P, R, TagMiss, 0.5f);

  // Callable 0 doubles and adds one; callable 1 adds 100 (E3).
  struct CallCase {
    const char *Name;
    float X;
    UINT Mode, Value;
  };
  const CallCase CallCases[] = {
      {"from ray generation", 11.5f, ModeCallGen, 21},
      {"from closest hit", 11.5f, ModeCallHit, 41},
      {"from miss", -5, ModeCallMiss, 130},
      {"from callable", 11.5f, ModeCallGen | ModeCallCallable, 121},
  };
  for (const auto &Case : CallCases) {
    P.Case = std::string("pipeline CallShader ") + Case.Name;
    C = {};
    C.X = Case.X;
    C.Mode = Case.Mode;
    R = T.run(Object.Get(), Tables, C);
    expectWord(P, "callable value", R, RCallable, Case.Value);
  }

  // Recursion to the declared depth (G1): the closest hit retraces until
  // the payload's level reaches Depth.
  for (UINT Depth : {2u, 8u, 31u}) {
    P.Case = "pipeline recursion depth " + std::to_string(Depth);
    C = {};
    C.Depth = Depth;
    R = T.run(Object.Get(), Tables, C);
    expectWord(P, "depth", R, RDepth, Depth);
    expectWord(P, "tag", R, RTag, TagHit2);
  }

  // Launch dimensions (E4): every record names its index and the size.
  struct LaunchCase {
    UINT W, H, D;
  };
  for (const auto &L :
       {LaunchCase{7, 1, 1}, LaunchCase{4, 3, 1}, LaunchCase{4, 3, 2}}) {
    P.Case = "pipeline launch " + std::to_string(L.W) + "x" +
             std::to_string(L.H) + "x" + std::to_string(L.D);
    // 1D: rays at x = 9.5 + i hit the quads (x in [10, 12]) for i = 1, 2;
    // 2D and 3D: every ray hits at (11.5, 0.75).
    C = {};
    C.X = L.H == 1 ? 9.5f : 11.5f;
    C.Y = L.H == 1 ? 0.1f : 0.75f;
    C.Step = L.H == 1 ? 1.0f : 0;
    const UINT Size[3] = {L.W, L.H, L.D};
    R = T.run(Object.Get(), Tables, C, L.W, L.H, L.D);
    for (UINT I = 0; I < L.W * L.H * L.D; ++I) {
      auto Record = recordAt(R, I);
      UINT Index[3] = {I % L.W, I / L.W % L.H, I / (L.W * L.H)};
      for (UINT A = 0; A < 3; ++A) {
        expectWord(P, "DispatchRaysIndex", Record, RIndex + A, Index[A]);
        expectWord(P, "DispatchRaysDimensions", Record, RDims + A, Size[A]);
      }
      bool Hits = L.H > 1 || Index[0] == 1 || Index[0] == 2;
      expectWord(P, "tag", Record, RTag, Hits ? TagHit2 : TagMiss);
    }
  }

  // An all-zero identifier is a no-op record (C9): the hit runs no shader
  // and the miss and ray generation records do nothing.
  P.Case = "pipeline null hit record";
  auto Null = Tables;
  Null.Hit.Ids[3] = nullptr;
  C = {};
  R = T.run(Object.Get(), Null, C);
  expectWord(P, "tag", R, RTag, 0);
  expectFloats(P, "T", R, RT, {-1});
  P.Case = "pipeline null miss record";
  Null.Miss.Ids[0] = nullptr;
  C.X = -5;
  R = T.run(Object.Get(), Null, C);
  expectWord(P, "tag", R, RTag, 0);
  P.Case = "pipeline null ray generation record";
  Null.RayGen = nullptr;
  R = T.run(Object.Get(), Null, C);
  expectWord(P, "ray generation", R, RGen, 0);
  // G3: the largest launch, 2^30 rays, of an all-zero ray generation
  // record runs nothing.
  P.Case = "pipeline largest launch";
  T.Dispatcher = [](ID3D12GraphicsCommandList4 *L,
                    const D3D12_DISPATCH_RAYS_DESC &Desc) {
    auto Launch = Desc;
    Launch.Width = Launch.Height = 1u << 15;
    L->DispatchRays(&Launch);
  };
  R = T.run(Object.Get(), Null, C);
  T.Dispatcher = nullptr;
  expectWord(P, "ray generation", R, RGen, 0);
  // Stride 0 repeats the first record for every index (D3).
  P.Case = "pipeline hit table stride 0";
  auto Repeat = Tables;
  Repeat.Hit.Ids = {Tables.Hit.Ids[2]};
  Repeat.Hit.Stride = 0;
  C = {};
  R = T.run(Object.Get(), Repeat, C);
  expectWord(P, "tag", R, RTag, TagHit);

  // Wider strides with records at 128-byte steps and at 96-byte steps,
  // aligned to the 32-byte record alignment only (G3).
  for (UINT Stride : {128u, 96u}) {
    P.Case = "pipeline hit table stride " + std::to_string(Stride);
    auto Wide = Tables;
    Wide.Hit.Stride = Stride;
    R = T.run(Object.Get(), Wide, C);
    expectWord(P, "tag", R, RTag, TagHit2);
  }

  // G3: the largest 24-bit instance ID and hit group contribution, with
  // the TLAS 256 bytes (the AS alignment) into its buffer. Multiplier 0
  // makes the contribution the hit group index, which a stride-0 table
  // serves.
  P.Case = "pipeline 24-bit instance fields";
  {
    auto Wide = instance(T.QuadBLAS.VA, 0xFFFFFF, 10);
    Wide.Transform[0][0] = 2;
    Wide.InstanceContributionToHitGroupIndex = 0xFFFFFF;
    AS WideTLAS = P.build(top(P.upload(&Wide, sizeof(Wide)), 1), 1, false, true,
                          ASAlignment);
    auto Largest = Tables;
    Largest.Hit.Ids = {Tables.Hit.Ids[3]};
    Largest.Hit.Stride = 0;
    C = {};
    C.Multiplier = 0;
    std::swap(T.TLAS, WideTLAS);
    R = T.run(Object.Get(), Largest, C);
    std::swap(T.TLAS, WideTLAS);
    expectWord(P, "tag", R, RTag, TagHit2);
    expectWord(P, "InstanceID", R, RInstanceId, 0xFFFFFF);
    expectWord(P, "InstanceIndex", R, RInstanceIndex, 0);
    expectWord(P, "PrimitiveIndex", R, RPrimitive, 1);
  }
  // D4: ExecuteIndirect with DISPATCH_RAYS signatures. Each command is
  // the Multiplier and MissIndex constants (with Constants) followed by a
  // D3D12_DISPATCH_RAYS_DESC; the commands' widths are 1, 2 and 3.
  for (bool Constants : {false, true}) {
    D3D12_INDIRECT_ARGUMENT_DESC Arguments[2]{};
    Arguments[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
    Arguments[0].Constant = {1, offsetof(RayParams, Multiplier) / 4, 2};
    Arguments[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS;
    UINT Prefix = Constants ? 8 : 0;
    UINT Stride = Prefix + sizeof(D3D12_DISPATCH_RAYS_DESC);
    D3D12_COMMAND_SIGNATURE_DESC SignatureDesc{
        Stride, Constants ? 2u : 1u, Constants ? Arguments : Arguments + 1};
    ComPtr<ID3D12CommandSignature> Signature;
    std::string Base =
        std::string("pipeline indirect") + (Constants ? " with constants" : "");
    P.Case = Base + " signature";
    if (!P.ok("CreateCommandSignature",
              P.Device->CreateCommandSignature(
                  &SignatureDesc, Constants ? T.Global.Get() : nullptr,
                  IID_PPV_ARGS(&Signature))))
      continue;
    auto Upload = [&](UINT64 Size) {
      return P.buffer(D3D12_HEAP_TYPE_UPLOAD, Size, D3D12_RESOURCE_FLAG_NONE,
                      D3D12_RESOURCE_STATE_GENERIC_READ);
    };
    auto ArgumentBuffer = Upload(3 * Stride), CountBuffer = Upload(4);
    void *ArgumentData = nullptr, *CountData = nullptr;
    if (!ArgumentBuffer || !CountBuffer ||
        !P.ok("Map arguments",
              ArgumentBuffer->Map(0, nullptr, &ArgumentData)) ||
        !P.ok("Map count", CountBuffer->Map(0, nullptr, &CountData)))
      continue;
    struct CountCase {
      const char *Name;
      bool HasCount;
      UINT Count, Width;
    };
    for (const CountCase &Count :
         {CountCase{"", false, 0, 3}, CountCase{" count 2", true, 2, 2},
          CountCase{" count 0", true, 0, 0},
          CountCase{" count past max", true, 7, 3}})
      for (auto Kind :
           {ListKind::Direct, ListKind::Compute, ListKind::Bundle}) {
        // Bundles take neither a count buffer nor a signature that changes
        // root arguments (the runtime fails Close).
        if (Kind == ListKind::Bundle && (Count.HasCount || Constants))
          continue;
        P.Case = Base + Count.Name + " (" +
                 (Kind == ListKind::Direct    ? "direct"
                  : Kind == ListKind::Compute ? "compute"
                                              : "bundle") +
                 ")";
        std::memcpy(CountData, &Count.Count, 4);
        T.Dispatcher = [&](ID3D12GraphicsCommandList4 *L,
                           const D3D12_DISPATCH_RAYS_DESC &Desc) {
          for (UINT I = 0; I < 3; ++I) {
            auto *At = static_cast<std::uint8_t *>(ArgumentData) + I * Stride;
            UINT Values[2] = {0, 1};
            std::memcpy(At, Values, Prefix);
            auto Command = Desc;
            Command.Width = I + 1;
            std::memcpy(At + Prefix, &Command, sizeof(Command));
          }
          L->ExecuteIndirect(Signature.Get(), 3, ArgumentBuffer.Get(), 0,
                             Count.HasCount ? CountBuffer.Get() : nullptr, 0);
        };
        C = {};
        R = T.run(Object.Get(), Tables, C, 3, 1, 1, Kind);
        T.Dispatcher = nullptr;
        // Every command traces the same ray from each index; commands are
        // unordered without barriers, so only the last executed command
        // writes the last written index. Constants select hit record 2
        // (multiplier 0).
        for (UINT I = 0; I < 3; ++I) {
          auto Record = recordAt(R, I);
          bool Written = I < Count.Width;
          expectWord(P, "tag", Record, RTag,
                     !Written    ? 0
                     : Constants ? TagHit
                                 : TagHit2);
          if (I + 1 == Count.Width)
            expectWord(P, "DispatchRaysDimensions.x", Record, RDims,
                       Count.Width);
        }
      }
  }

  // A2 and E8: lib_6_3 (no GeometryIndex) and a PAQ-annotated lib_6_7.
  for (auto [Name, Code] :
       {std::pair{"lib_6_3", &T.Lib63}, std::pair{"lib_6_7 PAQ", &T.Paq}}) {
    P.Case = std::string("pipeline ") + Name;
    auto Other = T.standardPipeline(*Code);
    if (!Other)
      continue;
    auto OtherTables = PipelineTracer::standardTables(Other.Get());
    C = {};
    R = T.run(Other.Get(), OtherTables, C);
    expectQuadHit(P, R, TagHit2, 0, Code != &T.Lib63);
    C.X = 4.5f;
    C.Y = 0.5f;
    R = T.run(Other.Get(), OtherTables, C);
    expectWord(P, "procedural tag", R, RTag, TagProcHit);
    C.X = -5;
    C.Mode = ModeCallMiss;
    R = T.run(Other.Get(), OtherTables, C);
    expectMiss(P, R, TagMiss);
    expectWord(P, "callable value", R, RCallable, 130);
  }
}

bool sameIdentifier(const void *A, const void *B) {
  return A && B && std::memcmp(A, B, IdentifierSize) == 0;
}

// Rows C1 to C10: state object kinds, libraries, collections, additions,
// identifiers, configs and stack sizes.
void exercisePipelineObjects(Probe &P) {
  PipelineTracer T(P);
  if (!T.Ready)
    return;
  P.Case = "objects identifiers";
  auto Object = T.standardPipeline(T.Lib);
  if (!Object)
    return;
  const wchar_t *Names[] = {L"RayGen",    L"Miss",      L"Miss2",
                            L"Callable",  L"Callable2", L"TriGroup",
                            L"TriGroup2", L"ProcGroup", L"ProcGroup2"};
  std::vector<const void *> Ids;
  for (const wchar_t *Name : Names) {
    const void *Id = PipelineTracer::id(Object.Get(), Name);
    if (!Id) {
      P.fail("no identifier for %ls", Name);
      return;
    }
    static const std::uint8_t ZeroId[IdentifierSize] = {};
    if (std::memcmp(Id, ZeroId, IdentifierSize) == 0)
      P.fail("all-zero identifier for %ls", Name);
    for (const void *Other : Ids)
      if (sameIdentifier(Id, Other))
        P.fail("identifier for %ls repeats", Name);
    Ids.push_back(Id);
  }
  for (const wchar_t *Name : {L"Unknown", L"LocalGen", L""})
    if (PipelineTracer::id(Object.Get(), Name))
      P.fail("identifier for unknown export '%ls'", Name);
  if (!sameIdentifier(PipelineTracer::id(Object.Get(), L"RayGen"), Ids[0]))
    P.fail("identifier changes between queries");

  // C10: stock reports 0 for every shader and returns the last pipeline
  // stack size set, starting at 0.
  P.Case = "objects stack sizes";
  ComPtr<ID3D12StateObjectProperties> Properties;
  if (P.ok("ID3D12StateObjectProperties", Object.As(&Properties))) {
    for (const wchar_t *Name :
         {L"RayGen", L"Miss", L"TriGroup::closesthit", L"TriGroup::anyhit",
          L"ProcGroup::intersection", L"Callable"})
      if (UINT64 Size = Properties->GetShaderStackSize(Name))
        P.fail("GetShaderStackSize(%ls) = %llu", Name,
               static_cast<unsigned long long>(Size));
    if (UINT64 Size = Properties->GetPipelineStackSize())
      P.fail("initial pipeline stack size %llu",
             static_cast<unsigned long long>(Size));
    Properties->SetPipelineStackSize(4096);
    if (UINT64 Size = Properties->GetPipelineStackSize(); Size != 4096)
      P.fail("pipeline stack size %llu after setting 4096",
             static_cast<unsigned long long>(Size));
  }

  // C2 and C7: a collection exporting a renamed closest hit and a hit group
  // over it, imported whole and with a renamed hit group.
  P.Case = "objects collection";
  Subobjects CS;
  CS.library(T.Lib, {{L"RayGen", nullptr},
                     {L"RenamedHit", L"Hit"},
                     {L"AnyCount", nullptr},
                     {L"Miss", nullptr}});
  CS.hitGroup(L"CollTri", D3D12_HIT_GROUP_TYPE_TRIANGLES, L"AnyCount",
              L"RenamedHit");
  CS.configs(20, 8, 31);
  CS.global(T.Global.Get());
  auto Collection = T.create(CS, D3D12_STATE_OBJECT_TYPE_COLLECTION);
  if (!Collection)
    return;
  if (PipelineTracer::id(Collection.Get(), L"Hit"))
    P.fail("the collection exports Hit under its old name");
  Subobjects WS;
  WS.collection(Collection.Get());
  WS.configs(20, 8, 31);
  WS.global(T.Global.Get());
  auto Whole = T.create(WS);
  Subobjects RS;
  RS.collection(
      Collection.Get(),
      {{L"RayGen", nullptr}, {L"Miss", nullptr}, {L"PipeTri", L"CollTri"}});
  RS.configs(20, 8, 31);
  RS.global(T.Global.Get());
  auto Renamed = T.create(RS);
  if (!Whole || !Renamed)
    return;
  // Stock keeps an export's identifier from its collection, also under a
  // renamed import.
  if (!sameIdentifier(PipelineTracer::id(Collection.Get(), L"CollTri"),
                      PipelineTracer::id(Whole.Get(), L"CollTri")))
    P.fail("identifier changes from collection to pipeline");
  if (!sameIdentifier(PipelineTracer::id(Collection.Get(), L"CollTri"),
                      PipelineTracer::id(Renamed.Get(), L"PipeTri")))
    P.fail("identifier changes under a renamed import");
  if (PipelineTracer::id(Renamed.Get(), L"CollTri"))
    P.fail("the renamed import keeps its collection name");
  for (auto [Name, Pipeline, Group] :
       {std::tuple{"whole", Whole.Get(), L"CollTri"},
        std::tuple{"renamed", Renamed.Get(), L"PipeTri"}}) {
    P.Case = std::string("objects collection dispatch ") + Name;
    ShaderTables Tables;
    Tables.RayGen = PipelineTracer::id(Pipeline, L"RayGen");
    Tables.Miss.Ids = {PipelineTracer::id(Pipeline, L"Miss")};
    Tables.Hit.Ids = {PipelineTracer::id(Pipeline, Group)};
    Tables.Hit.Stride = 0;
    RayParams C;
    auto R = T.run(Pipeline, Tables, C);
    expectQuadHit(P, R, TagHit, 0);
    C.X = -5;
    expectMiss(P, T.run(Pipeline, Tables, C), TagMiss);
  }

  // C6 and C7: collections that depend on the pipeline and that the
  // pipeline depends on. Outer's hit group names shaders it does not have
  // (ALLOW_LOCAL_DEPENDENCIES_ON_EXTERNAL_DEFINITIONS); Inner exports Hit2
  // for a pipeline hit group (ALLOW_EXTERNAL_DEPENDENCIES_ON_LOCAL_
  // DEFINITIONS). The pipeline supplies Hit and AnyCount, defines PipeTri2
  // over Inner's Hit2 and names node mask 1.
  P.Case = "objects collection dependencies";
  Subobjects OS;
  OS.library(T.Lib, {{L"RayGen", nullptr}, {L"Miss", nullptr}});
  OS.hitGroup(L"ExtTri", D3D12_HIT_GROUP_TYPE_TRIANGLES, L"AnyCount", L"Hit");
  OS.configs(20, 8, 31);
  OS.global(T.Global.Get());
  OS.flags(
      D3D12_STATE_OBJECT_FLAG_ALLOW_LOCAL_DEPENDENCIES_ON_EXTERNAL_DEFINITIONS);
  auto Outer = T.create(OS, D3D12_STATE_OBJECT_TYPE_COLLECTION);
  Subobjects IS;
  IS.library(T.Lib, {{L"Hit2", nullptr}});
  IS.configs(20, 8, 31);
  IS.global(T.Global.Get());
  IS.flags(
      D3D12_STATE_OBJECT_FLAG_ALLOW_EXTERNAL_DEPENDENCIES_ON_LOCAL_DEFINITIONS);
  auto Inner = T.create(IS, D3D12_STATE_OBJECT_TYPE_COLLECTION);
  if (!Outer || !Inner)
    return;
  if (PipelineTracer::id(Outer.Get(), L"ExtTri"))
    P.fail("a collection reports an identifier for an unresolved hit group");
  Subobjects DS;
  DS.collection(Outer.Get());
  DS.collection(Inner.Get());
  DS.library(T.Lib, {{L"Hit", nullptr}, {L"AnyCount", nullptr}});
  DS.hitGroup(L"PipeTri2", D3D12_HIT_GROUP_TYPE_TRIANGLES, nullptr, L"Hit2");
  DS.configs(20, 8, 31);
  DS.global(T.Global.Get());
  DS.nodeMask(1);
  auto Resolved = T.create(DS);
  if (!Resolved)
    return;
  {
    ShaderTables Tables;
    Tables.RayGen = PipelineTracer::id(Resolved.Get(), L"RayGen");
    Tables.Miss.Ids = {PipelineTracer::id(Resolved.Get(), L"Miss")};
    Tables.Hit.Ids = {nullptr, nullptr,
                      PipelineTracer::id(Resolved.Get(), L"ExtTri"),
                      PipelineTracer::id(Resolved.Get(), L"PipeTri2")};
    if (!Tables.Hit.Ids[2] || !Tables.Hit.Ids[3])
      return P.fail("no identifier for a resolved hit group");
    RayParams C;
    expectQuadHit(P, T.run(Resolved.Get(), Tables, C), TagHit2, 0);
    C.Multiplier = 0;
    auto R = T.run(Resolved.Get(), Tables, C);
    expectQuadHit(P, R, TagHit, 0);
    expectWord(P, "any-hit calls", R, RAnyHits, 0);
    C = {};
    C.X = -5;
    expectMiss(P, T.run(Resolved.Get(), Tables, C), TagMiss);
  }

  // C7: a library function that another library defines. ExtHit (ExtCall
  // library) tags its hit ExtTag(1), which the ExtHelper library exports.
  P.Case = "objects library function";
  D3D12_SHADER_BYTECODE ExtCall{}, ExtHelper{};
  if (T.shader(L"ExtCall65LIB", ExtCall) &&
      T.shader(L"ExtHelper65LIB", ExtHelper)) {
    Subobjects FS;
    FS.library(
        ExtCall,
        {{L"RayGen", nullptr}, {L"Miss", nullptr}, {L"ExtHit", nullptr}});
    FS.library(ExtHelper, {{L"ExtTag", nullptr}});
    FS.hitGroup(L"ExtGroup", D3D12_HIT_GROUP_TYPE_TRIANGLES, nullptr,
                L"ExtHit");
    FS.configs(20, 8, 31);
    FS.global(T.Global.Get());
    if (auto Linked = T.create(FS)) {
      ShaderTables Tables;
      Tables.RayGen = PipelineTracer::id(Linked.Get(), L"RayGen");
      Tables.Miss.Ids = {PipelineTracer::id(Linked.Get(), L"Miss")};
      Tables.Hit.Ids = {PipelineTracer::id(Linked.Get(), L"ExtGroup")};
      Tables.Hit.Stride = 0;
      RayParams C;
      expectQuadHit(P, T.run(Linked.Get(), Tables, C), 41, 0);
    }

    // A collection whose closest hit calls a function that only the
    // importing pipeline's library defines: stock creates the collection
    // but refuses the pipeline.
    P.Case = "objects collection function";
    Subobjects PC;
    PC.library(ExtCall, {{L"ExtHit", nullptr}});
    PC.configs(20, 8, 31);
    PC.global(T.Global.Get());
    PC.flags(
        D3D12_STATE_OBJECT_FLAG_ALLOW_LOCAL_DEPENDENCIES_ON_EXTERNAL_DEFINITIONS);
    if (auto Pending = T.create(PC, D3D12_STATE_OBJECT_TYPE_COLLECTION)) {
      P.Case = "objects collection function import";
      Subobjects PS;
      PS.collection(Pending.Get());
      PS.library(
          ExtHelper,
          {{L"RayGen", nullptr}, {L"Miss", nullptr}, {L"ExtTag", nullptr}});
      PS.hitGroup(L"ExtGroup", D3D12_HIT_GROUP_TYPE_TRIANGLES, nullptr,
                  L"ExtHit");
      PS.configs(20, 8, 31);
      PS.global(T.Global.Get());
      auto Desc = PS.desc(D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE);
      ComPtr<ID3D12StateObject> Linked;
      HRESULT Hr = T.Device7->CreateStateObject(&Desc, IID_PPV_ARGS(&Linked));
      if (Hr != E_INVALIDARG)
        P.fail("CreateStateObject did not refuse with E_INVALIDARG");
      P.ok("Device health", P.Device->GetDeviceRemovedReason());
    }
    // A collection that defines the function a pipeline library calls.
    P.Case = "objects collection function provider";
    Subobjects PV;
    PV.library(ExtHelper, {{L"ExtTag", nullptr}, {L"Miss", nullptr}});
    PV.configs(20, 8, 31);
    PV.global(T.Global.Get());
    PV.flags(
        D3D12_STATE_OBJECT_FLAG_ALLOW_EXTERNAL_DEPENDENCIES_ON_LOCAL_DEFINITIONS);
    if (auto Provider = T.create(PV, D3D12_STATE_OBJECT_TYPE_COLLECTION)) {
      Subobjects PS;
      PS.collection(Provider.Get());
      PS.library(ExtCall, {{L"RayGen", nullptr}, {L"ExtHit", nullptr}});
      PS.hitGroup(L"ExtGroup", D3D12_HIT_GROUP_TYPE_TRIANGLES, nullptr,
                  L"ExtHit");
      PS.configs(20, 8, 31);
      PS.global(T.Global.Get());
      if (auto Linked = T.create(PS)) {
        ShaderTables Tables;
        Tables.RayGen = PipelineTracer::id(Linked.Get(), L"RayGen");
        Tables.Miss.Ids = {PipelineTracer::id(Linked.Get(), L"Miss")};
        Tables.Hit.Ids = {PipelineTracer::id(Linked.Get(), L"ExtGroup")};
        Tables.Hit.Stride = 0;
        RayParams C;
        expectQuadHit(P, T.run(Linked.Get(), Tables, C), 41, 0);
      }
    }
  }

  // C8: AddToStateObject grows a pipeline that allows additions; the child
  // has every export of both and outlives its parent.
  P.Case = "objects AddToStateObject";
  Subobjects BS;
  BS.library(T.Lib, {{L"RayGen", nullptr},
                     {L"Hit", nullptr},
                     {L"AnyCount", nullptr},
                     {L"Miss", nullptr}});
  BS.hitGroup(L"TriGroup", D3D12_HIT_GROUP_TYPE_TRIANGLES, L"AnyCount", L"Hit");
  BS.configs(20, 8, 31);
  BS.global(T.Global.Get());
  BS.flags(D3D12_STATE_OBJECT_FLAG_ALLOW_STATE_OBJECT_ADDITIONS);
  auto Base = T.create(BS);
  Subobjects AS2;
  AS2.library(T.Lib, {{L"Hit2", nullptr}, {L"Miss2", nullptr}});
  AS2.hitGroup(L"TriGroup2", D3D12_HIT_GROUP_TYPE_TRIANGLES, nullptr, L"Hit2");
  AS2.configs(20, 8, 31);
  AS2.global(T.Global.Get());
  AS2.flags(D3D12_STATE_OBJECT_FLAG_ALLOW_STATE_OBJECT_ADDITIONS);
  auto AddDesc = AS2.desc(D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE);
  ComPtr<ID3D12StateObject> Child;
  if (!Base || !P.ok("AddToStateObject",
                     T.Device7->AddToStateObject(&AddDesc, Base.Get(),
                                                 IID_PPV_ARGS(&Child))))
    return;
  if (PipelineTracer::id(Base.Get(), L"TriGroup2"))
    P.fail("the parent sees the child's hit group");
  bool Stable = true;
  for (const wchar_t *Name : {L"RayGen", L"Miss", L"TriGroup"})
    Stable &= sameIdentifier(PipelineTracer::id(Base.Get(), Name),
                             PipelineTracer::id(Child.Get(), Name));
  if (!Stable)
    P.fail("AddToStateObject changes the parent's identifiers");
  ShaderTables Grown;
  Grown.RayGen = PipelineTracer::id(Child.Get(), L"RayGen");
  Grown.Miss.Ids = {PipelineTracer::id(Child.Get(), L"Miss"),
                    PipelineTracer::id(Child.Get(), L"Miss2")};
  Grown.Hit.Ids = {nullptr, nullptr,
                   PipelineTracer::id(Child.Get(), L"TriGroup"),
                   PipelineTracer::id(Child.Get(), L"TriGroup2")};
  for (bool ParentAlive : {true, false}) {
    P.Case = std::string("objects AddToStateObject dispatch") +
             (ParentAlive ? "" : " after releasing the parent");
    RayParams C;
    expectQuadHit(P, T.run(Child.Get(), Grown, C), TagHit2, 0);
    C.Multiplier = 0;
    expectQuadHit(P, T.run(Child.Get(), Grown, C), TagHit, 0);
    C.X = -5;
    C.MissIndex = 1;
    expectMiss(P, T.run(Child.Get(), Grown, C), TagMiss2);
    if (ParentAlive) {
      // The parent dispatches its own exports.
      ShaderTables Parent = Grown;
      Parent.Miss.Ids = {PipelineTracer::id(Base.Get(), L"Miss")};
      Parent.Hit.Ids = {PipelineTracer::id(Base.Get(), L"TriGroup")};
      Parent.Hit.Stride = 0;
      RayParams D;
      expectQuadHit(P, T.run(Base.Get(), Parent, D), TagHit, 0);
      Base.Reset();
    }
  }

  // C4: pipeline config1 skip flags join every TraceRay's flags.
  P.Case = "objects pipeline config1 SKIP_TRIANGLES";
  auto Skip = T.standardPipeline(
      T.Lib, D3D12_RAYTRACING_PIPELINE_FLAG_SKIP_TRIANGLES, true);
  if (Skip) {
    auto Tables = PipelineTracer::standardTables(Skip.Get());
    RayParams C;
    auto R = T.run(Skip.Get(), Tables, C);
    expectMiss(P, R, TagMiss);
    expectWord(P, "miss RayFlags", R, RMissFlags, SkipTriangles);
    C.X = 4.5f;
    C.Y = 0.5f;
    R = T.run(Skip.Get(), Tables, C);
    expectWord(P, "procedural tag", R, RTag, TagProcHit);
    expectWord(P, "procedural RayFlags", R, RRayFlags, SkipTriangles);
  }
  P.Case = "objects pipeline config1 SKIP_PROCEDURAL_PRIMITIVES";
  Skip = T.standardPipeline(
      T.Lib, D3D12_RAYTRACING_PIPELINE_FLAG_SKIP_PROCEDURAL_PRIMITIVES, true);
  if (Skip) {
    auto Tables = PipelineTracer::standardTables(Skip.Get());
    RayParams C;
    C.X = 4.5f;
    C.Y = 0.5f;
    expectMiss(P, T.run(Skip.Get(), Tables, C), TagMiss);
    C = {};
    auto R = T.run(Skip.Get(), Tables, C);
    expectQuadHit(P, R, TagHit2, SkipProcedural);
  }

  // G2: attributes past 32 bytes and recursion past 31 are refused.
  struct Refusal {
    const char *Name;
    UINT Attributes, Depth;
  };
  for (const auto &Case : {Refusal{"attribute size 36", 36, 31},
                           Refusal{"recursion depth 32", 8, 32}}) {
    P.Case = std::string("objects refuse ") + Case.Name;
    Subobjects S;
    T.standard(S, T.Lib);
    S.configs(20, Case.Attributes, Case.Depth);
    S.global(T.Global.Get());
    auto Desc = S.desc(D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE);
    ComPtr<ID3D12StateObject> Refused;
    HRESULT Hr = T.Device7->CreateStateObject(&Desc, IID_PPV_ARGS(&Refused));
    if (SUCCEEDED(Hr))
      P.fail("CreateStateObject succeeded");
    P.ok("Device health", P.Device->GetDeviceRemovedReason());
  }
  // The largest attribute size is accepted.
  P.Case = "objects attribute size 32";
  Subobjects Max;
  T.standard(Max, T.Lib);
  Max.configs(20, 32, 31);
  Max.global(T.Global.Get());
  T.create(Max);

  // C5: local root arguments. LocalGen, LocalMiss and LocalHit (through
  // the triangle hit group LocalGroup) take root constant b1 and root SRV
  // t1 from their shader records (constant at +0, SRV address at +8), and
  // write LocalValue + LocalWords[1]. Two hit records share LocalGroup with
  // different arguments; the other hit records need none.
  P.Case = "objects local root signature";
  Subobjects WithLocal;
  T.standard(WithLocal, T.Lib);
  WithLocal.library(T.Lib, {{L"LocalGen", nullptr},
                            {L"LocalHit", nullptr},
                            {L"LocalMiss", nullptr}});
  WithLocal.hitGroup(L"LocalGroup", D3D12_HIT_GROUP_TYPE_TRIANGLES, nullptr,
                     L"LocalHit");
  WithLocal.associate(WithLocal.local(T.Local.Get()),
                      {L"LocalGen", L"LocalMiss", L"LocalHit"});
  WithLocal.configs(20, 8, 31);
  WithLocal.global(T.Global.Get());
  auto LocalObject = T.create(WithLocal);
  if (!LocalObject)
    return;
  std::uint32_t Words[] = {0, 1000, 2000, 3000, 4000};
  UINT64 WordsVA = P.upload(Words, sizeof(Words));
  auto LocalArgs = [](UINT Value, UINT64 Address) {
    Bytes Args(16);
    std::memcpy(Args.data(), &Value, sizeof(Value));
    std::memcpy(Args.data() + 8, &Address, sizeof(Address));
    return Args;
  };
  ShaderTables Local;
  Local.RayGen = PipelineTracer::id(LocalObject.Get(), L"LocalGen");
  Local.RayGenArguments = LocalArgs(7, WordsVA);
  Local.Miss.Ids = {PipelineTracer::id(LocalObject.Get(), L"LocalMiss")};
  Local.Miss.Arguments = {LocalArgs(11, WordsVA + 12)};
  const void *LocalGroup = PipelineTracer::id(LocalObject.Get(), L"LocalGroup");
  Local.Hit.Ids = {PipelineTracer::id(LocalObject.Get(), L"ProcGroup"),
                   PipelineTracer::id(LocalObject.Get(), L"ProcGroup2"),
                   LocalGroup, LocalGroup};
  Local.Hit.Arguments = {Bytes(), Bytes(), LocalArgs(9, WordsVA + 8),
                         LocalArgs(5, WordsVA + 4)};
  if (!Local.RayGen || !Local.Miss.Ids[0] || !LocalGroup)
    return P.fail("no identifier for a Local export");
  // Ray 0 hits geometry 1 of instance 1 (record 3); ray 1 misses.
  RayParams LocalParams;
  LocalParams.Step = 100;
  auto R = T.run(LocalObject.Get(), Local, LocalParams, 2);
  for (UINT Ray = 0; Ray < 2; ++Ray)
    expectWord(P, "LocalGen value", recordAt(R, Ray), RLocal, 7 + 1000);
  expectWord(P, "LocalHit tag (record 3)", recordAt(R, 0), RTag,
             200 + 5 + 2000);
  expectWord(P, "LocalMiss tag", recordAt(R, 1), RTag, 300 + 11 + 4000);
  // A zero geometry multiplier selects record 2: same group, other args.
  LocalParams.Multiplier = 0;
  R = T.run(LocalObject.Get(), Local, LocalParams);
  expectWord(P, "LocalHit tag (record 2)", recordAt(R, 0), RTag,
             200 + 9 + 3000);
  // Compute lists and bundles bind the same local arguments.
  for (auto Kind : {ListKind::Compute, ListKind::Bundle}) {
    R = T.run(LocalObject.Get(), Local, LocalParams, 1, 1, 1, Kind);
    expectWord(P, "LocalHit tag (list kind)", recordAt(R, 0), RTag,
               200 + 9 + 3000);
    expectWord(P, "LocalGen value (list kind)", recordAt(R, 0), RLocal,
               7 + 1000);
  }
  P.ok("Device health", P.Device->GetDeviceRemovedReason());
}

//===----------------------------------------------------------------------===//
// rt-corpus: rendered ray tracing scenes compared with stock golden hashes
// (row H2).
//===----------------------------------------------------------------------===//

constexpr UINT CorpusWidth = 40, CorpusHeight = 30;
constexpr UINT CorpusPixels = CorpusWidth * CorpusHeight;
constexpr UINT CorpusMirrorId = 4, CorpusMaxDepth = 2;

// The corpus BLAS: a 2 x 2 grid of unit quads in z = 0 (eight opaque
// triangles) as geometry 0 and the unit quad at (0.5, 0.5, -0.5) as
// non-opaque geometry 1, which the alpha test cuts into stripes. Lift moves
// every grid vertex with an odd x + y to z = -Lift (refit).
struct CorpusGeometry {
  std::array<D3D12_RAYTRACING_GEOMETRY_DESC, 2> Descs{};
};

CorpusGeometry corpusGeometry(Probe &P, float Lift) {
  std::vector<float> Grid, Alpha;
  for (UINT Y = 0; Y < 2; ++Y)
    for (UINT X = 0; X < 2; ++X)
      for (const auto &V : QuadTriangles) {
        float GX = X + V[0], GY = Y + V[1];
        bool Odd = (int(GX) + int(GY)) & 1;
        Grid.insert(Grid.end(), {GX, GY, Odd ? -Lift : 0.0f});
      }
  for (const auto &V : QuadTriangles)
    Alpha.insert(Alpha.end(), {V[0] + 0.5f, V[1] + 0.5f, -0.5f});
  CorpusGeometry G;
  auto Fill = [&](D3D12_RAYTRACING_GEOMETRY_DESC &D,
                  const std::vector<float> &Vertices) {
    D.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
    D.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
    D.Triangles.VertexCount = UINT(Vertices.size() / 3);
    D.Triangles.VertexBuffer.StartAddress =
        P.upload(Vertices.data(), Vertices.size() * sizeof(float));
    D.Triangles.VertexBuffer.StrideInBytes = 12;
  };
  Fill(G.Descs[0], Grid);
  G.Descs[0].Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
  Fill(G.Descs[1], Alpha);
  G.Descs[1].Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_NONE;
  return G;
}

// The corpus TLAS instances: the grid BLAS twice (IDs 1 and 2, the second
// rotated, scaled and moved Shift along x), the sphere BLAS (ID 3, hit
// group 2) and the Mirror grid BLAS (Grid by default) scaled into a floor
// at y = -2 (ID 4, the mirror, hit groups 3 and 4).
std::array<D3D12_RAYTRACING_INSTANCE_DESC, 4>
corpusInstances(UINT64 Grid, UINT64 Spheres, float Shift, UINT64 Mirror = 0) {
  std::array<D3D12_RAYTRACING_INSTANCE_DESC, 4> I{};
  I[0] = instance(Grid, 1, -2.5f);
  I[0].Transform[1][3] = -1;
  I[0].Transform[2][3] = 3;
  I[1] = instance(Grid, 2, 0.5f + Shift);
  const float Turned[3][4] = {
      {0.7f, 0.2f, 0, 0.5f + Shift}, {-0.2f, 0.7f, 0, -0.5f}, {0, 0, 1, 4}};
  std::memcpy(I[1].Transform, Turned, sizeof(Turned));
  I[2] = instance(Spheres, 3, -5);
  I[2].Transform[1][3] = 1.2f;
  I[2].Transform[2][3] = 3.5f;
  I[2].InstanceContributionToHitGroupIndex = 2;
  I[3] = instance(Mirror ? Mirror : Grid, CorpusMirrorId, 0);
  const float Floor[3][4] = {{4, 0, 0, -4}, {0, 0, 1, -2}, {0, 4, 0, 2}};
  std::memcpy(I[3].Transform, Floor, sizeof(Floor));
  I[3].InstanceContributionToHitGroupIndex = 3;
  return I;
}

struct CorpusRenderer {
  enum Path { Pipeline, ComputeQuery, PixelQuery };
  Probe &P;
  ComPtr<ID3D12RootSignature> Root;
  ComPtr<ID3D12StateObject> Object;
  ComPtr<ID3D12PipelineState> Compute, Graphics;
  ComPtr<ID3D12Resource> Output, Zero, Tables;
  D3D12_DISPATCH_RAYS_DESC Rays{};
  std::deque<Bytes> Blobs;
  bool Ready = false;

  bool shader(const wchar_t *Name, D3D12_SHADER_BYTECODE &Out) {
    std::wstring File = P.Prefix + L"-" + Name + L".dxil";
    FILE *Input = nullptr;
    if (_wfopen_s(&Input, File.c_str(), L"rb") || !Input) {
      P.fail("open %ls failed", File.c_str());
      return false;
    }
    Bytes Data;
    unsigned char Chunk[4096];
    size_t Read;
    while ((Read = std::fread(Chunk, 1, sizeof(Chunk), Input)) != 0)
      Data.insert(Data.end(), Chunk, Chunk + Read);
    std::fclose(Input);
    Blobs.push_back(std::move(Data));
    Out = {Blobs.back().data(), Blobs.back().size()};
    return !Blobs.back().empty();
  }

  explicit CorpusRenderer(Probe &P) : P(P) {
    P.Case = "corpus setup";
    // One root signature serves the ray pipeline (as its global root
    // signature), the compute query and the pixel query.
    D3D12_ROOT_PARAMETER Params[3]{};
    Params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    Params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    Params[1].Constants.Num32BitValues = 4;
    Params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    D3D12_ROOT_SIGNATURE_DESC Desc{3, Params};
    ComPtr<ID3DBlob> Blob, Error;
    D3D12_SHADER_BYTECODE Lib{}, CS{}, VS{}, PS{};
    if (!P.ok("D3D12SerializeRootSignature",
              D3D12SerializeRootSignature(&Desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                          &Blob, &Error)) ||
        !P.ok("CreateRootSignature",
              P.Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                            Blob->GetBufferSize(),
                                            IID_PPV_ARGS(&Root))) ||
        !shader(L"Corpus65LIB", Lib) || !shader(L"QueryCS", CS) ||
        !shader(L"FullVS", VS) || !shader(L"QueryPS", PS))
      return;

    Subobjects S;
    S.library(Lib, {{L"RayGen", nullptr},
                    {L"Miss", nullptr},
                    {L"Sky", nullptr},
                    {L"Tint", nullptr},
                    {L"TriHit", nullptr},
                    {L"AlphaAny", nullptr},
                    {L"Sphere", nullptr},
                    {L"SphereHit", nullptr},
                    {L"MirrorHit", nullptr}});
    S.hitGroup(L"TriGroup", D3D12_HIT_GROUP_TYPE_TRIANGLES, nullptr, L"TriHit");
    S.hitGroup(L"AlphaGroup", D3D12_HIT_GROUP_TYPE_TRIANGLES, L"AlphaAny",
               L"TriHit");
    S.hitGroup(L"SphereGroup", D3D12_HIT_GROUP_TYPE_PROCEDURAL_PRIMITIVE,
               nullptr, L"SphereHit", L"Sphere");
    S.hitGroup(L"MirrorGroup", D3D12_HIT_GROUP_TYPE_TRIANGLES, nullptr,
               L"MirrorHit");
    // An 8-byte payload, the spheres' 12-byte normal and the camera ray
    // plus one reflection.
    S.configs(8, 12, CorpusMaxDepth);
    S.global(Root.Get());
    auto ObjectDesc = S.desc(D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE);
    if (!P.ok("CreateStateObject",
              P.Device->CreateStateObject(&ObjectDesc, IID_PPV_ARGS(&Object))))
      return;

    D3D12_COMPUTE_PIPELINE_STATE_DESC ComputeDesc{Root.Get(), CS};
    if (!P.ok("CreateComputePipelineState",
              P.Device->CreateComputePipelineState(&ComputeDesc,
                                                   IID_PPV_ARGS(&Compute))))
      return;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC GraphicsDesc{};
    GraphicsDesc.pRootSignature = Root.Get();
    GraphicsDesc.VS = VS;
    GraphicsDesc.PS = PS;
    GraphicsDesc.SampleMask = UINT_MAX;
    GraphicsDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    GraphicsDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    GraphicsDesc.RasterizerState.DepthClipEnable = TRUE;
    GraphicsDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    GraphicsDesc.SampleDesc = {1, 0};
    if (!P.ok("CreateGraphicsPipelineState",
              P.Device->CreateGraphicsPipelineState(&GraphicsDesc,
                                                    IID_PPV_ARGS(&Graphics))))
      return;

    // Ray generation; miss Miss; hit groups TriGroup, AlphaGroup,
    // SphereGroup, MirrorGroup and AlphaGroup (the floor's geometry 1);
    // callables Sky and Tint.
    ComPtr<ID3D12StateObjectProperties> Properties;
    if (!P.ok("ID3D12StateObjectProperties", Object.As(&Properties)))
      return;
    const std::initializer_list<const wchar_t *> Records[] = {
        {L"RayGen"},
        {L"Miss"},
        {L"TriGroup", L"AlphaGroup", L"SphereGroup", L"MirrorGroup",
         L"AlphaGroup"},
        {L"Sky", L"Tint"}};
    Bytes Data(4 * TableSpan);
    for (UINT T = 0; T < 4; ++T) {
      UINT R = 0;
      for (const wchar_t *Name : Records[T]) {
        const void *Id = Properties->GetShaderIdentifier(Name);
        if (!P.expect(Id != nullptr, "corpus export has no identifier"))
          return;
        std::memcpy(Data.data() + T * TableSpan + R++ * IdentifierSize, Id,
                    IdentifierSize);
      }
    }
    UINT64 Base = P.upload(Data);
    Rays.RayGenerationShaderRecord = {Base, IdentifierSize};
    Rays.MissShaderTable = {Base + TableSpan, IdentifierSize, IdentifierSize};
    Rays.HitGroupTable = {Base + 2 * TableSpan, 5 * IdentifierSize,
                          IdentifierSize};
    Rays.CallableShaderTable = {Base + 3 * TableSpan, 2 * IdentifierSize,
                                IdentifierSize};
    Rays.Width = CorpusWidth;
    Rays.Height = CorpusHeight;
    Rays.Depth = 1;

    Output = P.buffer(D3D12_HEAP_TYPE_DEFAULT, CorpusPixels * 4,
                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Bytes Zeros(CorpusPixels * 4);
    Zero =
        P.buffer(D3D12_HEAP_TYPE_UPLOAD, Zeros.size(), D3D12_RESOURCE_FLAG_NONE,
                 D3D12_RESOURCE_STATE_GENERIC_READ);
    void *Mapped = nullptr;
    if (!Output || !Zero || !P.ok("Map zeros", Zero->Map(0, nullptr, &Mapped)))
      return;
    std::memset(Mapped, 0, Zeros.size());
    Zero->Unmap(0, nullptr);
    Ready = true;
  }

  // Render the camera over Scene along Path; returns one word per pixel.
  std::vector<std::uint32_t> render(UINT64 Scene, Path Along) {
    std::vector<std::uint32_t> Pixels(CorpusPixels, 0);
    if (!Ready)
      return Pixels;
    const std::uint32_t Constants[4] = {CorpusWidth, CorpusHeight,
                                        CorpusMaxDepth, CorpusMirrorId};
    P.begin(Along == ComputeQuery);
    auto *L = P.Current;
    P.transition(Output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                 D3D12_RESOURCE_STATE_COPY_DEST);
    L->CopyBufferRegion(Output.Get(), 0, Zero.Get(), 0, CorpusPixels * 4);
    P.transition(Output.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (Along == PixelQuery) {
      L->SetGraphicsRootSignature(Root.Get());
      L->SetPipelineState(Graphics.Get());
      L->SetGraphicsRootShaderResourceView(0, Scene);
      L->SetGraphicsRoot32BitConstants(1, 4, Constants, 0);
      L->SetGraphicsRootUnorderedAccessView(2, Output->GetGPUVirtualAddress());
      D3D12_VIEWPORT Viewport{0, 0, CorpusWidth, CorpusHeight, 0, 1};
      D3D12_RECT Scissor{0, 0, CorpusWidth, CorpusHeight};
      L->RSSetViewports(1, &Viewport);
      L->RSSetScissorRects(1, &Scissor);
      L->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      L->DrawInstanced(3, 1, 0, 0);
    } else {
      L->SetComputeRootSignature(Root.Get());
      L->SetComputeRootShaderResourceView(0, Scene);
      L->SetComputeRoot32BitConstants(1, 4, Constants, 0);
      L->SetComputeRootUnorderedAccessView(2, Output->GetGPUVirtualAddress());
      if (Along == Pipeline) {
        L->SetPipelineState1(Object.Get());
        L->DispatchRays(&Rays);
      } else {
        L->SetPipelineState(Compute.Get());
        L->Dispatch((CorpusWidth + 7) / 8, (CorpusHeight + 7) / 8, 1);
      }
    }
    if (!P.submit())
      return Pixels;
    Bytes Data = P.readUAV(Output.Get(), CorpusPixels * 4);
    std::memcpy(Pixels.data(), Data.data(), CorpusPixels * 4);
    return Pixels;
  }
};

std::uint64_t fnv1a(const std::vector<std::uint32_t> &Words) {
  std::uint64_t Hash = 0xcbf29ce484222325ull;
  for (std::uint32_t W : Words)
    for (UINT B = 0; B < 4; ++B)
      Hash = (Hash ^ ((W >> (8 * B)) & 0xFF)) * 0x100000001b3ull;
  return Hash;
}

struct CorpusGolden {
  const char *Scene;
  std::uint64_t Hash;
};

// Captured from stock WARP. Every path and every rebuilt form of the scene
// renders the same image.
const CorpusGolden CorpusGoldens[] = {
    {"scene", 0x434120b56fd8aac4ull},
    {"refit", 0xeed6bbe321bf52f2ull},
};

// Check one image: every pixel written with a known kind, every kind
// present, enough distinct pixels, and the hash against the stock golden.
void checkCorpusImage(Probe &P, const char *Scene,
                      const std::vector<std::uint32_t> &Pixels,
                      const char *Golden) {
  P.Case = std::string("corpus ") + Scene;
  UINT Kinds[6] = {};
  for (std::uint32_t Pixel : Pixels) {
    UINT Kind = Pixel >> 24;
    if (Kind < 1 || Kind > 5) {
      P.fail("pixel of unknown kind 0x%08x", Pixel);
      return;
    }
    ++Kinds[Kind];
  }
  for (UINT Kind = 1; Kind <= 5; ++Kind)
    if (Kinds[Kind] < 4)
      P.fail("%u pixels of kind %u, expected at least 4", Kinds[Kind], Kind);
  std::vector<std::uint32_t> Sorted = Pixels;
  std::sort(Sorted.begin(), Sorted.end());
  size_t Distinct = std::unique(Sorted.begin(), Sorted.end()) - Sorted.begin();
  if (Distinct < 64)
    P.fail("%zu distinct pixels, expected at least 64", Distinct);
  std::uint64_t Hash = fnv1a(Pixels);
  std::uint64_t Want = 0;
  for (const auto &G : CorpusGoldens)
    if (std::strcmp(G.Scene, Golden) == 0)
      Want = G.Hash;
  if (Hash != Want) {
    P.fail("hash 0x%016llx, expected 0x%016llx",
           static_cast<unsigned long long>(Hash),
           static_cast<unsigned long long>(Want));
    std::printf("    {\"%s\", 0x%016llxull},\n", Golden,
                static_cast<unsigned long long>(Hash));
  } else {
    std::printf("Ray tracing corpus %s: %zu distinct pixels, kinds "
                "%u/%u/%u/%u/%u, matches stock\n",
                Scene, Distinct, Kinds[1], Kinds[2], Kinds[3], Kinds[4],
                Kinds[5]);
  }
}

// Scenes: the pipeline and both inline-query paths over the same TLAS;
// the scene rebuilt from compacted and from deserialized (retargeted)
// structures, which must render like the original; and the scene refitted
// in place.
void exerciseCorpus(Probe &P) {
  CorpusRenderer R(P);
  if (!R.Ready)
    return;
  P.Case = "corpus scene";
  constexpr auto Compaction =
      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION;
  auto Geometry = corpusGeometry(P, 0);
  AS Grid = P.build(bottom(Geometry.Descs.data(), 2, Compaction), 0);
  auto Boxes = aabbs(P, 3, 32);
  AS Spheres = P.build(bottom(&Boxes, 1, Compaction), 0);
  auto Instances = corpusInstances(Grid.VA, Spheres.VA, 0);
  AS TLAS = P.build(top(P.upload(Instances.data(), sizeof(Instances)), 4,
                        D3D12_ELEMENTS_LAYOUT_ARRAY, Compaction),
                    4);
  if (FAILED(P.Result))
    return;
  auto Image = R.render(TLAS.VA, CorpusRenderer::Pipeline);
  checkCorpusImage(P, "pipeline", Image, "scene");
  auto Query = R.render(TLAS.VA, CorpusRenderer::ComputeQuery);
  checkCorpusImage(P, "query compute", Query, "scene");
  checkCorpusImage(P, "query pixel",
                   R.render(TLAS.VA, CorpusRenderer::PixelQuery), "scene");

  // Compaction: compact both BLASes, build a TLAS over them and compact it.
  P.Case = "corpus compaction";
  AS SmallGrid =
      cloneInto(P, Grid, Grid.Info.Compacted,
                D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT);
  AS SmallSpheres =
      cloneInto(P, Spheres, Spheres.Info.Compacted,
                D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT);
  auto SmallInstances = corpusInstances(SmallGrid.VA, SmallSpheres.VA, 0);
  AS SmallTop =
      P.build(top(P.upload(SmallInstances.data(), sizeof(SmallInstances)), 4,
                  D3D12_ELEMENTS_LAYOUT_ARRAY, Compaction),
              4);
  AS Compacted =
      cloneInto(P, SmallTop, SmallTop.Info.Compacted,
                D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT);
  checkCorpusImage(P, "compacted",
                   R.render(Compacted.VA, CorpusRenderer::Pipeline), "scene");

  // Serialization: deserialize both BLASes to new addresses, retarget the
  // TLAS's pointer list to them and deserialize it.
  P.Case = "corpus serialization";
  std::vector<std::pair<UINT64, UINT64>> Moved;
  for (const AS *Bottom : {&Grid, &Spheres}) {
    Bytes Data = serialize(P, *Bottom);
    auto Header = checkSerialized(P, *Bottom, Data, {});
    Moved.push_back({Bottom->VA, deserialize(P, Data, Header).VA});
  }
  Bytes Data = serialize(P, TLAS);
  auto Header =
      checkSerialized(P, TLAS, Data, {Grid.VA, Grid.VA, Spheres.VA, Grid.VA});
  if (Header.Pointers != 4 ||
      Data.size() < SerializedHeaderSize + 8 * Header.Pointers)
    return;
  for (UINT64 I = 0; I < Header.Pointers; ++I) {
    UINT64 Pointer;
    std::memcpy(&Pointer, Data.data() + SerializedHeaderSize + 8 * I, 8);
    for (const auto &[From, To] : Moved)
      if (Pointer == From)
        Pointer = To;
    std::memcpy(Data.data() + SerializedHeaderSize + 8 * I, &Pointer, 8);
  }
  AS Restored = deserialize(P, Data, Header);
  checkCorpusImage(P, "deserialized",
                   R.render(Restored.VA, CorpusRenderer::Pipeline), "scene");

  // Refit: an updatable copy of the scene renders like the original, then
  // its grid is lifted and its second instance moved by in-place updates.
  // The mirror keeps the flat grid: stock WARP commits a reflection ray's
  // hit on the lifted grid it starts on at t ~ 0, below the ray's TMin
  // (W5-D4 in feme/docs/WARPRoadmap.md).
  P.Case = "corpus refit";
  constexpr auto Update =
      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
  AS Live = P.build(bottom(Geometry.Descs.data(), 2, Update), 0);
  auto LiveInstances = corpusInstances(Live.VA, Spheres.VA, 0, Grid.VA);
  AS LiveTop =
      P.build(top(P.upload(LiveInstances.data(), sizeof(LiveInstances)), 4,
                  D3D12_ELEMENTS_LAYOUT_ARRAY, Update),
              4);
  checkCorpusImage(P, "updatable",
                   R.render(LiveTop.VA, CorpusRenderer::Pipeline), "scene");
  auto Lifted = corpusGeometry(P, 0.4f);
  P.update(bottom(Lifted.Descs.data(), 2, Update), Live, Live);
  auto Shifted = corpusInstances(Live.VA, Spheres.VA, 0.6f, Grid.VA);
  P.update(top(P.upload(Shifted.data(), sizeof(Shifted)), 4,
               D3D12_ELEMENTS_LAYOUT_ARRAY, Update),
           LiveTop, LiveTop);
  checkCorpusImage(P, "refit", R.render(LiveTop.VA, CorpusRenderer::Pipeline),
                   "refit");
  P.ok("Device health", P.Device->GetDeviceRemovedReason());
}

//===----------------------------------------------------------------------===//
// sm610-rt-omm: opacity micromaps (W8 row D3).
//===----------------------------------------------------------------------===//

// The OMM scene: the triangle (0,0,0) (1,0,0) (0,1,0), not opaque, links a
// level 1 4-state OMM whose micro-triangles 0-3 are transparent, opaque,
// unknown-transparent and unknown-opaque. The BLAS allows DISABLE_OMMS and
// the TLAS holds it three times: mask 1 without flags, mask 2 with
// FORCE_OMM_2_STATE and mask 4 with DISABLE_OMMS.
struct OmmScene {
  AS Array, BLAS, TLAS;
};

OmmScene buildOmmScene(Probe &P) {
  OmmScene S;
  P.Case = "omm array build";
  D3D12_RAYTRACING_OPACITY_MICROMAP_HISTOGRAM_ENTRY Histogram{
      1, 1, D3D12_RAYTRACING_OPACITY_MICROMAP_FORMAT_OC1_4_STATE};
  const std::uint8_t States[4] = {0xe4};
  D3D12_RAYTRACING_OPACITY_MICROMAP_DESC Desc{
      0, 1, D3D12_RAYTRACING_OPACITY_MICROMAP_FORMAT_OC1_4_STATE};
  D3D12_RAYTRACING_OPACITY_MICROMAP_ARRAY_DESC Array{};
  Array.NumOmmHistogramEntries = 1;
  Array.pOmmHistogram = &Histogram;
  Array.InputBuffer = P.upload(States, sizeof(States));
  Array.PerOmmDescs = {P.upload(&Desc, sizeof(Desc)), sizeof(Desc)};
  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS In{};
  In.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_OPACITY_MICROMAP_ARRAY;
  In.NumDescs = 1;
  In.pOpacityMicromapArrayDesc = &Array;
  S.Array = P.build(In, 0);
  P.expect(!S.Array.Prebuild.ScratchDataSizeInBytes,
           "an OMM array build needs no scratch");

  P.Case = "omm blas build";
  const float Vertices[9] = {0, 0, 0, 1, 0, 0, 0, 1, 0};
  const std::uint16_t Index = 0;
  D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC Triangles{};
  Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
  Triangles.VertexCount = 3;
  Triangles.VertexBuffer = {P.upload(Vertices, sizeof(Vertices)), 12};
  D3D12_RAYTRACING_GEOMETRY_OMM_LINKAGE_DESC Linkage{};
  Linkage.OpacityMicromapIndexBuffer = {P.upload(&Index, sizeof(Index)), 2};
  Linkage.OpacityMicromapIndexFormat = DXGI_FORMAT_R16_UINT;
  Linkage.OpacityMicromapArray = S.Array.VA;
  D3D12_RAYTRACING_GEOMETRY_DESC Geometry{};
  Geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_OMM_TRIANGLES;
  Geometry.OmmTriangles = {&Triangles, &Linkage};
  // The serialization postbuild info counts the one OMM block.
  S.BLAS = P.build(
      bottom(
          &Geometry, 1,
          D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_DISABLE_OMMS),
      1);

  P.Case = "omm tlas build";
  D3D12_RAYTRACING_INSTANCE_DESC Instances[3];
  for (UINT I = 0; I < 3; ++I)
    Instances[I] = instance(S.BLAS.VA, I, 0, 1u << I);
  Instances[1].Flags = D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_OMM_2_STATE;
  Instances[2].Flags = D3D12_RAYTRACING_INSTANCE_FLAG_DISABLE_OMMS;
  S.TLAS = P.build(top(P.upload(Instances, sizeof(Instances)), 3), 3);
  report("omm", {&S.Array, &S.BLAS, &S.TLAS});
  return S;
}

// Trace each micro-triangle's centroid through each configuration: TriGroup
// counts any-hit invocations and tags a closest hit 1, Miss tags 100.
void traceOmmScene(Probe &P, PipelineTracer &T, ID3D12StateObject *Object,
                   bool Allow, UINT Configs) {
  static const float Points[4][2] = {{1.0f / 6, 1.0f / 6},
                                     {1.0f / 3, 1.0f / 3},
                                     {2.0f / 3, 1.0f / 6},
                                     {1.0f / 6, 2.0f / 3}};
  auto Tables = PipelineTracer::standardTables(Object);
  for (UINT Config = 0; Config < Configs; ++Config)
    for (UINT Point = 0; Point < 4; ++Point) {
      char Case[64];
      std::snprintf(Case, sizeof(Case), "omm %s config %u point %u",
                    Allow ? "allow" : "plain", Config, Point);
      P.Case = Case;
      RayParams C;
      C.X = Points[Point][0];
      C.Y = Points[Point][1];
      C.Mask = Config < 2 ? 1 : 1u << (Config - 1);
      // RAY_FLAG_FORCE_OPACITY_MICROMAP_2_STATE.
      C.Flags = Config == 1 ? 0x400 : 0;
      C.Contribution = 2;
      auto R = T.run(Object, Tables, C);
      // Without the pipeline flag or with DISABLE_OMMS every point is an
      // any-hit candidate; a 2-state OMM drops the unknown states' low bit.
      bool Omm = Allow && Config != 3;
      bool TwoState = Config == 1 || Config == 2;
      UINT State = Omm ? (TwoState ? Point & 1 : Point) : 2;
      expectWord(P, "tag", R, RTag, State == 0 ? 100 : 1);
      expectWord(P, "any-hit count", R, RAnyHits, State >= 2);
    }
}

void exerciseOpacityMicromaps(Probe &P) {
  P.Case = "omm caps";
  D3D12_FEATURE_DATA_D3D12_OPTIONS5 Options{};
  if (!P.ok("OPTIONS5",
            P.Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5,
                                          &Options, sizeof(Options))))
    return;
  if (Options.RaytracingTier < D3D12_RAYTRACING_TIER_1_2) {
    std::printf("Opacity micromaps SKIP: ray tracing tier 0x%x is below 1.2\n",
                unsigned(Options.RaytracingTier));
    return;
  }
  OmmScene S = buildOmmScene(P);
  if (FAILED(P.Result))
    return;

  P.Case = "omm serialization";
  Bytes Data = serialize(P, S.BLAS);
  // HEADER_0110: one block of one OMM array pointer after the header.
  struct {
    std::uint32_t Blocks, Postamble, Type, Reserved;
    UINT64 Count, Pointer;
  } Tail{};
  if (P.expect(Data.size() >= 48 + sizeof(Tail), "serialized BLAS size")) {
    std::memcpy(&Tail, Data.data() + 48, sizeof(Tail));
    P.expect(Tail.Blocks == 1 && Tail.Postamble == 0xffffffffu &&
                 Tail.Type ==
                     D3D12_RAYTRACING_SERIALIZED_BLOCK_TYPE_OPACITY_MICROMAPS &&
                 Tail.Count == 1 && Tail.Pointer == S.Array.VA,
             "serialized BLAS has one OMM block naming its array");
  }
  SerializedHeader Header{};
  if (Data.size() >= sizeof(Header))
    std::memcpy(&Header, Data.data(), sizeof(Header));
  AS Restored = deserialize(P, Data, Header);
  P.expect(Restored.Info.Current == S.BLAS.Info.Current,
           "deserialized BLAS size differs");
  Bytes ArrayData = serialize(P, S.Array);
  if (ArrayData.size() >= sizeof(Header))
    std::memcpy(&Header, ArrayData.data(), sizeof(Header));
  AS ArrayCopy = deserialize(P, ArrayData, Header);
  P.expect(ArrayCopy.Info.Current == S.Array.Info.Current,
           "deserialized OMM array size differs");
  UINT64 Address = 0;
  Bytes Visual = visualize(P, S.Array, Address);
  std::uint32_t Head[2] = {};
  if (Visual.size() >= sizeof(Head))
    std::memcpy(Head, Visual.data(), sizeof(Head));
  P.expect(
      Head[0] ==
              D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_OPACITY_MICROMAP_ARRAY &&
          Head[1] == 1,
      "OMM array visualization header");

  PipelineTracer T(P);
  if (!T.Ready)
    return;
  T.TLAS = S.TLAS;
  P.Case = "omm pipeline create";
  auto Allow = T.standardPipeline(
      T.Lib63, D3D12_RAYTRACING_PIPELINE_FLAG_ALLOW_OPACITY_MICROMAPS, true);
  auto Plain = T.standardPipeline(T.Lib63);
  if (!Allow || !Plain)
    return;
  traceOmmScene(P, T, Allow.Get(), true, 4);
  traceOmmScene(P, T, Plain.Get(), false, 4);

  // The deserialized BLAS traces the same through the original array.
  P.Case = "omm deserialized tlas";
  D3D12_RAYTRACING_INSTANCE_DESC Instance = instance(Restored.VA, 0, 0, 1);
  T.TLAS = P.build(top(P.upload(&Instance, sizeof(Instance)), 1), 1);
  traceOmmScene(P, T, Allow.Get(), true, 1);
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
    {L"rt-query-traverse", exerciseQueryTraversal, false},
    {L"rt-query-fields", exerciseQueryFields, false},
    {L"rt-pipeline-trace", exercisePipelineTrace, false},
    {L"rt-pipeline-objects", exercisePipelineObjects, false},
    {L"rt-corpus", exerciseCorpus, false},
    {L"sm610-rt-omm", exerciseOpacityMicromaps, false},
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
                                     const wchar_t *Prefix) {
  Probe P;
  P.Prefix = Prefix ? Prefix : L"";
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
