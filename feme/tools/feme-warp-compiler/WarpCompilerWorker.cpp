//===- WarpCompilerWorker.cpp - Isolated compiler worker
//--------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Target/CPU/RuntimeABI.h"

#include "WarpCompilerInternal.h"
#include "llvm/ExecutionEngine/RTDyldMemoryManager.h"
#include "llvm/Object/ObjectFile.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/raw_ostream.h"
#include <memory>
#include <utility>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <limits>
#include <new>
#include <type_traits>

#include <Windows.h>
#include <psapi.h>

#include "WarpCompilerProtocol.h"

namespace {
using namespace feme::warp::transport;

unsigned CleanupFailures = 0;

bool transportsCode(Control Mode) {
  return Mode == Control::Relocate || Mode == Control::BadPacket ||
         Mode == Control::BadEntry || Mode == Control::BadMetadata ||
         Mode == Control::BadReflection || Mode == Control::MissingSymbol ||
         Mode == Control::BadSymbolPacket ||
         Mode == Control::BadOriginalRequirement ||
         Mode == Control::BadMetadataSpan ||
         Mode == Control::BadSignatureVersion ||
         Mode == Control::BadSignatureCount;
}

bool error(const char *Operation) {
  std::fprintf(stderr, "%s failed: %lu\n", Operation, GetLastError());
  return false;
}

struct View {
  void *Data = nullptr;
  ~View() {
    if (Data && !UnmapViewOfFile(Data)) {
      error("UnmapViewOfFile");
      ++CleanupFailures;
    }
  }
};

Message *WorkerMessage = nullptr;
[[noreturn]] void allocationFailure() {
  if (WorkerMessage)
    InterlockedExchange(&WorkerMessage->MemoryFailure, 1);
  TerminateProcess(GetCurrentProcess(), WorkerOOM);
  __fastfail(FAST_FAIL_FATAL_APP_EXIT);
}

struct WorkerHandlers {
  std::new_handler Previous = std::set_new_handler(allocationFailure);
  WorkerHandlers() {
    llvm::install_bad_alloc_error_handler(
        [](void *, const char *, bool) { allocationFailure(); });
  }
  ~WorkerHandlers() {
    llvm::remove_bad_alloc_error_handler();
    std::set_new_handler(Previous);
    WorkerMessage = nullptr;
  }
};

class RemoteMemoryManager;
struct RemoteLinkState {
  RemoteMemoryManager *Managers = nullptr;
};

llvm::Expected<std::uint64_t>
lookupParentSymbol(Message &M, HANDLE Go, HANDLE Done, llvm::StringRef Name) {
  if (Name.empty() || Name.size() >= M.Payload.size() || Name.contains('\0'))
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "invalid executor symbol name");
  std::memcpy(M.Payload.data(), Name.data(), Name.size());
  M.Payload[Name.size()] = 0;
  Packet P;
  P.Operation = Request::Symbol;
  P.Size =
      M.Mode == Control::BadSymbolPacket ? PacketSize + 1 : Name.size() + 1;
  M.Transfer = P;
  if (!SetEvent(Done) || WaitForSingleObject(Go, 30000) != WAIT_OBJECT_0)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "executor symbol handshake failed");
  if (M.Transfer.Result == S_FALSE)
    return 0;
  if (M.Transfer.Result != S_OK || !M.Transfer.Address)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "executor symbol resolution failed");
  return M.Transfer.Address;
}

class RemoteMemoryManager final : public llvm::RTDyldMemoryManager {
  struct Section {
    void *Local;
    std::uint64_t Remote;
    std::uint32_t Index;
    SIZE_T Size;
    Request Kind;
    bool Described = false;
  };
  Message &M;
  HANDLE Go, Done;
  std::unique_ptr<Section[]> Sections;
  std::shared_ptr<RemoteLinkState> State;
  RemoteMemoryManager *Next = nullptr;
  std::uint32_t SectionCapacity = 0;
  std::uint32_t SectionCount = 0;
  bool Failed = false;

