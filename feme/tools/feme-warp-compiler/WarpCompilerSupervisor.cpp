//===- WarpCompilerSupervisor.cpp - Admitted compiler jobs ----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "WarpCompilerSupervisor.h"
#include "WarpCompilerJobs.h"
#include "WarpCompilerLaunchStorage.h"
#include "WarpCompilerStartupImage.h"
#include "llvm/ADT/ArrayRef.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <psapi.h>
#include <utility>

using namespace feme::warp;
using namespace feme::warp::transport;
using namespace feme::warp::detail;

namespace {
struct WorkerStack {
  const void *Address = nullptr;
  void *Base = nullptr;

  HRESULT verify(HANDLE Process, SIZE_T ExpectedBytes,
                 const char *Phase) const {
    SIZE_T Bytes = 0;
    void *ObservedBase = nullptr;
    HRESULT Result = reservationBytes(Process, Address, Bytes, &ObservedBase);
    if (FAILED(Result))
      return Result;
    bool Good = ObservedBase == Base && Bytes == ExpectedBytes;
    std::printf(
        "Worker %s initial stack=%zu allowance=%zu stable-base=%u: %s\n", Phase,
        Bytes, ExpectedBytes, unsigned(ObservedBase == Base),
        Good ? "PASS" : "FAIL");
    return Good ? S_OK
                : imageFailure("Worker initial stack reservation changed");
  }
};

// Hosts without a standard error handle (GUI applications) give the worker
// NUL for its diagnostics.
HRESULT openWorkerDiagnostics(SECURITY_ATTRIBUTES &Security, HANDLE &Out) {
  HANDLE Error = GetStdHandle(STD_ERROR_HANDLE);
  if (Error && Error != INVALID_HANDLE_VALUE &&
      DuplicateHandle(GetCurrentProcess(), Error, GetCurrentProcess(), &Out, 0,
                      TRUE, DUPLICATE_SAME_ACCESS))
    return S_OK;
  Out = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    &Security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (Out != INVALID_HANDLE_VALUE)
    return S_OK;
  Out = nullptr;
  return nativeFailure("Open worker diagnostic handle");
}

// Under Arbitrary Code Guard this process cannot make transported code
// executable, so the worker receives a handle limited to protection changes.
HRESULT shareParentForCodeProtection(CompilerArtifact &Artifact, HANDLE Worker,
                                     Message &M) {
  if (!dynamicCodeProhibited())
    return S_OK;
  HANDLE Remote = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), Worker,
                       &Remote, PROCESS_VM_OPERATION, FALSE, 0))
    return nativeFailure("Share parent code protection with worker");
  M.ClientProcess = reinterpret_cast<ULONG_PTR>(Remote);
  Artifact.RemoteProtection = true;
  return S_OK;
}

