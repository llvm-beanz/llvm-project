//===- WarpCompilerNativeFrontendTest.cpp - Native admitted compilation
//-----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "..\..\utils\windows-adapter-bootstrap\WarpMemoryBudget.h"
#include "..\..\utils\windows-adapter-bootstrap\WarpTables.h"
#include "WarpTestShaderInput.h"
#include "llvm/Support/MemoryBuffer.h"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {
HRESULT LastError = S_OK;

void APIENTRY setError(D3D12DDI_HRTDEVICE, HRESULT Result) {
  LastError = Result;
}

bool testGroupSharedPipeline(const D3D12DDI_DEVICE_FUNCS_CORE_0109 &Core,
                             feme::probe::WarpDeviceState &Owner,
                             D3D12DDI_HSHADER Shader, UINT64 &Required) {
  D3D12DDI_HDEVICE Device{&Owner};
  D3D12DDI_ROOT_PARAMETER_0013 Parameter{};
  Parameter.ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_UAV;
  Parameter.Descriptor.Flags = D3D12DDI_ROOT_DESCRIPTOR_FLAG_0013_DATA_VOLATILE;
  D3D12DDI_ROOT_SIGNATURE_0100 Desc{};
  Desc.NumParameters = 1;
  Desc.pRootParameters = &Parameter;
  D3D12DDIARG_CREATE_ROOT_SIGNATURE_0100 RootArgs{};
  RootArgs.Version = D3D12DDI_ROOT_SIGNATURE_VERSION_1_2;
  RootArgs.pRootSignature_1_2 = &Desc;
  RootArgs.NodeMask = 1;
  auto RootSize = Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs);
  if (!RootSize)
    return false;
  auto MakeStorage = [](SIZE_T Size) {
    return std::vector<std::max_align_t>(
        (Size + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t));
  };
  auto RootStorage = MakeStorage(RootSize);
  D3D12DDI_HROOTSIGNATURE Root{RootStorage.data()};
  if (Core.pfnCreateRootSignature(Device, &RootArgs, Root) != S_OK)
    return false;

  auto CheckPipeline = [&] {
    D3D12DDIARG_CREATE_PIPELINE_STATE_0099 Args{};
    Args.NodeMask = 1;
    Args.SampleDesc.Count = 1;
    Args.hRootSignature = Root;
    Args.hComputeShader = Shader;
    auto Size = Core.pfnCalcPrivatePipelineStateSize(Device, &Args);
    if (!Size || LastError != S_OK)
      return false;
    auto Storage = MakeStorage(Size);
    D3D12DDI_HPIPELINESTATE Pipeline{Storage.data()};
    auto *Bytes = reinterpret_cast<unsigned char *>(Storage.data());
    UINT64 Limit = 0, Before = 0, Charged = 0;
    auto ReadCharge = [&] {
      return feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK;
    };
    auto Create = [&] {
      return Core.pfnCreatePipelineState(Device, &Args, Pipeline, {});
    };
    if (!ReadCharge())
      return false;
    Before = Charged;
    if (Create() != S_OK)
      return false;
    bool Good = Owner.LivePipelines == 1 && ReadCharge() && Charged > Before &&
                Charged < Limit;
    Required = Good ? Charged - Before : 0;
    Core.pfnDestroyPipelineState(Device, Pipeline);
    if (!Good || !ReadCharge() || Charged != Before || Owner.LivePipelines)
      return false;

    // At one byte below the measured extent only the last reservation fails.
    for (UINT64 Available : {Required - 1, Required}) {
      feme::probe::WarpMemoryReservation Pending;
      if (Pending.reserve(Limit - Before - Available) != S_OK)
        return false;
      bool Success = Available == Required;
      std::memset(Bytes, 0x5a, Size);
      auto Result = Create();
      Good &= Result == (Success ? S_OK : E_OUTOFMEMORY) &&
              Owner.LivePipelines == unsigned(Success) &&
              Owner.LiveCompiledShaders == 1 && LastError == S_OK &&
              Owner.QueueRemovalResult.load() == S_OK &&
              ReadCharge() &&
              Charged == (Success ? Limit : Limit - Available);
      if (SUCCEEDED(Result))
        Core.pfnDestroyPipelineState(Device, Pipeline);
      else
        Good &= std::all_of(Bytes, Bytes + Size,
                            [](unsigned char V) { return V == 0x5a; });
      Good &= !Owner.LivePipelines && ReadCharge() &&
              Charged == Limit - Available;
      if (!Good)
        return false;
    }
    return ReadCharge() && Charged == Before;
  };
  bool Good = CheckPipeline();
  Core.pfnDestroyRootSignature(Device, Root);
  return Good && !Owner.LiveRootSignatures;
}