  llvm::MutableArrayRef<Section> mappedSections() {
    return {Sections.get(), SectionCount};
  }

  bool request(Packet P) {
    M.Transfer = P;
    if (!SetEvent(Done) || WaitForSingleObject(Go, 30000) != WAIT_OBJECT_0) {
      error("Compiler transfer handshake");
      return false;
    }
    return M.Transfer.Result == S_OK;
  }

  std::uint8_t *allocate(uintptr_t Size, unsigned Alignment, Request Kind) {
    Packet P;
    P.Operation = Kind;
    P.Size = Size;
    P.Alignment = Alignment;
    if (Failed || !Size || SectionCount == SectionCapacity || !request(P))
      return nullptr;
    auto *Local =
        VirtualAlloc(nullptr, Size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!Local) {
      auto LastError = GetLastError();
      if (LastError == ERROR_NOT_ENOUGH_MEMORY ||
          LastError == ERROR_COMMITMENT_LIMIT ||
          LastError == ERROR_NOT_ENOUGH_QUOTA)
        allocationFailure();
      error("Allocate local relocation storage");
      return nullptr;
    }
    Sections[SectionCount++] = {Local, M.Transfer.Address, M.Transfer.Section,
                                Size, Kind};
    return static_cast<std::uint8_t *>(Local);
  }

public:
  using llvm::RTDyldMemoryManager::notifyObjectLoaded;

  bool needsToReserveAllocationSpace() override { return true; }

  void reserveAllocationSpace(uintptr_t CodeSize, llvm::Align CodeAlign,
                              uintptr_t ROSize, llvm::Align ROAlign,
                              uintptr_t RWSize, llvm::Align RWAlign) override {
    ArenaPlan Plan{{CodeSize, ROSize, RWSize},
                   {CodeAlign.value(), ROAlign.value(), RWAlign.value()},
                   SectionCapacity};
    std::memcpy(M.Payload.data(), &Plan, sizeof(Plan));
    Packet P;
    P.Operation = Request::Reserve;
    P.Size = sizeof(Plan);
    Failed |= !request(P);
  }

  RemoteMemoryManager(Message &M, HANDLE Go, HANDLE Done,
                      std::shared_ptr<RemoteLinkState> State,
                      std::uint32_t SectionCapacity)
      : M(M), Go(Go), Done(Done), State(std::move(State)),
        SectionCapacity(SectionCapacity) {
    Sections.reset(new (std::nothrow) Section[SectionCapacity]);
    if (!Sections)
      allocationFailure();
    auto **Tail = &this->State->Managers;
    while (*Tail)
      Tail = &(*Tail)->Next;
    *Tail = this;
  }
  ~RemoteMemoryManager() override {
    auto **Entry = &State->Managers;
    while (*Entry != this)
      Entry = &(*Entry)->Next;
    *Entry = Next;
    for (const auto &S : mappedSections())
      if (!VirtualFree(S.Local, 0, MEM_RELEASE)) {
        error("Free local relocation storage");
        ++CleanupFailures;
      }
  }

  RemoteMemoryManager *next() const { return Next; }

  std::uint8_t *allocateCodeSection(uintptr_t Size, unsigned Alignment,
                                    unsigned, llvm::StringRef) override {
    return allocate(Size, Alignment, Request::Code);
  }

  std::uint8_t *allocateDataSection(uintptr_t Size, unsigned Alignment,
                                    unsigned, llvm::StringRef Name,
                                    bool ReadOnly) override {
    return allocate(Size, Alignment,
                    Name == ".pdata"
                        ? Request::Unwind
                        : (ReadOnly ? Request::ReadOnly : Request::ReadWrite));
  }

  void notifyObjectLoaded(llvm::RuntimeDyld &Dyld,
                          const llvm::object::ObjectFile &) override {
    for (const auto &S : mappedSections())
      Dyld.mapSectionAddress(S.Local, S.Remote);
  }