HRESULT verifyStartup(const PROCESS_INFORMATION &Process,
                      const CompilerStartupImage &Image,
                      const wchar_t *ExpectedName,
                      llvm::MutableArrayRef<wchar_t> PathBuffer,
                      WorkerStack &InitialStack) {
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
  InitialStack.Address = reinterpret_cast<void *>(StackPointer - 1);
  auto Result = reservationBytes(Process.hProcess, InitialStack.Address, Stack,
                                 &InitialStack.Base);
  if (Result)
    return Result;
  for (ULONG_PTR Address = 0;;) {
    MEMORY_BASIC_INFORMATION Region{};
    if (VirtualQueryEx(Process.hProcess, reinterpret_cast<void *>(Address),
                       &Region, sizeof(Region)) != sizeof(Region))
      return nativeFailure("Find suspended worker image");
    if (Region.Type == MEM_IMAGE &&
        Region.BaseAddress == Region.AllocationBase) {
      auto Length =
          GetMappedFileNameW(Process.hProcess, Region.AllocationBase,
                             PathBuffer.data(), DWORD(PathBuffer.size()));
      if (!Length)
        return nativeFailure("Identify suspended worker image");
      if (Length == PathBuffer.size())
        return imageFailure("Truncated suspended worker image path");
      auto *Slash = std::wcsrchr(PathBuffer.data(), L'\\');
      if (Slash && !_wcsicmp(Slash + 1, ExpectedName)) {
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

HRESULT verifyLoader(HANDLE Process, const CompilerStartupImage &Image,
                     unsigned *CleanupCounter,
                     llvm::MutableArrayRef<wchar_t> PathBuffer,
                     const char *Phase) {
  HMODULE Modules[65]{};
  DWORD Needed = 0;
  if (!EnumProcessModules(Process, Modules, sizeof(Modules), &Needed))
    return nativeFailure("Enumerate loaded compiler images");
  if (Needed > sizeof(Modules) || Needed % sizeof(HMODULE)) {
    return imageFailure("Loaded compiler image capacity exceeded");
  }
  BY_HANDLE_FILE_INFORMATION Root{};
  if (!GetFileInformationByHandle(Image.File, &Root))
    return nativeFailure("Identify admitted compiler executable");
  bool SeenRoot = false, Good = true;
  std::array<bool, 64> SeenDLLs{};
  SIZE_T MappedBytes = 0;
  auto Count = unsigned(Needed / sizeof(HMODULE));
  for (unsigned I = 0; I < Count; ++I) {
    auto Length = GetModuleFileNameExW(Process, Modules[I], PathBuffer.data(),
                                       DWORD(PathBuffer.size()));
    if (!Length)
      return nativeFailure("Locate loaded compiler image");
    if (Length == PathBuffer.size())
      return imageFailure("Truncated loaded compiler image path");
    CompilerHandle File(CleanupCounter,
                        CreateFileW(PathBuffer.data(), GENERIC_READ,
                                    FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, nullptr));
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
    if (CompilerStartupImage::sameFile(Identity, Root)) {
      Good &= !SeenRoot && Bytes <= Image.ImageBytes;
      SeenRoot = Known = true;
    } else {
      for (unsigned J = 0; J < Image.DLLCount; ++J)
        if (CompilerStartupImage::sameFile(Identity, Image.DLLs[J].Identity)) {
          Known = !SeenDLLs[J] && Bytes <= Image.DLLs[J].Bytes;
          SeenDLLs[J] = true;
          break;
        }
    }
    if (!Known) {
      std::fprintf(stderr, "Unadmitted compiler image: %ls bytes=%zu\n",
                   PathBuffer.data(), Bytes);
      return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }
    MappedBytes += Bytes;
  }
  Good &= SeenRoot && MappedBytes <= Image.ImageBytes + Image.DLLBytes;
  std::printf("Worker %s images count=%u admitted-dlls=%u "
              "mapped-image-bytes=%zu allowance=%zu pinned=1: %s\n",
              Phase, Count, Image.DLLCount, MappedBytes,
              Image.ImageBytes + Image.DLLBytes, Good ? "PASS" : "FAIL");
  return Good ? S_OK : HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
}
struct Child {
  CompilerSharedTransport &Shared;
  CompilerStartupImage &Image;
  unsigned *CleanupCounter;
  HANDLE Job = nullptr;
  CompilerHandle Process, Thread;
  bool Joined = false;
  bool Retired = false;
  explicit Child(HANDLE Job, const PROCESS_INFORMATION &Info,
                 CompilerSharedTransport &Shared, CompilerStartupImage &Image,
                 unsigned *CleanupCounter)
      : Shared(Shared), Image(Image), CleanupCounter(CleanupCounter), Job(Job),
        Process(CleanupCounter, Info.hProcess),
        Thread(CleanupCounter, Info.hThread) {}
  ~Child() {
    if (!Joined) {
      if (!TerminateJobObject(Job, WorkerFailure)) {
        error("TerminateJobObject cleanup");
        if (CleanupCounter)
          ++*CleanupCounter;
      }
      if (WaitForSingleObject(Process.Value, 5000) != WAIT_OBJECT_0) {
        std::fputs("Compiler child cleanup did not join\n", stderr);
        if (CleanupCounter)
          ++*CleanupCounter;
      } else
        Joined = true;
    }
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION Accounting{};
    if (!Retired &&
        (!Joined || waitForCompilerJobRetirement(Job, Accounting) != S_OK)) {
      std::fputs("Retaining unretired worker transport and startup allowance\n",
                 stderr);
      if (CleanupCounter)
        ++*CleanupCounter;
      Shared.retainUnretired();
      Image.retainUnretired();
    }
  }
};
/// Serve packet transfers until the worker replies, exits, or times out, then
/// validate the reply and release the retained stage.
struct Exchange {
  CompilerArtifact &Artifact;
  const CompilerJobRequest &Config;
  Message &M;
  const std::optional<feme::ShaderStage> &Stage;
  HANDLE Job, Process, Go, Done;
  const CompilerStartupImage &Image;
  unsigned *CleanupCounter;
  llvm::MutableArrayRef<wchar_t> PathBuffer;
  const WorkerStack &InitialStack;
  bool TimedOut = false;
  bool Replied = false;
  ULONGLONG DeadlineElapsed = 0;
  HRESULT TransportResult = S_OK;
  Request RejectedOperation = Request::None;

  HRESULT run() {
    HANDLE DoneOrExit[]{Done, Process};
    DWORD Wait;
    auto Started = GetTickCount64();
    DWORD Timeout = Config.TimeoutMs;
    for (;;) {
      auto Elapsed = GetTickCount64() - Started;
      Wait = Elapsed >= Timeout
                 ? WAIT_TIMEOUT
                 : WaitForMultipleObjects(2, DoneOrExit, FALSE,
                                          Timeout - DWORD(Elapsed));
      if (Wait != WAIT_OBJECT_0 || M.Returned || !Config.TransportCode)
        break;
      auto MissingSymbols = Artifact.MissingSymbols;
      auto TransferStatus =
          Config.TransferPacket
              ? Config.TransferPacket(Artifact, M, Config.Context)
              : Artifact.transfer(M);
      bool MissingSymbol = TransferStatus == S_FALSE &&
                           M.Transfer.Operation == Request::Symbol &&
                           !M.Transfer.Address &&
                           Artifact.MissingSymbols == MissingSymbols + 1;
      if (TransferStatus > 0 && !MissingSymbol)
        TransferStatus = E_UNEXPECTED;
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
      if (!SetEvent(Go))
        return nativeFailure("Reply to compiler transfer");
    }
    if (Wait == WAIT_OBJECT_0) {
      bool ValidReply = Stage && M.StageAlive == 1 &&
                        validCompilerStageInfo(
                            M.Info, feme::cpu::ArtifactAbiVersion, 4, *Stage);
      if (ValidReply && Config.TransportCode)
        ValidReply = M.Reflection.Stage == M.Info.Stage &&
                     !M.Reflection.RequiresInvocationMutex &&
                     (*Stage != feme::ShaderStage::Compute ||
                      std::equal(std::begin(M.Info.GroupSize),
                                 std::end(M.Info.GroupSize),
                                 std::begin(M.Reflection.GroupSize)));
      if (M.Returned != 1 || (M.Result == S_OK && !ValidReply)) {
        std::fputs("Invalid compiler stage reply\n", stderr);
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
      }
      if (Config.TransportCode && M.Result == S_OK && TransportResult == S_OK &&
          !Artifact.valid(M))
        TransportResult = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
      // The worker is parked with the compiled stage still live. Recheck
      // before releasing it and before the completion observer can adopt code.
      if (M.Result == S_OK && TransportResult == S_OK) {
        auto Result = verifyLoader(Process, Image, CleanupCounter, PathBuffer,
                                   "completion");
        if (Result != S_OK)
          return Result;
        Result = InitialStack.verify(Process, Image.StackBytes, "completion");
        if (Result != S_OK)
          return Result;
      }
      if (!SetEvent(Go))
        return nativeFailure("Release retained compiled stage");
      Replied = true;
    } else if (Wait == WAIT_TIMEOUT) {
      TimedOut = true;
      if (!TerminateJobObject(Job, ERROR_TIMEOUT))
        return nativeFailure("Terminate timed-out compiler job");
      DeadlineElapsed = GetTickCount64() - Started;
    } else if (Wait == WAIT_FAILED) {
      return nativeFailure("Wait for compiler result");
    } else if (Wait != WAIT_OBJECT_0 + 1) {
      return imageFailure("Unexpected compiler result wait");
    }
    return S_OK;
  }
};

HRESULT runCompilerWorkerImpl(CompilerArtifact &Artifact,
                              const CompilerJobRequest &Config) {
  const auto *Words = Config.Words;
  auto Count = Config.Count;
  auto DXIL = Config.DXIL;
  auto Mode = Config.Mode;
  auto Bindings = Config.Bindings;
  auto Externals = Config.Externals;
  auto Transfer = Config.Transfer;
  auto Observe = Config.Observe;
  auto *Context = Config.Context;
  auto *CleanupCounter = Config.CleanupCounter;
  auto *Path = Config.Path;
  if (!Words || !Count || Count > MaxWords || !Transfer || !Path) {
    std::fputs("Invalid compiler transaction input\n", stderr);
    return E_INVALIDARG;
  }
  const auto Stage = compilerProgramStage(Words[0], DXIL);
  auto *Slash = std::wcsrchr(Path, L'\\');
  if (!Slash || !Slash[1]) {
    std::fputs("Invalid compiler worker path\n", stderr);
    return E_INVALIDARG;
  }
  const auto *ExpectedName = Slash + 1;
  constexpr std::size_t PathCapacity = 32768;
  TransportStorage Scratch(CleanupCounter);
  HRESULT Result =
      Scratch.reserve(&Artifact.Memory, PathCapacity * sizeof(wchar_t));
  if (Result)
    return Result;
  llvm::MutableArrayRef<wchar_t> PathBuffer(
      reinterpret_cast<wchar_t *>(Scratch.Data), PathCapacity);
  // The worker's private commit and image/stack extents are bounded by its job
  // limit, not charged to the device budget; only transported parent-side
  // storage is admitted.
  CompilerHandle Job(CleanupCounter, CreateJobObjectW(nullptr, nullptr));
  if (!Job.Value)
    return nativeFailure("CreateJobObjectW");
  Result = setCompilerJobLimits(Job.Value, WorkerLimit);
  if (Result)
    return Result;
  SIZE_T EnforcedLimit = WorkerLimit;
  SECURITY_ATTRIBUTES Security{sizeof(Security), nullptr, TRUE};
  CompilerSharedTransport Shared(CleanupCounter);
  Result = Shared.initialize(compilerTransportBytes(Count), Security,
                             &Artifact.Memory);
  if (Result)
    return Result;
  CompilerHandle Ready(CleanupCounter,
                       CreateEventW(&Security, FALSE, FALSE, nullptr));
  if (!Ready.Value)
    return nativeFailure("Create compiler ready event");
  CompilerHandle Go(CleanupCounter,
                    CreateEventW(&Security, FALSE, FALSE, nullptr));
  if (!Go.Value)
    return nativeFailure("Create compiler go event");
  CompilerHandle Done(CleanupCounter,
                      CreateEventW(&Security, FALSE, FALSE, nullptr));
  if (!Done.Value)
    return nativeFailure("Create compiler done event");
  CompilerHandle Null(
      CleanupCounter,
      CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                  &Security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  if (Null.Value == INVALID_HANDLE_VALUE)
    return nativeFailure("Create compiler null input");
  CompilerHandle Diagnostics(CleanupCounter);
  Result = openWorkerDiagnostics(Security, Diagnostics.Value);
  if (Result)
    return Result;
  auto &M = *new (Shared.Data) Message;
  M.Words = Count;
  M.DXIL = DXIL;
  M.Info.Phase = Config.Phase;
  M.Bindings = Bindings;
  M.Externals = Externals;
  M.Mode = Mode;
  auto *Input = reinterpret_cast<std::uint32_t *>(&M + 1);
  std::memcpy(Input, Words, SIZE_T(Count) * 4);
  auto *Tail = reinterpret_cast<unsigned char *>(Input + Count);
  std::memcpy(Tail, CompilerArtifact::Guard.data(),
              CompilerArtifact::Guard.size());
  CompilerProcessAttributes Attr(CleanupCounter);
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

  if (swprintf_s(PathBuffer.data(), PathBuffer.size(),
                 L"\"%s\" --worker %llu %llu %llu %llu", Path,
                 static_cast<unsigned long long>(
                     reinterpret_cast<ULONG_PTR>(Shared.Mapping)),
                 static_cast<unsigned long long>(
                     reinterpret_cast<ULONG_PTR>(Ready.Value)),
                 static_cast<unsigned long long>(
                     reinterpret_cast<ULONG_PTR>(Go.Value)),
                 static_cast<unsigned long long>(
                     reinterpret_cast<ULONG_PTR>(Done.Value))) < 0)
    return imageFailure("Format worker command");
  CompilerStartupImage Image(Artifact.Memory, Transfer, CleanupCounter);
  Image.ChargeExtents = false;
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
  if (!CreateProcessW(Path, PathBuffer.data(), nullptr, nullptr, TRUE,
                      CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT |
                          CREATE_NO_WINDOW,
                      nullptr, nullptr, &Startup.StartupInfo, &Info))
    return nativeFailure("CreateProcessW compiler worker");
  Child Process(Job.Value, Info, Shared, Image, CleanupCounter);
  WorkerStack InitialStack;
  Result = verifyStartup(Info, Image, ExpectedName, PathBuffer, InitialStack);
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
      (Observed.BasicLimitInformation.LimitFlags & CompilerWorkerLimitFlags) !=
          CompilerWorkerLimitFlags ||
      Observed.BasicLimitInformation.ActiveProcessLimit != 1)
    return imageFailure("Verify creation-time memory limits");
  Result = shareParentForCodeProtection(Artifact, Process.Process.Value, M);
  if (Result)
    return Result;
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
  Result =
      verifyLoader(Process.Process.Value, Image, CleanupCounter, PathBuffer,
                   "loaded");
  if (Result)
    return Result;
  Result =
      InitialStack.verify(Process.Process.Value, Image.StackBytes, "loaded");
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
  if (Config.OnReady) {
    Result = Config.OnReady(Job.Value, Process.Process.Value, M, EnforcedLimit,
                            Context);
    if (Result > 0) {
      std::fputs("Invalid compiler-ready callback result\n", stderr);
      Result = E_UNEXPECTED;
    }
    if (Result)
      return Result;
  }
  if (!SetEvent(Go.Value))
    return nativeFailure("Release compiler worker");
  Exchange X{Artifact,       Config,     M,
             Stage,          Job.Value,  Process.Process.Value,
             Go.Value,       Done.Value, Image,
             CleanupCounter, PathBuffer, InitialStack};
  if (Config.WaitForResult) {
    Result = X.run();
    if (Result)
      return Result;
  }
  bool TimedOut = X.TimedOut;
  ULONGLONG DeadlineElapsed = X.DeadlineElapsed;
  HRESULT TransportResult = X.TransportResult;
  Request RejectedOperation = X.RejectedOperation;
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
  Result = waitForCompilerJobRetirement(Job.Value, Accounting);
  if (Result)
    return Result;
  Process.Retired = true;
  bool Good =
      Accounting.TotalProcesses == 1 && !Accounting.ActiveProcesses &&
      Observed.ProcessMemoryLimit == EnforcedLimit &&
      Observed.JobMemoryLimit == EnforcedLimit &&
      (Observed.BasicLimitInformation.LimitFlags & CompilerWorkerLimitFlags) ==
          CompilerWorkerLimitFlags &&
      Observed.PeakProcessMemoryUsed &&
      Observed.PeakProcessMemoryUsed <= WorkerLimit &&
      Observed.PeakJobMemoryUsed && Observed.PeakJobMemoryUsed <= WorkerLimit &&
      M.Signature == Magic && M.Version == ProtocolVersion &&
      M.Words == Count && M.Mode == Mode && M.DXIL == unsigned(DXIL) &&
      M.Limit == EnforcedLimit && M.Bindings == unsigned(Bindings) &&
      M.Externals == unsigned(Externals) &&
      std::memcmp(Input, Words, SIZE_T(Count) * 4) == 0 &&
      std::memcmp(Tail, CompilerArtifact::Guard.data(),
                  CompilerArtifact::Guard.size()) == 0 &&
      Artifact.guardsIntact();
  std::printf(
      "Job detail total=%lu signature=%x words=%u/%u input=%d guard=%d "
      "calibration=%ld error=%lu stage=%u group=%u,%u,%u destroyed=%ld\n",
      Accounting.TotalProcesses, M.Signature, M.Words, Count,
      std::memcmp(Input, Words, SIZE_T(Count) * 4),
      std::memcmp(Tail, CompilerArtifact::Guard.data(),
                  CompilerArtifact::Guard.size()),
      M.Calibration, M.Error, M.Info.Stage, M.Info.GroupSize[0],
      M.Info.GroupSize[1], M.Info.GroupSize[2], M.Destroyed);
  if (!Good)
    return imageFailure("Invalid retired compiler transaction");
  Result = compilerExitResult(M, Exit, TimedOut, TransportResult);
  if (Result == S_OK && M.Returned &&
      (M.Entered != 1 || M.Destroyed != 1 || M.StageAlive != 1 || !Stage ||
       !validCompilerStageInfo(M.Info, feme::cpu::ArtifactAbiVersion, 4,
                               *Stage) ||
       (Config.TransportCode && !Artifact.valid(M))))
    Result = imageFailure("Invalid final compiler artifact");
  if (Observe)
    Observe({Artifact, M, Result, TransportResult, Exit, TimedOut,
             RejectedOperation, Observed, Accounting, DeadlineElapsed},
            Context);
  return Result;
}

/// Session-owned handles report cleanup failures here; the transaction that
/// tears a session down forwards new failures to its own counter.
unsigned SessionCleanupFailures = 0;

/// The process-lifetime worker. Its job, control mapping and events are fixed
/// per-process overhead; per-launch scratch is charged to the triggering
/// device and every per-job transport to the requesting device.
struct PersistentSession {
  CompilerHandle Job{&SessionCleanupFailures};
  CompilerHandle Process{&SessionCleanupFailures};
  CompilerHandle Thread{&SessionCleanupFailures};
  CompilerHandle ControlMapping{&SessionCleanupFailures};
  CompilerHandle Ready{&SessionCleanupFailures};
  CompilerHandle Go{&SessionCleanupFailures};
  CompilerHandle Done{&SessionCleanupFailures};
  CompilerHandle Null{&SessionCleanupFailures};
  CompilerHandle Diagnostics{&SessionCleanupFailures};
  PersistentControl *Control = nullptr;
  CompilerStartupImage Image;
  WorkerStack InitialStack;
  DWORD ProcessId = 0;
  std::unique_ptr<wchar_t[]> Path;
  bool Retired = false;

  PersistentSession(const FeMeWarpMemoryCallbacks &Memory,
                    CompilerMemoryTransferCallback Transfer)
      : Image(Memory, Transfer, &SessionCleanupFailures) {
    Image.ChargeExtents = false;
  }
  PersistentSession(const PersistentSession &) = delete;
  ~PersistentSession() {
    if (Control && !UnmapViewOfFile(Control)) {
      error("Unmap persistent compiler control");
      ++SessionCleanupFailures;
    }
  }

  bool alive() const {
    return Process.Value &&
           WaitForSingleObject(Process.Value, 0) == WAIT_TIMEOUT;
  }

  /// Terminate and retire the worker. False means the worker may still
  /// reference parent-owned storage, so the session must be leaked.
  bool retire() {
    if (Retired || !Job.Value)
      return true;
    if (!TerminateJobObject(Job.Value, WorkerFailure)) {
      error("Terminate persistent compiler job");
      ++SessionCleanupFailures;
    }
    if (Process.Value &&
        WaitForSingleObject(Process.Value, 5000) != WAIT_OBJECT_0) {
      std::fputs("Persistent compiler worker did not join\n", stderr);
      ++SessionCleanupFailures;
      return false;
    }
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION Accounting{};
    if (waitForCompilerJobRetirement(Job.Value, Accounting) != S_OK) {
      ++SessionCleanupFailures;
      return false;
    }
    Retired = true;
    return true;
  }
};

SRWLOCK SessionLock = SRWLOCK_INIT;
PersistentSession *Session = nullptr;

/// Tear down the current session. Returns false, leaking the session and its
/// pins, when the worker's retirement cannot be verified.
bool destroySession() {
  if (!Session)
    return true;
  auto *Current = std::exchange(Session, nullptr);
  if (!Current->retire()) {
    std::fputs("Retaining unretired persistent compiler worker\n", stderr);
    Current->Image.retainUnretired();
    return false;
  }
  delete Current;
  return true;
}

HRESULT launchSession(CompilerArtifact &Artifact,
                      const CompilerJobRequest &Config,
                      const wchar_t *ExpectedName,
                      llvm::MutableArrayRef<wchar_t> PathBuffer) {
  auto *CleanupCounter = &SessionCleanupFailures;
  auto PathLength = std::wcslen(Config.Path);
  std::unique_ptr<wchar_t[]> SavedPath(new (std::nothrow)
                                           wchar_t[PathLength + 1]);
  auto *Next =
      new (std::nothrow) PersistentSession(Artifact.Memory, Config.Transfer);
  if (!SavedPath || !Next) {
    delete Next;
    return E_OUTOFMEMORY;
  }
  std::wmemcpy(SavedPath.get(), Config.Path, PathLength + 1);
  Next->Path = std::move(SavedPath);
  Session = Next;
  auto &S = *Next;
  S.Job.Value = CreateJobObjectW(nullptr, nullptr);
  if (!S.Job.Value)
    return nativeFailure("CreateJobObjectW");
  HRESULT Result = setCompilerJobLimits(S.Job.Value, WorkerLimit);
  if (Result)
    return Result;
  SECURITY_ATTRIBUTES Security{sizeof(Security), nullptr, TRUE};
  S.ControlMapping.Value =
      CreateFileMappingW(INVALID_HANDLE_VALUE, &Security, PAGE_READWRITE, 0,
                         DWORD(sizeof(PersistentControl)), nullptr);
  if (!S.ControlMapping.Value)
    return nativeFailure("Create persistent compiler control");
  S.Control = static_cast<PersistentControl *>(
      MapViewOfFile(S.ControlMapping.Value, FILE_MAP_ALL_ACCESS, 0, 0,
                    sizeof(PersistentControl)));
  if (!S.Control)
    return nativeFailure("Map persistent compiler control");
  new (S.Control) PersistentControl;
  for (auto *Event : {&S.Ready, &S.Go, &S.Done}) {
    Event->Value = CreateEventW(&Security, FALSE, FALSE, nullptr);
    if (!Event->Value)
      return nativeFailure("Create persistent compiler event");
  }
  S.Null.Value =
      CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                  &Security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (S.Null.Value == INVALID_HANDLE_VALUE)
    return nativeFailure("Create compiler null input");
  Result = openWorkerDiagnostics(Security, S.Diagnostics.Value);
  if (Result)
    return Result;
  CompilerProcessAttributes Attr(CleanupCounter);
  Result = Attr.initialize(&Artifact.Memory);
  if (Result)
    return Result;
  HANDLE Handles[]{S.ControlMapping.Value, S.Ready.Value, S.Go.Value,
                   S.Done.Value,           S.Null.Value,  S.Diagnostics.Value};
  if (!UpdateProcThreadAttribute(Attr.Data, 0,
                                 PROC_THREAD_ATTRIBUTE_HANDLE_LIST, Handles,
                                 sizeof(Handles), nullptr, nullptr) ||
      !UpdateProcThreadAttribute(Attr.Data, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST,
                                 &S.Job.Value, sizeof(S.Job.Value), nullptr,
                                 nullptr))
    return nativeFailure("Set creation-time job and handle list");
  if (swprintf_s(PathBuffer.data(), PathBuffer.size(),
                 L"\"%s\" --persistent %llu %llu %llu %llu", Config.Path,
                 static_cast<unsigned long long>(
                     reinterpret_cast<ULONG_PTR>(S.ControlMapping.Value)),
                 static_cast<unsigned long long>(
                     reinterpret_cast<ULONG_PTR>(S.Ready.Value)),
                 static_cast<unsigned long long>(
                     reinterpret_cast<ULONG_PTR>(S.Go.Value)),
                 static_cast<unsigned long long>(
                     reinterpret_cast<ULONG_PTR>(S.Done.Value))) < 0)
    return imageFailure("Format worker command");
  Result = S.Image.initialize(Config.Path);
  // Dependency inspection used the triggering device's callbacks only for
  // transient scratch; the session must not retain them.
  S.Image.Memory = {};
  S.Image.Transfer = nullptr;
  if (Result)
    return Result;
  STARTUPINFOEXW Startup{};
  Startup.StartupInfo.cb = sizeof(Startup);
  Startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  Startup.StartupInfo.hStdInput = S.Null.Value;
  Startup.StartupInfo.hStdOutput = S.Diagnostics.Value;
  Startup.StartupInfo.hStdError = S.Diagnostics.Value;
  Startup.lpAttributeList = Attr.Data;
  PROCESS_INFORMATION Info{};
  if (!CreateProcessW(Config.Path, PathBuffer.data(), nullptr, nullptr, TRUE,
                      CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT |
                          CREATE_NO_WINDOW,
                      nullptr, nullptr, &Startup.StartupInfo, &Info))
    return nativeFailure("CreateProcessW compiler worker");
  S.Process.Value = Info.hProcess;
  S.Thread.Value = Info.hThread;
  S.ProcessId = Info.dwProcessId;
  Result =
      verifyStartup(Info, S.Image, ExpectedName, PathBuffer, S.InitialStack);
  if (Result)
    return Result;
  BOOL InJob = FALSE;
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION Observed{};
  if (!IsProcessInJob(S.Process.Value, S.Job.Value, &InJob))
    return nativeFailure("Read compiler creation-time job");
  if (!QueryInformationJobObject(S.Job.Value, JobObjectExtendedLimitInformation,
                                 &Observed, sizeof(Observed), nullptr))
    return nativeFailure("Read compiler creation-time limits");
  if (!InJob || Observed.ProcessMemoryLimit != WorkerLimit ||
      Observed.JobMemoryLimit != WorkerLimit ||
      (Observed.BasicLimitInformation.LimitFlags & CompilerWorkerLimitFlags) !=
          CompilerWorkerLimitFlags ||
      Observed.BasicLimitInformation.ActiveProcessLimit != 1)
    return imageFailure("Verify creation-time memory limits");
  if (ResumeThread(S.Thread.Value) == DWORD(-1))
    return nativeFailure("ResumeThread");
  HANDLE ReadyOrExit[]{S.Ready.Value, S.Process.Value};
  auto Wait = WaitForMultipleObjects(2, ReadyOrExit, FALSE, 30000);
  if (Wait == WAIT_FAILED)
    return nativeFailure("Wait for persistent compiler");
  if (Wait == WAIT_TIMEOUT) {
    std::fputs("Compiler initialization deadline exceeded\n", stderr);
    return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
  }
  if (Wait != WAIT_OBJECT_0) {
    std::fputs("Compiler exited before initialization\n", stderr);
    return E_FAIL;
  }
  if (S.Control->Started != 1 || S.Control->Jobs != 0)
    return imageFailure("Invalid persistent compiler start");
  return S_OK;
}

HRESULT runPersistentImpl(CompilerArtifact &Artifact,
                          const CompilerJobRequest &Config) {
  const auto *Words = Config.Words;
  auto Count = Config.Count;
  auto *CleanupCounter = Config.CleanupCounter;
  const auto *Path = Config.Path;
  if (!Words || !Count || Count > MaxWords || !Config.Transfer || !Path ||
      Config.OnReady || !Config.WaitForResult) {
    std::fputs("Invalid compiler transaction input\n", stderr);
    return E_INVALIDARG;
  }
  const auto Stage = compilerProgramStage(Words[0], Config.DXIL);
  auto *Slash = std::wcsrchr(Path, L'\\');
  if (!Slash || !Slash[1]) {
    std::fputs("Invalid compiler worker path\n", stderr);
    return E_INVALIDARG;
  }
  constexpr std::size_t PathCapacity = 32768;
  TransportStorage Scratch(CleanupCounter);
  HRESULT Result =
      Scratch.reserve(&Artifact.Memory, PathCapacity * sizeof(wchar_t));
  if (Result)
    return Result;
  llvm::MutableArrayRef<wchar_t> PathBuffer(
      reinterpret_cast<wchar_t *>(Scratch.Data), PathCapacity);
  // Transported per-job storage is admitted before any worker is launched.
  SECURITY_ATTRIBUTES Private{sizeof(Private), nullptr, FALSE};
  CompilerSharedTransport Shared(CleanupCounter);
  Result = Shared.initialize(compilerTransportBytes(Count), Private,
                             &Artifact.Memory);
  if (Result)
    return Result;
  auto &M = *new (Shared.Data) Message;
  M.Words = Count;
  M.DXIL = Config.DXIL;
  M.Info.Phase = Config.Phase;
  M.Bindings = Config.Bindings;
  M.Externals = Config.Externals;
  M.Mode = Config.Mode;
  auto *Input = reinterpret_cast<std::uint32_t *>(&M + 1);
  std::memcpy(Input, Words, SIZE_T(Count) * 4);
  auto *Tail = reinterpret_cast<unsigned char *>(Input + Count);
  std::memcpy(Tail, CompilerArtifact::Guard.data(),
              CompilerArtifact::Guard.size());

  AcquireSRWLockExclusive(&SessionLock);
  auto SessionFailures = SessionCleanupFailures;
  struct Transaction {
    CompilerSharedTransport &Shared;
    unsigned *CleanupCounter;
    unsigned SessionFailures;
    bool Clean = false;
    ~Transaction() {
      if (!Clean && !destroySession())
        Shared.retainUnretired();
      if (CleanupCounter)
        *CleanupCounter += SessionCleanupFailures - SessionFailures;
      ReleaseSRWLockExclusive(&SessionLock);
    }
  } T{Shared, CleanupCounter, SessionFailures};
  if (Session && (!Session->alive() || _wcsicmp(Session->Path.get(), Path)) &&
      !destroySession())
    return imageFailure("Retire stale persistent compiler worker");
  bool Launched = !Session;
  if (Launched) {
    Result = launchSession(Artifact, Config, Slash + 1, PathBuffer);
    if (Result)
      return Result;
  }
  if (Config.FreshWorker)
    *Config.FreshWorker = Launched;
  auto &S = *Session;
  HANDLE Remote = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), Shared.Mapping, S.Process.Value,
                       &Remote, 0, FALSE, DUPLICATE_SAME_ACCESS))
    return nativeFailure("Share compiler transport with worker");
  Result = shareParentForCodeProtection(Artifact, S.Process.Value, M);
  if (Result)
    return Result;
  auto Jobs = S.Control->Jobs;
  InterlockedExchange64(reinterpret_cast<LONG64 *>(&S.Control->Transport),
                        LONG64(reinterpret_cast<ULONG_PTR>(Remote)));
  if (!SetEvent(S.Go.Value))
    return nativeFailure("Start persistent compiler job");
  HANDLE ReadyOrExit[]{S.Ready.Value, S.Process.Value};
  auto Wait = WaitForMultipleObjects(2, ReadyOrExit, FALSE, 30000);
  if (Wait == WAIT_FAILED)
    return nativeFailure("Wait for loaded compiler");
  if (Wait == WAIT_TIMEOUT) {
    std::fputs("Compiler initialization deadline exceeded\n", stderr);
    return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
  }
  if (Wait != WAIT_OBJECT_0) {
    std::fputs("Compiler exited before initialization\n", stderr);
    return E_FAIL;
  }
  if (M.Started != 1 || M.Initialized != 1)
    return imageFailure("Invalid initialized compiler reply");
  Result = verifyLoader(S.Process.Value, S.Image, CleanupCounter, PathBuffer,
                        "loaded");
  if (Result)
    return Result;
  Result = S.InitialStack.verify(S.Process.Value, S.Image.StackBytes, "loaded");
  if (Result)
    return Result;
  struct {
    DWORD NumberOfAssignedProcesses = 0, NumberOfProcessIdsInList = 0;
    ULONG_PTR ProcessIdList[8]{};
  } Members;
  if (!QueryInformationJobObject(S.Job.Value, JobObjectBasicProcessIdList,
                                 &Members, sizeof(Members), nullptr))
    return nativeFailure("Read compiler job membership");
  if (Members.NumberOfAssignedProcesses != 1 ||
      Members.NumberOfProcessIdsInList != 1 ||
      Members.ProcessIdList[0] != S.ProcessId)
    return imageFailure("Verify sole live compiler worker");
  if (!SetEvent(S.Go.Value))
    return nativeFailure("Release compiler worker");
  Exchange X{Artifact,    Config,          M,          Stage,
             S.Job.Value, S.Process.Value, S.Go.Value, S.Done.Value,
             S.Image,     CleanupCounter,  PathBuffer, S.InitialStack};
  Result = X.run();
  if (Result)
    return Result;
  // A clean job leaves the worker parked: it acknowledges idle only after
  // destroying its stage and closing its view of this job's transport.
  bool Idle = false;
  if (X.Replied) {
    Wait = WaitForMultipleObjects(2, ReadyOrExit, FALSE, 30000);
    if (Wait == WAIT_FAILED)
      return nativeFailure("Wait for idle compiler");
    if (Wait == WAIT_TIMEOUT) {
      std::fputs("Compiler idle deadline exceeded\n", stderr);
      return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    }
    Idle = Wait == WAIT_OBJECT_0;
  }
  DWORD Exit = 0;
  if (!Idle) {
    auto Joined = WaitForSingleObject(S.Process.Value, 30000);
    if (Joined == WAIT_FAILED)
      return nativeFailure("Join compiler worker");
    if (Joined != WAIT_OBJECT_0) {
      std::fputs("Compiler join deadline exceeded\n", stderr);
      return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    }
  }
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION Observed{};
  if (!GetExitCodeProcess(S.Process.Value, &Exit) ||
      !QueryInformationJobObject(S.Job.Value, JobObjectExtendedLimitInformation,
                                 &Observed, sizeof(Observed), nullptr))
    return nativeFailure("Read compiler exit and peak");
  JOBOBJECT_BASIC_ACCOUNTING_INFORMATION Accounting{};
  if (Idle) {
    if (Exit != STILL_ACTIVE)
      return imageFailure("Idle compiler worker exited");
    Exit = 0;
    if (!QueryInformationJobObject(S.Job.Value,
                                   JobObjectBasicAccountingInformation,
                                   &Accounting, sizeof(Accounting), nullptr))
      return nativeFailure("Read compiler job accounting");
  } else {
    Result = waitForCompilerJobRetirement(S.Job.Value, Accounting);
    if (Result)
      return Result;
    S.Retired = true;
  }
  bool Good =
      Accounting.TotalProcesses == 1 &&
      Accounting.ActiveProcesses == DWORD(Idle) &&
      (!Idle || S.Control->Jobs == Jobs + 1) &&
      Observed.ProcessMemoryLimit == WorkerLimit &&
      Observed.JobMemoryLimit == WorkerLimit &&
      (Observed.BasicLimitInformation.LimitFlags & CompilerWorkerLimitFlags) ==
          CompilerWorkerLimitFlags &&
      Observed.PeakProcessMemoryUsed &&
      Observed.PeakProcessMemoryUsed <= WorkerLimit &&
      Observed.PeakJobMemoryUsed && Observed.PeakJobMemoryUsed <= WorkerLimit &&
      M.Signature == Magic && M.Version == ProtocolVersion &&
      M.Words == Count && M.Mode == Config.Mode &&
      M.DXIL == unsigned(Config.DXIL) && M.Limit == WorkerLimit &&
      M.Bindings == unsigned(Config.Bindings) &&
      M.Externals == unsigned(Config.Externals) &&
      std::memcmp(Input, Words, SIZE_T(Count) * 4) == 0 &&
      std::memcmp(Tail, CompilerArtifact::Guard.data(),
                  CompilerArtifact::Guard.size()) == 0 &&
      Artifact.guardsIntact();
  std::printf(
      "Job detail total=%lu signature=%x words=%u/%u input=%d guard=%d "
      "calibration=%ld error=%lu stage=%u group=%u,%u,%u destroyed=%ld\n",
      Accounting.TotalProcesses, M.Signature, M.Words, Count,
      std::memcmp(Input, Words, SIZE_T(Count) * 4),
      std::memcmp(Tail, CompilerArtifact::Guard.data(),
                  CompilerArtifact::Guard.size()),
      M.Calibration, M.Error, M.Info.Stage, M.Info.GroupSize[0],
      M.Info.GroupSize[1], M.Info.GroupSize[2], M.Destroyed);
  if (!Good)
    return imageFailure("Invalid persistent compiler transaction");
  Result = compilerExitResult(M, Exit, X.TimedOut, X.TransportResult);
  if (Result == S_OK && M.Returned &&
      (M.Entered != 1 || M.Destroyed != 1 || M.StageAlive != 1 || !Stage ||
       !validCompilerStageInfo(M.Info, feme::cpu::ArtifactAbiVersion, 4,
                               *Stage) ||
       (Config.TransportCode && !Artifact.valid(M))))
    Result = imageFailure("Invalid final compiler artifact");
  // Only a worker that completed this job cleanly, without memory pressure,
  // may serve the next one.
  T.Clean = Idle && Result != E_OUTOFMEMORY;
  if (Config.Observe)
    Config.Observe({Artifact, M, Result, X.TransportResult, Exit, X.TimedOut,
                    X.RejectedOperation, Observed, Accounting,
                    X.DeadlineElapsed},
                   Config.Context);
  return Result;
}

} // namespace

