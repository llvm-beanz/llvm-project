//===- WarpShaderRuntime.h - Native WARP shader ownership
//----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TOOLS_WARPSHADERRUNTIME_H
#define FEME_TOOLS_WARPSHADERRUNTIME_H

#include "WarpRootValidation.h"
#include "feme/Target/CPU/ExecutableStage.h"
#include "feme/Transforms/DXIL/RootBindingPlan.h"
#include "llvm/ADT/IntrusiveRefCntPtr.h"
#include "llvm/Support/Error.h"

#include <array>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

namespace feme::warp {

class CompilerMemoryLease {
  FeMeWarpMemoryCallbacks Callbacks;
  void *Token = nullptr;

public:
  CompilerMemoryLease() = default;
  CompilerMemoryLease(const CompilerMemoryLease &) = delete;
  CompilerMemoryLease &operator=(const CompilerMemoryLease &) = delete;
  CompilerMemoryLease(CompilerMemoryLease &&Other)
      : Callbacks(Other.Callbacks), Token(std::exchange(Other.Token, nullptr)) {
  }
  ~CompilerMemoryLease() {
    if (Token)
      Callbacks.Release(Callbacks.Context, Token);
  }
  const FeMeWarpMemoryCallbacks *callbacks() const {
    return Callbacks.Reserve ? &Callbacks : nullptr;
  }
  void swap(CompilerMemoryLease &Other) {
    std::swap(Callbacks, Other.Callbacks);
    std::swap(Token, Other.Token);
  }
  /// Failed native deallocation must not make live backing available again.
  void retainLeakedBacking() { Token = nullptr; }
  std::int32_t reserve(const FeMeWarpMemoryCallbacks *Memory,
                       std::uint64_t Bytes);
};

struct SharedShader : llvm::ThreadSafeRefCountedBase<SharedShader> {
  CompilerMemoryLease Charge;
  CompilerMemoryLease ReflectionCharge;
  std::shared_ptr<feme::cpu::ExecutableStage> Stage;
  feme::dxil::ShaderBindingRequirements Bindings;
  std::optional<ComputeBindingRequirementsView> ImportedBindings;
  bool HasBindings;
  bool UsesNativeImageOrSamplerHeap = false;
  SharedShader(CompilerMemoryLease &&Charge,
               feme::dxil::ShaderBindingRequirements &&Bindings,
               bool HasBindings, bool NativeImageHeap)
      : Charge(std::move(Charge)), Bindings(std::move(Bindings)),
        HasBindings(HasBindings),
        UsesNativeImageOrSamplerHeap(NativeImageHeap) {}
  SharedShader(CompilerMemoryLease &&Charge,
               ComputeBindingRequirementsView Requirements,
               bool NativeImageHeap)
      : Charge(std::move(Charge)), ImportedBindings(Requirements),
        HasBindings(true), UsesNativeImageOrSamplerHeap(NativeImageHeap) {}

  feme::warp::ComputeBindingRequirementsView getBindings() const {
    if (ImportedBindings)
      return *ImportedBindings;
    return {Bindings.size(), this, [](const void *Context, size_t Index) {
              const auto &R =
                  static_cast<const SharedShader *>(Context)->Bindings[Index];
              return feme::warp::ComputeBindingRequirement{
                  {R.Class, R.Space, R.Register, R.Count, R.RequiredRootFlags,
                   R.IsRawBuffer, R.SamplerMode},
                  R.RootBufferAlignment,
                  R.HeapClass,
                  R.BufferKind,
                  R.ImageKind,
                  R.ComponentType};
            }};
  }
};

/// All borrowed reflection/requirement storage must belong to Storage.
/// The transport validates code, reflection and signature before adoption.
struct RuntimeComputeShaderDesc {
  cpu::ExecutableStage::StorageOwner Storage;
  void *EntryFn = nullptr;
  cpu::ResourceInfoView Resources;
  unsigned WaveSize = 0;
  std::array<std::uint32_t, 3> GroupSize{};
  cpu::GroupSharedRequirements Shared;
  std::uint32_t SideEffectFlags = 0;
  llvm::ArrayRef<std::uint8_t> Signature;
  bool SupportsExecutionGuard = false, SupportsRuntimeBindings = false;
  ComputeBindingRequirementsView Requirements;
  bool UsesNativeImageOrSamplerHeap = false;

  explicit RuntimeComputeShaderDesc(cpu::ExecutableStage::StorageOwner Storage)
      : Storage(std::move(Storage)) {}
};

/// Consumes the admitted transport owner, including on failure. Requires
/// retained memory callbacks; failure leaves a null shader and unchanged Info.
std::int32_t adoptComputeShader(RuntimeComputeShaderDesc Desc, void **Compiled,
                                FeMeWarpCompiledShaderInfo *Info);

struct PipelineGroupShared {
  CompilerMemoryLease Charge;
  std::unique_ptr<std::uint8_t[]> Allocation;
  void *Memory = nullptr;
  std::mutex Mutex;

  explicit PipelineGroupShared(CompilerMemoryLease &&Charge)
      : Charge(std::move(Charge)) {}
};

struct PipelineGroupSharedDeleter {
  void operator()(PipelineGroupShared *Storage) const {
    // Keep the owner extent charged through deallocation as well.
    CompilerMemoryLease Charge(std::move(Storage->Charge));
    delete Storage;
  }
};

using PipelineGroupSharedOwner =
    std::unique_ptr<PipelineGroupShared, PipelineGroupSharedDeleter>;

struct CompiledShader : llvm::ThreadSafeRefCountedBase<CompiledShader> {
  CompilerMemoryLease Charge;
  llvm::IntrusiveRefCntPtr<SharedShader> Storage;
  PipelineGroupSharedOwner GroupShared;
  CompiledShader(CompilerMemoryLease &&Charge, SharedShader *Storage)
      : Charge(std::move(Charge)), Storage(Storage) {}
};

/// Caller retains Storage and has admitted the exact wrapper allocation.
std::int32_t wrapShader(SharedShader *Storage, CompilerMemoryLease Charge,
                        void **Compiled, FeMeWarpCompiledShaderInfo *Info);

cpu::ResourceFormat typedBufferFormat(std::uint32_t Format);
std::uint32_t typedBufferElementSize(cpu::ResourceFormat Format);
std::int32_t report(llvm::Error Error);

} // namespace feme::warp

#endif
