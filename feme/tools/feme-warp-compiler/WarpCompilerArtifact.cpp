//===- WarpCompilerArtifact.cpp - Admitted transported code
//----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "WarpCompilerArtifact.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <psapi.h>
#include <type_traits>
#include <utility>

using namespace feme::warp::transport;

namespace {
constexpr std::uint32_t ControlPacketSlack = 64;

bool error(const char *Operation) {
  std::fprintf(stderr, "%s failed: %lu\n", Operation, GetLastError());
  return false;
}

SIZE_T allocationBytes(SIZE_T Bytes) {
  SYSTEM_INFO System{};
  GetSystemInfo(&System);
  auto Alignment = SIZE_T(System.dwAllocationGranularity);
  return (Bytes + Alignment - 1) / Alignment * Alignment;
}
} // namespace

CompilerArtifact::CompilerArtifact(const FeMeWarpMemoryCallbacks &Memory,
                                   unsigned *CleanupCounter)
    : CleanupCounter(CleanupCounter), OwnerBacking(CleanupCounter),
      CodeBacking(CleanupCounter), Imports(CleanupCounter), Memory(Memory),
      Metadata(CleanupCounter) {}

CompilerArtifact::~CompilerArtifact() { release(); }

void CompilerArtifactDeleter::operator()(CompilerArtifact *Artifact) const {
  TransportStorage Backing;
  Backing.swap(Artifact->OwnerBacking);
  Artifact->~CompilerArtifact();
}

std::int32_t feme::warp::transport::createCompilerArtifact(
    CompilerArtifactOwner &Output, const FeMeWarpMemoryCallbacks &Memory,
    unsigned *CleanupCounter) {
  if (Output) {
    std::fputs("Compiler artifact output is not empty\n", stderr);
    return E_INVALIDARG;
  }
  const auto Callbacks = Memory;
  TransportStorage Backing(CleanupCounter);
  auto Result = Backing.reserve(&Callbacks, sizeof(CompilerArtifact));
  if (Result)
    return Result;
  auto *Artifact =
      new (Backing.Data) CompilerArtifact(Callbacks, CleanupCounter);
  Artifact->OwnerBacking.swap(Backing);
  Output.reset(Artifact);
  return S_OK;
}

void CompilerModuleArray::retain() {
  Storage.retain();
  Data = nullptr;
  Bytes = 0;
}

std::int32_t CompilerModuleArray::release() {
  auto Result = Storage.release();
  Data = nullptr;
  Bytes = 0;
  return Result;
}

std::int32_t CompilerModuleArray::reserve(const FeMeWarpMemoryCallbacks &Memory,
                                          SIZE_T Count, SIZE_T Used) {
  if (Used > Bytes / sizeof(HMODULE))
    return E_INVALIDARG;
  if (Count > std::numeric_limits<SIZE_T>::max() / sizeof(HMODULE))
    return E_OUTOFMEMORY;
  if (Count * sizeof(HMODULE) <= Bytes)
    return S_OK;
  TransportStorage Next{CleanupCounter};
  auto Result = Next.reserve(&Memory, Count * sizeof(HMODULE));
  if (FAILED(Result))
    return Result;
  auto *Rows = reinterpret_cast<HMODULE *>(Next.Data);
  std::uninitialized_value_construct_n(Rows, Next.Bytes / sizeof(HMODULE));
  if (Used)
    std::copy_n(Data, Used, Rows);
  Result = release();
  Storage.swap(Next);
  Data = reinterpret_cast<HMODULE *>(Storage.Data);
  Bytes = Storage.Bytes;
  return Result;
}
void CompilerArtifact::release() {
  Reflection = {};
  Ranges = {};
  SignatureElements = {};
  SignatureIDs = {};
  MetadataReceived = MetadataExtent = 0;
  bool UnwindFailed = false;
#ifdef _WIN64
  for (auto &S : Sections) {
    if (S.Registered &&
        !RtlDeleteFunctionTable(reinterpret_cast<PRUNTIME_FUNCTION>(
            static_cast<unsigned char *>(Base) + S.Offset))) {
      std::fputs("Delete transported unwind table failed\n", stderr);
      if (CleanupCounter)
        ++*CleanupCounter;
      UnwindFailed = true;
    }
    S.Registered = false;
  }
#endif
  Sections = InlineRows;
  Count = 0;
  Sealed = false;
  if (UnwindFailed) {
    // Live unwind tables can still reference this mapping and its imports.
    CodeBacking.retain();
    Imports.retain();
    Metadata.retain();
    Base = nullptr;
    ImportCount = 0;
    return;
  }
  CodeBacking.release();
  Base = nullptr;
  Capacity = CodeCapacity = 0;
  bool ImportFailed = false;
  for (SIZE_T I = 0; I < ImportCount; ++I)
    if (!FreeLibrary(Imports.Data[I])) {
      error("Release executor symbol module");
      if (CleanupCounter)
        ++*CleanupCounter;
      ImportFailed = true;
    }
  ImportCount = 0;
  if (ImportFailed)
    Imports.retain();
  else
    Imports.release();
  Metadata.release();
}

