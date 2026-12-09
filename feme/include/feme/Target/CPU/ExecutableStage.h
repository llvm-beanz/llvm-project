//===- ExecutableStage.h - CPU native stage runtime --------------*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TARGET_CPU_EXECUTABLESTAGE_H
#define FEME_TARGET_CPU_EXECUTABLESTAGE_H

#include "feme/Target/CPU/ResourceHeap.h"
#include "feme/Transforms/CPU/GroupSharedInfo.h"

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>

namespace feme::cpu {

/// Native entry ownership, reflection and invocation without a compiler/JIT.
/// The storage owner must keep code and borrowed reflection alive until
/// release.
class ExecutableStage {
public:
  using StorageOwner = std::unique_ptr<void, void (*)(void *)>;

  ExecutableStage(StorageOwner Storage, void *EntryFn, ShaderStage Stage,
                  ResourceInfoView Info, unsigned WaveSize,
                  std::array<uint32_t, 3> GroupSize,
                  GroupSharedRequirements GroupSharedReqs,
                  uint32_t SideEffectFlags, llvm::ArrayRef<uint8_t> Signature,
                  bool SupportsExecutionGuard = false,
                  bool SupportsRuntimeBindings = false);
  virtual ~ExecutableStage();
  ExecutableStage(ExecutableStage &&) noexcept;
  ExecutableStage &operator=(ExecutableStage &&) noexcept;
  ExecutableStage(const ExecutableStage &) = delete;
  ExecutableStage &operator=(const ExecutableStage &) = delete;

  ShaderStage getStage() const { return Stage; }
  ResourceInfoView getResourceInfo() const { return Info; }
  llvm::ArrayRef<uint8_t> getSignature() const { return Signature; }
  unsigned getWaveSize() const { return WaveSize; }
  std::array<uint32_t, 3> getGroupSize() const { return GroupSize; }
  StageArtifactInfo getArtifactInfo() const;

  /// Cooperative failures are recorded by the borrowed execution guard.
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

  void *EntryFn;
  ShaderStage Stage;
  unsigned WaveSize;
  std::array<uint32_t, 3> GroupSize;
  GroupSharedRequirements GroupSharedReqs;
  uint32_t SideEffectFlags;
  bool SupportsExecutionGuard;
  bool SupportsRuntimeBindings;
  std::unique_ptr<std::mutex> ReferenceInvocationMutex;

protected:
  void setReflection(ResourceInfoView NewInfo,
                     llvm::ArrayRef<uint8_t> NewSignature) {
    Info = NewInfo;
    Signature = NewSignature;
  }

private:
  StorageOwner Storage;
  ResourceInfoView Info;
  llvm::ArrayRef<uint8_t> Signature;
};

} // namespace feme::cpu

#endif // FEME_TARGET_CPU_EXECUTABLESTAGE_H
