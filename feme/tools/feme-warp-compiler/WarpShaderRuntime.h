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

#include "WarpCompilerMemory.h"
#include "WarpRootValidation.h"
#include "feme/Graphics/Geometry.h"
#include "feme/Graphics/Mesh.h"
#include "feme/Graphics/PatchPipeline.h"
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

/// A geometry stage has no group dimensions, so its declared
/// `GeometryState` travels in them instead; the existing reflection and
/// artifact transports then retain it without a separate wire field.
inline std::array<std::uint32_t, 3>
encodeGeometryState(const graphics::GeometryState &State) {
  return {0x10000u | std::uint32_t(State.InputPrimitive) |
              (std::uint32_t(State.OutputPrimitive) << 8),
          State.MaxOutputVertices,
          State.Invocations | (State.StreamCount << 16)};
}

inline std::optional<graphics::GeometryState>
decodeGeometryState(std::array<std::uint32_t, 3> Words) {
  auto Input = Words[0] & 0xff, Output = (Words[0] >> 8) & 0xff;
  auto Invocations = Words[2] & 0xffff, Streams = Words[2] >> 16;
  if ((Words[0] >> 16) != 1 ||
      Input > unsigned(graphics::GeometryInputPrimitive::TrianglesAdjacency) ||
      Output > unsigned(graphics::GeometryOutputPrimitive::TriangleStrip) ||
      !Words[1] || Words[1] > 1024 || !Invocations || Invocations > 32 ||
      Streams > 4)
    return std::nullopt;
  graphics::GeometryState State;
  State.InputPrimitive = graphics::GeometryInputPrimitive(Input);
  State.OutputPrimitive = graphics::GeometryOutputPrimitive(Output);
  State.MaxOutputVertices = Words[1];
  State.Invocations = Invocations;
  State.StreamCount = Streams;
  return State;
}

/// Hull and domain stages likewise carry their declared tessellator state in
/// the group dimensions: a hull phase records domain, partitioning, output
/// primitive and output control points; a domain stage records its domain.
inline std::array<std::uint32_t, 3>
encodeTessellationState(const graphics::TessellationState &State, bool Domain) {
  if (Domain)
    return {0x30000u | std::uint32_t(State.Domain), 0, 0};
  return {0x20000u | std::uint32_t(State.Domain) |
              (std::uint32_t(State.Partitioning) << 4) |
              (std::uint32_t(State.OutputPrimitive) << 8),
          State.OutputControlPointCount, 0};
}

inline std::optional<graphics::TessellationState>
decodeTessellationState(std::array<std::uint32_t, 3> Words, bool Domain) {
  auto Tag = Words[0] >> 16, Dom = Words[0] & 0xf, Part = (Words[0] >> 4) & 0xf,
       Prim = (Words[0] >> 8) & 0xff;
  if (Tag != (Domain ? 3u : 2u) ||
      Dom > unsigned(graphics::TessellatorDomain::Quad) || Words[2] ||
      (Domain
           ? (Words[0] & 0xfff0) || Words[1]
           : Part > unsigned(graphics::TessPartitioning::FractionalEven) ||
                 Prim > unsigned(graphics::TessOutputPrimitive::TriangleCcw) ||
                 (Words[0] & 0xf000) || !Words[1] || Words[1] > 32))
    return std::nullopt;
  graphics::TessellationState State;
  State.Domain = graphics::TessellatorDomain(Dom);
  State.HasDomainShape = true;
  if (!Domain) {
    State.Partitioning = graphics::TessPartitioning(Part);
    State.OutputPrimitive = graphics::TessOutputPrimitive(Prim);
    State.OutputControlPointCount = Words[1];
  }
  return State;
}

/// Mesh and amplification stages loop their thread groups inside the native
/// entry, so their declared output shape, payload bytes and per-group thread
/// count travel in the group dimensions as well.
struct MeshStageState {
  graphics::MeshState Mesh;
  std::uint32_t PayloadBytes = 0, Threads = 0;
};

inline std::array<std::uint32_t, 3>
encodeMeshStageState(const MeshStageState &State, bool Amplification) {
  std::uint32_t Group = State.PayloadBytes | (State.Threads << 16);
  if (Amplification)
    return {0x50000u, 0, Group};
  return {0x40000u | std::uint32_t(State.Mesh.OutputTopology),
          State.Mesh.MaxOutputVertices | (State.Mesh.MaxOutputPrimitives << 16),
          Group};
}