void CompilerArtifact::convertRanges() {
  for (unsigned I = 0; I < Reflection.RangeCount; ++I) {
    const auto &R = Reflection.Ranges[I];
    Ranges[I] = {R.Space,
                 R.Register,
                 R.Count,
                 R.HeapBase,
                 feme::cpu::BoundResourceClass(R.Class),
                 feme::cpu::BoundResourceNamespace(R.Namespace)};
  }
}

feme::warp::RuntimeShaderDesc CompilerArtifact::describeStage(
    const Message &M, feme::cpu::ExecutableStage::StorageOwner Storage) {
  if (!Sealed) {
    convertRanges();
    Sealed = true;
  }
  feme::warp::RuntimeShaderDesc Desc(std::move(Storage));
  Desc.Stage = feme::ShaderStage(Reflection.Stage);
  auto &Info = Desc.Resources;
  Info.EntryName = llvm::StringRef(
      reinterpret_cast<const char *>(Reflection.Metadata.data() +
                                     Reflection.EntryName.Offset),
      Reflection.EntryName.Size);
  Info.RootConstantSize = Reflection.RootConstantSize;
  Info.RootConstantSpace = Reflection.RootConstantSpace;
  Info.RootConstantRegister = Reflection.RootConstantRegister;
  Info.RootConstantMinOffset = Reflection.RootConstantMinOffset;
  Info.UsesSamplerHeap = Reflection.UsesSamplerHeap;
  Info.StaticHeapIndices = {Reflection.StaticHeapIndices.data(),
                            Reflection.StaticHeapIndexCount};
  Info.ReservedResourceHeapSize = Reflection.HeapSize[0];
  Info.ReservedImageHeapSize = Reflection.HeapSize[1];
  Info.ReservedSamplerHeapSize = Reflection.HeapSize[2];
  Info.BoundRanges = {Ranges.data(), Reflection.RangeCount};
  Desc.EntryFn = reinterpret_cast<void *>(static_cast<std::uintptr_t>(M.Entry));
  Desc.WaveSize = M.Info.WaveSize;
  Desc.GroupSize = {Reflection.GroupSize[0], Reflection.GroupSize[1],
                    Reflection.GroupSize[2]};
  Desc.Shared = {Reflection.SharedSize, Reflection.SharedAlignment};
  Desc.SideEffectFlags = Reflection.SideEffectFlags;
  Desc.Signature = {Reflection.Metadata.data() + Reflection.Signature.Offset,
                    Reflection.Signature.Size};
  Desc.SupportsExecutionGuard = M.ExecutionFlags & 1;
  Desc.SupportsRuntimeBindings = M.ExecutionFlags & 2;
  Desc.Requirements = getBindings();
  Desc.UsesNativeImageOrSamplerHeap = Reflection.UsesNativeImageOrSamplerHeap;
  return Desc;
}

std::int32_t CompilerArtifact::allocateArena(SIZE_T Bytes) {
  if (Base) {
    std::fputs("Executable arena already initialized\n", stderr);
    return E_UNEXPECTED;
  }
  auto Result = CodeBacking.reserve(&Memory, Bytes);
  if (FAILED(Result)) {
    std::fputs("FeMe WARP compiler: parent executable arena admission failed\n",
               stderr);
    return Result;
  }
  Base = CodeBacking.Data;
  Capacity = CodeBacking.Bytes;
  CodeCapacity = Capacity - ScratchCapacity;
  return S_OK;
}

