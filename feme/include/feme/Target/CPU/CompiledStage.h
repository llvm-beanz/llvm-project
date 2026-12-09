//===- CompiledStage.h - FeMe CPU target compiled-code object -----*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file declares feme::cpu::CompiledStage, the compiled-code ownership
// object shared by every CPU-target stage. It owns the ORC JIT instance, the
// compiled entry point in it, and the reflection needed to prepare a compute
// dispatch or a vertex/fragment batch against it.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TARGET_CPU_COMPILEDSTAGE_H
#define FEME_TARGET_CPU_COMPILEDSTAGE_H

#include "feme/Target/CPU/Pipeline.h"
#include "feme/Target/CPU/ResourceHeap.h"
#include "feme/Target/CPU/ResourceInfo.h"
#include "feme/Transforms/CPU/GroupSharedInfo.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ExecutionEngine/RuntimeDyld.h"
#include "llvm/Support/Error.h"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

namespace llvm {
class RTDyldMemoryManager;
namespace orc {
class LLJIT;
} // namespace orc
} // namespace llvm

namespace feme {
class Context;
class Module;
} // namespace feme

namespace feme::cpu {

struct JITOptions;

/// Optional COFF allocator override; a null result fails materialization.
using COFFMemoryManagerFactory =
    std::function<std::unique_ptr<llvm::RTDyldMemoryManager>()>;

/// Receives mapped object sections before relocation finalization.
using COFFObjectLoadedCallback =
    std::function<void(const llvm::object::ObjectFile &,
                       const llvm::RuntimeDyld::LoadedObjectInfo &)>;

/// Resolves external addresses in the executor, without host-process fallback.
/// A zero address leaves the symbol undefined.
using COFFSymbolLookup =
    std::function<llvm::Expected<uint64_t>(llvm::StringRef)>;

class CompiledStage {
public:
  static llvm::Expected<std::unique_ptr<CompiledStage>>
  create(Context &Ctx, feme::Module M, const JITOptions &Opts,
         COFFMemoryManagerFactory CreateMemoryManager = {});

  /// Explicit unwind/object hooks require a COFF memory manager.
  static llvm::Expected<std::unique_ptr<CompiledStage>>
  create(Context &Ctx, feme::Module M, const StageCompileOptions &Opts,
         COFFMemoryManagerFactory CreateMemoryManager = {},
         bool EmitUnwindTables = false,
         COFFObjectLoadedCallback NotifyLoaded = {},
         COFFSymbolLookup LookupSymbol = {});

  ~CompiledStage();
  CompiledStage(CompiledStage &&) noexcept;
  CompiledStage &operator=(CompiledStage &&) noexcept;
  CompiledStage(const CompiledStage &) = delete;
  CompiledStage &operator=(const CompiledStage &) = delete;

  ShaderStage getStage() const { return Stage; }
  const ResourceInfo &getResourceInfo() const { return Info; }
  unsigned getWaveSize() const { return WaveSize; }
  std::array<uint32_t, 3> getGroupSize() const { return GroupSize; }

  StageArtifactInfo getArtifactInfo() const;

  /// Validates the invocation ABI. Cooperative execution failures are retained
  /// by the borrowed guard's RecordFailure callback, not this Error result.
  /// Reference stages serialize calls because their invocation IDs are globals.
  llvm::Error invokeGroup(const PreparedDispatch &Prepared,
                          std::array<uint32_t, 3> GroupID,
                          llvm::MutableArrayRef<uint8_t> GroupShared) const;

  llvm::Error invokeVertices(const PreparedVertexBatch &Prepared) const;
  llvm::Error invokeFragments(const PreparedFragmentBatch &Prepared) const;
  llvm::Error invokePatch(const PreparedPatchBatch &Prepared) const;
  llvm::Error
  invokePatchConstant(const PreparedPatchConstantBatch &Prepared) const;
  llvm::Error invokeDomain(const PreparedDomainBatch &Prepared) const;
  llvm::Error invokeGeometry(const PreparedGeometryBatch &Prepared) const;
  llvm::Error invokeMesh(const PreparedMeshBatch &Prepared) const;
  llvm::Error invokeTask(const PreparedTaskBatch &Prepared) const;

  CompiledStage(std::unique_ptr<llvm::orc::LLJIT> JIT, void *EntryFn,
                ShaderStage Stage, ResourceInfo Info, unsigned WaveSize,
                std::array<uint32_t, 3> GroupSize,
                GroupSharedRequirements GroupSharedReqs,
                uint32_t SideEffectFlags, std::vector<uint8_t> Signature,
                bool SupportsExecutionGuard = false,
                bool SupportsRuntimeBindings = false, bool Reference = false);

  std::unique_ptr<llvm::orc::LLJIT> JIT;
  void *EntryFn;
  ShaderStage Stage = ShaderStage::Compute;
  ResourceInfo Info;
  unsigned WaveSize = 1;
  std::array<uint32_t, 3> GroupSize = {1, 1, 1};
  GroupSharedRequirements GroupSharedReqs;
  uint32_t SideEffectFlags = 0;
  std::vector<uint8_t> Signature;
  bool SupportsExecutionGuard = false;
  bool SupportsRuntimeBindings = false;
  std::unique_ptr<std::mutex> ReferenceInvocationMutex;
};

} // namespace feme::cpu

#endif // FEME_TARGET_CPU_COMPILEDSTAGE_H
