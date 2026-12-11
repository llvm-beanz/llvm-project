//===- WarpCompilerIsolationTest.cpp - Compiler isolation test
//--------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Target/CPU/RuntimeABI.h"

#ifdef FEME_WARP_ISOLATION_WORKER
#include "WarpCompilerInternal.h"
#include "llvm/ExecutionEngine/RTDyldMemoryManager.h"
#include "llvm/Object/ObjectFile.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/raw_ostream.h"
#include <memory>
#include <utility>
#include <vector>
#else
#include "..\..\utils\windows-adapter-bootstrap\WarpMemoryBudget.h"
#include "WarpRootValidation.h"
#include "WarpShaderRuntime.h"
#include "WarpTestImports.h"
#include "WarpTestJobs.h"
#include "WarpTransportStorage.h"
#include "feme/Core/Signature.h"
#include "feme/Target/CPU/ExecutableStage.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/raw_ostream.h"
#include <memory>
#include <optional>
#endif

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
#ifndef FEME_WARP_ISOLATION_WORKER
#include "WarpCompilerLaunchStorage.h"
#endif

namespace {
using namespace feme::warp::transport;

#ifndef FEME_WARP_ISOLATION_WORKER
constexpr std::uint32_t MaxBindings = 64;
constexpr std::uint32_t FixtureSections = 32;
constexpr std::uint32_t ArtifactLimit = 16 * 1024 * 1024;
constexpr std::uint32_t SharedCapacity = 65536;
constexpr SIZE_T WorkerChargeBytes =
    WorkerLimit + sizeof(feme::probe::WarpMemoryReservation);
constexpr DWORD WorkerLimitFlags =
    JOB_OBJECT_LIMIT_PROCESS_MEMORY | JOB_OBJECT_LIMIT_JOB_MEMORY |
    JOB_OBJECT_LIMIT_ACTIVE_PROCESS | JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
constexpr std::array<unsigned char, 16> Guard{
    0x51, 0x73, 0x98, 0xaf, 0x01, 0x29, 0xb7, 0xc3,
    0x42, 0x64, 0x86, 0xa8, 0x13, 0x35, 0x57, 0x79};
#endif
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

#ifndef FEME_WARP_ISOLATION_WORKER
bool testCompilerExitResults() {
  Message M;
  unsigned Cases = 0;
  auto Check = [&](DWORD Exit, HRESULT Expected, bool TimedOut = false,
                   HRESULT Transfer = S_OK) {
    auto Result = compilerExitResult(M, Exit, TimedOut, Transfer);
    ++Cases;
    if (Result == Expected)
      return true;
    std::fprintf(stderr,
                 "Worker result case=%u expected=0x%08x actual=0x%08x\n", Cases,
                 unsigned(Expected), unsigned(Result));
    return false;
  };
  M.Returned = 1;
  M.Result = S_OK;
  bool Good = Check(0, S_OK);
  M.Result = E_ABORT;
  Good &= Check(0, E_ABORT);
  M.Result = E_OUTOFMEMORY;
  Good &= Check(0, E_OUTOFMEMORY);
  M.Result = S_FALSE;
  Good &= Check(0, E_UNEXPECTED);
  M.Result = S_OK;
  Good &= Check(0, E_ACCESSDENIED, false, E_ACCESSDENIED);
  Good &= Check(0, E_UNEXPECTED, false, S_FALSE);
  M.Returned = 0;
  M.MemoryFailure = 1;
  Good &= Check(WorkerOOM, E_OUTOFMEMORY);
  Good &= Check(WorkerFailure, E_FAIL);
  M.MemoryFailure = 0;
  Good &= Check(WorkerOOM, E_FAIL);
  Good &= Check(ERROR_TIMEOUT, HRESULT_FROM_WIN32(ERROR_TIMEOUT), true);
  Good &= Check(ERROR_TIMEOUT, E_FAIL);
  M.Mode = Control::Calibrate;
  M.Calibration = 1;
  Good &= Check(0, S_OK);
  M.Result = E_ABORT;
  Good &= Check(0, E_ABORT);
  M.Result = S_FALSE;
  Good &= Check(0, E_UNEXPECTED);
  M.Mode = Control::Compile;
  M.Calibration = 0;
  M.Result = S_OK;
  M.Returned = 2;
  Good &= Check(0, HRESULT_FROM_WIN32(ERROR_INVALID_DATA));
  M.Returned = 1;
  M.MemoryFailure = 1;
  Good &= Check(0, HRESULT_FROM_WIN32(ERROR_INVALID_DATA));
  M.MemoryFailure = 0;
  ++M.Version;
  Good &= Check(0, HRESULT_FROM_WIN32(ERROR_INVALID_DATA));
  std::printf("Worker result classification cases=%u native-errors=1 "
              "tagged-oom=1 timeout=1 transfer=1 malformed=1: %s\n",
              Cases, Good ? "PASS" : "FAIL");
  return Good;
}

bool testCompilerComputeInfo() {
  FeMeWarpCompiledShaderInfo Info;
  Info.ArtifactVersion = feme::cpu::ArtifactAbiVersion;
  Info.Stage = unsigned(feme::ShaderStage::Compute);
  Info.WaveSize = 4;
  Info.HasNativeEntry = 1;
  unsigned Cases = 0;
  auto Check = [&](bool Expected,
                   std::uint32_t Version = feme::cpu::ArtifactAbiVersion,
                   std::uint32_t Wave = 4) {
    ++Cases;
    auto Valid = validCompilerComputeInfo(Info, Version, Wave);
    if (Valid == Expected)
      return true;
    std::fprintf(stderr, "Worker compute info case=%u expected=%u actual=%u\n",
                 Cases, unsigned(Expected), unsigned(Valid));
    return false;
  };
  bool Good = true;
  for (const auto &Group : {
           std::array<std::uint32_t, 3>{1, 1, 1},
           {5, 3, 2},
           {7, 2, 3},
           {1024, 1, 1},
           {1, 1024, 1},
           {1, 16, 64},
       }) {
    std::copy(Group.begin(), Group.end(), Info.GroupSize);
    Good &= Check(true);
  }
  for (const auto &Group : {
           std::array<std::uint32_t, 3>{0, 1, 1},
           {1, 0, 1},
           {1, 1, 0},
           {1025, 1, 1},
           {1, 1025, 1},
           {1, 1, 65},
           {1024, 2, 1},
           {0x80000000, 0x80000000, 4},
       }) {
    std::copy(Group.begin(), Group.end(), Info.GroupSize);
    Good &= Check(false);
  }
  Info.GroupSize[0] = 7;
  Info.GroupSize[1] = 2;
  Info.GroupSize[2] = 3;
  const auto Valid = Info;
  auto Reject = [&](auto Change) {
    Change();
    Good &= Check(false);
    Info = Valid;
  };
  Reject([&] { --Info.Size; });
  Reject([&] { ++Info.BridgeVersion; });
  Reject([&] { Info.ArtifactVersion = 0; });
  Reject([&] { ++Info.ArtifactVersion; });
  Reject([&] { Info.Stage = unsigned(feme::ShaderStage::Vertex); });
  Reject([&] { Info.WaveSize = 0; });
  Reject([&] { Info.WaveSize = 8; });
  Reject([&] { Info.HasNativeEntry = 0; });
  Reject([&] { Info.HasNativeEntry = 2; });
  FeMeWarpMemoryCallbacks Memory;
  Reject([&] { Info.Memory = &Memory; });
  Good &= Check(false, 0) && Check(false, feme::cpu::ArtifactAbiVersion, 0);
  Good &= Check(true);
  std::printf("Worker compute info cases=%u generic=1 version=1 wave=1 "
              "dimensions=1 overflow=1 callback-free=1: %s\n",
              Cases, Good ? "PASS" : "FAIL");
  return Good;
}

bool matchesFixtureGroupSize(const FeMeWarpCompiledShaderInfo &Info,
                             std::uint32_t Bindings) {
  return Info.GroupSize[0] == (Bindings == 1   ? 5u
                               : Bindings == 4 ? 4u
                               : Bindings == 5 ? 2u
                                               : 1u) &&
         Info.GroupSize[1] == (Bindings == 1   ? 3u
                               : Bindings == 5 ? 2u
                                               : 1u) &&
         Info.GroupSize[2] == (Bindings == 1 ? 2u : 1u);
}

bool testLaunchStorageCallbacks() {
  UINT64 Limit = 0, Before = 0, After = 0;
  if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
    return false;
  SYSTEM_INFO System{};
  GetSystemInfo(&System);
  bool Good = true;
  unsigned Cases = 0;
  for (bool Attributes : {false, true}) {
    for (bool Deny : {true, false}) {
      struct Admission {
        unsigned Calls = 0, Releases = 0;
        std::uint64_t Bytes = 0;
        bool Deny = false;
        FeMeWarpMemoryCallbacks *Source = nullptr;
      } State;
      State.Deny = Deny;
      FeMeWarpMemoryCallbacks Memory;
      State.Source = &Memory;
      Memory.Context = &State;
      Memory.Reserve = [](void *Context, std::uint64_t Bytes,
                          void **Token) -> std::int32_t {
        auto &S = *static_cast<Admission *>(Context);
        ++S.Calls;
        S.Bytes = Bytes;
        S.Source->Context = nullptr;
        S.Source->Reserve = nullptr;
        S.Source->Release = nullptr;
        *Token = nullptr;
        if (S.Deny)
          return E_ABORT;
        const auto &Native = feme::probe::getWarpMemoryCallbacks();
        return Native.Reserve(Native.Context, Bytes, Token);
      };
      Memory.Release = [](void *Context, void *Token) {
        auto &S = *static_cast<Admission *>(Context);
        ++S.Releases;
        const auto &Native = feme::probe::getWarpMemoryCallbacks();
        Native.Release(Native.Context, Token);
      };
      {
        CompilerProcessAttributes Attr(&CleanupFailures);
        CompilerSharedTransport Shared(&CleanupFailures);
        SECURITY_ATTRIBUTES Security{sizeof(Security), nullptr, TRUE};
        auto Initialize = [&] {
          return Attributes ? Attr.initialize(&Memory)
                            : Shared.initialize(1, Security, &Memory);
        };
        auto Result = Initialize();
        Good &= Result == (Deny ? E_ABORT : S_OK) && State.Calls == 1 &&
                State.Bytes == System.dwAllocationGranularity &&
                !State.Releases && !Memory.Context && !Memory.Reserve &&
                !Memory.Release && bool(Attr.Data) == (Attributes && !Deny) &&
                Attr.Initialized == (Attributes && !Deny) &&
                bool(Shared.Mapping) == (!Attributes && !Deny) &&
                bool(Shared.Data) == (!Attributes && !Deny) &&
                feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
                After ==
                    Before +
                        (Deny ? 0
                              : State.Bytes +
                                    sizeof(feme::probe::WarpMemoryReservation));
        if (!Deny)
          Good &= Initialize() == E_INVALIDARG && State.Calls == 1;
        Good &= (Attributes ? Attr.release() : Shared.release()) == S_OK;
      }
      Good &= State.Releases == unsigned(!Deny) &&
              feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
              After == Before;
      ++Cases;
    }
  }
  std::printf("Worker launch storage cases=%u non-oom=1 snapshot=1 "
              "rounded=1 repeated=1 retired=1: %s\n",
              Cases, Good ? "PASS" : "FAIL");
  return Good;
}

bool testMemoryCallbacks() {
  UINT64 Limit = 0, Before = 0, Charged = 0;
  if (FAILED(feme::probe::getWarpMemoryBudget(Limit, Before)))
    return false;
  const auto &Memory = feme::probe::getWarpMemoryCallbacks();
  void *Token = nullptr;
  auto Result = Memory.Reserve(Memory.Context, 73, &Token);
  if (Result || !Token)
    return false;
  bool Good =
      feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
      Charged == Before + 73 + sizeof(feme::probe::WarpMemoryReservation);
  Memory.Release(Memory.Context, Token);
  Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
          Charged == Before;
  Token = nullptr;
  Result = Memory.Reserve(Memory.Context, Limit == Before ? 1 : Limit - Before,
                          &Token);
  Good &= Result == E_OUTOFMEMORY && !Token &&
          feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
          Charged == Before;
  if (Token)
    Memory.Release(Memory.Context, Token);
  Result = Memory.Reserve(Memory.Context, 73, &Token);
  Good &= Result == S_OK && Token;
  if (Token)
    Memory.Release(Memory.Context, Token);
  Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
          Charged == Before;
  std::printf("Runtime memory callbacks reserve/deny/recovery: %s\n",
              Good ? "PASS" : "FAIL");
  {
    feme::warp::CompilerMemoryLease Source, Destination, Different;
    constexpr auto PayloadBytes = 256;
    constexpr auto TotalBytes =
        PayloadBytes + sizeof(feme::probe::WarpMemoryReservation);
    if (Source.reserve(&Memory, PayloadBytes) != S_OK)
      return false;
    auto DifferentMemory = Memory;
    DifferentMemory.Context = &DifferentMemory;
    if (Different.reserve(&DifferentMemory, 1) != S_OK)
      return false;
    feme::probe::WarpMemoryReservation Fill;
    if (Fill.reserve(Limit - Before - TotalBytes - 1 -
                     sizeof(feme::probe::WarpMemoryReservation)) != S_OK)
      return false;
    auto Full = [&] {
      return feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
             Charged == Limit;
    };
    auto Deny = [](void *, void **, void **, std::uint64_t) -> std::int32_t {
      return E_ABORT;
    };
    auto Transfer = feme::probe::transferWarpMemory;
    auto SplitBytes = 64 + sizeof(feme::probe::WarpMemoryReservation);
    Good &=
        Full() &&
        Source.transferTo(Source, SplitBytes, Transfer) == E_INVALIDARG &&
        Source.transferTo(Different, SplitBytes, Transfer) == E_INVALIDARG &&
        Source.transferTo(Destination, SplitBytes, nullptr) == E_INVALIDARG &&
        Full() && Source.transferTo(Destination, SplitBytes, Deny) == E_ABORT &&
        Full() && Source.transferTo(Destination, 1, Transfer) == E_INVALIDARG &&
        Full() &&
        Source.transferTo(Destination, TotalBytes + 1, Transfer) ==
            E_INVALIDARG &&
        Full() &&
        Source.transferTo(Destination, SplitBytes, Transfer) == S_OK &&
        Full() &&
        Destination.transferTo(Source, SplitBytes, Transfer) == S_OK &&
        Full() &&
        Source.transferTo(Destination, TotalBytes, Transfer) == S_OK &&
        Full() && Source.transferTo(Destination, 1, Transfer) == E_INVALIDARG &&
        Destination.transferTo(Source, TotalBytes, Transfer) == S_OK && Full();
  }
  Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
          Charged == Before;
  std::printf("Runtime memory callbacks transfer split=1 merge=1 full-move=1 "
              "non-oom=1 full-budget=1 retired=1: %s\n",
              Good ? "PASS" : "FAIL");
  return Good;
}

SIZE_T allocationBytes(SIZE_T Bytes) {
  SYSTEM_INFO System{};
  GetSystemInfo(&System);
  auto Alignment = SIZE_T(System.dwAllocationGranularity);
  return (Bytes + Alignment - 1) / Alignment * Alignment;
}

struct Handle {
  HANDLE Value = nullptr;
  explicit Handle(HANDLE Value = nullptr) : Value(Value) {}
  Handle(const Handle &) = delete;
  ~Handle() {
    if (Value && Value != INVALID_HANDLE_VALUE && !CloseHandle(Value)) {
      error("CloseHandle");
      ++CleanupFailures;
    }
  }
};

HRESULT nativeFailure(const char *Operation);

HRESULT workerPath(wchar_t *Path, DWORD Capacity) {
  auto Length = GetModuleFileNameW(nullptr, Path, Capacity);
  if (!Length || Length == Capacity)
    return nativeFailure("Get worker directory");
  auto *Slash = std::wcsrchr(Path, L'\\');
  if (!Slash || wcscpy_s(Slash + 1, Capacity - (Slash + 1 - Path),
                         L"feme-warp-compiler-worker-test.exe")) {
    std::fputs("Invalid compiler worker path\n", stderr);
    return E_INVALIDARG;
  }
  return S_OK;
}

HRESULT nativeFailure(const char *Operation) {
  auto Code = GetLastError();
  std::fprintf(stderr, "%s failed: %lu\n", Operation, Code);
  return Code ? HRESULT_FROM_WIN32(Code) : E_UNEXPECTED;
}

HRESULT imageFailure(const char *Reason) {
  std::fprintf(stderr, "%s\n", Reason);
  return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
}

HRESULT reservationBytes(HANDLE Process, const void *Address, SIZE_T &Bytes);

struct StartupImage {
  struct Dependency {
    HANDLE File = INVALID_HANDLE_VALUE;
    HMODULE Module = nullptr;
    BY_HANDLE_FILE_INFORMATION Identity{};
    SIZE_T Bytes = 0;
  };
  FeMeWarpMemoryCallbacks Memory;
  feme::warp::CompilerMemoryTransferCallback Transfer;
  feme::warp::CompilerMemoryLease Charge;
  HANDLE File = INVALID_HANDLE_VALUE;
  SIZE_T ImageBytes = 0, StackBytes = 0;
  SIZE_T DLLBytes = 0;
  std::array<Dependency, 64> DLLs{};
  unsigned DLLCount = 0;
  bool KeepPins = false;
  StartupImage()
      : StartupImage(feme::probe::getWarpMemoryCallbacks(),
                     feme::probe::transferWarpMemory) {}
  StartupImage(const FeMeWarpMemoryCallbacks &Memory,
               feme::warp::CompilerMemoryTransferCallback Transfer)
      : Memory(Memory), Transfer(Transfer) {}
  StartupImage(const StartupImage &) = delete;
  void retainUnretired() {
    Charge.retainLeakedBacking();
    // Keep the file pin alive while worker retirement remains unverified.
    KeepPins = true;
  }
  ~StartupImage() {
    if (KeepPins)
      return;
    for (unsigned I = 0; I < DLLCount; ++I) {
      if (DLLs[I].Module && !FreeLibrary(DLLs[I].Module)) {
        error("Release worker dependency reference");
        ++CleanupFailures;
        Charge.retainLeakedBacking();
      }
      if (DLLs[I].File != INVALID_HANDLE_VALUE && !CloseHandle(DLLs[I].File)) {
        error("Close pinned worker dependency");
        ++CleanupFailures;
        Charge.retainLeakedBacking();
      }
    }
    if (File != INVALID_HANDLE_VALUE && !CloseHandle(File)) {
      error("Close pinned worker image");
      ++CleanupFailures;
      Charge.retainLeakedBacking();
    }
  }

  static HRESULT read(HANDLE File, UINT64 FileBytes, UINT64 Offset, void *Data,
                      DWORD Bytes) {
    if (Offset > FileBytes || Bytes > FileBytes - Offset)
      return imageFailure("Truncated worker image headers");
    LARGE_INTEGER Position{};
    Position.QuadPart = Offset;
    DWORD Read = 0;
    if (!SetFilePointerEx(File, Position, nullptr, FILE_BEGIN) ||
        !ReadFile(File, Data, Bytes, &Read, nullptr))
      return nativeFailure("Read pinned worker image");
    if (Read != Bytes)
      return imageFailure("Incomplete worker image headers");
    return S_OK;
  }

  static HRESULT extents(HANDLE File, SIZE_T &Image, SIZE_T &Stack,
                         bool Library = false) {
    LARGE_INTEGER FileSize{};
    if (!GetFileSizeEx(File, &FileSize))
      return nativeFailure("Size pinned worker image");
    IMAGE_DOS_HEADER DOS{};
    IMAGE_NT_HEADERS64 NT{};
    if (FileSize.QuadPart < 0)
      return imageFailure("Invalid worker image size");
    auto Result = read(File, FileSize.QuadPart, 0, &DOS, sizeof(DOS));
    if (Result)
      return Result;
    if (DOS.e_magic != IMAGE_DOS_SIGNATURE || DOS.e_lfanew < LONG(sizeof(DOS)))
      return imageFailure("Invalid worker DOS headers");
    Result = read(File, FileSize.QuadPart, DOS.e_lfanew, &NT, sizeof(NT));
    if (Result)
      return Result;
    SYSTEM_INFO System{};
    GetSystemInfo(&System);
    auto Alignment = SIZE_T(System.dwAllocationGranularity);
    auto Maximum = std::numeric_limits<SIZE_T>::max();
    const auto &Optional = NT.OptionalHeader;
    if (NT.Signature != IMAGE_NT_SIGNATURE ||
        NT.FileHeader.SizeOfOptionalHeader < sizeof(Optional) ||
        Optional.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        !Optional.SizeOfImage || (!Library && !Optional.SizeOfStackReserve) ||
        (Library && !(NT.FileHeader.Characteristics & IMAGE_FILE_DLL)) ||
        Optional.SizeOfStackCommit > Optional.SizeOfStackReserve ||
        !Alignment || Optional.SizeOfStackReserve > Maximum - Alignment + 1 ||
        Optional.SizeOfImage > Maximum - Alignment + 1) {
      return imageFailure("Invalid worker image or stack extents");
    }
    Image = allocationBytes(Optional.SizeOfImage);
    Stack = allocationBytes(Optional.SizeOfStackReserve);
    if (Image > Maximum - Stack)
      return imageFailure("Overflowed worker startup extents");
    return S_OK;
  }

  static bool sameFile(const BY_HANDLE_FILE_INFORMATION &A,
                       const BY_HANDLE_FILE_INFORMATION &B) {
    return A.dwVolumeSerialNumber == B.dwVolumeSerialNumber &&
           A.nFileIndexHigh == B.nFileIndexHigh &&
           A.nFileIndexLow == B.nFileIndexLow;
  }

  HRESULT addDependency(const char *Name) {
    if (!*Name)
      return imageFailure("Empty worker dependency name");
    struct Reference {
      HMODULE Value = nullptr;
      ~Reference() {
        if (Value && !FreeLibrary(Value)) {
          error("Release inspected dependency reference");
          ++CleanupFailures;
        }
      }
    } Module;
    wchar_t Path[32768]{};
    if (GetModuleHandleExA(0, Name, &Module.Value)) {
      for (unsigned I = 0; I < DLLCount; ++I)
        if (DLLs[I].Module == Module.Value)
          return S_OK;
      auto Length =
          GetModuleFileNameW(Module.Value, Path, DWORD(std::size(Path)));
      if (!Length)
        return nativeFailure("Locate loaded worker dependency");
      if (Length == std::size(Path))
        return imageFailure("Truncated loaded worker dependency path");
    } else {
      if (GetLastError() != ERROR_MOD_NOT_FOUND)
        return nativeFailure("Resolve loaded worker dependency");
      auto Length = GetSystemDirectoryW(Path, DWORD(std::size(Path)));
      if (!Length)
        return nativeFailure("Locate worker system dependency directory");
      auto NameBytes = std::strlen(Name);
      if (Length >= std::size(Path) ||
          NameBytes >= std::size(Path) - Length - 1 ||
          std::strpbrk(Name, "\\/:")) {
        return imageFailure("Invalid unresolved worker dependency name");
      }
      Path[Length++] = L'\\';
      for (SIZE_T I = 0; I <= NameBytes; ++I) {
        auto Character = static_cast<unsigned char>(Name[I]);
        if (Character > 127)
          return imageFailure("Non-ASCII worker dependency name");
        Path[Length + I] = Character;
      }
    }
    Handle Candidate(CreateFileW(Path, GENERIC_READ, FILE_SHARE_READ, nullptr,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                                 nullptr));
    if (Candidate.Value == INVALID_HANDLE_VALUE)
      return nativeFailure("Pin worker dependency against replacement");
    BY_HANDLE_FILE_INFORMATION Identity{};
    if (!GetFileInformationByHandle(Candidate.Value, &Identity))
      return nativeFailure("Identify pinned worker dependency");
    for (unsigned I = 0; I < DLLCount; ++I)
      if (sameFile(Identity, DLLs[I].Identity))
        return S_OK;
    if (DLLCount == DLLs.size())
      return imageFailure("Worker dependency fixture capacity exceeded");
    SIZE_T Bytes = 0, UnusedStack = 0;
    auto Result = extents(Candidate.Value, Bytes, UnusedStack, true);
    if (Result)
      return Result;
    if (Bytes > std::numeric_limits<SIZE_T>::max() - DLLBytes)
      return imageFailure("Overflowed worker dependency allowance");
    auto &Entry = DLLs[DLLCount++];
    Entry.File = std::exchange(Candidate.Value, nullptr);
    Entry.Module = std::exchange(Module.Value, nullptr);
    Entry.Identity = Identity;
    Entry.Bytes = Bytes;
    DLLBytes += Bytes;
    return S_OK;
  }

  HRESULT inspectImports(const void *Data, SIZE_T Bytes) {
    auto *Base = static_cast<const unsigned char *>(Data);
    if (Bytes < sizeof(IMAGE_NT_HEADERS64)) {
      return imageFailure("Truncated inspected dependency image");
    }
    auto *DOS = reinterpret_cast<const IMAGE_DOS_HEADER *>(Base);
    if (DOS->e_magic != IMAGE_DOS_SIGNATURE || DOS->e_lfanew < 0 ||
        SIZE_T(DOS->e_lfanew) > Bytes - sizeof(IMAGE_NT_HEADERS64)) {
      return imageFailure("Invalid inspected dependency DOS header");
    }
    auto *NT =
        reinterpret_cast<const IMAGE_NT_HEADERS64 *>(Base + DOS->e_lfanew);
    if (NT->Signature != IMAGE_NT_SIGNATURE ||
        NT->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
      return imageFailure("Invalid inspected dependency image header");
    }
    const auto &Directory =
        NT->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!Directory.VirtualAddress && !Directory.Size)
      return S_OK;
    if (!Directory.VirtualAddress || Directory.VirtualAddress > Bytes ||
        Directory.Size > Bytes - Directory.VirtualAddress) {
      return imageFailure("Invalid inspected dependency import span");
    }
    auto *Rows = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR *>(
        Base + Directory.VirtualAddress);
    for (SIZE_T I = 0; I < Directory.Size / sizeof(*Rows); ++I) {
      if (!Rows[I].Name)
        return S_OK;
      if (Rows[I].Name >= Bytes ||
          !std::memchr(Base + Rows[I].Name, 0, Bytes - Rows[I].Name)) {
        return imageFailure("Invalid inspected dependency import name");
      }
      auto Result =
          addDependency(reinterpret_cast<const char *>(Base + Rows[I].Name));
      if (Result)
        return Result;
    }
    return imageFailure("Unterminated inspected dependency import directory");
  }

  static HRESULT inspectionRange(SIZE_T Bytes,
                                 MEM_ADDRESS_REQUIREMENTS &Bounds) {
    if (!Bytes)
      return imageFailure("Empty worker inspection extent");
    SYSTEM_INFO System{};
    GetSystemInfo(&System);
    auto Maximum =
        reinterpret_cast<ULONG_PTR>(System.lpMaximumApplicationAddress);
    auto Alignment = SIZE_T(System.dwAllocationGranularity);
    // Native hybrid images need a 64-bit inspection address, not low VA space.
    ULONG_PTR Address = 0x100000000ull;
    while (Address < Maximum) {
      MEMORY_BASIC_INFORMATION Memory{};
      if (VirtualQuery(reinterpret_cast<void *>(Address), &Memory,
                       sizeof(Memory)) != sizeof(Memory))
        return nativeFailure("Find bounded inspection address range");
      auto Base = reinterpret_cast<ULONG_PTR>(Memory.BaseAddress);
      auto Candidate = std::max(Base, Address);
      auto Aligned = (Candidate + Alignment - 1) / Alignment * Alignment;
      if (Memory.State == MEM_FREE && Aligned <= Maximum &&
          Bytes - 1 <= Maximum - Aligned && Aligned >= Base &&
          Aligned - Base <= Memory.RegionSize &&
          Bytes <= Memory.RegionSize - (Aligned - Base)) {
        Bounds.LowestStartingAddress = reinterpret_cast<void *>(Aligned);
        Bounds.HighestEndingAddress =
            reinterpret_cast<void *>(Aligned + Bytes - 1);
        return S_OK;
      }
      if (!Memory.RegionSize || Memory.RegionSize > Maximum - Base)
        break;
      Address = Base + Memory.RegionSize;
    }
    std::fputs("No bounded inspection address range available\n", stderr);
    return HRESULT_FROM_WIN32(ERROR_NOT_ENOUGH_MEMORY);
  }

  HRESULT inspectFile(HANDLE File, SIZE_T &Bytes) {
    feme::warp::CompilerMemoryLease MappingCharge;
    auto Result = MappingCharge.reserve(&Memory, Bytes);
    if (Result)
      return Result;
    HANDLE Mapping = CreateFileMappingW(
        File, nullptr, PAGE_READONLY | SEC_IMAGE, 0, 0, nullptr);
    if (!Mapping)
      return nativeFailure("Create admitted worker inspection mapping");
    void *Data = nullptr;
    MEM_ADDRESS_REQUIREMENTS Bounds{};
    for (;;) {
      Bounds = {};
      Result = inspectionRange(Bytes, Bounds);
      if (Result)
        break;
      MEM_EXTENDED_PARAMETER Parameter{};
      Parameter.Type = MemExtendedParameterAddressRequirements;
      Parameter.Pointer = &Bounds;
      Data = MapViewOfFile3(Mapping, GetCurrentProcess(), nullptr, 0, 0, 0,
                            PAGE_READONLY, &Parameter, 1);
      if (Data)
        break;
      auto Code = GetLastError();
      if (Code != ERROR_NOT_ENOUGH_MEMORY) {
        Result = nativeFailure("Map admitted worker inspection image");
        break;
      }
      std::fprintf(stderr,
                   "Bounded worker inspection capacity=%zu native-error=%lu; "
                   "growing by one allocation unit\n",
                   Bytes, Code);
      SYSTEM_INFO System{};
      GetSystemInfo(&System);
      auto Extra = SIZE_T(System.dwAllocationGranularity);
      feme::warp::CompilerMemoryLease Extension;
      if (!Extra || Extra > std::numeric_limits<SIZE_T>::max() - Bytes) {
        std::fputs("Overflowed worker inspection extent\n", stderr);
        Result = E_OUTOFMEMORY;
        break;
      }
      Result = Extension.reserve(&Memory, Extra);
      if (Result)
        break;
      Result = Extension.transferTo(MappingCharge, Extra, Transfer);
      if (Result)
        break;
      Bytes += Extra;
    }
    SIZE_T Actual = 0;
    auto Address = reinterpret_cast<ULONG_PTR>(Data);
    auto Lower = reinterpret_cast<ULONG_PTR>(Bounds.LowestStartingAddress);
    auto Upper = reinterpret_cast<ULONG_PTR>(Bounds.HighestEndingAddress);
    if (!Result)
      Result = reservationBytes(GetCurrentProcess(), Data, Actual);
    if (!Result && (Actual > Bytes || Address < Lower || Address > Upper ||
                    !Actual || Actual - 1 > Upper - Address))
      Result =
          imageFailure("Inspection mapping exceeded enforced address bounds");
    if (!Result)
      Result = inspectImports(Data, Actual);
    bool Retired = true;
    if (Data && !UnmapViewOfFile(Data)) {
      auto Failure = nativeFailure("Unmap admitted worker inspection image");
      if (!Result)
        Result = Failure;
      ++CleanupFailures;
      Retired = false;
    }
    if (!CloseHandle(Mapping)) {
      auto Failure = nativeFailure("Close admitted worker inspection mapping");
      if (!Result)
        Result = Failure;
      ++CleanupFailures;
      Retired = false;
    }
    if (!Retired)
      MappingCharge.retainLeakedBacking();
    return Result;
  }

  HRESULT inspectDependencies() {
    auto Result = inspectFile(File, ImageBytes);
    if (Result)
      return Result;
    for (unsigned I = 0; I < DLLCount; ++I) {
      auto Previous = DLLs[I].Bytes;
      Result = inspectFile(DLLs[I].File, DLLs[I].Bytes);
      if (Result)
        return Result;
      auto Growth = DLLs[I].Bytes - Previous;
      if (Growth > std::numeric_limits<SIZE_T>::max() - DLLBytes) {
        return imageFailure("Overflowed native worker dependency allowance");
      }
      DLLBytes += Growth;
    }
    return S_OK;
  }