std::int32_t CompilerArtifact::planCapacity(const ArenaPlan &Plan,
                                            SIZE_T &Bytes, SIZE_T &RowBytes) {
  SYSTEM_INFO System{};
  GetSystemInfo(&System);
  UINT64 Packed = 0, Alignment = 1;
  constexpr auto Maximum = std::numeric_limits<SIZE_T>::max();
  if (!Plan.SectionCount || Plan.SectionCount > UINT32_MAX)
    return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
  for (unsigned I = 0; I < 3; ++I) {
    auto A = Plan.Alignment[I];
    if (!A || (A & (A - 1)) || A > System.dwAllocationGranularity)
      return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    if (Plan.Bytes[I] > Maximum - Packed)
      return E_OUTOFMEMORY;
    Packed += Plan.Bytes[I];
    Alignment = std::max(Alignment, A);
  }
  if (!Packed)
    return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
  // Each admitted section adds at most one alignment gap, its guard and
  // one protection-page rounding gap to RuntimeDyld's declared storage.
  auto PerSection = Alignment - 1 + Guard.size() + System.dwPageSize - 1;
  if (Plan.SectionCount > Maximum / PerSection)
    return E_OUTOFMEMORY;
  auto Padding = Plan.SectionCount * PerSection;
  if (Plan.SectionCount >
      (Maximum - System.dwAllocationGranularity + 1) / sizeof(Section))
    return E_OUTOFMEMORY;
  RowBytes = allocationBytes(SIZE_T(Plan.SectionCount) * sizeof(Section));
  for (auto Extra : {Padding, UINT64(ScratchCapacity), UINT64(RowBytes)}) {
    if (Extra > Maximum - Packed)
      return E_OUTOFMEMORY;
    Packed += Extra;
  }
  if (Packed > Maximum - System.dwAllocationGranularity + 1)
    return E_OUTOFMEMORY;
  Bytes = allocationBytes(SIZE_T(Packed));
  return S_OK;
}

