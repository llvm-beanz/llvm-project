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

#include "feme/Target/CPU/ExecutableStage.h"
#include "feme/Target/CPU/Pipeline.h"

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
class MemoryBuffer;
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

/// Optional COFF allocator override with the prospective object buffer.
/// The buffer is borrowed for this call; a null result fails materialization.
using COFFMemoryManagerFactory =
    std::function<std::unique_ptr<llvm::RTDyldMemoryManager>(
        const llvm::MemoryBuffer &)>;

/// Receives mapped object sections before relocation finalization.
using COFFObjectLoadedCallback =
    std::function<void(const llvm::object::ObjectFile &,
                       const llvm::RuntimeDyld::LoadedObjectInfo &)>;

/// Resolves external addresses in the executor, without host-process fallback.
/// A zero address leaves the symbol undefined.
using COFFSymbolLookup =
    std::function<llvm::Expected<uint64_t>(llvm::StringRef)>;

class CompiledStage : public ExecutableStage {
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

  ~CompiledStage() override;
  CompiledStage(CompiledStage &&) noexcept;
  CompiledStage &operator=(CompiledStage &&) noexcept;
  CompiledStage(const CompiledStage &) = delete;
  CompiledStage &operator=(const CompiledStage &) = delete;

  const ResourceInfo &getResourceInfo() const { return Info; }

  CompiledStage(std::unique_ptr<llvm::orc::LLJIT> JIT, void *EntryFn,
                ShaderStage Stage, ResourceInfo Info, unsigned WaveSize,
                std::array<uint32_t, 3> GroupSize,
                GroupSharedRequirements GroupSharedReqs,
                uint32_t SideEffectFlags, std::vector<uint8_t> Signature,
                bool SupportsExecutionGuard = false,
                bool SupportsRuntimeBindings = false, bool Reference = false);

  std::unique_ptr<llvm::orc::LLJIT> JIT;
  ResourceInfo Info;
  std::vector<uint8_t> Signature;
};

} // namespace feme::cpu

#endif // FEME_TARGET_CPU_COMPILEDSTAGE_H
