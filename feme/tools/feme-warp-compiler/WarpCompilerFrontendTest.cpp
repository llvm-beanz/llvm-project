//===- WarpCompilerFrontendTest.cpp - Runtime DLL service test
//--------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "..\..\utils\windows-adapter-bootstrap\WarpCompilerServiceABI.h"
#include "..\..\utils\windows-adapter-bootstrap\WarpMemoryBudget.h"
#include "llvm/Support/MemoryBuffer.h"

#include <array>
#include <cstdio>
#include <memory>

namespace {
struct Admission {
  FeMeWarpMemoryCallbacks Native = feme::probe::getWarpMemoryCallbacks();
  FeMeWarpCompilerRequest *Request = nullptr;
  FeMeWarpMemoryCallbacks *Memory = nullptr;
  unsigned Calls = 0;
  bool Deny = false, Poison = false;

  FeMeWarpMemoryCallbacks callbacks() {
    FeMeWarpMemoryCallbacks Result;
    Result.Context = this;
    Result.Reserve = [](void *Context, std::uint64_t Bytes,
                        void **Lease) -> std::int32_t {
      auto &S = *static_cast<Admission *>(Context);
      ++S.Calls;
      if (S.Deny)
        return E_ACCESSDENIED;
      if (S.Poison) {
        S.Poison = false;
        *S.Request = {};
        *S.Memory = {};
      }
      return S.Native.Reserve(S.Native.Context, Bytes, Lease);
    };
    Result.Release = [](void *Context, void *Lease) {
      auto &S = *static_cast<Admission *>(Context);
      S.Native.Release(S.Native.Context, Lease);
    };
    return Result;
  }