bool run(const std::uint32_t *Words, std::uint32_t Count, bool GroupShared) {
  feme::probe::WarpDeviceState Owner;
  D3D12DDI_CORELAYER_DEVICECALLBACKS_0022 Callbacks{};
  Callbacks.pfnSetErrorCb = setError;
  Owner.UMCallbacks = &Callbacks;
  Owner.RTDevice = &Owner;
  D3D12DDI_HDEVICE Device{&Owner};
  D3D12DDI_DEVICE_FUNCS_CORE_0109 Core{};
  if (feme::probe::fillWarpPrototypeTable(D3D12DDI_TABLE_TYPE_DEVICE_CORE,
                                          &Core, sizeof(Core), 0) != S_OK)
    return false;
  D3D12DDIARG_CREATE_SHADER_0026 Args{};
  Args.pShaderCode = Words;
  auto Create = (Words[0] >> 16) == 5 ? Core.pfnCreateComputeShader
                                      : Core.pfnCreateVertexShader;
  auto Size = Core.pfnCalcPrivateShaderSize(Device, &Args);
  if (!Size || LastError != S_OK)
    return false;
  std::vector<std::max_align_t> Storage((Size + sizeof(std::max_align_t) - 1) /
                                        sizeof(std::max_align_t));
  D3D12DDI_HSHADER Shader{Storage.data()};
  auto *Bytes = reinterpret_cast<unsigned char *>(Storage.data());
  UINT64 Limit = 0, Before = 0, After = 0;
  if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK ||
      Limit - Before <= Size + 32768 * sizeof(wchar_t))
    return false;

  bool Good = !GetModuleHandleW(L"feme_warp_compiler.dll");
  for (UINT64 Headroom : {UINT64(0), UINT64(32768 * sizeof(wchar_t))}) {
    {
      feme::probe::WarpMemoryReservation Pending;
      if (Pending.reserve(Limit - Before - Size - Headroom) != S_OK)
        return false;
      std::memset(Bytes, 0x5a, Size);
      LastError = S_OK;
      Create(Device, &Args, Shader);
      UINT Created = Owner.LiveCompiledShaders;
      Good &= LastError == E_OUTOFMEMORY && !Created &&
              !Owner.LiveNullShaders &&
              std::all_of(Bytes, Bytes + Size,
                          [](unsigned char V) { return V == 0x5a; });
      if (Created)
        Core.pfnDestroyShader(Device, Shader);
    }
    Good &= feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
            After == Before && Owner.QueueRemovalResult.load() == S_OK;
  }
  std::printf("Native service admission path=1 artifact=1 unpublished=1 "
              "unchanged=1 retired=1: %s\n",
              Good ? "PASS" : "FAIL");
  if (!Good)
    return false;

  std::vector<std::uint32_t> Broken(Words, Words + Count);
  Broken[((Words[0] >> 4) & 0xf) == 6 ? 2 : Count - 1] = UINT32_MAX;
  Args.pShaderCode = Broken.data();
  std::memset(Bytes, 0x5a, Size);
  LastError = S_OK;
  Create(Device, &Args, Shader);
  UINT Created = Owner.LiveCompiledShaders;
  Good &= FAILED(LastError) && LastError != E_OUTOFMEMORY && !Created &&
          !Owner.LiveNullShaders &&
          std::all_of(Bytes, Bytes + Size,
                      [](unsigned char V) { return V == 0x5a; });
  if (Created)
    Core.pfnDestroyShader(Device, Shader);
  Good &= feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
          After == Before && Owner.QueueRemovalResult.load() == S_OK;
  std::printf("Native service compiler failure unpublished=1 retired=1 "
              "healthy=1: %s\n",
              Good ? "PASS" : "FAIL");
  if (!Good)
    return false;

  Args.pShaderCode = Words;
  for (unsigned I = 0; I < 2; ++I) {
    LastError = S_OK;
    Create(Device, &Args, Shader);
    Created = Owner.LiveCompiledShaders;
    Good &= LastError == S_OK && Created == 1 && !Owner.LiveNullShaders;
    if (Created)
      Core.pfnDestroyShader(Device, Shader);
    Good &= LastError == S_OK && !Owner.LiveCompiledShaders &&
            !Owner.LiveNullShaders &&
            feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
            After == Before && Owner.QueueRemovalResult.load() == S_OK &&
            !GetModuleHandleW(L"feme_warp_compiler.dll");
  }
  std::printf("Native service real worker recovery=1 recreation=1 "
              "compiler-free=1 retired=1: %s\n",
              Good ? "PASS" : "FAIL");
  if (!Good || !GroupShared)
    return Good;

  // Public pipeline creation compiles before the pipeline phase. Find the
  // compile's minimum headroom, which includes its released transients.
  auto Compiles = [&](UINT64 Available, bool &Success) {
    feme::probe::WarpMemoryReservation Pending;
    if (Pending.reserve(Limit - Before - Available) != S_OK)
      return false;
    LastError = S_OK;
    Create(Device, &Args, Shader);
    Success = Owner.LiveCompiledShaders == 1;
    if (Success)
      Core.pfnDestroyShader(Device, Shader);
    return (Success ? LastError == S_OK : LastError == E_OUTOFMEMORY) &&
           !Owner.LiveCompiledShaders && !Owner.LiveNullShaders &&
           Owner.QueueRemovalResult.load() == S_OK;
  };
  UINT64 Low = 0, High = std::min<UINT64>(Limit - Before, 64ull << 20);
  bool Success = false;
  if (!Compiles(High, Success) || !Success)
    return false;
  while (High - Low > 1) {
    UINT64 Middle = Low + (High - Low) / 2;
    if (!Compiles(Middle, Success))
      return false;
    (Success ? High : Low) = Middle;
  }
  LastError = S_OK;
  Create(Device, &Args, Shader);
  UINT64 Held = 0, Pipeline = 0;
  Good = LastError == S_OK && Owner.LiveCompiledShaders == 1 &&
         feme::probe::getWarpMemoryBudget(Limit, Held) == S_OK &&
         testGroupSharedPipeline(Core, Owner, Shader, Pipeline);
  Held -= Before;
  // Any budget admitting the public compile also admits the pipeline phase,
  // so public over-cap creation is denied by the compile phase first. The
  // released compile transients also cover the largest legal groupshared
  // extent, not only this shader's.
  constexpr UINT64 MaxGroupShared = D3D12_CS_TGSM_REGISTER_COUNT * 4;
  bool Dominated =
      Good && Held + Pipeline < High && High - Held > Pipeline + MaxGroupShared;
  std::printf("Native service groupshared phase compile-peak=%llu held=%llu "
              "pipeline=%llu dominated=%d: %s\n",
              High, Held, Pipeline, Dominated, Dominated ? "PASS" : "FAIL");
  Good &= Dominated;
  if (Owner.LiveCompiledShaders)
    Core.pfnDestroyShader(Device, Shader);
  Good &= LastError == S_OK && !Owner.LiveCompiledShaders &&
          feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
          After == Before && !GetModuleHandleW(L"feme_warp_compiler.dll");
  std::printf("Native service groupshared pipeline rollback and exact "
              "quota recovery: %s\n",
              Good ? "PASS" : "FAIL");
  return Good;
}
} // namespace