std::int32_t CompilerArtifact::transfer(Message &M) {
  if (Sealed)
    return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
  auto &P = M.Transfer;
  ++Transfers;
  if (P.Operation == Request::MetadataReserve) {
    const auto Header = M.Reflection;
    const auto Packet = P;
    ReflectionLayout Layout;
    auto Result = reflectionLayout(Header, Layout);
    if (FAILED(Result))
      return Result;
    if (Metadata.Data || Packet.Section || Packet.Offset || Packet.Address ||
        Packet.Alignment || !Packet.Size || Packet.Size != Layout.Bytes)
      return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    using NativeRange = feme::cpu::BoundResourceRange;
    static_assert(std::is_trivially_copyable_v<NativeRange> &&
                  std::is_trivially_destructible_v<NativeRange>);
    if (Layout.Bytes > SIZE_MAX - (alignof(NativeRange) - 1))
      return E_OUTOFMEMORY;
    auto Converted = (Layout.Bytes + alignof(NativeRange) - 1) &
                     ~(SIZE_T(alignof(NativeRange)) - 1);
    if (Header.RangeCount > (SIZE_MAX - Converted) / sizeof(NativeRange))
      return E_OUTOFMEMORY;
    auto Bytes = Converted + SIZE_T(Header.RangeCount) * sizeof(NativeRange);
    auto AppendScratch = [&](SIZE_T Count, SIZE_T Size, SIZE_T Alignment,
                             SIZE_T &Offset) {
      if (Bytes > SIZE_MAX - (Alignment - 1))
        return false;
      Offset = (Bytes + Alignment - 1) & ~(Alignment - 1);
      if (Count > (SIZE_MAX - Offset) / Size)
        return false;
      Bytes = Offset + Count * Size;
      return true;
    };
    using Element = feme::SignatureElementView;
    static_assert(std::is_trivially_destructible_v<Element>);
    if (Header.SignatureElementCount &&
        (Header.Signature.Offset > Header.MetadataSize ||
         Header.Signature.Size >
             Header.MetadataSize - Header.Signature.Offset ||
         Header.Signature.Size < 2 * sizeof(std::uint32_t) ||
         Header.SignatureElementCount >
             (Header.Signature.Size - 2 * sizeof(std::uint32_t)) /
                 (feme::SignatureElementFixedFieldCount *
                  sizeof(std::uint32_t))))
      return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    SIZE_T ElementsOffset = 0, IDsOffset = 0;
    if (!AppendScratch(Header.SignatureElementCount, sizeof(Element),
                       alignof(Element), ElementsOffset) ||
        !AppendScratch(Header.SignatureElementCount, sizeof(std::uint32_t),
                       alignof(std::uint32_t), IDsOffset))
      return E_OUTOFMEMORY;
    Result = Metadata.reserve(&Memory, Bytes);
    if (FAILED(Result)) {
      std::fputs("FeMe WARP compiler: parent reflection admission failed\n",
                 stderr);
      return Result;
    }
    static_cast<RemoteReflection &>(Reflection) = Header;
    Reflection.Ranges = {
        reinterpret_cast<RemoteRange *>(Metadata.Data + Layout.Ranges),
        Header.RangeCount};
    Reflection.Requirements = {reinterpret_cast<RemoteRequirement *>(
                                   Metadata.Data + Layout.Requirements),
                               Header.RequirementCount};
    Reflection.StaticHeapIndices = {
        reinterpret_cast<std::uint32_t *>(Metadata.Data + Layout.Indices),
        Header.StaticHeapIndexCount};
    Reflection.Metadata = {Metadata.Data + Layout.Metadata,
                           SIZE_T(Header.MetadataSize)};
    Ranges = {reinterpret_cast<NativeRange *>(Metadata.Data + Converted),
              Header.RangeCount};
    SignatureElements = {
        reinterpret_cast<Element *>(Metadata.Data + ElementsOffset),
        Header.SignatureElementCount};
    SignatureIDs = {
        reinterpret_cast<std::uint32_t *>(Metadata.Data + IDsOffset),
        Header.SignatureElementCount};
    // Start typed row lifetimes before receiving their byte representations.
    std::uninitialized_value_construct_n(Reflection.Ranges.data(),
                                         Reflection.Ranges.size());
    std::uninitialized_value_construct_n(Reflection.Requirements.data(),
                                         Reflection.Requirements.size());
    std::uninitialized_value_construct_n(Reflection.StaticHeapIndices.data(),
                                         Reflection.StaticHeapIndices.size());
    std::uninitialized_value_construct_n(Ranges.data(), Ranges.size());
    std::uninitialized_value_construct_n(SignatureElements.data(),
                                         SignatureElements.size());
    std::uninitialized_value_construct_n(SignatureIDs.data(),
                                         SignatureIDs.size());
    MetadataExtent = Layout.Bytes;
    return S_OK;
  }
  if (P.Operation == Request::MetadataCopy) {
    const auto Packet = P;
    if (!Metadata.Data || Packet.Section || Packet.Address ||
        Packet.Alignment || !Packet.Size || Packet.Size > M.Payload.size() ||
        Packet.Offset != MetadataReceived ||
        Packet.Size > MetadataExtent - MetadataReceived)
      return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    std::memcpy(Metadata.Data + MetadataReceived, M.Payload.data(),
                SIZE_T(Packet.Size));
    MetadataReceived += SIZE_T(Packet.Size);
    return S_OK;
  }
  if (P.Operation != Request::Symbol &&
      ++SectionTransfers >
          Sections.size() * 4 + Capacity / PacketSize + ControlPacketSlack)
    return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
  if (P.Operation == Request::Reserve) {
    if (Base || Count || P.Size != sizeof(ArenaPlan) || P.Section || P.Offset ||
        P.Address || P.Alignment)
      return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    ArenaPlan Plan{};
    std::memcpy(&Plan, M.Payload.data(), sizeof(Plan));
    SIZE_T Bytes = 0, RowBytes = 0;
    auto Result = planCapacity(Plan, Bytes, RowBytes);
    if (FAILED(Result))
      return Result;
    Result = allocateArena(Bytes);
    if (FAILED(Result))
      return Result;
    CodeCapacity = Capacity - ScratchCapacity - RowBytes;
    auto *Rows = reinterpret_cast<Section *>(
        static_cast<unsigned char *>(Base) + CodeCapacity + ScratchCapacity);
    for (SIZE_T I = 0; I < Plan.SectionCount; ++I)
      new (Rows + I) Section;
    Sections = {Rows, SIZE_T(Plan.SectionCount)};
    std::printf("Artifact declared arena packed=%llu/%llu/%llu "
                "alignment=%llu/%llu/%llu "
                "sections=%llu metadata=%zu "
                "capacity=%zu precharged=1: PASS\n",
                Plan.Bytes[0], Plan.Bytes[1], Plan.Bytes[2], Plan.Alignment[0],
                Plan.Alignment[1], Plan.Alignment[2], Plan.SectionCount,
                RowBytes, Capacity);
    return S_OK;
  }
  if (P.Operation == Request::Symbol) {
    if (P.Size < 2 || P.Size > M.Payload.size() || P.Section || P.Offset ||
        P.Address || P.Alignment || M.Payload[SIZE_T(P.Size) - 1] ||
        std::memchr(M.Payload.data(), 0, SIZE_T(P.Size) - 1))
      return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    // Keep space for both temporary module references if cleanup fails.
    auto Result = Imports.reserve(Memory, ImportCount + 2, ImportCount);
    if (FAILED(Result))
      return Result;
    CompilerModuleArray Modules(CleanupCounter);
    DWORD Needed = 0;
    for (;;) {
      auto Supplied = DWORD(
          std::min(Modules.Bytes, SIZE_T(std::numeric_limits<DWORD>::max())));
      if (!EnumProcessModules(GetCurrentProcess(), Modules.Data, Supplied,
                              &Needed)) {
        auto LastError = GetLastError();
        error("Enumerate executor modules");
        return LastError ? HRESULT_FROM_WIN32(LastError) : E_UNEXPECTED;
      }
      if (!Needed || Needed % sizeof(HMODULE))
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
      if (Needed <= Modules.Bytes)
        break;
      auto Result = Modules.reserve(Memory, Needed / sizeof(HMODULE));
      if (FAILED(Result))
        return Result;
    }
    const auto *Name = reinterpret_cast<const char *>(M.Payload.data());
    const auto *Lookup = Name;
    for (unsigned I = 0; I < Needed / sizeof(HMODULE); ++I) {
      HMODULE Module = nullptr;
      if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                              reinterpret_cast<LPCWSTR>(Modules.Data[I]),
                              &Module)) {
        auto LastError = GetLastError();
        error("Pin executor lookup module");
        return LastError ? HRESULT_FROM_WIN32(LastError) : E_UNEXPECTED;
      }
      auto Address = GetProcAddress(Module, Lookup);
      HMODULE Target = nullptr;
      DWORD Failure = Address ? ERROR_SUCCESS : GetLastError();
      if (!Address && !Failure)
        Failure = ERROR_GEN_FAILURE;
      if (Failure == ERROR_PROC_NOT_FOUND)
        Failure = ERROR_SUCCESS;
      if (Address &&
          !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                              reinterpret_cast<LPCWSTR>(Address), &Target)) {
        Failure = GetLastError();
        if (!Failure)
          Failure = ERROR_GEN_FAILURE;
      }
      if (!FreeLibrary(Module)) {
        auto LastError = GetLastError();
        error("Release executor lookup module");
        if (CleanupCounter)
          ++*CleanupCounter;
        Imports.Data[ImportCount++] = Module;
        if (!Failure)
          Failure = LastError ? LastError : ERROR_GEN_FAILURE;
      }
      if (Failure) {
        if (Target && !FreeLibrary(Target)) {
          error("Release failed executor target");
          if (CleanupCounter)
            ++*CleanupCounter;
          Imports.Data[ImportCount++] = Target;
        }
        return HRESULT_FROM_WIN32(Failure);
      }
      if (Address) {
        Result = Modules.release();
        if (FAILED(Result)) {
          if (!FreeLibrary(Target)) {
            error("Release executor target after failed inventory cleanup");
            if (CleanupCounter)
              ++*CleanupCounter;
            Imports.Data[ImportCount++] = Target;
          }
          return Result;
        }
        Imports.Data[ImportCount++] = Target;
        P.Address = reinterpret_cast<std::uintptr_t>(Address);
        std::printf("Executor symbol name=%s pinned=1: PASS\n", Name);
        return S_OK;
      }
    }
    Result = Modules.release();
    if (FAILED(Result))
      return Result;
    ++MissingSymbols;
    std::fprintf(stderr, "Executor symbol unresolved: %s\n", Lookup);
    return S_FALSE;
  }
  if (P.Operation == Request::Code || P.Operation == Request::ReadOnly ||
      P.Operation == Request::ReadWrite || P.Operation == Request::Unwind) {
    SYSTEM_INFO System{};
    GetSystemInfo(&System);
    if (!Base || Count == Sections.size() || !P.Size || P.Size > Capacity ||
        !P.Alignment || (P.Alignment & (P.Alignment - 1)) ||
        P.Alignment > System.dwAllocationGranularity)
      return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    SIZE_T Alignment = std::max(SIZE_T(P.Alignment), SIZE_T(System.dwPageSize));
    SIZE_T Offset = (Used + Alignment - 1) & ~(Alignment - 1);
    SIZE_T Rounded = (SIZE_T(P.Size) + Guard.size() + System.dwPageSize - 1) &
                     ~(SIZE_T(System.dwPageSize) - 1);
    if (Offset > CodeCapacity || Rounded > CodeCapacity - Offset)
      return E_OUTOFMEMORY;
    P.Section = Count;
    P.Address = reinterpret_cast<std::uintptr_t>(Base) + Offset;
    Sections[Count++] = {Offset, SIZE_T(P.Size), 0, 0, P.Operation};
    std::memcpy(static_cast<unsigned char *>(Base) + Offset + SIZE_T(P.Size),
                Guard.data(), Guard.size());
    Used = Offset + Rounded;
    return S_OK;
  }
  if (P.Operation == Request::Describe) {
    if (P.Section >= Count)
      return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    auto &S = Sections[P.Section];
    if (S.Described || S.Finalized || S.Received || P.Size > S.Size)
      return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    S.LogicalSize = SIZE_T(P.Size);
    S.Described = true;
    return S_OK;
  }
  if (P.Operation == Request::Copy) {
    if (P.Section >= Count)
      return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    auto &S = Sections[P.Section];
    if (!S.Described || S.Finalized || !P.Size || P.Size > M.Payload.size() ||
        P.Offset != S.Received || P.Size > S.Size - S.Received)
      return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    std::memcpy(static_cast<unsigned char *>(Base) + S.Offset + S.Received,
                M.Payload.data(), SIZE_T(P.Size));
    S.Received += SIZE_T(P.Size);
    return S_OK;
  }
  if (P.Operation != Request::Finalize || !Count)
    return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
  std::uint64_t ImageBase = UINT64_MAX;
  for (unsigned I = 0; I < Count; ++I) {
    const auto &S = Sections[I];
    if (!S.Finalized) {
      if (!S.Described || S.Received != S.Size)
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
      ImageBase = std::min(
          ImageBase,
          std::uint64_t(reinterpret_cast<std::uintptr_t>(Base)) + S.Offset);
    }
  }
  if (P.Address != ImageBase)
    return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
  for (unsigned I = 0; I < Count; ++I) {
    auto &S = Sections[I];
    if (S.Finalized)
      continue;
    auto *Address = static_cast<unsigned char *>(Base) + S.Offset;
    DWORD Previous = 0;
    DWORD Protection = S.Kind == Request::Code        ? PAGE_EXECUTE_READ
                       : S.Kind == Request::ReadWrite ? PAGE_READWRITE
                                                      : PAGE_READONLY;
    if (S.Kind == Request::Code && RemoteProtection) {
      // The worker already protected this range; verify it, since this
      // process cannot change it under Arbitrary Code Guard.
      MEMORY_BASIC_INFORMATION Memory{};
      if (VirtualQuery(Address, &Memory, sizeof(Memory)) != sizeof(Memory) ||
          Memory.Protect != PAGE_EXECUTE_READ ||
          static_cast<unsigned char *>(Memory.BaseAddress) + Memory.RegionSize <
              Address + S.Size)
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
      if (!FlushInstructionCache(GetCurrentProcess(), Address, S.Size))
        return HRESULT_FROM_WIN32(GetLastError());
    } else if (!VirtualProtect(Address, S.Size, Protection, &Previous) ||
               (S.Kind == Request::Code &&
                !FlushInstructionCache(GetCurrentProcess(), Address, S.Size)))
      return HRESULT_FROM_WIN32(GetLastError());
#ifdef _WIN64
    if (S.Kind == Request::Unwind) {
      if (!S.LogicalSize || S.LogicalSize % sizeof(RUNTIME_FUNCTION) ||
          !RtlAddFunctionTable(reinterpret_cast<PRUNTIME_FUNCTION>(Address),
                               DWORD(S.LogicalSize / sizeof(RUNTIME_FUNCTION)),
                               ImageBase))
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
      S.Registered = true;
    }
#endif
    S.Finalized = true;
  }
  return S_OK;
}

