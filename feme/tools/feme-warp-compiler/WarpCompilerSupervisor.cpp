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
#include <new>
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
  feme::warp::CompilerMemoryLease Charge;
  CompilerSharedTransport &Shared;
  CompilerStartupImage &Image;
  unsigned *CleanupCounter;
  HANDLE Job = nullptr;
  CompilerHandle Process, Thread;
  bool Joined = false;
  bool Retired = false;
  explicit Child(HANDLE Job, const PROCESS_INFORMATION &Info,
                 feme::warp::CompilerMemoryLease &&Charge,
                 CompilerSharedTransport &Shared, CompilerStartupImage &Image,
                 unsigned *CleanupCounter)
      : Charge(std::move(Charge)), Shared(Shared), Image(Image),
        CleanupCounter(CleanupCounter), Job(Job),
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
      std::fputs("Retaining unretired worker private-commit allowance\n",
                 stderr);
      if (CleanupCounter)
        ++*CleanupCounter;
      Charge.retainLeakedBacking();
      Shared.retainUnretired();
      Image.retainUnretired();
    }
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
  feme::warp::CompilerMemoryLease WorkerCharge;
  Result = WorkerCharge.reserve(&Artifact.Memory, WorkerLimit);
  if (Result) {
    std::fputs("FeMe WARP compiler: worker window admission failed\n", stderr);
    return Result;
  }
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
  Child Process(Job.Value, Info, std::move(WorkerCharge), Shared, Image,
                CleanupCounter);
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
  bool TimedOut = false;
  ULONGLONG DeadlineElapsed = 0;
  HRESULT TransportResult = S_OK;
  Request RejectedOperation = Request::None;
  if (Config.WaitForResult) {
    HANDLE DoneOrExit[]{Done.Value, Process.Process.Value};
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
      auto TransferStatus = Config.TransferPacket
                                ? Config.TransferPacket(Artifact, M, Context)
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
      if (!SetEvent(Go.Value))
        return nativeFailure("Reply to compiler transfer");
    }
    if (Wait == WAIT_OBJECT_0) {
      bool ValidReply = Stage && M.StageAlive == 1 &&
                        validCompilerStageInfo(
                            M.Info, feme::cpu::ArtifactAbiVersion, 4, *Stage);
      if (ValidReply && Config.TransportCode)
        ValidReply = M.Reflection.Stage == unsigned(*Stage) &&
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
        Result = verifyLoader(Process.Process.Value, Image, CleanupCounter,
                              PathBuffer, "completion");
        if (Result != S_OK)
          return Result;
        Result = InitialStack.verify(Process.Process.Value, Image.StackBytes,
                                     "completion");
        if (Result != S_OK)
          return Result;
      }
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
