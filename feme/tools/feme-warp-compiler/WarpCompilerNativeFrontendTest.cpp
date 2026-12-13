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

bool run(const std::uint32_t *Words, std::uint32_t Count) {
  feme::probe::WarpDeviceState Owner;
  D3D12DDI_CORELAYER_DEVICECALLBACKS_0022 Callbacks{};
  Callbacks.pfnSetErrorCb = setError;
  Owner.UMCallbacks = &Callbacks;
  Owner.RTDevice = &Owner;
  D3D12DDI_HDEVICE Device{&Owner};
  D3D12DDI_DEVICE_FUNCS_CORE_0072 Core{};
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
  return Good;
}
} // namespace

int main(int Argc, char **Argv) {
  bool DXIL = Argc == 3 && !std::strcmp(Argv[2], "--dxil");
  if (Argc != 2 && !DXIL) {
    std::fputs(
        "Expected one native-service shader fixture and optional --dxil\n",
        stderr);
    return 2;
  }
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
  if ((Words[0] >> 16) != 5 && (Words[0] >> 16) != 1) {
    std::fputs("Expected a compute or vertex native-service fixture\n", stderr);
    return 2;
  }
  return run(Words, Count) ? 0 : 1;
}
