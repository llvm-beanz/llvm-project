//===- WarpCompilerSupervisor.h - Admitted compiler jobs ----------*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TOOLS_WARPCOMPILERSUPERVISOR_H
#define FEME_TOOLS_WARPCOMPILERSUPERVISOR_H

#include "WarpCompilerArtifact.h"

namespace feme::warp {
std::size_t compilerTransportBytes(std::uint32_t Count);

struct CompilerJobCompletion {
  transport::CompilerArtifact &Artifact;
  transport::Message &Reply;
  HRESULT Result, TransportResult;
  DWORD Exit;
  bool TimedOut;
  transport::Request RejectedOperation;
  const JOBOBJECT_EXTENDED_LIMIT_INFORMATION &Limits;
  const JOBOBJECT_BASIC_ACCOUNTING_INFORMATION &Accounting;
  ULONGLONG DeadlineElapsed;
};
using CompilerJobObserver = void (*)(const CompilerJobCompletion &, void *);
using CompilerPacketTransfer = std::int32_t (*)(transport::CompilerArtifact &,
                                                transport::Message &, void *);
using CompilerJobReady = std::int32_t (*)(HANDLE Job, HANDLE Process,
                                          transport::Message &,
                                          SIZE_T &EnforcedLimit, void *);

struct CompilerJobRequest {
  const std::uint32_t *Words = nullptr;
  std::uint32_t Count = 0;
  bool DXIL = false;
  /// Hull phase selector forwarded as FeMeWarpCompiledShaderInfo::Phase.
  std::uint32_t Phase = 0;
  transport::Control Mode = transport::Control::Relocate;
  std::uint32_t Bindings = 0;
  bool Externals = false;
  bool WaitForResult = true, TransportCode = true;
  DWORD TimeoutMs = 600000;
  const wchar_t *Path = nullptr;
  CompilerMemoryTransferCallback Transfer = nullptr;
  CompilerPacketTransfer TransferPacket = nullptr;
  CompilerJobReady OnReady = nullptr;
  CompilerJobObserver Observe = nullptr;
  void *Context = nullptr;
  unsigned *CleanupCounter = nullptr;
  /// Persistent route only: set to whether the job ran on a newly launched
  /// worker rather than one with earlier jobs' history.
  bool *FreshWorker = nullptr;
};

/// The caller admits/owns Artifact. Inputs/path remain unchanged and
/// context/cleanup counter remain valid until return. Completion references
/// are callback-scoped; that callback may move
/// or consume the owner, which is not accessed afterward. Check the returned
/// HRESULT as well as observer/adoption results: cleanup can fail afterward.
/// Native cleanup failures affect that HRESULT even without CleanupCounter.
/// Status callbacks return S_OK for success. Packet transfer also preserves
/// S_FALSE for an unresolved symbol recorded by Artifact.transfer.
/// This retains the experimental worker limits, not product shader limits.
std::int32_t runCompilerWorker(transport::CompilerArtifact &Artifact,
                               const CompilerJobRequest &Request);

/// Production route: run the job on this process's single persistent worker,
/// launching or relaunching it as needed. Jobs are serialized. Any job that
/// does not leave the worker cleanly parked retires it; the next job launches
/// a fresh worker. OnReady and WaitForResult=false are not supported. The
/// worker's own memory is bounded by its job limit; only transported storage
/// and transient launch scratch are charged to the request's callbacks.
std::int32_t runPersistentCompilerWorker(transport::CompilerArtifact &Artifact,
                                         const CompilerJobRequest &Request);

/// Process id of the live persistent worker, or zero when none is running.
DWORD compilerWorkerProcessId();
} // namespace feme::warp

#endif