bool CompilerArtifact::guardsIntact() const {
  for (unsigned I = 0; I < Count; ++I) {
    const auto &S = Sections[I];
    if (std::memcmp(static_cast<unsigned char *>(Base) + S.Offset + S.Size,
                    Guard.data(), Guard.size()))
      return false;
  }
  return true;
}

bool CompilerArtifact::containsCode(std::uint64_t Address) const {
  for (unsigned I = 0; I < Count; ++I) {
    const auto &S = Sections[I];
    auto Start = reinterpret_cast<std::uintptr_t>(Base) + S.Offset;
    if (S.Kind == Request::Code && Address >= Start &&
        Address - Start < S.LogicalSize)
      return true;
  }
  return false;
}

bool CompilerArtifact::valid(const Message &M) const {
  bool Finalized = Count != 0;
  for (unsigned I = 0; I < Count; ++I)
    Finalized &= Sections[I].Finalized;
  bool Compute = Reflection.Stage == unsigned(feme::ShaderStage::Compute);
  if (!containsCode(M.Entry) || !Finalized || M.Entry > UINTPTR_MAX ||
      Reflection.Stage != M.Info.Stage ||
      Reflection.Stage != M.Reflection.Stage ||
      Reflection.SignatureElementCount != M.Reflection.SignatureElementCount ||
      Reflection.RequiresInvocationMutex !=
          M.Reflection.RequiresInvocationMutex ||
      !std::equal(std::begin(Reflection.GroupSize),
                  std::end(Reflection.GroupSize),
                  std::begin(M.Reflection.GroupSize)) ||
      (Compute && !std::equal(std::begin(Reflection.GroupSize),
                              std::end(Reflection.GroupSize),
                              std::begin(M.Info.GroupSize))) ||
      (Compute ? !(M.ExecutionFlags & 1) || (M.ExecutionFlags & ~3u)
               : (M.ExecutionFlags & ~2u) != 0) ||
      !validReflection())
    return false;
  MEMORY_BASIC_INFORMATION Memory{};
  if (VirtualQuery(
          reinterpret_cast<void *>(static_cast<std::uintptr_t>(M.Entry)),
          &Memory, sizeof(Memory)) != sizeof(Memory) ||
      Memory.Protect != PAGE_EXECUTE_READ)
    return false;
#ifdef _WIN64
  DWORD64 ImageBase = 0;
  if (!RtlLookupFunctionEntry(M.Entry, &ImageBase, nullptr)) {
    std::fprintf(stderr,
                 "Transported entry has no unwind metadata: sections=%u\n",
                 Count);
    return false;
  }
#endif
  return true;
}
bool CompilerArtifact::validReflection() const {
  return Metadata.Data && MetadataReceived == MetadataExtent &&
         validStageReflection(Reflection, SignatureElements, SignatureIDs);
}

feme::warp::ComputeBindingRequirementsView
CompilerArtifact::getBindings() const {
  return {Reflection.Requirements.size(), &Reflection,
          [](const void *Context, size_t Index) {
            const auto &R = static_cast<const RetainedReflection *>(Context)
                                ->Requirements[Index];
            std::optional<std::uint32_t> SamplerMode;
            if (R.SamplerMode != UINT32_MAX)
              SamplerMode = R.SamplerMode;
            return feme::warp::ComputeBindingRequirement{
                {llvm::dxil::ResourceClass(R.Class), R.Space, R.Register,
                 R.Count, R.RequiredRootFlags, bool(R.IsRawBuffer),
                 SamplerMode},
                R.RootBufferAlignment,
                R.HeapClass,
                R.BufferKind,
                R.ImageKind,
                R.ComponentType};
          }};
}