int main(int Argc, char **Argv) {
  bool DXIL = Argc >= 3 && !std::strcmp(Argv[2], "--dxil");
  bool GroupShared = Argc == 4 && DXIL && !std::strcmp(Argv[3], "--groupshared");
  if (Argc != 2 && !(Argc == 3 && DXIL) && !GroupShared) {
    std::fputs(
        "Expected one native-service shader fixture [--dxil [--groupshared]]\n",
        stderr);
    return 2;
  }
  // Each recreation must exercise the real worker, and the fixture's device
  // is never destroyed, so cached artifacts would stay charged to the budget.
  feme::probe::setWarpShaderCacheForTest(false);
  auto Input = llvm::MemoryBuffer::getFile(Argv[1]);
  if (!Input) {
    std::fprintf(stderr, "Read native-service fixture: %s\n",
                 Input.getError().message().c_str());
    return 2;
  }
  auto Size = (*Input)->getBufferSize();
  const std::uint32_t *Words = nullptr;
  std::uint32_t Count = 0;
  if (!feme::warp::test::selectShaderProgram((*Input)->getBufferStart(), Size,
                                             DXIL, Words, Count) ||
      (((Words[0] >> 4) & 0xf) == 6 && Count < 6)) {
    std::fputs("Invalid native-service shader fixture\n", stderr);
    return 2;
  }
  if ((Words[0] >> 16) != 5 && (GroupShared || (Words[0] >> 16) != 1)) {
    std::fputs("Expected a compute or vertex native-service fixture\n", stderr);
    return 2;
  }
  return run(Words, Count, GroupShared) ? 0 : 1;
}
