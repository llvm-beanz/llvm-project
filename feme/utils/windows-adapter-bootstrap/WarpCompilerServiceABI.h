//===- WarpCompilerServiceABI.h - Admitted compiler service --------*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_UTILS_WINDOWS_ADAPTER_BOOTSTRAP_WARPCOMPILERSERVICEABI_H
#define FEME_UTILS_WINDOWS_ADAPTER_BOOTSTRAP_WARPCOMPILERSERVICEABI_H

#include "WarpShaderCompilerABI.h"

#if defined(FEME_WARP_COMPILER_STATIC)
#define FEME_WARP_COMPILER_SERVICE_API
#elif defined(FEME_WARP_COMPILER_EXPORTS)
#define FEME_WARP_COMPILER_SERVICE_API __declspec(dllexport)
#else
#define FEME_WARP_COMPILER_SERVICE_API __declspec(dllimport)
#endif

inline constexpr std::uint32_t FeMeWarpCompilerServiceVersion = 1;
inline constexpr std::uint32_t FeMeWarpCompilerInputDXIL = 1;

struct FeMeWarpCompilerRequest {
  std::uint32_t Size = sizeof(FeMeWarpCompilerRequest);
  std::uint32_t Version = FeMeWarpCompilerServiceVersion;
  std::uint32_t Flags = 0;
  std::uint32_t Count = 0;
  const std::uint32_t *Words = nullptr;
  const wchar_t *WorkerPath = nullptr;
  /// Atomically move admission using Info->Memory->Context. Failure preserves
  /// both tokens and their liabilities. Bytes includes transferred token
  /// storage; enforced source capacity is reduced before this callback.
  std::int32_t (*Transfer)(void *Context, void **Source, void **Destination,
                           std::uint64_t Bytes) = nullptr;
  /// Active-compilation deadline; UINT32_MAX (Win32 INFINITE) is invalid.
  /// Stock WARP has no compile deadline, so the default is only a hang
  /// backstop: large shaders (e.g. GPU-based-validation instrumented ones)
  /// legitimately take tens of seconds under load.
  std::uint32_t TimeoutMs = 600000;
};

/// Resolve the worker beside the runtime DLL, not the process or current
/// directory. Path is caller-owned storage of Capacity wide characters.
extern "C" FEME_WARP_COMPILER_SERVICE_API std::int32_t
FeMeWarpGetCompilerWorkerPath(wchar_t *Path, std::uint32_t Capacity);

/// Compile through an admitted, supervised worker without a parent compiler.
/// Requires Info->Memory and its matching atomic Transfer callback. Request
/// and callback values are captured before admission. Words/path remain
/// unchanged through return; callback context outlives derived runtime owners.
/// Failure clears Compiled and preserves Info. No direct-compiler fallback.
/// Successful shaders use bridge24's normalized-root runtime operations.
/// Direct compilation and serialized-container root validation remain on the
/// compatibility compiler DLL, not the compiler-free runtime DLL.
extern "C" FEME_WARP_COMPILER_SERVICE_API std::int32_t
FeMeWarpCompileShaderWorker(const FeMeWarpCompilerRequest *Request,
                            void **Compiled, FeMeWarpCompiledShaderInfo *Info);

#undef FEME_WARP_COMPILER_SERVICE_API

#endif
