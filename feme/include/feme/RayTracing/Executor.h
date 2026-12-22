//===- Executor.h - Host side of compiled ray tracing -----------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The API-neutral host side of ray tracing for compiled CPU stages (see
// "Ray tracing" in feme/docs/FeMeCPUDesign.md and "Ray execution" in
// feme/docs/FeMeGraphicsDesign.md):
//
//  - `RayQueryContext` implements the inline ray-query half of
//    `FemeRayContext` on top of `RayQuery`, for compute (or any) stages
//    that only use inline queries; pass `get()` as
//    `DispatchResources::RayContext`.
//  - `RayPipeline` + `PreparedTrace` + `dispatchRays` run a ray tracing
//    pipeline: ray generation over the launch grid (optionally across a
//    thread pool), with `TraceRay`/`ReportHit`/`CallShader` invoking the
//    compiled stage entry points the shader binding table selects,
//    recursing on the native stack.
//
// Both the D3D12 and Vulkan frontends use this unchanged; they only supply
// the address resolver (GPU VA / device address to acceleration-structure
// bytes), the shader-record resolver (shader identifier to pipeline group)
// and host views of the shader binding table regions.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_RAYTRACING_EXECUTOR_H
#define FEME_RAYTRACING_EXECUTOR_H

#include "feme/RayTracing/Traversal.h"
#include "feme/Target/CPU/RuntimeABI.h"

#include "llvm/Support/Error.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace llvm {
class ThreadPoolInterface;
} // namespace llvm

namespace feme::raytracing {

using cpu::FemeRayContext;
using cpu::FemeRayStageArgs;
using cpu::FemeShaderResources;

/// A compiled ray-tracing stage entry point
/// (`feme_cpu_entry_<name>`, see `FemeRayStageArgs`).
using RayStageEntryFn = void (*)(FemeRayStageArgs *);

/// The host data inline ray queries read (`FemeRayContext::Host`).
struct RayQueryHost {
  const AddressResolver *Resolver = nullptr;
  /// Honor opacity micromaps in queries a DXIL shader below SM 6.9
  /// allocated (D3D12's RAYQUERY_ALLOW_OPACITY_MICROMAPS_ON_PRE_SM69_SHADERS
  /// pipeline and state-object flags).
  bool AllowPreSM69OpacityMicromaps = false;
};

/// Inline ray queries only: `TraceRay`/`ReportHit`/`CallShader` are inert.
/// The resolver must outlive every dispatch using this context.
class RayQueryContext {
public:
  explicit RayQueryContext(const AddressResolver *Resolver,
                           bool AllowPreSM69OpacityMicromaps = false);
  RayQueryContext(const RayQueryContext &) = delete;
  RayQueryContext &operator=(const RayQueryContext &) = delete;

