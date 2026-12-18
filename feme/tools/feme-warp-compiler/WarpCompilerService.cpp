//===- WarpCompilerService.cpp - Admitted shader compilation
//--------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "WarpCompilerService.h"
#include "WarpCompilerNative.h"
#include "WarpCompilerSupervisor.h"

#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <memory>
#include <utility>

using namespace feme::warp;
using namespace feme::warp::transport;

std::int32_t feme::warp::compilerWorkerPath(const void *ModuleAddress,
                                            wchar_t *Path,
                                            std::uint32_t Capacity) {
  if (!ModuleAddress || !Path || !Capacity) {
    std::fputs("Invalid compiler worker path input\n", stderr);
    return E_INVALIDARG;
  }
  Path[0] = 0;
  HMODULE Module = nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                              GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCWSTR>(ModuleAddress), &Module))
    return detail::nativeFailure("Identify compiler service module");
  auto Length = GetModuleFileNameW(Module, Path, Capacity);
  if (!Length)
    return detail::nativeFailure("Get compiler service module path");
  if (Length == Capacity) {
    Path[0] = 0;
    std::fputs("Compiler service module path is truncated\n", stderr);
    return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
  }
  auto *Slash = std::wcsrchr(Path, L'\\');
  constexpr wchar_t WorkerName[] = L"feme-warp-compiler-worker.exe";
  if (!Slash ||
      std::size(WorkerName) > Capacity - std::size_t(Slash + 1 - Path)) {
    Path[0] = 0;
    std::fputs("Compiler worker path does not fit\n", stderr);
    return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
  }
  std::wmemcpy(Slash + 1, WorkerName, std::size(WorkerName));
  return S_OK;
}

static std::int32_t compileOnce(const CompilerStageRequest &Input,
                                const FeMeWarpMemoryCallbacks &Callbacks,
                                const FeMeWarpCompiledShaderInfo &InitialInfo,
                                void **Compiled,
                                FeMeWarpCompiledShaderInfo *Info, bool &Fresh,
                                bool &WorkerOOM);

std::int32_t
feme::warp::compileShaderWorker(const CompilerStageRequest &Request,
                                void **Compiled,
                                FeMeWarpCompiledShaderInfo *Info) {
  const auto Input = Request;
  if (Compiled)
    *Compiled = nullptr;
  if (!Compiled || !Info || Info->Size != sizeof(*Info) ||
      Info->BridgeVersion != FeMeWarpCompilerBridgeVersion || !Info->Memory ||
      !Input.Words || Input.Count < (Input.DXIL ? 6u : 2u) ||
      Input.Count > MaxWords || !Input.WorkerPath || !Input.Transfer ||
      !compilerProgramStage(Input.Words[0], Input.DXIL) ||
      (Input.Phase &&
       compilerProgramStage(Input.Words[0], Input.DXIL) !=
           feme::ShaderStage::Library &&
       (Input.Phase > 1 || compilerProgramStage(Input.Words[0], Input.DXIL) !=
                               feme::ShaderStage::Hull))) {
    std::fputs("Invalid admitted shader service input\n", stderr);
    return E_INVALIDARG;
  }
  const auto InitialInfo = *Info;
  const auto Callbacks = *InitialInfo.Memory;
  // A worker with earlier jobs' history may exhaust its job limit where a
  // fresh one would not; such a worker is retired, so retry once on a fresh
  // worker before reporting a worker out-of-memory result.
  for (unsigned Attempt = 0;; ++Attempt) {
    bool Fresh = true, WorkerOOM = false;
    auto Result = compileOnce(Input, Callbacks, InitialInfo, Compiled, Info,
                              Fresh, WorkerOOM);
    if (Result != E_OUTOFMEMORY || !WorkerOOM || Fresh || Attempt)
      return Result;
    std::fputs("FeMe WARP compiler: retrying on a fresh worker after "
               "out-of-memory\n",
               stderr);
  }
}

