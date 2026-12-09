//===- WarpCompilerIsolationTest.cpp - Compiler isolation test
//--------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "..\..\utils\windows-adapter-bootstrap\WarpShaderCompilerABI.h"

#ifdef FEME_WARP_ISOLATION_WORKER
#include "llvm/Support/ErrorHandling.h"
#endif

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <new>

#include <Windows.h>
#include <psapi.h>

namespace {
constexpr SIZE_T WorkerLimit = 256 * 1024 * 1024;
constexpr DWORD WorkerOOM = 0xe0460001;
constexpr DWORD WorkerFailure = 37;
constexpr std::uint32_t Magic = 0x464a4f42;
constexpr std::uint32_t MaxWords = 4 * 1024 * 1024;
#ifndef FEME_WARP_ISOLATION_WORKER
constexpr DWORD WorkerLimitFlags =
    JOB_OBJECT_LIMIT_PROCESS_MEMORY | JOB_OBJECT_LIMIT_JOB_MEMORY |
    JOB_OBJECT_LIMIT_ACTIVE_PROCESS | JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
constexpr std::array<unsigned char, 16> Guard{
    0x51, 0x73, 0x98, 0xaf, 0x01, 0x29, 0xb7, 0xc3,
    0x42, 0x64, 0x86, 0xa8, 0x13, 0x35, 0x57, 0x79};
#endif
unsigned CleanupFailures = 0;

enum class Control : std::uint32_t {
  Calibrate,
  Compile,
  TightCompile,
  Exit,
  Timeout,
  InvalidProgram
};

struct Message {
  std::uint32_t Signature = Magic;
  std::uint32_t Version = 1;
  std::uint32_t Words = 0;
  std::uint32_t DXIL = 0;
  Control Mode = Control::Compile;
  SIZE_T Limit = WorkerLimit;
  LONG Started = 0;
  LONG Initialized = 0;
  LONG Entered = 0;
  LONG MemoryFailure = 0;
  LONG Returned = 0;
  LONG StageAlive = 0;
  LONG Destroyed = 0;
  LONG Calibration = 0;
  HRESULT Result = E_UNEXPECTED;
  DWORD Error = 0;
  FeMeWarpCompiledShaderInfo Info;
};

bool error(const char *Operation) {
  std::fprintf(stderr, "%s failed: %lu\n", Operation, GetLastError());
  return false;
}

#ifndef FEME_WARP_ISOLATION_WORKER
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
struct Attributes {
  LPPROC_THREAD_ATTRIBUTE_LIST Data = nullptr;
  bool Initialized = false;
  ~Attributes() {
    if (Initialized)
      DeleteProcThreadAttributeList(Data);
    if (Data && !HeapFree(GetProcessHeap(), 0, Data)) {
      error("HeapFree attributes");
      ++CleanupFailures;
    }
  }
};

struct Child {
  HANDLE Job = nullptr;
  Handle Process, Thread;
  bool Joined = false;
  explicit Child(HANDLE Job, const PROCESS_INFORMATION &Info)
      : Job(Job), Process(Info.hProcess), Thread(Info.hThread) {}
  ~Child() {
    if (!Joined) {
      if (!TerminateJobObject(Job, WorkerFailure)) {
        error("TerminateJobObject cleanup");
        ++CleanupFailures;
      }
      if (WaitForSingleObject(Process.Value, 5000) != WAIT_OBJECT_0) {
        std::fputs("Compiler child cleanup did not join\n", stderr);
        ++CleanupFailures;
      }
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

int worker(HANDLE Mapping, HANDLE Ready, HANDLE Go, HANDLE Done) {
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
  _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
  View Shared;
  Shared.Data = MapViewOfFile(Mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0);
  if (!Shared.Data)
    return 2;
  auto &M = *static_cast<Message *>(Shared.Data);
  WorkerMessage = &M;
  WorkerHandlers Handlers;
  if (M.Signature != Magic || M.Version != 1 || M.Words < 2 ||
      M.Words > MaxWords || M.DXIL > 1)
    return 2;
  InterlockedExchange(&M.Started, 1);
  auto Compile = M.DXIL ? FeMeWarpCompileDXILProgram : FeMeWarpCompileRawDXBC;
  InterlockedExchange(&M.Initialized, 1);
  if (!SetEvent(Ready) || WaitForSingleObject(Go, 30000) != WAIT_OBJECT_0)
    return 2;
  if (M.Mode == Control::Exit)
    return WorkerFailure;
  if (M.Mode == Control::Timeout)
    Sleep(INFINITE);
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
    M.Result = Compile(reinterpret_cast<const std::uint32_t *>(&M + 1), Count,
                       &Shader, &M.Info);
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

bool setLimits(HANDLE Job, SIZE_T Bytes) {
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION Limits{};
  Limits.BasicLimitInformation.LimitFlags = WorkerLimitFlags;
  Limits.BasicLimitInformation.ActiveProcessLimit = 1;
  Limits.ProcessMemoryLimit = Limits.JobMemoryLimit = Bytes;
  return SetInformationJobObject(Job, JobObjectExtendedLimitInformation,
                                 &Limits, sizeof(Limits)) ||
         error("SetInformationJobObject limits");
}

bool run(const std::uint32_t *Words, std::uint32_t Count, bool DXIL,
         Control Mode) {
  Handle Job(CreateJobObjectW(nullptr, nullptr));
  if (!Job.Value)
    return error("CreateJobObjectW");
  if (!setLimits(Job.Value, WorkerLimit))
    return false;
  SIZE_T EnforcedLimit = WorkerLimit;
  SECURITY_ATTRIBUTES Security{sizeof(Security), nullptr, TRUE};
  SIZE_T Bytes = sizeof(Message) + SIZE_T(Count) * 4 + Guard.size();
  Handle Mapping(CreateFileMappingW(INVALID_HANDLE_VALUE, &Security,
                                    PAGE_READWRITE, 0, DWORD(Bytes), nullptr));
  Handle Ready(CreateEventW(&Security, FALSE, FALSE, nullptr));
  Handle Go(CreateEventW(&Security, FALSE, FALSE, nullptr));
  Handle Done(CreateEventW(&Security, FALSE, FALSE, nullptr));
  Handle Null(CreateFileW(L"NUL", GENERIC_READ,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, &Security,
                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  if (!Mapping.Value || !Ready.Value || !Go.Value || !Done.Value ||
      Null.Value == INVALID_HANDLE_VALUE)
    return error("Create transport handles");
  Handle Diagnostics;
  if (!DuplicateHandle(GetCurrentProcess(), GetStdHandle(STD_ERROR_HANDLE),
                       GetCurrentProcess(), &Diagnostics.Value, 0, TRUE,
                       DUPLICATE_SAME_ACCESS))
    return error("Duplicate worker diagnostic handle");
  View Shared;
  Shared.Data = MapViewOfFile(Mapping.Value, FILE_MAP_ALL_ACCESS, 0, 0, Bytes);
  if (!Shared.Data)
    return error("MapViewOfFile parent");
  auto &M = *new (Shared.Data) Message;
  M.Words = Count;
  M.DXIL = DXIL;
  M.Mode = Mode;
  auto *Input = reinterpret_cast<std::uint32_t *>(&M + 1);
  std::memcpy(Input, Words, SIZE_T(Count) * 4);
  auto *Tail = reinterpret_cast<unsigned char *>(Input + Count);
  std::memcpy(Tail, Guard.data(), Guard.size());

  Attributes Attr;
  SIZE_T AttrBytes = 0;
  if (InitializeProcThreadAttributeList(nullptr, 2, 0, &AttrBytes) ||
      GetLastError() != ERROR_INSUFFICIENT_BUFFER || !AttrBytes)
    return error("Size process attributes");
  Attr.Data = static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(
      HeapAlloc(GetProcessHeap(), 0, AttrBytes));
  if (!Attr.Data)
    return error("Allocate process attributes");
  if (!InitializeProcThreadAttributeList(Attr.Data, 2, 0, &AttrBytes))
    return error("Initialize process attributes");
  Attr.Initialized = true;
  HANDLE Handles[]{Mapping.Value, Ready.Value, Go.Value,
                   Done.Value,    Null.Value,  Diagnostics.Value};
  if (!UpdateProcThreadAttribute(Attr.Data, 0,
                                 PROC_THREAD_ATTRIBUTE_HANDLE_LIST, Handles,
                                 sizeof(Handles), nullptr, nullptr) ||
      !UpdateProcThreadAttribute(Attr.Data, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST,
                                 &Job.Value, sizeof(Job.Value), nullptr,
                                 nullptr))
    return error("Set creation-time job and handle list");

  wchar_t Path[32768], Command[32768];
  auto Length = GetModuleFileNameW(nullptr, Path, std::size(Path));
  if (!Length || Length == std::size(Path))
    return error("Get worker directory");
  auto *Slash = std::wcsrchr(Path, L'\\');
  if (!Slash ||
      wcscpy_s(Slash + 1, std::size(Path) - (Slash + 1 - Path),
               L"feme-warp-compiler-worker-test.exe") ||
      swprintf_s(Command, L"\"%s\" --worker %llu %llu %llu %llu", Path,
                 static_cast<unsigned long long>(
                     reinterpret_cast<ULONG_PTR>(Mapping.Value)),
                 static_cast<unsigned long long>(
                     reinterpret_cast<ULONG_PTR>(Ready.Value)),
                 static_cast<unsigned long long>(
                     reinterpret_cast<ULONG_PTR>(Go.Value)),
                 static_cast<unsigned long long>(
                     reinterpret_cast<ULONG_PTR>(Done.Value))) < 0)
    return error("Format worker command");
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
    return error("CreateProcessW compiler worker");
  Child Process(Job.Value, Info);
  BOOL InJob = FALSE;
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION Observed{};
  if (!IsProcessInJob(Process.Process.Value, Job.Value, &InJob) || !InJob ||
      !QueryInformationJobObject(Job.Value, JobObjectExtendedLimitInformation,
                                 &Observed, sizeof(Observed), nullptr) ||
      Observed.ProcessMemoryLimit != WorkerLimit ||
      Observed.JobMemoryLimit != WorkerLimit ||
      (Observed.BasicLimitInformation.LimitFlags & WorkerLimitFlags) !=
          WorkerLimitFlags ||
      Observed.BasicLimitInformation.ActiveProcessLimit != 1)
    return error("Verify creation-time memory limits");
  if (ResumeThread(Process.Thread.Value) == DWORD(-1))
    return error("ResumeThread");
  HANDLE ReadyOrExit[]{Ready.Value, Process.Process.Value};
  if (WaitForMultipleObjects(2, ReadyOrExit, FALSE, 30000) != WAIT_OBJECT_0)
    return error("Wait for loaded compiler");
  if (!M.Started || !M.Initialized)
    return false;
  struct {
    DWORD NumberOfAssignedProcesses = 0, NumberOfProcessIdsInList = 0;
    ULONG_PTR ProcessIdList[8]{};
  } Members;
  if (!QueryInformationJobObject(Job.Value, JobObjectBasicProcessIdList,
                                 &Members, sizeof(Members), nullptr) ||
      Members.NumberOfAssignedProcesses != 1 ||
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
    return error("Verify sole live compiler worker");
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
      return error("Read ready-worker private commit");
    EnforcedLimit = (Memory.PrivateUsage + 65536 + System.dwPageSize - 1) /
                    System.dwPageSize * System.dwPageSize;
    M.Limit = EnforcedLimit;
    if (EnforcedLimit >= WorkerLimit || !setLimits(Job.Value, EnforcedLimit))
      return false;
  }
  if (!SetEvent(Go.Value))
    return error("Release compiler worker");
  bool TimedOut = false;
  if (Mode == Control::Compile || Mode == Control::TightCompile ||
      Mode == Control::Timeout || Mode == Control::InvalidProgram) {
    HANDLE DoneOrExit[]{Done.Value, Process.Process.Value};
    auto Wait = WaitForMultipleObjects(2, DoneOrExit, FALSE,
                                       Mode == Control::Timeout ? 100 : 30000);
    if (Wait == WAIT_OBJECT_0) {
      if (!M.Returned ||
          (M.Result == S_OK &&
           (!M.StageAlive || M.Info.Size != sizeof(M.Info) ||
            M.Info.BridgeVersion != FeMeWarpCompilerBridgeVersion ||
            !M.Info.ArtifactVersion || M.Info.Stage != 5 ||
            M.Info.WaveSize != 4 || !M.Info.HasNativeEntry ||
            M.Info.GroupSize[0] != 1 || M.Info.GroupSize[1] != 1 ||
            M.Info.GroupSize[2] != 1 || M.Info.Memory)))
        return false;
      if (!SetEvent(Go.Value))
        return error("Release retained compiled stage");
    } else if (Wait == WAIT_TIMEOUT && Mode == Control::Timeout) {
      TimedOut = true;
      if (!TerminateJobObject(Job.Value, ERROR_TIMEOUT))
        return error("Terminate timed-out compiler job");
    } else if (Wait != WAIT_OBJECT_0 + 1) {
      return error("Wait for compiler result");
    }
  }
  if (WaitForSingleObject(Process.Process.Value, 30000) != WAIT_OBJECT_0)
    return error("Join compiler worker");
  Process.Joined = true;
  DWORD Exit = 0;
  if (!GetExitCodeProcess(Process.Process.Value, &Exit) ||
      !QueryInformationJobObject(Job.Value, JobObjectExtendedLimitInformation,
                                 &Observed, sizeof(Observed), nullptr))
    return error("Read compiler exit and peak");
  JOBOBJECT_BASIC_ACCOUNTING_INFORMATION Accounting{};
  for (unsigned I = 0; I != 200; ++I) {
    if (!QueryInformationJobObject(Job.Value,
                                   JobObjectBasicAccountingInformation,
                                   &Accounting, sizeof(Accounting), nullptr))
      return error("Read compiler job retirement");
    if (!Accounting.ActiveProcesses)
      break;
    Sleep(10);
  }
  bool Good =
      Accounting.TotalProcesses == 1 && !Accounting.ActiveProcesses &&
      Observed.ProcessMemoryLimit == EnforcedLimit &&
      Observed.JobMemoryLimit == EnforcedLimit &&
      (Observed.BasicLimitInformation.LimitFlags & WorkerLimitFlags) ==
          WorkerLimitFlags &&
      Observed.PeakProcessMemoryUsed &&
      Observed.PeakProcessMemoryUsed <= WorkerLimit &&
      Observed.PeakJobMemoryUsed && Observed.PeakJobMemoryUsed <= WorkerLimit &&
      M.Signature == Magic && M.Version == 1 && M.Words == Count &&
      M.Mode == Mode && M.DXIL == unsigned(DXIL) && M.Limit == EnforcedLimit &&
      std::memcmp(Input, Words, SIZE_T(Count) * 4) == 0 &&
      std::memcmp(Tail, Guard.data(), Guard.size()) == 0;
  std::printf(
      "Job detail total=%lu signature=%x words=%u/%u input=%d guard=%d "
      "calibration=%ld error=%lu stage=%u group=%u,%u,%u destroyed=%ld\n",
      Accounting.TotalProcesses, M.Signature, M.Words, Count,
      std::memcmp(Input, Words, SIZE_T(Count) * 4),
      std::memcmp(Tail, Guard.data(), Guard.size()), M.Calibration, M.Error,
      M.Info.Stage, M.Info.GroupSize[0], M.Info.GroupSize[1],
      M.Info.GroupSize[2], M.Destroyed);
  HRESULT Result = E_FAIL;
  if (Exit == WorkerOOM && M.MemoryFailure)
    Result = E_OUTOFMEMORY;
  else if (!Exit && M.Returned)
    Result = M.Result;
  else if (TimedOut && Exit == ERROR_TIMEOUT)
    Result = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
  else if (!Exit && Mode == Control::Calibrate && M.Calibration)
    Result = M.Result;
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
  if (Argc < 2 || Argc > 3 || (Argc == 3 && std::wcscmp(Argv[2], L"--dxil")))
    return 2;
  bool Good = false;
  {
    Handle File, Mapping;
    View Mapped;
    const std::uint32_t *Words = nullptr;
    std::uint32_t Count = 0;
    bool DXIL = Argc == 3;
    if (!readInput(Argv[1], DXIL, File, Mapping, Mapped, Words, Count)) {
      std::fputs("Invalid compiler isolation fixture\n", stderr);
      return 2;
    }
    Good = true;
    for (auto Mode :
         {Control::Calibrate, Control::Compile, Control::TightCompile,
          Control::Compile, Control::InvalidProgram, Control::Exit,
          Control::Timeout, Control::Compile})
      Good &= run(Words, Count, DXIL, Mode);
  }
  Good &= !CleanupFailures;
  std::puts(Good ? "Bounded compiler process experiment PASS"
                 : "Bounded compiler process experiment FAIL");
  return Good ? 0 : 1;
#endif
}