inline std::optional<MeshStageState>
decodeMeshStageState(std::array<std::uint32_t, 3> Words, bool Amplification) {
  MeshStageState State;
  State.PayloadBytes = Words[2] & 0xffff;
  State.Threads = Words[2] >> 16;
  if (State.PayloadBytes > 16384 || !State.Threads || State.Threads > 128)
    return std::nullopt;
  if (Amplification)
    return Words[0] == 0x50000u && !Words[1] ? std::optional(State)
                                             : std::nullopt;
  auto Topology = Words[0] & 0xffff;
  State.Mesh.MaxOutputVertices = Words[1] & 0xffff;
  State.Mesh.MaxOutputPrimitives = Words[1] >> 16;
  if ((Words[0] >> 16) != 4 ||
      (Topology != unsigned(graphics::MeshOutputTopology::Lines) &&
       Topology != unsigned(graphics::MeshOutputTopology::Triangles)) ||
      State.Mesh.MaxOutputVertices > 256 ||
      State.Mesh.MaxOutputPrimitives > 256)
    return std::nullopt;
  State.Mesh.OutputTopology = graphics::MeshOutputTopology(Topology);
  return State;
}

/// Stages whose resource bindings the runtime admits against a root signature.
inline bool stageHasBindings(ShaderStage Stage) {
  return Stage == ShaderStage::Compute || Stage == ShaderStage::Vertex ||
         Stage == ShaderStage::Hull || Stage == ShaderStage::Domain ||
         Stage == ShaderStage::Geometry || Stage == ShaderStage::Fragment ||
         Stage == ShaderStage::Mesh || Stage == ShaderStage::Amplification ||
         (Stage != ShaderStage::Library && isRayTracingStage(Stage));
}

/// A linked ray tracing pipeline's exports and shader groups.
struct RayPipelineState;
/// A linked work graph's nodes and backing-memory layout.
struct WorkGraphState;

struct SharedShader : llvm::ThreadSafeRefCountedBase<SharedShader> {
  CompilerMemoryLease Charge;
  CompilerMemoryLease ReflectionCharge;
  std::shared_ptr<feme::cpu::ExecutableStage> Stage;
  feme::dxil::ShaderBindingRequirements Bindings;
  std::optional<ComputeBindingRequirementsView> ImportedBindings;
  bool HasBindings;
  bool UsesNativeImageOrSamplerHeap = false;
  /// Set for FeMeWarpCreateRayPipeline objects: Stage is the first export's
  /// and the bindings are the union of the exports'.
  std::shared_ptr<RayPipelineState> Ray;
  /// Set for FeMeWarpCreateWorkGraph objects, like Ray.
  std::shared_ptr<WorkGraphState> Graph;
  SharedShader(CompilerMemoryLease &&Charge,
               feme::dxil::ShaderBindingRequirements &&Bindings,
               bool HasBindings, bool NativeImageHeap)
      : Charge(std::move(Charge)), Bindings(std::move(Bindings)),
        HasBindings(HasBindings),
        UsesNativeImageOrSamplerHeap(NativeImageHeap) {}
  SharedShader(CompilerMemoryLease &&Charge,
               ComputeBindingRequirementsView Requirements,
               bool NativeImageHeap, ShaderStage Stage)
      : Charge(std::move(Charge)), ImportedBindings(Requirements),
        HasBindings(stageHasBindings(Stage)),
        UsesNativeImageOrSamplerHeap(NativeImageHeap) {}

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
struct RuntimeShaderDesc {
  cpu::ExecutableStage::StorageOwner Storage;
  ShaderStage Stage = ShaderStage::Compute;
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

  explicit RuntimeShaderDesc(cpu::ExecutableStage::StorageOwner Storage)
      : Storage(std::move(Storage)) {}
};

/// Consumes the admitted transport owner, including on failure. Requires
/// retained memory callbacks; failure leaves a null shader and unchanged Info.
/// Conventional stages retain their identity; binding requirements are limited
/// to compute, vertex and pixel stages, matching the public frontend. This does
/// not validate serialized I/O.
std::int32_t adoptShader(RuntimeShaderDesc Desc, void **Compiled,
                         FeMeWarpCompiledShaderInfo *Info);

/// Compute-only wrapper; rejects a descriptor naming another stage.
std::int32_t adoptComputeShader(RuntimeShaderDesc Desc, void **Compiled,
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
  /// A compute pipeline's RAYQUERY_ALLOW_OPACITY_MICROMAPS_ON_PRE_SM69_SHADERS.
  bool AllowPreSM69OpacityMicromaps = false;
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
