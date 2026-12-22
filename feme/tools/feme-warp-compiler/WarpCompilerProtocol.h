//===- WarpCompilerProtocol.h - Native compiler transport --------*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TOOLS_WARPCOMPILERPROTOCOL_H
#define FEME_TOOLS_WARPCOMPILERPROTOCOL_H

#include "..\..\utils\windows-adapter-bootstrap\WarpShaderCompilerABI.h"
#include "WarpCompilerReflection.h"
#include "feme/Core/ShaderStage.h"

#include <array>
#include <cstdint>
#include <optional>

#include <Windows.h>

namespace feme::warp::transport {

constexpr SIZE_T WorkerLimit = 1024ull * 1024 * 1024;
constexpr DWORD WorkerOOM = 0xe0460001;
constexpr DWORD WorkerFailure = 37;
constexpr std::uint32_t Magic = 0x464a4f42;
constexpr std::uint32_t MaxWords = 4 * 1024 * 1024;
constexpr std::uint32_t PacketSize = 65536;
constexpr std::uint32_t ProtocolVersion = 17;

enum class Control : std::uint32_t {
  Calibrate,
  Compile,
  TightCompile,
  Exit,
  Timeout,
  InvalidProgram,
  Relocate,
  BadPacket,
  BadEntry,
  MixedAdmission,
  BadMetadata,
  BadReflection,
  MissingSymbol,
  BadSymbolPacket,
  BadOriginalRequirement,
  BadMetadataSpan,
  BadSignatureVersion,
  BadSignatureCount
};

enum class Request : std::uint32_t {
  None,
  Code,
  ReadOnly,
  ReadWrite,
  Unwind,
  Copy,
  Finalize,
  Describe,
  Symbol,
  Reserve,
  MetadataReserve,
  MetadataCopy
};

struct ArenaPlan {
  std::uint64_t Bytes[3]{};
  std::uint64_t Alignment[3]{};
  std::uint64_t SectionCount = 0;
};

struct Packet {
  Request Operation = Request::None;
  std::uint32_t Section = 0;
  std::uint64_t Size = 0;
  std::uint64_t Alignment = 0;
  std::uint64_t Address = 0;
  std::uint64_t Offset = 0;
  HRESULT Result = E_PENDING;
};

struct Message {
  std::uint32_t Signature = Magic;
  std::uint32_t Version = ProtocolVersion;
  std::uint32_t Words = 0;
  std::uint32_t DXIL = 0;
  std::uint32_t Bindings = 0;
  std::uint32_t Externals = 0;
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
  std::uint64_t Entry = 0;
  std::uint32_t ExecutionFlags = 0;
  LONG AdmissionCalls = 0;
  /// Worker-side handle (PROCESS_VM_OPERATION) to the parent, published only
  /// when the parent prohibits dynamic code (ACG). The worker then makes code
  /// sections executable remotely before Finalize; the worker closes it.
  std::uint64_t ClientProcess = 0;
  RemoteReflection Reflection;
  Packet Transfer;
  std::array<unsigned char, PacketSize> Payload{};
};

/// Process-lifetime channel of a persistent worker. Each job's transport
/// mapping is duplicated into the worker and its handle value published here
/// before Go is signaled; the worker closes that handle after the job.
struct PersistentControl {
  std::uint32_t Signature = Magic;
  std::uint32_t Version = ProtocolVersion;
  std::uint64_t Transport = 0;
  LONG Started = 0;
  LONG Jobs = 0;
};

/// Whether this process prohibits dynamic code (Arbitrary Code Guard), so
/// transported code must be made executable by the worker.
bool dynamicCodeProhibited();

/// Classify a joined worker without treating an unrelated exit as OOM.
/// Successful shader replies and artifacts require separate validation.
std::int32_t compilerExitResult(const Message &M, DWORD Exit, bool TimedOut,
                                std::int32_t TransferResult);

/// Validate successful cross-process compute info against the active contract.
/// Logical dimensions follow Direct3D limits, not test-fixture identities.
bool validCompilerComputeInfo(const FeMeWarpCompiledShaderInfo &Info,
                              std::uint32_t ArtifactVersion,
                              std::uint32_t WaveSize);

/// Decode the conventional program kinds accepted by the public frontends.
std::optional<feme::ShaderStage> compilerProgramStage(std::uint32_t FirstWord,
                                                      bool DXIL);

/// Whether a reply's \p Stage satisfies \p Expected: equal, or for a library
/// any ray-tracing export stage or a compute (work-graph node) export.
inline bool compilerStageMatches(std::uint32_t Stage,
                                 feme::ShaderStage Expected) {
  if (Expected != feme::ShaderStage::Library)
    return Stage == unsigned(Expected);
  return Stage < unsigned(feme::ShaderStage::NumStages) &&
         Stage != unsigned(feme::ShaderStage::Library) &&
         (Stage == unsigned(feme::ShaderStage::Compute) ||
          feme::isRayTracingStage(feme::ShaderStage(Stage)));
}

/// Validate reply identity and preserve the public zero noncompute groups.
bool validCompilerStageInfo(const FeMeWarpCompiledShaderInfo &Info,
                            std::uint32_t ArtifactVersion,
                            std::uint32_t WaveSize, feme::ShaderStage Expected);

} // namespace feme::warp::transport

#endif
