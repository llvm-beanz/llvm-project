//===- WarpCompilerProtocol.cpp - Compiler transport status
//----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "WarpCompilerProtocol.h"

#include "feme/Core/ShaderStage.h"

std::int32_t feme::warp::transport::compilerExitResult(
    const Message &M, DWORD Exit, bool TimedOut, std::int32_t TransferResult) {
  if (M.Signature != Magic || M.Version != ProtocolVersion ||
      (M.Returned != 0 && M.Returned != 1) ||
      (M.MemoryFailure != 0 && M.MemoryFailure != 1) ||
      (M.Calibration != 0 && M.Calibration != 1))
    return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
  if (Exit == WorkerOOM && M.MemoryFailure)
    return E_OUTOFMEMORY;
  if (!Exit && M.Returned) {
    if (M.MemoryFailure)
      return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    if (TransferResult)
      return TransferResult < 0 ? TransferResult : E_UNEXPECTED;
    return M.Result <= 0 ? M.Result : E_UNEXPECTED;
  }
  if (TimedOut && Exit == ERROR_TIMEOUT)
    return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
  if (!Exit && M.Mode == Control::Calibrate && M.Calibration &&
      !M.MemoryFailure)
    return M.Result <= 0 ? M.Result : E_UNEXPECTED;
  return E_FAIL;
}

bool feme::warp::transport::validCompilerComputeInfo(
    const FeMeWarpCompiledShaderInfo &Info, std::uint32_t ArtifactVersion,
    std::uint32_t WaveSize) {
  if (Info.Size != sizeof(Info) ||
      Info.BridgeVersion != FeMeWarpCompilerBridgeVersion || !ArtifactVersion ||
      Info.ArtifactVersion != ArtifactVersion ||
      Info.Stage != unsigned(feme::ShaderStage::Compute) || !WaveSize ||
      Info.WaveSize != WaveSize || Info.HasNativeEntry != 1 || Info.Memory ||
      Info.Phase)
    return false;
  std::uint32_t Threads = 1;
  for (unsigned I = 0; I != 3; ++I) {
    auto Dimension = Info.GroupSize[I];
    if (!Dimension || Dimension > (I == 2 ? 64u : 1024u) ||
        Threads > 1024u / Dimension)
      return false;
    Threads *= Dimension;
  }
  return true;
}

std::optional<feme::ShaderStage>
feme::warp::transport::compilerProgramStage(std::uint32_t FirstWord,
                                            bool DXIL) {
  auto Kind = FirstWord >> 16;
  // DXIL programs also name mesh (13) and amplification (14) shaders.
  if (DXIL && Kind == 13)
    return feme::ShaderStage::Mesh;
  if (DXIL && Kind == 14)
    return feme::ShaderStage::Amplification;
  if (Kind > 5)
    return std::nullopt;
  constexpr std::array Stages{
      feme::ShaderStage::Fragment, feme::ShaderStage::Vertex,
      feme::ShaderStage::Geometry, feme::ShaderStage::Hull,
      feme::ShaderStage::Domain,   feme::ShaderStage::Compute};
  return Stages[Kind];
}

bool feme::warp::transport::validCompilerStageInfo(
    const FeMeWarpCompiledShaderInfo &Info, std::uint32_t ArtifactVersion,
    std::uint32_t WaveSize, feme::ShaderStage Expected) {
  if (Expected == feme::ShaderStage::Compute)
    return validCompilerComputeInfo(Info, ArtifactVersion, WaveSize);
  if (unsigned(Expected) > unsigned(feme::ShaderStage::Mesh) ||
      Info.Size != sizeof(Info) ||
      Info.BridgeVersion != FeMeWarpCompilerBridgeVersion || !ArtifactVersion ||
      Info.ArtifactVersion != ArtifactVersion ||
      Info.Stage != unsigned(Expected) || !WaveSize ||
      Info.WaveSize != WaveSize || Info.HasNativeEntry != 1 || Info.Memory ||
      Info.Phase)
    return false;
  for (auto Dimension : Info.GroupSize)
    if (Dimension)
      return false;
  return true;
}