std::size_t feme::warp::compilerTransportBytes(std::uint32_t Count) {
  return allocationBytes(sizeof(Message) + SIZE_T(Count) * 4 +
                         CompilerArtifact::Guard.size());
}

std::int32_t feme::warp::runCompilerWorker(CompilerArtifact &Artifact,
                                           const CompilerJobRequest &Request) {
  unsigned JobFailures = 0;
  auto Local = Request;
  auto *Counter = Local.CleanupCounter;
  auto Before = Counter ? *Counter : 0;
  Local.CleanupCounter = &JobFailures;
  auto Result = runCompilerWorkerImpl(Artifact, Local);
  bool Failed = JobFailures || (Counter && *Counter != Before);
  if (Counter)
    *Counter += JobFailures;
  return Result == S_OK && Failed ? E_FAIL : Result;
}

std::int32_t
feme::warp::runPersistentCompilerWorker(CompilerArtifact &Artifact,
                                        const CompilerJobRequest &Request) {
  unsigned JobFailures = 0;
  auto Local = Request;
  auto *Counter = Local.CleanupCounter;
  auto Before = Counter ? *Counter : 0;
  Local.CleanupCounter = &JobFailures;
  auto Result = runPersistentImpl(Artifact, Local);
  bool Failed = JobFailures || (Counter && *Counter != Before);
  if (Counter)
    *Counter += JobFailures;
  return Result == S_OK && Failed ? E_FAIL : Result;
}

DWORD feme::warp::compilerWorkerProcessId() {
  AcquireSRWLockShared(&SessionLock);
  DWORD Id = Session && Session->alive() ? Session->ProcessId : 0;
  ReleaseSRWLockShared(&SessionLock);
  return Id;
}
