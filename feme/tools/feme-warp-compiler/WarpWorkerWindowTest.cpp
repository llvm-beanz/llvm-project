//===- WarpWorkerWindowTest.cpp - Private-window ownership transfer
//--------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "..\..\utils\windows-adapter-bootstrap\WarpMemoryBudget.h"
#include "WarpCompilerMemory.h"
#include "WarpTestImports.h"
#include "WarpTestJobs.h"

#include <Windows.h>
#include <psapi.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <iterator>

namespace {
using feme::probe::getWarpMemoryBudget;
using feme::probe::WarpMemoryReservation;
using feme::warp::CompilerMemoryLease;
constexpr SIZE_T WindowBytes = 16 * 1024 * 1024;
constexpr SIZE_T ArenaBytes = 65536;
constexpr SIZE_T TokenBytes = sizeof(WarpMemoryReservation);
constexpr char Ready[] = "FeMe private-window ready";
volatile LONG Counter = 0, Running = 1;

HRESULT failure(const char *Operation) {
  auto Code = GetLastError();
  std::fprintf(stderr, "%s failed: %lu\n", Operation, Code);
  return Code ? HRESULT_FROM_WIN32(Code) : E_UNEXPECTED;
}

bool setLimit(HANDLE Job, SIZE_T Bytes) {
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION Limits{};
  Limits.BasicLimitInformation.LimitFlags =
      JOB_OBJECT_LIMIT_PROCESS_MEMORY | JOB_OBJECT_LIMIT_JOB_MEMORY |
      JOB_OBJECT_LIMIT_ACTIVE_PROCESS | JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  Limits.BasicLimitInformation.ActiveProcessLimit = 1;
  Limits.ProcessMemoryLimit = Limits.JobMemoryLimit = Bytes;
  return SetInformationJobObject(Job, JobObjectExtendedLimitInformation,
                                 &Limits, sizeof(Limits)) != FALSE;
}

SIZE_T privateLimitFloor(SIZE_T Bytes) {
  SYSTEM_INFO System{};
  GetSystemInfo(&System);
  return Bytes / System.dwPageSize * System.dwPageSize;
}

DWORD WINAPI count(void *) {
  while (InterlockedCompareExchange(&Running, 1, 1)) {
    InterlockedIncrement(&Counter);
    Sleep(1);
  }
  return 0;
}

int child() {
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION Limits{};
  if (!QueryInformationJobObject(nullptr, JobObjectExtendedLimitInformation,
                                 &Limits, sizeof(Limits), nullptr) ||
      Limits.ProcessMemoryLimit != WindowBytes ||
      Limits.JobMemoryLimit != WindowBytes)
    return 10;
  constexpr SIZE_T Size = 4 * 1024 * 1024;
  auto *Data = static_cast<unsigned char *>(
      VirtualAlloc(nullptr, Size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
  if (!Data)
    return 11;
  for (SIZE_T I = 0; I < Size; I += 4096)
    Data[I] = static_cast<unsigned char>(I / 4096);
  HANDLE Thread = CreateThread(nullptr, 0, count, nullptr, 0, nullptr);
  if (!Thread) {
    VirtualFree(Data, 0, MEM_RELEASE);
    return 12;
  }
  for (unsigned I = 0;
       I < 1000 && InterlockedCompareExchange(&Counter, 0, 0) < 2; ++I)
    Sleep(1);
  OutputDebugStringA(Ready);
  auto *Denied = VirtualAlloc(nullptr, 4 * WindowBytes,
                              MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
  bool Good = !Denied;
  if (Denied)
    Good &= VirtualFree(Denied, 0, MEM_RELEASE) != FALSE;
  auto *Recovery =
      VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
  Good &= Recovery != nullptr;
  if (Recovery)
    Good &= VirtualFree(Recovery, 0, MEM_RELEASE) != FALSE;
  for (SIZE_T I = 0; I < Size; I += 4096)
    Good &= Data[I] == static_cast<unsigned char>(I / 4096);
  Good &= VirtualFree(Data, 0, MEM_RELEASE) != FALSE;
  InterlockedExchange(&Running, 0);
  Good &= WaitForSingleObject(Thread, 5000) == WAIT_OBJECT_0;
  Good &= CloseHandle(Thread) != FALSE;
  return Good ? 0 : 13;
}

struct Observation {
  decltype(&VirtualAlloc) Allocate = nullptr;
  decltype(&VirtualFree) Free = nullptr;
  decltype(&QueryInformationJobObject) Query = nullptr;
  HANDLE Job = nullptr;
  UINT64 Expected = 0;
  unsigned Allocations = 0, Frees = 0;
  unsigned PendingReads = 0, RetirementReads = 0;
  bool Active = false, Retiring = false, Deny = false, Good = true;
} Observe;

bool charged(UINT64 Expected) {
  UINT64 Limit = 0, Bytes = 0;
  return getWarpMemoryBudget(Limit, Bytes) == S_OK && Bytes == Expected;
}

BOOL WINAPI observeJobQuery(HANDLE Job, JOBOBJECTINFOCLASS Class, LPVOID Data,
                            DWORD Bytes, LPDWORD Returned) {
  bool Retirement = Job == Observe.Job &&
                    Class == JobObjectBasicAccountingInformation &&
                    Bytes >= sizeof(JOBOBJECT_BASIC_ACCOUNTING_INFORMATION);
  if (Retirement)
    Observe.Good &= charged(Observe.Expected);
  auto Result = Observe.Query(Job, Class, Data, Bytes, Returned);
  auto Code = GetLastError();
  if (Result && Retirement) {
    Observe.Good &= charged(Observe.Expected);
    ++Observe.RetirementReads;
    if (Observe.PendingReads) {
      --Observe.PendingReads;
      static_cast<JOBOBJECT_BASIC_ACCOUNTING_INFORMATION *>(Data)
          ->ActiveProcesses = 1;
    }
  }
  SetLastError(Code);
  return Result;
}

LPVOID WINAPI allocate(LPVOID Address, SIZE_T Bytes, DWORD Type,
                       DWORD Protect) {
  if (!Observe.Active)
    return Observe.Allocate(Address, Bytes, Type, Protect);
  ++Observe.Allocations;
  Observe.Good &= !Address && Bytes == ArenaBytes &&
                  Type == (MEM_RESERVE | MEM_COMMIT) &&
                  Protect == PAGE_READWRITE && charged(Observe.Expected);
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION Limits{};
  Observe.Good &=
      QueryInformationJobObject(Observe.Job, JobObjectExtendedLimitInformation,
                                &Limits, sizeof(Limits), nullptr) != FALSE;
  Observe.Good &=
      Limits.ProcessMemoryLimit ==
          privateLimitFloor(WindowBytes - ArenaBytes - TokenBytes) &&
      Limits.JobMemoryLimit ==
          privateLimitFloor(WindowBytes - ArenaBytes - TokenBytes);
  if (Observe.Deny) {
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return nullptr;
  }
  return Observe.Allocate(Address, Bytes, Type, Protect);
}

BOOL WINAPI release(LPVOID Address, SIZE_T Bytes, DWORD Type) {
  if (Observe.Retiring) {
    ++Observe.Frees;
    Observe.Good &=
        Address && !Bytes && Type == MEM_RELEASE && charged(Observe.Expected);
  }
  auto Result = Observe.Free(Address, Bytes, Type);
  if (Observe.Retiring)
    Observe.Good &= charged(Observe.Expected);
  return Result;
}

struct Arena {
  CompilerMemoryLease Charge;
  void *Data = nullptr;
  bool Retired = false;
  ~Arena() {
    if (Data && (!Retired || !VirtualFree(Data, 0, MEM_RELEASE))) {
      std::fputs("Retaining private-window arena after failed retirement\n",
                 stderr);
      Charge.retainLeakedBacking();
    }
  }
};

struct Partition {
  HANDLE Process;
  CompilerMemoryLease &Window;
  Arena &Output;
  SIZE_T Limit = WindowBytes;
  unsigned LimitCalls = 0;

  HRESULT allocate(HANDLE Job, SIZE_T Bytes) {
    PROCESS_MEMORY_COUNTERS_EX Memory{};
    if (!GetProcessMemoryInfo(
            Process, reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&Memory),
            sizeof(Memory)))
      return failure("Read stopped worker private usage");
    if (Bytes > Limit || TokenBytes > Limit - Bytes)
      return E_OUTOFMEMORY;
    auto Cost = Bytes + TokenBytes;
    auto Reduced = privateLimitFloor(Limit - Cost);
    if (!Reduced || Reduced < Memory.PrivateUsage)
      return E_OUTOFMEMORY;
    auto Previous = Limit;
    ++LimitCalls;
    if (!setLimit(Job, Reduced))
      return failure("Reduce stopped worker private ceiling");
    auto Result =
        Window.transferTo(Output.Charge, Cost, feme::probe::transferWarpMemory);
    if (FAILED(Result)) {
      if (!setLimit(Job, Previous))
        failure("Restore worker private ceiling after transfer error");
      return Result;
    }
    Observe.Active = true;
    Output.Data =
        VirtualAlloc(nullptr, Bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    Observe.Active = false;
    if (!Output.Data) {
      Result = failure("Allocate transferred private-window arena");
      auto Rollback = Output.Charge.transferTo(Window, Cost,
                                               feme::probe::transferWarpMemory);
      if (FAILED(Rollback))
        return Rollback;
      if (!setLimit(Job, Previous))
        return failure("Restore worker private ceiling after allocation error");
      return Result;
    }
    Limit = Reduced;
    std::memset(Output.Data, 0x71, Bytes);
    return S_OK;
  }
};

bool exercise(HANDLE Job, HANDLE Process, ULONG_PTR ChildBase,
              CompilerMemoryLease &Window, Arena &Output, UINT64 Full) {
  auto Offset = reinterpret_cast<ULONG_PTR>(&Counter) -
                reinterpret_cast<ULONG_PTR>(GetModuleHandleW(nullptr));
  auto *RemoteCounter = reinterpret_cast<void *>(ChildBase + Offset);
  LONG Before = 0, After = 0;
  SIZE_T Read = 0;
  if (!ReadProcessMemory(Process, RemoteCounter, &Before, sizeof(Before),
                         &Read) ||
      Read != sizeof(Before))
    return false;
  Sleep(25);
  if (!ReadProcessMemory(Process, RemoteCounter, &After, sizeof(After),
                         &Read) ||
      Read != sizeof(After) || Before < 2 || Before != After)
    return false;
  Partition State{Process, Window, Output};
  PROCESS_MEMORY_COUNTERS_EX Memory{};
  if (!GetProcessMemoryInfo(
          Process, reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&Memory),
          sizeof(Memory)) ||
      Memory.PrivateUsage < 4096 || Memory.PrivateUsage > WindowBytes)
    return false;
  bool Below = State.allocate(Job, WindowBytes - Memory.PrivateUsage + 4096) ==
                   E_OUTOFMEMORY &&
               !State.LimitCalls && !Observe.Allocations && charged(Full);
  bool Native = State.allocate(nullptr, ArenaBytes) ==
                    HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE) &&
                State.LimitCalls == 1 && !Observe.Allocations && charged(Full);
  Observe.Deny = true;
  bool Rollback = State.allocate(Job, ArenaBytes) ==
                      HRESULT_FROM_WIN32(ERROR_NOT_ENOUGH_MEMORY) &&
                  Observe.Allocations == 1 && !Output.Data && charged(Full);
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION Limits{};
  Rollback &=
      QueryInformationJobObject(Job, JobObjectExtendedLimitInformation, &Limits,
                                sizeof(Limits), nullptr) != FALSE;
  Rollback &= Limits.JobMemoryLimit == WindowBytes &&
              Limits.ProcessMemoryLimit == WindowBytes;
  if (!Below || !Native || !Rollback) {
    std::fprintf(stderr, "Window partition denial=%u native=%u rollback=%u\n",
                 unsigned(Below), unsigned(Native), unsigned(Rollback));
    return false;
  }
  Observe.Deny = false;
  bool Good = State.allocate(Job, ArenaBytes) == S_OK &&
              Observe.Allocations == 2 && Output.Data && charged(Full);
  Good &= QueryInformationJobObject(Job, JobObjectExtendedLimitInformation,
                                    &Limits, sizeof(Limits), nullptr) != FALSE;
  Good &= Limits.JobMemoryLimit ==
              privateLimitFloor(WindowBytes - ArenaBytes - TokenBytes) &&
          Limits.ProcessMemoryLimit ==
              privateLimitFloor(WindowBytes - ArenaBytes - TokenBytes);
  std::printf("Private-window transfer stopped=%u full-budget=1 "
              "below-current-denied=1 native-failure=1 allocation-rollback=1 "
              "parent-precharged=1: %s\n",
              unsigned(Before == After), Good ? "PASS" : "FAIL");
  std::printf("Private-window caller-callbacks=1 token-cost=%zu "
              "split=1 merged-rollback=1 full-budget=1: %s\n",
              TokenBytes, Good ? "PASS" : "FAIL");
  return Good;
}

bool run(Arena &Output, bool Cancel) {
  CompilerMemoryLease Window;
  WarpMemoryReservation Fill;
  UINT64 Limit = 0, Bytes = 0;
  if (Window.reserve(&feme::probe::getWarpMemoryCallbacks(), WindowBytes) !=
          S_OK ||
      getWarpMemoryBudget(Limit, Bytes) != S_OK ||
      (Limit != Bytes && Fill.reserve(Limit - Bytes) != S_OK))
    return false;
  Observe.Expected = Limit;
  HANDLE Job = CreateJobObjectW(nullptr, nullptr);
  if (!Job)
    return false;
  if (!setLimit(Job, WindowBytes)) {
    failure("Set initial worker private ceiling");
    CloseHandle(Job);
    return false;
  }
  Observe.Job = Job;
  alignas(void *) unsigned char AttributeStorage[4096]{};
  SIZE_T AttributeBytes = 0;
  bool Sized =
      !InitializeProcThreadAttributeList(nullptr, 1, 0, &AttributeBytes) &&
      GetLastError() == ERROR_INSUFFICIENT_BUFFER && AttributeBytes;
  auto *Attributes =
      reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(AttributeStorage);
  if (!Sized || AttributeBytes > sizeof(AttributeStorage) ||
      !InitializeProcThreadAttributeList(Attributes, 1, 0, &AttributeBytes)) {
    failure("Initialize private-window process attributes");
    CloseHandle(Job);
    return false;
  }
  if (!UpdateProcThreadAttribute(Attributes, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST,
                                 &Job, sizeof(Job), nullptr, nullptr)) {
    failure("Set creation-time private-window job");
    DeleteProcThreadAttributeList(Attributes);
    CloseHandle(Job);
    return false;
  }
  wchar_t Path[32768]{}, Command[32768]{};
  DWORD Length = GetModuleFileNameW(nullptr, Path, DWORD(std::size(Path)));
  if (!Length || Length == std::size(Path) ||
      swprintf_s(Command, L"\"%s\" --child", Path) < 0) {
    DeleteProcThreadAttributeList(Attributes);
    CloseHandle(Job);
    return false;
  }
  STARTUPINFOEXW Startup{};
  Startup.StartupInfo.cb = sizeof(Startup);
  Startup.lpAttributeList = Attributes;
  PROCESS_INFORMATION Process{};
  bool Created =
      CreateProcessW(Path, Command, nullptr, nullptr, FALSE,
                     CREATE_NO_WINDOW | DEBUG_ONLY_THIS_PROCESS |
                         CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT,
                     nullptr, nullptr, &Startup.StartupInfo, &Process) != FALSE;
  DeleteProcThreadAttributeList(Attributes);
  if (!Created) {
    failure("Create private-window child");
    CloseHandle(Job);
    return false;
  }
  bool Good = ResumeThread(Process.hThread) != DWORD(-1);
  bool Measured = false, Exited = false, Cancelled = false;
  DWORD Exit = 0;
  ULONG_PTR ChildBase = 0;
  auto Deadline = GetTickCount64() + 30000;
  while (Good && !Exited && !Cancelled && GetTickCount64() < Deadline) {
    DEBUG_EVENT Event{};
    if (!WaitForDebugEvent(&Event, 1000)) {
      if (GetLastError() == ERROR_SEM_TIMEOUT)
        continue;
      Good = false;
      break;
    }
    DWORD Continue = DBG_CONTINUE;
    if (Event.dwDebugEventCode == CREATE_PROCESS_DEBUG_EVENT) {
      ChildBase =
          reinterpret_cast<ULONG_PTR>(Event.u.CreateProcessInfo.lpBaseOfImage);
      if (Event.u.CreateProcessInfo.hFile)
        Good &= CloseHandle(Event.u.CreateProcessInfo.hFile) != FALSE;
    } else if (Event.dwDebugEventCode == LOAD_DLL_DEBUG_EVENT) {
      if (Event.u.LoadDll.hFile)
        Good &= CloseHandle(Event.u.LoadDll.hFile) != FALSE;
    } else if (Event.dwDebugEventCode == OUTPUT_DEBUG_STRING_EVENT) {
      char Text[sizeof(Ready)]{};
      SIZE_T Read = 0;
      if (!Event.u.DebugString.fUnicode &&
          Event.u.DebugString.nDebugStringLength == sizeof(Ready) &&
          ReadProcessMemory(Process.hProcess,
                            Event.u.DebugString.lpDebugStringData, Text,
                            sizeof(Text), &Read) &&
          Read == sizeof(Text) && !std::memcmp(Text, Ready, sizeof(Text))) {
        Good &= !Measured && exercise(Job, Process.hProcess, ChildBase, Window,
                                      Output, Limit);
        Measured = true;
        if (Good && Cancel) {
          Cancelled = TerminateJobObject(Job, 99) != FALSE;
          if (!Cancelled) {
            failure("Cancel stopped private-window child");
            Good = false;
          }
        }
      }
    } else if (Event.dwDebugEventCode == EXCEPTION_DEBUG_EVENT) {
      if (Event.u.Exception.ExceptionRecord.ExceptionCode !=
          EXCEPTION_BREAKPOINT)
        Continue = DBG_EXCEPTION_NOT_HANDLED;
    } else if (Event.dwDebugEventCode == EXIT_PROCESS_DEBUG_EVENT) {
      Exit = Event.u.ExitProcess.dwExitCode;
      Exited = true;
    }
    Good &= ContinueDebugEvent(Event.dwProcessId, Event.dwThreadId, Continue) !=
            FALSE;
  }
  if (!Exited) {
    if (!Cancelled) {
      std::fputs("Private-window child did not reach normal retirement\n",
                 stderr);
      Good = false;
      if (!TerminateJobObject(Job, 99))
        failure("Terminate private-window child");
    }
    auto CleanupDeadline = GetTickCount64() + 5000;
    while (!Exited && GetTickCount64() < CleanupDeadline) {
      DEBUG_EVENT Event{};
      if (!WaitForDebugEvent(&Event, 500)) {
        if (GetLastError() == ERROR_SEM_TIMEOUT)
          continue;
        failure("Drain terminated private-window child");
        break;
      }
      if (Event.dwDebugEventCode == CREATE_PROCESS_DEBUG_EVENT &&
          Event.u.CreateProcessInfo.hFile)
        if (!CloseHandle(Event.u.CreateProcessInfo.hFile)) {
          failure("Close terminated child image");
          Good = false;
        }
      if (Event.dwDebugEventCode == LOAD_DLL_DEBUG_EVENT &&
          Event.u.LoadDll.hFile)
        if (!CloseHandle(Event.u.LoadDll.hFile)) {
          failure("Close terminated child DLL");
          Good = false;
        }
      if (Event.dwDebugEventCode == EXIT_PROCESS_DEBUG_EVENT) {
        Exit = Event.u.ExitProcess.dwExitCode;
        Exited = true;
      }
      if (!ContinueDebugEvent(Event.dwProcessId, Event.dwThreadId,
                              DBG_CONTINUE)) {
        failure("Continue terminated private-window child");
        break;
      }
    }
  }
  bool Joined = WaitForSingleObject(Process.hProcess, 5000) == WAIT_OBJECT_0;
  JOBOBJECT_BASIC_ACCOUNTING_INFORMATION Accounting{};
  Joined = Joined && feme::warp::test::waitForJobRetirement(Job, Accounting);
  if (!Joined) {
    std::fputs("Retaining unretired private-window allowance\n", stderr);
    Window.retainLeakedBacking();
  }
  Output.Retired = Joined;
  Good &= Joined && Measured && Exited && Exit == (Cancel ? 99u : 0u) &&
          Cancelled == Cancel && Observe.Good;
  Good &= CloseHandle(Process.hThread) != FALSE;
  Good &= CloseHandle(Process.hProcess) != FALSE;
  Good &= CloseHandle(Job) != FALSE;
  std::printf("Private-window child exit=%lu active=%lu retired=%u: %s\n", Exit,
              Accounting.ActiveProcesses, unsigned(Joined),
              Good ? "PASS" : "FAIL");
  return Good;
}
} // namespace

int wmain(int Argc, wchar_t **Argv) {
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
  _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
  if (Argc == 2 && !std::wcscmp(Argv[1], L"--child"))
    return child();
  bool Cancel = Argc == 2 && !std::wcscmp(Argv[1], L"--cancel");
  bool Delay = Argc == 2 && !std::wcscmp(Argv[1], L"--retirement-delay");
  if (Argc != 1 && !Cancel && !Delay)
    return 2;
  auto **Allocate = feme::warp::test::findImportSlot("VirtualAlloc");
  auto **Free = feme::warp::test::findImportSlot("VirtualFree");
  auto **Query = feme::warp::test::findImportSlot("QueryInformationJobObject");
  if (!Allocate || !Free || !Query) {
    std::fputs("Private-window allocation imports not found uniquely\n",
               stderr);
    return 1;
  }
  auto *SavedAllocate = *Allocate, *SavedFree = *Free;
  auto *SavedQuery = *Query;
  Observe.Allocate =
      reinterpret_cast<decltype(Observe.Allocate)>(SavedAllocate);
  Observe.Free = reinterpret_cast<decltype(Observe.Free)>(SavedFree);
  Observe.Query = reinterpret_cast<decltype(Observe.Query)>(SavedQuery);
  Observe.PendingReads = Delay ? 1 : 0;
  bool Good = feme::warp::test::setImportSlot(
      Allocate, reinterpret_cast<void *>(&allocate));
  Good &=
      feme::warp::test::setImportSlot(Free, reinterpret_cast<void *>(&release));
  if (Delay)
    Good &= feme::warp::test::setImportSlot(
        Query, reinterpret_cast<void *>(&observeJobQuery));
  UINT64 Limit = 0, Before = 0;
  if (Good && getWarpMemoryBudget(Limit, Before) == S_OK) {
    Arena Output;
    Good &= run(Output, Cancel);
    Good &= charged(Before + ArenaBytes + TokenBytes);
    if (Output.Data) {
      auto *Data = static_cast<unsigned char *>(Output.Data);
      for (SIZE_T I = 0; I < ArenaBytes; ++I)
        Good &= Data[I] == 0x71;
    }
    Observe.Expected = Before + ArenaBytes + TokenBytes;
    Observe.Retiring = true;
  } else
    Good = false;
  Observe.Retiring = false;
  Good &= charged(Before) && Observe.Frees == 1 && Observe.Good;
  bool Restored = feme::warp::test::setImportSlot(Allocate, SavedAllocate);
  Restored &= feme::warp::test::setImportSlot(Free, SavedFree);
  Restored &= feme::warp::test::setImportSlot(Query, SavedQuery);
  Restored &=
      *Allocate == SavedAllocate && *Free == SavedFree && *Query == SavedQuery;
  if (Delay) {
    Good &= !Observe.PendingReads && Observe.RetirementReads >= 2;
    std::printf("Private-window delayed accounting queries=%u retired=1: %s\n",
                Observe.RetirementReads, Good ? "PASS" : "FAIL");
  }
  Good &= Restored;
  std::printf("Private-window arena charged-through-free=1 restored=%u: %s\n",
              unsigned(Restored), Good ? "PASS" : "FAIL");
  return Good ? 0 : 1;
}