  static std::int32_t transfer(void *Context, void **Source, void **Destination,
                               std::uint64_t Bytes) {
    auto &S = *static_cast<Admission *>(Context);
    return feme::probe::transferWarpMemory(S.Native.Context, Source,
                                           Destination, Bytes);
  }
};

bool run(const std::uint32_t *Words, std::uint32_t Count) {
  HMODULE Runtime = nullptr;
  bool Good = GetModuleHandleExW(
      GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
          GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
      reinterpret_cast<LPCWSTR>(&FeMeWarpCompileShaderWorker), &Runtime);
  Good &= Runtime && !GetModuleHandleW(L"feme_warp_compiler.dll") &&
          !GetProcAddress(Runtime, "FeMeWarpCompileRawDXBC") &&
          !GetProcAddress(Runtime, "FeMeWarpCompileDXILProgram") &&
          !GetProcAddress(Runtime, "FeMeWarpValidateComputeRootSignature") &&
          GetProcAddress(Runtime, "FeMeWarpValidateNormalizedComputeRoot");
  auto *Revision = FeMeWarpCompilerRevision();
  Good &= Revision && *Revision;
  std::printf("Runtime DLL compiler-free exports=1 provenance=1: %s\n",
              Good ? "PASS" : "FAIL");
  if (!Good)
    return false;

  std::array<wchar_t, 32768> Path;
  if (FeMeWarpGetCompilerWorkerPath(Path.data(), Path.size()) != S_OK)
    return false;
  Admission State;
  auto Memory = State.callbacks();
  FeMeWarpCompilerRequest Request;
  Request.Words = Words;
  Request.Count = Count;
  Request.WorkerPath = Path.data();
  Request.Transfer = Admission::transfer;
  State.Request = &Request;
  State.Memory = &Memory;
  FeMeWarpCompiledShaderInfo Info;
  Info.Memory = &Memory;
  Info.Stage = 0x12345678;
  void *Shader = nullptr;
  auto Invalid = [&](const FeMeWarpCompilerRequest *Input) {
    Shader = reinterpret_cast<void *>(1);
    auto Result = FeMeWarpCompileShaderWorker(Input, &Shader, &Info);
    bool Passed = Result == E_INVALIDARG && !Shader && !State.Calls &&
                  Info.Stage == 0x12345678 && Info.Memory == &Memory;
    if (Result == S_OK)
      FeMeWarpDestroyCompiledShader(Shader);
    return Passed;
  };
  Good &= Invalid(nullptr);
  auto Bad = Request;
  --Bad.Size;
  Good &= Invalid(&Bad);
  Bad = Request;
  ++Bad.Version;
  Good &= Invalid(&Bad);
  Bad = Request;
  Bad.Flags = 2;
  Good &= Invalid(&Bad);
  Bad = Request;
  Bad.TimeoutMs = UINT32_MAX;
  Good &= Invalid(&Bad);
  std::printf("Runtime DLL invalid requests cleared=1 untouched=1 "
              "unadmitted=1: %s\n",
              Good ? "PASS" : "FAIL");
  if (!Good)
    return false;

  State.Deny = true;
  auto Result = FeMeWarpCompileShaderWorker(&Request, &Shader, &Info);
  Good &= Result == E_ACCESSDENIED && !Shader && State.Calls == 1 &&
          Info.Stage == 0x12345678 && Info.Memory == &Memory;
  State.Deny = false;
  State.Poison = true;
  UINT64 Limit = 0, Before = 0, After = 0;
  Good &= feme::probe::getWarpMemoryBudget(Limit, Before) == S_OK;
  Result = FeMeWarpCompileShaderWorker(&Request, &Shader, &Info);
  using Owner = std::unique_ptr<void, void (*)(void *)>;
  Owner ShaderOwner(Shader, FeMeWarpDestroyCompiledShader);
  Good &= Result == S_OK && Shader && Info.HasNativeEntry && !Info.Memory &&
          Info.GroupSize[0] == 1 && Info.GroupSize[1] == 1 &&
          Info.GroupSize[2] == 1 && !Request.Words && !Memory.Reserve;
  if (!Good) {
    std::fprintf(stderr, "Runtime DLL compilation failed: 0x%08x\n",
                 unsigned(Result));
    return false;
  }
  void *Pipeline = nullptr;
  Result = FeMeWarpCreateComputePipeline(Shader, &Pipeline);
  Owner PipelineOwner(Pipeline, FeMeWarpDestroyComputePipeline);
  ShaderOwner.reset();
  if (Result != S_OK || !Pipeline) {
    std::fprintf(stderr, "Runtime DLL pipeline failed: 0x%08x\n",
                 unsigned(Result));
    return false;
  }
  constexpr std::uint32_t Guard = 0xdeadbeef;
  std::array<std::uint32_t, 3> Data{Guard, 9, Guard};
  FeMeWarpBufferBinding Buffer;
  Buffer.Data = &Data[1];
  Buffer.SizeInBytes = sizeof(Data[1]);
  FeMeWarpDispatchDesc Dispatch;
  Dispatch.BufferCount = 1;
  Dispatch.Buffers = &Buffer;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Dispatch) == S_OK &&
          Data == std::array<std::uint32_t, 3>{Guard, 46, Guard};
  Data[1] = 54;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Dispatch) == S_OK &&
          Data == std::array<std::uint32_t, 3>{Guard, 91, Guard};
  PipelineOwner.reset();
  Good &= feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
          After == Before && !GetModuleHandleW(L"feme_warp_compiler.dll");
  std::printf("Runtime DLL worker denied=1 recovery=1 snapshot=1 "
              "retained=1 replay=1 guards=1 retired=1: %s\n",
              Good ? "PASS" : "FAIL");
  return Good;
}
} // namespace

int main(int Argc, char **Argv) {
  if (Argc != 2) {
    std::fputs("Expected one raw DXBC shader fixture\n", stderr);
    return 2;
  }
  auto Input = llvm::MemoryBuffer::getFile(Argv[1]);
  if (!Input) {
    std::fprintf(stderr, "Read runtime DLL fixture: %s\n",
                 Input.getError().message().c_str());
    return 2;
  }
  auto Size = (*Input)->getBufferSize();
  if (Size < 2 * sizeof(std::uint32_t) || Size % sizeof(std::uint32_t) ||
      Size / sizeof(std::uint32_t) > UINT32_MAX) {
    std::fputs("Invalid runtime DLL shader fixture\n", stderr);
    return 2;
  }
  return run(reinterpret_cast<const std::uint32_t *>(
                 (*Input)->getBufferStart()),
             Size / sizeof(std::uint32_t))
             ? 0
             : 1;
}