  void describe(const llvm::object::ObjectFile &Object,
                const llvm::RuntimeDyld::LoadedObjectInfo &Info) {
    for (const auto &Source : Object.sections()) {
      auto Address = Info.getSectionLoadAddress(Source);
      if (!Address)
        continue;
      for (auto &S : mappedSections()) {
        if (S.Remote != Address || S.Described)
          continue;
        Packet P;
        P.Operation = Request::Describe;
        P.Section = S.Index;
        P.Size = M.Mode == Control::BadMetadata ? S.Size + 1 : Source.getSize();
        if (!request(P)) {
          Failed = true;
          return;
        }
        S.Described = true;
      }
    }
  }

  // The parent owns Windows unwind registration.
  void registerEHFrames(std::uint8_t *, std::uint64_t, SIZE_T) override {}
  void deregisterEHFrames() override {}

  bool finalizeMemory(std::string *Error) override {
    auto Fail = [&] {
      if (Error)
        *Error = "remote executable section transfer failed";
      return true;
    };
    if (Failed)
      return Fail();
    std::uint64_t Base = UINT64_MAX;
    for (const auto &S : mappedSections()) {
      if (!S.Described)
        return Fail();
      Base = std::min(Base, S.Remote);
      for (SIZE_T Offset = 0; Offset < S.Size;) {
        SIZE_T Bytes = std::min(S.Size - Offset, SIZE_T(PacketSize));
        std::memcpy(M.Payload.data(),
                    static_cast<unsigned char *>(S.Local) + Offset, Bytes);
        Packet P;
        P.Operation = Request::Copy;
        P.Section = S.Index;
        P.Offset = Offset;
        P.Size = M.Mode == Control::BadPacket ? S.Size + 1 : Bytes;
        if (!request(P))
          return Fail();
        Offset += Bytes;
      }
    }
    // A parent under Arbitrary Code Guard cannot make its own pages
    // executable; protection changes from another process are permitted.
    if (M.ClientProcess) {
      auto Client =
          reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(M.ClientProcess));
      for (const auto &S : mappedSections()) {
        if (S.Kind != Request::Code)
          continue;
        auto *Address =
            reinterpret_cast<void *>(static_cast<ULONG_PTR>(S.Remote));
        DWORD Previous = 0;
        if (!VirtualProtectEx(Client, Address, S.Size, PAGE_EXECUTE_READ,
                              &Previous) ||
            !FlushInstructionCache(Client, Address, S.Size)) {
          error("Protect parent code section");
          return Fail();
        }
      }
    }
    Packet P;
    P.Operation = Request::Finalize;
    P.Address = Base;
    return request(P) ? false : Fail();
  }
};

