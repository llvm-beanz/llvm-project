//===- WarpCompilerProtocol.cpp - Compiler transport status
//----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "WarpCompilerProtocol.h"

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