static std::int32_t compileOnce(const CompilerStageRequest &Input,
                                const FeMeWarpMemoryCallbacks &Callbacks,
                                const FeMeWarpCompiledShaderInfo &InitialInfo,
                                void **Compiled,
                                FeMeWarpCompiledShaderInfo *Info, bool &Fresh,
                                bool &WorkerOOM) {
  CompilerArtifactOwner Owner;
  auto Result = createCompilerArtifact(Owner, Callbacks);
  if (Result)
    return Result;
  using ShaderOwner = std::unique_ptr<void, void (*)(void *)>;
  struct Completion {
    CompilerArtifactOwner &Owner;
    const FeMeWarpMemoryCallbacks &Memory;
    FeMeWarpCompiledShaderInfo Info;
    ShaderOwner Shader{nullptr, FeMeWarpDestroyCompiledShader};
    bool Called = false, WorkerOOM = false;
    HRESULT CompileResult = E_PENDING, AdoptResult = E_PENDING;
  } State{Owner, Callbacks, InitialInfo};
  CompilerJobRequest Job;
  Job.Words = Input.Words;
  Job.Count = Input.Count;
  Job.DXIL = Input.DXIL;
  Job.Phase = Input.Phase;
  Job.Path = Input.WorkerPath;
  Job.Transfer = Input.Transfer;
  Job.TimeoutMs = Input.TimeoutMs;
  Job.FreshWorker = &Fresh;
  Job.Context = &State;
  Job.Observe = [](const CompilerJobCompletion &C, void *Context) {
    auto &S = *static_cast<Completion *>(Context);
    S.Called = true;
    S.CompileResult = C.Result;
    S.WorkerOOM = C.Result == E_OUTOFMEMORY && C.TransportResult == S_OK &&
                  (C.Reply.MemoryFailure ||
                   (C.Reply.Returned && C.Reply.Result == E_OUTOFMEMORY));
    if (C.Result != S_OK)
      return;
    auto Desc = C.Artifact.describeStage(
        C.Reply, feme::cpu::ExecutableStage::StorageOwner(
                     S.Owner.release(), [](void *Storage) {
                       CompilerArtifactDeleter{}(
                           static_cast<CompilerArtifact *>(Storage));
                     }));
    S.Info.Memory = &S.Memory;
    void *Shader = nullptr;
    // validCompilerStageInfo admitted the worker's export name and count.
    S.Info.ExportCount = C.Reply.Info.ExportCount;
    std::memcpy(S.Info.ExportName, C.Reply.Info.ExportName,
                sizeof(S.Info.ExportName));
    S.Info.ExportName[sizeof(S.Info.ExportName) - 1] = 0;
    S.AdoptResult = adoptShader(std::move(Desc), &Shader, &S.Info);
    if (S.AdoptResult)
      std::fputs("FeMe WARP compiler: parent shader adoption failed\n", stderr);
    S.Shader.reset(Shader);
  };
  Result = runPersistentCompilerWorker(*Owner, Job);
  WorkerOOM = State.Called && State.WorkerOOM;
  if (State.Called && State.CompileResult == S_OK && State.AdoptResult != S_OK)
    return State.AdoptResult;
  if (Result)
    return Result;
  if (!State.Called || !State.Shader) {
    std::fputs("Compiler service completed without a shader\n", stderr);
    return E_UNEXPECTED;
  }
  *Info = State.Info;
  Info->Phase = 0;
  *Compiled = State.Shader.release();
  return S_OK;
}

std::int32_t
feme::warp::compileComputeWorker(const CompilerComputeRequest &Request,
                                 void **Compiled,
                                 FeMeWarpCompiledShaderInfo *Info) {
  if (!Request.Words || Request.Count < 2 || (Request.Words[0] >> 16) != 5) {
    if (Compiled)
      *Compiled = nullptr;
    std::fputs("Admitted compute service requires compute input\n", stderr);
    return E_INVALIDARG;
  }
  return compileShaderWorker(Request, Compiled, Info);
}