HRESULT reflect(void *Shader, Message &M, HANDLE Go, HANDLE Done) {
  const auto &Stage = feme::warp::getExecutableStage(Shader);
  const auto &Info = Stage.getResourceInfo();
  auto &R = M.Reflection;
  const auto Requirements = feme::warp::getOriginalBindingRequirements(Shader);
  if (Info.BoundRanges.size() > UINT32_MAX ||
      Requirements.size() > UINT32_MAX ||
      Info.StaticHeapIndices.size() > UINT32_MAX) {
    std::fputs("Compiler worker reflection count is not representable\n",
               stderr);
    return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
  }
  R.RangeCount = std::uint32_t(Info.BoundRanges.size());
  R.RequirementCount = std::uint32_t(Requirements.size());
  R.StaticHeapIndexCount = std::uint32_t(Info.StaticHeapIndices.size());
  const auto Signature = Stage.getSignature();
  R.MetadataSize = 0;
  auto CountBytes = [&](size_t Bytes) {
    if (Bytes > std::numeric_limits<size_t>::max() - R.MetadataSize)
      return false;
    R.MetadataSize += Bytes;
    return true;
  };
  if (!CountBytes(Info.EntryName.size()) || !CountBytes(Signature.size()))
    return E_OUTOFMEMORY;
  for (const auto &Requirement : Requirements)
    if (!CountBytes(Requirement.Function.size()))
      return E_OUTOFMEMORY;
  ReflectionLayout Layout;
  auto Result = reflectionLayout(R, Layout);
  if (FAILED(Result))
    return Result;
  R.HeapSize[0] = Info.ReservedResourceHeapSize;
  R.HeapSize[1] = Info.ReservedImageHeapSize;
  R.HeapSize[2] = Info.ReservedSamplerHeapSize;
  R.RootConstantSize = Info.RootConstantSize;
  R.RootConstantSpace = Info.RootConstantSpace;
  R.RootConstantRegister = Info.RootConstantRegister;
  R.RootConstantMinOffset = Info.RootConstantMinOffset;
  R.UsesSamplerHeap = Info.UsesSamplerHeap;
  R.UsesNativeImageOrSamplerHeap =
      feme::warp::usesNativeImageOrSamplerHeap(Shader);
  R.SideEffectFlags = Stage.SideEffectFlags;
  std::unique_ptr<std::uint8_t[]> Metadata(new (std::nothrow)
                                               std::uint8_t[Layout.Bytes]{});
  if (!Metadata) {
    std::fputs("Compiler worker reflection storage allocation failed\n",
               stderr);
    return E_OUTOFMEMORY;
  }
  llvm::MutableArrayRef<RemoteRange> Ranges(new (Metadata.get() + Layout.Ranges)
                                                RemoteRange[R.RangeCount],
                                            R.RangeCount);
  llvm::MutableArrayRef<RemoteRequirement> Original(
      new (Metadata.get() + Layout.Requirements)
          RemoteRequirement[R.RequirementCount],
      R.RequirementCount);
  size_t Written = 0;
  auto Append = [&](const void *Data, size_t Size, MetadataSpan &Span) {
    Span = {Written, Size};
    if (Size)
      std::memcpy(Metadata.get() + Layout.Metadata + Written, Data, Size);
    Written += Size;
  };
  feme::SignatureReader SignatureHeader(Signature);
  if (!SignatureHeader.valid()) {
    std::fputs("Compiler worker produced an invalid signature header\n",
               stderr);
    return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
  }
  R.SignatureElementCount = SignatureHeader.size();
  R.Stage = unsigned(Stage.getStage());
  auto Group = Stage.getGroupSize();
  std::copy(Group.begin(), Group.end(), R.GroupSize);
  R.RequiresInvocationMutex = bool(Stage.ReferenceInvocationMutex);
  Append(Info.EntryName.data(), Info.EntryName.size(), R.EntryName);
  Append(Signature.data(), Signature.size(), R.Signature);
  R.SharedSize = Stage.GroupSharedReqs.Size;
  R.SharedAlignment = Stage.GroupSharedReqs.Alignment;
  size_t Index = 0;
  for (const auto &Range : Info.BoundRanges)
    Ranges[Index++] = {Range.Space,
                       Range.BaseRegister,
                       Range.RangeSize,
                       Range.HeapBase,
                       std::uint32_t(Range.Class),
                       std::uint32_t(Range.Namespace)};
  Index = 0;
  for (const auto &Requirement : Requirements) {
    auto &Output = Original[Index++];
    Append(Requirement.Function.data(), Requirement.Function.size(),
           Output.Function);
    Output.Class = std::uint32_t(Requirement.Class);
    Output.Space = Requirement.Space;
    Output.Register = Requirement.Register;
    Output.Count = Requirement.Count;
    Output.RequiredRootFlags = Requirement.RequiredRootFlags;
    Output.IsRawBuffer = Requirement.IsRawBuffer;
    Output.RootBufferAlignment = Requirement.RootBufferAlignment;
    Output.SamplerMode = Requirement.SamplerMode.value_or(UINT32_MAX);
    Output.HeapClass = Requirement.HeapClass;
    Output.BufferKind = Requirement.BufferKind;
    Output.ImageKind = Requirement.ImageKind;
    Output.ComponentType = Requirement.ComponentType;
  }
  std::sort(Original.begin(), Original.end(), requirementLess);
  if (M.Mode == Control::BadReflection) {
    if (M.Bindings == 2) {
      RemoteRange *First = nullptr;
      for (auto &Range : Ranges) {
        if (Range.Class)
          continue;
        if (!First) {
          First = &Range;
          continue;
        }
        auto HeapBase = Range.HeapBase;
        Range = *First;
        Range.HeapBase = HeapBase;
        break;
      }
    } else
      Ranges[0].HeapBase = UINT32_MAX;
  }
  if (M.Mode == Control::BadOriginalRequirement) {
    if (M.Bindings == 2) {
      for (auto &Requirement : Original)
        if (Requirement.HeapClass == 1)
          Requirement.ImageKind = 0;
    } else
      Original[0].IsRawBuffer = 2;
  }
  if (M.Mode == Control::BadMetadataSpan)
    R.EntryName.Offset = UINT64_MAX;
  if (M.Mode == Control::BadSignatureVersion)
    Metadata[Layout.Metadata + R.Signature.Offset] ^= 1;
  if (M.Mode == Control::BadSignatureCount)
    Metadata[Layout.Metadata + R.Signature.Offset + 4] = 1;
  if (!Info.StaticHeapIndices.empty())
    std::memcpy(Metadata.get() + Layout.Indices, Info.StaticHeapIndices.data(),
                Info.StaticHeapIndices.size() * sizeof(std::uint32_t));
  auto Transfer = [&](Request Operation, SIZE_T Offset, SIZE_T Size) {
    M.Transfer = {};
    M.Transfer.Operation = Operation;
    M.Transfer.Offset = Offset;
    M.Transfer.Size = Size;
    if (!SetEvent(Done)) {
      auto LastError = GetLastError();
      error("Signal compiler metadata");
      return LastError ? HRESULT_FROM_WIN32(LastError) : E_UNEXPECTED;
    }
    auto Wait = WaitForSingleObject(Go, 30000);
    if (Wait != WAIT_OBJECT_0) {
      if (Wait == WAIT_FAILED) {
        auto LastError = GetLastError();
        error("Wait for compiler metadata");
        return LastError ? HRESULT_FROM_WIN32(LastError) : E_UNEXPECTED;
      }
      std::fprintf(stderr, "Compiler metadata wait status=0x%08lx\n", Wait);
      return Wait == WAIT_TIMEOUT ? HRESULT_FROM_WIN32(ERROR_TIMEOUT)
                                  : E_UNEXPECTED;
    }
    return M.Transfer.Result;
  };
  Result = Transfer(Request::MetadataReserve, 0, Layout.Bytes);
  if (FAILED(Result))
    return Result;
  for (SIZE_T Offset = 0; Offset < Layout.Bytes;) {
    auto Bytes = std::min(SIZE_T(PacketSize), Layout.Bytes - Offset);
    std::memcpy(M.Payload.data(), Metadata.get() + Offset, Bytes);
    Result = Transfer(Request::MetadataCopy, Offset, Bytes);
    if (FAILED(Result))
      return Result;
    Offset += Bytes;
  }
  return S_OK;
}