  const FemeRayContext *get() const { return &Ctx; }

private:
  RayQueryHost Host;
  FemeRayContext Ctx;
};

/// The stage a group's `General` entry point was compiled as.
enum class RayGeneralKind : uint8_t { Any, RayGeneration, Miss, Callable };

/// One pipeline shader group: `General` is the ray generation, miss or
/// callable entry point; a hit group uses the other three (each optional).
/// Each entry point may name its own bindings (a frontend whose stages each
/// have their own binding layout); null uses `PreparedTrace::Resources`.
/// A frontend that sets `GeneralKind` gets a record naming the group from
/// the wrong table (say a miss shader as ray generation, which would run
/// with no payload) reported as an error instead of run; `Any` (the
/// default) skips the check.
struct RayShaderGroup {
  RayStageEntryFn General = nullptr;
  RayStageEntryFn ClosestHit = nullptr;
  RayStageEntryFn AnyHit = nullptr;
  RayStageEntryFn Intersection = nullptr;
  const FemeShaderResources *GeneralResources = nullptr;
  const FemeShaderResources *ClosestHitResources = nullptr;
  const FemeShaderResources *AnyHitResources = nullptr;
  const FemeShaderResources *IntersectionResources = nullptr;
  RayGeneralKind GeneralKind = RayGeneralKind::Any;
};

struct RayPipelineLimits {
  /// D3D12 MaxTraceRecursionDepth / Vulkan maxPipelineRayRecursionDepth:
  /// ray generation is depth 0 and each nested `TraceRay` adds one.
  uint32_t MaxRecursionDepth = 1;
  /// Bound on nested `CallShader` calls (neither API counts them against
  /// the recursion depth, but they still recurse on the native stack).
  uint32_t MaxCallableDepth = 64;
  /// Largest attribute block an intersection stage may report.
  uint32_t MaxAttributeSize = 32;
  /// Native stack one ray generation invocation and everything it calls
  /// may use before a nested `TraceRay`/`CallShader` is refused.
  size_t StackBudget = 512 * 1024;
};

/// A linked ray tracing pipeline. The entry points are borrowed: whoever
/// owns the compiled stages keeps them alive while the pipeline is used.
struct RayPipeline {
  std::vector<RayShaderGroup> Groups;
  RayPipelineLimits Limits;
  /// Ray flags added to every `TraceRay` (D3D12 pipeline config1
  /// SKIP_TRIANGLES/SKIP_PROCEDURAL_PRIMITIVES, which share the ray flag
  /// bits; Vulkan pipeline skip flags).
  uint32_t RayFlags = 0;
  /// Whether `RayFlags` shows up in the stages' incoming ray flags. D3D12's
  /// `RayFlags()` reports the pipeline config1 flags; Vulkan's
  /// `IncomingRayFlagsKHR` reports only the flags passed to the trace.
  bool IncomingRayFlagsIncludePipelineFlags = true;
  /// Whether `TraceRay` honors opacity micromaps (D3D12 pipeline config1
  /// ALLOW_OPACITY_MICROMAPS); without it OMM-linked triangles keep their
  /// geometry opacity.
  bool AllowOpacityMicromaps = false;
  /// Whether inline ray queries a DXIL shader below SM 6.9 allocated honor
  /// opacity micromaps (D3D12 state-object
  /// RAYQUERY_ALLOW_OPACITY_MICROMAPS_ON_PRE_SM69_SHADERS).
  bool AllowPreSM69OpacityMicromaps = false;
};

/// A host view of one shader binding table region: records of `Stride`
/// bytes starting at `Base`, `Size` bytes in total. Ray generation uses
/// the first record only.
struct ShaderTableRegion {
  const uint8_t *Base = nullptr;
  uint64_t Stride = 0;
  uint64_t Size = 0;
};

/// Maps the shader identifier at the start of a shader record to a
/// `RayPipeline::Groups` index.
class ShaderRecordResolver {
public:
  virtual ~ShaderRecordResolver();
  /// The group \p Record names, or `std::nullopt` for a null identifier
  /// (no shader).
  virtual std::optional<uint32_t>
  resolveShaderGroup(const uint8_t *Record) const = 0;
};

/// Everything one `DispatchRays`/`vkCmdTraceRaysKHR` needs. All pointers
/// are borrowed for the duration of `dispatchRays`.
struct PreparedTrace {
  ShaderTableRegion RayGen;
  ShaderTableRegion Miss;
  ShaderTableRegion HitGroup;
  ShaderTableRegion Callable;
  /// Bytes from the start of a record to its local data (D3D local root
  /// arguments, Vulkan shaderRecordBufferKHR): the shader identifier size.
  uint32_t RecordDataOffset = 32;
  const ShaderRecordResolver *Records = nullptr;
  const AddressResolver *Resolver = nullptr;
  /// The global bindings every stage sees (`FemeRayStageArgs::Resources`).
  FemeShaderResources Resources = {};
  std::array<uint32_t, 3> LaunchSize = {1, 1, 1};
};

/// Runs \p Trace's ray generation shader once per launch index, across
/// \p Pool when given. Returns the first execution error (a missing ray
/// generation shader, an out-of-range shader record, exceeding the
/// recursion depth or stack budget, ...); the invocation that hit it skips
/// the offending call and continues.
llvm::Error dispatchRays(const RayPipeline &Pipeline,
                         const PreparedTrace &Trace,
                         llvm::ThreadPoolInterface *Pool = nullptr);

} // namespace feme::raytracing

#endif // FEME_RAYTRACING_EXECUTOR_H
