//===- WarpWorkGraphProbe.cpp - D3D12 work graph probe --------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Public-API checks of tier 1.0 work graphs (the W6 E6 acceptance list),
// shared by the owned and stock WARP probes. WorkGraph.hlsl's nodes add what
// they see into fixed words of one UAV, so every oracle is analytic and
// independent of launch order and batching, which are each driver's own
// (WG-D3). Values that are not part of the contract (memory sizes, wave
// sizes, batch sizes, CSInvocations) are printed as measurements.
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
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

bool isGraphicsWorkGraphMode(const wchar_t *Mode);
HRESULT exerciseGraphicsWorkGraph(ID3D12Device *Device,
                                  ID3D12CommandQueue *Queue,
                                  const wchar_t *Mode, const wchar_t *Prefix);

namespace {
using Bytes = std::vector<std::uint8_t>;
using Words = std::vector<std::uint32_t>;

constexpr UINT OutWords = 256;
constexpr UINT GlobalValue = 7;
constexpr UINT LocalValue = 5;
constexpr UINT LocalStride = 32;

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

// WorkGraph.hlsl's entry records.
struct Grid32Record {
  std::uint32_t Grid[3];
  std::uint32_t Base;
};
struct Grid16Record {
  std::uint32_t Base;
  std::uint16_t Grid[2];
};
struct Grid1Record {
  std::uint32_t Base, Pad, Grid;
};
struct FixedRecord {
  std::uint32_t Base, Children;
};
static_assert(sizeof(Grid16Record) == 8);

// The entry inputs every dispatch mode replays, and the words they produce.
const Grid32Record Grid32Inputs[] = {
    {{3, 1, 1}, 0}, {{2, 2, 2}, 4}, {{0, 5, 1}, 12}};
const Grid16Record Grid16Input = {16, {3, 2}};
const Grid1Record Grid1Input = {24, 0, 5};
const FixedRecord FixedInput = {32, 3};
const std::uint32_t CrossInputs[] = {0, 0};
const std::uint32_t RecInput = 0;

// The words that are measurements, not oracles: Coal's largest batch and
// the largest wave size.
bool measured(UINT Word) { return Word == 122 || Word == 127; }

Words expectedOut() {
  Words E(OutWords, 0);
  for (UINT I = 0; I < 3; ++I)
    E[I] = 2;
  for (UINT I = 4; I < 12; ++I)
    E[I] = 2;
  for (UINT I = 16; I < 22; ++I)
    E[I] = 1;
  for (UINT I = 24; I < 29; ++I)
    E[I] = 1;
  for (UINT Flat = 0; Flat < 6; ++Flat) {
    E[32 + Flat] = 1;
    for (UINT Lane = 0; Lane < FixedInput.Children; ++Lane) {
      E[64 + Flat * 4 + Lane] = 1;
      E[96 + Flat * 4 + Lane] = 1;
    }
    E[128 + Flat] = Flat * 10 + 1;
  }
  E[120] = 0;
  E[121] = 6 * FixedInput.Children;
  E[136] = 6 * 2 + 6;
  E[140] = 3;
  E[142] = 1 + 3 + 5;
  E[144] = 1, E[145] = 0, E[146] = 1, E[147] = 0;
  E[148] = 2 * 3;
  E[150] = 2 * 4;
  E[151] = 2;
  E[152] = 3 * 8;
  for (UINT I = 0; I < 4; ++I) {
    E[156 + I] = 1;
    E[160 + I] = 1;
    E[164 + I] = I < 3;
  }
  E[168] = LocalValue + GlobalValue;
  for (UINT Lane = 0; Lane < 4; ++Lane)
    E[172 + Lane] = 60 + 6 * Lane;
  for (UINT X = 0; X < Grid1Input.Grid; ++X)
    E[176 + X] = Grid1Input.Base;
  return E;
}

// The entrypoints of the "Main" graph in WorkGraph.hlsl.
enum Entry : UINT {
  Grid32,
  Grid16,
  Grid1,
  Fixed,
  NoInput,
  CrossFeed,
  Rec,
  Local,
  EntryCount
};
const wchar_t *const EntryNames[EntryCount] = {
    L"Grid32",  L"Grid16",    L"Grid1", L"Fixed",
    L"NoInput", L"CrossFeed", L"Rec",   L"Local"};

struct EntryInput {
  Entry Node;
  UINT Count;
  const void *Records;
  UINT Size;
};
const EntryInput StandardInputs[] = {
    {Grid32, 3, Grid32Inputs, sizeof(Grid32Record)},
    {Grid16, 1, &Grid16Input, sizeof(Grid16Record)},
    {Grid1, 1, &Grid1Input, sizeof(Grid1Record)},
    {Fixed, 1, &FixedInput, sizeof(FixedRecord)},
    {NoInput, 2, nullptr, 0},
    {CrossFeed, 2, CrossInputs, 4},
    {Rec, 1, &RecInput, 4},
    {Local, 1, nullptr, 0},
};

class Subobjects {
  std::vector<D3D12_STATE_SUBOBJECT> List;
  std::deque<Bytes> Storage;
  std::deque<std::wstring> Names;
  std::deque<std::vector<LPCWSTR>> NameLists;
  std::deque<std::vector<D3D12_NODE>> GraphNodes;
  std::deque<std::vector<D3D12_NODE_ID>> GraphEntries;

public:
  Subobjects() { List.reserve(32); }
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
    Names.emplace_back(Name);
    return Names.back().c_str();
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
  // A WORK_GRAPH of named entrypoints and explicitly listed nodes.
  void workGraph(const wchar_t *Program,
                 std::initializer_list<const wchar_t *> Entries,
                 std::initializer_list<const wchar_t *> Nodes) {
    auto &NodeList = GraphNodes.emplace_back();
    for (const wchar_t *Name : Nodes) {
      D3D12_NODE Node{D3D12_NODE_TYPE_SHADER};
      Node.Shader.Shader = name(Name);
      NodeList.push_back(Node);
    }
    auto &EntryList = GraphEntries.emplace_back();
    for (const wchar_t *Name : Entries)
      EntryList.push_back({name(Name), 0});
    D3D12_WORK_GRAPH_DESC Desc{};
    Desc.ProgramName = name(Program);
    Desc.NumEntrypoints = UINT(EntryList.size());
    Desc.pEntrypoints = EntryList.empty() ? nullptr : EntryList.data();
    Desc.NumExplicitlyDefinedNodes = UINT(NodeList.size());
    Desc.pExplicitlyDefinedNodes = NodeList.empty() ? nullptr : NodeList.data();
    add(D3D12_STATE_SUBOBJECT_TYPE_WORK_GRAPH, Desc);
  }
};

struct Graph {
  ComPtr<ID3D12StateObject> Object;
  D3D12_PROGRAM_IDENTIFIER Identifier{};
  UINT Index = 0;
  std::array<UINT, EntryCount> Entrypoints{};
  D3D12_WORK_GRAPH_MEMORY_REQUIREMENTS Memory{};
};

struct Probe {
  ComPtr<ID3D12Device5> Device;
  ID3D12CommandQueue *Queue = nullptr;
  ComPtr<ID3D12CommandQueue> ComputeQueue;
  ComPtr<ID3D12CommandAllocator> Allocator, ComputeAllocator;
  ComPtr<ID3D12GraphicsCommandList10> List, ComputeList;
  ID3D12GraphicsCommandList10 *Current = nullptr;
  ComPtr<ID3D12Fence> Fence;
  UINT64 FenceValue = 0;
  HRESULT Result = S_OK;
  bool Owned = false;
  std::wstring Prefix;
  std::string Case;
  bool DeviceRemovedExpected = false;
  std::deque<ComPtr<ID3D12Resource>> Keep;
  std::deque<Bytes> Blobs;
  D3D12_SHADER_BYTECODE Library{};
  ComPtr<ID3D12RootSignature> Global, LocalRoot;
  ComPtr<ID3D12Resource> Out, Zero, LocalTable;

