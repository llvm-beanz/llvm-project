//===- WarpCompilerIsolationTest.cpp - Compiler isolation test
//--------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Target/CPU/RuntimeABI.h"

#include "..\..\utils\windows-adapter-bootstrap\WarpMemoryBudget.h"
#include "WarpCompilerArtifact.h"
#include "WarpCompilerService.h"
#include "WarpCompilerStartupImage.h"
#include "WarpCompilerSupervisor.h"
#include "WarpRootValidation.h"
#include "WarpShaderRuntime.h"
#include "WarpTestImports.h"
#include "WarpTestJobs.h"
#include "WarpTestShaderInput.h"
#include "WarpTransportStorage.h"
#include "feme/Core/Signature.h"
#include "feme/Target/CPU/ExecutableStage.h"
#include "feme/Transforms/DXIL/RootSignatureView.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/raw_ostream.h"
#include <memory>
#include <optional>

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
#include <dxgiformat.h>
#include <psapi.h>

#include "WarpCompilerProtocol.h"
#include "WarpCompilerLaunchStorage.h"

namespace {
using namespace feme::warp::transport;

constexpr std::uint32_t MaxBindings = 64;
constexpr std::uint32_t ArtifactLimit = 16 * 1024 * 1024;
constexpr auto SharedCapacity = CompilerArtifact::ScratchCapacity;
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
  constexpr std::array Stages{
      feme::ShaderStage::Fragment, feme::ShaderStage::Vertex,
      feme::ShaderStage::Geometry, feme::ShaderStage::Hull,
      feme::ShaderStage::Domain,   feme::ShaderStage::Compute};
  for (unsigned Kind = 0; Kind < Stages.size(); ++Kind) {
    auto Stage = Stages[Kind];
    Good &= compilerProgramStage(Kind << 16, false) == Stage;
    Good &= compilerProgramStage(Kind << 16, true) == Stage;
    Info = Valid;
    Info.Stage = unsigned(Stage);
    std::fill(std::begin(Info.GroupSize), std::end(Info.GroupSize),
              Stage == feme::ShaderStage::Compute ? 1u : 0u);
    Good &=
        validCompilerStageInfo(Info, feme::cpu::ArtifactAbiVersion, 4, Stage);
    Info.Memory = &Memory;
    Good &=
        !validCompilerStageInfo(Info, feme::cpu::ArtifactAbiVersion, 4, Stage);
    Info.Memory = nullptr;
    // The hull phase selector is an input only.
    Info.Phase = 1;
    Good &=
        !validCompilerStageInfo(Info, feme::cpu::ArtifactAbiVersion, 4, Stage);
    Info.Phase = 0;
    Info.Stage = unsigned(feme::ShaderStage::Library);
    Good &=
        !validCompilerStageInfo(Info, feme::cpu::ArtifactAbiVersion, 4, Stage);
    Info.Stage = unsigned(Stage);
    if (Stage != feme::ShaderStage::Compute) {
      Info.GroupSize[0] = 1;
      Good &= !validCompilerStageInfo(Info, feme::cpu::ArtifactAbiVersion, 4,
                                      Stage);
    }
  }
  Good &= !compilerProgramStage(6u << 16, false) &&
          !compilerProgramStage(UINT32_MAX, true);
  std::printf("Worker stage info kinds=6 identity=1 compute-strict=1 "
              "public-groups=1 phase-input=1 callback-free=1: %s\n",
              Good ? "PASS" : "FAIL");
  return Good;
}

bool testSignatureStorage() {
  constexpr auto Fields = feme::SignatureElementFixedFieldCount;
  constexpr auto SignatureBytes = (2 + 2 * Fields) * sizeof(std::uint32_t);
  constexpr auto SignatureOffset = PacketSize - SignatureBytes;
  UINT64 Limit = 0, Before = 0, After = 0;
  if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
    return false;
  bool Good = true;
  for (unsigned Case = 0; Case < 6; ++Case) {
    struct Admission {
      HRESULT Result = S_OK;
      unsigned Calls = 0, Live = 0;
      std::uint64_t Requested = 0;
    } State;
    FeMeWarpMemoryCallbacks Memory;
    Memory.Context = &State;
    Memory.Reserve = [](void *Context, std::uint64_t Bytes,
                        void **Token) -> std::int32_t {
      auto &S = *static_cast<Admission *>(Context);
      ++S.Calls;
      S.Requested = Bytes;
      *Token = nullptr;
      if (S.Result != S_OK)
        return S.Result;
      const auto &Native = feme::probe::getWarpMemoryCallbacks();
      auto Result = Native.Reserve(Native.Context, Bytes, Token);
      if (Result == S_OK)
        ++S.Live;
      return Result;
    };
    Memory.Release = [](void *Context, void *Token) {
      --static_cast<Admission *>(Context)->Live;
      const auto &Native = feme::probe::getWarpMemoryCallbacks();
      Native.Release(Native.Context, Token);
    };
    CompilerArtifactOwner Artifact;
    if (createCompilerArtifact(Artifact, Memory))
      return false;
    Message M;
    auto &R = M.Reflection;
    R.Stage = unsigned(feme::ShaderStage::Vertex);
    R.MetadataSize = PacketSize;
    R.EntryName = {0, SignatureOffset};
    R.Signature = {SignatureOffset, SignatureBytes};
    R.SignatureElementCount = Case == 5 ? UINT32_MAX : 2;
    ReflectionLayout Layout;
    if (reflectionLayout(R, Layout))
      return false;
    M.Transfer.Operation = Request::MetadataReserve;
    M.Transfer.Size = Layout.Bytes;
    State.Result = Case == 0 ? E_ABORT : S_OK;
    auto ExpectedBytes = feme::warp::detail::allocationBytes(
        PacketSize + 2 * sizeof(feme::SignatureElementView) +
        2 * sizeof(std::uint32_t));
    auto Result = Artifact->transfer(M);
    bool Passed = true;
    if (Case == 0 || Case == 5) {
      Passed =
          Result ==
              (Case == 0 ? E_ABORT : HRESULT_FROM_WIN32(ERROR_INVALID_DATA)) &&
          !Artifact->Metadata.Data && Artifact->SignatureElements.empty() &&
          Artifact->SignatureIDs.empty() &&
          State.Calls == (Case == 0 ? 2u : 1u) &&
          (Case != 0 || State.Requested == ExpectedBytes);
    } else {
      Passed = Result == S_OK && State.Calls == 2 &&
               State.Requested == ExpectedBytes &&
               Artifact->Metadata.Bytes == ExpectedBytes &&
               Artifact->SignatureElements.size() == 2 &&
               Artifact->SignatureIDs.size() == 2 &&
               !Artifact->validReflection();
      M.Payload.fill('a');
      std::fill(M.Payload.begin() + SignatureOffset, M.Payload.end(), 0);
      auto Write = [&](SIZE_T Word, std::uint32_t Value) {
        llvm::support::endian::write32le(M.Payload.data() + SignatureOffset +
                                             Word * sizeof(std::uint32_t),
                                         Value);
      };
      Write(0, feme::SignatureAbiVersion);
      Write(1, Case == 4 ? 1 : 2);
      for (unsigned I = 0; I < 2; ++I) {
        auto Base = 2 + I * Fields;
        Write(Base, Case == 2 ? 0 : I);
        Write(Base + 1, Case == 3 ? UINT32_MAX : I);
        Write(Base + 2, 1);
        Write(Base + 7, I ? unsigned(feme::SignatureSystemValue::Position) : 0);
        Write(Base + 8, unsigned(feme::SignatureComponentType::Float));
        Write(Base + 9, 32);
        Write(Base + 11, 4);
        Write(Base + 12, 1);
      }
      M.Reflection = {};
      M.Transfer = {};
      M.Transfer.Operation = Request::MetadataCopy;
      M.Transfer.Size = M.Payload.size();
      Passed &= Artifact->transfer(M) == S_OK;
      M.Payload.fill(0xac);
      Passed &= Artifact->Reflection.Metadata.front() == 'a' &&
                Artifact->validReflection() == (Case == 1) && State.Calls == 2;
      if (Case == 1) {
        Artifact->SignatureElements[0].BitWidth = 0;
        Passed &= Artifact->validReflection() &&
                  Artifact->SignatureElements[0].BitWidth == 32 &&
                  Artifact->SignatureIDs[0] == 0 &&
                  Artifact->SignatureIDs[1] == 1;
      }
    }
    Artifact.reset();
    Passed &= !State.Live &&
              feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
              Before == After;
    Good &= Passed;
  }
  std::printf("Transported signature admission cases=6 counted=1 non-oom=1 "
              "snapshot=1 duplicate=1 enum=1 framing=1 retired=1: %s\n",
              Good ? "PASS" : "FAIL");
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
  return feme::warp::detail::allocationBytes(Bytes);
}

