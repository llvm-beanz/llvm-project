//===- RayCalls.h - Canonical ray-tracing calls -----------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The API-neutral ray-tracing contract importers raise DXIL and SPIR-V ray
// operations into, and the CPU-internal form `feme::cpu::RayLoweringPass`
// lowers inline ray queries to. See "Ray tracing" in
// feme/docs/FeMeCPUDesign.md for the full contract and the DXIL/SPIR-V
// mapping tables.
//
// Raised (importer-produced) calls; all scalar, one invocation's view:
//
//   i32   @feme.ray.query.allocate(i32 ConstRayFlags)
//   void  @feme.ray.query.trace_inline(i32 Q, i64 AS, i32 RayFlags,
//             i32 CullMask, float OX, float OY, float OZ, float TMin,
//             float DX, float DY, float DZ, float TMax)
//   i1    @feme.ray.query.proceed(i32 Q)
//   void  @feme.ray.query.abort(i32 Q)
//   void  @feme.ray.query.commit_triangle(i32 Q)
//   void  @feme.ray.query.commit_procedural(i32 Q, float T)
//   i32   @feme.ray.query.get.i32(i32 Q, i32 RayQueryField, i32 Index)
//   float @feme.ray.query.get.f32(i32 Q, i32 RayQueryField, i32 Index)
//
//   void  @feme.ray.trace(i64 AS, i32 RayFlags, i32 CullMask, i32 SbtOffset,
//             i32 SbtStride, i32 MissIndex, float OX, float OY, float OZ,
//             float TMin, float DX, float DY, float DZ, float TMax,
//             ptr Payload, i32 PayloadSize)
//   i1    @feme.ray.report_hit(float T, i32 HitKind, ptr Attributes,
//             i32 AttributeSize)
//   void  @feme.ray.ignore_hit()
//   void  @feme.ray.accept_hit_and_end_search()
//   void  @feme.ray.call_shader(i32 Index, ptr Data, i32 DataSize)
//   i32   @feme.ray.sysval.i32(i32 RaySystemValue, i32 Index)
//   float @feme.ray.sysval.f32(i32 RaySystemValue, i32 Index)
//   ptr   @feme.ray.incoming(i32 RayIncoming)
//
// Shader execution reordering; a hit object is an `[FemeHitObjectWords x
// i32]` value laid out as `FemeHitObject` (RuntimeABI.h), which compiled
// code reads and builds inline except through these calls:
//
//   [64 x i32] @feme.ray.hitobject.trace(<feme.ray.trace operands>)
//   [64 x i32] @feme.ray.hitobject.from_query(i32 Q)
//   [64 x i32] @feme.ray.hitobject.from_query_attrs(i32 Q, i32 HitKind,
//             ptr Attributes, i32 AttributeSize)
//   void  @feme.ray.hitobject.invoke([64 x i32] H, ptr Payload,
//             i32 PayloadSize)
//   i32   @feme.ray.hitobject.load_local_root([64 x i32] H, i32 Offset)
//   void  @feme.ray.hitobject.reorder([64 x i32] H, i32 CoherenceHint,
//             i32 HintBits)
//
// Lowered inline-query form (SIMD stages only, between
// `RayLoweringPass` and `SIMDizePass`):
//
//   @feme.cpu.ray.query.<op>(ptr Ctx, ptr State, i32 Q, <op operands>,
//                            i1 Active)
//
// with the raised op's own result type. `SIMDizePass` scalarizes each one
// into per-lane calls through `FemeRayContext` (`emitRayQueryHostCall`).
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TRANSFORMS_CPU_RAYCALLS_H
#define FEME_TRANSFORMS_CPU_RAYCALLS_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/IRBuilder.h"

#include <optional>

namespace llvm {
class CallInst;
class StructType;
} // namespace llvm