  SIZE_T bytes() const { return ImageBytes + StackBytes + DLLBytes; }

  HRESULT initialize(const wchar_t *Path) {
    if (File != INVALID_HANDLE_VALUE) {
      std::fputs("Worker image already pinned\n", stderr);
      return E_INVALIDARG;
    }
    StartupImage Next(Memory, Transfer);
    Next.File = CreateFileW(Path, GENERIC_READ, FILE_SHARE_READ, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (Next.File == INVALID_HANDLE_VALUE)
      return nativeFailure("Pin worker image against replacement");
    // Windows compatibility handling can add this image without a PE import.
    // Admit its measured closure even when the current child does not load it.
    auto Result = Next.addDependency("apphelp.dll");
    if (!Result)
      Result = extents(Next.File, Next.ImageBytes, Next.StackBytes);
    if (!Result)
      Result = Next.inspectDependencies();
    if (Result)
      return Result;
    if (Next.ImageBytes >
            std::numeric_limits<SIZE_T>::max() - Next.StackBytes ||
        Next.DLLBytes > std::numeric_limits<SIZE_T>::max() - Next.ImageBytes -
                            Next.StackBytes) {
      return imageFailure("Overflowed worker startup allowance");
    }
    Result = Next.Charge.reserve(&Next.Memory, Next.bytes());
    if (Result)
      return Result;
    Charge.swap(Next.Charge);
    std::swap(File, Next.File);
    std::swap(ImageBytes, Next.ImageBytes);
    std::swap(StackBytes, Next.StackBytes);
    std::swap(DLLBytes, Next.DLLBytes);
    std::swap(DLLCount, Next.DLLCount);
    std::swap(DLLs, Next.DLLs);
    return S_OK;
  }
};

bool testStartupResults() {
  wchar_t Path[32768];
  if (workerPath(Path, DWORD(std::size(Path))))
    return false;
  UINT64 Limit = 0, Before = 0, After = 0;
  if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
    return false;
  struct Admission {
    unsigned Calls = 0, Releases = 0, Deny = 0, Transfers = 0;
    bool DenyTransfer = false;
    FeMeWarpMemoryCallbacks *Source = nullptr;
    FeMeWarpMemoryCallbacks callbacks() {
      FeMeWarpMemoryCallbacks Memory;
      Memory.Context = this;
      Memory.Reserve = [](void *Context, std::uint64_t Bytes,
                          void **Token) -> std::int32_t {
        auto &S = *static_cast<Admission *>(Context);
        ++S.Calls;
        S.Source->Context = nullptr;
        S.Source->Reserve = nullptr;
        S.Source->Release = nullptr;
        *Token = nullptr;
        if (S.Calls == S.Deny)
          return E_ABORT;
        const auto &Native = feme::probe::getWarpMemoryCallbacks();
        return Native.Reserve(Native.Context, Bytes, Token);
      };
      Memory.Release = [](void *Context, void *Token) {
        auto &S = *static_cast<Admission *>(Context);
        ++S.Releases;
        const auto &Native = feme::probe::getWarpMemoryCallbacks();
        Native.Release(Native.Context, Token);
      };
      return Memory;
    }
    static std::int32_t transfer(void *Context, void **Source,
                                 void **Destination, std::uint64_t Bytes) {
      auto &S = *static_cast<Admission *>(Context);
      ++S.Transfers;
      return S.DenyTransfer ? E_ABORT
                            : feme::probe::transferWarpMemory(
                                  nullptr, Source, Destination, Bytes);
    }
  };
  bool Good = true;
  unsigned FinalAdmission = 0;
  SIZE_T Capacity = 0;
  for (unsigned Case : {0, 1, 2}) {
    Admission State;
    State.Deny = Case == 2 ? FinalAdmission : Case;
    auto Memory = State.callbacks();
    State.Source = &Memory;
    {
      StartupImage Image(Memory, Admission::transfer);
      auto Result = Image.initialize(Path);
      Good &= Result == (Case ? E_ABORT : S_OK) && State.Calls &&
              !Memory.Context && !Memory.Reserve && !Memory.Release;
      if (!Case && !Result) {
        FinalAdmission = State.Calls;
        Capacity = Image.ImageBytes;
        Good &= Image.initialize(Path) == E_INVALIDARG &&
                feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
                After == Before + Image.bytes() +
                             sizeof(feme::probe::WarpMemoryReservation);
      } else
        Good &= State.Calls == State.Deny;
    }
    Good &= State.Releases == State.Calls - unsigned(Case != 0) &&
            feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
            After == Before;
  }
  SYSTEM_INFO System{};
  GetSystemInfo(&System);
  if (Capacity <= System.dwAllocationGranularity)
    return false;
  Handle File(CreateFileW(Path, GENERIC_READ, FILE_SHARE_READ, nullptr,
                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  if (File.Value == INVALID_HANDLE_VALUE)
    return error("Open startup result fixture");
  for (bool DenyTransfer : {false, true}) {
    Admission State;
    State.Deny = DenyTransfer ? 0 : 2;
    State.DenyTransfer = DenyTransfer;
    auto Memory = State.callbacks();
    State.Source = &Memory;
    {
      StartupImage Image(Memory, Admission::transfer);
      auto Bytes = Capacity - System.dwAllocationGranularity;
      Good &= Image.inspectFile(File.Value, Bytes) == E_ABORT &&
              State.Calls == 2 && State.Transfers == unsigned(DenyTransfer);
    }
    Good &= State.Releases == 1 + unsigned(DenyTransfer) &&
            feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
            After == Before;
  }
  DWORD Word = 0;
  SIZE_T Image = 0, Stack = 0;
  Good &= StartupImage::read(INVALID_HANDLE_VALUE, sizeof(Word), 0, &Word,
                             sizeof(Word)) ==
              HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE) &&
          StartupImage::extents(INVALID_HANDLE_VALUE, Image, Stack) ==
              HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE) &&
          StartupImage::read(INVALID_HANDLE_VALUE, 0, 1, &Word, sizeof(Word)) ==
              HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
  std::printf("Worker startup results admission=1 extension=1 transfer=1 "
              "native=1 malformed=1 snapshot=1 retired=1: %s\n",
              Good ? "PASS" : "FAIL");
  return Good;
}

SIZE_T startupBytes() {
  wchar_t Path[32768];
  if (workerPath(Path, DWORD(std::size(Path))))
    return 0;
  StartupImage Image;
  return Image.initialize(Path) == S_OK ? Image.bytes() : 0;
}

SIZE_T startupChargeBytes() {
  auto Bytes = startupBytes();
  return Bytes ? Bytes + sizeof(feme::probe::WarpMemoryReservation) : 0;
}

HRESULT reservationBytes(HANDLE Process, const void *Address, SIZE_T &Bytes) {
  MEMORY_BASIC_INFORMATION Memory{};
  if (VirtualQueryEx(Process, Address, &Memory, sizeof(Memory)) !=
      sizeof(Memory))
    return nativeFailure("Query worker reservation");
  auto Base = Memory.AllocationBase;
  auto Next = reinterpret_cast<ULONG_PTR>(Base);
  Bytes = 0;
  for (;;) {
    if (VirtualQueryEx(Process, reinterpret_cast<void *>(Next), &Memory,
                       sizeof(Memory)) != sizeof(Memory))
      return nativeFailure("Query worker reservation region");
    if (Memory.AllocationBase != Base)
      return Bytes ? S_OK : imageFailure("Empty worker reservation");
    if (!Memory.RegionSize ||
        Memory.RegionSize > std::numeric_limits<ULONG_PTR>::max() - Next) {
      return imageFailure("Invalid worker reservation region");
    }
    Bytes += Memory.RegionSize;
    Next += Memory.RegionSize;
  }
}

HRESULT verifyStartup(const PROCESS_INFORMATION &Process,
                      const StartupImage &Image) {
  CONTEXT Context{};
  Context.ContextFlags = CONTEXT_FULL;
  if (!GetThreadContext(Process.hThread, &Context))
    return nativeFailure("Read suspended worker initial context");
#if defined(_M_ARM64)
  auto StackPointer = Context.Sp;
#elif defined(_M_X64)
  auto StackPointer = Context.Rsp;
#else
#error Unsupported worker initial-stack architecture
#endif
  SIZE_T Stack = 0, MappedImage = 0;
  if (!StackPointer)
    return imageFailure("Empty suspended worker stack pointer");
  auto Result = reservationBytes(
      Process.hProcess, reinterpret_cast<void *>(StackPointer - 1), Stack);
  if (Result)
    return Result;
  for (ULONG_PTR Address = 0;;) {
    MEMORY_BASIC_INFORMATION Region{};
    if (VirtualQueryEx(Process.hProcess, reinterpret_cast<void *>(Address),
                       &Region, sizeof(Region)) != sizeof(Region))
      return nativeFailure("Find suspended worker image");
    if (Region.Type == MEM_IMAGE &&
        Region.BaseAddress == Region.AllocationBase) {
      wchar_t Name[32768];
      auto Length = GetMappedFileNameW(Process.hProcess, Region.AllocationBase,
                                       Name, DWORD(std::size(Name)));
      if (!Length)
        return nativeFailure("Identify suspended worker image");
      if (Length == std::size(Name))
        return imageFailure("Truncated suspended worker image path");
      auto *Slash = std::wcsrchr(Name, L'\\');
      if (Slash &&
          !std::wcscmp(Slash + 1, L"feme-warp-compiler-worker-test.exe")) {
        Result = reservationBytes(Process.hProcess, Region.AllocationBase,
                                  MappedImage);
        if (Result)
          return Result;
        break;
      }
    }
    if (!Region.RegionSize ||
        Region.RegionSize > std::numeric_limits<ULONG_PTR>::max() - Address) {
      return imageFailure("Suspended worker image not found");
    }
    Address += Region.RegionSize;
  }
  bool Good = MappedImage <= Image.ImageBytes && Stack == Image.StackBytes;
  std::printf("Worker startup image=%zu stack=%zu mapped-image=%zu "
              "reserved-stack=%zu pinned=1: %s\n",
              Image.ImageBytes, Image.StackBytes, MappedImage, Stack,
              Good ? "PASS" : "FAIL");
  return Good ? S_OK : HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
}

HRESULT verifyLoader(HANDLE Process, const StartupImage &Image) {
  HMODULE Modules[65]{};
  DWORD Needed = 0;
  if (!EnumProcessModules(Process, Modules, sizeof(Modules), &Needed))
    return nativeFailure("Enumerate loaded compiler images");
  if (Needed > sizeof(Modules) || Needed % sizeof(HMODULE)) {
    return imageFailure("Loaded compiler image fixture capacity exceeded");
  }
  BY_HANDLE_FILE_INFORMATION Root{};
  if (!GetFileInformationByHandle(Image.File, &Root))
    return nativeFailure("Identify admitted compiler executable");
  bool SeenRoot = false, Good = true;
  std::array<bool, 64> SeenDLLs{};
  SIZE_T MappedBytes = 0;
  auto Count = unsigned(Needed / sizeof(HMODULE));
  for (unsigned I = 0; I < Count; ++I) {
    wchar_t Path[32768]{};
    auto Length =
        GetModuleFileNameExW(Process, Modules[I], Path, DWORD(std::size(Path)));
    if (!Length)
      return nativeFailure("Locate loaded compiler image");
    if (Length == std::size(Path))
      return imageFailure("Truncated loaded compiler image path");
    Handle File(CreateFileW(Path, GENERIC_READ, FILE_SHARE_READ, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (File.Value == INVALID_HANDLE_VALUE)
      return nativeFailure("Open loaded compiler image identity");
    BY_HANDLE_FILE_INFORMATION Identity{};
    if (!GetFileInformationByHandle(File.Value, &Identity))
      return nativeFailure("Read loaded compiler image identity");
    SIZE_T Bytes = 0;
    auto Result = reservationBytes(Process, Modules[I], Bytes);
    if (Result)
      return Result;
    bool Known = false;
    if (StartupImage::sameFile(Identity, Root)) {
      Good &= !SeenRoot && Bytes <= Image.ImageBytes;
      SeenRoot = Known = true;
    } else {
      for (unsigned J = 0; J < Image.DLLCount; ++J)
        if (StartupImage::sameFile(Identity, Image.DLLs[J].Identity)) {
          Known = !SeenDLLs[J] && Bytes <= Image.DLLs[J].Bytes;
          SeenDLLs[J] = true;
          break;
        }
    }
    if (!Known) {
      std::fprintf(stderr, "Unadmitted compiler image: %ls bytes=%zu\n", Path,
                   Bytes);
      return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }
    MappedBytes += Bytes;
  }
  Good &= SeenRoot && MappedBytes <= Image.ImageBytes + Image.DLLBytes;
  std::printf("Worker loaded images count=%u admitted-dlls=%u "
              "mapped-image-bytes=%zu allowance=%zu pinned=1: %s\n",
              Count, Image.DLLCount, MappedBytes,
              Image.ImageBytes + Image.DLLBytes, Good ? "PASS" : "FAIL");
  return Good ? S_OK : HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
}

struct InspectionObservation {
  decltype(&MapViewOfFile3) Map = nullptr;
  decltype(&UnmapViewOfFile) Unmap = nullptr;
  UINT64 Expected = 0;
  SIZE_T Capacity = 0;
  void *View = nullptr;
  unsigned Maps = 0, Unmaps = 0;
  bool Active = false, FailUnmap = false, Good = true;
} Inspection;

bool inspectionCharged() {
  UINT64 Limit = 0, Bytes = 0;
  return feme::probe::getWarpMemoryBudget(Limit, Bytes) == S_OK &&
         Bytes == Inspection.Expected;
}

PVOID WINAPI observeInspectionMap(HANDLE Mapping, HANDLE Process, PVOID Base,
                                  ULONG64 Offset, SIZE_T Bytes,
                                  ULONG Allocation, ULONG Protection,
                                  MEM_EXTENDED_PARAMETER *Parameters,
                                  ULONG ParameterCount) {
  if (Inspection.Active) {
    ++Inspection.Maps;
    Inspection.Good &= inspectionCharged() && Process == GetCurrentProcess() &&
                       !Base && !Offset && !Bytes && !Allocation &&
                       Protection == PAGE_READONLY && Parameters &&
                       ParameterCount == 1;
    if (Parameters && ParameterCount == 1 &&
        Parameters->Type == MemExtendedParameterAddressRequirements &&
        Parameters->Pointer) {
      auto *Bounds =
          static_cast<MEM_ADDRESS_REQUIREMENTS *>(Parameters->Pointer);
      auto Low = reinterpret_cast<ULONG_PTR>(Bounds->LowestStartingAddress);
      auto High = reinterpret_cast<ULONG_PTR>(Bounds->HighestEndingAddress);
      Inspection.Good &= High >= Low && High - Low + 1 == Inspection.Capacity;
    } else
      Inspection.Good = false;
  }
  auto *Result =
      Inspection.Map(Mapping, Process, Base, Offset, Bytes, Allocation,
                     Protection, Parameters, ParameterCount);
  auto Code = GetLastError();
  if (Inspection.Active) {
    Inspection.View = Result;
    Inspection.Good &= inspectionCharged();
  }
  SetLastError(Code);
  return Result;
}

BOOL WINAPI observeInspectionUnmap(LPCVOID Address) {
  if (Inspection.Active) {
    ++Inspection.Unmaps;
    Inspection.Good &= Address == Inspection.View && inspectionCharged();
    if (std::exchange(Inspection.FailUnmap, false)) {
      SetLastError(ERROR_ACCESS_DENIED);
      return FALSE;
    }
  }
  auto Result = Inspection.Unmap(Address);
  auto Code = GetLastError();
  if (Inspection.Active)
    Inspection.Good &= inspectionCharged();
  SetLastError(Code);
  return Result;
}

bool testInspectionMemory() {
  wchar_t Path[32768];
  if (workerPath(Path, DWORD(std::size(Path))))
    return false;
  Handle File(CreateFileW(Path, GENERIC_READ, FILE_SHARE_READ, nullptr,
                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  if (File.Value == INVALID_HANDLE_VALUE)
    return error("Open inspection admission fixture");
  SIZE_T Capacity = 0, Stack = 0;
  if (StartupImage::extents(File.Value, Capacity, Stack))
    return false;
  {
    StartupImage Warm;
    if (Warm.inspectFile(File.Value, Capacity))
      return false;
  }
  auto **Map = feme::warp::test::findImportSlot("MapViewOfFile3");
  auto **Unmap = feme::warp::test::findImportSlot("UnmapViewOfFile");
  if (!Map || !Unmap) {
    std::fputs("Inspection mapping imports not found uniquely\n", stderr);
    return false;
  }
  auto *SavedMap = *Map, *SavedUnmap = *Unmap;
  auto OriginalMap = reinterpret_cast<decltype(Inspection.Map)>(SavedMap);
  auto OriginalUnmap = reinterpret_cast<decltype(Inspection.Unmap)>(SavedUnmap);
  Inspection = {OriginalMap, OriginalUnmap};
  bool Good = feme::warp::test::setImportSlot(
      Map, reinterpret_cast<void *>(&observeInspectionMap));
  Good &= feme::warp::test::setImportSlot(
      Unmap, reinterpret_cast<void *>(&observeInspectionUnmap));
  SYSTEM_INFO System{};
  GetSystemInfo(&System);
  if (Good) {
    for (unsigned Case = 0; Case != 4; ++Case) {
      UINT64 Limit = 0, Before = 0, After = 0;
      if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK) {
        Good = false;
        break;
      }
      if (Capacity <= System.dwAllocationGranularity) {
        std::fputs("Insufficient bounded inspection fixture capacity\n",
                   stderr);
        Good = false;
        break;
      }
      auto Bytes = Capacity;
      if (Case == 1)
        Bytes -= System.dwAllocationGranularity;
      auto Available = Bytes + sizeof(feme::probe::WarpMemoryReservation) -
                       (Case == 0 ? 1 : 0);
      auto RetainedBytes =
          Capacity + sizeof(feme::probe::WarpMemoryReservation);
      if (Before >= Limit || Available >= Limit - Before) {
        std::fputs("Insufficient bounded inspection fixture allowance\n",
                   stderr);
        Good = false;
        break;
      }
      Inspection = {OriginalMap, OriginalUnmap, Limit, Bytes};
      Inspection.FailUnmap = Case == 3;
      auto Failures = CleanupFailures;
      bool Passed = false;
      {
        feme::probe::WarpMemoryReservation Fill;
        if (Fill.reserve(Limit - Before - Available) != S_OK) {
          Good = false;
          break;
        }
        StartupImage Subject;
        Inspection.Active = true;
        auto Result = Subject.inspectFile(File.Value, Bytes);
        Inspection.Active = false;
        auto ExpectedResult = Case == 2 ? S_OK
                              : Case == 3
                                  ? HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED)
                                  : E_OUTOFMEMORY;
        Passed = Inspection.Good && Result == ExpectedResult &&
                 Inspection.Maps == (Case == 0 ? 0u : 1u) &&
                 Inspection.Unmaps == (Case >= 2 ? 1u : 0u) &&
                 feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
                 After == Limit - Available + (Case == 3 ? RetainedBytes : 0);
      }
      Passed &= feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
                After == Before + (Case == 3 ? RetainedBytes : 0);
      if (Case == 3) {
        bool ExpectedFailure = CleanupFailures == Failures + 1;
        Passed &= ExpectedFailure && Inspection.View && !Inspection.FailUnmap;
        if (Inspection.View)
          Passed &= OriginalUnmap(Inspection.View) != FALSE;
        if (ExpectedFailure)
          --CleanupFailures;
        Passed &= feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
                  After == Before + RetainedBytes;
      } else
        Passed &= CleanupFailures == Failures;
      std::printf("Worker inspection memory case=%u maps=%u unmaps=%u "
                  "retained=%zu: %s\n",
                  Case, Inspection.Maps, Inspection.Unmaps,
                  Case == 3 ? RetainedBytes : SIZE_T(0),
                  Passed ? "PASS" : "FAIL");
      Good &= Passed;
    }
  }
  Inspection.Active = false;
  bool Restored = feme::warp::test::setImportSlot(Map, SavedMap);
  Restored &= feme::warp::test::setImportSlot(Unmap, SavedUnmap);
  Restored &= *Map == SavedMap && *Unmap == SavedUnmap;
  std::printf("Worker inspection mapping imports restored=%u: %s\n",
              unsigned(Restored), Good && Restored ? "PASS" : "FAIL");
  return Good && Restored;
}
#endif

struct View {
  void *Data = nullptr;
  ~View() {
    if (Data && !UnmapViewOfFile(Data)) {
      error("UnmapViewOfFile");
      ++CleanupFailures;
    }
  }
};

#ifndef FEME_WARP_ISOLATION_WORKER
using Attributes = CompilerProcessAttributes;
using Transport = CompilerSharedTransport;

SIZE_T attributeBytes() {
  SIZE_T Bytes = 0;
  return Attributes::size(Bytes) == S_OK ? allocationBytes(Bytes) : 0;
}

SIZE_T attributeChargeBytes() {
  return attributeBytes() + sizeof(feme::probe::WarpMemoryReservation);
}

SIZE_T transportBytes(std::uint32_t Count) {
  SIZE_T Bytes = sizeof(Message) + SIZE_T(Count) * 4 + Guard.size();
  return allocationBytes(Bytes);
}

SIZE_T transportChargeBytes(std::uint32_t Count) {
  return transportBytes(Count) + sizeof(feme::probe::WarpMemoryReservation);
}

decltype(&CreateFileMappingW) OriginalCreateMapping = nullptr;
decltype(&MapViewOfFile) OriginalMapView = nullptr;
decltype(&UnmapViewOfFile) OriginalUnmapView = nullptr;
decltype(&CloseHandle) OriginalClose = nullptr;
struct TransportObservation {
  bool Active = false, Good = true;
  int FailOperation = -1;
  SIZE_T Bytes = 0;
  std::array<unsigned, 4> Calls{};
  std::array<UINT64, 4> Charged{};
} MappingObservation;

bool observeTransportCall(unsigned Operation) {
  if (!MappingObservation.Active)
    return false;
  ++MappingObservation.Calls[Operation];
  UINT64 Limit = 0;
  MappingObservation.Good &=
      feme::probe::getWarpMemoryBudget(
          Limit, MappingObservation.Charged[Operation]) == S_OK;
  if (MappingObservation.FailOperation != int(Operation))
    return false;
  MappingObservation.FailOperation = -1;
  SetLastError(Operation < 2 ? ERROR_NOT_ENOUGH_MEMORY : ERROR_ACCESS_DENIED);
  return true;
}

HANDLE WINAPI observeCreateMapping(HANDLE File, LPSECURITY_ATTRIBUTES Security,
                                   DWORD Protection, DWORD High, DWORD Low,
                                   LPCWSTR Name) {
  if (MappingObservation.Active)
    MappingObservation.Bytes = SIZE_T((UINT64(High) << 32) | Low);
  if (observeTransportCall(0))
    return nullptr;
  return OriginalCreateMapping(File, Security, Protection, High, Low, Name);
}
void *WINAPI observeMapView(HANDLE Mapping, DWORD Access, DWORD High, DWORD Low,
                            SIZE_T Bytes) {
  if (observeTransportCall(1))
    return nullptr;
  return OriginalMapView(Mapping, Access, High, Low, Bytes);
}
BOOL WINAPI observeUnmapView(const void *Data) {
  return observeTransportCall(2) ? FALSE : OriginalUnmapView(Data);
}
BOOL WINAPI observeClose(HANDLE Object) {
  return observeTransportCall(3) ? FALSE : OriginalClose(Object);
}

bool testTransportAdmission() {
  const char *Names[]{"CreateFileMappingW", "MapViewOfFile", "UnmapViewOfFile",
                      "CloseHandle"};
  void *Observers[]{reinterpret_cast<void *>(&observeCreateMapping),
                    reinterpret_cast<void *>(&observeMapView),
                    reinterpret_cast<void *>(&observeUnmapView),
                    reinterpret_cast<void *>(&observeClose)};
  std::array<void **, 4> Slots{};
  std::array<void *, 4> Saved{};
  for (unsigned I = 0; I < Slots.size(); ++I) {
    Slots[I] = feme::warp::test::findImportSlot(Names[I]);
    if (!Slots[I]) {
      std::fprintf(stderr, "Transport import not found uniquely: %s\n",
                   Names[I]);
      return false;
    }
    Saved[I] = *Slots[I];
  }
  OriginalCreateMapping =
      reinterpret_cast<decltype(OriginalCreateMapping)>(Saved[0]);
  OriginalMapView = reinterpret_cast<decltype(OriginalMapView)>(Saved[1]);
  OriginalUnmapView = reinterpret_cast<decltype(OriginalUnmapView)>(Saved[2]);
  OriginalClose = reinterpret_cast<decltype(OriginalClose)>(Saved[3]);
  bool Installed = true;
  for (unsigned I = 0; I < Slots.size(); ++I)
    Installed &= feme::warp::test::setImportSlot(Slots[I], Observers[I]);
  bool Passed = Installed && [&] {
    UINT64 Limit = 0, Before = 0, After = 0;
    if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
      return false;
    constexpr unsigned Count = 2;
    auto Bytes = transportBytes(Count);
    auto ChargedBytes = transportChargeBytes(Count);
    SECURITY_ATTRIBUTES Security{sizeof(Security), nullptr, TRUE};
    bool Good = true;
    for (unsigned Kind = 0; Kind != 4; ++Kind) {
      {
        feme::probe::WarpMemoryReservation Fill;
        if (Kind == 3 && Fill.reserve(Limit - Before) != S_OK)
          return false;
        MappingObservation = {};
        MappingObservation.Active = true;
        MappingObservation.FailOperation = Kind == 1 ? 0 : Kind == 2 ? 1 : -1;
        {
          Transport Shared(&CleanupFailures);
          auto Result = Shared.initialize(
              Bytes, Security, &feme::probe::getWarpMemoryCallbacks());
          bool Created = Result == S_OK;
          auto ExpectedResult =
              Kind == 0   ? S_OK
              : Kind == 3 ? E_OUTOFMEMORY
                          : HRESULT_FROM_WIN32(ERROR_NOT_ENOUGH_MEMORY);
          Good &= Result == ExpectedResult;
          Good &= Created == (Kind == 0) && bool(Shared.Mapping) == Created &&
                  bool(Shared.Data) == Created &&
                  feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
                  After == (Kind == 3 ? Limit
                                      : Before + (Created ? ChargedBytes : 0));
        }
        MappingObservation.Active = false;
        std::array<unsigned, 4> Expected =
            Kind == 0   ? std::array<unsigned, 4>{1, 1, 1, 1}
            : Kind == 1 ? std::array<unsigned, 4>{1, 0, 0, 0}
            : Kind == 2 ? std::array<unsigned, 4>{1, 1, 0, 1}
                        : std::array<unsigned, 4>{};
        Good &= MappingObservation.Good &&
                MappingObservation.FailOperation == -1 &&
                MappingObservation.Calls == Expected;
        for (unsigned I = 0; I < Expected.size(); ++I)
          if (Expected[I])
            Good &= MappingObservation.Charged[I] == Before + ChargedBytes;
        if (Kind != 3)
          Good &= MappingObservation.Bytes == Bytes;
      }
      Good &= feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
              After == Before;
    }
    std::printf("Transport admission bytes=%zu precharged=1 denied-calls=0 "
                "rollback=1 charged-through-close=1: %s\n",
                Bytes, Good ? "PASS" : "FAIL");
    UINT64 Retained = 0;
    for (int Operation : {2, 3}) {
      MappingObservation = {};
      MappingObservation.Active = true;
      auto Failures = CleanupFailures;
      {
        Transport Shared(&CleanupFailures);
        if (Shared.initialize(Bytes, Security,
                              &feme::probe::getWarpMemoryCallbacks()))
          return false;
        MappingObservation.FailOperation = Operation;
        Good &= Shared.release() == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED);
      }
      MappingObservation.Active = false;
      bool ExpectedFailure = CleanupFailures == Failures + 1;
      Retained += ChargedBytes;
      Good &= ExpectedFailure && MappingObservation.Good &&
              MappingObservation.FailOperation == -1 &&
              feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
              After == Before + Retained;
      if (ExpectedFailure)
        --CleanupFailures;
      bool Recovered = false;
      {
        Transport Next(&CleanupFailures);
        Recovered =
            Next.initialize(Bytes, Security,
                            &feme::probe::getWarpMemoryCallbacks()) == S_OK;
      }
      Good &= Recovered &&
              feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
              After == Before + Retained;
      std::printf("Transport failed-%s retained=%llu recovery=%u: %s\n",
                  Operation == 2 ? "unmap" : "close", Retained,
                  unsigned(Recovered), Good ? "PASS" : "FAIL");
    }
    return Good;
  }();
  MappingObservation.Active = false;
  bool Restored = true;
  for (unsigned I = 0; I < Slots.size(); ++I) {
    Restored &= feme::warp::test::setImportSlot(Slots[I], Saved[I]);
    Restored &= *Slots[I] == Saved[I];
  }
  std::printf("Transport allocation imports restored=%u: %s\n",
              unsigned(Restored), Passed && Restored ? "PASS" : "FAIL");
  return Passed && Restored;
}

struct Child {
  feme::warp::CompilerMemoryLease Charge;
  Transport &Shared;
  StartupImage &Image;
  HANDLE Job = nullptr;
  Handle Process, Thread;
  bool Joined = false;
  explicit Child(HANDLE Job, const PROCESS_INFORMATION &Info,
                 feme::warp::CompilerMemoryLease &&Charge, Transport &Shared,
                 StartupImage &Image)
      : Charge(std::move(Charge)), Shared(Shared), Image(Image), Job(Job),
        Process(Info.hProcess), Thread(Info.hThread) {}
  ~Child() {
    if (!Joined) {
      if (!TerminateJobObject(Job, WorkerFailure)) {
        error("TerminateJobObject cleanup");
        ++CleanupFailures;
      }
      if (WaitForSingleObject(Process.Value, 5000) != WAIT_OBJECT_0) {
        std::fputs("Compiler child cleanup did not join\n", stderr);
        ++CleanupFailures;
      } else
        Joined = true;
    }
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION Accounting{};
    if (!Joined || !feme::warp::test::waitForJobRetirement(Job, Accounting)) {
      std::fputs("Retaining unretired worker private-commit allowance\n",
                 stderr);
      ++CleanupFailures;
      Charge.retainLeakedBacking();
      Shared.retainUnretired();
      Image.retainUnretired();
    }
  }
};
#endif

#ifdef FEME_WARP_ISOLATION_WORKER
Message *WorkerMessage = nullptr;
[[noreturn]] void allocationFailure() {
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
  std::vector<RemoteMemoryManager *> Managers;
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
    bool Described = false;
  };
  Message &M;
  HANDLE Go, Done;
  std::vector<Section> Sections;
  std::shared_ptr<RemoteLinkState> State;
  std::uint32_t SectionCapacity = 0;
  bool Failed = false;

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
    if (Failed || !Size || Sections.size() == SectionCapacity || !request(P))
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
    Sections.push_back({Local, M.Transfer.Address, M.Transfer.Section, Size});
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
    this->State->Managers.push_back(this);
  }
  ~RemoteMemoryManager() override {
    auto &Managers = State->Managers;
    Managers.erase(std::remove(Managers.begin(), Managers.end(), this),
                   Managers.end());
    for (auto &S : Sections)
      if (!VirtualFree(S.Local, 0, MEM_RELEASE)) {
        error("Free local relocation storage");
        ++CleanupFailures;
      }
  }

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
    for (const auto &S : Sections)
      Dyld.mapSectionAddress(S.Local, S.Remote);
  }

  void describe(const llvm::object::ObjectFile &Object,
                const llvm::RuntimeDyld::LoadedObjectInfo &Info) {
    for (const auto &Source : Object.sections()) {
      auto Address = Info.getSectionLoadAddress(Source);
      if (!Address)
        continue;
      for (auto &S : Sections) {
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
    for (const auto &S : Sections) {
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
  std::vector<RemoteRange> Ranges;
  std::vector<RemoteRequirement> Original;
  R.RangeCount = std::uint32_t(Info.BoundRanges.size());
  R.RequirementCount = std::uint32_t(Requirements.size());
  R.StaticHeapIndexCount = std::uint32_t(Info.StaticHeapIndices.size());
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
  std::vector<std::uint8_t> Metadata(Layout.Bytes);
  auto Append = [&](const void *Data, size_t Size, MetadataSpan &Span) {
    if (Size > Metadata.max_size() - Metadata.size())
      return false;
    Span = {Metadata.size() - Layout.Metadata, Size};
    if (Size)
      Metadata.insert(Metadata.end(), static_cast<const std::uint8_t *>(Data),
                      static_cast<const std::uint8_t *>(Data) + Size);
    return true;
  };
  const auto Signature = Stage.getSignature();
  if (!Append(Info.EntryName.data(), Info.EntryName.size(), R.EntryName) ||
      !Append(Signature.data(), Signature.size(), R.Signature)) {
    std::fputs("Compiler worker metadata extent is not representable\n",
               stderr);
    return E_OUTOFMEMORY;
  }
  R.SharedSize = Stage.GroupSharedReqs.Size;
  R.SharedAlignment = Stage.GroupSharedReqs.Alignment;
  for (const auto &Range : Info.BoundRanges)
    Ranges.push_back({Range.Space, Range.BaseRegister, Range.RangeSize,
                      Range.HeapBase, std::uint32_t(Range.Class),
                      std::uint32_t(Range.Namespace)});
  for (const auto &Requirement : Requirements) {
    Original.emplace_back();
    auto &Output = Original.back();
    if (!Append(Requirement.Function.data(), Requirement.Function.size(),
                Output.Function)) {
      std::fputs(
          "Compiler worker requirement name extent is not representable\n",
          stderr);
      return E_OUTOFMEMORY;
    }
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
  R.MetadataSize = Metadata.size() - Layout.Metadata;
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
  if (!Ranges.empty())
    std::memcpy(Metadata.data() + Layout.Ranges, Ranges.data(),
                Ranges.size() * sizeof(RemoteRange));
  if (!Original.empty())
    std::memcpy(Metadata.data() + Layout.Requirements, Original.data(),
                Original.size() * sizeof(RemoteRequirement));
  if (!Info.StaticHeapIndices.empty())
    std::memcpy(Metadata.data() + Layout.Indices, Info.StaticHeapIndices.data(),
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
  Result = Transfer(Request::MetadataReserve, 0, Metadata.size());
  if (FAILED(Result))
    return Result;
  for (SIZE_T Offset = 0; Offset < Metadata.size();) {
    auto Bytes = std::min(SIZE_T(PacketSize), Metadata.size() - Offset);
    std::memcpy(M.Payload.data(), Metadata.data() + Offset, Bytes);
    Result = Transfer(Request::MetadataCopy, Offset, Bytes);
    if (FAILED(Result))
      return Result;
    Offset += Bytes;
  }
  return S_OK;
}

int worker(HANDLE Mapping, HANDLE Ready, HANDLE Go, HANDLE Done) {
  View Shared;
  Shared.Data = MapViewOfFile(Mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0);
  if (!Shared.Data)
    return 2;
  auto &M = *static_cast<Message *>(Shared.Data);
  WorkerMessage = &M;
  WorkerHandlers Handlers;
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
        for (auto *Manager : State->Managers)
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
#else

HRESULT setLimits(HANDLE Job, SIZE_T Bytes) {
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION Limits{};
  Limits.BasicLimitInformation.LimitFlags = WorkerLimitFlags;
  Limits.BasicLimitInformation.ActiveProcessLimit = 1;
  Limits.ProcessMemoryLimit = Limits.JobMemoryLimit = Bytes;
  if (!SetInformationJobObject(Job, JobObjectExtendedLimitInformation, &Limits,
                               sizeof(Limits)))
    return nativeFailure("SetInformationJobObject limits");
  return S_OK;
}

template <typename T> struct AdmittedArray {
  static_assert(std::is_trivially_copyable_v<T> &&
                std::is_trivially_destructible_v<T>);
  feme::probe::WarpMemoryReservation Charge;
  T *Data = nullptr;
  SIZE_T Bytes = 0;

  AdmittedArray() = default;
  AdmittedArray(const AdmittedArray &) = delete;
  ~AdmittedArray() { release(); }

  void retain() {
    Charge.retainLeakedBacking();
    Data = nullptr;
    Bytes = 0;
  }

  HRESULT release() {
    if (Data && !VirtualFree(Data, 0, MEM_RELEASE)) {
      auto LastError = GetLastError();
      error("Free executor native storage");
      ++CleanupFailures;
      retain();
      return LastError ? HRESULT_FROM_WIN32(LastError) : E_UNEXPECTED;
    }
    Data = nullptr;
    Bytes = 0;
    feme::probe::WarpMemoryReservation Released;
    Charge.swap(Released);
    return S_OK;
  }

  HRESULT reserve(SIZE_T Count, SIZE_T Used = 0) {
    SYSTEM_INFO System{};
    GetSystemInfo(&System);
    auto Maximum = std::numeric_limits<SIZE_T>::max();
    if (Used > Bytes / sizeof(T))
      return E_INVALIDARG;
    if (Count > (Maximum - System.dwAllocationGranularity + 1) / sizeof(T))
      return E_OUTOFMEMORY;
    auto Needed = allocationBytes(Count * sizeof(T));
    if (Needed <= Bytes)
      return S_OK;
    AdmittedArray Next;
    auto Result = Next.Charge.reserve(Needed);
    if (FAILED(Result))
      return Result;
    Next.Data = static_cast<T *>(VirtualAlloc(
        nullptr, Needed, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!Next.Data) {
      auto LastError = GetLastError();
      error("Allocate executor native storage");
      return LastError ? HRESULT_FROM_WIN32(LastError) : E_UNEXPECTED;
    }
    Next.Bytes = Needed;
    std::uninitialized_value_construct_n(Next.Data, Needed / sizeof(T));
    if (Used)
      std::copy_n(Data, Used, Next.Data);
    Result = release();
    Data = std::exchange(Next.Data, nullptr);
    Bytes = std::exchange(Next.Bytes, 0);
    Charge.swap(Next.Charge);
    return Result;
  }
};
struct ModuleArray {
  TransportStorage Storage{&CleanupFailures};
  HMODULE *Data = nullptr;
  SIZE_T Bytes = 0;

  void retain() {
    Storage.retain();
    Data = nullptr;
    Bytes = 0;
  }

  HRESULT release() {
    auto Result = Storage.release();
    Data = nullptr;
    Bytes = 0;
    return Result;
  }

  HRESULT reserve(const FeMeWarpMemoryCallbacks &Memory, SIZE_T Count,
                  SIZE_T Used = 0) {
    if (Used > Bytes / sizeof(HMODULE))
      return E_INVALIDARG;
    if (Count > std::numeric_limits<SIZE_T>::max() / sizeof(HMODULE))
      return E_OUTOFMEMORY;
    if (Count * sizeof(HMODULE) <= Bytes)
      return S_OK;
    TransportStorage Next{&CleanupFailures};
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
};

struct ExecutableArtifact {
  struct Section {
    SIZE_T Offset = 0, Size = 0, Received = 0, LogicalSize = 0;
    Request Kind = Request::None;
    bool Finalized = false;
    bool Registered = false;
    bool Described = false;
  };
  TransportStorage OwnerBacking{&CleanupFailures},
      CodeBacking{&CleanupFailures};
  void *Base = nullptr;
  SIZE_T Used = 0, Capacity = 0, CodeCapacity = 0;
  std::array<Section, FixtureSections> FixtureRows{};
  llvm::MutableArrayRef<Section> Sections{FixtureRows};
  ModuleArray Imports;
  SIZE_T ImportCount = 0;
  unsigned MissingSymbols = 0;
  unsigned Count = 0;
  std::uint64_t Transfers = 0, SectionTransfers = 0;
  unsigned Invocations = 0;
  RetainedReflection Reflection;
  FeMeWarpMemoryCallbacks Memory;
  TransportStorage Metadata{&CleanupFailures};
  SIZE_T MetadataReceived = 0, MetadataExtent = 0;
  llvm::MutableArrayRef<feme::cpu::BoundResourceRange> Ranges;
  std::optional<feme::cpu::ExecutableStage> Stage;

  explicit ExecutableArtifact(const FeMeWarpMemoryCallbacks &Memory =
                                  feme::probe::getWarpMemoryCallbacks())
      : Memory(Memory) {}

  ~ExecutableArtifact() {
    Stage.reset();
    release();
  }

  void release() {
    Reflection = {};
    Ranges = {};
    MetadataReceived = MetadataExtent = 0;
    bool UnwindFailed = false;
#ifdef _WIN64
    for (auto &S : Sections) {
      if (S.Registered &&
          !RtlDeleteFunctionTable(reinterpret_cast<PRUNTIME_FUNCTION>(
              static_cast<unsigned char *>(Base) + S.Offset))) {
        std::fputs("Delete transported unwind table failed\n", stderr);
        ++CleanupFailures;
        UnwindFailed = true;
      }
      S.Registered = false;
    }
#endif
    Sections = FixtureRows;
    Count = 0;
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
        ++CleanupFailures;
        ImportFailed = true;
      }
    ImportCount = 0;
    if (ImportFailed)
      Imports.retain();
    else
      Imports.release();
    Metadata.release();
  }

  void convertRanges() {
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

  feme::warp::RuntimeComputeShaderDesc
  describeStage(const Message &M,
                feme::cpu::ExecutableStage::StorageOwner Storage) {
    convertRanges();
    feme::warp::RuntimeComputeShaderDesc Desc(std::move(Storage));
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
    Desc.EntryFn =
        reinterpret_cast<void *>(static_cast<std::uintptr_t>(M.Entry));
    Desc.WaveSize = M.Info.WaveSize;
    Desc.GroupSize = {M.Info.GroupSize[0], M.Info.GroupSize[1],
                      M.Info.GroupSize[2]};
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

  bool importStage(const Message &M) {
    if (Stage || !valid(M) || !matchesFixtureReflection(M))
      return false;
    auto Desc = describeStage(
        M, feme::cpu::ExecutableStage::StorageOwner(this, [](void *Context) {
          static_cast<ExecutableArtifact *>(Context)->release();
        }));
    Stage.emplace(std::move(Desc.Storage), Desc.EntryFn,
                  feme::ShaderStage::Compute, Desc.Resources, Desc.WaveSize,
                  Desc.GroupSize, Desc.Shared, Desc.SideEffectFlags,
                  Desc.Signature, Desc.SupportsExecutionGuard,
                  Desc.SupportsRuntimeBindings);
    return true;
  }

  bool retireStage(const Message &M) {
    if (!Stage)
      return false;
    Stage.reset();
    bool Good = !Base && !ImportCount && !Metadata.Data &&
                Reflection.Metadata.empty() && Ranges.empty() &&
                !MetadataReceived && !MetadataExtent &&
                std::all_of(Sections.begin(), Sections.end(),
                            [](const auto &S) { return !S.Registered; });
    MEMORY_BASIC_INFORMATION Memory{};
    Good &= VirtualQuery(
                reinterpret_cast<void *>(static_cast<std::uintptr_t>(M.Entry)),
                &Memory, sizeof(Memory)) == sizeof(Memory) &&
            Memory.State == MEM_FREE;
#ifdef _WIN64
    DWORD64 ImageBase = 0;
    Good &= !RtlLookupFunctionEntry(M.Entry, &ImageBase, nullptr);
#endif
    std::printf("Runtime stage retirement code=0 imports=%zu unwind=0: %s\n",
                ImportCount, Good ? "PASS" : "FAIL");
    return Good;
  }

  HRESULT allocateArena(SIZE_T Bytes) {
    if (Base) {
      std::fputs("Executable arena already initialized\n", stderr);
      return E_UNEXPECTED;
    }
    auto Result = CodeBacking.reserve(&Memory, Bytes);
    if (FAILED(Result))
      return Result;
    Base = CodeBacking.Data;
    Capacity = CodeBacking.Bytes;
    CodeCapacity = Capacity - SharedCapacity;
    return S_OK;
  }

  bool initialize() { return SUCCEEDED(allocateArena(ArtifactLimit)); }

  static HRESULT planCapacity(const ArenaPlan &Plan, SIZE_T &Bytes,
                              SIZE_T &RowBytes) {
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
    for (auto Extra : {Padding, UINT64(SharedCapacity), UINT64(RowBytes)}) {
      if (Extra > Maximum - Packed)
        return E_OUTOFMEMORY;
      Packed += Extra;
    }
    if (Packed > Maximum - System.dwAllocationGranularity + 1)
      return E_OUTOFMEMORY;
    Bytes = allocationBytes(SIZE_T(Packed));
    return S_OK;
  }

  HRESULT transfer(Message &M) {
    auto &P = M.Transfer;
    ++Transfers;
    if (P.Operation == Request::MetadataReserve) {
      const auto Header = M.Reflection;
      const auto Packet = P;
      ReflectionLayout Layout;
      auto Result = reflectionLayout(Header, Layout);
      if (FAILED(Result))
        return Result;
      if (Metadata.Data || Stage || Packet.Section || Packet.Offset ||
          Packet.Address || Packet.Alignment || !Packet.Size ||
          Packet.Size != Layout.Bytes)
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
      Result = Metadata.reserve(&Memory, Converted + SIZE_T(Header.RangeCount) *
                                                         sizeof(NativeRange));
      if (FAILED(Result))
        return Result;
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
      // Start typed row lifetimes before receiving their byte representations.
      std::uninitialized_value_construct_n(Reflection.Ranges.data(),
                                           Reflection.Ranges.size());
      std::uninitialized_value_construct_n(Reflection.Requirements.data(),
                                           Reflection.Requirements.size());
      std::uninitialized_value_construct_n(Reflection.StaticHeapIndices.data(),
                                           Reflection.StaticHeapIndices.size());
      std::uninitialized_value_construct_n(Ranges.data(), Ranges.size());
      MetadataExtent = Layout.Bytes;
      return S_OK;
    }
    if (P.Operation == Request::MetadataCopy) {
      const auto Packet = P;
      if (!Metadata.Data || Stage || Packet.Section || Packet.Address ||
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
            Sections.size() * 4 + Capacity / PacketSize + MaxBindings)
      return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    if (P.Operation == Request::Reserve) {
      if (Base || Count || P.Size != sizeof(ArenaPlan) || P.Section ||
          P.Offset || P.Address || P.Alignment)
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
      CodeCapacity = Capacity - SharedCapacity - RowBytes;
      auto *Rows = reinterpret_cast<Section *>(
          static_cast<unsigned char *>(Base) + CodeCapacity + SharedCapacity);
      for (SIZE_T I = 0; I < Plan.SectionCount; ++I)
        new (Rows + I) Section;
      Sections = {Rows, SIZE_T(Plan.SectionCount)};
      std::printf("Artifact declared arena packed=%llu/%llu/%llu "
                  "alignment=%llu/%llu/%llu "
                  "sections=%llu metadata=%zu "
                  "capacity=%zu precharged=1: PASS\n",
                  Plan.Bytes[0], Plan.Bytes[1], Plan.Bytes[2],
                  Plan.Alignment[0], Plan.Alignment[1], Plan.Alignment[2],
                  Plan.SectionCount, RowBytes, Capacity);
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
      ModuleArray Modules;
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
      const auto *Lookup = M.Mode == Control::MissingSymbol
                               ? "feme_deliberately_missing_executor_symbol"
                               : Name;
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
          ++CleanupFailures;
          Imports.Data[ImportCount++] = Module;
          if (!Failure)
            Failure = LastError ? LastError : ERROR_GEN_FAILURE;
        }
        if (Failure) {
          if (Target && !FreeLibrary(Target)) {
            error("Release failed executor target");
            ++CleanupFailures;
            Imports.Data[ImportCount++] = Target;
          }
          return HRESULT_FROM_WIN32(Failure);
        }
        if (Address) {
          Result = Modules.release();
          if (FAILED(Result)) {
            if (!FreeLibrary(Target)) {
              error("Release executor target after failed inventory cleanup");
              ++CleanupFailures;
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
      SIZE_T Alignment =
          std::max(SIZE_T(P.Alignment), SIZE_T(System.dwPageSize));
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
      if (!VirtualProtect(Address, S.Size, Protection, &Previous) ||
          (S.Kind == Request::Code &&
           !FlushInstructionCache(GetCurrentProcess(), Address, S.Size)))
        return HRESULT_FROM_WIN32(GetLastError());
#ifdef _WIN64
      if (S.Kind == Request::Unwind) {
        if (!S.LogicalSize || S.LogicalSize % sizeof(RUNTIME_FUNCTION) ||
            !RtlAddFunctionTable(
                reinterpret_cast<PRUNTIME_FUNCTION>(Address),
                DWORD(S.LogicalSize / sizeof(RUNTIME_FUNCTION)), ImageBase))
          return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        S.Registered = true;
      }
#endif
      S.Finalized = true;
    }
    return S_OK;
  }

  bool guardsIntact() const {
    for (unsigned I = 0; I < Count; ++I) {
      const auto &S = Sections[I];
      if (std::memcmp(static_cast<unsigned char *>(Base) + S.Offset + S.Size,
                      Guard.data(), Guard.size()))
        return false;
    }
    return true;
  }

  bool containsCode(std::uint64_t Address) const {
    for (unsigned I = 0; I < Count; ++I) {
      const auto &S = Sections[I];
      auto Start = reinterpret_cast<std::uintptr_t>(Base) + S.Offset;
      if (S.Kind == Request::Code && Address >= Start &&
          Address - Start < S.LogicalSize)
        return true;
    }
    return false;
  }

  bool valid(const Message &M) const {
    bool Finalized = Count != 0;
    for (unsigned I = 0; I < Count; ++I)
      Finalized &= Sections[I].Finalized;
    if (!containsCode(M.Entry) || !Finalized || M.Entry > UINTPTR_MAX ||
        !(M.ExecutionFlags & 1) || (M.ExecutionFlags & ~3u) ||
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

#ifdef _WIN64
  bool unwindsThroughCode() const {
    CONTEXT Context{};
    RtlCaptureContext(&Context);
    bool Generated = false;
    for (unsigned I = 0; I < 32; ++I) {
#ifdef _M_ARM64
      auto PC = Context.Pc;
#else
      auto PC = Context.Rip;
#endif
      Generated |= containsCode(PC);
      MEMORY_BASIC_INFORMATION Memory{};
      if (Generated &&
          VirtualQuery(reinterpret_cast<void *>(PC), &Memory, sizeof(Memory)) ==
              sizeof(Memory) &&
          Memory.AllocationBase == GetModuleHandleW(nullptr))
        return true;
      DWORD64 ImageBase = 0;
      auto *Function = RtlLookupFunctionEntry(PC, &ImageBase, nullptr);
      if (!Function)
        return false;
      void *HandlerData = nullptr;
      DWORD64 Frame = 0;
      RtlVirtualUnwind(UNW_FLAG_NHANDLER, ImageBase, PC, Function, &Context,
                       &HandlerData, &Frame, nullptr);
    }
    return false;
  }
#endif

  bool validMixedReflection(const RetainedReflection &R) const {
    if (R.RangeCount != 5 || R.RequirementCount != 5 || R.RootConstantSize ||
        R.HeapSize[0] != 2 || R.HeapSize[1] != 3 || R.HeapSize[2] != 1 ||
        R.SharedSize)
      return false;
    // Namespace class, space, register, count, physical heap.
    constexpr std::array<std::array<std::uint32_t, 5>, 5> Declarations{{
        {0, 7, 3, 2, 1},
        {1, 9, 2, 1, 1},
        {3, 8, 5, 1, 2},
        {1, 0, 0, 1, 0},
        {2, 6, 4, 1, 0},
    }};
    for (const auto &Expected : Declarations) {
      auto Matches = [&](const RemoteRequirement &Q) {
        return std::array<std::uint32_t, 5>{Q.Class, Q.Space, Q.Register,
                                            Q.Count, Q.HeapClass} == Expected;
      };
      auto Begin = R.Requirements.begin();
      auto End = Begin + R.RequirementCount;
      if (std::count_if(Begin, End, Matches) != 1)
        return false;
      const auto &Q = *std::find_if(Begin, End, Matches);
      if (std::count_if(R.Ranges.begin(), R.Ranges.begin() + R.RangeCount,
                        [&](const RemoteRange &Range) {
                          return Q.HeapClass == Range.Class &&
                                 Q.Space == Range.Space &&
                                 Q.Register == Range.Register &&
                                 Q.Count == Range.Count &&
                                 Range.Namespace ==
                                     (Q.Class == 3 ? 0 : Q.Class + 1);
                        }) != 1)
        return false;
      bool Buffer = Q.HeapClass == 0, Image = Q.HeapClass == 1;
      bool Sampler = Q.HeapClass == 2, Raw = Buffer && Q.Class == 1;
      if (Q.RequiredRootFlags || Q.BufferKind != (Buffer ? 0u : UINT32_MAX) ||
          Q.ImageKind != (Image ? 2u : 0u) ||
          Q.ComponentType != unsigned(Image) ||
          Q.IsRawBuffer != unsigned(Raw) ||
          Q.RootBufferAlignment != (Raw      ? 4u
                                    : Buffer ? 256u
                                             : 0u) ||
          Q.SamplerMode != (Sampler ? 0u : UINT32_MAX))
        return false;
    }
    for (unsigned I = 0; I < R.RangeCount; ++I) {
      const auto &Range = R.Ranges[I];
      if (Range.Class > 2 || !Range.Count ||
          Range.HeapBase >= R.HeapSize[Range.Class] ||
          Range.Count > R.HeapSize[Range.Class] - Range.HeapBase)
        return false;
      auto Matches = [&](const RemoteRequirement &Q) {
        return Q.HeapClass == Range.Class && Q.Space == Range.Space &&
               Q.Register == Range.Register && Q.Count == Range.Count &&
               Range.Namespace == (Q.Class == 3 ? 0 : Q.Class + 1);
      };
      if (std::count_if(R.Requirements.begin(),
                        R.Requirements.begin() + R.RequirementCount,
                        Matches) != 1)
        return false;
      for (unsigned J = 0; J < I; ++J) {
        const auto &Other = R.Ranges[J];
        if (Range.Class == Other.Class &&
            Range.HeapBase < Other.HeapBase + Other.Count &&
            Other.HeapBase < Range.HeapBase + Range.Count)
          return false;
      }
    }
    return true;
  }

  bool validWideReflection() const {
    const auto &R = Reflection;
    if (R.RangeCount != 66 || R.RequirementCount != 66 || R.HeapSize[0] != 66 ||
        R.HeapSize[1] || R.HeapSize[2] || R.RootConstantSize || R.SharedSize)
      return false;
    unsigned Inputs = 0, Outputs = 0;
    for (unsigned I = 0; I < R.RangeCount; ++I) {
      const auto &Range = R.Ranges[I];
      bool Output = Range.Namespace == 2;
      if (Range.Class || Range.Register || Range.Count != 1 ||
          Range.HeapBase >= R.HeapSize[0] ||
          (Output ? Range.Space != 0
                  : (Range.Namespace != 1 || Range.Space >= 65)))
        return false;
      Inputs += !Output;
      Outputs += Output;
      for (unsigned J = 0; J < I; ++J)
        if (Range.HeapBase == R.Ranges[J].HeapBase ||
            (Range.Space == R.Ranges[J].Space &&
             Range.Namespace == R.Ranges[J].Namespace))
          return false;
      if (std::count_if(R.Requirements.begin(), R.Requirements.end(),
                        [&](const RemoteRequirement &Q) {
                          return Q.Class == unsigned(Output) &&
                                 Q.Space == Range.Space && !Q.Register &&
                                 Q.Count == 1 && !Q.HeapClass &&
                                 !Q.BufferKind && Q.IsRawBuffer == 1 &&
                                 Q.RootBufferAlignment == 4 &&
                                 !Q.RequiredRootFlags && !Q.ComponentType &&
                                 !Q.ImageKind && Q.SamplerMode == UINT32_MAX;
                        }) != 1)
        return false;
    }
    return Inputs == 65 && Outputs == 1;
  }

  bool validReflection() const {
    return Metadata.Data && MetadataReceived == MetadataExtent &&
           validComputeReflection(Reflection);
  }

  bool matchesFixtureReflection(const Message &M) const {
    if (!validReflection())
      return false;
    const auto &R = Reflection;
    if (M.Bindings == 4)
      return R.UsesNativeImageOrSamplerHeap == 1;
    if (R.UsesNativeImageOrSamplerHeap)
      return false;
    if (M.Bindings == 5)
      return true;
    if (M.Bindings == 2)
      return validMixedReflection(R);
    if (M.Bindings == 3)
      return validWideReflection();
    if (R.RootConstantSize || R.HeapSize[1] || R.HeapSize[2])
      return false;
    if (!M.Bindings)
      return !R.RangeCount && !R.RequirementCount && !R.HeapSize[0] &&
             !R.SharedSize;
    if (R.RangeCount != 1 || R.RequirementCount != 1 || !R.HeapSize[0] ||
        R.HeapSize[0] > MaxBindings || !R.SharedSize ||
        R.SharedSize > SharedCapacity - Guard.size() || !R.SharedAlignment ||
        (R.SharedAlignment & (R.SharedAlignment - 1)) ||
        R.SharedAlignment > SharedCapacity ||
        (reinterpret_cast<std::uintptr_t>(Base) + CodeCapacity) %
            R.SharedAlignment)
      return false;
    const auto &Range = R.Ranges[0];
    const auto &Requirement = R.Requirements[0];
    return !Range.Space && !Range.Register && Range.Count == 1 &&
           !Range.Class && Range.Namespace == 2 &&
           Range.HeapBase < R.HeapSize[0] && !Requirement.Space &&
           !Requirement.Register && Requirement.Count == 1 &&
           Requirement.Class == 1 && !Requirement.HeapClass &&
           !Requirement.BufferKind && Requirement.IsRawBuffer == 1 &&
           Requirement.RootBufferAlignment == 4 &&
           !Requirement.RequiredRootFlags && !Requirement.ComponentType &&
           !Requirement.ImageKind && Requirement.SamplerMode == UINT32_MAX;
  }

  struct Invocation {
    unsigned Polls = 0, Failures = 0, Accesses = 0;
    std::int32_t Result = S_OK, Recorded = S_OK, AccessResult = S_OK;
    const ExecutableArtifact *Code = nullptr;
    bool Unwound = false, AccessGeometry = true;
  };

  static void recordFailure(void *Context, std::int32_t Result) {
    auto &S = *static_cast<Invocation *>(Context);
    ++S.Failures;
    if (S.Recorded == S_OK)
      S.Recorded = S.Result = Result;
  }

  static feme::cpu::FemeExecutionGuard executionGuard(Invocation &State) {
    return {[](void *Context) -> std::int32_t {
              auto &S = *static_cast<Invocation *>(Context);
              ++S.Polls;
#ifdef _WIN64
              S.Unwound |= S.Code->unwindsThroughCode();
#endif
              return S.Result;
            },
            recordFailure, &State};
  }

  static FeMeWarpDispatchDesc
  runtimeDispatch(Invocation &State, feme::cpu::FemeResourceAccessGuard &Access,
                  std::array<std::uint32_t, 3> Groups) {
    FeMeWarpDispatchDesc Dispatch;
    std::copy(Groups.begin(), Groups.end(), Dispatch.GroupCount);
    Dispatch.ExecutionFlags = FeMeWarpDispatchCooperativeExecution;
    Dispatch.ValidateExecutionState = executionGuard(State).Validate;
    Dispatch.ExecutionStateContext = &State;
    Dispatch.ValidateBufferAccess = [](void *Context, std::uint32_t,
                                       std::uint64_t Offset, std::uint64_t Size,
                                       std::uint32_t Flags) {
      auto &Access =
          *static_cast<feme::cpu::FemeResourceAccessGuard *>(Context);
      return Access.Validate(Access.Context, Offset, Size, Flags);
    };
    Dispatch.ValidateImageAccess = Dispatch.ValidateBufferAccess;
    Dispatch.BufferAccessContext = Dispatch.ImageAccessContext = &Access;
    return Dispatch;
  }

  static bool runtimeResult(Invocation &State, std::int32_t Result) {
    auto Expected = State.Result ? State.Result : State.AccessResult;
    // The production API returns failures instead of calling our direct guard.
    State.Recorded = Result;
    State.Failures += Result != S_OK;
    return Result == Expected;
  }

  bool invokeBindings(const Message &M, void *Pipeline = nullptr,
                      void *Workspace = nullptr) {
    constexpr unsigned Words = 180;
    constexpr std::uint32_t Canary = 0xfeedc0de;
    using Buffer = std::array<std::uint32_t, Words + 2>;
    auto Fill = [=](Buffer &B, std::uint32_t Seed) {
      B.fill(Canary);
      for (unsigned I = 0; I < Words; ++I)
        B[I + 1] = Seed + 17 * I;
    };
    auto Index = [](unsigned X, unsigned Y, unsigned Local) {
      return X * 5 + Local % 5 +
             15 * (Y * 3 + (Local / 5) % 3 + 6 * (Local / 15));
    };
    auto Verify = [&](const Buffer &B, std::uint32_t Seed) {
      if (B.front() != Canary || B.back() != Canary)
        return false;
      for (unsigned Y = 0; Y < 2; ++Y)
        for (unsigned X = 0; X < 3; ++X)
          for (unsigned Local = 0; Local < 30; ++Local) {
            auto I = Index(X, Y, Local);
            auto Expected = Seed + 17 * I + Index(X, Y, (Local + 1) % 30) + 23;
            if (M.Externals) {
              constexpr unsigned Sine[4]{16, 32, 16, 0};
              Expected += Sine[(Seed + 17 * I) % 4];
            }
            if (B[I + 1] != Expected) {
              std::fprintf(stderr,
                           "Transported binding mismatch index=%u "
                           "actual=%u expected=%u\n",
                           I, B[I + 1], Expected);
              return false;
            }
          }
      return true;
    };
    Buffer First{}, Second{};
    Fill(First, 1000);
    Fill(Second, 2000);
    Invocation State;
    State.Code = this;
    auto ExecutionGuard = executionGuard(State);
    feme::cpu::FemeResourceAccessGuard AccessGuard{
        [](void *Context, std::uint64_t Offset, std::uint64_t Size,
           std::uint32_t Flags) -> std::int32_t {
          auto &S = *static_cast<Invocation *>(Context);
          ++S.Accesses;
          if (!Size || Size > 16 || Size % 4 || Offset % 4 || Flags ||
              Offset > Words * 4 || Size > Words * 4 - Offset) {
            S.AccessGeometry = false;
            return E_UNEXPECTED;
          }
          return S.AccessResult;
        },
        recordFailure, &State};
    std::array<feme::cpu::FemeDescriptor, MaxBindings> Heap{};
    feme::cpu::FemeDescriptor Descriptor{};
    Descriptor.Data = First.data() + 1;
    Descriptor.SizeInBytes = Words * 4;
    Descriptor.Kind = std::uint32_t(feme::cpu::ResourceKind::Raw);
    Descriptor.Flags = feme::cpu::FEME_DESCRIPTOR_UAV;
    Descriptor.AccessGuard = &AccessGuard;
    auto *Shared = static_cast<unsigned char *>(Base) + CodeCapacity;
    const auto &Range = Ranges[0];
    feme::cpu::BoundResourceBinding Binding{
        Range.Space, Range.BaseRegister, {&Descriptor, 1}, Range.Namespace};
    feme::cpu::DispatchResources Resources;
    Resources.BoundResources = {&Binding, 1};
    Resources.ExecutionGuard = &ExecutionGuard;
    feme::cpu::DispatchStorage Storage;
    Storage.ResourceHeap = Heap;
    std::optional<feme::cpu::PreparedDispatch> Prepared;
    auto Prepare = [&] {
      if (Pipeline)
        return true;
      auto Next = feme::cpu::PreparedDispatch::createBorrowedChecked(
          Stage->getResourceInfo(), Resources, {3, 2, 1}, Storage);
      if (!Next) {
        llvm::logAllUnhandledErrors(Next.takeError(), llvm::errs(),
                                    "Prepare transported bindings: ");
        return false;
      }
      Prepared.emplace(std::move(*Next));
      return true;
    };
    if (!Prepare())
      return false;
    std::array<std::uint32_t, 3> GroupID{};
    auto Invoke = [&] {
      if (Pipeline) {
        FeMeWarpBufferBinding Buffer;
        Buffer.Data = Descriptor.Data;
        Buffer.SizeInBytes = Descriptor.SizeInBytes;
        Buffer.Space = Range.Space;
        Buffer.Register = Range.BaseRegister;
        auto Dispatch = runtimeDispatch(State, AccessGuard, {3, 2, 1});
        Dispatch.BufferCount = 1;
        Dispatch.Buffers = &Buffer;
        ++Invocations;
        return runtimeResult(State, FeMeWarpDispatchComputeWithWorkspace(
                                        Pipeline, Workspace, &Dispatch));
      }
      std::memset(Shared, 0, SIZE_T(Reflection.SharedSize));
      std::memcpy(Shared + Reflection.SharedSize, Guard.data(), Guard.size());
      if (auto E = Stage->invokeGroup(
              *Prepared, GroupID, {Shared, SIZE_T(Reflection.SharedSize)})) {
        llvm::logAllUnhandledErrors(std::move(E), llvm::errs(),
                                    "Invoke transported bindings: ");
        return false;
      }
      ++Invocations;
      return !std::memcmp(Shared + Reflection.SharedSize, Guard.data(),
                          Guard.size());
    };
    auto Dispatch = [&] {
      if (Pipeline)
        return Invoke();
      bool Good = true;
      for (unsigned Y = 0; Y < 2; ++Y)
        for (unsigned X = 0; X < 3; ++X) {
          GroupID[0] = X;
          GroupID[1] = Y;
          Good &= Invoke();
        }
      return Good;
    };
    bool Good = Dispatch() && Verify(First, 1000) && State.Accesses &&
                State.Polls && !State.Failures;
    auto FirstResult = First;
    Descriptor.Data = Second.data() + 1;
    if (!Prepare())
      return false;
    Good &= Dispatch() && Verify(Second, 2000) && First == FirstResult &&
            !State.Failures;
    auto SecondResult = Second;
    State.AccessResult = E_ACCESSDENIED;
    auto Accesses = State.Accesses;
    Good &= Invoke() && State.Accesses > Accesses && State.Failures &&
            State.Recorded == E_ACCESSDENIED && Second == SecondResult &&
            First == FirstResult;
    State.Result = E_ABORT;
    State.Recorded = S_OK;
    State.AccessResult = S_OK;
    Accesses = State.Accesses;
    Good &= Invoke() && State.Accesses == Accesses &&
            State.Recorded == E_ABORT && Second == SecondResult;
    State.Result = State.Recorded = S_OK;
    Fill(Second, 3000);
    Good &= Dispatch() && Verify(Second, 3000) && First == FirstResult &&
            State.Recorded == S_OK && State.AccessGeometry;
#ifdef _WIN64
    Good &= State.Unwound;
#endif
    std::printf("Transported bound execution words=%u ranges=%u "
                "requirements=%u accesses=%u unwind=%u recovery=%u: %s\n",
                Words, Reflection.RangeCount, Reflection.RequirementCount,
                State.Accesses, unsigned(State.Unwound),
                unsigned(State.Recorded == S_OK), Good ? "PASS" : "FAIL");
    return Good;
  }

  bool invokeWide(void *Pipeline = nullptr, void *Workspace = nullptr) {
    using namespace feme::cpu;
    constexpr std::uint32_t Canary = 0xfeedc0de;
    struct Buffer {
      FemeDescriptor Descriptor;
      std::array<std::uint32_t, 3> First{}, Second{};
    };
    UINT64 Limit = 0, Before = 0, After = 0;
    if (FAILED(feme::probe::getWarpMemoryBudget(Limit, Before)))
      return false;
    auto Bytes = allocationBytes(Ranges.size() * sizeof(Buffer)) +
                 allocationBytes(Ranges.size() *
                                 (Pipeline ? sizeof(FeMeWarpBufferBinding)
                                           : sizeof(BoundResourceBinding))) +
                 (Pipeline ? 0
                           : allocationBytes(Reflection.HeapSize[0] *
                                             sizeof(FemeDescriptor)));
    bool Good = [&] {
      AdmittedArray<Buffer> Buffers;
      AdmittedArray<BoundResourceBinding> Bindings;
      AdmittedArray<FemeDescriptor> Heap;
      AdmittedArray<FeMeWarpBufferBinding> NativeBindings;
      if (FAILED(Buffers.reserve(Ranges.size())) ||
          (Pipeline ? FAILED(NativeBindings.reserve(Ranges.size()))
                    : FAILED(Bindings.reserve(Ranges.size())) ||
                          FAILED(Heap.reserve(Reflection.HeapSize[0]))))
        return false;
      bool Passed = feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
                    After == Before + Bytes;
      Invocation State;
      State.Code = this;
      auto Execution = executionGuard(State);
      FemeResourceAccessGuard Access{
          [](void *Context, std::uint64_t Offset, std::uint64_t Size,
             std::uint32_t Flags) -> std::int32_t {
            auto &S = *static_cast<Invocation *>(Context);
            ++S.Accesses;
            if (Offset || Size != 4 || Flags) {
              S.AccessGeometry = false;
              return E_UNEXPECTED;
            }
            return S.AccessResult;
          },
          recordFailure, &State};
      auto Fill = [&](bool Second, unsigned Seed) {
        for (unsigned I = 0; I < Ranges.size(); ++I) {
          auto &B = Buffers.Data[I];
          auto &Data = Second ? B.Second : B.First;
          Data = {Canary,
                  Ranges[I].Namespace == BoundResourceNamespace::UAV
                      ? Canary
                      : Seed + Ranges[I].Space,
                  Canary};
          B.Descriptor.Data = Data.data() + 1;
          B.Descriptor.SizeInBytes = 4;
          B.Descriptor.Kind = unsigned(ResourceKind::Raw);
          B.Descriptor.Flags =
              Ranges[I].Namespace == BoundResourceNamespace::UAV
                  ? FEME_DESCRIPTOR_UAV
                  : 0;
          B.Descriptor.AccessGuard = &Access;
          if (Pipeline) {
            auto &Native = NativeBindings.Data[I];
            Native.Data = B.Descriptor.Data;
            Native.SizeInBytes = 4;
            Native.Space = Ranges[I].Space;
            Native.Register = Ranges[I].BaseRegister;
            Native.Namespace = unsigned(Ranges[I].Namespace);
          } else
            Bindings.Data[I] = {Ranges[I].Space,
                                Ranges[I].BaseRegister,
                                {&B.Descriptor, 1},
                                Ranges[I].Namespace};
        }
      };
      auto Verify = [&](bool Second, unsigned Seed, bool Written) {
        std::uint32_t Sum = 0;
        for (unsigned I = 0; I < 65; ++I)
          Sum += (Seed + I) * (I + 1);
        for (unsigned I = 0; I < Ranges.size(); ++I) {
          const auto &B = Buffers.Data[I];
          const auto &Data = Second ? B.Second : B.First;
          auto Expected = Ranges[I].Namespace == BoundResourceNamespace::UAV
                              ? (Written ? Sum : Canary)
                              : Seed + Ranges[I].Space;
          if (Data[0] != Canary || Data[1] != Expected || Data[2] != Canary)
            return false;
        }
        return true;
      };
      DispatchResources Resources;
      if (!Pipeline)
        Resources.BoundResources = {Bindings.Data, Ranges.size()};
      Resources.ExecutionGuard = &Execution;
      DispatchStorage Storage;
      if (!Pipeline)
        Storage.ResourceHeap = {Heap.Data, Reflection.HeapSize[0]};
      auto Invoke = [&] {
        if (Pipeline) {
          auto Dispatch = runtimeDispatch(State, Access, {1, 1, 1});
          Dispatch.BufferCount = Reflection.RangeCount;
          Dispatch.Buffers = NativeBindings.Data;
          ++Invocations;
          return runtimeResult(State, FeMeWarpDispatchComputeWithWorkspace(
                                          Pipeline, Workspace, &Dispatch));
        }
        auto Prepared = PreparedDispatch::createBorrowedChecked(
            Stage->getResourceInfo(), Resources, {1, 1, 1}, Storage);
        if (!Prepared) {
          llvm::logAllUnhandledErrors(Prepared.takeError(), llvm::errs(),
                                      "Prepare transported wide bindings: ");
          return false;
        }
        if (auto E = Stage->invokeGroup(*Prepared, {0, 0, 0}, {})) {
          llvm::logAllUnhandledErrors(std::move(E), llvm::errs(),
                                      "Invoke transported wide bindings: ");
          return false;
        }
        ++Invocations;
        return true;
      };
      Fill(false, 1000);
      Passed &= Invoke() && Verify(false, 1000, true);
      Fill(true, 2000);
      Passed &=
          Invoke() && Verify(true, 2000, true) && Verify(false, 1000, true);
      Fill(true, 2000);
      State.AccessResult = E_ACCESSDENIED;
      auto Accesses = State.Accesses;
      Passed &= Invoke() && State.Accesses > Accesses &&
                State.Recorded == E_ACCESSDENIED && Verify(true, 2000, false) &&
                Verify(false, 1000, true);
      State.Result = E_ABORT;
      State.Recorded = State.AccessResult = S_OK;
      Accesses = State.Accesses;
      Passed &= Invoke() && State.Accesses == Accesses &&
                State.Recorded == E_ABORT && Verify(true, 2000, false);
      State.Result = State.Recorded = S_OK;
      Fill(true, 3000);
      Passed &= Invoke() && Verify(true, 3000, true) &&
                Verify(false, 1000, true) && State.AccessGeometry &&
                State.Polls && State.Accesses && State.Recorded == S_OK;
#ifdef _WIN64
      Passed &= State.Unwound;
#endif
      std::printf("Transported wide execution ranges=%u requirements=%u "
                  "heap=%u inputs=65 rebinding=1 denied=1 cancelled=1 "
                  "unwind=%u recovery=1: %s\n",
                  Reflection.RangeCount, Reflection.RequirementCount,
                  Reflection.HeapSize[0], unsigned(State.Unwound),
                  Passed ? "PASS" : "FAIL");
      return Passed;
    }();
    bool Restored = feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
                    After == Before;
    std::printf("Transported wide storage rows=%zu bytes=%zu restored=%u: %s\n",
                Ranges.size(), Bytes, unsigned(Restored),
                Good && Restored ? "PASS" : "FAIL");
    return Good && Restored;
  }

  bool invokeMixed(void *Pipeline = nullptr, void *Workspace = nullptr) {
    using namespace feme::cpu;
    constexpr float Canary = -999;
    using ImageStorage = std::array<float, 18>;
    ImageStorage First{}, Second{}, Output{}, Retired{};
    auto Fill = [&](ImageStorage &Image, unsigned Seed) {
      Image.fill(Canary);
      for (unsigned I = 0; I < 16; ++I)
        Image[I + 1] = float(Seed + I);
    };
    Fill(First, 8);
    Fill(Second, 80);
    auto OriginalFirst = First, OriginalSecond = Second;
    Output.fill(Canary);
    Retired.fill(Canary);
    constexpr std::uint32_t WordGuard = 0xfeedc0de;
    std::array<std::uint32_t, 4> Words{WordGuard, 0, 0, WordGuard};
    std::array<std::uint32_t, 4> Bias{123, 124, 125, 126};
    std::array<std::uint32_t, 4> ReplacementBias{456, 457, 458, 459};
    std::uint32_t ExpectedBias = 123;
    Invocation State;
    State.Code = this;
    auto Execution = executionGuard(State);
    FemeResourceAccessGuard Access{
        [](void *Context, std::uint64_t Offset, std::uint64_t Size,
           std::uint32_t Flags) -> std::int32_t {
          auto &S = *static_cast<Invocation *>(Context);
          ++S.Accesses;
          if (!Size || Size > 16 || Size % 4 || Offset % 4 || Flags ||
              Offset > 64 || Size > 64 - Offset) {
            S.AccessGeometry = false;
            return E_UNEXPECTED;
          }
          return S.AccessResult;
        },
        recordFailure, &State};
    FemeImageSubresourceLayout Layout{0, 32, 64, 0};
    auto Image = [&](ImageStorage &Data, std::uint32_t Flags) {
      FemeImageDescriptor D{};
      D.Data = Data.data() + 1;
      D.SizeInBytes = 64;
      D.Dimension = unsigned(ImageDimension::Texture2D);
      D.Format = unsigned(ResourceFormat::R32G32B32A32_FLOAT);
      D.Width = D.Height = 2;
      D.Depth = D.MipLevels = D.ArrayLayers = D.PlaneCount = D.SampleCount = 1;
      D.Flags = Flags;
      D.MipLayouts = &Layout;
      D.MipLayoutCount = 1;
      D.AccessGuard = &Access;
      return D;
    };
    std::array<FemeImageDescriptor, 2> Inputs{
        Image(First, FEME_IMAGE_SAMPLED), Image(Second, FEME_IMAGE_SAMPLED)};
    auto Target = Image(Output, FEME_IMAGE_STORAGE);
    FemeSamplerDescriptor Sampler{};
    Sampler.AddressU = Sampler.AddressV = Sampler.AddressW =
        unsigned(SamplerAddressMode::ClampToEdge);
    FemeDescriptor Raw{}, CBV{};
    Raw.Data = Words.data() + 1;
    Raw.SizeInBytes = 8;
    Raw.Kind = unsigned(ResourceKind::Raw);
    Raw.Flags = FEME_DESCRIPTOR_UAV;
    Raw.AccessGuard = &Access;
    CBV.Data = Bias.data();
    CBV.SizeInBytes = sizeof(Bias);
    // Non-promoted CBVs use the runtime raw-load ABI.
    CBV.Kind = unsigned(ResourceKind::Raw);
    CBV.AccessGuard = &Access;
    std::array<BoundResourceBinding, 2> Buffers{{
        {0, 0, {&Raw, 1}, BoundResourceNamespace::UAV},
        {6, 4, {&CBV, 1}, BoundResourceNamespace::CBV},
    }};
    std::array<BoundImageBinding, 2> Images{{
        {7, 3, Inputs, BoundResourceNamespace::SRV},
        {9, 2, {&Target, 1}, BoundResourceNamespace::UAV},
    }};
    BoundSamplerBinding Sampling{8, 5, {&Sampler, 1}};
    DispatchResources Resources;
    Resources.BoundResources = Buffers;
    Resources.BoundImages = Images;
    Resources.BoundSamplers = {&Sampling, 1};
    Resources.ExecutionGuard = &Execution;
    std::array<FemeDescriptor, MaxBindings> BufferHeap{};
    std::array<FemeImageDescriptor, MaxBindings> ImageHeap{};
    std::array<FemeSamplerDescriptor, MaxBindings> SamplerHeap{};
    DispatchStorage Storage{BufferHeap, ImageHeap, SamplerHeap, {}};
    auto Invoke = [&]() {
      if (Pipeline) {
        std::array<FeMeWarpBufferBinding, 2> NativeBuffers;
        NativeBuffers[0].Data = Raw.Data;
        NativeBuffers[0].SizeInBytes = Raw.SizeInBytes;
        NativeBuffers[1].Data = CBV.Data;
        NativeBuffers[1].SizeInBytes = CBV.SizeInBytes;
        NativeBuffers[1].Space = 6;
        NativeBuffers[1].Register = 4;
        NativeBuffers[1].Namespace = 3;
        FeMeWarpImageMipLayout Mip{0, 32, 64};
        auto ConvertImage = [&](const FemeImageDescriptor &Image,
                                std::uint32_t Space, std::uint32_t Register,
                                std::uint32_t Namespace) {
          FeMeWarpImageBinding Result;
          Result.Space = Space;
          Result.Register = Register;
          Result.Namespace = Namespace;
          Result.Format = 2; // DXGI_FORMAT_R32G32B32A32_FLOAT.
          if (Image.Data) {
            Result.Data = Image.Data;
            Result.SizeInBytes = Image.SizeInBytes;
            Result.Width = Result.Height = 2;
            Result.Depth = Result.MipLevels = Result.MipLayoutCount = 1;
            Result.MipLayouts = &Mip;
          }
          return Result;
        };
        std::array<FeMeWarpImageBinding, 3> NativeImages{
            ConvertImage(Inputs[0], 7, 3, 1), ConvertImage(Inputs[1], 7, 4, 1),
            ConvertImage(Target, 9, 2, 2)};
        FeMeWarpSamplerBinding NativeSampler;
        NativeSampler.Space = 8;
        NativeSampler.Register = 5;
        NativeSampler.AddressU = NativeSampler.AddressV =
            NativeSampler.AddressW = 3;
        NativeSampler.Filter = Sampler.MinFilter ? 0x14 : 0;
        auto Dispatch = runtimeDispatch(State, Access, {2, 1, 1});
        Dispatch.BufferCount = NativeBuffers.size();
        Dispatch.Buffers = NativeBuffers.data();
        Dispatch.ImageCount = NativeImages.size();
        Dispatch.Images = NativeImages.data();
        Dispatch.SamplerCount = 1;
        Dispatch.Samplers = &NativeSampler;
        ++Invocations;
        return runtimeResult(State, FeMeWarpDispatchComputeWithWorkspace(
                                        Pipeline, Workspace, &Dispatch));
      }
      auto Prepared = PreparedDispatch::createBorrowedChecked(
          Stage->getResourceInfo(), Resources, {2, 1, 1}, Storage);
      if (!Prepared) {
        llvm::logAllUnhandledErrors(Prepared.takeError(), llvm::errs(),
                                    "Prepare transported mixed resources: ");
        return false;
      }
      for (unsigned X = 0; X < 2; ++X) {
        ++Invocations;
        if (auto E = Stage->invokeGroup(*Prepared, {X, 0, 0}, {})) {
          llvm::logAllUnhandledErrors(std::move(E), llvm::errs(),
                                      "Invoke transported mixed resources: ");
          return false;
        }
      }
      return true;
    };
    auto Verify = [&](const ImageStorage &Data, bool Linear, bool Null) {
      if (Data.front() != Canary || Data.back() != Canary ||
          Words.front() != WordGuard || Words.back() != WordGuard ||
          Words[1] != ExpectedBias || Words[2] != ExpectedBias)
        return false;
      for (unsigned X = 0; X < 2; ++X)
        for (unsigned C = 0; C < 4; ++C) {
          const auto &Source = X ? Second : First;
          float Expected = Linear ? (Source[1 + C] + Source[5 + C] +
                                     Source[9 + C] + Source[13 + C]) /
                                        4
                                  : Source[13 + C];
          if (Data[1 + 4 * X + C] != (Null ? 0 : Expected))
            return false;
        }
      return std::all_of(Data.begin() + 9, Data.end() - 1,
                         [&](float Value) { return Value == Canary; });
    };
    auto Check = [&](const char *Phase, bool Good) {
      if (!Good)
        std::fprintf(stderr,
                     "Mixed phase=%s raw=%u,%u image=%g,%g retired=%g,%g "
                     "result=0x%08x recorded=0x%08x accesses=%u geometry=%u\n",
                     Phase, Words[1], Words[2], Output[1], Output[5],
                     Retired[1], Retired[5], unsigned(State.Result),
                     unsigned(State.Recorded), State.Accesses,
                     unsigned(State.AccessGeometry));
      return Good;
    };
    bool Good = Check("point", Invoke() && Verify(Output, false, false));
    auto Original = Output;
    Target = Image(Retired, FEME_IMAGE_STORAGE);
    CBV.Data = ReplacementBias.data();
    ExpectedBias = 456;
    Sampler.MinFilter = Sampler.MagFilter = unsigned(SamplerFilter::Linear);
    Good &= Check("linear", Invoke() && Verify(Retired, true, false) &&
                                Output == Original);
    auto Before = Retired;
    State.AccessResult = E_ACCESSDENIED;
    Words[1] = Words[2] = WordGuard;
    auto Accesses = State.Accesses;
    Good &= Check("denied", Invoke() && State.Accesses > Accesses &&
                                State.Recorded == E_ACCESSDENIED &&
                                Retired == Before && Words[1] == WordGuard &&
                                Words[2] == WordGuard);
    State.Result = State.Recorded = State.AccessResult = S_OK;
    Accesses = State.Accesses;
    Good &= Check("access-recovery", Invoke() && Verify(Retired, true, false) &&
                                         State.Accesses > Accesses);
    State.Result = E_ABORT;
    Accesses = State.Accesses;
    Before = Retired;
    Words[1] = Words[2] = WordGuard;
    Good &= Check("cancelled", Invoke() && State.Recorded == E_ABORT &&
                                   Retired == Before && Words[1] == WordGuard &&
                                   Words[2] == WordGuard &&
                                   State.Accesses == Accesses);
    State.Result = State.Recorded = S_OK;
    Inputs[0].Data = Inputs[1].Data = nullptr;
    Good &= Check("null", Invoke() && Verify(Retired, true, true));
    Inputs = {Image(First, FEME_IMAGE_SAMPLED),
              Image(Second, FEME_IMAGE_SAMPLED)};
    Good &=
        Check("binding-recovery",
              Invoke() && Verify(Retired, true, false) && Output == Original &&
                  State.AccessGeometry && State.Polls && State.Accesses &&
                  First == OriginalFirst && Second == OriginalSecond &&
                  Bias == std::array<std::uint32_t, 4>{123, 124, 125, 126} &&
                  ReplacementBias ==
                      std::array<std::uint32_t, 4>{456, 457, 458, 459});
#ifdef _WIN64
    Good &= State.Unwound;
#endif
    std::printf("Transported mixed execution ranges=%u requirements=%u "
                "buffer-heap=%u image-heap=%u sampler-heap=%u "
                "point=1 linear=1 null=1 rebinding=1 denied=1 cancelled=1 "
                "unwind=%u recovery=1: %s\n",
                Reflection.RangeCount, Reflection.RequirementCount,
                Reflection.HeapSize[0], Reflection.HeapSize[1],
                Reflection.HeapSize[2], unsigned(State.Unwound),
                Good ? "PASS" : "FAIL");
    return Good;
  }

  bool invokeGeneral(void *Pipeline, void *Workspace) {
    constexpr std::uint32_t Canary = 0xfeedc0de;
    std::array<std::uint32_t, 26> Inputs{};
    std::array<std::int32_t, 8> Signed{};
    std::array<std::uint32_t, 4> Constants{123, 124, 125, 126};
    using Output = std::array<std::uint32_t, 10>;
    Output First, Second;
    First.fill(Canary);
    Second.fill(Canary);
    Inputs.fill(Canary);
    for (unsigned I = 0; I < 24; ++I)
      Inputs[I + 1] = 100 + I;
    for (unsigned I = 0; I < Signed.size(); ++I)
      Signed[I] = -17 - 3 * std::int32_t(I);
    const auto OriginalInputs = Inputs;
    const auto OriginalSigned = Signed;
    const auto OriginalConstants = Constants;
    std::array<FeMeWarpBufferBinding, 4> Buffers;
    Buffers[0].Data = First.data() + 1;
    Buffers[0].SizeInBytes = 32;
    Buffers[0].Space = 4;
    Buffers[0].Register = 3;
    Buffers[1].Data = Inputs.data() + 1;
    Buffers[1].SizeInBytes = 96;
    Buffers[1].Namespace = 1;
    Buffers[1].Space = 17;
    Buffers[1].Register = 11;
    Buffers[1].Kind = 1;
    Buffers[1].Stride = 12;
    Buffers[2].Data = Signed.data();
    Buffers[2].SizeInBytes = sizeof(Signed);
    Buffers[2].Namespace = 1;
    Buffers[2].Space = 9;
    Buffers[2].Register = 2;
    Buffers[2].Kind = 2;
    Buffers[2].Format = 43;
    Buffers[3].Data = Constants.data();
    Buffers[3].SizeInBytes = sizeof(Constants);
    Buffers[3].Namespace = 3;
    Buffers[3].Space = 13;
    Buffers[3].Register = 5;
    Invocation State;
    State.Code = this;
    feme::cpu::FemeResourceAccessGuard Access{
        [](void *Context, std::uint64_t Offset, std::uint64_t Size,
           std::uint32_t Flags) -> std::int32_t {
          auto &S = *static_cast<Invocation *>(Context);
          ++S.Accesses;
          if (!Size || Size > 16 || Size % 4 || Offset % 4 || Flags ||
              Offset > 96 || Size > 96 - Offset) {
            S.AccessGeometry = false;
            return E_UNEXPECTED;
          }
          return S.AccessResult;
        },
        recordFailure, &State};
    auto Invoke = [&] {
      auto Dispatch = runtimeDispatch(State, Access, {2, 1, 1});
      Dispatch.BufferCount = Buffers.size();
      Dispatch.Buffers = Buffers.data();
      ++Invocations;
      return runtimeResult(State, FeMeWarpDispatchComputeWithWorkspace(
                                      Pipeline, Workspace, &Dispatch));
    };
    auto Verify = [&](const Output &Data) {
      if (Data.front() != Canary || Data.back() != Canary)
        return false;
      for (unsigned I = 0; I < 8; ++I) {
        unsigned A = 1 + 3 * I, B = 1 + 3 * ((I + 3) & 7);
        auto Expected = Inputs[A] + 3 * Inputs[A + 1] + 5 * Inputs[A + 2] +
                        7 * Inputs[B] + 11 * Inputs[B + 1] +
                        13 * Inputs[B + 2] + std::uint32_t(Signed[I]) +
                        Constants[0];
        if (Data[I + 1] != Expected)
          return false;
      }
      return true;
    };
    auto &R = Reflection;
    auto EntryName = llvm::StringRef(
        reinterpret_cast<const char *>(R.Metadata.data() + R.EntryName.Offset),
        R.EntryName.Size);
    unsigned StructuredRequirements = 0;
    bool Helper = false, Typed = false;
    for (const auto &Q : R.Requirements) {
      Helper |= llvm::StringRef(reinterpret_cast<const char *>(
                                    R.Metadata.data() + Q.Function.Offset),
                                Q.Function.Size) != EntryName;
      StructuredRequirements +=
          Q.BufferKind == 1 && Q.RootBufferAlignment == 12;
      Typed |= Q.BufferKind == 2 && Q.ComponentType == 3;
    }
    bool Good = Helper && StructuredRequirements >= 2 && Typed && Invoke() &&
                Verify(First) && State.Accesses && State.Polls;
    const auto Retired = First;
    Buffers[0].Data = Second.data() + 1;
    Good &= Invoke() && Verify(Second) && First == Retired;
    Second.fill(Canary);
    auto Accesses = State.Accesses;
    State.AccessResult = E_ACCESSDENIED;
    Good &= Invoke() && State.Accesses > Accesses &&
            State.Recorded == E_ACCESSDENIED &&
            std::all_of(Second.begin(), Second.end(),
                        [&](auto V) { return V == Canary; });
    State.AccessResult = S_OK;
    State.Result = E_ABORT;
    Accesses = State.Accesses;
    Good &= Invoke() && State.Recorded == E_ABORT &&
            State.Accesses == Accesses &&
            std::all_of(Second.begin(), Second.end(),
                        [&](auto V) { return V == Canary; });
    State.Result = S_OK;
    Good &= Invoke() && Verify(Second) && First == Retired &&
            Inputs == OriginalInputs && Signed == OriginalSigned &&
            Constants == OriginalConstants && State.AccessGeometry;
#ifdef _WIN64
    Good &= State.Unwound;
#endif
    std::printf(
        "Transported general execution helpers=1 duplicate-requirements=1 "
        "stride12=1 typed-sint=1 rebinding=1 denied=1 cancelled=1 unwind=%u "
        "recovery=1: %s\n",
        unsigned(State.Unwound), Good ? "PASS" : "FAIL");
    return Good;
  }

  feme::warp::ComputeBindingRequirementsView getBindings() const {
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

  bool validateBindingMetadata(void *Shader = nullptr) const {
    auto Bindings = getBindings();
    auto Get = [&](unsigned I, FeMeWarpBindingRequirement *Output) {
      return Shader ? FeMeWarpGetComputeBindingRequirement(Shader, I, Output)
                    : Bindings.getRequirement(I, Output);
    };
    auto Address = [&](const RemoteRequirement &R, std::uint64_t Value) {
      return Shader ? FeMeWarpValidateComputeRootBufferAddress(
                          Shader, R.Class + 1, R.Space, R.Register, Value)
                    : Bindings.validateRootBufferAddress(R.Class + 1, R.Space,
                                                         R.Register, Value);
    };
    bool Good = true;
    for (unsigned I = 0; I < Reflection.RequirementCount; ++I) {
      const auto &R = Reflection.Requirements[I];
      FeMeWarpBindingRequirement Output;
      Good &= Get(I, &Output) == S_OK && Output.Namespace == R.Class + 1 &&
              Output.Space == R.Space && Output.Register == R.Register &&
              Output.Count == R.Count && Output.Class == R.HeapClass &&
              Output.Kind == R.BufferKind &&
              Output.StructuredStride ==
                  (R.BufferKind == 1 ? R.RootBufferAlignment : 0) &&
              Output.ImageKind == R.ImageKind &&
              Output.SamplerMode == R.SamplerMode &&
              Output.ComponentType == R.ComponentType;
      if (R.Class < 3 && R.RootBufferAlignment) {
        Good &= Address(R, 0) == S_OK;
        if (R.RootBufferAlignment > 4)
          Good &= Address(R, 4) == E_INVALIDARG;
      }
    }
    FeMeWarpBindingRequirement Output;
    Output.Space = 0x12345678;
    Good &= Get(Reflection.RequirementCount, &Output) == 1 &&
            Output.Space == 0x12345678;
    std::printf("Transported binding queries requirements=%u fields=1 "
                "root-addresses=1 end-unchanged=1: %s\n",
                Reflection.RequirementCount, Good ? "PASS" : "FAIL");
    return Good;
  }

  bool validateRootMetadata(void *Shader = nullptr) const {
    struct RootState {
      const RetainedReflection &Reflection;
      std::int32_t Result = S_OK;
      bool Mismatch = false;
      bool first(unsigned Index) const {
        const auto &R = Reflection.Requirements[Index];
        for (unsigned J = 0; J < Index; ++J) {
          const auto &Other = Reflection.Requirements[J];
          if (R.Class == Other.Class && R.Space == Other.Space &&
              R.Register == Other.Register && R.Count == Other.Count)
            return false;
        }
        return true;
      }
    } State{Reflection};
    auto Count = Reflection.RequirementCount;
    FeMeWarpRootSignatureView Root;
    unsigned BindingCount = 0;
    for (unsigned I = 0; I < Count; ++I)
      BindingCount += State.first(I);
    Root.BindingCount = BindingCount;
    Root.Context = &State;
    Root.GetBinding = [](const void *Context, std::uint32_t Index,
                         FeMeWarpRootBinding *Output) {
      const auto &State = *static_cast<const RootState *>(Context);
      if (State.Result)
        return State.Result;
      bool Mismatch = State.Mismatch && !Index;
      for (unsigned I = 0; I < State.Reflection.RequirementCount; ++I) {
        if (!State.first(I))
          continue;
        if (Index) {
          --Index;
          continue;
        }
        const auto &R = State.Reflection.Requirements[I];
        *Output = {};
        Output->Namespace = R.Class + 1;
        Output->Space = R.Space + unsigned(Mismatch);
        Output->Register = R.Register;
        Output->Count = R.Count;
        return std::int32_t(S_OK);
      }
      return std::int32_t(E_INVALIDARG);
    };
    auto Check = [&]() {
      return Shader ? FeMeWarpValidateNormalizedComputeRoot(Shader, &Root)
                    : getBindings().validateRoot(&Root);
    };
    bool Good = Check() == S_OK;
    if (Count) {
      State.Mismatch = true;
      Good &= Check() == E_INVALIDARG;
      State.Mismatch = false;
    }
    Root.BindingCount = 1;
    State.Result = E_ABORT;
    Good &= Check() == E_ABORT;
    Root.BindingCount = BindingCount;
    State.Result = S_OK;
    Good &= Check() == S_OK;
    std::printf("Transported root validation requirements=%u match=1 "
                "mismatch=%u reader-error=1 recovery=1: %s\n",
                Reflection.RequirementCount, unsigned(Count != 0),
                Good ? "PASS" : "FAIL");
    return Good;
  }

  static bool invokeRuntimeShader(void *Shader, ExecutableArtifact *Code,
                                  const Message *M = nullptr) {
    using RuntimeOwner = std::unique_ptr<void, void (*)(void *)>;
    RuntimeOwner ShaderOwner(Shader, FeMeWarpDestroyCompiledShader);
    void *Pipeline = nullptr;
    if (FeMeWarpCreateComputePipeline(Shader, &Pipeline))
      return false;
    RuntimeOwner PipelineOwner(Pipeline, FeMeWarpDestroyComputePipeline);
    ShaderOwner.reset();
    void *Retained = nullptr;
    if (FeMeWarpRetainComputePipeline(Pipeline, &Retained))
      return false;
    RuntimeOwner RetainedOwner(Retained, FeMeWarpDestroyComputePipeline);
    PipelineOwner.reset();
    if (M && M->Bindings == 4) {
      auto &Storage =
          *static_cast<feme::warp::CompiledShader *>(Retained)->Storage;
      if (!Storage.UsesNativeImageOrSamplerHeap)
        return false;
      FeMeWarpDispatchDesc Dispatch;
      bool Passed =
          FeMeWarpDispatchCompute(Retained, &Dispatch) == E_INVALIDARG;
      std::printf("Production runtime transported native-image-sampler-heap=1 "
                  "retained-owner=1 rejected-before-execution=1: %s\n",
                  Passed ? "PASS" : "FAIL");
      return Passed;
    }
    FeMeWarpDispatchWorkspaceDesc WorkspaceDesc;
    if (M) {
      WorkspaceDesc.BufferCount = Code->Reflection.HeapSize[0];
      WorkspaceDesc.ImageCount = Code->Reflection.HeapSize[1];
      WorkspaceDesc.SamplerCount = Code->Reflection.HeapSize[2];
    }
    void *Workspace = nullptr;
    if (FeMeWarpCreateComputeDispatchWorkspace(Retained, &WorkspaceDesc,
                                               &Workspace))
      return false;
    RuntimeOwner WorkspaceOwner(Workspace,
                                FeMeWarpDestroyComputeDispatchWorkspace);
    RetainedOwner.reset();
    bool Passed;
    if (M)
      Passed = Code->validateBindingMetadata(Retained) &&
               Code->validateRootMetadata(Retained);
    else {
      FeMeWarpBindingRequirement Requirement;
      Requirement.Space = 0x12345678;
      FeMeWarpRootSignatureView Root;
      Passed = FeMeWarpGetComputeBindingRequirement(Retained, 0,
                                                    &Requirement) == 1 &&
               Requirement.Space == 0x12345678 &&
               FeMeWarpValidateNormalizedComputeRoot(Retained, &Root) == S_OK;
    }
    auto *Stage = static_cast<feme::warp::CompiledShader *>(Retained)
                      ->Storage->Stage.get();
    const auto &R = Code->Reflection;
    Passed &= Stage->getResourceInfo().EntryName ==
                  llvm::StringRef(reinterpret_cast<const char *>(
                                      R.Metadata.data() + R.EntryName.Offset),
                                  R.EntryName.Size) &&
              Stage->getSignature() ==
                  llvm::ArrayRef<std::uint8_t>(
                      R.Metadata.data() + R.Signature.Offset, R.Signature.Size);
    if (M && M->Bindings) {
      Passed &= M->Bindings == 5   ? Code->invokeGeneral(Retained, Workspace)
                : M->Bindings == 3 ? Code->invokeWide(Retained, Workspace)
                : M->Bindings == 2
                    ? Code->invokeMixed(Retained, Workspace)
                    : Code->invokeBindings(*M, Retained, Workspace);
      std::printf(
          "Production runtime transported bindings=%u workspace-owner=1 "
          "metadata-retained=1: %s\n",
          M->Bindings, Passed ? "PASS" : "FAIL");
      return Passed;
    }
    Invocation State;
    State.Code = Code;
    auto Guard = executionGuard(State);
    FeMeWarpDispatchDesc Dispatch;
    Dispatch.ExecutionFlags = FeMeWarpDispatchCooperativeExecution;
    Dispatch.ValidateExecutionState = Guard.Validate;
    Dispatch.ExecutionStateContext = Guard.Context;
    auto Invoke = [&] {
      return FeMeWarpDispatchComputeWithWorkspace(Retained, Workspace,
                                                  &Dispatch);
    };
    Passed &= Invoke() == S_OK && State.Polls;
    auto Polls = State.Polls;
    State.Result = E_ABORT;
    Passed &= Invoke() == E_ABORT && State.Polls > Polls;
    State.Result = S_OK;
    Passed &= Invoke() == S_OK;
#ifdef _WIN64
    Passed &= State.Unwound;
#endif
    std::printf("Production runtime transported entry retained=1 "
                "workspace-owner=1 cancelled=1 recovery=1 unwind=%u: %s\n",
                unsigned(State.Unwound), Passed ? "PASS" : "FAIL");
    return Passed;
  }

  bool invokeProductionRuntime() {
    using namespace feme::warp;
    UINT64 Limit = 0, Before = 0, After = 0;
    if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
      return false;
    bool Good = [&] {
      const auto &Memory = feme::probe::getWarpMemoryCallbacks();
      CompilerMemoryLease StorageCharge, WrapperCharge;
      if (StorageCharge.reserve(&Memory, sizeof(SharedShader)) ||
          WrapperCharge.reserve(&Memory, sizeof(CompiledShader)))
        return false;
      llvm::IntrusiveRefCntPtr<SharedShader> Storage(
          new (std::nothrow)
              SharedShader(std::move(StorageCharge), {}, true, false));
      if (!Storage) {
        std::fputs("Allocate runtime shader fixture failed\n", stderr);
        return false;
      }
      // The fixture owns the stage until every runtime wrapper is retired.
      Storage->Stage = std::shared_ptr<feme::cpu::ExecutableStage>(
          std::shared_ptr<feme::cpu::ExecutableStage>{}, &*Stage);
      void *Shader = nullptr;
      FeMeWarpCompiledShaderInfo Info;
      if (wrapShader(Storage.get(), std::move(WrapperCharge), &Shader, &Info))
        return false;
      Storage.reset();
      return invokeRuntimeShader(Shader, this);
    }();
    bool Restored = feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
                    After == Before;
    std::printf("Production runtime wrapper allowance restored=%u: %s\n",
                unsigned(Restored), Good && Restored ? "PASS" : "FAIL");
    return Good && Restored;
  }

  bool invoke(Message &M) {
    if (!importStage(M))
      return false;
    // The stage must not borrow the worker's shared transport storage.
    M.Reflection = {};
    M.Payload.fill(0xac);
    const auto Info = Stage->getResourceInfo();
    const auto *Bytes = Reflection.Metadata.data();
    bool MetadataGood =
        Info.EntryName ==
            llvm::StringRef(reinterpret_cast<const char *>(
                                Bytes + Reflection.EntryName.Offset),
                            Reflection.EntryName.Size) &&
        Info.RootConstantSize == Reflection.RootConstantSize &&
        Info.RootConstantSpace == Reflection.RootConstantSpace &&
        Info.RootConstantRegister == Reflection.RootConstantRegister &&
        Info.RootConstantMinOffset == Reflection.RootConstantMinOffset &&
        Info.UsesSamplerHeap == bool(Reflection.UsesSamplerHeap) &&
        Info.StaticHeapIndices ==
            llvm::ArrayRef<std::uint32_t>(Reflection.StaticHeapIndices.data(),
                                          Reflection.StaticHeapIndexCount) &&
        Stage->SideEffectFlags == Reflection.SideEffectFlags &&
        Stage->getSignature() ==
            llvm::ArrayRef<std::uint8_t>(Bytes + Reflection.Signature.Offset,
                                         Reflection.Signature.Size);
    if (M.Bindings == 1) {
      const auto &Requirement = Reflection.Requirements[0];
      MetadataGood &=
          Requirement.IsRawBuffer == 1 &&
          Requirement.RootBufferAlignment == 4 &&
          llvm::StringRef(reinterpret_cast<const char *>(
                              Bytes + Requirement.Function.Offset),
                          Requirement.Function.Size) == Info.EntryName;
    }
    for (unsigned I = 0; I < Reflection.RequirementCount; ++I) {
      const auto &R = Reflection.Requirements[I];
      MetadataGood &= llvm::StringRef(reinterpret_cast<const char *>(
                                          Bytes + R.Function.Offset),
                                      R.Function.Size) == Info.EntryName;
    }
    std::printf("Transported metadata flags=%u signature=%llu indices=%u "
                "bytes=%llu retained-after-overwrite=1: %s\n",
                Reflection.SideEffectFlags, Reflection.Signature.Size,
                Reflection.StaticHeapIndexCount, Reflection.MetadataSize,
                MetadataGood ? "PASS" : "FAIL");
    if (!MetadataGood || !validateRootMetadata() || !validateBindingMetadata())
      return false;
    if (M.Bindings == 2)
      return invokeMixed();
    if (M.Bindings == 3)
      return invokeWide();
    if (M.Bindings)
      return invokeBindings(M);
    Invocation State;
    State.Code = this;
    auto ExecutionGuard = executionGuard(State);
    feme::cpu::DispatchResources Resources;
    Resources.ExecutionGuard = &ExecutionGuard;
    auto Prepared = feme::cpu::PreparedDispatch::createBorrowedChecked(
        Stage->getResourceInfo(), Resources, {1, 1, 1}, {});
    if (!Prepared) {
      llvm::logAllUnhandledErrors(Prepared.takeError(), llvm::errs(),
                                  "Prepare transported stage: ");
      return false;
    }
    auto Invoke = [&] {
      if (auto E = Stage->invokeGroup(*Prepared, {0, 0, 0}, {})) {
        llvm::logAllUnhandledErrors(std::move(E), llvm::errs(),
                                    "Invoke transported stage: ");
        return false;
      }
      return true;
    };
    if (!Invoke())
      return false;
    ++Invocations;
    bool Good = State.Polls && !State.Failures;
    State.Result = E_ABORT;
    auto Before = State.Polls;
    if (!Invoke())
      return false;
    ++Invocations;
    Good &= State.Polls > Before && State.Failures && State.Recorded == E_ABORT;
#ifdef _WIN64
    Good &= State.Unwound;
#endif
    std::printf("Transported parent execution sections=%u bytes=%zu "
                "requests=%llu polls=%u failures=%u unwind=%u "
                "recorded=0x%08x: %s\n",
                Count, Used, Transfers, State.Polls, State.Failures,
                unsigned(State.Unwound), unsigned(State.Recorded),
                Good ? "PASS" : "FAIL");
    return Good && invokeProductionRuntime();
  }
};

struct ArtifactDeleter {
  void operator()(ExecutableArtifact *Artifact) const {
    TransportStorage Backing;
    Backing.swap(Artifact->OwnerBacking);
    Artifact->~ExecutableArtifact();
  }
};
using ArtifactOwner = std::unique_ptr<ExecutableArtifact, ArtifactDeleter>;

bool invokeOwnedRuntime(ArtifactOwner &Owner, Message &M, unsigned Case) {
  if (!Owner || Owner->Stage || !Owner->valid(M) ||
      !Owner->matchesFixtureReflection(M))
    return false;
  auto *Code = Owner.get();
  auto Bindings = M.Bindings;
  M.Bindings = Bindings ? 0 : 1;
  bool Generic = Code->valid(M) && !Code->matchesFixtureReflection(M);
  M.Bindings = Bindings;
  if (!Generic)
    return false;
  if (!Case)
    std::puts("Owned transport admission fixture-independent=1 "
              "native-entry=1 restored=1: PASS");
  std::array<void *, 3> Backing{Code, Code->Base, Code->Metadata.Data};
  auto BackingBytes = allocationBytes(sizeof(ExecutableArtifact)) +
                      Code->Capacity + Code->Metadata.Bytes +
                      Code->Imports.Bytes +
                      (unsigned(Code->OwnerBacking.Data != nullptr) +
                       unsigned(Code->CodeBacking.Data != nullptr) +
                       unsigned(Code->Metadata.Data != nullptr) +
                       unsigned(Code->Imports.Data != nullptr)) *
                          sizeof(feme::probe::WarpMemoryReservation);
  UINT64 Limit = 0, Before = 0, After = 0;
  if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK ||
      Before < BackingBytes)
    return false;
  struct Admission {
    const FeMeWarpMemoryCallbacks &Native =
        feme::probe::getWarpMemoryCallbacks();
    unsigned Deny = 0, Calls = 0, Live = 0;
    std::int32_t Failure = E_OUTOFMEMORY;
    std::array<std::uint64_t, 3> Bytes{};
    FeMeWarpMemoryCallbacks callbacks() {
      FeMeWarpMemoryCallbacks Result;
      Result.Context = this;
      Result.Reserve = [](void *Context, std::uint64_t Bytes,
                          void **Token) -> std::int32_t {
        auto &S = *static_cast<Admission *>(Context);
        ++S.Calls;
        if (S.Calls <= S.Bytes.size())
          S.Bytes[S.Calls - 1] = Bytes;
        if (S.Calls == S.Deny) {
          *Token = nullptr;
          return S.Failure;
        }
        auto Result = S.Native.Reserve(S.Native.Context, Bytes, Token);
        if (!Result && *Token)
          ++S.Live;
        return Result;
      };
      Result.Release = [](void *Context, void *Token) {
        auto &S = *static_cast<Admission *>(Context);
        --S.Live;
        S.Native.Release(S.Native.Context, Token);
      };
      return Result;
    }
  } State;
  State.Deny = Case == 4 ? 3 : Case;
  if (Case == 4)
    State.Failure = E_ABORT;
  auto Memory = State.callbacks();
  if (Case == 5)
    Memory.Size = 0;
  auto Desc = Code->describeStage(
      M, feme::cpu::ExecutableStage::StorageOwner(
             Owner.release(), [](void *Storage) {
               ArtifactDeleter{}(static_cast<ExecutableArtifact *>(Storage));
             }));
  M.Reflection = {};
  M.Payload.fill(0xac);
  FeMeWarpCompiledShaderInfo Info;
  Info.Memory = &Memory;
  Info.Stage = UINT32_MAX;
  void *Shader = reinterpret_cast<void *>(1);
  auto Result = feme::warp::adoptComputeShader(std::move(Desc), &Shader, &Info);
  bool Good = !Owner;
  if (Case) {
    auto Expected = Case == 5 ? E_INVALIDARG : State.Failure;
    Good &= Result == Expected && !Shader && Info.Stage == UINT32_MAX &&
            Info.Memory == &Memory &&
            State.Calls == (Case == 5 ? 0 : State.Deny);
    if (Shader)
      FeMeWarpDestroyCompiledShader(Shader);
  } else {
    Good &= Result == S_OK && Shader && Info.Stage == M.Info.Stage &&
            Info.WaveSize == M.Info.WaveSize && State.Calls == 3;
    if (Shader)
      Good &= ExecutableArtifact::invokeRuntimeShader(Shader, Code, &M);
  }
  bool Retired = !State.Live;
  for (auto *Address : Backing) {
    MEMORY_BASIC_INFORMATION Memory{};
    Retired &=
        VirtualQuery(Address, &Memory, sizeof(Memory)) == sizeof(Memory) &&
        Memory.State == MEM_FREE;
  }
#ifdef _WIN64
  DWORD64 ImageBase = 0;
  Retired &= !RtlLookupFunctionEntry(M.Entry, &ImageBase, nullptr);
#endif
  Retired &= feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
             After == Before - BackingBytes;
  std::printf(
      "Owned runtime adoption case=%u result=0x%08x source-owner=0 retired=%u "
      "header=%llu wrapper=%llu control=%llu: %s\n",
      Case, unsigned(Result), unsigned(Retired), State.Bytes[0], State.Bytes[1],
      State.Bytes[2], Good && Retired ? "PASS" : "FAIL");
  return Good && Retired;
}

SIZE_T artifactOwnerBytes() {
  return allocationBytes(sizeof(ExecutableArtifact));
}

SIZE_T artifactOwnerChargeBytes() {
  return artifactOwnerBytes() + sizeof(feme::probe::WarpMemoryReservation);
}

HRESULT createArtifact(ArtifactOwner &Output,
                       const FeMeWarpMemoryCallbacks &Memory =
                           feme::probe::getWarpMemoryCallbacks()) {
  auto Bytes = artifactOwnerBytes();
  const auto Callbacks = Memory;
  TransportStorage Backing{&CleanupFailures};
  auto Result = Backing.reserve(&Callbacks, Bytes);
  if (FAILED(Result))
    return Result;
  auto *Artifact = new (Backing.Data) ExecutableArtifact(Callbacks);
  Artifact->OwnerBacking.swap(Backing);
  Output.reset(Artifact);
  return S_OK;
}

decltype(&VirtualAlloc) OriginalVirtualAlloc = nullptr;
decltype(&VirtualFree) OriginalVirtualFree = nullptr;
#ifdef _WIN64
decltype(&RtlDeleteFunctionTable) OriginalDeleteFunctionTable = nullptr;
bool FailDeleteFunctionTable = false;
unsigned DeleteFunctionTableCalls = 0;
BOOLEAN WINAPI observeDeleteFunctionTable(PRUNTIME_FUNCTION Table) {
  ++DeleteFunctionTableCalls;
  if (std::exchange(FailDeleteFunctionTable, false))
    return FALSE;
  return OriginalDeleteFunctionTable(Table);
}
#endif
struct AllocationObservation {
  bool Active = false, FailAllocate = false, FailFree = false, Good = true;
  unsigned Calls = 0, Frees = 0;
  SIZE_T Bytes = 0;
  UINT64 AtAllocate = 0;
  std::array<UINT64, 4> AtFree{};
} Allocation;

void *WINAPI observeVirtualAlloc(void *Address, SIZE_T Bytes, DWORD Type,
                                 DWORD Protection) {
  if (Allocation.Active) {
    ++Allocation.Calls;
    Allocation.Bytes = Bytes;
    UINT64 Limit = 0;
    Allocation.Good &=
        feme::probe::getWarpMemoryBudget(Limit, Allocation.AtAllocate) == S_OK;
    if (std::exchange(Allocation.FailAllocate, false)) {
      SetLastError(ERROR_NOT_ENOUGH_MEMORY);
      return nullptr;
    }
  }
  return OriginalVirtualAlloc(Address, Bytes, Type, Protection);
}

BOOL WINAPI observeVirtualFree(void *Address, SIZE_T Bytes, DWORD Type) {
  if (Allocation.Active) {
    UINT64 Limit = 0, Charged = 0;
    Allocation.Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK;
    if (Allocation.Frees < Allocation.AtFree.size())
      Allocation.AtFree[Allocation.Frees] = Charged;
    else
      Allocation.Good = false;
    ++Allocation.Frees;
    if (std::exchange(Allocation.FailFree, false)) {
      SetLastError(ERROR_ACCESS_DENIED);
      return FALSE;
    }
  }
  return OriginalVirtualFree(Address, Bytes, Type);
}

bool testAttributeAdmission() {
  UINT64 Limit = 0, Before = 0, After = 0;
  if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
    return false;
  auto Bytes = attributeBytes();
  if (!Bytes)
    return false;
  auto ChargedBytes = attributeChargeBytes();
  bool Good = true;
  {
    feme::probe::WarpMemoryReservation Fill;
    if (Fill.reserve(Limit - Before) != S_OK)
      return false;
    Allocation = {};
    Allocation.Active = true;
    Attributes Attr(&CleanupFailures);
    auto Result = Attr.initialize(&feme::probe::getWarpMemoryCallbacks());
    Allocation.Active = false;
    Good &= Result == E_OUTOFMEMORY && !Attr.Data && !Allocation.Calls &&
            feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
            After == Limit;
  }
  Allocation = {};
  Allocation.Active = Allocation.FailAllocate = true;
  {
    Attributes Attr(&CleanupFailures);
    auto Result = Attr.initialize(&feme::probe::getWarpMemoryCallbacks());
    Good &= Result == HRESULT_FROM_WIN32(ERROR_NOT_ENOUGH_MEMORY) && !Attr.Data;
  }
  Allocation.Active = false;
  Good &= Allocation.Good && Allocation.Calls == 1 && !Allocation.Frees &&
          !Allocation.FailAllocate && Allocation.Bytes == Bytes &&
          Allocation.AtAllocate == Before + ChargedBytes &&
          feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
          After == Before;
  Allocation = {};
  Allocation.Active = true;
  {
    Attributes Attr(&CleanupFailures);
    Good &= Attr.initialize(&feme::probe::getWarpMemoryCallbacks()) == S_OK &&
            Attr.Initialized && Attr.Data;
  }
  Allocation.Active = false;
  Good &= Allocation.Good && Allocation.Calls == 1 && Allocation.Frees == 1 &&
          Allocation.Bytes == Bytes &&
          Allocation.AtAllocate == Before + ChargedBytes &&
          Allocation.AtFree[0] == Before + ChargedBytes &&
          feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
          After == Before;
  std::printf("Attribute admission bytes=%zu precharged=1 denied-calls=0 "
              "rollback=1 charged-through-free=1: %s\n",
              Bytes, Good ? "PASS" : "FAIL");
  auto Failures = CleanupFailures;
  Allocation = {};
  Allocation.Active = true;
  {
    Attributes Attr(&CleanupFailures);
    if (Attr.initialize(&feme::probe::getWarpMemoryCallbacks())) {
      Allocation.Active = false;
      return false;
    }
    Allocation.FailFree = true;
    Good &= Attr.release() == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED);
  }
  Allocation.Active = false;
  bool ExpectedFailure = CleanupFailures == Failures + 1;
  Good &= ExpectedFailure && Allocation.Good && !Allocation.FailFree &&
          Allocation.Frees == 1 &&
          Allocation.AtFree[0] == Before + ChargedBytes &&
          feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
          After == Before + ChargedBytes;
  if (ExpectedFailure)
    --CleanupFailures;
  bool Recovered = false;
  {
    Attributes Attr(&CleanupFailures);
    Recovered = Attr.initialize(&feme::probe::getWarpMemoryCallbacks()) == S_OK;
  }
  Good &= Recovered && feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
          After == Before + ChargedBytes;
  std::printf("Attribute failed-free retained=%zu recovery=%u: %s\n",
              ChargedBytes, unsigned(Recovered), Good ? "PASS" : "FAIL");
  return Good;
}

bool testArtifactCallbacks() {
  struct Admission {
    unsigned Calls = 0, Releases = 0;
    std::int32_t Result = E_ABORT;
    FeMeWarpMemoryCallbacks *Source = nullptr;
    bool Poison = false;
  } State;
  FeMeWarpMemoryCallbacks Memory;
  State.Source = &Memory;
  Memory.Context = &State;
  Memory.Reserve = [](void *Context, std::uint64_t Bytes,
                      void **Token) -> std::int32_t {
    auto &S = *static_cast<Admission *>(Context);
    ++S.Calls;
    if (S.Result) {
      *Token = nullptr;
      return S.Result;
    }
    const auto &Native = feme::probe::getWarpMemoryCallbacks();
    auto Result = Native.Reserve(Native.Context, Bytes, Token);
    if (std::exchange(S.Poison, false)) {
      S.Source->Context = nullptr;
      S.Source->Reserve = nullptr;
      S.Source->Release = nullptr;
    }
    return Result;
  };
  Memory.Release = [](void *Context, void *Token) {
    ++static_cast<Admission *>(Context)->Releases;
    const auto &Native = feme::probe::getWarpMemoryCallbacks();
    Native.Release(Native.Context, Token);
  };
  UINT64 Limit = 0, Before = 0, After = 0;
  if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
    return false;
  const auto OwnerBytes = artifactOwnerChargeBytes();
  const auto ArenaBytes =
      ArtifactLimit + sizeof(feme::probe::WarpMemoryReservation);
  Allocation = {};
  Allocation.Active = true;
  bool Good = [&] {
    ArtifactOwner Owner;
    if (createArtifact(Owner, Memory) != E_ABORT || Owner || Allocation.Calls)
      return false;
    State.Result = S_OK;
    State.Poison = true;
    if (createArtifact(Owner, Memory) != S_OK || !Owner ||
        Owner->Memory.Context != &State || !Owner->Memory.Reserve ||
        !Owner->Memory.Release || Memory.Context || Memory.Reserve ||
        Memory.Release || Allocation.Calls != 1 ||
        Allocation.AtAllocate != Before + OwnerBytes)
      return false;
    auto *Identity = Owner.get();
    State.Result = E_ABORT;
    if (Owner->allocateArena(ArtifactLimit) != E_ABORT || Owner->Base ||
        Owner->Capacity || Owner.get() != Identity || Allocation.Calls != 1)
      return false;
    State.Result = S_OK;
    if (Owner->allocateArena(ArtifactLimit) != S_OK || !Owner->Base ||
        Owner->Capacity != ArtifactLimit || Allocation.Calls != 2 ||
        Allocation.AtAllocate != Before + OwnerBytes + ArenaBytes)
      return false;
    Owner.reset();
    return Allocation.Good && Allocation.Frees == 2 &&
           Allocation.AtFree[0] == Before + OwnerBytes + ArenaBytes &&
           Allocation.AtFree[1] == Before + OwnerBytes && State.Calls == 4 &&
           State.Releases == 2;
  }();
  Allocation.Active = false;
  Good &=
      feme::probe::getWarpMemoryBudget(Limit, After) == S_OK && Before == After;
  std::printf("Transport artifact caller-callbacks=1 non-oom=1 snapshot=1 "
              "owner=1 arena=1 retired=1: %s\n",
              Good ? "PASS" : "FAIL");
  return Good;
}

bool testArtifactAdmission() {
  auto **Allocate = feme::warp::test::findImportSlot("VirtualAlloc");
  auto **Free = feme::warp::test::findImportSlot("VirtualFree");
  if (!Allocate || !Free) {
    std::fputs("Artifact allocation imports not found uniquely\n", stderr);
    return false;
  }
  auto *SavedAllocate = *Allocate, *SavedFree = *Free;
  OriginalVirtualAlloc =
      reinterpret_cast<decltype(OriginalVirtualAlloc)>(SavedAllocate);
  OriginalVirtualFree =
      reinterpret_cast<decltype(OriginalVirtualFree)>(SavedFree);
  bool Installed = feme::warp::test::setImportSlot(
      Allocate, reinterpret_cast<void *>(&observeVirtualAlloc));
  Installed &= feme::warp::test::setImportSlot(
      Free, reinterpret_cast<void *>(&observeVirtualFree));
#ifdef _WIN64
  auto **Delete = feme::warp::test::findImportSlot("RtlDeleteFunctionTable");
  if (!Delete) {
    std::fputs("Artifact unwind import not found uniquely\n", stderr);
    Installed = false;
  }
  auto *SavedDelete = Delete ? *Delete : nullptr;
  OriginalDeleteFunctionTable =
      reinterpret_cast<decltype(OriginalDeleteFunctionTable)>(SavedDelete);
  if (Delete)
    Installed &= feme::warp::test::setImportSlot(
        Delete, reinterpret_cast<void *>(&observeDeleteFunctionTable));
#endif
  bool Passed = Installed && [&] {
    if (!testArtifactCallbacks())
      return false;
    UINT64 Limit = 0, Before = 0, Charged = 0;
    if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
      return false;
    auto Bytes = artifactOwnerBytes();
    const auto TokenBytes = sizeof(feme::probe::WarpMemoryReservation);
    const auto OwnerBytes = Bytes + TokenBytes;
    const auto ArenaBytes = ArtifactLimit + TokenBytes;
    ArtifactOwner Owner;
    Allocation = {};
    Allocation.Active = true;
    auto Result = createArtifact(Owner);
    Allocation.Active = false;
    bool Good = Result == S_OK && Owner && Allocation.Good &&
                Allocation.Calls == 1 && Allocation.Bytes == Bytes &&
                Allocation.AtAllocate == Before + OwnerBytes;
    if (!Good)
      return false;
    auto *Identity = Owner.get();
    {
      feme::probe::WarpMemoryReservation Fill;
      if (Limit <= Before + OwnerBytes ||
          Fill.reserve(Limit - Before - OwnerBytes) != S_OK)
        return false;
      Allocation = {};
      Allocation.Active = true;
      Result = createArtifact(Owner);
      bool Mapped = Owner->initialize();
      Allocation.Active = false;
      Good &= Result == E_OUTOFMEMORY && Owner.get() == Identity && !Mapped &&
              !Owner->Base && !Allocation.Calls && Allocation.Good &&
              feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
              Charged == Limit;
    }
    Allocation = {};
    Allocation.Active = Allocation.FailAllocate = true;
    Result = createArtifact(Owner);
    Allocation.Active = false;
    Good &= Result == HRESULT_FROM_WIN32(ERROR_NOT_ENOUGH_MEMORY) &&
            Owner.get() == Identity && Allocation.Calls == 1 &&
            Allocation.Bytes == Bytes && !Allocation.FailAllocate &&
            Allocation.AtAllocate == Before + 2 * OwnerBytes &&
            Allocation.Good &&
            feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
            Charged == Before + OwnerBytes;
    Allocation = {};
    Allocation.Active = Allocation.FailAllocate = true;
    bool Mapped = Owner->initialize();
    Allocation.Active = false;
    Good &= !Mapped && !Owner->Base && Allocation.Calls == 1 &&
            Allocation.Bytes == ArtifactLimit && !Allocation.FailAllocate &&
            Allocation.AtAllocate == Before + OwnerBytes + ArenaBytes &&
            Allocation.Good &&
            feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
            Charged == Before + OwnerBytes;
    Allocation = {};
    Allocation.Active = true;
    Mapped = Owner->initialize();
    Owner->release();
    Owner.reset();
    Allocation.Active = false;
    Good &= Mapped && Allocation.Good && Allocation.Calls == 1 &&
            Allocation.Bytes == ArtifactLimit &&
            Allocation.AtAllocate == Before + OwnerBytes + ArenaBytes &&
            Allocation.Frees == 2 &&
            Allocation.AtFree[0] == Before + OwnerBytes + ArenaBytes &&
            Allocation.AtFree[1] == Before + OwnerBytes &&
            feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
            Charged == Before;
    std::printf("Artifact admission owner=%zu arena=%u precharged=1 "
                "denied-calls=0 rollback=1 charged-through-free=1: %s\n",
                Bytes, ArtifactLimit, Good ? "PASS" : "FAIL");

    UINT64 Retained = 0;
    for (bool Arena : {false, true}) {
      if (createArtifact(Owner) != S_OK || (Arena && !Owner->initialize()))
        return false;
      auto Failures = CleanupFailures;
      Allocation = {};
      Allocation.Active = Allocation.FailFree = true;
      Owner.reset();
      Allocation.Active = false;
      bool ExpectedFailure = CleanupFailures == Failures + 1;
      Good &= ExpectedFailure && Allocation.Good &&
              Allocation.Frees == (Arena ? 2u : 1u) && !Allocation.FailFree &&
              Allocation.AtFree[0] ==
                  Before + Retained + OwnerBytes + (Arena ? ArenaBytes : 0);
      Retained += Arena ? ArenaBytes : OwnerBytes;
      Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
              Charged == Before + Retained;
      if (ExpectedFailure)
        --CleanupFailures;
      bool Recovered = createArtifact(Owner) == S_OK && Owner->initialize();
      Owner.reset();
      Good &= Recovered &&
              feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
              Charged == Before + Retained;
      std::printf(
          "Artifact failed-free kind=%s retained=%llu recovery=%u: %s\n",
          Arena ? "arena" : "owner", Retained, unsigned(Recovered),
          Good ? "PASS" : "FAIL");
    }
#ifdef _WIN64
    if (createArtifact(Owner) != S_OK || !Owner->initialize())
      return false;
    auto *Base = static_cast<unsigned char *>(Owner->Base);
    auto *Table = reinterpret_cast<PRUNTIME_FUNCTION>(Base);
    *Table = {};
    Table->BeginAddress = 4096;
#ifdef _M_ARM64
    // Packed ARM64 metadata for one four-byte instruction, no saved registers.
    Table->UnwindData = 1 | (1 << 2);
#else
    Table->EndAddress = 4097;
    Table->UnwindData = 8192;
    Base[8192] = 1;
#endif
    if (!RtlAddFunctionTable(Table, 1, reinterpret_cast<DWORD64>(Base)))
      return false;
    Owner->Sections[0].Registered = true;
    auto Failures = CleanupFailures;
    DeleteFunctionTableCalls = 0;
    FailDeleteFunctionTable = true;
    Owner.reset();
    bool ExpectedFailure = CleanupFailures == Failures + 1;
    DWORD64 ImageBase = 0;
    Retained += ArenaBytes;
    Good &= ExpectedFailure && !FailDeleteFunctionTable &&
            DeleteFunctionTableCalls == 1 &&
            RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(Base) + 4096,
                                   &ImageBase, nullptr) == Table &&
            ImageBase == reinterpret_cast<DWORD64>(Base) &&
            feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
            Charged == Before + Retained;
    if (ExpectedFailure)
      --CleanupFailures;
    bool Recovered = createArtifact(Owner) == S_OK && Owner->initialize();
    Owner.reset();
    Good &= Recovered &&
            feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
            Charged == Before + Retained;
    std::printf(
        "Artifact failed-unwind mapping-live=1 retained=%llu recovery=%u: %s\n",
        Retained, unsigned(Recovered), Good ? "PASS" : "FAIL");
#endif
    Good &= testAttributeAdmission();
    return Good;
  }();
  Allocation.Active = false;
  bool Restored = feme::warp::test::setImportSlot(Allocate, SavedAllocate);
  Restored &= feme::warp::test::setImportSlot(Free, SavedFree);
  Restored &= *Allocate == SavedAllocate && *Free == SavedFree;
#ifdef _WIN64
  if (Delete) {
    Restored &= feme::warp::test::setImportSlot(Delete, SavedDelete);
    Restored &= *Delete == SavedDelete;
  }
#endif
  std::printf("Artifact native allocation imports restored=%u: %s\n",
              unsigned(Restored), Passed && Restored ? "PASS" : "FAIL");
  return Passed && Restored;
}

bool testArenaPlanAdmission() {
  auto **Allocate = feme::warp::test::findImportSlot("VirtualAlloc");
  auto **Free = feme::warp::test::findImportSlot("VirtualFree");
  if (!Allocate || !Free) {
    std::fputs("Planned arena imports not found uniquely\n", stderr);
    return false;
  }
  auto *SavedAllocate = *Allocate, *SavedFree = *Free;
  OriginalVirtualAlloc =
      reinterpret_cast<decltype(OriginalVirtualAlloc)>(SavedAllocate);
  OriginalVirtualFree =
      reinterpret_cast<decltype(OriginalVirtualFree)>(SavedFree);
  ArtifactOwner Owner;
  if (createArtifact(Owner) != S_OK)
    return false;
  UINT64 Limit = 0, Before = 0, After = 0;
  if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
    return false;
  ArenaPlan Valid{{2 * UINT64(ArtifactLimit), 13, 29}, {16, 8, 4}, 65};
  const auto TokenBytes = sizeof(feme::probe::WarpMemoryReservation);
  SIZE_T Capacity = 0, RowBytes = 0;
  if (ExecutableArtifact::planCapacity(Valid, Capacity, RowBytes) != S_OK ||
      RowBytes < Valid.SectionCount * sizeof(ExecutableArtifact::Section) ||
      Capacity <= ArtifactLimit || Capacity >= Limit - Before) {
    std::fputs("Invalid planned arena test allowance\n", stderr);
    return false;
  }
  bool Good = feme::warp::test::setImportSlot(
      Allocate, reinterpret_cast<void *>(&observeVirtualAlloc));
  Good &= feme::warp::test::setImportSlot(
      Free, reinterpret_cast<void *>(&observeVirtualFree));
  Message M;
  if (Good) {
    for (unsigned Case = 0; Case != 7; ++Case) {
      auto Plan = Valid;
      if (Case == 0)
        Plan.Alignment[0] = 3;
      else if (Case == 1)
        Plan.Bytes[0] = UINT64_MAX;
      else if (Case == 5)
        Plan.SectionCount = 0;
      else if (Case == 6)
        Plan.SectionCount = UINT64_MAX;
      M.Transfer = {};
      M.Transfer.Operation = Request::Reserve;
      M.Transfer.Size = sizeof(Plan);
      std::memcpy(M.Payload.data(), &Plan, sizeof(Plan));
      bool Passed = false;
      {
        feme::probe::WarpMemoryReservation Fill;
        if (Case >= 2 && Case != 3 &&
            Fill.reserve(Limit - Before - Capacity - TokenBytes +
                         (Case == 2 ? 1 : 0)) != S_OK) {
          Good = false;
          break;
        }
        Allocation = {};
        Allocation.Active = true;
        Allocation.FailAllocate = Case == 3;
        auto Result = Owner->transfer(M);
        UINT64 During = 0;
        Passed = Allocation.Good &&
                 feme::probe::getWarpMemoryBudget(Limit, During) == S_OK;
        if (Case == 4) {
          SIZE_T Actual = 0;
          Passed &=
              Result == S_OK && Owner->Base && Owner->Capacity == Capacity &&
              Owner->Sections.size() == Valid.SectionCount &&
              Owner->CodeCapacity + SharedCapacity + RowBytes == Capacity &&
              reservationBytes(GetCurrentProcess(), Owner->Base, Actual) ==
                  S_OK &&
              Actual == Capacity && Allocation.Calls == 1 &&
              Allocation.Bytes == Capacity && Allocation.AtAllocate == Limit &&
              During == Limit;
          auto *Identity = Owner->Base;
          Passed &=
              Owner->transfer(M) == HRESULT_FROM_WIN32(ERROR_INVALID_DATA) &&
              Owner->Base == Identity && Allocation.Calls == 1;
          for (unsigned I = 0; Passed && I < Valid.SectionCount; ++I) {
            M.Transfer = {};
            M.Transfer.Operation = Request::Code;
            M.Transfer.Size = 16;
            M.Transfer.Alignment = 16;
            Passed = Owner->transfer(M) == S_OK && M.Transfer.Section == I;
            if (!Passed)
              break;
            M.Transfer = {};
            M.Transfer.Operation = Request::Describe;
            M.Transfer.Section = I;
            M.Transfer.Size = 16;
            Passed = Owner->transfer(M) == S_OK;
            M.Transfer.Operation = Request::Copy;
            M.Payload.fill(static_cast<unsigned char>(I));
            Passed &= Owner->transfer(M) == S_OK;
          }
          M.Transfer = {};
          M.Transfer.Operation = Request::Finalize;
          M.Transfer.Address = reinterpret_cast<std::uintptr_t>(Owner->Base);
          Passed &= Owner->transfer(M) == S_OK &&
                    Owner->Count == Valid.SectionCount && Owner->guardsIntact();
          unsigned Finalized = 0;
          for (auto &S : Owner->Sections)
            Finalized += S.Finalized;
          Passed &= Finalized == Valid.SectionCount;
          MEMORY_BASIC_INFORMATION Memory{};
          Passed &= VirtualQuery(Owner->Sections.data(), &Memory,
                                 sizeof(Memory)) == sizeof(Memory) &&
                    Memory.Protect == PAGE_READWRITE;
          std::printf("Artifact planned sections allocated=%u finalized=%u "
                      "guards=1: %s\n",
                      Owner->Count, Finalized, Passed ? "PASS" : "FAIL");
          Owner->release();
          Passed &= Allocation.Frees == 1 && Allocation.AtFree[0] == Limit;
        } else {
          auto Expected =
              (Case == 0 || Case >= 5) ? HRESULT_FROM_WIN32(ERROR_INVALID_DATA)
              : Case == 3 ? HRESULT_FROM_WIN32(ERROR_NOT_ENOUGH_MEMORY)
                          : E_OUTOFMEMORY;
          Passed &= Result == Expected && !Owner->Base &&
                    Allocation.Calls == (Case == 3 ? 1u : 0u) &&
                    !Allocation.Frees && !Allocation.FailAllocate;
          if (Case == 3)
            Passed &= Allocation.Bytes == Capacity &&
                      Allocation.AtAllocate == Before + Capacity + TokenBytes &&
                      During == Before;
        }
        Allocation.Active = false;
      }
      Passed &= feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
                After == Before;
      std::printf("Artifact arena plan case=%u calls=%u capacity=%zu "
                  "restored=1: %s\n",
                  Case, Allocation.Calls, Capacity, Passed ? "PASS" : "FAIL");
      Good &= Passed;
    }
  }
  Allocation.Active = false;
  bool Restored = feme::warp::test::setImportSlot(Allocate, SavedAllocate);
  Restored &= feme::warp::test::setImportSlot(Free, SavedFree);
  Restored &= *Allocate == SavedAllocate && *Free == SavedFree;
  std::printf("Artifact arena plan imports restored=%u: %s\n",
              unsigned(Restored), Good && Restored ? "PASS" : "FAIL");
  return Good && Restored;
}

bool testModuleStorage() {
  struct Admission {
    unsigned Calls = 0, Releases = 0, Deny = 0;
    std::int32_t Result = E_ABORT;
  } State;
  FeMeWarpMemoryCallbacks Memory;
  Memory.Context = &State;
  Memory.Reserve = [](void *Context, std::uint64_t Bytes,
                      void **Token) -> std::int32_t {
    auto &S = *static_cast<Admission *>(Context);
    ++S.Calls;
    if (S.Result && (!S.Deny || S.Calls == S.Deny)) {
      *Token = nullptr;
      return S.Result;
    }
    const auto &Native = feme::probe::getWarpMemoryCallbacks();
    return Native.Reserve(Native.Context, Bytes, Token);
  };
  Memory.Release = [](void *Context, void *Token) {
    ++static_cast<Admission *>(Context)->Releases;
    const auto &Native = feme::probe::getWarpMemoryCallbacks();
    Native.Release(Native.Context, Token);
  };
  const auto SavedMemory = Memory;
  UINT64 CallbackLimit = 0, CallbackBefore = 0, CallbackAfter = 0;
  if (feme::probe::getWarpMemoryBudget(CallbackLimit, CallbackBefore) != S_OK)
    return false;
  bool CallbackGood;
  {
    ModuleArray Rows;
    CallbackGood = Rows.reserve(Memory, 65) == E_ABORT && State.Calls == 1 &&
                   !Rows.Data && !Rows.Bytes && !State.Releases;
    State.Result = S_OK;
    CallbackGood &= Rows.reserve(Memory, 65) == S_OK && Rows.Data &&
                    Rows.Bytes == allocationBytes(65 * sizeof(HMODULE));
    if (!CallbackGood)
      return false;
    auto *Identity = Rows.Data;
    auto Bytes = Rows.Bytes;
    Rows.Data[64] = GetModuleHandleW(nullptr);
    State.Result = E_ABORT;
    CallbackGood &=
        Rows.reserve(Memory, Bytes / sizeof(HMODULE) + 1, 65) == E_ABORT &&
        Rows.Data == Identity && Rows.Bytes == Bytes && Rows.Data[64] &&
        State.Calls == 3 && !State.Releases;
    State.Result = S_OK;
    CallbackGood &=
        Rows.reserve(Memory, Bytes / sizeof(HMODULE) + 1, 65) == S_OK &&
        Rows.Data != Identity && Rows.Bytes == 2 * Bytes &&
        Rows.Data[64] == GetModuleHandleW(nullptr) && State.Calls == 4 &&
        State.Releases == 1;
    Memory.Context = nullptr;
    Memory.Release = nullptr;
    CallbackGood &= Rows.release() == S_OK && State.Releases == 2;
  }
  Memory = SavedMemory;
  {
    ArtifactOwner Owner;
    if (createArtifact(Owner, Memory) != S_OK)
      return false;
    Memory.Context = nullptr;
    Memory.Reserve = nullptr;
    Memory.Release = nullptr;
    Message M;
    constexpr char Name[] = "GetTickCount64";
    M.Transfer.Operation = Request::Symbol;
    M.Transfer.Size = sizeof(Name);
    std::memcpy(M.Payload.data(), Name, sizeof(Name));
    State.Result = E_ABORT;
    CallbackGood &= Owner->transfer(M) == E_ABORT && State.Calls == 6 &&
                    !Owner->Imports.Data && !Owner->ImportCount;
    State.Deny = State.Calls + 2;
    CallbackGood &= Owner->transfer(M) == E_ABORT && State.Calls == 8 &&
                    Owner->Imports.Data && !Owner->ImportCount &&
                    !M.Transfer.Address;
    State.Result = S_OK;
    CallbackGood &= Owner->transfer(M) == S_OK && M.Transfer.Address &&
                    Owner->ImportCount == 1;
  }
  CallbackGood &=
      State.Calls == 9 && State.Releases == 5 &&
      feme::probe::getWarpMemoryBudget(CallbackLimit, CallbackAfter) == S_OK &&
      CallbackBefore == CallbackAfter;
  std::printf("Transport module caller-callbacks=1 non-oom=1 growth=1 "
              "inventory=1 identity=1 retired=1: %s\n",
              CallbackGood ? "PASS" : "FAIL");
  if (!CallbackGood)
    return false;

  auto **Allocate = feme::warp::test::findImportSlot("VirtualAlloc");
  auto **Free = feme::warp::test::findImportSlot("VirtualFree");
  if (!Allocate || !Free) {
    std::fputs("Executor module storage imports not found uniquely\n", stderr);
    return false;
  }
  auto *SavedAllocate = *Allocate, *SavedFree = *Free;
  OriginalVirtualAlloc =
      reinterpret_cast<decltype(OriginalVirtualAlloc)>(SavedAllocate);
  OriginalVirtualFree =
      reinterpret_cast<decltype(OriginalVirtualFree)>(SavedFree);
  bool Installed = feme::warp::test::setImportSlot(
      Allocate, reinterpret_cast<void *>(&observeVirtualAlloc));
  Installed &= feme::warp::test::setImportSlot(
      Free, reinterpret_cast<void *>(&observeVirtualFree));
  bool Good = Installed && [&] {
    UINT64 Limit = 0, Before = 0, After = 0;
    SIZE_T Bytes = allocationBytes(65 * sizeof(HMODULE));
    const auto TokenBytes = sizeof(feme::probe::WarpMemoryReservation);
    const auto ChargeBytes = Bytes + TokenBytes;
    UINT64 Retained = 0;
    bool Passed = true;
    for (unsigned Case = 0; Case != 7; ++Case) {
      if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK ||
          Limit - Before <= 3 * Bytes + 2 * TokenBytes)
        return false;
      bool CaseGood = true;
      {
        ModuleArray Rows;
        if (Case >= 4) {
          if (Rows.reserve(SavedMemory, 65) != S_OK)
            return false;
          Rows.Data[64] = GetModuleHandleW(nullptr);
          if (!Rows.Data[64])
            return error("Read executor module storage marker");
        }
        auto *Identity = Rows.Data;
        auto Failures = CleanupFailures;
        feme::probe::WarpMemoryReservation Fill;
        if ((Case == 0 || Case == 2) &&
            Fill.reserve(Limit - Before - ChargeBytes + (Case == 0 ? 1 : 0)) !=
                S_OK)
          return false;
        Allocation = {};
        Allocation.Active = true;
        Allocation.FailAllocate = Case == 1;
        Allocation.FailFree = Case >= 5;
        HRESULT Result =
            Case == 5 ? Rows.release()
                      : Rows.reserve(SavedMemory,
                                     Case == 3   ? SIZE_MAX
                                     : Case >= 4 ? Bytes / sizeof(HMODULE) + 1
                                                 : 65,
                                     Case >= 4 ? 65 : 0);
        CaseGood &= Allocation.Good;
        if (Case <= 3) {
          auto Expected = Case == 2 ? S_OK
                          : Case == 1
                              ? HRESULT_FROM_WIN32(ERROR_NOT_ENOUGH_MEMORY)
                              : E_OUTOFMEMORY;
          CaseGood &= Result == Expected &&
                      Allocation.Calls == (Case == 1 || Case == 2 ? 1u : 0u) &&
                      !Allocation.Frees && !Allocation.FailAllocate;
          if (Case == 2) {
            SIZE_T Actual = 0;
            CaseGood &= Rows.Bytes == Bytes && Rows.Data &&
                        reservationBytes(GetCurrentProcess(), Rows.Data,
                                         Actual) == S_OK &&
                        Actual == Bytes && Allocation.AtAllocate == Limit &&
                        Rows.release() == S_OK && Allocation.Frees == 1 &&
                        Allocation.AtFree[0] == Limit;
          } else
            CaseGood &= !Rows.Data && !Rows.Bytes;
          if (Case == 1)
            CaseGood &= Allocation.AtAllocate == Before + ChargeBytes;
        } else {
          bool FailedFree = Case >= 5;
          CaseGood &=
              Result == (FailedFree ? HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED)
                                    : S_OK) &&
              CleanupFailures == Failures + unsigned(FailedFree) &&
              !Allocation.FailFree;
          if (Case != 5) {
            CaseGood &=
                Rows.Data && Rows.Data != Identity && Rows.Bytes == 2 * Bytes &&
                Rows.Data[64] == GetModuleHandleW(nullptr) &&
                Allocation.Calls == 1 && Allocation.Frees == 1 &&
                Allocation.AtAllocate == Before + 3 * Bytes + 2 * TokenBytes &&
                Allocation.AtFree[0] == Before + 3 * Bytes + 2 * TokenBytes &&
                Rows.release() == S_OK && Allocation.Frees == 2 &&
                Allocation.AtFree[1] ==
                    Before + (Case == 6 ? 3 * Bytes + 2 * TokenBytes
                                        : 2 * Bytes + TokenBytes);
          } else
            CaseGood &= !Rows.Data && !Rows.Bytes && !Allocation.Calls &&
                        Allocation.Frees == 1 &&
                        Allocation.AtFree[0] == Before + ChargeBytes;
          if (FailedFree) {
            Retained += ChargeBytes;
            if (CleanupFailures == Failures + 1)
              --CleanupFailures;
            CaseGood &= OriginalVirtualFree(Identity, 0, MEM_RELEASE) != FALSE;
          }
        }
        Allocation.Active = false;
        CaseGood &= Allocation.Good;
      }
      CaseGood &= feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
                  After == Before + (Case >= 5 ? ChargeBytes : 0);
      std::printf("Executor module rows case=%u calls=%u frees=%u "
                  "retained=%llu: %s\n",
                  Case, Allocation.Calls, Allocation.Frees, Retained,
                  CaseGood ? "PASS" : "FAIL");
      Passed &= CaseGood;
    }
    if (!Passed)
      return false;
    ArtifactOwner Owner;
    if (createArtifact(Owner) != S_OK ||
        feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
      return false;
    {
      feme::probe::WarpMemoryReservation Fill;
      if (Fill.reserve(Limit - Before - ChargeBytes + 1) != S_OK)
        return false;
      Message M;
      constexpr char Name[] = "GetTickCount64";
      M.Transfer.Operation = Request::Symbol;
      M.Transfer.Size = sizeof(Name);
      std::memcpy(M.Payload.data(), Name, sizeof(Name));
      Allocation = {};
      Allocation.Active = true;
      Passed &= Owner->transfer(M) == E_OUTOFMEMORY && !Allocation.Calls &&
                !Owner->Imports.Data && !Owner->ImportCount &&
                feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
                After == Limit - ChargeBytes + 1;
      Allocation.Active = false;
    }
    Passed &= feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
              After == Before;
    std::printf(
        "Executor symbol admission denied-allocations=0 restored=1: %s\n",
        Passed ? "PASS" : "FAIL");
    if (!Passed)
      return false;
    {
      feme::probe::WarpMemoryReservation Fill;
      if (Fill.reserve(Limit - Before - 2 * ChargeBytes) != S_OK)
        return false;
      Message M;
      for (unsigned I = 0; I < 70; ++I) {
        constexpr char Name[] = "GetTickCount64";
        M.Transfer = {};
        M.Transfer.Operation = Request::Symbol;
        M.Transfer.Size = sizeof(Name);
        std::memcpy(M.Payload.data(), Name, sizeof(Name));
        Passed &= Owner->transfer(M) == S_OK && M.Transfer.Address &&
                  Owner->ImportCount == I + 1 &&
                  feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
                  After == Limit - ChargeBytes;
        if (!Passed)
          break;
      }
      Allocation = {};
      Allocation.Active = true;
      Owner->release();
      Allocation.Active = false;
      Passed &= Allocation.Good && !Allocation.Calls && Allocation.Frees == 1 &&
                Allocation.AtFree[0] == Limit - ChargeBytes &&
                !Owner->Imports.Data && !Owner->ImportCount;
    }
    Passed &= feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
              After == Before;
    std::printf("Executor module lookup imports=70 retired=1 "
                "charged-through-free=1: %s\n",
                Passed ? "PASS" : "FAIL");
    return Passed;
  }();
  Allocation.Active = false;
  bool Restored = feme::warp::test::setImportSlot(Allocate, SavedAllocate);
  Restored &= feme::warp::test::setImportSlot(Free, SavedFree);
  Restored &= *Allocate == SavedAllocate && *Free == SavedFree;
  std::printf("Executor module storage imports restored=%u: %s\n",
              unsigned(Restored), Good && Restored ? "PASS" : "FAIL");
  return Good && Restored;
}

bool testMetadataStorage() {
  struct Admission {
    unsigned Calls = 0, Releases = 0;
    std::uint64_t Bytes = 0;
    std::int32_t Result = E_ABORT;
  } State;
  FeMeWarpMemoryCallbacks Memory;
  Memory.Context = &State;
  Memory.Reserve = [](void *Context, std::uint64_t Bytes,
                      void **Token) -> std::int32_t {
    auto &S = *static_cast<Admission *>(Context);
    ++S.Calls;
    S.Bytes = Bytes;
    if (S.Result) {
      *Token = nullptr;
      return S.Result;
    }
    const auto &Native = feme::probe::getWarpMemoryCallbacks();
    return Native.Reserve(Native.Context, Bytes, Token);
  };
  Memory.Release = [](void *Context, void *Token) {
    ++static_cast<Admission *>(Context)->Releases;
    const auto &Native = feme::probe::getWarpMemoryCallbacks();
    Native.Release(Native.Context, Token);
  };
  UINT64 CallbackLimit = 0, CallbackBefore = 0, CallbackAfter = 0;
  if (feme::probe::getWarpMemoryBudget(CallbackLimit, CallbackBefore) != S_OK)
    return false;
  bool CallbackGood;
  {
    TransportStorage Storage;
    CallbackGood = Storage.reserve(&Memory, 1) == E_ABORT && State.Calls == 1 &&
                   !State.Releases && !Storage.Data && !Storage.Bytes;
    State.Result = S_OK;
    CallbackGood &= Storage.reserve(&Memory, 1) == S_OK && Storage.Data &&
                    Storage.Bytes == allocationBytes(1) &&
                    State.Bytes == Storage.Bytes && State.Calls == 2 &&
                    !State.Releases;
    // The backing must retain the successful callback identity.
    Memory.Context = nullptr;
    Memory.Release = nullptr;
    CallbackGood &= Storage.release() == S_OK && State.Releases == 1;
  }
  CallbackGood &=
      feme::probe::getWarpMemoryBudget(CallbackLimit, CallbackAfter) == S_OK &&
      CallbackAfter == CallbackBefore;
  std::printf("Transport storage caller-callbacks=1 non-oom=1 identity=1 "
              "rounded=1 retired=1: %s\n",
              CallbackGood ? "PASS" : "FAIL");
  if (!CallbackGood)
    return false;
  auto **Allocate = feme::warp::test::findImportSlot("VirtualAlloc");
  auto **Free = feme::warp::test::findImportSlot("VirtualFree");
  if (!Allocate || !Free) {
    std::fputs("Executor metadata storage imports not found uniquely\n",
               stderr);
    return false;
  }
  auto *SavedAllocate = *Allocate, *SavedFree = *Free;
  OriginalVirtualAlloc =
      reinterpret_cast<decltype(OriginalVirtualAlloc)>(SavedAllocate);
  OriginalVirtualFree =
      reinterpret_cast<decltype(OriginalVirtualFree)>(SavedFree);
  bool Installed = feme::warp::test::setImportSlot(
      Allocate, reinterpret_cast<void *>(&observeVirtualAlloc));
  Installed &= feme::warp::test::setImportSlot(
      Free, reinterpret_cast<void *>(&observeVirtualFree));
  bool Good = Installed && [&] {
    UINT64 Limit = 0, Before = 0, After = 0;
    constexpr SIZE_T Extent = PacketSize + 25;
    auto Bytes = allocationBytes(Extent);
    bool Passed = true;
    for (unsigned Case = 0; Case != 6; ++Case) {
      if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK ||
          Limit - Before <= Bytes)
        return false;
      bool CaseGood = true;
      {
        ExecutableArtifact Artifact;
        Message M;
        M.Reflection.MetadataSize = Case == 2 ? UINT64_MAX : Extent;
        if (Case == 2)
          M.Reflection.RangeCount = 1;
        if (Case == 5)
          M.Reflection.RangeCount = M.Reflection.RequirementCount =
              M.Reflection.StaticHeapIndexCount = 65;
        if (Case == 5) {
          M.Reflection.MetadataSize = 0;
          ReflectionLayout Prefix;
          if (FAILED(reflectionLayout(M.Reflection, Prefix)) ||
              Prefix.Metadata >= PacketSize)
            return false;
          M.Reflection.MetadataSize = PacketSize - Prefix.Metadata;
        }
        auto NameBytes = SIZE_T(M.Reflection.MetadataSize);
        M.Reflection.EntryName = {0, NameBytes - 8};
        M.Reflection.Signature = {NameBytes - 8, 8};
        ReflectionLayout Layout;
        auto LayoutResult = reflectionLayout(M.Reflection, Layout);
        M.Transfer.Operation = Request::MetadataReserve;
        M.Transfer.Size = Case == 2 ? UINT64_MAX : std::uint64_t(Layout.Bytes);
        auto Header = M.Reflection;
        feme::probe::WarpMemoryReservation Fill;
        if (Fill.reserve(Limit - Before - Bytes -
                         sizeof(feme::probe::WarpMemoryReservation) +
                         (Case == 0 ? 1 : 0)) != S_OK)
          return false;
        Allocation = {};
        Allocation.Active = true;
        Allocation.FailAllocate = Case == 1;
        auto Result = Artifact.transfer(M);
        auto Failures = CleanupFailures;
        void *Identity = Artifact.Metadata.Data;
        CaseGood &=
            Case == 2 ? LayoutResult == E_OUTOFMEMORY : LayoutResult == S_OK;
        if (Case < 3) {
          CaseGood &=
              Result == (Case == 1 ? HRESULT_FROM_WIN32(ERROR_NOT_ENOUGH_MEMORY)
                                   : E_OUTOFMEMORY) &&
              !Artifact.Metadata.Data && Artifact.Reflection.Metadata.empty() &&
              !Artifact.MetadataReceived &&
              Allocation.Calls == unsigned(Case == 1) && !Allocation.Frees &&
              !Allocation.FailAllocate;
        } else {
          CaseGood &=
              Result == S_OK && Artifact.Metadata.Bytes == Bytes &&
              Allocation.Calls == 1 && Allocation.AtAllocate == Limit &&
              !Artifact.validReflection() &&
              Artifact.transfer(M) == HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
          M.Reflection = {};
          M.Payload.fill('a');
          for (SIZE_T Offset = 0; Offset < Layout.Bytes;) {
            auto Size = std::min(SIZE_T(PacketSize), Layout.Bytes - Offset);
            M.Payload.fill('a');
            if (Case == 5 && !Offset) {
              std::array<RemoteRange, 65> WireRanges{};
              std::array<RemoteRequirement, 65> Requirements{};
              std::array<std::uint32_t, 65> Indices{};
              for (unsigned I = 0; I < 65; ++I) {
                WireRanges[I] = {I, I + 1, 1, I, 0, 2};
                Requirements[I].Function = {0, 3};
                Requirements[I].Class = 1;
                Requirements[I].Space = I;
                Requirements[I].Register = I + 1;
                Requirements[I].Count = 1;
                Requirements[I].IsRawBuffer = 1;
                Requirements[I].RootBufferAlignment = 4;
                Requirements[I].BufferKind = 0;
                Indices[I] = I + 17;
              }
              std::memcpy(M.Payload.data() + Layout.Ranges, WireRanges.data(),
                          sizeof(WireRanges));
              std::memcpy(M.Payload.data() + Layout.Requirements,
                          Requirements.data(), sizeof(Requirements));
              std::memcpy(M.Payload.data() + Layout.Indices, Indices.data(),
                          sizeof(Indices));
            }
            M.Transfer = {};
            M.Transfer.Operation = Request::MetadataCopy;
            M.Transfer.Offset = Offset + 1;
            M.Transfer.Size = Size;
            CaseGood &=
                Artifact.transfer(M) == HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
            M.Transfer.Offset = Offset;
            M.Transfer.Size = PacketSize + 1;
            CaseGood &=
                Artifact.transfer(M) == HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
            M.Transfer.Size = Size;
            if (Offset + Size == Layout.Bytes) {
              auto At =
                  Layout.Metadata + SIZE_T(Header.Signature.Offset) - Offset;
              llvm::support::endian::write32le(M.Payload.data() + At,
                                               feme::SignatureAbiVersion);
              llvm::support::endian::write32le(M.Payload.data() + At + 4, 0);
            }
            CaseGood &= Artifact.transfer(M) == S_OK;
            Offset += Size;
            CaseGood &= Artifact.validReflection() ==
                        (Case != 5 && Offset == Layout.Bytes);
          }
          M.Transfer.Offset = Layout.Bytes;
          M.Transfer.Size = 1;
          CaseGood &=
              Artifact.transfer(M) == HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
          M.Payload.fill(0xac);
          CaseGood &= Artifact.Reflection.MetadataSize == NameBytes &&
                      Artifact.MetadataReceived == Layout.Bytes &&
                      Artifact.Reflection.Metadata.front() == 'a' &&
                      Artifact.Reflection.Metadata[NameBytes - 9] == 'a' &&
                      Artifact.validReflection() == (Case != 5);
          if (Case == 5) {
            auto &R = Artifact.Reflection;
            R.HeapSize[0] = 65;
            CaseGood &= validComputeReflection(R);
            --R.RequirementCount;
            CaseGood &= !validComputeReflection(R);
            ++R.RequirementCount;
            --R.RangeCount;
            CaseGood &= !validComputeReflection(R);
            ++R.RangeCount;
            --R.MetadataSize;
            CaseGood &= !validComputeReflection(R);
            ++R.MetadataSize;
            std::swap(R.Requirements[0], R.Requirements[1]);
            CaseGood &= !validComputeReflection(R);
            std::swap(R.Requirements[0], R.Requirements[1]);
            std::swap(R.Ranges[0], R.Ranges[1]);
            CaseGood &= !validComputeReflection(R);
            std::swap(R.Ranges[0], R.Ranges[1]);
            R.Ranges.back().HeapBase = 0;
            CaseGood &= !validComputeReflection(R);
            R.Ranges.back().HeapBase = 64;
            R.Ranges.back().Class = 3;
            CaseGood &= !validComputeReflection(R);
            R.Ranges.back().Class = 0;
            R.Ranges.back().Count = R.Requirements.back().Count = UINT32_MAX;
            R.HeapSize[0] = 64;
            CaseGood &= validComputeReflection(R);
            R.Ranges.back().HeapBase = 63;
            CaseGood &= !validComputeReflection(R);
            R.Ranges.back().HeapBase = 64;
            R.Ranges.back().Count = R.Requirements.back().Count = 1;
            R.HeapSize[0] = 65;
            R.Ranges.back().Register = R.Requirements.back().Register =
                UINT32_MAX;
            R.Ranges.back().Count = R.Requirements.back().Count = 2;
            R.HeapSize[0] = 66;
            CaseGood &= !validComputeReflection(R);
            R.Ranges.back().Register = R.Requirements.back().Register =
                UINT32_MAX - 1;
            CaseGood &= validComputeReflection(R);
            R.Ranges.back().Register = R.Requirements.back().Register = 65;
            R.Ranges.back().Count = R.Requirements.back().Count = 1;
            R.HeapSize[0] = 65;
            CaseGood &= validComputeReflection(R) && Allocation.Calls == 1 &&
                        Artifact.validReflection() &&
                        !Artifact.matchesFixtureReflection(M);
            --Artifact.MetadataReceived;
            CaseGood &= !Artifact.validReflection();
            ++Artifact.MetadataReceived;
            CaseGood &= Artifact.validReflection();
            std::printf("Executor reflection admission generic=1 "
                        "fixture-independent=1 incomplete=1: %s\n",
                        CaseGood ? "PASS" : "FAIL");
            std::printf("Executor generic compute reflection rows=65 "
                        "counted=1 heap=1 variable=1 malformed=1: %s\n",
                        CaseGood ? "PASS" : "FAIL");
            Artifact.convertRanges();
            for (unsigned I = 0; I < 65; ++I) {
              const auto &R = Artifact.Reflection.Ranges[I];
              const auto &Q = Artifact.Reflection.Requirements[I];
              const auto &N = Artifact.Ranges[I];
              CaseGood &= R.Space == I && R.Register == I + 1 && R.Count == 1 &&
                          R.HeapBase == I && !R.Class && R.Namespace == 2 &&
                          Q.Function.Offset == 0 && Q.Function.Size == 3 &&
                          Q.Space == I && Q.Register == I + 1 && Q.Class == 1 &&
                          Q.Count == 1 && Q.IsRawBuffer == 1 &&
                          Q.RootBufferAlignment == 4 &&
                          Artifact.Reflection.StaticHeapIndices[I] == I + 17 &&
                          N.Space == I && N.BaseRegister == I + 1 &&
                          N.RangeSize == 1 && N.HeapBase == I &&
                          N.Class == feme::cpu::BoundResourceClass::Buffer &&
                          N.Namespace == feme::cpu::BoundResourceNamespace::UAV;
            }
            CaseGood &= Artifact.validateRootMetadata() &&
                        Artifact.validateBindingMetadata() &&
                        Artifact.Invocations == 0;
            auto &Last = Artifact.Reflection.Requirements.back();
            Last.Register = UINT32_MAX - 1;
            Last.Count = 2;
            Last.RootBufferAlignment = 12;
            Last.BufferKind = 1;
            auto Bindings = Artifact.getBindings();
            FeMeWarpBindingRequirement Output;
            CaseGood &=
                Bindings.getRequirement(64, &Output) == S_OK &&
                Output.StructuredStride == 12 &&
                Output.Register == UINT32_MAX - 1 && Output.Count == 2 &&
                Bindings.validateRootBufferAddress(2, 64, UINT32_MAX, 12) ==
                    S_OK &&
                Bindings.validateRootBufferAddress(2, 64, UINT32_MAX, 16) ==
                    E_INVALIDARG &&
                Bindings.validateRootBufferAddress(2, 64, UINT32_MAX - 2, 16) ==
                    S_OK;
            Last.Class = 2;
            Last.RootBufferAlignment = 256;
            CaseGood &=
                Bindings.validateRootBufferAddress(3, 64, UINT32_MAX, 256) ==
                    S_OK &&
                Bindings.validateRootBufferAddress(3, 64, UINT32_MAX, 128) ==
                    E_INVALIDARG &&
                Bindings.validateRootBufferAddress(4, 64, UINT32_MAX, 256) ==
                    E_INVALIDARG;
            Output.Space = 0x12345678;
            --Output.Size;
            CaseGood &= Bindings.getRequirement(64, &Output) == E_INVALIDARG &&
                        Output.Space == 0x12345678;
            Output.Size = sizeof(Output);
            feme::warp::ComputeBindingRequirementsView Missing{1};
            CaseGood &=
                Missing.getRequirement(0, &Output) == E_INVALIDARG &&
                Missing.validateRoot(nullptr) == E_INVALIDARG &&
                Missing.validateRootBufferAddress(1, 0, 0, 4) == E_INVALIDARG;
            feme::warp::ComputeBindingRequirementsView Empty;
            CaseGood &= Empty.getRequirement(0, &Output) == 1 &&
                        Output.Space == 0x12345678;
            std::printf("Executor counted binding consumer rows=65 "
                        "stride12=1 register-edge=1 cbv=1 invalid=1: %s\n",
                        CaseGood ? "PASS" : "FAIL");
            std::printf("Executor counted reflection rows=65 wire=%zu "
                        "native=%zu calls=0: %s\n",
                        Layout.Bytes,
                        Artifact.Ranges.size() *
                            sizeof(feme::cpu::BoundResourceRange),
                        CaseGood ? "PASS" : "FAIL");
          } else {
            Artifact.Reflection.UsesNativeImageOrSamplerHeap = 2;
            CaseGood &= !Artifact.validReflection();
            Artifact.Reflection.UsesNativeImageOrSamplerHeap = 1;
            M.Bindings = 4;
            CaseGood &= Artifact.validReflection() &&
                        Artifact.matchesFixtureReflection(M);
            auto Desc = Artifact.describeStage(
                M, feme::cpu::ExecutableStage::StorageOwner(nullptr, nullptr));
            CaseGood &= Desc.UsesNativeImageOrSamplerHeap;
            M.Bindings = 0;
            CaseGood &= Artifact.validReflection() &&
                        !Artifact.matchesFixtureReflection(M);
            Artifact.Reflection.UsesNativeImageOrSamplerHeap = 0;
            Artifact.Reflection.EntryName.Offset = UINT64_MAX;
            CaseGood &= !Artifact.validReflection();
            Artifact.Reflection.EntryName = Header.EntryName;
            Artifact.Metadata.Data[Header.Signature.Offset] ^= 1;
            CaseGood &= !Artifact.validReflection();
            Artifact.Metadata.Data[Header.Signature.Offset] ^= 1;
            CaseGood &= Artifact.validReflection();
          }
          Allocation.FailFree = Case == 4;
          Artifact.release();
          CaseGood &= !Artifact.Metadata.Data &&
                      Artifact.Reflection.Metadata.empty() &&
                      Artifact.Ranges.empty() && !Artifact.MetadataExtent &&
                      !Artifact.MetadataReceived && Allocation.Frees == 1 &&
                      Allocation.AtFree[0] == Limit &&
                      CleanupFailures == Failures + unsigned(Case == 4);
          Artifact.release();
          CaseGood &= Allocation.Frees == 1;
          if (Case == 4) {
            CaseGood &= OriginalVirtualFree(Identity, 0, MEM_RELEASE) != FALSE;
            if (CleanupFailures == Failures + 1)
              --CleanupFailures;
          }
        }
        Allocation.Active = false;
        CaseGood &= Allocation.Good && !Allocation.FailFree;
      }
      CaseGood &=
          feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
          After ==
              Before + (Case == 4
                            ? Bytes + sizeof(feme::probe::WarpMemoryReservation)
                            : 0);
      std::printf("Executor metadata bytes case=%u calls=%u frees=%u "
                  "retained=%llu: %s\n",
                  Case, Allocation.Calls, Allocation.Frees,
                  After >= Before ? After - Before : UINT64_MAX,
                  CaseGood ? "PASS" : "FAIL");
      Passed &= CaseGood;
    }
    return Passed;
  }();
  Allocation.Active = false;
  bool Restored = feme::warp::test::setImportSlot(Allocate, SavedAllocate);
  Restored &= feme::warp::test::setImportSlot(Free, SavedFree);
  Restored &= *Allocate == SavedAllocate && *Free == SavedFree;
  std::printf("Executor metadata storage imports restored=%u: %s\n",
              unsigned(Restored), Good && Restored ? "PASS" : "FAIL");
  return Good && Restored;
}

struct CompilerCompletion {
  ArtifactOwner &Owner;
  Message &Reply;
  HRESULT Result, TransportResult;
  DWORD Exit;
  bool TimedOut;
  Request RejectedOperation;
  const JOBOBJECT_EXTENDED_LIMIT_INFORMATION &Limits;
  const JOBOBJECT_BASIC_ACCOUNTING_INFORMATION &Accounting;
  ULONGLONG DeadlineElapsed;
};

// The reply is callback-scoped; only the admitted owner can outlive it.
using CompilerObserver = void (*)(const CompilerCompletion &, void *);

HRESULT
compilerTransactionImpl(const std::uint32_t *Words, std::uint32_t Count,
                        bool DXIL, Control Mode, std::uint32_t Bindings,
                        bool Externals, const FeMeWarpMemoryCallbacks &Memory,
                        feme::warp::CompilerMemoryTransferCallback Transfer,
                        CompilerObserver Observe, void *Context) {
  if (!Words || !Count || Count > MaxWords) {
    std::fputs("Invalid compiler transaction input\n", stderr);
    return E_INVALIDARG;
  }
  const auto Callbacks = Memory;
  if (!Transfer) {
    const auto &Native = feme::probe::getWarpMemoryCallbacks();
    if (Callbacks.Size != Native.Size || Callbacks.Context != Native.Context ||
        Callbacks.Reserve != Native.Reserve ||
        Callbacks.Release != Native.Release) {
      std::fputs(
          "Caller memory requires its matching private transfer adapter\n",
          stderr);
      return E_INVALIDARG;
    }
    Transfer = feme::probe::transferWarpMemory;
  }
  ArtifactOwner Owner;
  auto Result = createArtifact(Owner, Callbacks);
  if (Result)
    return Result;
  auto &Artifact = *Owner;
  feme::warp::CompilerMemoryLease WorkerCharge;
  Result = WorkerCharge.reserve(&Artifact.Memory, WorkerLimit);
  if (Result)
    return Result;
  Handle Job(CreateJobObjectW(nullptr, nullptr));
  if (!Job.Value)
    return nativeFailure("CreateJobObjectW");
  Result = setLimits(Job.Value, WorkerLimit);
  if (Result)
    return Result;
  SIZE_T EnforcedLimit = WorkerLimit;
  SECURITY_ATTRIBUTES Security{sizeof(Security), nullptr, TRUE};
  Transport Shared(&CleanupFailures);
  Result = Shared.initialize(transportBytes(Count), Security, &Artifact.Memory);
  if (Result)
    return Result;
  Handle Ready(CreateEventW(&Security, FALSE, FALSE, nullptr));
  if (!Ready.Value)
    return nativeFailure("Create compiler ready event");
  Handle Go(CreateEventW(&Security, FALSE, FALSE, nullptr));
  if (!Go.Value)
    return nativeFailure("Create compiler go event");
  Handle Done(CreateEventW(&Security, FALSE, FALSE, nullptr));
  if (!Done.Value)
    return nativeFailure("Create compiler done event");
  Handle Null(CreateFileW(L"NUL", GENERIC_READ,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, &Security,
                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  if (Null.Value == INVALID_HANDLE_VALUE)
    return nativeFailure("Create compiler null input");
  Handle Diagnostics;
  if (!DuplicateHandle(GetCurrentProcess(), GetStdHandle(STD_ERROR_HANDLE),
                       GetCurrentProcess(), &Diagnostics.Value, 0, TRUE,
                       DUPLICATE_SAME_ACCESS))
    return nativeFailure("Duplicate worker diagnostic handle");
  auto &M = *new (Shared.Data) Message;
  M.Words = Count;
  M.DXIL = DXIL;
  M.Bindings = Bindings;
  M.Externals = Externals;
  M.Mode = Mode;
  auto *Input = reinterpret_cast<std::uint32_t *>(&M + 1);
  std::memcpy(Input, Words, SIZE_T(Count) * 4);
  auto *Tail = reinterpret_cast<unsigned char *>(Input + Count);
  std::memcpy(Tail, Guard.data(), Guard.size());
  Attributes Attr(&CleanupFailures);
  Result = Attr.initialize(&Artifact.Memory);
  if (Result)
    return Result;
  HANDLE Handles[]{Shared.Mapping, Ready.Value, Go.Value,
                   Done.Value,     Null.Value,  Diagnostics.Value};
  if (!UpdateProcThreadAttribute(Attr.Data, 0,
                                 PROC_THREAD_ATTRIBUTE_HANDLE_LIST, Handles,
                                 sizeof(Handles), nullptr, nullptr) ||
      !UpdateProcThreadAttribute(Attr.Data, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST,
                                 &Job.Value, sizeof(Job.Value), nullptr,
                                 nullptr))
    return nativeFailure("Set creation-time job and handle list");

  wchar_t Path[32768], Command[32768];
  Result = workerPath(Path, DWORD(std::size(Path)));
  if (Result)
    return Result;
  if (swprintf_s(Command, L"\"%s\" --worker %llu %llu %llu %llu", Path,
                 static_cast<unsigned long long>(
                     reinterpret_cast<ULONG_PTR>(Shared.Mapping)),
                 static_cast<unsigned long long>(
                     reinterpret_cast<ULONG_PTR>(Ready.Value)),
                 static_cast<unsigned long long>(
                     reinterpret_cast<ULONG_PTR>(Go.Value)),
                 static_cast<unsigned long long>(
                     reinterpret_cast<ULONG_PTR>(Done.Value))) < 0)
    return imageFailure("Format worker command");
  StartupImage Image(Artifact.Memory, Transfer);
  Result = Image.initialize(Path);
  if (Result)
    return Result;
  STARTUPINFOEXW Startup{};
  Startup.StartupInfo.cb = sizeof(Startup);
  Startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  Startup.StartupInfo.hStdInput = Null.Value;
  Startup.StartupInfo.hStdOutput = Diagnostics.Value;
  Startup.StartupInfo.hStdError = Diagnostics.Value;
  Startup.lpAttributeList = Attr.Data;
  PROCESS_INFORMATION Info{};
  if (!CreateProcessW(Path, Command, nullptr, nullptr, TRUE,
                      CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT |
                          CREATE_NO_WINDOW,
                      nullptr, nullptr, &Startup.StartupInfo, &Info))
    return nativeFailure("CreateProcessW compiler worker");
  Child Process(Job.Value, Info, std::move(WorkerCharge), Shared, Image);
  Result = verifyStartup(Info, Image);
  if (Result)
    return Result;
  BOOL InJob = FALSE;
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION Observed{};
  if (!IsProcessInJob(Process.Process.Value, Job.Value, &InJob))
    return nativeFailure("Read compiler creation-time job");
  if (!QueryInformationJobObject(Job.Value, JobObjectExtendedLimitInformation,
                                 &Observed, sizeof(Observed), nullptr))
    return nativeFailure("Read compiler creation-time limits");
  if (!InJob || Observed.ProcessMemoryLimit != WorkerLimit ||
      Observed.JobMemoryLimit != WorkerLimit ||
      (Observed.BasicLimitInformation.LimitFlags & WorkerLimitFlags) !=
          WorkerLimitFlags ||
      Observed.BasicLimitInformation.ActiveProcessLimit != 1)
    return imageFailure("Verify creation-time memory limits");
  if (ResumeThread(Process.Thread.Value) == DWORD(-1))
    return nativeFailure("ResumeThread");
  HANDLE ReadyOrExit[]{Ready.Value, Process.Process.Value};
  auto ReadyWait = WaitForMultipleObjects(2, ReadyOrExit, FALSE, 30000);
  if (ReadyWait == WAIT_FAILED)
    return nativeFailure("Wait for loaded compiler");
  if (ReadyWait == WAIT_TIMEOUT) {
    std::fputs("Compiler initialization deadline exceeded\n", stderr);
    return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
  }
  if (ReadyWait != WAIT_OBJECT_0) {
    std::fputs("Compiler exited before initialization\n", stderr);
    return E_FAIL;
  }
  if (M.Started != 1 || M.Initialized != 1)
    return imageFailure("Invalid initialized compiler reply");
  Result = verifyLoader(Process.Process.Value, Image);
  if (Result)
    return Result;
  struct {
    DWORD NumberOfAssignedProcesses = 0, NumberOfProcessIdsInList = 0;
    ULONG_PTR ProcessIdList[8]{};
  } Members;
  if (!QueryInformationJobObject(Job.Value, JobObjectBasicProcessIdList,
                                 &Members, sizeof(Members), nullptr))
    return nativeFailure("Read compiler job membership");
  if (Members.NumberOfAssignedProcesses != 1 ||
      Members.NumberOfProcessIdsInList != 1 ||
      Members.ProcessIdList[0] != Info.dwProcessId) {
    std::printf("Job membership expected=%lu assigned=%lu listed=%lu "
                "first=%llu second=%llu flags=%lx process-limit=%lu\n",
                Info.dwProcessId, Members.NumberOfAssignedProcesses,
                Members.NumberOfProcessIdsInList,
                static_cast<unsigned long long>(Members.ProcessIdList[0]),
                static_cast<unsigned long long>(Members.ProcessIdList[1]),
                Observed.BasicLimitInformation.LimitFlags,
                Observed.BasicLimitInformation.ActiveProcessLimit);
    return imageFailure("Verify sole live compiler worker");
  }
  if (Mode == Control::TightCompile) {
    PROCESS_MEMORY_COUNTERS_EX Memory{};
    Memory.cb = sizeof(Memory);
    SYSTEM_INFO System{};
    GetSystemInfo(&System);
    if (!GetProcessMemoryInfo(
            Process.Process.Value,
            reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&Memory),
            sizeof(Memory)))
      return nativeFailure("Read ready-worker private commit");
    EnforcedLimit = (Memory.PrivateUsage + 65536 + System.dwPageSize - 1) /
                    System.dwPageSize * System.dwPageSize;
    M.Limit = EnforcedLimit;
    if (EnforcedLimit >= WorkerLimit)
      return imageFailure("Invalid tight compiler limit");
    Result = setLimits(Job.Value, EnforcedLimit);
    if (Result)
      return Result;
  }
  if (!SetEvent(Go.Value))
    return nativeFailure("Release compiler worker");
  bool TimedOut = false;
  ULONGLONG DeadlineElapsed = 0;
  HRESULT TransportResult = S_OK;
  Request RejectedOperation = Request::None;
  if (Mode != Control::Calibrate && Mode != Control::Exit) {
    HANDLE DoneOrExit[]{Done.Value, Process.Process.Value};
    DWORD Wait;
    auto Started = GetTickCount64();
    DWORD Timeout = Mode == Control::Timeout ? 1000 : 30000;
    for (;;) {
      auto Elapsed = GetTickCount64() - Started;
      Wait = Elapsed >= Timeout
                 ? WAIT_TIMEOUT
                 : WaitForMultipleObjects(2, DoneOrExit, FALSE,
                                          Timeout - DWORD(Elapsed));
      if (Wait != WAIT_OBJECT_0 || M.Returned ||
          (!transportsCode(Mode) && Mode != Control::Timeout))
        break;
      auto TransferStatus = Artifact.transfer(M);
      if (FAILED(TransferStatus)) {
        std::fprintf(stderr,
                     "Compiler transfer rejected: op=%u section=%u "
                     "size=%llu offset=%llu address=%llx result=0x%08x\n",
                     unsigned(M.Transfer.Operation), M.Transfer.Section,
                     static_cast<unsigned long long>(M.Transfer.Size),
                     static_cast<unsigned long long>(M.Transfer.Offset),
                     static_cast<unsigned long long>(M.Transfer.Address),
                     unsigned(TransferStatus));
        for (unsigned I = 0; I < Artifact.Count; ++I) {
          const auto &S = Artifact.Sections[I];
          std::fprintf(stderr,
                       "  section=%u kind=%u offset=%zu size=%zu logical=%zu "
                       "received=%zu described=%u finalized=%u registered=%u\n",
                       I, unsigned(S.Kind), S.Offset, S.Size, S.LogicalSize,
                       S.Received, unsigned(S.Described), unsigned(S.Finalized),
                       unsigned(S.Registered));
        }
        if (SUCCEEDED(TransportResult)) {
          TransportResult = TransferStatus;
          RejectedOperation = M.Transfer.Operation;
        }
      }
      M.Transfer.Result = TransferStatus;
      if (!SetEvent(Go.Value))
        return nativeFailure("Reply to compiler transfer");
    }
    if (Wait == WAIT_OBJECT_0) {
      if (M.Returned != 1 ||
          (M.Result == S_OK &&
           (M.StageAlive != 1 ||
            !validCompilerComputeInfo(M.Info, feme::cpu::ArtifactAbiVersion,
                                      4)))) {
        std::fputs("Invalid compiler compute reply\n", stderr);
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
      }
      if (transportsCode(Mode) && M.Result == S_OK && TransportResult == S_OK &&
          !Artifact.valid(M))
        TransportResult = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
      if (!SetEvent(Go.Value))
        return nativeFailure("Release retained compiled stage");
    } else if (Wait == WAIT_TIMEOUT) {
      TimedOut = true;
      if (!TerminateJobObject(Job.Value, ERROR_TIMEOUT))
        return nativeFailure("Terminate timed-out compiler job");
      DeadlineElapsed = GetTickCount64() - Started;
    } else if (Wait == WAIT_FAILED) {
      return nativeFailure("Wait for compiler result");
    } else if (Wait != WAIT_OBJECT_0 + 1) {
      return imageFailure("Unexpected compiler result wait");
    }
  }
  auto Joined = WaitForSingleObject(Process.Process.Value, 30000);
  if (Joined == WAIT_FAILED)
    return nativeFailure("Join compiler worker");
  if (Joined != WAIT_OBJECT_0) {
    std::fputs("Compiler join deadline exceeded\n", stderr);
    return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
  }
  Process.Joined = true;
  DWORD Exit = 0;
  if (!GetExitCodeProcess(Process.Process.Value, &Exit) ||
      !QueryInformationJobObject(Job.Value, JobObjectExtendedLimitInformation,
                                 &Observed, sizeof(Observed), nullptr))
    return nativeFailure("Read compiler exit and peak");
  JOBOBJECT_BASIC_ACCOUNTING_INFORMATION Accounting{};
  if (!feme::warp::test::waitForJobRetirement(Job.Value, Accounting))
    return E_FAIL;
  bool Good = Accounting.TotalProcesses == 1 && !Accounting.ActiveProcesses &&
              Observed.ProcessMemoryLimit == EnforcedLimit &&
              Observed.JobMemoryLimit == EnforcedLimit &&
              (Observed.BasicLimitInformation.LimitFlags & WorkerLimitFlags) ==
                  WorkerLimitFlags &&
              Observed.PeakProcessMemoryUsed &&
              Observed.PeakProcessMemoryUsed <= WorkerLimit &&
              Observed.PeakJobMemoryUsed &&
              Observed.PeakJobMemoryUsed <= WorkerLimit &&
              M.Signature == Magic && M.Version == ProtocolVersion &&
              M.Words == Count && M.Mode == Mode && M.DXIL == unsigned(DXIL) &&
              M.Limit == EnforcedLimit && M.Bindings == unsigned(Bindings) &&
              M.Externals == unsigned(Externals) &&
              std::memcmp(Input, Words, SIZE_T(Count) * 4) == 0 &&
              std::memcmp(Tail, Guard.data(), Guard.size()) == 0 &&
              Artifact.guardsIntact();
  std::printf(
      "Job detail total=%lu signature=%x words=%u/%u input=%d guard=%d "
      "calibration=%ld error=%lu stage=%u group=%u,%u,%u destroyed=%ld\n",
      Accounting.TotalProcesses, M.Signature, M.Words, Count,
      std::memcmp(Input, Words, SIZE_T(Count) * 4),
      std::memcmp(Tail, Guard.data(), Guard.size()), M.Calibration, M.Error,
      M.Info.Stage, M.Info.GroupSize[0], M.Info.GroupSize[1],
      M.Info.GroupSize[2], M.Destroyed);
  if (!Good)
    return imageFailure("Invalid retired compiler transaction");
  Result = compilerExitResult(M, Exit, TimedOut, TransportResult);
  if (Result == S_OK && M.Returned &&
      (M.Entered != 1 || M.Destroyed != 1 || M.StageAlive != 1 ||
       !validCompilerComputeInfo(M.Info, feme::cpu::ArtifactAbiVersion, 4) ||
       (transportsCode(Mode) && !Artifact.valid(M))))
    Result = imageFailure("Invalid final compiler artifact");
  if (Observe)
    Observe({Owner, M, Result, TransportResult, Exit, TimedOut,
             RejectedOperation, Observed, Accounting, DeadlineElapsed},
            Context);
  return Result;
}

HRESULT compilerTransaction(const std::uint32_t *Words, std::uint32_t Count,
                            bool DXIL, Control Mode, std::uint32_t Bindings,
                            bool Externals,
                            const FeMeWarpMemoryCallbacks &Memory,
                            feme::warp::CompilerMemoryTransferCallback Transfer,
                            CompilerObserver Observe = nullptr,
                            void *Context = nullptr) {
  auto Failures = CleanupFailures;
  auto Result =
      compilerTransactionImpl(Words, Count, DXIL, Mode, Bindings, Externals,
                              Memory, Transfer, Observe, Context);
  return Result == S_OK && CleanupFailures != Failures ? E_FAIL : Result;
}

struct FixtureCompletion {
  std::optional<unsigned> OwnedCase;
  bool Called = false, Good = false;
  HRESULT Result = E_PENDING;
};

void checkCompilerFixture(const CompilerCompletion &Completion, void *Context) {
  auto &State = *static_cast<FixtureCompletion *>(Context);
  State.Called = true;
  State.Result = Completion.Result;
  auto &Owner = Completion.Owner;
  auto &Artifact = *Owner;
  auto &M = Completion.Reply;
  auto Mode = M.Mode;
  auto &OwnedCase = State.OwnedCase;
  auto Result = Completion.Result;
  auto TransportResult = Completion.TransportResult;
  auto Exit = Completion.Exit;
  auto TimedOut = Completion.TimedOut;
  auto RejectedOperation = Completion.RejectedOperation;
  const auto &Observed = Completion.Limits;
  const auto &Accounting = Completion.Accounting;
  bool Good = !M.Returned || M.Result != S_OK ||
              matchesFixtureGroupSize(M.Info, M.Bindings);
  if (Mode == Control::Timeout) {
    bool Active = Artifact.Transfers && Artifact.ImportCount;
    std::printf("Compiler active-transport deadline requests=%llu "
                "elapsed=%llu: %s\n",
                Artifact.Transfers, Completion.DeadlineElapsed,
                Active ? "PASS" : "FAIL");
    Good &= Active;
  }
  if (Mode == Control::Calibrate)
    Good &= !Exit && M.Calibration && M.Result == S_OK && !M.Entered;
  else if (Mode == Control::Compile)
    Good &= Result == S_OK && M.Entered && M.Destroyed && !M.MemoryFailure;
  else if (Mode == Control::TightCompile)
    Good &= Result == E_OUTOFMEMORY && M.Entered &&
            (M.MemoryFailure || (M.Returned && M.Destroyed && !M.StageAlive));
  else if (Mode == Control::Exit)
    Good &= Result == E_FAIL && Exit == WorkerFailure && !M.MemoryFailure;
  else if (Mode == Control::InvalidProgram)
    Good &= Result == E_INVALIDARG && M.Entered && M.Returned && M.Destroyed &&
            !M.StageAlive && !M.MemoryFailure;
  else if (Mode == Control::Relocate) {
    Good = Good && Result == S_OK && TransportResult == S_OK && M.Entered &&
           M.Returned && M.Destroyed && !M.MemoryFailure &&
           (!M.Externals || Artifact.ImportCount);
    if (Good)
      Good = OwnedCase ? invokeOwnedRuntime(Owner, M, *OwnedCase)
                       : Artifact.invoke(M) && Artifact.guardsIntact() &&
                             Artifact.retireStage(M);
  } else if (Mode == Control::MissingSymbol ||
             Mode == Control::BadSymbolPacket) {
    Good &= FAILED(M.Result) && M.Result != E_OUTOFMEMORY && !Exit &&
            M.Entered && M.Returned && M.Destroyed && !M.StageAlive &&
            !M.MemoryFailure && !Artifact.Invocations;
    if (Mode == Control::MissingSymbol)
      Good &= Result == E_FAIL && TransportResult == S_OK &&
              Artifact.MissingSymbols && !Artifact.ImportCount;
    else
      Good &= Result == HRESULT_FROM_WIN32(ERROR_INVALID_DATA) &&
              RejectedOperation == Request::Symbol && !Artifact.ImportCount;
    std::printf("External rejection mode=%u missing=%u op=%u calls=%u "
                "guards=%u: %s\n",
                unsigned(Mode), Artifact.MissingSymbols,
                unsigned(RejectedOperation), Artifact.Invocations,
                unsigned(Artifact.guardsIntact()), Good ? "PASS" : "FAIL");
  } else if (Mode == Control::BadPacket || Mode == Control::BadEntry ||
             Mode == Control::BadMetadata || Mode == Control::BadReflection ||
             Mode == Control::BadOriginalRequirement ||
             Mode == Control::BadMetadataSpan ||
             Mode == Control::BadSignatureVersion ||
             Mode == Control::BadSignatureCount) {
    Good &= Result == HRESULT_FROM_WIN32(ERROR_INVALID_DATA) && M.Entered &&
            M.Returned && M.Destroyed && !M.MemoryFailure &&
            !Artifact.Invocations && !Artifact.valid(M);
    if (Mode == Control::BadEntry || Mode == Control::BadReflection ||
        Mode == Control::BadOriginalRequirement ||
        Mode == Control::BadMetadataSpan ||
        Mode == Control::BadSignatureVersion ||
        Mode == Control::BadSignatureCount)
      Good &= M.Result == S_OK && M.StageAlive &&
              RejectedOperation == Request::None;
    else
      Good &=
          FAILED(M.Result) && !M.StageAlive &&
          RejectedOperation ==
              (Mode == Control::BadPacket ? Request::Copy : Request::Describe);
    std::printf("Transport rejection mode=%u native=0x%08x op=%u calls=%u "
                "guards=%u: %s\n",
                unsigned(Mode), unsigned(M.Result), unsigned(RejectedOperation),
                Artifact.Invocations, unsigned(Artifact.guardsIntact()),
                Good ? "PASS" : "FAIL");
  } else if (Mode == Control::MixedAdmission)
    Good &= Result == E_INVALIDARG && M.Entered && M.Returned && M.Destroyed &&
            !M.StageAlive && !M.MemoryFailure && !M.AdmissionCalls &&
            !Artifact.Count;
  else
    Good &= Result == HRESULT_FROM_WIN32(ERROR_TIMEOUT) && TimedOut;
  std::printf(
      "Compiler job mode=%u result=0x%08x exit=0x%08lx limit=%zu peak=%zu "
      "job-peak=%zu "
      "entered=%ld returned=%ld allocation-failure=%ld active=%lu: %s\n",
      unsigned(Mode), unsigned(Result), Exit, M.Limit,
      Observed.PeakProcessMemoryUsed, Observed.PeakJobMemoryUsed, M.Entered,
      M.Returned, M.MemoryFailure, Accounting.ActiveProcesses,
      Good ? "PASS" : "FAIL");
  State.Good = Good;
}

bool run(const std::uint32_t *Words, std::uint32_t Count, bool DXIL,
         Control Mode, std::uint32_t Bindings, bool Externals,
         std::optional<unsigned> OwnedCase = std::nullopt,
         const FeMeWarpMemoryCallbacks &Memory =
             feme::probe::getWarpMemoryCallbacks(),
         feme::warp::CompilerMemoryTransferCallback Transfer = nullptr) {
  FixtureCompletion State{OwnedCase};
  auto Result =
      compilerTransaction(Words, Count, DXIL, Mode, Bindings, Externals, Memory,
                          Transfer, checkCompilerFixture, &State);
  return State.Called && State.Good && Result == State.Result;
}

decltype(&CreateProcessW) OriginalCreateProcess = nullptr;
struct ProcessCreationObservation {
  bool Active = false, Good = true, Fail = false, Capture = false;
  unsigned Calls = 0, Created = 0;
  UINT64 Charged = 0;
  HANDLE Captured = nullptr;
} Creation;

BOOL WINAPI observeCreateProcess(LPCWSTR Application, LPWSTR Command,
                                 LPSECURITY_ATTRIBUTES ProcessSecurity,
                                 LPSECURITY_ATTRIBUTES ThreadSecurity,
                                 BOOL Inherit, DWORD Flags, LPVOID Environment,
                                 LPCWSTR Directory, LPSTARTUPINFOW Startup,
                                 LPPROCESS_INFORMATION Info) {
  if (Creation.Active) {
    ++Creation.Calls;
    UINT64 Limit = 0;
    Creation.Good &=
        feme::probe::getWarpMemoryBudget(Limit, Creation.Charged) == S_OK;
    if (std::exchange(Creation.Fail, false)) {
      SetLastError(ERROR_ACCESS_DENIED);
      return FALSE;
    }
  }
  BOOL Result = OriginalCreateProcess(Application, Command, ProcessSecurity,
                                      ThreadSecurity, Inherit, Flags,
                                      Environment, Directory, Startup, Info);
  if (Creation.Active && Result) {
    ++Creation.Created;
    if (Creation.Capture &&
        !DuplicateHandle(GetCurrentProcess(), Info->hProcess,
                         GetCurrentProcess(), &Creation.Captured, 0, FALSE,
                         DUPLICATE_SAME_ACCESS)) {
      error("Capture worker failure-control process");
      Creation.Good = false;
    }
  }
  return Result;
}

decltype(&WaitForSingleObject) OriginalWait = nullptr;
unsigned FailJoins = 0;
DWORD WINAPI failWorkerJoin(HANDLE Object, DWORD Timeout) {
  if (FailJoins) {
    --FailJoins;
    SetLastError(ERROR_INVALID_HANDLE);
    return WAIT_FAILED;
  }
  return OriginalWait(Object, Timeout);
}

bool testWorkerJoinFailure(const std::uint32_t *Words, std::uint32_t Count,
                           bool DXIL, std::uint32_t Bindings, bool Externals) {
  UINT64 Limit = 0, Before = 0, After = 0;
  if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
    return false;
  auto **Slot = feme::warp::test::findImportSlot("WaitForSingleObject");
  if (!Slot) {
    std::fputs("Worker join import not found uniquely\n", stderr);
    return false;
  }
  auto *Saved = *Slot;
  OriginalWait = reinterpret_cast<decltype(OriginalWait)>(Saved);
  bool Installed = feme::warp::test::setImportSlot(
      Slot, reinterpret_cast<void *>(&failWorkerJoin));
  auto Failures = CleanupFailures;
  Creation = {};
  Creation.Active = Creation.Capture = true;
  FailJoins = 2;
  bool Ran = Installed &&
             run(Words, Count, DXIL, Control::Calibrate, Bindings, Externals);
  Creation.Active = false;
  Handle Captured(Creation.Captured);
  Creation.Captured = nullptr;
  bool Restored = feme::warp::test::setImportSlot(Slot, Saved);
  Restored &= *Slot == Saved;
  bool Joined =
      Captured.Value && OriginalWait(Captured.Value, 30000) == WAIT_OBJECT_0;
  if (Captured.Value) {
    Joined &= CloseHandle(Captured.Value) != FALSE;
    Captured.Value = nullptr;
  }
  wchar_t Path[32768];
  if (workerPath(Path, DWORD(std::size(Path))))
    return false;
  bool Pinned = false;
  {
    Handle Writer(
        CreateFileW(Path, GENERIC_WRITE | DELETE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    Pinned = Writer.Value == INVALID_HANDLE_VALUE &&
             GetLastError() == ERROR_SHARING_VIOLATION;
  }
  bool ExpectedFailures = CleanupFailures == Failures + 2;
  bool Good = Installed && !Ran && Restored && Joined && Pinned && !FailJoins &&
              ExpectedFailures && Creation.Good && Creation.Created == 1 &&
              feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
              After == Before + WorkerChargeBytes +
                           transportChargeBytes(Count) + startupChargeBytes();
  if (ExpectedFailures)
    CleanupFailures -= 2;
  std::printf("Worker failed-join retained=%zu joined-after-close=%u "
              "import-restored=%u: %s\n",
              WorkerChargeBytes, unsigned(Joined), unsigned(Restored),
              Good ? "PASS" : "FAIL");
  std::printf("Worker failed-join transport-retained=%zu: %s\n",
              transportChargeBytes(Count), Good ? "PASS" : "FAIL");
  std::printf("Worker failed-join startup-retained=%zu: %s\n",
              startupChargeBytes(), Good ? "PASS" : "FAIL");
  std::printf("Worker failed-join startup-pin-retained=%u: %s\n",
              unsigned(Pinned), Good ? "PASS" : "FAIL");
  return Good;
}

bool testWorkerAdmission(const std::uint32_t *Words, std::uint32_t Count,
                         bool DXIL, std::uint32_t Bindings, bool Externals) {
  UINT64 Limit = 0, Before = 0, After = 0;
  if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
    return false;
  auto Remaining = artifactOwnerChargeBytes() + WorkerChargeBytes - 1;
  if (Limit <= Before || Remaining >= Limit - Before) {
    std::fputs("Insufficient allowance for worker admission control\n", stderr);
    return false;
  }
  bool Good = false;
  {
    feme::probe::WarpMemoryReservation Fill;
    if (Fill.reserve(Limit - Before - Remaining) != S_OK)
      return false;
    Creation = {};
    Creation.Active = true;
    auto Result = compilerTransaction(
        Words, Count, DXIL, Control::Calibrate, Bindings, Externals,
        feme::probe::getWarpMemoryCallbacks(), nullptr);
    Creation.Active = false;
    Good = Result == E_OUTOFMEMORY && Creation.Good && !Creation.Calls &&
           !Creation.Created &&
           feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
           After == Limit - Remaining;
  }
  Good &=
      feme::probe::getWarpMemoryBudget(Limit, After) == S_OK && After == Before;
  std::printf("Worker private-commit admission cap=%zu denied-created=%u "
              "rollback=1: %s\n",
              WorkerLimit, Creation.Created, Good ? "PASS" : "FAIL");
  Creation = {};
  Creation.Active = Creation.Fail = true;
  auto Result = compilerTransaction(
      Words, Count, DXIL, Control::Calibrate, Bindings, Externals,
      feme::probe::getWarpMemoryCallbacks(), nullptr);
  Creation.Active = false;
  Good &=
      Result == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED) && Creation.Good &&
      Creation.Calls == 1 && !Creation.Created && !Creation.Fail &&
      Creation.Charged == Before + artifactOwnerChargeBytes() +
                              WorkerChargeBytes + transportChargeBytes(Count) +
                              attributeChargeBytes() + startupChargeBytes() &&
      feme::probe::getWarpMemoryBudget(Limit, After) == S_OK && After == Before;
  std::printf("Worker native creation failure rollback=1: %s\n",
              Good ? "PASS" : "FAIL");
  return Good;
}

bool testWorkerCallbacks(const std::uint32_t *Words, std::uint32_t Count,
                         bool DXIL, std::uint32_t Bindings, bool Externals) {
  struct Admission {
    unsigned Calls = 0, Releases = 0, Deny = 0;
    std::uint64_t LastBytes = 0;
    bool Good = true;
    FeMeWarpMemoryCallbacks *Source = nullptr;
    void *Window = nullptr;
    std::array<std::uint64_t, 4> Bytes{};
    FeMeWarpMemoryCallbacks callbacks() {
      FeMeWarpMemoryCallbacks Memory;
      Memory.Context = this;
      Memory.Reserve = [](void *Context, std::uint64_t Bytes,
                          void **Token) -> std::int32_t {
        auto &S = *static_cast<Admission *>(Context);
        ++S.Calls;
        S.LastBytes = Bytes;
        if (S.Calls <= S.Bytes.size())
          S.Bytes[S.Calls - 1] = Bytes;
        if (S.Calls == S.Deny) {
          *Token = nullptr;
          return E_ABORT;
        }
        const auto &Native = feme::probe::getWarpMemoryCallbacks();
        auto Result = Native.Reserve(Native.Context, Bytes, Token);
        if (!Result && Bytes == WorkerLimit)
          S.Window = *Token;
        if (S.Calls == 1) {
          S.Source->Context = nullptr;
          S.Source->Reserve = nullptr;
          S.Source->Release = nullptr;
        }
        return Result;
      };
      Memory.Release = [](void *Context, void *Token) {
        auto &S = *static_cast<Admission *>(Context);
        ++S.Releases;
        if (Token == S.Window && !S.Deny)
          S.Good &= Creation.Captured &&
                    WaitForSingleObject(Creation.Captured, 0) == WAIT_OBJECT_0;
        const auto &Native = feme::probe::getWarpMemoryCallbacks();
        Native.Release(Native.Context, Token);
      };
      return Memory;
    }
  };
  UINT64 Limit = 0, Before = 0, After = 0;
  if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
    return false;
  Admission Unpaired;
  auto UnpairedMemory = Unpaired.callbacks();
  Unpaired.Source = &UnpairedMemory;
  Creation = {};
  Creation.Active = true;
  bool Good =
      compilerTransaction(Words, Count, DXIL, Control::Calibrate, Bindings,
                          Externals, UnpairedMemory, nullptr) == E_INVALIDARG &&
      !Unpaired.Calls && !Unpaired.Releases && !Creation.Calls;
  Creation.Active = false;
  unsigned StartupAdmission = 0;
  for (unsigned Case : {0, 2, 3, 4, 5, 6, 1}) {
    auto Deny = Case == 1 ? StartupAdmission : (Case == 6 ? 1 : Case);
    Admission State;
    State.Deny = Deny;
    auto Memory = State.callbacks();
    State.Source = &Memory;
    Creation = {};
    Creation.Active = true;
    Creation.Capture = !Deny;
    auto Result =
        compilerTransaction(Words, Count, DXIL, Control::Calibrate, Bindings,
                            Externals, Memory, feme::probe::transferWarpMemory);
    Creation.Active = false;
    Handle Captured(Creation.Captured);
    Creation.Captured = nullptr;
    auto Calls = Deny ? Deny : State.Calls;
    bool Snapshot =
        Deny == 1 ? Memory.Context == &State && Memory.Reserve && Memory.Release
                  : !Memory.Context && !Memory.Reserve && !Memory.Release;
    Good &= Result == (Deny ? E_ABORT : S_OK) && State.Good &&
            State.Calls == Calls &&
            State.Releases == Calls - unsigned(Deny != 0) && Snapshot &&
            Creation.Good && Creation.Calls == unsigned(!Deny) &&
            Creation.Created == unsigned(!Deny) &&
            feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
            After == Before;
    std::array<std::uint64_t, 4> Expected{artifactOwnerBytes(), WorkerLimit,
                                          transportBytes(Count),
                                          attributeBytes()};
    for (unsigned I = 0; I < Calls && I < Expected.size(); ++I)
      Good &= State.Bytes[I] == Expected[I];
    if (!Deny) {
      StartupAdmission = State.Calls;
      Good &= State.Calls > 5 && State.LastBytes == startupBytes() &&
              Creation.Charged ==
                  Before + artifactOwnerChargeBytes() + WorkerChargeBytes +
                      transportChargeBytes(Count) + attributeChargeBytes() +
                      startupChargeBytes();
    }
    if (Case == 1)
      Good &= StartupAdmission > 5 && State.LastBytes == startupBytes();
  }
  std::printf("Worker caller-callbacks=1 non-oom=1 snapshot=1 window=1 "
              "transport=1 attributes=1 startup=1 inspection=1 adapter=1 "
              "joined=1 retired=1: %s\n",
              Good ? "PASS" : "FAIL");
  return Good;
}

bool testStartupAdmission(const std::uint32_t *Words, std::uint32_t Count,
                          bool DXIL, std::uint32_t Bindings, bool Externals) {
  UINT64 Limit = 0, Before = 0, After = 0;
  auto Bytes = startupBytes();
  auto ChargedBytes = startupChargeBytes();
  if (!Bytes || feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
    return false;
  auto Remaining = artifactOwnerChargeBytes() + WorkerChargeBytes +
                   transportChargeBytes(Count) + attributeChargeBytes() +
                   ChargedBytes - 1;
  if (Limit <= Before || Remaining >= Limit - Before) {
    std::fputs("Insufficient allowance for startup admission control\n",
               stderr);
    return false;
  }
  bool Good = false;
  {
    feme::probe::WarpMemoryReservation Fill;
    if (Fill.reserve(Limit - Before - Remaining) != S_OK)
      return false;
    Creation = {};
    Creation.Active = true;
    bool Ran = run(Words, Count, DXIL, Control::Calibrate, Bindings, Externals);
    Creation.Active = false;
    Good = !Ran && Creation.Good && !Creation.Calls && !Creation.Created &&
           feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
           After == Limit - Remaining;
  }
  Good &=
      feme::probe::getWarpMemoryBudget(Limit, After) == S_OK && After == Before;
  wchar_t Path[32768];
  if (workerPath(Path, DWORD(std::size(Path))))
    return false;
  {
    StartupImage Image;
    if (Image.initialize(Path))
      return false;
    Handle Writer(
        CreateFileW(Path, GENERIC_WRITE | DELETE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    Good &= Writer.Value == INVALID_HANDLE_VALUE &&
            GetLastError() == ERROR_SHARING_VIOLATION &&
            feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
            After == Before + ChargedBytes;
  }
  Good &=
      feme::probe::getWarpMemoryBudget(Limit, After) == S_OK && After == Before;
  std::printf("Worker startup admission bytes=%zu denied-created=0 "
              "immutable-file=1 rollback=1: %s\n",
              Bytes, Good ? "PASS" : "FAIL");
  return Good;
}

decltype(&CloseHandle) OriginalStartupClose = nullptr;
struct StartupCloseObservation {
  HANDLE File = INVALID_HANDLE_VALUE;
  bool Good = true, Fail = false;
  unsigned Calls = 0;
  UINT64 Charged = 0;
} StartupClose;

BOOL WINAPI observeStartupClose(HANDLE Object) {
  if (Object == StartupClose.File) {
    UINT64 Limit = 0;
    ++StartupClose.Calls;
    StartupClose.Good &=
        feme::probe::getWarpMemoryBudget(Limit, StartupClose.Charged) == S_OK;
    if (std::exchange(StartupClose.Fail, false)) {
      SetLastError(ERROR_ACCESS_DENIED);
      return FALSE;
    }
  }
  return OriginalStartupClose(Object);
}

bool testStartupCleanup() {
  auto **Slot = feme::warp::test::findImportSlot("CloseHandle");
  if (!Slot) {
    std::fputs("Startup close import not found uniquely\n", stderr);
    return false;
  }
  auto *Saved = *Slot;
  OriginalStartupClose =
      reinterpret_cast<decltype(OriginalStartupClose)>(Saved);
  if (!feme::warp::test::setImportSlot(
          Slot, reinterpret_cast<void *>(&observeStartupClose)))
    return false;
  bool Good = [&]() {
    wchar_t Path[32768];
    UINT64 Limit = 0, Before = 0, After = 0;
    auto Bytes = startupChargeBytes();
    if (!Bytes || workerPath(Path, DWORD(std::size(Path))) ||
        feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
      return false;
    StartupClose = {};
    {
      StartupImage Image;
      if (Image.initialize(Path))
        return false;
      StartupClose.File = Image.File;
    }
    StartupClose.File = INVALID_HANDLE_VALUE;
    bool Passed = StartupClose.Good && StartupClose.Calls == 1 &&
                  StartupClose.Charged == Before + Bytes &&
                  feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
                  After == Before;
    auto Failures = CleanupFailures;
    StartupClose = {};
    {
      StartupImage Image;
      if (Image.initialize(Path))
        return false;
      StartupClose.File = Image.File;
      StartupClose.Fail = true;
    }
    StartupClose.File = INVALID_HANDLE_VALUE;
    bool ExpectedFailure = CleanupFailures == Failures + 1;
    Passed &= ExpectedFailure && StartupClose.Good && !StartupClose.Fail &&
              StartupClose.Calls == 1 &&
              StartupClose.Charged == Before + Bytes &&
              feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
              After == Before + Bytes;
    if (ExpectedFailure)
      --CleanupFailures;
    {
      StartupImage Image;
      Passed &= Image.initialize(Path) == S_OK;
    }
    Passed &= feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
              After == Before + Bytes;
    return Passed;
  }();
  StartupClose.File = INVALID_HANDLE_VALUE;
  bool Restored = feme::warp::test::setImportSlot(Slot, Saved);
  Restored &= *Slot == Saved;
  std::printf("Worker startup cleanup charged-through-close=1 retained=%zu "
              "import-restored=%u recovery=1: %s\n",
              startupChargeBytes(), unsigned(Restored),
              Good && Restored ? "PASS" : "FAIL");
  return Good && Restored;
}

decltype(&CloseHandle) TransactionClose = nullptr;
HANDLE FailedTransactionClose = nullptr;
bool FailTransactionClose = false;

BOOL WINAPI failTransactionClose(HANDLE Object) {
  if (std::exchange(FailTransactionClose, false)) {
    FailedTransactionClose = Object;
    SetLastError(ERROR_ACCESS_DENIED);
    return FALSE;
  }
  return TransactionClose(Object);
}

bool testCompilerTransactionResults(const std::uint32_t *Words,
                                    std::uint32_t Count) {
  const auto &Memory = feme::probe::getWarpMemoryCallbacks();
  UINT64 Limit = 0, Before = 0, After = 0;
  if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
    return false;
  struct Completion {
    void *Shader = nullptr;
    ExecutableArtifact *Code = nullptr;
    HRESULT Result = E_PENDING;
    bool Called = false, Generic = false;
  };
  bool Good = compilerTransaction(nullptr, Count, false, Control::Compile, 1,
                                  false, Memory, nullptr) == E_INVALIDARG;
  unsigned Cases = 1;
  for (auto Size : {0u, MaxWords + 1}) {
    Good &= compilerTransaction(Words, Size, false, Control::Compile, 1, false,
                                Memory, nullptr) == E_INVALIDARG;
    ++Cases;
  }
  Good &=
      feme::probe::getWarpMemoryBudget(Limit, After) == S_OK && After == Before;
  std::printf("Compiler transaction input invalid=1 retired=1: %s\n",
              Good ? "PASS" : "FAIL");
  for (auto Mode : {Control::Calibrate, Control::Compile,
                    Control::InvalidProgram, Control::Exit, Control::Timeout,
                    Control::TightCompile, Control::Relocate}) {
    Completion State;
    auto Observe = [](const CompilerCompletion &C, void *Context) {
      auto &S = *static_cast<Completion *>(Context);
      S.Called = true;
      S.Result = C.Result;
      if (C.Reply.Mode != Control::Relocate || C.Result != S_OK)
        return;
      S.Generic = !matchesFixtureGroupSize(C.Reply.Info, C.Reply.Bindings);
      S.Code = C.Owner.get();
      auto Desc = S.Code->describeStage(
          C.Reply,
          feme::cpu::ExecutableStage::StorageOwner(
              C.Owner.release(), [](void *Storage) {
                ArtifactDeleter{}(static_cast<ExecutableArtifact *>(Storage));
              }));
      FeMeWarpCompiledShaderInfo Info;
      Info.Memory = &feme::probe::getWarpMemoryCallbacks();
      S.Result =
          feme::warp::adoptComputeShader(std::move(Desc), &S.Shader, &Info);
      // Neither the runtime description nor the retained owner may borrow this.
      C.Reply.Info = {};
      C.Reply.Reflection = {};
      C.Reply.Payload.fill(0xac);
    };
    auto Result = compilerTransaction(Words, Count, false, Mode, 1, false,
                                      Memory, nullptr, Observe, &State);
    auto Expected = Mode == Control::InvalidProgram ? E_INVALIDARG
                    : Mode == Control::Exit         ? E_FAIL
                    : Mode == Control::Timeout
                        ? HRESULT_FROM_WIN32(ERROR_TIMEOUT)
                    : Mode == Control::TightCompile ? E_OUTOFMEMORY
                                                    : S_OK;
    bool Passed =
        State.Called && Result == Expected && State.Result == Expected;
    if (Mode == Control::Relocate) {
      Passed &= State.Generic && State.Shader &&
                feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
                After > Before;
      if (State.Shader)
        Passed &=
            ExecutableArtifact::invokeRuntimeShader(State.Shader, State.Code);
    }
    Passed &= feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
              After == Before;
    std::printf("Compiler transaction mode=%u result=0x%08x expected=0x%08x "
                "retired=1: %s\n",
                unsigned(Mode), unsigned(Result), unsigned(Expected),
                Passed ? "PASS" : "FAIL");
    Good &= Passed;
    ++Cases;
  }

  auto **Slot = feme::warp::test::findImportSlot("CloseHandle");
  if (!Slot) {
    std::fputs("Transaction close import not found uniquely\n", stderr);
    return false;
  }
  auto *Saved = *Slot;
  TransactionClose = reinterpret_cast<decltype(TransactionClose)>(Saved);
  if (!feme::warp::test::setImportSlot(
          Slot, reinterpret_cast<void *>(&failTransactionClose)))
    return false;
  auto Failures = CleanupFailures;
  Completion State;
  FailedTransactionClose = nullptr;
  auto Observe = [](const CompilerCompletion &C, void *Context) {
    auto &S = *static_cast<Completion *>(Context);
    S.Called = true;
    S.Result = C.Result;
    FailTransactionClose = true;
  };
  auto Result = compilerTransaction(Words, Count, false, Control::Calibrate, 1,
                                    false, Memory, nullptr, Observe, &State);
  FailTransactionClose = false;
  bool Restored = feme::warp::test::setImportSlot(Slot, Saved);
  Restored &= *Slot == Saved;
  bool Recovered =
      FailedTransactionClose && TransactionClose(FailedTransactionClose);
  FailedTransactionClose = nullptr;
  bool ExpectedFailure = CleanupFailures == Failures + 1;
  Good &= State.Called && State.Result == S_OK && Result == E_FAIL &&
          Restored && Recovered && ExpectedFailure &&
          feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
          After == Before;
  if (ExpectedFailure && Recovered)
    --CleanupFailures;
  std::printf("Compiler transaction results cases=%u typed=1 generic=1 "
              "reply-retired=1 owner-retained=1 cleanup=1 restored=%u: %s\n",
              Cases + 1, unsigned(Restored), Good ? "PASS" : "FAIL");
  return Good;
}

bool readInput(const wchar_t *Path, bool DXIL, Handle &File, Handle &Mapping,
               View &Mapped, const std::uint32_t *&Words,
               std::uint32_t &Count) {
  File.Value = CreateFileW(Path, GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (File.Value == INVALID_HANDLE_VALUE)
    return error("Open shader fixture");
  LARGE_INTEGER Size{};
  if (!GetFileSizeEx(File.Value, &Size) || Size.QuadPart < 8 ||
      Size.QuadPart > std::int64_t(MaxWords) * 4 || Size.QuadPart % 4)
    return false;
  Mapping.Value =
      CreateFileMappingW(File.Value, nullptr, PAGE_READONLY, 0, 0, nullptr);
  if (!Mapping.Value)
    return error("Map fixture file");
  Mapped.Data = MapViewOfFile(Mapping.Value, FILE_MAP_READ, 0, 0, 0);
  if (!Mapped.Data)
    return error("Map fixture view");
  auto *Container = static_cast<const std::uint32_t *>(Mapped.Data);
  auto Bytes = std::uint32_t(Size.QuadPart);
  if (!DXIL && std::memcmp(Container, "DXBC", 4)) {
    Words = Container;
    Count = Bytes / 4;
    return Container[1] == Count;
  }
  if (Bytes < 32 || std::memcmp(Container, "DXBC", 4) ||
      Container[7] > Bytes / 4 - 8)
    return false;
  for (std::uint32_t I = 0; I < Container[7]; ++I) {
    auto Offset = Container[8 + I];
    if (Offset % 4 || Offset > Bytes - 8)
      return false;
    auto *Chunk = Container + Offset / 4;
    bool Match = DXIL ? !std::memcmp(Chunk, "DXIL", 4)
                      : (!std::memcmp(Chunk, "SHDR", 4) ||
                         !std::memcmp(Chunk, "SHEX", 4));
    if (!Match)
      continue;
    if (Words || !Chunk[1] || Chunk[1] % 4 || Chunk[1] > Bytes - Offset - 8)
      return false;
    Words = Chunk + 2;
    Count = Chunk[1] / 4;
  }
  return Words && Count >= 2 && Count <= MaxWords;
}
#endif
} // namespace

int wmain(int Argc, wchar_t **Argv) {
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
  _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#ifdef FEME_WARP_ISOLATION_WORKER
  if (Argc == 6 && !std::wcscmp(Argv[1], L"--worker")) {
    HANDLE Handles[4]{};
    for (unsigned I = 0; I != 4; ++I) {
      wchar_t *End = nullptr;
      errno = 0;
      auto Value = std::wcstoull(Argv[I + 2], &End, 10);
      if (errno || !End || *End || !Value || Value > UINTPTR_MAX)
        return 2;
      Handles[I] = reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(Value));
    }
    auto Result = worker(Handles[0], Handles[1], Handles[2], Handles[3]);
    return Result ? Result : (CleanupFailures ? 2 : 0);
  }
  return 2;
#else
  if (Argc == 2 && !std::wcscmp(Argv[1], L"--protocol-result"))
    return testCompilerExitResults() && !CleanupFailures ? 0 : 1;
  if (Argc == 2 && !std::wcscmp(Argv[1], L"--protocol-info"))
    return testCompilerComputeInfo() && !CleanupFailures ? 0 : 1;
  if (Argc == 2 && !std::wcscmp(Argv[1], L"--launch-storage"))
    return testLaunchStorageCallbacks() && !CleanupFailures ? 0 : 1;
  if (Argc == 2 && !std::wcscmp(Argv[1], L"--startup-result"))
    return testStartupResults() && !CleanupFailures ? 0 : 1;
  if (Argc == 2 && !std::wcscmp(Argv[1], L"--inspection-memory"))
    return testInspectionMemory() && !CleanupFailures ? 0 : 1;
  if (Argc == 2 && !std::wcscmp(Argv[1], L"--arena-plan"))
    return testArenaPlanAdmission() && !CleanupFailures ? 0 : 1;
  if (Argc == 2 && !std::wcscmp(Argv[1], L"--module-storage"))
    return testModuleStorage() && !CleanupFailures ? 0 : 1;
  if (Argc == 2 && !std::wcscmp(Argv[1], L"--metadata-storage"))
    return testMetadataStorage() && !CleanupFailures ? 0 : 1;
  if (Argc == 3 && !std::wcscmp(Argv[2], L"--transaction-result")) {
    Handle File, Mapping;
    View Mapped;
    const std::uint32_t *Words = nullptr;
    std::uint32_t Count = 0;
    if (!readInput(Argv[1], false, File, Mapping, Mapped, Words, Count)) {
      std::fputs("Invalid compiler transaction fixture\n", stderr);
      return 2;
    }
    return testCompilerTransactionResults(Words, Count) && !CleanupFailures ? 0
                                                                            : 1;
  }
  if (Argc < 2 || Argc > 6)
    return 2;
  bool DXIL = false, Externals = false, Owned = false;
  std::uint32_t Bindings = 0;
  for (int I = 2; I < Argc; ++I) {
    if (!std::wcscmp(Argv[I], L"--dxil") && !DXIL)
      DXIL = true;
    else if (!std::wcscmp(Argv[I], L"--bindings") && !Bindings)
      Bindings = 1;
    else if (!std::wcscmp(Argv[I], L"--mixed") && !Bindings)
      Bindings = 2;
    else if (!std::wcscmp(Argv[I], L"--wide") && !Bindings)
      Bindings = 3;
    else if (!std::wcscmp(Argv[I], L"--native-heaps") && !Bindings)
      Bindings = 4;
    else if (!std::wcscmp(Argv[I], L"--general") && !Bindings)
      Bindings = 5;
    else if (!std::wcscmp(Argv[I], L"--externals") && !Externals)
      Externals = true;
    else if (!std::wcscmp(Argv[I], L"--owned") && !Owned)
      Owned = true;
    else
      return 2;
  }
  if ((Externals && Bindings != 1) || (Bindings >= 4 && (!DXIL || !Owned)))
    return 2;
  if (!testMemoryCallbacks() ||
      (!Owned && (!testArtifactAdmission() || !testTransportAdmission())))
    return 1;
  bool Good = false;
  {
    Handle File, Mapping;
    View Mapped;
    const std::uint32_t *Words = nullptr;
    std::uint32_t Count = 0;
    if (!readInput(Argv[1], DXIL, File, Mapping, Mapped, Words, Count)) {
      std::fputs("Invalid compiler isolation fixture\n", stderr);
      return 2;
    }
    if (Owned) {
      Good = true;
      for (unsigned Case : {1, 2, 3, 4, 5, 0}) {
        UINT64 Limit = 0, Before = 0, After = 0;
        if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
          return 1;
        Good &= run(Words, Count, DXIL, Control::Relocate, Bindings, Externals,
                    Case);
        bool Restored =
            feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
            After == Before;
        std::printf(
            "Owned runtime job case=%u ledger-before=%llu after=%llu: %s\n",
            Case, Before, After, Restored ? "PASS" : "FAIL");
        Good &= Restored;
      }
      Good &= !CleanupFailures;
      std::puts(Good ? "Owned compiler transport experiment PASS"
                     : "Owned compiler transport experiment FAIL");
      return Good ? 0 : 1;
    }
    auto **Slot = feme::warp::test::findImportSlot("CreateProcessW");
    if (!Slot) {
      std::fputs("Worker creation import not found uniquely\n", stderr);
      return 1;
    }
    auto *Saved = *Slot;
    OriginalCreateProcess =
        reinterpret_cast<decltype(OriginalCreateProcess)>(Saved);
    Good = feme::warp::test::setImportSlot(
        Slot, reinterpret_cast<void *>(&observeCreateProcess));
    if (Good) {
      Good &= testWorkerAdmission(Words, Count, DXIL, Bindings, Externals);
      Good &= testWorkerCallbacks(Words, Count, DXIL, Bindings, Externals);
      Good &= testStartupAdmission(Words, Count, DXIL, Bindings, Externals);
      Good &= testWorkerJoinFailure(Words, Count, DXIL, Bindings, Externals);
      Good &= testStartupCleanup();
      for (auto Mode : {Control::Calibrate,
                        Control::Compile,
                        Control::TightCompile,
                        Control::Compile,
                        Control::InvalidProgram,
                        Control::Exit,
                        Control::Timeout,
                        Control::Compile,
                        Control::Relocate,
                        Control::BadMetadata,
                        Control::BadPacket,
                        Control::BadEntry,
                        Control::MixedAdmission,
                        Control::BadReflection,
                        Control::BadOriginalRequirement,
                        Control::BadMetadataSpan,
                        Control::MissingSymbol,
                        Control::BadSymbolPacket,
                        Control::BadSignatureVersion,
                        Control::BadSignatureCount,
                        Control::Relocate}) {
        if (((Mode == Control::BadReflection ||
              Mode == Control::BadOriginalRequirement) &&
             !Bindings) ||
            ((Mode == Control::MissingSymbol ||
              Mode == Control::BadSymbolPacket) &&
             !Externals))
          continue;
        UINT64 Limit = 0, Before = 0, After = 0;
        if (FAILED(feme::probe::getWarpMemoryBudget(Limit, Before))) {
          Good = false;
          break;
        }
        Creation = {};
        Creation.Active = true;
        Good &= run(Words, Count, DXIL, Mode, Bindings, Externals);
        Creation.Active = false;
        auto Expected = Before + WorkerChargeBytes +
                        artifactOwnerChargeBytes() +
                        transportChargeBytes(Count) + attributeChargeBytes() +
                        startupChargeBytes();
        bool Precharged = Creation.Good && Creation.Calls == 1 &&
                          Creation.Created == 1 && Creation.Charged == Expected;
        std::printf("Worker job mode=%u created=%u pre-create-charged=%llu "
                    "expected=%llu: "
                    "%s\n",
                    unsigned(Mode), Creation.Created, Creation.Charged,
                    Expected, Precharged ? "PASS" : "FAIL");
        Good &= Precharged;
        bool Retired = feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
                       After == Before;
        std::printf("Artifact job mode=%u ledger-before=%llu after=%llu: %s\n",
                    unsigned(Mode), Before, After, Retired ? "PASS" : "FAIL");
        Good &= Retired;
      }
    }
    Creation.Active = false;
    bool Restored = feme::warp::test::setImportSlot(Slot, Saved);
    Restored &= *Slot == Saved;
    std::printf("Worker creation import restored=%u: %s\n", unsigned(Restored),
                Restored ? "PASS" : "FAIL");
    Good &= Restored;
  }
  Good &= !CleanupFailures;
  std::puts(Good ? "Bounded compiler process experiment PASS"
                 : "Bounded compiler process experiment FAIL");
  return Good ? 0 : 1;
#endif
}