struct Handle : feme::warp::detail::CompilerHandle {
  explicit Handle(HANDLE Value = nullptr)
      : CompilerHandle(&CleanupFailures, Value) {}
};

HRESULT nativeFailure(const char *Operation);

HRESULT workerPath(wchar_t *Path, DWORD Capacity) {
  return feme::warp::compilerWorkerPath(
      reinterpret_cast<const void *>(&workerPath), Path, Capacity);
}

HRESULT nativeFailure(const char *Operation) {
  return feme::warp::detail::nativeFailure(Operation);
}

HRESULT reservationBytes(HANDLE Process, const void *Address, SIZE_T &Bytes);

struct StartupImage : feme::warp::CompilerStartupImage {
  StartupImage()
      : CompilerStartupImage(feme::probe::getWarpMemoryCallbacks(),
                             feme::probe::transferWarpMemory,
                             &CleanupFailures) {}
  StartupImage(const FeMeWarpMemoryCallbacks &Memory,
               feme::warp::CompilerMemoryTransferCallback Transfer)
      : CompilerStartupImage(Memory, Transfer, &CleanupFailures) {}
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
    std::uint64_t FirstBytes = 0;
    HRESULT Failure = E_ABORT;
    bool DenyTransfer = false;
    FeMeWarpMemoryCallbacks *Source = nullptr;
    FeMeWarpMemoryCallbacks callbacks() {
      FeMeWarpMemoryCallbacks Memory;
      Memory.Context = this;
      Memory.Reserve = [](void *Context, std::uint64_t Bytes,
                          void **Token) -> std::int32_t {
        auto &S = *static_cast<Admission *>(Context);
        ++S.Calls;
        if (S.Calls == 1)
          S.FirstBytes = Bytes;
        S.Source->Context = nullptr;
        S.Source->Reserve = nullptr;
        S.Source->Release = nullptr;
        *Token = nullptr;
        if (S.Calls == S.Deny)
          return S.Failure;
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
  for (unsigned Case : {0, 1, 2, 3, 0}) {
    Admission State;
    State.Deny = Case == 2 ? FinalAdmission : unsigned(Case != 0);
    State.Failure = Case == 3 ? E_OUTOFMEMORY : E_ABORT;
    auto Memory = State.callbacks();
    State.Source = &Memory;
    {
      StartupImage Image(Memory, Admission::transfer);
      auto Result = Image.initialize(Path);
      Good &= Result == (Case ? State.Failure : S_OK) && State.Calls &&
              State.FirstBytes == allocationBytes(32768 * sizeof(wchar_t)) &&
              !Memory.Context && !Memory.Reserve && !Memory.Release;
      if (!Case && !Result) {
        FinalAdmission = State.Calls;
        Capacity = Image.ImageBytes;
        Good &= Image.initialize(Path) == E_INVALIDARG &&
                feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
                After == Before + Image.bytes() +
                             sizeof(feme::probe::WarpMemoryReservation);
      } else
        Good &= State.Calls == State.Deny &&
                Image.File == INVALID_HANDLE_VALUE && !Image.DLLCount &&
                !Image.bytes();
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
  std::printf(
      "Worker startup results admission=1 path=2 extension=1 transfer=1 "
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
  return feme::warp::detail::reservationBytes(Process, Address, Bytes);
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
      auto PathCharge = Case >= 2
                            ? allocationBytes(32768 * sizeof(wchar_t)) +
                                  sizeof(feme::probe::WarpMemoryReservation)
                            : 0;
      Available += PathCharge;
      auto RetainedBytes =
          Capacity + sizeof(feme::probe::WarpMemoryReservation);
      if (Before >= Limit || Available >= Limit - Before) {
        std::fputs("Insufficient bounded inspection fixture allowance\n",
                   stderr);
        Good = false;
        break;
      }
      Inspection = {OriginalMap, OriginalUnmap, Limit - PathCharge, Bytes};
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

struct View {
  void *Data = nullptr;
  ~View() {
    if (Data && !UnmapViewOfFile(Data)) {
      error("UnmapViewOfFile");
      ++CleanupFailures;
    }
  }
};

using Attributes = CompilerProcessAttributes;
using Transport = CompilerSharedTransport;

SIZE_T attributeBytes() {
  SIZE_T Bytes = 0;
  return Attributes::size(Bytes) == S_OK ? allocationBytes(Bytes) : 0;
}

SIZE_T supervisorScratchBytes() {
  return feme::warp::detail::allocationBytes(32768 * sizeof(wchar_t));
}

SIZE_T supervisorScratchChargeBytes() {
  return supervisorScratchBytes() + sizeof(feme::probe::WarpMemoryReservation);
}

SIZE_T attributeChargeBytes() {
  return attributeBytes() + sizeof(feme::probe::WarpMemoryReservation);
}

SIZE_T transportBytes(std::uint32_t Count) {
  return feme::warp::compilerTransportBytes(Count);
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
struct ModuleArray : CompilerModuleArray {
  ModuleArray() : CompilerModuleArray(&CleanupFailures) {}
};

struct ExecutableArtifact : CompilerArtifact {
  std::optional<feme::cpu::ExecutableStage> Stage;
  unsigned Invocations = 0;

  explicit ExecutableArtifact(const FeMeWarpMemoryCallbacks &Memory =
                                  feme::probe::getWarpMemoryCallbacks())
      : CompilerArtifact(Memory, &CleanupFailures) {}

  ~ExecutableArtifact() { Stage.reset(); }

  HRESULT transfer(Message &M) {
    if (M.Mode != Control::MissingSymbol ||
        M.Transfer.Operation != Request::Symbol)
      return CompilerArtifact::transfer(M);
    auto Payload = M.Payload;
    auto Size = M.Transfer.Size;
    constexpr char Missing[] = "feme_deliberately_missing_executor_symbol";
    static_assert(sizeof(Missing) <= PacketSize);
    std::memcpy(M.Payload.data(), Missing, sizeof(Missing));
    M.Transfer.Size = sizeof(Missing);
    auto Result = CompilerArtifact::transfer(M);
    M.Payload = Payload;
    M.Transfer.Size = Size;
    return Result;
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

  bool initialize() { return SUCCEEDED(allocateArena(ArtifactLimit)); }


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
        // CBVs keep 256-byte bases; structured SRV/UAV bases need only four.
        std::uint64_t Base = R.Class == 2 ? 256 : 4;
        Good &= Address(R, 0) == S_OK && Address(R, Base) == S_OK &&
                Address(R, Base / 2) == E_INVALIDARG;
        if (R.Class != 2 && R.RootBufferAlignment > 4)
          Good &= Address(R, R.RootBufferAlignment + 4) == S_OK;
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
      // Like stock WARP, an empty heap reads as null descriptors.
      FeMeWarpDispatchDesc Dispatch;
      bool Passed = FeMeWarpDispatchCompute(Retained, &Dispatch) == S_OK;
      std::printf("Production runtime transported native-image-sampler-heap=1 "
                  "retained-owner=1 unbound-reads-null=1: %s\n",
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
                    S_OK &&
                Bindings.validateRootBufferAddress(2, 64, UINT32_MAX, 20) ==
                    S_OK &&
                Bindings.validateRootBufferAddress(2, 64, UINT32_MAX, 18) ==
                    E_INVALIDARG &&
                Bindings.validateRootBufferAddress(2, 64, UINT32_MAX - 2, 16) ==
                    S_OK;
            Last.RootBufferAlignment = 14;
            CaseGood &= Bindings.validateRootBufferAddress(2, 64, UINT32_MAX,
                                                           28) == E_INVALIDARG;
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
  wchar_t Path[32768];
  Result = workerPath(Path, DWORD(std::size(Path)));
  if (Result)
    return Result;
  struct Adapter {
    ArtifactOwner &Owner;
    CompilerObserver Observe;
    void *Context;
  } State{Owner, Observe, Context};
  feme::warp::CompilerJobRequest Request;
  Request.Words = Words;
  Request.Count = Count;
  Request.DXIL = DXIL;
  Request.Mode = Mode;
  Request.Bindings = Bindings;
  Request.Externals = Externals;
  Request.WaitForResult = Mode != Control::Calibrate && Mode != Control::Exit;
  Request.TransportCode = transportsCode(Mode) || Mode == Control::Timeout;
  Request.TimeoutMs = Mode == Control::Timeout ? 1000 : 30000;
  Request.Path = Path;
  Request.Transfer = Transfer;
  Request.Context = &State;
  Request.CleanupCounter = &CleanupFailures;
  if (Mode == Control::TightCompile)
    Request.OnReady = [](HANDLE Job, HANDLE Process, Message &M,
                         SIZE_T &EnforcedLimit, void *) -> std::int32_t {
      PROCESS_MEMORY_COUNTERS_EX Memory{};
      Memory.cb = sizeof(Memory);
      SYSTEM_INFO System{};
      GetSystemInfo(&System);
      if (!GetProcessMemoryInfo(
              Process, reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&Memory),
              sizeof(Memory)))
        return nativeFailure("Read ready-worker private commit");
      EnforcedLimit = (Memory.PrivateUsage + 65536 + System.dwPageSize - 1) /
                      System.dwPageSize * System.dwPageSize;
      M.Limit = EnforcedLimit;
      if (EnforcedLimit >= WorkerLimit)
        return feme::warp::detail::imageFailure("Invalid tight compiler limit");
      return feme::warp::setCompilerJobLimits(Job, EnforcedLimit);
    };
  Request.TransferPacket = [](CompilerArtifact &Artifact, Message &M,
                              void *) -> std::int32_t {
    return static_cast<ExecutableArtifact &>(Artifact).transfer(M);
  };
  if (Observe)
    Request.Observe = [](const feme::warp::CompilerJobCompletion &C,
                         void *Context) {
      auto &S = *static_cast<Adapter *>(Context);
      S.Observe({S.Owner, C.Reply, C.Result, C.TransportResult, C.Exit,
                 C.TimedOut, C.RejectedOperation, C.Limits, C.Accounting,
                 C.DeadlineElapsed},
                S.Context);
    };
  return feme::warp::runCompilerWorker(*Owner, Request);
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
              After == Before + transportChargeBytes(Count);
  if (ExpectedFailures)
    CleanupFailures -= 2;
  std::printf("Worker failed-join window-uncharged=1 joined-after-close=%u "
              "import-restored=%u: %s\n",
              unsigned(Joined), unsigned(Restored), Good ? "PASS" : "FAIL");
  std::printf("Worker failed-join transport-retained=%zu: %s\n",
              transportChargeBytes(Count), Good ? "PASS" : "FAIL");
  std::printf("Worker failed-join startup-uncharged=1: %s\n",
              Good ? "PASS" : "FAIL");
  std::printf("Worker failed-join startup-pin-retained=%u: %s\n",
              unsigned(Pinned), Good ? "PASS" : "FAIL");
  return Good;
}

bool testDetachedStandardError(const std::uint32_t *Words, std::uint32_t Count,
                               bool DXIL, std::uint32_t Bindings,
                               bool Externals) {
  // GUI hosts have no standard error handle; workers still launch.
  HANDLE Saved = GetStdHandle(STD_ERROR_HANDLE);
  bool Null = SetStdHandle(STD_ERROR_HANDLE, nullptr) &&
              run(Words, Count, DXIL, Control::Compile, Bindings, Externals);
  bool Invalid = SetStdHandle(STD_ERROR_HANDLE, INVALID_HANDLE_VALUE) &&
                 run(Words, Count, DXIL, Control::Compile, Bindings, Externals);
  bool Restored = SetStdHandle(STD_ERROR_HANDLE, Saved) &&
                  GetStdHandle(STD_ERROR_HANDLE) == Saved;
  bool Good = Null && Invalid && Restored;
  std::printf("Worker detached-stderr null=%u invalid=%u restored=%u: %s\n",
              unsigned(Null), unsigned(Invalid), unsigned(Restored),
              Good ? "PASS" : "FAIL");
  return Good;
}

bool testWorkerAdmission(const std::uint32_t *Words, std::uint32_t Count,
                         bool DXIL, std::uint32_t Bindings, bool Externals) {
  UINT64 Limit = 0, Before = 0, After = 0;
  if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
    return false;
  // Leave only the parent-side launch charges available, including one
  // transient dependency-path scratch; the worker's job window and image
  // extents must not be drawn from the device budget.
  auto Remaining = artifactOwnerChargeBytes() +
                   2 * supervisorScratchChargeBytes() +
                   transportChargeBytes(Count) + attributeChargeBytes();
  if (Limit <= Before || Remaining >= Limit - Before ||
      Remaining >= WorkerLimit) {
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
    compilerTransaction(Words, Count, DXIL, Control::Calibrate, Bindings,
                        Externals, feme::probe::getWarpMemoryCallbacks(),
                        nullptr);
    Creation.Active = false;
    Good = Creation.Good && Creation.Calls == 1 && Creation.Created == 1 &&
           Creation.Charged == Limit - supervisorScratchChargeBytes();
  }
  Good &=
      feme::probe::getWarpMemoryBudget(Limit, After) == S_OK && After == Before;
  std::printf("Worker job window cap=%zu uncharged=1 created=%u rollback=1: "
              "%s\n",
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
      Creation.Charged ==
          Before + artifactOwnerChargeBytes() + supervisorScratchChargeBytes() +
              transportChargeBytes(Count) + attributeChargeBytes() &&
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
    std::array<std::uint64_t, 5> Bytes{};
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
        S.Good &= Bytes != WorkerLimit;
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
  unsigned FinalAdmission = 0;
  for (unsigned Case : {0, 2, 3, 4, 5, 6, 7, 8, 1}) {
    auto Deny = Case == 1 ? FinalAdmission : (Case == 8 ? 1 : Case);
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
    std::array<std::uint64_t, 5> Expected{
        artifactOwnerBytes(), supervisorScratchBytes(), transportBytes(Count),
        attributeBytes(), supervisorScratchBytes()};
    for (unsigned I = 0; I < Calls && I < Expected.size(); ++I)
      Good &= State.Bytes[I] == Expected[I];
    if (!Deny) {
      // Startup image extents are worker-side; the final pre-launch charge is
      // dependency-path scratch.
      FinalAdmission = State.Calls;
      Good &= State.Calls > 6 && State.LastBytes == supervisorScratchBytes() &&
              Creation.Charged == Before + artifactOwnerChargeBytes() +
                                      supervisorScratchChargeBytes() +
                                      transportChargeBytes(Count) +
                                      attributeChargeBytes();
    }
    if (Case == 1)
      Good &= FinalAdmission > 6 && State.LastBytes == supervisorScratchBytes();
  }
  std::printf("Worker caller-callbacks=1 non-oom=1 snapshot=1 "
              "window-uncharged=1 transport=1 attributes=1 dependency-path=1 "
              "startup-uncharged=1 inspection=1 adapter=1 joined=1 "
              "retired=1: %s\n",
              Good ? "PASS" : "FAIL");
  return Good;
}

bool testStartupAdmission() {
  UINT64 Limit = 0, Before = 0, After = 0;
  auto Bytes = startupBytes();
  auto ChargedBytes = startupChargeBytes();
  if (!Bytes || feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
    return false;
  if (Limit <= Before || ChargedBytes - 1 >= Limit - Before) {
    std::fputs("Insufficient allowance for startup admission control\n",
               stderr);
    return false;
  }
  wchar_t Path[32768];
  if (workerPath(Path, DWORD(std::size(Path))))
    return false;
  bool Good = false;
  {
    feme::probe::WarpMemoryReservation Fill;
    if (Fill.reserve(Limit - Before - (ChargedBytes - 1)) != S_OK)
      return false;
    StartupImage Image;
    Good = Image.initialize(Path) == E_OUTOFMEMORY &&
           Image.File == INVALID_HANDLE_VALUE &&
           feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
           After == Limit - (ChargedBytes - 1);
  }
  Good &=
      feme::probe::getWarpMemoryBudget(Limit, After) == S_OK && After == Before;
  auto Pinned = [&](StartupImage &Image, UINT64 Expected) {
    if (Image.initialize(Path))
      return false;
    Handle Writer(
        CreateFileW(Path, GENERIC_WRITE | DELETE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    return Writer.Value == INVALID_HANDLE_VALUE &&
           GetLastError() == ERROR_SHARING_VIOLATION &&
           feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
           After == Expected;
  };
  {
    StartupImage Image;
    Good &= Pinned(Image, Before + ChargedBytes);
  }
  bool Uncharged = false;
  {
    StartupImage Image;
    Image.ChargeExtents = false;
    Uncharged = Pinned(Image, Before) && Image.bytes() == Bytes;
  }
  Good &= Uncharged && feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
          After == Before;
  std::printf("Worker startup admission bytes=%zu denied-pinned=0 "
              "immutable-file=1 worker-extents-uncharged=%u rollback=1: %s\n",
              Bytes, unsigned(Uncharged), Good ? "PASS" : "FAIL");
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

bool testGenericCompilerSupervisor(const std::uint32_t *Words,
                                   std::uint32_t Count) {
  wchar_t Path[32768];
  if (workerPath(Path, DWORD(std::size(Path))))
    return false;
  const auto &Native = feme::probe::getWarpMemoryCallbacks();
  struct Admission {
    unsigned Calls = 0;
    std::uint64_t Bytes = 0;
    HRESULT Result = S_OK;
  } StateAdmission;
  auto Memory = Native;
  Memory.Context = &StateAdmission;
  Memory.Reserve = [](void *Context, std::uint64_t Bytes,
                      void **Token) -> std::int32_t {
    auto &S = *static_cast<Admission *>(Context);
    ++S.Calls;
    S.Bytes = Bytes;
    *Token = nullptr;
    if (FAILED(S.Result))
      return S.Result;
    const auto &Native = feme::probe::getWarpMemoryCallbacks();
    return Native.Reserve(Native.Context, Bytes, Token);
  };
  Memory.Release = [](void *, void *Token) {
    const auto &Native = feme::probe::getWarpMemoryCallbacks();
    Native.Release(Native.Context, Token);
  };
  UINT64 Limit = 0, Before = 0, After = 0;
  if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
    return false;
  bool Good = true;
  {
    ArtifactOwner Owner;
    if (createArtifact(Owner, Memory))
      return false;
    feme::warp::CompilerJobRequest Config;
    Config.Words = Words;
    Config.Count = Count;
    Config.Path = Path;
    Config.Transfer = feme::probe::transferWarpMemory;
    auto Calls = StateAdmission.Calls;
    for (unsigned Case = 0; Case < 6; ++Case) {
      auto Invalid = Config;
      switch (Case) {
      case 0:
        Invalid.Path = nullptr;
        break;
      case 1:
        Invalid.Path = L"worker.exe";
        break;
      case 2:
        Invalid.Count = 0;
        break;
      case 3:
        Invalid.Count = MaxWords + 1;
        break;
      case 4:
        Invalid.Words = nullptr;
        break;
      case 5:
        Invalid.Transfer = nullptr;
        break;
      }
      Good &= feme::warp::runCompilerWorker(*Owner, Invalid) == E_INVALIDARG &&
              StateAdmission.Calls == Calls;
    }
  }
  Good &=
      feme::probe::getWarpMemoryBudget(Limit, After) == S_OK && After == Before;

  for (auto Expected : {E_OUTOFMEMORY, E_ACCESSDENIED}) {
    {
      ArtifactOwner Owner;
      if (createArtifact(Owner, Memory))
        return false;
      feme::warp::CompilerJobRequest Config;
      Config.Words = Words;
      Config.Count = Count;
      Config.Path = Path;
      Config.Transfer = feme::probe::transferWarpMemory;
      auto Calls = StateAdmission.Calls;
      StateAdmission.Result = Expected;
      auto Result = feme::warp::runCompilerWorker(*Owner, Config);
      StateAdmission.Result = S_OK;
      Good &= Result == Expected && StateAdmission.Calls == Calls + 1 &&
              StateAdmission.Bytes == supervisorScratchBytes();
    }
    Good &= feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
            After == Before;
  }

  auto **Slot = feme::warp::test::findImportSlot("CloseHandle");
  if (!Slot) {
    std::fputs("Generic supervisor close import not found uniquely\n", stderr);
    return false;
  }
  auto *Saved = *Slot;
  TransactionClose = reinterpret_cast<decltype(TransactionClose)>(Saved);
  bool Restored = true;
  for (unsigned Case = 0; Case < 4; ++Case) {
    ArtifactOwner Owner;
    if (createArtifact(Owner, Native))
      return false;
    feme::warp::CompilerJobRequest Config;
    Config.Words = Words;
    Config.Count = Count;
    Config.Path = Path;
    Config.Transfer = feme::probe::transferWarpMemory;
    Config.Mode = Control::Calibrate;
    Config.WaitForResult = Config.TransportCode = false;
    struct Completion {
      bool Called = false;
      HRESULT Result = E_PENDING;
      HRESULT ReadyResult = S_OK;
    } State;
    Config.Context = &State;
    bool ReadyFailure = Case == 1 || Case == 2;
    if (ReadyFailure) {
      State.ReadyResult = Case == 1 ? E_ABORT : S_FALSE;
      Config.OnReady = [](HANDLE, HANDLE, Message &, SIZE_T &,
                          void *Context) -> std::int32_t {
        FailTransactionClose = true;
        return static_cast<Completion *>(Context)->ReadyResult;
      };
    } else
      Config.Observe = [](const feme::warp::CompilerJobCompletion &C,
                          void *Context) {
        auto &S = *static_cast<Completion *>(Context);
        S.Called = true;
        S.Result = C.Result;
        FailTransactionClose = true;
      };
    if (Case == 3) {
      Config.Mode = Control::Relocate;
      Config.WaitForResult = Config.TransportCode = true;
      Config.TransferPacket = [](CompilerArtifact &, Message &,
                                 void *) -> std::int32_t { return S_FALSE; };
    }
    if (!feme::warp::test::setImportSlot(
            Slot, reinterpret_cast<void *>(&failTransactionClose)))
      return false;
    auto Failures = CleanupFailures;
    FailedTransactionClose = nullptr;
    auto Result = feme::warp::runCompilerWorker(*Owner, Config);
    FailTransactionClose = false;
    Restored &= feme::warp::test::setImportSlot(Slot, Saved);
    Restored &= *Slot == Saved;
    bool Recovered =
        FailedTransactionClose && TransactionClose(FailedTransactionClose);
    FailedTransactionClose = nullptr;
    auto Expected = Case == 0 ? E_FAIL : Case == 1 ? E_ABORT : E_UNEXPECTED;
    Good &=
        Restored && Recovered && CleanupFailures == Failures &&
        Result == Expected &&
        (ReadyFailure ? !State.Called
                      : State.Called &&
                            State.Result == (Case == 3 ? E_UNEXPECTED : S_OK));
  }
  Good &=
      feme::probe::getWarpMemoryBudget(Limit, After) == S_OK && After == Before;
  std::printf(
      "Generic compiler supervisor input=6 scratch=2 cleanup=1 primary=1 "
      "counter-free=1 positive=1 restored=%u: %s\n",
      unsigned(Restored), Good ? "PASS" : "FAIL");
  return Good;
}

decltype(&QueryInformationJobObject) RetirementQuery = nullptr;
thread_local bool RetirementObserved = false;
thread_local unsigned LateRetirementQueries = 0;

BOOL WINAPI rejectLateRetirementQuery(HANDLE Job, JOBOBJECTINFOCLASS Kind,
                                      LPVOID Info, DWORD Bytes,
                                      LPDWORD Written) {
  if (RetirementObserved && Kind == JobObjectBasicAccountingInformation) {
    ++LateRetirementQueries;
    SetLastError(ERROR_ACCESS_DENIED);
    return FALSE;
  }
  return RetirementQuery(Job, Kind, Info, Bytes, Written);
}

bool testVerifiedWorkerRetirement(const std::uint32_t *Words,
                                  std::uint32_t Count) {
  wchar_t Path[32768];
  if (workerPath(Path, DWORD(std::size(Path))))
    return false;
  auto **Slot = feme::warp::test::findImportSlot("QueryInformationJobObject");
  if (!Slot)
    return false;
  auto *Saved = *Slot;
  RetirementQuery = reinterpret_cast<decltype(RetirementQuery)>(Saved);
  UINT64 Limit = 0, Before = 0, After = 0;
  if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
    return false;
  HRESULT Result = E_FAIL;
  bool Restored = false;
  {
    ArtifactOwner Owner;
    if (createArtifact(Owner, feme::probe::getWarpMemoryCallbacks()))
      return false;
    feme::warp::CompilerJobRequest Config;
    Config.Words = Words;
    Config.Count = Count;
    Config.Path = Path;
    Config.Transfer = feme::probe::transferWarpMemory;
    Config.Mode = Control::Calibrate;
    Config.WaitForResult = Config.TransportCode = false;
    Config.Observe = [](const feme::warp::CompilerJobCompletion &C, void *) {
      RetirementObserved = C.Result == S_OK && !C.Accounting.ActiveProcesses;
    };
    RetirementObserved = false;
    LateRetirementQueries = 0;
    bool Installed = feme::warp::test::setImportSlot(
        Slot, reinterpret_cast<void *>(&rejectLateRetirementQuery));
    if (Installed)
      Result = feme::warp::runCompilerWorker(*Owner, Config);
    Restored = feme::warp::test::setImportSlot(Slot, Saved) && *Slot == Saved;
  }
  bool Good = Restored && RetirementObserved && Result == S_OK &&
              !LateRetirementQueries &&
              feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
              Before == After;
  std::printf("Verified worker retirement late-queries=%u: %s\n",
              LateRetirementQueries, Good ? "PASS" : "FAIL");
  return Good;
}

bool testCompilerTransactionResults(const std::uint32_t *Words,
                                    std::uint32_t Count) {
  if (!testGenericCompilerSupervisor(Words, Count) ||
      !testVerifiedWorkerRetirement(Words, Count))
    return false;
  SIZE_T FreeBytes = 1;
  bool FreeRejected =
      reservationBytes(GetCurrentProcess(), nullptr, FreeBytes) ==
          HRESULT_FROM_WIN32(ERROR_INVALID_DATA) &&
      !FreeBytes;
  SYSTEM_INFO System{};
  GetSystemInfo(&System);
  SIZE_T Page = System.dwPageSize;
  auto *Base = static_cast<unsigned char *>(
      VirtualAlloc(nullptr, 2 * Page, MEM_RESERVE, PAGE_NOACCESS));
  SIZE_T Actual = 0;
  bool Mixed =
      Base && VirtualAlloc(Base + Page, Page, MEM_COMMIT, PAGE_READWRITE) &&
      reservationBytes(GetCurrentProcess(), Base + Page, Actual) == S_OK &&
      Actual == 2 * Page;
  if (Base)
    Mixed &= VirtualFree(Base, 0, MEM_RELEASE) != FALSE;
  std::printf("Compiler reservation free-rejected=%u mixed=%u: %s\n",
              unsigned(FreeRejected), unsigned(Mixed),
              FreeRejected && Mixed ? "PASS" : "FAIL");
  if (!FreeRejected || !Mixed)
    return false;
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
      auto Transfers = S.Code->Transfers;
      constexpr char Symbol[] = "GetTickCount64";
      C.Reply.Transfer = {};
      C.Reply.Transfer.Operation = Request::Symbol;
      C.Reply.Transfer.Size = sizeof(Symbol);
      std::memcpy(C.Reply.Payload.data(), Symbol, sizeof(Symbol));
      S.Generic &=
          S.Code->transfer(C.Reply) == HRESULT_FROM_WIN32(ERROR_INVALID_DATA) &&
          S.Code->Transfers == Transfers;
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
  std::printf(
      "Compiler transaction results cases=%u typed=1 generic=1 sealed=1 "
      "reply-retired=1 owner-retained=1 cleanup=1 restored=%u: %s\n",
      Cases + 1, unsigned(Restored), Good ? "PASS" : "FAIL");
  return Good;
}

decltype(&GetExitCodeProcess) ServiceExit = nullptr;
bool ObserveServiceExit = false;
BOOL WINAPI observeServiceExit(HANDLE Process, LPDWORD Code) {
  auto Result = ServiceExit(Process, Code);
  if (Result && ObserveServiceExit)
    FailTransactionClose = true;
  return Result;
}

bool testCompilerWorkerPath() {
  using feme::warp::compilerWorkerPath;
  auto Module = GetModuleHandleW(L"ntdll.dll");
  wchar_t Expected[32768], Actual[32768], Small[2];
  auto Length =
      GetModuleFileNameW(Module, Expected, DWORD(std::size(Expected)));
  if (!Module || !Length || Length == std::size(Expected))
    return error("Identify compiler discovery test module");
  auto *Slash = std::wcsrchr(Expected, L'\\');
  if (!Slash)
    return false;
  auto Prefix = std::size_t(Slash + 1 - Expected);
  bool Good =
      compilerWorkerPath(Module, Actual, DWORD(std::size(Actual))) == S_OK &&
      !std::wcsncmp(Expected, Actual, Prefix) &&
      !std::wcscmp(Actual + Prefix, L"feme-warp-compiler-worker.exe") &&
      compilerWorkerPath(nullptr, Actual, DWORD(std::size(Actual))) ==
          E_INVALIDARG &&
      compilerWorkerPath(Module, nullptr, 1) == E_INVALIDARG &&
      compilerWorkerPath(Module, Actual, 0) == E_INVALIDARG &&
      compilerWorkerPath(Module, Small, DWORD(std::size(Small))) ==
          HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER) &&
      !Small[0] &&
      compilerWorkerPath(Module, Actual, Length + 1) ==
          HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER) &&
      !Actual[0];
  std::printf("Compiler worker discovery module-relative=1 invalid=1 "
              "truncated=1: %s\n",
              Good ? "PASS" : "FAIL");
  return Good;
}

void adoptedVertex(const feme::cpu::FemeVertexArgs *Args) {
  if (Args->AbiVersion != feme::cpu::StageArgsAbiVersion)
    return;
  auto *Output = static_cast<std::uint32_t *>(Args->Outputs);
  const auto *Input = static_cast<const std::uint32_t *>(Args->Inputs);
  for (unsigned I = 0; I < Args->InvocationCount; ++I)
    Output[I] = Input[I] + Args->Invocations[I].VertexID +
                Args->Invocations[I].InstanceID;
}

bool testRuntimeClearPacking() {
  std::array<float, 4> Input{-1.0f, 0.5f, 2.0f,
                             std::numeric_limits<float>::quiet_NaN()};
  auto Original = Input;
  std::array<std::uint8_t, 24> Output;
  Output.fill(0xa5);
  std::uint32_t Size = UINT32_MAX;
  if (FeMeWarpPackUAVClear(DXGI_FORMAT_R8G8B8A8_UNORM, 1, Input.data(),
                           Output.data() + 4, &Size) != S_OK ||
      Size != 4 || Output[4] != 0 || Output[5] != 128 || Output[6] != 255 ||
      Output[7] != 0 ||
      std::memcmp(Input.data(), Original.data(), sizeof(Input)))
    return false;
  for (unsigned I = 0; I < Output.size(); ++I)
    if (I < 4 || I >= 20) {
      if (Output[I] != 0xa5)
        return false;
    } else if (I >= 8 && Output[I]) {
      return false;
    }
  auto Before = Output;
  std::uint32_t Chopped = UINT32_MAX;
  return FeMeWarpPackUAVClear(DXGI_FORMAT_R32_UINT, 1, Input.data(),
                              Output.data() + 4, &Size) == S_OK &&
         Size == 4 && (std::memcpy(&Chopped, Output.data() + 4, 4), true) &&
         Chopped == 0 &&
         std::equal(Output.begin() + 8, Output.end(), Before.begin() + 8);
}

bool testRuntimeRootSignature() {
  using namespace feme::dxil;
  bool Good = true;
  for (std::uint32_t Version : {1u, 2u}) {
    std::array<std::uint32_t, 17> Words{Version, 1,  24, 0, 0, 0, 0, 0, 36,
                                        1,       44, 0,  3, 2, 7, 0, 5};
    if (Version == 1)
      Words[15] = 5;
    llvm::ArrayRef<std::uint8_t> Bytes(
        reinterpret_cast<const std::uint8_t *>(Words.data()),
        (Version == 1 ? 16 : 17) * sizeof(std::uint32_t));
    RootSignatureView Root;
    auto Failure = RootSignatureView::parse(Bytes, Root);
    if (Failure) {
      std::fprintf(stderr, "Runtime root signature: %s\n", Failure.Message);
      return false;
    }
    auto View = Root.getView();
    Good &=
        Root.getVersion() == Version && Root.getDWORDCost() == 1 &&
        Root.getBinding(0, 0).TableOffset == 5 &&
        !View.checkBindingCoverage(llvm::dxil::ResourceClass::SRV, 7, 2, 3,
                                   llvm::dxbc::ShaderVisibility::All) &&
        bool(View.checkBindingCoverage(llvm::dxil::ResourceClass::SRV, 7, 2, 4,
                                       llvm::dxbc::ShaderVisibility::All));
    for (size_t Size = 0; Size < Bytes.size(); ++Size) {
      Failure = RootSignatureView::parse(Bytes.take_front(Size), Root);
      Good &= bool(Failure) && Root.empty();
    }
    Words[5] = UINT32_MAX;
    Failure = RootSignatureView::parse(Bytes, Root);
    Good &= bool(Failure) && Root.empty();
  }
  std::printf("Runtime serialized root versions=2 append=1 coverage=1 "
              "truncation=1 flags=1 cleared=1: %s\n",
              Good ? "PASS" : "FAIL");
  return Good;
}

bool testRuntimeStageAdoption() {
  using namespace feme::warp;
  namespace cpu = feme::cpu;
  struct Admission {
    unsigned Calls = 0, Deny = 0, Live = 0;
    FeMeWarpMemoryCallbacks *Source = nullptr;
    bool Poison = false;
    FeMeWarpMemoryCallbacks callbacks() {
      FeMeWarpMemoryCallbacks Memory;
      Memory.Context = this;
      Memory.Reserve = [](void *Context, std::uint64_t Bytes,
                          void **Token) -> std::int32_t {
        auto &S = *static_cast<Admission *>(Context);
        if (++S.Calls == S.Deny) {
          *Token = nullptr;
          return E_ABORT;
        }
        if (S.Poison && S.Calls == 2) {
          *S.Source = {};
          S.Poison = false;
        }
        const auto &Native = feme::probe::getWarpMemoryCallbacks();
        auto Result = Native.Reserve(Native.Context, Bytes, Token);
        if (!Result && *Token)
          ++S.Live;
        return Result;
      };
      Memory.Release = [](void *Context, void *Token) {
        auto &S = *static_cast<Admission *>(Context);
        --S.Live;
        const auto &Native = feme::probe::getWarpMemoryCallbacks();
        Native.Release(Native.Context, Token);
      };
      return Memory;
    }
  };
  struct Storage {
    TransportStorage Backing;
    unsigned *Retired = nullptr;
    std::uint32_t Signature[2]{feme::SignatureAbiVersion, 0};
    char Entry[sizeof("adopted-vertex")] = "adopted-vertex";
    ~Storage() { ++*Retired; }
  };
  UINT64 Limit = 0, Before = 0, After = 0;
  if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
    return false;
  bool Good = testRuntimeRootSignature(), Graphics = testRuntimeClearPacking();
  for (unsigned Case = 0; Case < 4; ++Case) {
    Admission State;
    auto Memory = State.callbacks();
    State.Source = &Memory;
    TransportStorage Backing;
    if (Backing.reserve(&Memory, sizeof(Storage)))
      return false;
    unsigned Retired = 0;
    auto *Data = new (Backing.Data) Storage;
    Data->Retired = &Retired;
    Data->Backing.swap(Backing);
    RuntimeShaderDesc Desc(
        cpu::ExecutableStage::StorageOwner(Data, [](void *Context) {
          auto *S = static_cast<Storage *>(Context);
          TransportStorage Backing;
          Backing.swap(S->Backing);
          S->~Storage();
        }));
    Desc.Stage =
        Case == 3 ? feme::ShaderStage::Library : feme::ShaderStage::Vertex;
    Desc.EntryFn = reinterpret_cast<void *>(&adoptedVertex);
    Desc.Resources.EntryName = Data->Entry;
    Desc.WaveSize = 4;
    Desc.GroupSize = {2, 3, 7};
    Desc.Shared.Alignment = 16;
    Desc.Signature = {reinterpret_cast<const std::uint8_t *>(Data->Signature),
                      sizeof(Data->Signature)};
    if (Case == 1)
      State.Deny = State.Calls + 3;
    State.Poison = Case == 0;
    FeMeWarpCompiledShaderInfo Info;
    Info.Memory = &Memory;
    Info.Stage = UINT32_MAX;
    void *Shader = nullptr;
    auto Result = Case == 2
                      ? adoptComputeShader(std::move(Desc), &Shader, &Info)
                      : adoptShader(std::move(Desc), &Shader, &Info);
    bool Passed = true;
    if (Case) {
      Passed = Result == (Case == 1 ? E_ABORT : E_INVALIDARG) && !Shader &&
               Info.Stage == UINT32_MAX && Info.Memory == &Memory &&
               Retired == 1 && State.Calls == (Case == 1 ? 4u : 1u);
      FeMeWarpDestroyCompiledShader(Shader);
    } else {
      Passed = Result == S_OK && Shader && !Retired && !Info.Memory &&
               !Memory.Reserve && !Memory.Release &&
               Info.Stage == unsigned(feme::ShaderStage::Vertex) &&
               !Info.GroupSize[0] && !Info.GroupSize[1] && !Info.GroupSize[2];
      if (Shader) {
        llvm::IntrusiveRefCntPtr<SharedShader> Retained(
            static_cast<CompiledShader *>(Shader)->Storage);
        void *Pipeline = reinterpret_cast<void *>(1);
        Passed &=
            FeMeWarpCreateComputePipeline(Shader, &Pipeline) == E_INVALIDARG &&
            !Pipeline && Retained->HasBindings;
        FeMeWarpVertexPipelineDesc PipelineDesc;
        PipelineDesc.Topology = 3;
        auto Calls = State.Calls;
        Graphics &= FeMeWarpCreateVertexPipeline(Shader, &PipelineDesc,
                                                 &Pipeline) == E_INVALIDARG &&
                    !Pipeline && State.Calls == Calls;
        PipelineDesc.Topology = 2;
        State.Deny = State.Calls + 1;
        Graphics &= FeMeWarpCreateVertexPipeline(Shader, &PipelineDesc,
                                                 &Pipeline) == E_ABORT &&
                    !Pipeline && State.Calls == Calls + 1;
        State.Deny = 0;
        Graphics &= FeMeWarpCreateVertexPipeline(Shader, &PipelineDesc,
                                                 &Pipeline) == S_OK &&
                    Pipeline && State.Calls == Calls + 2;
        FeMeWarpDestroyCompiledShader(Shader);
        auto *Runtime = Retained.get();
        if (Pipeline)
          Retained.reset();
        Passed &= !Retired &&
                  Runtime->Stage->getGroupSize() ==
                      std::array<std::uint32_t, 3>{2, 3, 7} &&
                  Runtime->Stage->GroupSharedReqs.Alignment == 16 &&
                  Runtime->Stage->getSignature().data() ==
                      reinterpret_cast<const std::uint8_t *>(Data->Signature);
        std::array<std::uint32_t, 3> Input{7, 11, 19}, Output{};
        std::array<cpu::FemeVertexInvocation, 3> Invocations{};
        Invocations[0].VertexID = 5;
        Invocations[1].InstanceID = 13;
        Invocations[2].VertexID = 17;
        Invocations[2].InstanceID = 23;
        cpu::VertexResources Resources;
        Resources.Inputs = Input.data();
        Resources.Outputs = Output.data();
        Resources.Invocations = Invocations;
        auto Prepared = cpu::PreparedVertexBatch::create(
            Runtime->Stage->getResourceInfo(), Resources);
        if (auto Error = Runtime->Stage->invokeVertices(Prepared)) {
          llvm::logAllUnhandledErrors(std::move(Error), llvm::errs(),
                                      "Adopted vertex execution: ");
          Passed = false;
        }
        Passed &= Output == std::array<std::uint32_t, 3>{12, 24, 59};
        Graphics &= Pipeline && !Retired;
        FeMeWarpDestroyVertexPipeline(Pipeline);
        Retained.reset();
        Passed &= Retired == 1;
      }
    }
    Passed &= !State.Live &&
              feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
              After == Before;
    Good &= Passed;
  }
  std::printf("Runtime stage adoption vertex=1 native=1 retained=1 snapshot=1 "
              "binding-semantics=1 compute-strict=1 refusal=1 restored=1: %s\n",
              Good ? "PASS" : "FAIL");
  Graphics &= Good;
  std::printf("Runtime graphics exports pipeline=1 refusal=1 invalid=1 "
              "retained=1 clear=1 guards=1 restored=1: %s\n",
              Graphics ? "PASS" : "FAIL");
  return Good && Graphics;
}

bool invokeTransportedVertex(void *Shader) {
  using namespace feme::warp;
  namespace cpu = feme::cpu;
  auto *Retained = static_cast<CompiledShader *>(Shader)->Storage.get();
  FeMeWarpVertexPipelineDesc Desc;
  void *Pipeline = nullptr;
  auto Result = FeMeWarpCreateVertexPipeline(Shader, &Desc, &Pipeline);
  FeMeWarpDestroyCompiledShader(Shader);
  if (Result != S_OK || !Pipeline)
    return false;
  std::unique_ptr<void, decltype(&FeMeWarpDestroyVertexPipeline)> Owner(
      Pipeline, &FeMeWarpDestroyVertexPipeline);
  auto &Stage = *Retained->Stage;
  std::array<feme::SignatureElementView, 2> Scratch;
  llvm::ArrayRef<feme::SignatureElementView> Elements;
  if (!feme::readSignatureView(Stage.getSignature(), Scratch, Elements) ||
      Elements.size() != 2 || !Retained->HasBindings ||
      Stage.SupportsExecutionGuard || Stage.SupportsRuntimeBindings ||
      Stage.ReferenceInvocationMutex)
    return false;
  constexpr unsigned Invocations = 3, Components = 4, Guard = 4;
  constexpr unsigned Payload = Invocations * Components;
  std::array<float, Payload + 2 * Guard> Input, Output;
  Input.fill(-1234);
  Output.fill(-5678);
  for (unsigned I = 0; I < Payload; ++I)
    Input[Guard + I] = float(I) * 0.25f - 1.0f;
  std::array<cpu::FemeStageElement, 2> LayoutElements{};
  bool InputSeen = false, OutputSeen = false;
  for (const auto &E : Elements) {
    if (E.ElementID >= LayoutElements.size() || E.ComponentCount != 4 ||
        E.FirstComponent || E.RowCount != 1 || E.BitWidth != 32)
      return false;
    auto &L = LayoutElements[E.ElementID];
    L.ElementID = E.ElementID;
    L.ScalarKind = unsigned(E.ComponentType);
    L.BitWidth = E.BitWidth;
    L.ComponentCount = E.ComponentCount;
    L.RowCount = E.RowCount;
    L.Interpolation = unsigned(E.Interpolation);
    L.Frequency = unsigned(E.Frequency);
    L.SystemValue = unsigned(E.SystemValue);
    L.Flags = E.SystemValue == feme::SignatureSystemValue::None
                  ? 0u
                  : cpu::FEME_STAGE_ELEMENT_SYSTEM_VALUE;
    L.InvocationStride = sizeof(float);
    L.ComponentStride = Invocations * sizeof(float);
    L.RowStride = Payload * sizeof(float);
    L.DataOffset = Guard * sizeof(float);
    InputSeen |= E.Direction == feme::SignatureDirection::Input;
    OutputSeen |= E.Direction == feme::SignatureDirection::Output;
  }
  cpu::FemeStageLayout Layout{};
  Layout.Elements = LayoutElements.data();
  Layout.ElementCount = LayoutElements.size();
  std::array<cpu::FemeVertexInvocation, Invocations> InvocationRows{};
  cpu::VertexResources Resources;
  Resources.InputLayout = Resources.OutputLayout = &Layout;
  Resources.Inputs = Input.data();
  Resources.Outputs = Output.data();
  Resources.Invocations = InvocationRows;
  auto Prepared =
      cpu::PreparedVertexBatch::create(Stage.getResourceInfo(), Resources);
  if (auto Error = Stage.invokeVertices(Prepared)) {
    llvm::logAllUnhandledErrors(std::move(Error), llvm::errs(),
                                "Transported vertex invocation: ");
    return false;
  }
  bool Good = InputSeen && OutputSeen;
  for (unsigned I = 0; I < Output.size(); ++I) {
    bool PayloadElement = I >= Guard && I < Guard + Payload;
    auto Expected = PayloadElement ? float(I - Guard) * 0.25f - 1.0f : 0.0f;
    Good &= Output[I] == (PayloadElement ? Expected : -5678) &&
            Input[I] == (PayloadElement ? Expected : -1234);
  }
  return Good;
}

bool testCompilerService(const std::uint32_t *Words, std::uint32_t Count,
                         bool DXIL, bool Generic = false) {
  using namespace feme::warp;
  auto Stage = compilerProgramStage(Words[0], DXIL);
  if (!Stage || (*Stage != feme::ShaderStage::Compute &&
                 (!Generic || *Stage != feme::ShaderStage::Vertex)))
    return false;
  bool Vertex = *Stage == feme::ShaderStage::Vertex;
  if (!testCompilerWorkerPath())
    return false;
  wchar_t Path[32768];
  if (workerPath(Path, DWORD(std::size(Path))))
    return false;
  UINT64 Limit = 0, Before = 0, After = 0;
  if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
    return false;
  struct Admission {
    CompilerComputeRequest *Request = nullptr;
    FeMeWarpMemoryCallbacks *Source = nullptr;
    bool Poison = false, DenyHeader = false, DenyOwner = false;
    unsigned Calls = 0, Denials = 0;
    FeMeWarpMemoryCallbacks callbacks() {
      FeMeWarpMemoryCallbacks Memory;
      Memory.Context = this;
      Memory.Reserve = [](void *Context, std::uint64_t Bytes,
                          void **Token) -> std::int32_t {
        auto &S = *static_cast<Admission *>(Context);
        ++S.Calls;
        if (S.DenyOwner) {
          ++S.Denials;
          *Token = nullptr;
          return E_ACCESSDENIED;
        }
        if (S.DenyHeader && Bytes == sizeof(SharedShader) +
                                         sizeof(feme::cpu::ExecutableStage)) {
          ++S.Denials;
          *Token = nullptr;
          return E_ABORT;
        }
        if (std::exchange(S.Poison, false)) {
          *S.Request = {};
          *S.Source = {};
          S.Source->Reserve = nullptr;
          S.Source->Release = nullptr;
        }
        const auto &Native = feme::probe::getWarpMemoryCallbacks();
        return Native.Reserve(Native.Context, Bytes, Token);
      };
      Memory.Release = [](void *, void *Token) {
        const auto &Native = feme::probe::getWarpMemoryCallbacks();
        Native.Release(Native.Context, Token);
      };
      return Memory;
    }
  };
  auto Transfer = [](void *, void **Source, void **Destination,
                     std::uint64_t Bytes) -> std::int32_t {
    return feme::probe::transferWarpMemory(
        feme::probe::getWarpMemoryCallbacks().Context, Source, Destination,
        Bytes);
  };
  auto **CloseSlot = feme::warp::test::findImportSlot("CloseHandle");
  auto **ExitSlot = feme::warp::test::findImportSlot("GetExitCodeProcess");
  if (!CloseSlot || !ExitSlot) {
    std::fputs("Compiler service imports not found uniquely\n", stderr);
    return false;
  }
  auto *SavedClose = *CloseSlot;
  auto *SavedExit = *ExitSlot;
  TransactionClose = reinterpret_cast<decltype(TransactionClose)>(SavedClose);
  ServiceExit = reinterpret_cast<decltype(ServiceExit)>(SavedExit);
  bool Good = true;
  for (unsigned Case = 0; Case < 5; ++Case) {
    CompilerComputeRequest Request{Words, Count, DXIL, 0, Path, Transfer};
    Admission StateAdmission;
    auto Memory = StateAdmission.callbacks();
    StateAdmission.Request = &Request;
    StateAdmission.Source = &Memory;
    StateAdmission.Poison = Case == 0;
    StateAdmission.DenyHeader = Case == 1 || Case == 3;
    StateAdmission.DenyOwner = Case == 4;
    FeMeWarpCompiledShaderInfo Info;
    Info.Memory = &Memory;
    Info.Stage = 0x12345678;
    Info.ArtifactVersion = 0x87654321;
    if (Vertex && Case == 0) {
      void *Rejected = nullptr;
      auto Strict = compileComputeWorker(Request, &Rejected, &Info);
      bool Passed = Strict == E_INVALIDARG && !Rejected &&
                    !StateAdmission.Calls && Info.Memory == &Memory &&
                    Info.Stage == 0x12345678 &&
                    Info.ArtifactVersion == 0x87654321;
      FeMeWarpDestroyCompiledShader(Rejected);
      if (!Passed)
        return false;
    }
    bool InjectClose = Case == 2 || Case == 3;
    if (InjectClose) {
      if (!feme::warp::test::setImportSlot(
              CloseSlot, reinterpret_cast<void *>(&failTransactionClose)))
        return false;
      if (!feme::warp::test::setImportSlot(
              ExitSlot, reinterpret_cast<void *>(&observeServiceExit))) {
        feme::warp::test::setImportSlot(CloseSlot, SavedClose);
        return false;
      }
    }
    auto Failures = CleanupFailures;
    FailedTransactionClose = nullptr;
    ObserveServiceExit = InjectClose;
    void *Shader = nullptr;
    auto Result = Generic ? compileShaderWorker(Request, &Shader, &Info)
                          : compileComputeWorker(Request, &Shader, &Info);
    ObserveServiceExit = FailTransactionClose = false;
    bool Restored = true, Recovered = !InjectClose;
    if (InjectClose) {
      Restored &= feme::warp::test::setImportSlot(ExitSlot, SavedExit);
      Restored &= feme::warp::test::setImportSlot(CloseSlot, SavedClose);
      Restored &= *ExitSlot == SavedExit && *CloseSlot == SavedClose;
      Recovered =
          FailedTransactionClose && TransactionClose(FailedTransactionClose);
      FailedTransactionClose = nullptr;
    }
    bool Passed =
        Restored && Recovered && CleanupFailures == Failures &&
        StateAdmission.Denials == unsigned(Case == 1 || Case == 3 || Case == 4);
    if (Case) {
      auto Expected = Case == 4 ? E_ACCESSDENIED : Case == 2 ? E_FAIL : E_ABORT;
      Passed &= !Shader && Result == Expected && Info.Memory == &Memory &&
                Info.Stage == 0x12345678 && Info.ArtifactVersion == 0x87654321;
      if (Case == 4)
        Passed &= StateAdmission.Calls == 1;
      FeMeWarpDestroyCompiledShader(Shader);
    } else {
      Passed &= Result == S_OK && Shader && !Info.Memory &&
                Info.Stage == unsigned(*Stage) &&
                Info.ArtifactVersion == feme::cpu::ArtifactAbiVersion &&
                !Request.Words && !Memory.Reserve && !Memory.Release;
      auto Invoke = [&] {
        using Owner = std::unique_ptr<void, void (*)(void *)>;
        Owner ShaderOwner(Shader, FeMeWarpDestroyCompiledShader);
        void *Pipeline = nullptr, *Retained = nullptr, *Workspace = nullptr;
        if (FeMeWarpCreateComputePipeline(Shader, &Pipeline))
          return false;
        Owner PipelineOwner(Pipeline, FeMeWarpDestroyComputePipeline);
        ShaderOwner.reset();
        if (FeMeWarpRetainComputePipeline(Pipeline, &Retained))
          return false;
        Owner RetainedOwner(Retained, FeMeWarpDestroyComputePipeline);
        PipelineOwner.reset();
        FeMeWarpDispatchWorkspaceDesc Desc;
        if (FeMeWarpCreateComputeDispatchWorkspace(Retained, &Desc, &Workspace))
          return false;
        Owner WorkspaceOwner(Workspace,
                             FeMeWarpDestroyComputeDispatchWorkspace);
        RetainedOwner.reset();
        struct Execution {
          HRESULT Result = S_OK;
          unsigned Polls = 0;
        } State;
        FeMeWarpDispatchDesc Dispatch;
        Dispatch.ExecutionFlags = FeMeWarpDispatchCooperativeExecution;
        Dispatch.ExecutionStateContext = &State;
        Dispatch.ValidateExecutionState = [](void *Context) -> std::int32_t {
          auto &S = *static_cast<Execution *>(Context);
          ++S.Polls;
          return S.Result;
        };
        auto Invoke = [&] {
          return FeMeWarpDispatchComputeWithWorkspace(Retained, Workspace,
                                                      &Dispatch);
        };
        bool Passed = Invoke() == S_OK && State.Polls;
        auto Polls = State.Polls;
        State.Result = E_ABORT;
        Passed &= Invoke() == E_ABORT && State.Polls > Polls;
        State.Result = S_OK;
        return Passed && Invoke() == S_OK;
      };
      if (Vertex) {
        Passed &=
            !Info.GroupSize[0] && !Info.GroupSize[1] && !Info.GroupSize[2];
        if (Shader)
          Passed &= invokeTransportedVertex(Shader);
      } else
        Passed &= Invoke();
    }
    // The late close failure now hits this job's transport mapping, whose
    // charge (plus the ledger's per-reservation token) is conservatively
    // retained for the process lifetime.
    auto Retained =
        InjectClose ? UINT64(feme::warp::compilerTransportBytes(Count)) : 0;
    Passed &= feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
              After >= Before + Retained &&
              After - Before - Retained <= (InjectClose ? 64u : 0u);
    Before = After;
    std::printf("Compiler %s service case=%u result=0x%08x "
                "retired=1: %s\n",
                Vertex ? "vertex" : "compute", Case, unsigned(Result),
                Passed ? "PASS" : "FAIL");
    Good &= Passed;
  }
  auto CompileOnce = [&] {
    CompilerComputeRequest Request{Words, Count, DXIL, 0, Path, Transfer};
    auto Memory = feme::probe::getWarpMemoryCallbacks();
    FeMeWarpCompiledShaderInfo Info;
    Info.Memory = &Memory;
    void *Shader = nullptr;
    auto Result = compileShaderWorker(Request, &Shader, &Info);
    bool Compiled = Result == S_OK && Shader;
    FeMeWarpDestroyCompiledShader(Shader);
    return Compiled;
  };
  auto First = compilerWorkerProcessId();
  bool Reused = First && CompileOnce() && compilerWorkerProcessId() == First;
  bool Killed = false;
  if (HANDLE Victim =
          OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, First)) {
    Killed = TerminateProcess(Victim, 1) &&
             WaitForSingleObject(Victim, 5000) == WAIT_OBJECT_0;
    CloseHandle(Victim);
  }
  bool Relaunched = Killed && !compilerWorkerProcessId() && CompileOnce();
  auto Second = compilerWorkerProcessId();
  Relaunched &= Second && Second != First;
  bool Persistent = Reused && Relaunched &&
                    feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
                    After == Before;
  std::printf("Compiler %s service persistent reused=%u relaunched=%u "
              "retired=1: %s\n",
              Vertex ? "vertex" : "compute", unsigned(Reused),
              unsigned(Relaunched), Persistent ? "PASS" : "FAIL");
  Good &= Persistent;
  if (Vertex) {
    std::printf("Compiler vertex service transported=1 native=1 signature=1 "
                "retained=1 guards=1 snapshot=1 refusal=1 late-cleanup=1 "
                "primary=1 restored=1: %s\n",
                Good ? "PASS" : "FAIL");
    return Good;
  }
  std::printf("Compiler compute service generic-owner=1 snapshot=1 "
              "workspace-only=1 cancelled=1 recovery=1 adoption=1 "
              "late-cleanup=1 primary=1 restored=1: %s\n",
              Good ? "PASS" : "FAIL");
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
  return feme::warp::test::selectShaderProgram(
      Mapped.Data, static_cast<std::size_t>(Size.QuadPart), DXIL, Words, Count);
}
} // namespace

int wmain(int Argc, wchar_t **Argv) {
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
  _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
  if (Argc == 2 && !std::wcscmp(Argv[1], L"--runtime-stage"))
    return testRuntimeStageAdoption() && !CleanupFailures ? 0 : 1;
  if (Argc == 2 && !std::wcscmp(Argv[1], L"--signature-storage"))
    return testSignatureStorage() && !CleanupFailures ? 0 : 1;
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
  if (Argc == 4 && !std::wcscmp(Argv[2], L"--compile-service") &&
      !std::wcscmp(Argv[3], L"--acg")) {
    // Arbitrary Code Guard hosts (such as the D3D conformance harness) cannot
    // make code executable themselves; the worker must do it for them.
    PROCESS_MITIGATION_DYNAMIC_CODE_POLICY Policy{};
    Policy.ProhibitDynamicCode = 1;
    if (!SetProcessMitigationPolicy(ProcessDynamicCodePolicy, &Policy,
                                    sizeof(Policy)) ||
        !feme::warp::transport::dynamicCodeProhibited()) {
      std::fputs("Enable Arbitrary Code Guard failed\n", stderr);
      return 1;
    }
    Handle File, Mapping;
    View Mapped;
    const std::uint32_t *Words = nullptr;
    std::uint32_t Count = 0;
    if (!readInput(Argv[1], false, File, Mapping, Mapped, Words, Count)) {
      std::fputs("Invalid compiler service fixture\n", stderr);
      return 2;
    }
    bool Good = testCompilerService(Words, Count, false) && !CleanupFailures;
    std::printf("Compiler compute service under ACG: %s\n",
                Good ? "PASS" : "FAIL");
    return Good ? 0 : 1;
  }
  if ((Argc == 3 || (Argc == 4 && !std::wcscmp(Argv[3], L"--dxil"))) &&
      (!std::wcscmp(Argv[2], L"--compile-service") ||
       !std::wcscmp(Argv[2], L"--compile-stage"))) {
    Handle File, Mapping;
    View Mapped;
    const std::uint32_t *Words = nullptr;
    std::uint32_t Count = 0;
    bool DXIL = Argc == 4;
    if (!readInput(Argv[1], DXIL, File, Mapping, Mapped, Words, Count)) {
      std::fputs("Invalid compiler service fixture\n", stderr);
      return 2;
    }
    return testCompilerService(Words, Count, DXIL,
                               !std::wcscmp(Argv[2], L"--compile-stage")) &&
                   !CleanupFailures
               ? 0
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
      Good &= testStartupAdmission();
      Good &= testWorkerJoinFailure(Words, Count, DXIL, Bindings, Externals);
      Good &= testStartupCleanup();
      Good &=
          testDetachedStandardError(Words, Count, DXIL, Bindings, Externals);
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
        auto Expected = Before + supervisorScratchChargeBytes() +
                        artifactOwnerChargeBytes() +
                        transportChargeBytes(Count) + attributeChargeBytes();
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
}