namespace feme::cpu {

/// One inline ray-query operation.
enum class RayQueryOp {
  Allocate,
  Initialize,
  Proceed,
  Abort,
  CommitTriangle,
  CommitProcedural,
  GetU32,
  GetF32,
};

/// One pipeline ray operation (ray-tracing stages only).
enum class RayPipelineOp {
  TraceRay,
  ReportHit,
  IgnoreHit,
  AcceptHitAndEndSearch,
  CallShader,
  SystemValueU32,
  SystemValueF32,
  Incoming,
  HitObjectTraceRay,
  HitObjectFromQuery,
  HitObjectFromQueryWithAttributes,
  HitObjectInvoke,
  HitObjectLoadLocalRootTableConstant,
  MaybeReorderThread,
};

/// The raised `feme.ray.query.*` name of \p Op.
llvm::StringRef getRayQueryCallName(RayQueryOp Op);
/// The lowered `feme.cpu.ray.query.*` name of \p Op (not `Allocate`).
llvm::StringRef getLoweredRayQueryCallName(RayQueryOp Op);
/// The raised `feme.ray.*` name of \p Op.
llvm::StringRef getRayPipelineCallName(RayPipelineOp Op);

/// Recognizes a raised `feme.ray.query.*` call.
std::optional<RayQueryOp> matchRayQueryCall(const llvm::CallInst &CI);
/// Recognizes a lowered `feme.cpu.ray.query.*` call.
std::optional<RayQueryOp> matchLoweredRayQueryCall(const llvm::CallInst &CI);
/// Recognizes a raised pipeline `feme.ray.*` call.
std::optional<RayPipelineOp> matchRayPipelineCall(const llvm::CallInst &CI);

/// Whether \p Name is any raised or lowered ray-tracing call.
bool isRayCallName(llvm::StringRef Name);

/// A slot handle `feme.ray.query.allocate` lowers to carries the query's
/// constant ray flags above this shift and its slot index below it.
constexpr unsigned RayQueryFlagsShift = 16;
constexpr uint32_t RayQuerySlotMask = (1u << RayQueryFlagsShift) - 1;

/// Emits the call through `FemeRayContext` (\p Ctx) for one lane's query
/// \p Op on the per-lane state \p State, gated by \p Active (an `i1`),
/// passing the op's own operands \p OpArgs (the raised call's operands
/// after the query handle). Returns the result converted to the raised
/// call's type (`i1` for `Proceed`), or null for a void op.
llvm::Value *emitRayQueryHostCall(llvm::IRBuilder<> &Builder, RayQueryOp Op,
                                  llvm::Value *Ctx, llvm::Value *State,
                                  llvm::Value *Active,
                                  llvm::ArrayRef<llvm::Value *> OpArgs);

/// The address of query slot \p Q's state for lane \p Lane of a
/// \p WaveSize-wide wave, given the stage's query storage \p StateBase.
llvm::Value *emitRayQueryStatePtr(llvm::IRBuilder<> &Builder,
                                  llvm::Value *StateBase, llvm::Value *Q,
                                  unsigned WaveSize, unsigned Lane);

/// Field indices into `getRayStageArgsType`, matching `FemeRayStageArgs`.
enum RayStageArgsField : unsigned {
  RayStageArgsAbiVersion = 0,
  RayStageArgsStatus = 1,
  RayStageArgsResources = 2,
  RayStageArgsRayContext = 3,
  RayStageArgsHostFrame = 4,
  RayStageArgsPayload = 5,
  RayStageArgsAttributes = 6,
  RayStageArgsShaderRecord = 7,
  RayStageArgsSystemValues = 8,
  RayStageArgsReserved = 9,
};

/// The LLVM struct type mirroring `FemeRayStageArgs` (RuntimeABI.h);
/// `FemeRaySystemValues` is mirrored as an array of 32-bit words.
llvm::StructType *getRayStageArgsType(llvm::LLVMContext &Ctx);

/// The name of the `FemeDispatchArgs::RayContext` wave-body parameter
/// `RayLoweringPass` appends to a SIMD stage using inline ray queries, and
/// of the `FemeRayStageArgs *` parameter it appends to a ray stage.
constexpr llvm::StringLiteral RayContextParamName = "ray_context";
constexpr llvm::StringLiteral RayStageArgsParamName = "ray_args";

/// A compute, task, or mesh stage whose inline query state exceeds
/// `FemeRayQueryStorageLimit` (too large for the native stack) instead
/// takes it through a `ray_query_storage` wave-body parameter, which
/// `feme::cpu::EntryWrapperPass` points into the host-supplied per-group
/// buffer. `RayQueryStorageMDName` records the per-wave byte count, up to
/// `RayQueryHostStorageLimit`.
constexpr llvm::StringLiteral RayQueryStorageParamName = "ray_query_storage";
constexpr llvm::StringLiteral RayQueryStorageMDName =
    "feme.cpu.ray_query_storage";
constexpr uint64_t RayQueryHostStorageLimit = 16 * 1024 * 1024;

/// The per-wave host query storage `RayLoweringPass` requested for \p M,
/// if any.
std::optional<uint64_t> getRayQueryHostStorageSize(const llvm::Module &M);
} // namespace feme::cpu

#endif // FEME_TRANSFORMS_CPU_RAYCALLS_H