  // Cross-group sharing (rows F2 and F3) runs on the owned driver only. The
  // installed stock intermittently releases Cross's shared read-write input
  // record while its groups still use it: FinishedCrossGroupSharing is lost
  // or fires early, the record's atomics land in later records, and its
  // scheduler threads can deadlock (WARPRoadmap.md, W6 E6 work graphs). The
  // stock twins therefore do not dispatch CrossFeed.
  bool runs(Entry Node) const { return Owned || Node != CrossFeed; }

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
      ComPtr<ID3D12InfoQueue> IQ;
      if (Device && SUCCEEDED(Device.As(&IQ)))
        for (UINT64 I = 0; I < IQ->GetNumStoredMessages(); ++I) {
          SIZE_T L = 0;
          IQ->GetMessage(I, nullptr, &L);
          std::vector<char> B(L);
          auto *M = reinterpret_cast<D3D12_MESSAGE *>(B.data());
          IQ->GetMessage(I, M, &L);
          std::fprintf(stderr, "D3D12 message: %s\n", M->pDescription);
        }
      fail("%s failed: 0x%08lx", What, static_cast<unsigned long>(Hr));
      return false;
    }
    return true;
  }

  bool shader(const wchar_t *Name, D3D12_SHADER_BYTECODE &Code) {
    std::wstring Path = Prefix + L"-" + Name + L".dxil";
    FILE *Input = nullptr;
    if (_wfopen_s(&Input, Path.c_str(), L"rb") || !Input) {
      fail("open %ls failed", Path.c_str());
      return false;
    }
    Bytes Data;
    unsigned char Chunk[4096];
    size_t Read;
    while ((Read = std::fread(Chunk, 1, sizeof(Chunk), Input)) != 0)
      Data.insert(Data.end(), Chunk, Chunk + Read);
    std::fclose(Input);
    Blobs.push_back(std::move(Data));
    Code = {Blobs.back().data(), Blobs.back().size()};
    return !Blobs.back().empty();
  }

  bool rootSignature(const D3D12_ROOT_SIGNATURE_DESC &Desc,
                     ComPtr<ID3D12RootSignature> &Signature) {
    ComPtr<ID3DBlob> Blob, Error;
    return ok("D3D12SerializeRootSignature",
              D3D12SerializeRootSignature(&Desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                          &Blob, &Error)) &&
           ok("CreateRootSignature",
              Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                          Blob->GetBufferSize(),
                                          IID_PPV_ARGS(&Signature)));
  }

  ComPtr<ID3D12Resource> buffer(D3D12_HEAP_TYPE Heap, UINT64 Size,
                                D3D12_RESOURCE_FLAGS Flags,
                                D3D12_RESOURCE_STATES State) {
    D3D12_HEAP_PROPERTIES Properties{Heap};
    D3D12_RESOURCE_DESC Desc{};
    Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    Desc.Width = std::max<UINT64>(Size, 256);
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
    return Resource;
  }

  ComPtr<ID3D12Resource> upload(const void *Data, UINT64 Size) {
    auto Resource =
        buffer(D3D12_HEAP_TYPE_UPLOAD, Size, D3D12_RESOURCE_FLAG_NONE,
               D3D12_RESOURCE_STATE_GENERIC_READ);
    void *Mapped = nullptr;
    if (!Resource || !ok("Map upload", Resource->Map(0, nullptr, &Mapped)))
      return nullptr;
    std::memset(Mapped, 0, std::max<UINT64>(Size, 256));
    if (Data)
      std::memcpy(Mapped, Data, Size);
    Resource->Unmap(0, nullptr);
    return Resource;
  }

  ComPtr<ID3D12Resource> uav(UINT64 Size) {
    return buffer(D3D12_HEAP_TYPE_DEFAULT, Size,
                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  }

  HRESULT init(ID3D12Device *Base, ID3D12CommandQueue *Direct) {
    Owned = ownedDriver();
    Queue = Direct;
    D3D12_FEATURE_DATA_D3D12_OPTIONS21 Options{};
    HRESULT Hr = Base->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS21,
                                           &Options, sizeof(Options));
    if (FAILED(Hr) || Options.WorkGraphsTier < D3D12_WORK_GRAPHS_TIER_1_0)
      return check("Work graphs tier 1.0", E_FAIL);
    Hr = check("ID3D12Device5", Base->QueryInterface(IID_PPV_ARGS(&Device)));
    D3D12_COMMAND_QUEUE_DESC ComputeDesc{D3D12_COMMAND_LIST_TYPE_COMPUTE};
    if (SUCCEEDED(Hr))
      Hr = check("Compute queue",
                 Device->CreateCommandQueue(&ComputeDesc,
                                            IID_PPV_ARGS(&ComputeQueue)));
    auto MakeList = [&](D3D12_COMMAND_LIST_TYPE Type,
                        ComPtr<ID3D12CommandAllocator> &Alloc,
                        ComPtr<ID3D12GraphicsCommandList10> &Target) {
      if (SUCCEEDED(Hr))
        Hr = check("Allocator",
                   Device->CreateCommandAllocator(Type, IID_PPV_ARGS(&Alloc)));
      if (SUCCEEDED(Hr))
        Hr = check("ID3D12GraphicsCommandList10",
                   Device->CreateCommandList(0, Type, Alloc.Get(), nullptr,
                                             IID_PPV_ARGS(&Target)));
      if (SUCCEEDED(Hr))
        Hr = check("List close", Target->Close());
    };
    MakeList(D3D12_COMMAND_LIST_TYPE_DIRECT, Allocator, List);
    MakeList(D3D12_COMMAND_LIST_TYPE_COMPUTE, ComputeAllocator, ComputeList);
    if (SUCCEEDED(Hr))
      Hr = check("Fence", Device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                              IID_PPV_ARGS(&Fence)));
    if (FAILED(Hr))
      return Hr;

    Case = "setup";
    D3D12_ROOT_PARAMETER Params[2]{};
    Params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    Params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    Params[1].Constants.Num32BitValues = 1;
    D3D12_ROOT_PARAMETER LocalParam{};
    LocalParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    LocalParam.Constants.ShaderRegister = 1;
    LocalParam.Constants.Num32BitValues = 1;
    if (!rootSignature({2, Params}, Global) ||
        !rootSignature({1, &LocalParam, 0, nullptr,
                        D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE},
                       LocalRoot) ||
        !shader(L"Graph68LIB", Library))
      return E_FAIL;
    Out = uav(OutWords * 4);
    Zero = upload(nullptr, OutWords * 4);
    std::uint32_t Table[LocalStride / 4] = {LocalValue};
    LocalTable = upload(Table, sizeof(Table));
    return Out && Zero && LocalTable ? S_OK : E_FAIL;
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

  void uavBarrier(ID3D12Resource *Resource = nullptr) {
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

  // Zero Out in the current list.
  void clearOut() {
    transition(Out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
               D3D12_RESOURCE_STATE_COPY_DEST);
    Current->CopyBufferRegion(Out.Get(), 0, Zero.Get(), 0, OutWords * 4);
    transition(Out.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  }

  ComPtr<ID3D12Resource> readback() {
    return buffer(D3D12_HEAP_TYPE_READBACK, OutWords * 4,
                  D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
  }

  // Copy Out into Readback, or a new readback buffer, in the current list.
  ComPtr<ID3D12Resource> copyOut(ComPtr<ID3D12Resource> Readback = nullptr) {
    if (!Readback)
      Readback = readback();
    if (!Readback)
      return nullptr;
    uavBarrier(Out.Get());
    transition(Out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
    Current->CopyBufferRegion(Readback.Get(), 0, Out.Get(), 0, OutWords * 4);
    transition(Out.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    return Readback;
  }

  Words read(ID3D12Resource *Readback) {
    Words Values(OutWords);
    void *Mapped = nullptr;
    D3D12_RANGE Range{0, OutWords * 4};
    if (Readback && ok("Map readback", Readback->Map(0, &Range, &Mapped))) {
      std::memcpy(Values.data(), Mapped, OutWords * 4);
      Readback->Unmap(0, nullptr);
    }
    return Values;
  }

  // The "Main" graph of every WorkGraph.hlsl node.
  bool createGraph(Graph &G, const wchar_t *Program = L"Main") {
    auto Device7 = ComPtr<ID3D12Device7>();
    if (!ok("ID3D12Device7", Device.As(&Device7)))
      return false;
    Subobjects S;
    S.add(D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY,
          D3D12_DXIL_LIBRARY_DESC{Library, 0, nullptr});
    S.add(D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE,
          D3D12_GLOBAL_ROOT_SIGNATURE{Global.Get()});
    const auto *Local = S.add(D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE,
                              D3D12_LOCAL_ROOT_SIGNATURE{LocalRoot.Get()});
    S.associate(Local, {L"Local"});
    D3D12_WORK_GRAPH_DESC Desc{};
    Desc.ProgramName = S.name(Program);
    Desc.Flags = D3D12_WORK_GRAPH_FLAG_INCLUDE_ALL_AVAILABLE_NODES;
    S.add(D3D12_STATE_SUBOBJECT_TYPE_WORK_GRAPH, Desc);
    auto ObjectDesc = S.desc(D3D12_STATE_OBJECT_TYPE_EXECUTABLE);
    if (!ok("CreateStateObject (work graph)",
            Device7->CreateStateObject(&ObjectDesc, IID_PPV_ARGS(&G.Object))))
      return false;
    ComPtr<ID3D12StateObjectProperties1> Properties;
    ComPtr<ID3D12WorkGraphProperties> Graphs;
    if (!ok("ID3D12StateObjectProperties1", G.Object.As(&Properties)) ||
        !ok("ID3D12WorkGraphProperties", G.Object.As(&Graphs)))
      return false;
    G.Identifier = Properties->GetProgramIdentifier(Program);
    G.Index = Graphs->GetWorkGraphIndex(Program);
    for (UINT I = 0; I < EntryCount; ++I)
      G.Entrypoints[I] =
          Graphs->GetEntrypointIndex(G.Index, {EntryNames[I], 0});
    Graphs->GetWorkGraphMemoryRequirements(G.Index, &G.Memory);
    return true;
  }

  ComPtr<ID3D12Resource> backing(const Graph &G, UINT64 Size = 0) {
    return uav(Size ? Size : std::max<UINT64>(G.Memory.MinSizeInBytes, 8));
  }

  void bindGlobals() {
    Current->SetComputeRootSignature(Global.Get());
    Current->SetComputeRootUnorderedAccessView(0, Out->GetGPUVirtualAddress());
    Current->SetComputeRoot32BitConstant(1, GlobalValue, 0);
  }

  void setProgram(const Graph &G, ID3D12Resource *Backing, bool Initialize,
                  UINT64 BackingSize = 0) {
    D3D12_SET_PROGRAM_DESC Desc{};
    Desc.Type = D3D12_PROGRAM_TYPE_WORK_GRAPH;
    Desc.WorkGraph.ProgramIdentifier = G.Identifier;
    Desc.WorkGraph.Flags = Initialize ? D3D12_SET_WORK_GRAPH_FLAG_INITIALIZE
                                      : D3D12_SET_WORK_GRAPH_FLAG_NONE;
    if (Backing)
      Desc.WorkGraph.BackingMemory = {Backing->GetGPUVirtualAddress(),
                                      BackingSize ? BackingSize
                                                  : Backing->GetDesc().Width};
    Desc.WorkGraph.NodeLocalRootArgumentsTable = {
        LocalTable->GetGPUVirtualAddress(), LocalStride, LocalStride};
    Current->SetProgram(&Desc);
  }

  void dispatchCPU(const Graph &G, const EntryInput &Input, UINT64 Stride = 0) {
    if (!runs(Input.Node))
      return;
    D3D12_DISPATCH_GRAPH_DESC Desc{};
    Desc.Mode = D3D12_DISPATCH_MODE_NODE_CPU_INPUT;
    Desc.NodeCPUInput = {G.Entrypoints[Input.Node], Input.Count, Input.Records,
                         Stride ? Stride : Input.Size};
    Current->DispatchGraph(&Desc);
  }

  // Compare Out with the oracle; Scale multiplies every expected word.
  void checkOut(const Words &Values, const char *What, UINT Scale = 1) {
    Words Expected = expectedOut();
    UINT Mismatches = 0;
    for (UINT I = 0; I < OutWords; ++I) {
      if (measured(I))
        continue;
      UINT64 Want = UINT64(Expected[I]) * Scale;
      if (I >= 144 && I < 148)
        Want = Expected[I];
      if (I >= 164 && I < 168)
        Want = Expected[I];
      if (I >= 150 && I < 153 && !runs(CrossFeed))
        Want = 0;
      if (Values[I] != Want && Mismatches++ < 8)
        fail("%s: Out[%u] = %u, expected %llu", What, I, Values[I], Want);
    }
    if (!Values[122] || Values[122] > 8)
      fail("%s: Coal's largest batch %u is outside [1, 8]", What, Values[122]);
    if (!Values[127])
      fail("%s: no wave size recorded", What);
  }
};

// A1, A2, B1 to B4, B7 and B8: the cap, linking the graph, its identifier,
// entrypoints and memory requirements.
void exerciseCaps(Probe &P) {
  P.Case = "caps";
  D3D12_FEATURE_DATA_D3D12_OPTIONS21 Options{};
  if (P.ok("OPTIONS21",
           P.Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS21,
                                         &Options, sizeof(Options))))
    P.expect(Options.WorkGraphsTier == D3D12_WORK_GRAPHS_TIER_1_0,
             "WorkGraphsTier is not 1.0");
  Graph G;
  if (!P.createGraph(G))
    return;
  P.Case = "identifier";
  std::uint64_t Words[4];
  std::memcpy(Words, &G.Identifier, sizeof(Words));
  P.expect(Words[0] || Words[1] || Words[2] || Words[3],
           "the program identifier is zero");
  ComPtr<ID3D12StateObjectProperties1> Properties;
  if (P.ok("ID3D12StateObjectProperties1", G.Object.As(&Properties))) {
    auto Unknown = Properties->GetProgramIdentifier(L"Missing");
    std::memcpy(Words, &Unknown, sizeof(Words));
    P.expect(!Words[0] && !Words[1] && !Words[2] && !Words[3],
             "an unknown program has a non-zero identifier");
  }
  P.Case = "entrypoints";
  ComPtr<ID3D12WorkGraphProperties> Graphs;
  if (P.ok("ID3D12WorkGraphProperties", G.Object.As(&Graphs))) {
    P.expect(Graphs->GetNumWorkGraphs() == 1, "graph count is not 1");
    P.expect(Graphs->GetNumEntrypoints(G.Index) == EntryCount,
             "entrypoint count is not 8");
    P.expect(Graphs->GetNumNodes(G.Index) == 16, "node count is not 16");
    std::array<bool, EntryCount> Seen{};
    for (UINT I = 0; I < EntryCount; ++I) {
      UINT Index = G.Entrypoints[I];
      if (!P.expect(Index < EntryCount && !Seen[Index],
                    "entrypoint indices are not a permutation"))
        break;
      Seen[Index] = true;
    }
    std::printf("work graph entrypoint record sizes:");
    for (UINT I = 0; I < EntryCount; ++I)
      std::printf(
          " %ls=%u", EntryNames[I],
          Graphs->GetEntrypointRecordSizeInBytes(G.Index, G.Entrypoints[I]));
    std::printf("\n");
    P.expect(Graphs->GetEntrypointRecordSizeInBytes(
                 G.Index, G.Entrypoints[Grid16]) == sizeof(Grid16Record),
             "Grid16's record size is wrong");
  }
  P.Case = "memory";
  std::printf("work graph memory min=%llu max=%llu granularity=%u\n",
              G.Memory.MinSizeInBytes, G.Memory.MaxSizeInBytes,
              G.Memory.SizeGranularityInBytes);
  P.expect(G.Memory.MinSizeInBytes <= G.Memory.MaxSizeInBytes,
           "minimum backing size exceeds the maximum");
  P.expect(G.Memory.MinSizeInBytes % 8 == 0 && G.Memory.MaxSizeInBytes % 8 == 0,
           "backing sizes are not 8-byte aligned");
  if (Graphs) {
    D3D12_WORK_GRAPH_MEMORY_REQUIREMENTS Unknown{1, 1, 1};
    Graphs->GetWorkGraphMemoryRequirements(5, &Unknown);
    std::printf("work graph memory for an unknown index min=%llu max=%llu "
                "granularity=%u\n",
                Unknown.MinSizeInBytes, Unknown.MaxSizeInBytes,
                Unknown.SizeGranularityInBytes);
  }
  P.ok("Device health", P.Device->GetDeviceRemovedReason());
}

// C1 to C3, C7, D1 to D6, E1 to E8 and F1 to F4: one CPU-input dispatch per
// entrypoint at the minimum backing size, then the same again without
// INITIALIZE on the same memory, whose words add to the first.
void exerciseLaunch(Probe &P) {
  Graph G;
  if (!P.createGraph(G))
    return;
  auto Backing = P.backing(G);
  if (!Backing)
    return;
  P.Case = "launch";
  P.begin();
  P.clearOut();
  P.bindGlobals();
  P.setProgram(G, Backing.Get(), true);
  for (const auto &Input : StandardInputs)
    P.dispatchCPU(G, Input);
  auto First = P.copyOut();
  P.bindGlobals();
  P.setProgram(G, Backing.Get(), false);
  for (const auto &Input : StandardInputs)
    P.dispatchCPU(G, Input);
  auto Second = P.copyOut();
  if (!P.submit())
    return;
  auto Values = P.read(First.Get());
  std::printf("work graph largest coalescing batch %u, wave size %u\n",
              Values[122], Values[127]);
  P.checkOut(Values, "first dispatch");
  P.Case = "carry over";
  P.checkOut(P.read(Second.Get()), "second dispatch", 2);
  P.ok("Device health", P.Device->GetDeviceRemovedReason());
}

// C3 to C5, C8 and C9: the other input modes, padded CPU strides, compute
// lists, predication and pipeline statistics.
void exerciseInputs(Probe &P) {
  Graph G;
  if (!P.createGraph(G))
    return;
  auto Backing = P.backing(G);
  if (!Backing)
    return;

  // Each input's records padded to a 64-byte stride.
  constexpr UINT Stride = 64;
  std::vector<Bytes> Padded;
  for (const auto &Input : StandardInputs) {
    Bytes Data(std::max<UINT>(Input.Count, 1) * Stride, 0xCD);
    for (UINT I = 0; Input.Records && I < Input.Count; ++I)
      std::memcpy(Data.data() + I * Stride,
                  static_cast<const std::uint8_t *>(Input.Records) +
                      I * Input.Size,
                  Input.Size);
    Padded.push_back(std::move(Data));
  }

  auto Run = [&](const char *What, bool Compute,
                 const std::function<void()> &Dispatch, UINT Scale = 1) {
    P.Case = What;
    P.begin(Compute);
    P.clearOut();
    P.bindGlobals();
    P.setProgram(G, Backing.Get(), true);
    Dispatch();
    auto Readback = P.copyOut();
    if (P.submit())
      P.checkOut(P.read(Readback.Get()), "result", Scale);
  };

  Run("padded CPU stride", false, [&] {
    for (UINT I = 0; I < EntryCount; ++I) {
      EntryInput Input = StandardInputs[I];
      Input.Records = Input.Records ? Padded[I].data() : nullptr;
      P.dispatchCPU(G, Input, Stride);
    }
  });

  std::vector<D3D12_NODE_CPU_INPUT> CPUInputs;
  for (const auto &Input : StandardInputs)
    if (P.runs(Input.Node))
      CPUInputs.push_back(
          {G.Entrypoints[Input.Node], Input.Count, Input.Records, Input.Size});
  auto MultiCPU = [&] {
    D3D12_DISPATCH_GRAPH_DESC Desc{};
    Desc.Mode = D3D12_DISPATCH_MODE_MULTI_NODE_CPU_INPUT;
    Desc.MultiNodeCPUInput = {UINT(CPUInputs.size()), CPUInputs.data(),
                              sizeof(D3D12_NODE_CPU_INPUT)};
    P.Current->DispatchGraph(&Desc);
  };
  Run("multi-node CPU input", false, MultiCPU);
  Run("compute list", true, MultiCPU);

  // GPU inputs: one NODE_GPU_INPUT per entry and a MULTI_NODE_GPU_INPUT
  // array of them. Stock reads GPU records at the record size whatever
  // their StrideInBytes (workgraph.cpp PushGPUEntrypoint), so the shared
  // twins pass packed records; the owned driver also honours a padded
  // stride, as the API specifies.
  UINT GPUCount = 0;
  auto GPUDescs = [&](bool Pad, ComPtr<ID3D12Resource> &Singles,
                      ComPtr<ID3D12Resource> &MultiGPU) {
    std::vector<D3D12_NODE_GPU_INPUT> GPUInputs;
    for (UINT I = 0; I < EntryCount; ++I) {
      const auto &Input = StandardInputs[I];
      if (!P.runs(Input.Node))
        continue;
      auto Records =
          Pad ? P.upload(Padded[I].data(), Padded[I].size())
              : P.upload(Input.Records,
                         std::max<UINT>(Input.Count * Input.Size, 4));
      if (!Records)
        return false;
      GPUInputs.push_back(
          {G.Entrypoints[Input.Node],
           Input.Count,
           {Records->GetGPUVirtualAddress(), Pad ? Stride : Input.Size}});
    }
    GPUCount = UINT(GPUInputs.size());
    Singles = P.upload(GPUInputs.data(),
                       GPUInputs.size() * sizeof(D3D12_NODE_GPU_INPUT));
    if (!Singles)
      return false;
    D3D12_MULTI_NODE_GPU_INPUT Multi{
        UINT(GPUInputs.size()),
        {Singles->GetGPUVirtualAddress(), sizeof(D3D12_NODE_GPU_INPUT)}};
    MultiGPU = P.upload(&Multi, sizeof(Multi));
    return MultiGPU != nullptr;
  };
  auto RunGPU = [&](bool Pad) {
    ComPtr<ID3D12Resource> Singles, MultiGPU;
    if (!GPUDescs(Pad, Singles, MultiGPU))
      return;
    Run(Pad ? "padded node GPU input" : "node GPU input", false, [&] {
      for (UINT I = 0; I < GPUCount; ++I) {
        D3D12_DISPATCH_GRAPH_DESC Desc{};
        Desc.Mode = D3D12_DISPATCH_MODE_NODE_GPU_INPUT;
        Desc.NodeGPUInput =
            Singles->GetGPUVirtualAddress() + I * sizeof(D3D12_NODE_GPU_INPUT);
        P.Current->DispatchGraph(&Desc);
      }
    });
    Run(Pad ? "padded multi-node GPU input" : "multi-node GPU input", true,
        [&] {
          D3D12_DISPATCH_GRAPH_DESC Desc{};
          Desc.Mode = D3D12_DISPATCH_MODE_MULTI_NODE_GPU_INPUT;
          Desc.MultiNodeGPUInput = MultiGPU->GetGPUVirtualAddress();
          P.Current->DispatchGraph(&Desc);
        });
  };
  RunGPU(false);
  if (P.Owned)
    RunGPU(true);
  // C8: a predicated dispatch is skipped, and launches count CSInvocations.
  P.Case = "predication";
  std::uint64_t PredicateZero = 0;
  auto Predicate = P.upload(&PredicateZero, sizeof(PredicateZero));
  ComPtr<ID3D12QueryHeap> Stats;
  D3D12_QUERY_HEAP_DESC HeapDesc{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, 1};
  auto Results = P.buffer(
      D3D12_HEAP_TYPE_READBACK, sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS),
      D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!Predicate || !Results ||
      !P.ok("CreateQueryHeap",
            P.Device->CreateQueryHeap(&HeapDesc, IID_PPV_ARGS(&Stats))))
    return;
  P.begin();
  P.clearOut();
  P.bindGlobals();
  P.setProgram(G, Backing.Get(), true);
  P.Current->SetPredication(Predicate.Get(), 0,
                            D3D12_PREDICATION_OP_EQUAL_ZERO);
  MultiCPU();
  P.Current->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
  P.Current->BeginQuery(Stats.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
  MultiCPU();
  P.Current->EndQuery(Stats.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
  P.Current->ResolveQueryData(Stats.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS,
                              0, 1, Results.Get(), 0);
  auto Readback = P.copyOut();
  if (!P.submit())
    return;
  P.checkOut(P.read(Readback.Get()), "predicated then unpredicated");
  D3D12_QUERY_DATA_PIPELINE_STATISTICS Data{};
  void *Mapped = nullptr;
  if (P.ok("Map statistics", Results->Map(0, nullptr, &Mapped))) {
    std::memcpy(&Data, Mapped, sizeof(Data));
    Results->Unmap(0, nullptr);
  }
  std::printf("work graph CSInvocations %llu\n", Data.CSInvocations);
  // Every broadcasting thread at least: 22 + 6 + 5 + 24 + 6 + 8 + 4 + 1,
  // less Cross's 16 threads when CrossFeed does not run.
  P.expect(Data.CSInvocations >= (P.runs(CrossFeed) ? 76u : 60u),
           "CSInvocations misses node launches");
  P.ok("Device health", P.Device->GetDeviceRemovedReason());
}

// C9 and open question 4: a bundle records SetProgram and DispatchGraph and
// replays them into the calling list.
void exerciseBundle(Probe &P) {
  Graph G;
  if (!P.createGraph(G))
    return;
  auto Backing = P.backing(G);
  if (!Backing)
    return;
  P.Case = "bundle";
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList10> Bundle;
  if (!P.ok("Bundle allocator",
            P.Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_BUNDLE,
                                             IID_PPV_ARGS(&Allocator))) ||
      !P.ok("Bundle", P.Device->CreateCommandList(
                          0, D3D12_COMMAND_LIST_TYPE_BUNDLE, Allocator.Get(),
                          nullptr, IID_PPV_ARGS(&Bundle))))
    return;
  P.Current = Bundle.Get();
  P.bindGlobals();
  P.setProgram(G, Backing.Get(), true);
  // The CPU records are copied when recorded: scribble on a copy after.
  std::vector<Bytes> Copies;
  for (const auto &Input : StandardInputs) {
    const auto *Source = static_cast<const std::uint8_t *>(Input.Records);
    Copies.emplace_back(Source,
                        Source + (Source ? Input.Count * Input.Size : 0));
    EntryInput Copy = Input;
    Copy.Records = Source ? Copies.back().data() : nullptr;
    P.dispatchCPU(G, Copy);
  }
  for (auto &Copy : Copies)
    std::fill(Copy.begin(), Copy.end(), std::uint8_t(0xEE));
  HRESULT Closed = Bundle->Close();
  std::printf("work graph bundle Close 0x%08lx\n",
              static_cast<unsigned long>(Closed));
  if (!P.ok("Bundle close", Closed))
    return;
  P.Case = "bundle execution";
  P.begin();
  P.clearOut();
  P.bindGlobals();
  P.Current->ExecuteBundle(Bundle.Get());
  auto Readback = P.copyOut();
  if (P.submit())
    P.checkOut(P.read(Readback.Get()), "bundle");
  P.ok("Device health", P.Device->GetDeviceRemovedReason());
}
// A graph of WorkGraphLimits.hlsl's named nodes, linked without
// INCLUDE_ALL_AVAILABLE_NODES. Nodes lists only the nodes that are not
// entrypoints: the runtime refuses (E_INVALIDARG) a graph whose explicit
// node list repeats more than one of its entrypoints.
struct NamedGraph {
  ComPtr<ID3D12StateObject> Object;
  D3D12_PROGRAM_IDENTIFIER Identifier{};
  UINT Index = 0;
  std::vector<UINT> Entrypoints;
  D3D12_WORK_GRAPH_MEMORY_REQUIREMENTS Memory{};
};

HRESULT describeNamedGraph(Probe &P, NamedGraph &G, const wchar_t *Program,
                           std::initializer_list<const wchar_t *> Entries);

HRESULT createNamedGraph(Probe &P, NamedGraph &G, const wchar_t *Program,
                         std::initializer_list<const wchar_t *> Entries,
                         std::initializer_list<const wchar_t *> Nodes = {}) {
  ComPtr<ID3D12Device7> Device7;
  if (!P.ok("ID3D12Device7", P.Device.As(&Device7)))
    return E_FAIL;
  Subobjects S;
  S.add(D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY,
        D3D12_DXIL_LIBRARY_DESC{P.Library, 0, nullptr});
  S.add(D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE,
        D3D12_GLOBAL_ROOT_SIGNATURE{P.Global.Get()});
  S.workGraph(Program, Entries, Nodes);
  auto ObjectDesc = S.desc(D3D12_STATE_OBJECT_TYPE_EXECUTABLE);
  HRESULT Hr = Device7->CreateStateObject(&ObjectDesc, IID_PPV_ARGS(&G.Object));
  if (FAILED(Hr))
    return Hr;
  return describeNamedGraph(P, G, Program, Entries);
}

HRESULT describeNamedGraph(Probe &P, NamedGraph &G, const wchar_t *Program,
                           std::initializer_list<const wchar_t *> Entries) {
  ComPtr<ID3D12StateObjectProperties1> Properties;
  ComPtr<ID3D12WorkGraphProperties> Graphs;
  if (!P.ok("ID3D12StateObjectProperties1", G.Object.As(&Properties)) ||
      !P.ok("ID3D12WorkGraphProperties", G.Object.As(&Graphs)))
    return E_FAIL;
  G.Identifier = Properties->GetProgramIdentifier(Program);
  G.Index = Graphs->GetWorkGraphIndex(Program);
  G.Entrypoints.clear();
  for (const wchar_t *Name : Entries)
    G.Entrypoints.push_back(Graphs->GetEntrypointIndex(G.Index, {Name, 0}));
  Graphs->GetWorkGraphMemoryRequirements(G.Index, &G.Memory);
  return S_OK;
}

void setNamedProgram(Probe &P, const NamedGraph &G, ID3D12Resource *Backing,
                     UINT64 Size) {
  D3D12_SET_PROGRAM_DESC Desc{};
  Desc.Type = D3D12_PROGRAM_TYPE_WORK_GRAPH;
  Desc.WorkGraph.ProgramIdentifier = G.Identifier;
  Desc.WorkGraph.Flags = D3D12_SET_WORK_GRAPH_FLAG_INITIALIZE;
  if (Backing)
    Desc.WorkGraph.BackingMemory = {Backing->GetGPUVirtualAddress(), Size};
  P.Current->SetProgram(&Desc);
}

void dispatchNamed(Probe &P, UINT Entrypoint, UINT Count, const void *Records,
                   UINT64 Stride) {
  D3D12_DISPATCH_GRAPH_DESC Desc{};
  Desc.Mode = D3D12_DISPATCH_MODE_NODE_CPU_INPUT;
  Desc.NodeCPUInput = {Entrypoint, Count, Records, Stride};
  P.Current->DispatchGraph(&Desc);
}

// Run one list that sets the graph and dispatches, and return Out, or an
// empty vector when the list or device fails.
Words runNamed(Probe &P, const NamedGraph &G, UINT64 BackingSize,
               const std::function<void()> &Dispatch,
               HRESULT *CloseResult = nullptr) {
  // A size past 4 GiB (G1) names a smaller resource: SetProgram must refuse
  // it before anything reads the memory.
  auto Backing = P.uav(std::clamp<UINT64>(BackingSize, 256, UINT64{1} << 20));
  // Created first: FeMe removes the device when SetProgram refuses.
  auto Readback = P.readback();
  if (!Backing || !Readback)
    return {};
  P.begin();
  P.clearOut();
  P.bindGlobals();
  setNamedProgram(P, G, Backing.Get(), BackingSize);
  Dispatch();
  P.copyOut(Readback);
  if (CloseResult) {
    // Measure Close and execution without failing the probe on them.
    *CloseResult = P.Current->Close();
    if (FAILED(*CloseResult))
      return {};
    ID3D12CommandList *Lists[] = {P.Current};
    P.Queue->ExecuteCommandLists(1, Lists);
    P.Queue->Signal(P.Fence.Get(), ++P.FenceValue);
    HANDLE Event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (Event && SUCCEEDED(P.Fence->SetEventOnCompletion(P.FenceValue, Event)))
      WaitForSingleObject(Event, 60000);
    if (Event)
      CloseHandle(Event);
    if (FAILED(P.Device->GetDeviceRemovedReason()))
      return {};
    return P.read(Readback.Get());
  }
  if (!P.submit())
    return {};
  return P.read(Readback.Get());
}

std::uint32_t CountOnes[600];

// G6: the API limits at their spec values: a 32 KiB record and 32 KiB of
// groupshared memory, 256-record coalescing batches, a 65535-group grid and
// 32 graph levels; and a graph one level deeper.
void exerciseLimits(Probe &P) {
  P.Case = "limits";
  NamedGraph G;
  if (!P.ok("CreateStateObject (Limits)",
            createNamedGraph(P, G, L"Limits",
                             {L"Big", L"Coal256", L"GridMax", L"Deep"})))
    return;
  std::printf("work graph limits memory min=%llu max=%llu\n",
              G.Memory.MinSizeInBytes, G.Memory.MaxSizeInBytes);
  std::vector<std::uint32_t> Big(8192, 0);
  Big[0] = 2;
  Big[8191] = 1000;
  std::fill(std::begin(CountOnes), std::end(CountOnes), 1u);
  const std::uint32_t Grid = 65535, Level = 0;
  auto Values = runNamed(P, G, G.Memory.MinSizeInBytes, [&] {
    dispatchNamed(P, G.Entrypoints[0], 1, Big.data(), 32768);
    dispatchNamed(P, G.Entrypoints[1], 600, CountOnes, 4);
    dispatchNamed(P, G.Entrypoints[2], 1, &Grid, 4);
    dispatchNamed(P, G.Entrypoints[3], 1, &Level, 4);
  });
  if (Values.empty())
    return;
  std::printf("work graph largest 256-record batch %u\n", Values[4]);
  const std::pair<UINT, std::uint32_t> Expected[] = {
      {0, 2},     {1, 2 * (1000 + 8191)},
      {2, 600},   {3, 600},
      {5, 65535}, {6, 65534},
      {7, 32},    {8, 31}};
  for (auto [Word, Want] : Expected)
    if (Values[Word] != Want)
      P.fail("Out[%u] = %u, expected %u", Word, Values[Word], Want);
  P.expect(Values[4] >= 1 && Values[4] <= 256,
           "a coalescing batch is outside [1, 256]");
  P.Case = "too deep";
  NamedGraph Deeper;
  HRESULT TooDeep = createNamedGraph(P, Deeper, L"TooDeep", {L"Deeper"});
  std::printf("work graph 33-level CreateStateObject 0x%08lx\n",
              static_cast<unsigned long>(TooDeep));
  P.expect(FAILED(TooDeep), "a 33-level graph was created");
  P.ok("Device health", P.Device->GetDeviceRemovedReason());
}

// The invalid-input cases (rows G1 to G3 and G5). Each runs in its own mode
// because the result can remove the device. Stock's measured results are
// in WARPRoadmap.md.
enum class Invalid {
  BackingLarge,
  BackingSmall,
  BackingZero,
  GridAboveMax,
  BadCPUEntry,
  BadGPUEntry,
  OverAlloc,
  OverIndex,
  RayProgram,
};

void exerciseInvalid(Probe &P, Invalid Kind) {
  P.Case = "invalid";
  NamedGraph G;
  if (!P.ok("CreateStateObject (Overrun)",
            createNamedGraph(P, G, L"Overrun",
                             {L"Big", L"OverAlloc", L"OverIndex"},
                             {L"Sink", L"Slot0", L"Slot1"})))
    return;
  UINT64 Size = G.Memory.MinSizeInBytes;
  std::vector<std::uint32_t> Big(8192, 0);
  Big[0] = 2;
  Big[8191] = 1000;
  const std::uint32_t Slot = 3;
  switch (Kind) {
  case Invalid::BackingLarge:
    Size = UINT64{1} << 32;
    break;
  case Invalid::BackingSmall:
    Size = std::max<UINT64>(Size / 2, 8) & ~UINT64{7};
    break;
  case Invalid::BackingZero:
    Size = 0;
    break;
  default:
    break;
  }
  ComPtr<ID3D12Resource> GPUInput;
  if (Kind == Invalid::BadGPUEntry) {
    auto Records = P.upload(Big.data(), 32768);
    D3D12_NODE_GPU_INPUT Input{
        99, 1, {Records ? Records->GetGPUVirtualAddress() : 0, 32768}};
    GPUInput = P.upload(&Input, sizeof(Input));
    if (!Records || !GPUInput)
      return;
  }
  HRESULT Closed = S_OK;
  auto Values = runNamed(
      P, G, Size,
      [&] {
        if (Kind == Invalid::RayProgram) {
          // G5: a ray tracing SetProgram is ignored.
          D3D12_SET_PROGRAM_DESC Ray{};
          Ray.Type = D3D12_PROGRAM_TYPE_RAYTRACING_PIPELINE;
          P.Current->SetProgram(&Ray);
        }
        switch (Kind) {
        case Invalid::BadCPUEntry:
          dispatchNamed(P, 99, 1, Big.data(), 32768);
          break;
        case Invalid::BadGPUEntry: {
          D3D12_DISPATCH_GRAPH_DESC Desc{};
          Desc.Mode = D3D12_DISPATCH_MODE_NODE_GPU_INPUT;
          Desc.NodeGPUInput = GPUInput->GetGPUVirtualAddress();
          P.Current->DispatchGraph(&Desc);
          break;
        }
        case Invalid::OverAlloc:
          dispatchNamed(P, G.Entrypoints[1], 1, nullptr, 0);
          break;
        case Invalid::OverIndex:
          dispatchNamed(P, G.Entrypoints[2], 1, &Slot, 4);
          break;
        default:
          break;
        }
        // Every case ends with a valid dispatch of Big.
        std::vector<std::uint32_t> Valid(8192, 0);
        Valid[0] = Kind == Invalid::GridAboveMax ? 5 : 2;
        Valid[8191] = 1000;
        dispatchNamed(P, G.Entrypoints[0], 1, Valid.data(), 32768);
      },
      &Closed);
  HRESULT Health = P.Device->GetDeviceRemovedReason();
  std::printf("work graph invalid Close 0x%08lx device 0x%08lx",
              static_cast<unsigned long>(Closed),
              static_cast<unsigned long>(Health));
  if (!Values.empty())
    for (UINT Word : {0u, 1u, 16u, 17u, 18u, 19u, 20u, 21u, 22u, 23u, 24u, 25u})
      std::printf(" Out[%u]=%u", Word, Values[Word]);
  std::printf("\n");
  P.expect(SUCCEEDED(Closed), "Close failed");
  bool Backing = Kind == Invalid::BackingLarge ||
                 Kind == Invalid::BackingSmall || Kind == Invalid::BackingZero;
  if (Backing && P.Owned) {
    // G1 and G4: FeMe refuses a backing range past 4 GiB in SetProgram and
    // one below its requirement when it runs, and removes the device; stock
    // runs the graph either way.
    P.DeviceRemovedExpected = true;
    P.expect(FAILED(Health), "the device survived an invalid backing range");
    return;
  }
  if (!P.ok("Device health", Health) ||
      !P.expect(!Values.empty(), "no results"))
    return;
  // Big's dispatch: two groups, or five past its maximum of two, which
  // FeMe clamps to the maximum and stock runs (G3).
  std::uint32_t Groups = Kind == Invalid::GridAboveMax && !P.Owned ? 5 : 2;
  std::uint32_t Want[OutWords] = {};
  Want[0] = Groups;
  Want[1] = Groups * (1000 + 8191);
  if (Kind == Invalid::OverAlloc) {
    // G2: four allocations against MaxRecords(2). FeMe keeps the first two.
    Want[16] = 4;
    Want[17] = 2;
    Want[18] = 3;
  } else if (Kind == Invalid::OverIndex) {
    // G2: slot 3 of a two-node array is invalid and its record dropped.
    Want[19] = 1;
    Want[23] = 2;
  }
  for (UINT Word = 0; Word < OutWords; ++Word)
    if (Values[Word] != Want[Word])
      P.fail("Out[%u] = %u, expected %u", Word, Values[Word], Want[Word]);
}

template <Invalid Kind> void exerciseInvalidCase(Probe &P) {
  exerciseInvalid(P, Kind);
}

// Run Grow with slots 0 and 1, and Late when the graph has a second
// entrypoint, and compare Out 26-30 with the graph's leaves.
void checkGrow(Probe &P, const NamedGraph &G, bool HasLeaf1, const char *What) {
  P.Case = What;
  const std::uint32_t Slots[] = {0, 1};
  auto Values = runNamed(P, G, G.Memory.MinSizeInBytes, [&] {
    dispatchNamed(P, G.Entrypoints[0], 2, Slots, 4);
    if (G.Entrypoints.size() > 1)
      dispatchNamed(P, G.Entrypoints[1], 1, nullptr, 0);
  });
  if (!P.expect(!Values.empty(), "no results"))
    return;
  std::printf("work graph %s: entrypoints", What);
  for (UINT Entry : G.Entrypoints)
    std::printf(" %u", Entry);
  std::printf(" memory %llu/%llu Out[26..30] = %u %u %u %u %u\n",
              static_cast<unsigned long long>(G.Memory.MinSizeInBytes),
              static_cast<unsigned long long>(G.Memory.MaxSizeInBytes),
              Values[26], Values[27], Values[28], Values[29], Values[30]);
  std::fflush(stdout);
  // Grow's slot 1 is valid only when the graph links Leaf1; Leaf0 adds 1
  // and Leaf1 its slot, 1; Late runs three groups.
  std::uint32_t Want[OutWords] = {};
  Want[26] = 1;
  Want[27] = HasLeaf1 ? 1 : 2;
  Want[28] = 1;
  Want[29] = HasLeaf1 ? 1 : 0;
  Want[30] = G.Entrypoints.size() > 1 ? 3 : 0;
  for (UINT Word = 0; Word < OutWords; ++Word)
    if (Values[Word] != Want[Word])
      P.fail("Out[%u] = %u, expected %u", Word, Values[Word], Want[Word]);
}

// B5 and B6: graphs that link Leaf1 and Late from the second library,
// Addition68LIB, through a collection and through an AddToStateObject
// addition.
void exerciseStateObjects(Probe &P) {
  P.Case = "state objects";
  ComPtr<ID3D12Device7> Device7;
  D3D12_SHADER_BYTECODE Addition{};
  if (!P.ok("ID3D12Device7", P.Device.As(&Device7)) ||
      !P.shader(L"Addition68LIB", Addition))
    return;
  auto AddLibrary = [&](Subobjects &S, const D3D12_SHADER_BYTECODE &Code) {
    S.add(D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY,
          D3D12_DXIL_LIBRARY_DESC{Code, 0, nullptr});
    S.add(D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE,
          D3D12_GLOBAL_ROOT_SIGNATURE{P.Global.Get()});
  };

  // B5: a collection holds the second library; the executable's graph links
  // Grow and Leaf0 from its own library and Leaf1 from the collection.
  P.Case = "collection";
  Subobjects C;
  AddLibrary(C, Addition);
  ComPtr<ID3D12StateObject> Collection;
  auto CollectionDesc = C.desc(D3D12_STATE_OBJECT_TYPE_COLLECTION);
  if (P.ok("CreateStateObject (collection)",
           Device7->CreateStateObject(&CollectionDesc,
                                      IID_PPV_ARGS(&Collection)))) {
    Subobjects E;
    AddLibrary(E, P.Library);
    E.add(D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION,
          D3D12_EXISTING_COLLECTION_DESC{Collection.Get(), 0, nullptr});
    E.workGraph(L"Collected", {L"Grow"}, {L"Leaf0", L"Leaf1"});
    NamedGraph G;
    auto ExecutableDesc = E.desc(D3D12_STATE_OBJECT_TYPE_EXECUTABLE);
    if (P.ok("CreateStateObject (executable)",
             Device7->CreateStateObject(&ExecutableDesc,
                                        IID_PPV_ARGS(&G.Object))) &&
        SUCCEEDED(describeNamedGraph(P, G, L"Collected", {L"Grow"})))
      checkGrow(P, G, true, "collection");
  }

  // B6: an addition's WORK_GRAPH names the parent's program, so the runtime
  // passes it with the DDI's ADD_TO_EXISTING_WORK_GRAPH flag. Leaf1 fills
  // Grow's second slot and Late appends an entrypoint; the parent's
  // program is unchanged.
  P.Case = "addition";
  const D3D12_STATE_OBJECT_CONFIG Config{
      D3D12_STATE_OBJECT_FLAG_ALLOW_STATE_OBJECT_ADDITIONS};
  Subobjects A;
  A.add(D3D12_STATE_SUBOBJECT_TYPE_STATE_OBJECT_CONFIG, Config);
  AddLibrary(A, P.Library);
  A.workGraph(L"Grown", {L"Grow"}, {L"Leaf0"});
  NamedGraph Parent, Child;
  auto ParentDesc = A.desc(D3D12_STATE_OBJECT_TYPE_EXECUTABLE);
  if (!P.ok("CreateStateObject (parent)",
            Device7->CreateStateObject(&ParentDesc,
                                       IID_PPV_ARGS(&Parent.Object))) ||
      FAILED(describeNamedGraph(P, Parent, L"Grown", {L"Grow"})))
    return;
  Subobjects B;
  B.add(D3D12_STATE_SUBOBJECT_TYPE_STATE_OBJECT_CONFIG, Config);
  AddLibrary(B, Addition);
  // Stock crashes (access violation) in AddToStateObject when an addition
  // adds an entrypoint, so only FeMe's addition adds Late.
  if (P.Owned)
    B.workGraph(L"Grown", {L"Late"}, {L"Leaf1"});
  else
    B.workGraph(L"Grown", {}, {L"Leaf1"});
  auto AdditionDesc = B.desc(D3D12_STATE_OBJECT_TYPE_EXECUTABLE);
  if (!P.ok("AddToStateObject",
            Device7->AddToStateObject(&AdditionDesc, Parent.Object.Get(),
                                      IID_PPV_ARGS(&Child.Object))) ||
      FAILED(P.Owned
                 ? describeNamedGraph(P, Child, L"Grown", {L"Grow", L"Late"})
                 : describeNamedGraph(P, Child, L"Grown", {L"Grow"})))
    return;
  P.Case = "addition";
  P.expect(std::memcmp(&Parent.Identifier, &Child.Identifier,
                       sizeof(Child.Identifier)) != 0,
           "the addition's program has the parent's identifier");
  P.expect(Child.Index == Parent.Index, "the graph index changed");
  P.expect(Child.Entrypoints[0] == Parent.Entrypoints[0] &&
               (Child.Entrypoints.size() < 2 || Child.Entrypoints[1] == 1),
           "entrypoint indices are not stable and appended");
  checkGrow(P, Parent, false, "parent");
  checkGrow(P, Child, true, "addition");
  checkGrow(P, Parent, false, "parent after addition");
}

// B9: the released runtimes (inbox D3D12Core and Agility SDK 1.619) refuse a
// lib_6_8 compute export in a state object before calling the driver, with
// or without a GENERIC_PROGRAM subobject naming it, so neither driver sees a
// generic program. FeMe refuses the subobject (E_NOTIMPL) if a runtime
// passes it.
void exerciseGenericProgram(Probe &P) {
  ComPtr<ID3D12Device7> Device7;
  D3D12_SHADER_BYTECODE Generic{};
  if (!P.ok("ID3D12Device7", P.Device.As(&Device7)) ||
      !P.shader(L"Generic68LIB", Generic))
    return;
  for (bool Program : {false, true}) {
    P.Case = Program ? "generic program" : "compute export";
    Subobjects S;
    S.add(D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY,
          D3D12_DXIL_LIBRARY_DESC{Generic, 0, nullptr});
    S.add(D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE,
          D3D12_GLOBAL_ROOT_SIGNATURE{P.Global.Get()});
    LPCWSTR Exports[] = {S.name(L"Generic")};
    if (Program)
      S.add(D3D12_STATE_SUBOBJECT_TYPE_GENERIC_PROGRAM,
            D3D12_GENERIC_PROGRAM_DESC{S.name(L"GenericProgram"), 1, Exports, 0,
                                       nullptr});
    ComPtr<ID3D12StateObject> Object;
    auto Desc = S.desc(D3D12_STATE_OBJECT_TYPE_EXECUTABLE);
    HRESULT Hr = Device7->CreateStateObject(&Desc, IID_PPV_ARGS(&Object));
    if (Hr != E_INVALIDARG)
      P.fail("CreateStateObject returned 0x%08lx, not the runtime's "
             "E_INVALIDARG",
             Hr);
  }
  // SetProgram's GENERIC_PIPELINE type reaches the driver. No generic
  // program exists to name, so FeMe refuses it and removes the device; stock
  // records a pipeline-state bind of the null program it reads from the
  // identifier and closes the list.
  P.Case = "generic pipeline";
  P.begin();
  D3D12_SET_PROGRAM_DESC Set{D3D12_PROGRAM_TYPE_GENERIC_PIPELINE};
  P.Current->SetProgram(&Set);
  HRESULT Closed = P.Current->Close();
  HRESULT Health = P.Device->GetDeviceRemovedReason();
  std::printf("generic pipeline Close 0x%08lx device 0x%08lx\n",
              static_cast<unsigned long>(Closed),
              static_cast<unsigned long>(Health));
  P.expect(SUCCEEDED(Closed), "Close failed");
  if (P.Owned) {
    P.DeviceRemovedExpected = true;
    P.expect(FAILED(Health), "the device survived a generic pipeline");
  }
}

//===----------------------------------------------------------------------===//
// wg-corpus: WorkGraphCorpus.hlsl's scenes compared with a CPU render of the
// same graph and with stock golden hashes (row H2).
//===----------------------------------------------------------------------===//

constexpr UINT CorpusWidth = 64, CorpusHeight = 48;
constexpr UINT CorpusPixels = CorpusWidth * CorpusHeight;
constexpr UINT CorpusWords = CorpusPixels + 6;
// Spiral's NodeMaxRecursionDepth.
constexpr UINT CorpusSpiralDepth = 15;

struct CorpusFrame {
  std::uint32_t CX, CY, R2, Period;
};
struct CorpusSpiral {
  std::int32_t X, Y, DX, DY;
  std::uint32_t Steps;
};
static_assert(sizeof(CorpusSpiral) == 20);

struct CorpusScene {
  const char *Name;
  CorpusFrame Frame;
  std::array<CorpusSpiral, 4> Spirals;
  // Captured from stock WARP.
  std::uint64_t Golden;
};

const CorpusScene CorpusScenes[] = {
    {"centered",
     {32, 24, 196, 7},
     {{{4, 4, 2, 0, 15},
       {58, 40, -2, 0, 15},
       {6, 40, 0, -2, 14},
       {56, 6, 0, 2, 13}}},
     0xf8522066b7817464ull},
    {"shifted",
     {18, 30, 324, 5},
     {{{40, 4, 1, 1, 15},
       {60, 44, -1, 0, 11},
       {2, 2, 0, 1, 9},
       {40, 4, 1, 1, 15}}},
     0x2ab2b0790d57e7bbull},
    {"small",
     {50, 12, 49, 9},
     {{{30, 30, 3, 0, 15},
       {30, 30, -3, 0, 15},
       {10, 10, 0, 3, 12},
       {50, 40, 0, -3, 12}}},
     0x9f67db5c51770ea2ull},
};

// The image WorkGraphCorpus.hlsl renders for one Frame record and the
// Spiral records, or an empty vector if a pixel's fields could carry.
Words corpusImage(const CorpusScene &S) {
  Words Img(CorpusWords, 0);
  const CorpusFrame &F = S.Frame;
  std::uint32_t Tiles[8 * 6] = {};
  for (UINT Y = 0; Y < CorpusHeight; ++Y)
    for (UINT X = 0; X < CorpusWidth; ++X) {
      UINT Index = Y * CorpusWidth + X;
      Img[Index] += X * 4 | (Y * 5) << 8;
      int DX = int(X) - int(F.CX), DY = int(Y) - int(F.CY);
      std::uint32_t D2 = std::uint32_t(DX * DX + DY * DY);
      bool Disc = D2 < F.R2;
      bool Stripe = !Disc && (X + Y) % F.Period < 2;
      UINT Slot = (X / 8 + Y / 8) & 1;
      if (Disc) {
        std::uint32_t Value = 255 - D2 * 255 / F.R2;
        Img[Index] += Value << 16;
        Img[CorpusPixels] += Value;
        Img[CorpusPixels + 4] += Value > 200;
        Img[CorpusPixels + 5] += Value;
        ++Tiles[(Y / 8) * 8 + X / 8];
      }
      if (Stripe) {
        Img[Index] |= Slot ? 1u << 31 : 1u << 24;
        Img[CorpusPixels + 1] += Slot + 1;
      }
    }
  for (UINT T = 0; T < 48; ++T) {
    if (!Tiles[T])
      continue;
    UINT Grid = std::min<UINT>(1 + Tiles[T] / 24, 3);
    for (UINT G = 0; G < Grid; ++G) {
      for (UINT Lane = 0; Lane < 8; ++Lane)
        Img[(T / 8) * 8 * CorpusWidth + (T % 8) * 8 + Lane] |= 1u << (28 + G);
      ++Img[CorpusPixels + 2];
    }
  }
  std::vector<UINT> Visits(CorpusPixels, 0);
  for (CorpusSpiral R : S.Spirals) {
    for (UINT Depth = 0;; ++Depth) {
      if (std::uint32_t(R.X) < CorpusWidth && std::uint32_t(R.Y) < CorpusHeight)
        ++Visits[R.Y * CorpusWidth + R.X];
      ++Img[CorpusPixels + 3];
      if (!R.Steps || Depth == CorpusSpiralDepth)
        break;
      if (R.Steps % 4 == 0)
        R = {R.X, R.Y, -R.DY, R.DX, R.Steps};
      R.X += R.DX;
      R.Y += R.DY;
      --R.Steps;
    }
  }
  for (UINT I = 0; I < CorpusPixels; ++I) {
    if (Visits[I] > 7)
      return {};
    Img[I] += Visits[I] << 25;
  }
  return Img;
}

std::uint64_t fnv1a(const Words &Values) {
  std::uint64_t Hash = 0xcbf29ce484222325ull;
  for (std::uint32_t W : Values)
    for (UINT B = 0; B < 4; ++B)
      Hash = (Hash ^ ((W >> (8 * B)) & 0xFF)) * 0x100000001b3ull;
  return Hash;
}

void checkCorpus(Probe &P, const CorpusScene &S, const char *Path,
                 const Words &Got) {
  P.Case = std::string("corpus ") + S.Name + " (" + Path + ")";
  Words Want = corpusImage(S);
  if (!P.expect(!Want.empty(), "a spiral visits a pixel more than 7 times") ||
      !P.expect(Got.size() == CorpusWords, "no image"))
    return;
  for (UINT I = CorpusPixels; I < CorpusWords; ++I)
    P.expect(Want[I] != 0, "the scene leaves a node idle");
  UINT Mismatches = 0;
  for (UINT I = 0; I < CorpusWords; ++I)
    if (Got[I] != Want[I] && Mismatches++ < 8) {
      if (I < CorpusPixels)
        P.fail("pixel (%u, %u) = 0x%08x, expected 0x%08x", I % CorpusWidth,
               I / CorpusWidth, Got[I], Want[I]);
      else
        P.fail("total %u = %u, expected %u", I - CorpusPixels, Got[I], Want[I]);
    }
  std::uint64_t Hash = fnv1a(Got);
  if (Hash != S.Golden) {
    P.fail("hash 0x%016llx, expected 0x%016llx",
           static_cast<unsigned long long>(Hash),
           static_cast<unsigned long long>(S.Golden));
    return;
  }
  if (!Mismatches)
    std::printf("Work graph corpus %s (%s): shade %u, stripes %u, tile groups "
                "%u, spiral launches %u, core %u, halo %u; matches stock\n",
                S.Name, Path, Got[CorpusPixels], Got[CorpusPixels + 1],
                Got[CorpusPixels + 2], Got[CorpusPixels + 3],
                Got[CorpusPixels + 4], Got[CorpusPixels + 5]);
}

// Seven renders of three scenes: each scene from CPU records in one
// multi-node dispatch, and the first also through two single-node
// dispatches on a compute list, GPU records and a bundle, and the second
// through GPU records on a compute list. Every path renders its scene's
// image.
void exerciseCorpus(Probe &P) {
  P.Case = "corpus graph";
  NamedGraph G;
  if (!P.ok("CreateStateObject (corpus)",
            createNamedGraph(
                P, G, L"Corpus", {L"Frame", L"Spiral"},
                {L"Disc", L"Halo", L"Stripe0", L"Stripe1", L"Tile", L"Core"})))
    return;
  std::printf("work graph corpus memory min %llu max %llu\n",
              G.Memory.MinSizeInBytes, G.Memory.MaxSizeInBytes);
  auto Backing = P.uav(std::max<UINT64>(G.Memory.MinSizeInBytes, 8));
  auto Image = P.uav(CorpusWords * 4);
  auto Zero = P.upload(nullptr, CorpusWords * 4);
  if (!Backing || !Image || !Zero)
    return;
  auto Bind = [&] {
    P.Current->SetComputeRootSignature(P.Global.Get());
    P.Current->SetComputeRootUnorderedAccessView(0,
                                                 Image->GetGPUVirtualAddress());
    P.Current->SetComputeRoot32BitConstant(1, GlobalValue, 0);
    setNamedProgram(P, G, Backing.Get(), Backing->GetDesc().Width);
  };
  auto CPUInputs = [&](const CorpusScene &S) {
    return std::array<D3D12_NODE_CPU_INPUT, 2>{
        {{G.Entrypoints[0], 1, &S.Frame, sizeof(CorpusFrame)},
         {G.Entrypoints[1], UINT(S.Spirals.size()), S.Spirals.data(),
          sizeof(CorpusSpiral)}}};
  };
  auto MultiCPU = [&](const std::array<D3D12_NODE_CPU_INPUT, 2> &Inputs) {
    D3D12_DISPATCH_GRAPH_DESC Desc{};
    Desc.Mode = D3D12_DISPATCH_MODE_MULTI_NODE_CPU_INPUT;
    Desc.MultiNodeCPUInput = {UINT(Inputs.size()), Inputs.data(),
                              sizeof(D3D12_NODE_CPU_INPUT)};
    P.Current->DispatchGraph(&Desc);
  };
  // GPU records for each entry, and a MULTI_NODE_GPU_INPUT naming them.
  auto MultiGPU = [&](const CorpusScene &S) -> D3D12_GPU_VIRTUAL_ADDRESS {
    auto Frame = P.upload(&S.Frame, sizeof(S.Frame));
    auto Spirals = P.upload(S.Spirals.data(), sizeof(S.Spirals));
    if (!Frame || !Spirals)
      return 0;
    const D3D12_NODE_GPU_INPUT Inputs[] = {
        {G.Entrypoints[0],
         1,
         {Frame->GetGPUVirtualAddress(), sizeof(CorpusFrame)}},
        {G.Entrypoints[1],
         UINT(S.Spirals.size()),
         {Spirals->GetGPUVirtualAddress(), sizeof(CorpusSpiral)}}};
    auto Array = P.upload(Inputs, sizeof(Inputs));
    if (!Array)
      return 0;
    D3D12_MULTI_NODE_GPU_INPUT Multi{
        UINT(std::size(Inputs)),
        {Array->GetGPUVirtualAddress(), sizeof(D3D12_NODE_GPU_INPUT)}};
    auto Desc = P.upload(&Multi, sizeof(Multi));
    return Desc ? Desc->GetGPUVirtualAddress() : 0;
  };
  auto Render = [&](const CorpusScene &S, const char *Path, bool Compute,
                    const std::function<void()> &Record) {
    P.Case = std::string("corpus ") + S.Name + " (" + Path + ")";
    auto Readback =
        P.buffer(D3D12_HEAP_TYPE_READBACK, CorpusWords * 4,
                 D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!Readback)
      return;
    P.begin(Compute);
    P.transition(Image.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                 D3D12_RESOURCE_STATE_COPY_DEST);
    P.Current->CopyBufferRegion(Image.Get(), 0, Zero.Get(), 0, CorpusWords * 4);
    P.transition(Image.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Record();
    P.uavBarrier(Image.Get());
    P.transition(Image.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                 D3D12_RESOURCE_STATE_COPY_SOURCE);
    P.Current->CopyBufferRegion(Readback.Get(), 0, Image.Get(), 0,
                                CorpusWords * 4);
    P.transition(Image.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (!P.submit())
      return;
    Words Got(CorpusWords);
    void *Mapped = nullptr;
    if (!P.ok("Map corpus readback", Readback->Map(0, nullptr, &Mapped)))
      return;
    std::memcpy(Got.data(), Mapped, CorpusWords * 4);
    Readback->Unmap(0, nullptr);
    checkCorpus(P, S, Path, Got);
  };

  for (const CorpusScene &S : CorpusScenes) {
    auto Inputs = CPUInputs(S);
    Render(S, "multi-node CPU input", false, [&] {
      Bind();
      MultiCPU(Inputs);
    });
  }
  const CorpusScene &First = CorpusScenes[0];
  auto FirstInputs = CPUInputs(First);
  Render(First, "node CPU inputs, compute list", true, [&] {
    Bind();
    for (const auto &Input : FirstInputs) {
      D3D12_DISPATCH_GRAPH_DESC Desc{};
      Desc.Mode = D3D12_DISPATCH_MODE_NODE_CPU_INPUT;
      Desc.NodeCPUInput = Input;
      P.Current->DispatchGraph(&Desc);
    }
  });
  for (UINT I : {0u, 1u}) {
    D3D12_GPU_VIRTUAL_ADDRESS Multi = MultiGPU(CorpusScenes[I]);
    if (!Multi)
      return;
    Render(CorpusScenes[I],
           I ? "multi-node GPU input, compute list" : "multi-node GPU input",
           I != 0, [&] {
             Bind();
             D3D12_DISPATCH_GRAPH_DESC Desc{};
             Desc.Mode = D3D12_DISPATCH_MODE_MULTI_NODE_GPU_INPUT;
             Desc.MultiNodeGPUInput = Multi;
             P.Current->DispatchGraph(&Desc);
           });
  }

  P.Case = "corpus bundle";
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList10> Bundle;
  if (!P.ok("Bundle allocator",
            P.Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_BUNDLE,
                                             IID_PPV_ARGS(&Allocator))) ||
      !P.ok("Bundle", P.Device->CreateCommandList(
                          0, D3D12_COMMAND_LIST_TYPE_BUNDLE, Allocator.Get(),
                          nullptr, IID_PPV_ARGS(&Bundle))))
    return;
  P.Current = Bundle.Get();
  Bind();
  MultiCPU(FirstInputs);
  if (!P.ok("Bundle close", Bundle->Close()))
    return;
  Render(First, "bundle", false, [&] {
    P.Current->SetComputeRootSignature(P.Global.Get());
    P.Current->ExecuteBundle(Bundle.Get());
  });
}

using Exercise = void (*)(Probe &);
struct ModeEntry {
  const wchar_t *Name;
  Exercise Run;
};
const ModeEntry Modes[] = {
    {L"wg-caps", exerciseCaps},
    {L"wg-launch", exerciseLaunch},
    {L"wg-inputs", exerciseInputs},
    {L"wg-bundle", exerciseBundle},
    {L"wg-limits", exerciseLimits},
    {L"wg-backing-large", exerciseInvalidCase<Invalid::BackingLarge>},
    {L"wg-backing-small", exerciseInvalidCase<Invalid::BackingSmall>},
    {L"wg-backing-zero", exerciseInvalidCase<Invalid::BackingZero>},
    {L"wg-grid-above-max", exerciseInvalidCase<Invalid::GridAboveMax>},
    {L"wg-bad-cpu-entry", exerciseInvalidCase<Invalid::BadCPUEntry>},
    {L"wg-bad-gpu-entry", exerciseInvalidCase<Invalid::BadGPUEntry>},
    {L"wg-over-alloc", exerciseInvalidCase<Invalid::OverAlloc>},
    {L"wg-over-index", exerciseInvalidCase<Invalid::OverIndex>},
    {L"wg-ray-program", exerciseInvalidCase<Invalid::RayProgram>},
    {L"wg-state-objects", exerciseStateObjects},
    {L"wg-generic-program", exerciseGenericProgram},
    {L"wg-corpus", exerciseCorpus},
};
} // namespace

bool isGraphicsWorkGraphMode(const wchar_t *Mode) {
  for (const auto &M : Modes)
    if (std::wcscmp(Mode, M.Name) == 0)
      return true;
  return false;
}

HRESULT exerciseGraphicsWorkGraph(ID3D12Device *Device,
                                  ID3D12CommandQueue *Queue,
                                  const wchar_t *Mode, const wchar_t *Prefix) {
  Probe P;
  P.Prefix = Prefix ? Prefix : L"";
  HRESULT Result = P.init(Device, Queue);
  if (FAILED(Result))
    return Result;
  for (const auto &M : Modes)
    if (std::wcscmp(Mode, M.Name) == 0)
      M.Run(P);
  if (!P.DeviceRemovedExpected)
    P.ok("Device health", P.Device->GetDeviceRemovedReason());
  return check("Work graphs", P.Result);
}