int serve(Message &M, HANDLE Ready, HANDLE Go, HANDLE Done) {
  WorkerMessage = &M;
  if (M.Signature != Magic || M.Version != ProtocolVersion || M.Words < 2 ||
      M.Words > MaxWords || M.DXIL > 1 || M.Bindings > 5 || M.Externals > 1)
    return 2;
  InterlockedExchange(&M.Started, 1);
  auto Compile = M.DXIL ? FeMeWarpCompileDXILProgram : FeMeWarpCompileRawDXBC;
  InterlockedExchange(&M.Initialized, 1);
  if (!SetEvent(Ready) || WaitForSingleObject(Go, 30000) != WAIT_OBJECT_0)
    return 2;
  if (M.Mode == Control::Exit)
    return WorkerFailure;
  if (M.Mode == Control::Timeout)
    for (;;) {
      auto Symbol = lookupParentSymbol(M, Go, Done, "GetTickCount64");
      if (!Symbol) {
        llvm::logAllUnhandledErrors(Symbol.takeError(), llvm::errs(),
                                    "Active timeout symbol lookup: ");
        return WorkerFailure;
      }
    }
  if (M.Mode == Control::Calibrate) {
    void *Small =
        VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    void *Large = VirtualAlloc(nullptr, M.Limit + 65536,
                               MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    auto LastError = GetLastError();
    bool Good = Small && !Large &&
                (LastError == ERROR_NOT_ENOUGH_MEMORY ||
                 LastError == ERROR_COMMITMENT_LIMIT ||
                 LastError == ERROR_NOT_ENOUGH_QUOTA);
    if (Small)
      Good &= VirtualFree(Small, 0, MEM_RELEASE) != 0;
    if (Large)
      Good &= VirtualFree(Large, 0, MEM_RELEASE) != 0;
    M.Error = LastError;
    M.Calibration = Good;
    M.Result = Good ? S_OK : E_FAIL;
  } else {
    InterlockedExchange(&M.Entered, 1);
    void *Shader = nullptr;
    auto Count = M.Words - unsigned(M.Mode == Control::InvalidProgram);
    auto *Words = reinterpret_cast<const std::uint32_t *>(&M + 1);
    if (transportsCode(M.Mode) || M.Mode == Control::MixedAdmission) {
      auto State = std::make_shared<RemoteLinkState>();
      auto Link = [&M, Go, Done, State](const llvm::MemoryBuffer &Buffer)
          -> std::unique_ptr<llvm::RTDyldMemoryManager> {
        auto Object = llvm::object::ObjectFile::createObjectFile(
            Buffer.getMemBufferRef());
        if (!Object) {
          llvm::logAllUnhandledErrors(Object.takeError(), llvm::errs(),
                                      "Inspect prospective worker object: ");
          return nullptr;
        }
        auto Count =
            std::distance((*Object)->section_begin(), (*Object)->section_end());
        if (!(*Object)->isCOFF() || Count < 0 ||
            std::uint64_t(Count) >= UINT32_MAX) {
          std::fputs("Invalid prospective worker COFF section count\n", stderr);
          return nullptr;
        }
        // COFF stubs stay within source sections; common symbols can add one.
        return std::make_unique<RemoteMemoryManager>(M, Go, Done, State,
                                                     std::uint32_t(Count) + 1);
      };
      auto Notify = [State](const llvm::object::ObjectFile &Object,
                            const llvm::RuntimeDyld::LoadedObjectInfo &Info) {
        for (auto *Manager = State->Managers; Manager;
             Manager = Manager->next())
          Manager->describe(Object, Info);
      };
      auto RemoteCompile =
          M.DXIL ? feme::warp::compileDXILProgram : feme::warp::compileRawDXBC;
      FeMeWarpMemoryCallbacks Callbacks;
      Callbacks.Context = &M;
      Callbacks.Reserve = [](void *Context, std::uint64_t,
                             void **Lease) -> std::int32_t {
        InterlockedIncrement(&static_cast<Message *>(Context)->AdmissionCalls);
        *Lease = nullptr;
        return E_OUTOFMEMORY;
      };
      Callbacks.Release = [](void *, void *) {};
      if (M.Mode == Control::MixedAdmission)
        M.Info.Memory = &Callbacks;
      auto Lookup = [&M, Go, Done](llvm::StringRef Name) {
        return lookupParentSymbol(M, Go, Done, Name);
      };
      M.Result =
          RemoteCompile(Words, Count, &Shader, &M.Info, Link, Notify, Lookup);
      M.Info.Memory = nullptr;
      if (M.Result == S_OK && Shader) {
        const auto &Stage = feme::warp::getExecutableStage(Shader);
        M.Entry = reinterpret_cast<std::uintptr_t>(Stage.EntryFn);
        M.ExecutionFlags = unsigned(Stage.SupportsExecutionGuard) |
                           (unsigned(Stage.SupportsRuntimeBindings) << 1);
        M.Result = reflect(Shader, M, Go, Done);
        if (M.Mode == Control::BadEntry)
          M.Entry = UINT64_MAX;
      }
    } else {
      M.Result = Compile(Words, Count, &Shader, &M.Info);
    }
    InterlockedExchange(&M.StageAlive, Shader != nullptr);
    InterlockedExchange(&M.Returned, 1);
    if (!SetEvent(Done) || WaitForSingleObject(Go, 30000) != WAIT_OBJECT_0)
      return 2;
    FeMeWarpDestroyCompiledShader(Shader);
    InterlockedExchange(&M.Destroyed, 1);
  }
  return 0;
}

int worker(HANDLE Mapping, HANDLE Ready, HANDLE Go, HANDLE Done) {
  View Shared;
  Shared.Data = MapViewOfFile(Mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0);
  if (!Shared.Data)
    return 2;
  WorkerMessage = static_cast<Message *>(Shared.Data);
  WorkerHandlers Handlers;
  return serve(*static_cast<Message *>(Shared.Data), Ready, Go, Done);
}

/// Serve jobs until the parent's job object is closed. Any failed or unclean
/// job exits the process, so a parked worker always completed its last job.
int persistentWorker(HANDLE ControlMapping, HANDLE Ready, HANDLE Go,
                     HANDLE Done) {
  View ControlView;
  ControlView.Data = MapViewOfFile(ControlMapping, FILE_MAP_ALL_ACCESS, 0, 0,
                                   sizeof(PersistentControl));
  if (!ControlView.Data)
    return 2;
  auto &C = *static_cast<PersistentControl *>(ControlView.Data);
  if (C.Signature != Magic || C.Version != ProtocolVersion || C.Started)
    return 2;
  WorkerHandlers Handlers;
  InterlockedExchange(&C.Started, 1);
  if (!SetEvent(Ready))
    return 2;
  for (;;) {
    if (WaitForSingleObject(Go, INFINITE) != WAIT_OBJECT_0)
      return 2;
    auto Transport = reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(
        InterlockedExchange64(reinterpret_cast<LONG64 *>(&C.Transport), 0)));
    if (!Transport)
      return 2;
    int Result = 2;
    {
      View Shared;
      Shared.Data = MapViewOfFile(Transport, FILE_MAP_ALL_ACCESS, 0, 0, 0);
      if (Shared.Data) {
        auto &Job = *static_cast<Message *>(Shared.Data);
        Result = serve(Job, Ready, Go, Done);
        if (auto Client = reinterpret_cast<HANDLE>(
                static_cast<ULONG_PTR>(Job.ClientProcess));
            Client && !CloseHandle(Client)) {
          error("Close persistent job parent handle");
          ++CleanupFailures;
        }
      }
      WorkerMessage = nullptr;
    }
    if (!CloseHandle(Transport)) {
      error("Close persistent job transport");
      ++CleanupFailures;
    }
    if (Result)
      return Result;
    if (CleanupFailures)
      return 2;
    InterlockedIncrement(&C.Jobs);
    if (!SetEvent(Ready))
      return 2;
  }
}
} // namespace

int wmain(int Argc, wchar_t **Argv) {
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
  _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
  if (Argc == 2 && !std::wcscmp(Argv[1], L"--revision")) {
    const auto *Revision = FeMeWarpCompilerRevision();
    if (!Revision)
      return 2;
    std::printf("Compiler worker source revision: %s\n", Revision);
    return 0;
  }
  bool Persistent = Argc == 6 && !std::wcscmp(Argv[1], L"--persistent");
  if (Argc == 6 && (Persistent || !std::wcscmp(Argv[1], L"--worker"))) {
    HANDLE Handles[4]{};
    for (unsigned I = 0; I != 4; ++I) {
      wchar_t *End = nullptr;
      errno = 0;
      auto Value = std::wcstoull(Argv[I + 2], &End, 10);
      if (errno || !End || *End || !Value || Value > UINTPTR_MAX)
        return 2;
      Handles[I] = reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(Value));
    }
    auto Result =
        Persistent
            ? persistentWorker(Handles[0], Handles[1], Handles[2], Handles[3])
            : worker(Handles[0], Handles[1], Handles[2], Handles[3]);
    return Result ? Result : (CleanupFailures ? 2 : 0);
  }
  return 2;
}
