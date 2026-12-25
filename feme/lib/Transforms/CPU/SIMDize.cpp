//===- SIMDize.cpp - CPU target Phase 4: widening ------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Roadmap milestone 4's widening algorithm, generalized by milestone 7 to a
// wave body that has already been through `feme::cpu::LinearizePass` (Phase
// 3): a CFG with no divergent branch, but now possibly a loop whose backedge
// is gated by `feme.cpu.mask.any` of a loop-carried mask.
//
//  1. Compute `feme::cpu::computeWaveUniformity` on the function as given.
//     Bail (leaving the function untouched, with a diagnostic) if a
//     divergent branch remains -- this pass's whole simplification depends
//     on control flow itself being uniform; a loop is fine as long as it has
//     none (see "Loops with divergent exits" in "Phase 3").
//  2. Build the widened function: the same signature plus the wave-body
//     interface parameters ("Wave-body interface" in "Phase 4: Widening"),
//     with the body spliced across unchanged (same technique
//     `feme::cpu::ResourceLoweringPass::addResourceEnvParams` uses).
//  3. Walk every instruction: a divergent instruction gets a widened
//     `<W x T>` replacement built from its operands' widened forms
//     (broadcasting a uniform operand at the point it's first needed); a
//     uniform instruction is left completely alone. Every divergent `phi`
//     across the whole function gets its (empty) widened replacement first,
//     in its own pass, so a loop header `phi`'s backedge incoming value --
//     not yet widened when the header is first reached in reverse post-order
//     -- resolves to the real widened value rather than a stale broadcast of
//     the soon-to-be-erased scalar one; the incoming values themselves are
//     filled in a third and final pass. A handful of cases don't fit the
//     generic elementwise rule and are special-cased:
//      - The per-lane-varying builtins (thread id, ...) become
//        `feme.cpu.builtin.*` calls (see feme::cpu::BuiltinCalls) -- Phase 5
//        lowers the arithmetic, not this pass.
//      - A `feme.cpu.resource.*` call with any divergent operand is
//        scalarized: `W` unrolled scalar calls to the same callee,
//        extracting per-lane operands and reassembling a loaded result into
//        a vector (see "Widening" table's "masked feme.cpu.resource.* call"
//        row), ANDing the call's own (possibly divergent, once
//        `feme::cpu::LinearizePass` has masked it) governing mask into the
//        wave's entry mask.
//      - `feme.cpu.mask.any` is uniform (`feme::cpu::WaveTTIImpl` classifies
//        it that way) but its operand isn't: it is lowered in place to
//        `llvm.vector.reduce.or` over the widened operand, the real
//        cross-lane reduction it stands in for.
//      - `llvm.{dx,spv}.group.id` is uniform (a group's id is the same for
//        every lane) and is simply replaced by the corresponding wave-body
//        `GroupID` parameter component.
//      - A raised wave intrinsic (other than `wave.getlaneindex`, handled as
//        a per-lane-varying builtin above) becomes a canonical
//        `feme.cpu.wave.*` call (see feme::cpu::WaveCalls) over the
//        widened operand(s) and the wave's entry mask -- `WaveLoweringPass`
//        lowers the actual cross-lane reduction/scan/broadcast arithmetic,
//        not this pass, mirroring the resource-call/builtin split above.
//
// Any divergent instruction the elementwise rule and these special cases
// don't otherwise cover -- atomics, chiefly -- falls back to a generic,
// per-lane scalarization: `W` clones of the instruction, each fed its
// lane's extracted scalar operands, with the per-lane results reassembled
// into a vector (see `FunctionWidener::widenScalarizedFallback`, "the
// scalarization fallback" in roadmap milestone 7). This is what makes
// widening total: it never has to reject an unsupported divergent opcode.
// A divergent call not otherwise recognized (e.g. a math libcall) is the
// one exception -- its callee is one of its own operands, which the
// generic fallback does not know to leave alone -- so it remains an error.
//
//===----------------------------------------------------------------------===//

#include "feme/Transforms/CPU/SIMDize.h"

#include "GroupShared.h"
#include "StageMaskCalls.h"
#include "feme/Analysis/CPU/WaveUniformity.h"
#include "feme/Core/ShaderStage.h"
#include "feme/Core/StageOps.h"
#include "feme/Target/CPU/WaveSize.h"
#include "feme/Transforms/CPU/AtomicRMWIdentity.h"
#include "feme/Transforms/CPU/BoundResourceNormalization.h"
#include "feme/Transforms/CPU/BuiltinCalls.h"
#include "feme/Transforms/CPU/ImageCalls.h"
#include "feme/Transforms/CPU/LinAlgLowering.h"
#include "feme/Transforms/CPU/MaskIntrinsics.h"
#include "feme/Transforms/CPU/RayCalls.h"
#include "feme/Transforms/CPU/ResourceCalls.h"
#include "feme/Transforms/CPU/WaveCalls.h"

#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/PostOrderIterator.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/CycleAnalysis.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/Analysis/VectorUtils.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/IntrinsicsDirectX.h"
#include "llvm/IR/IntrinsicsSPIRV.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/raw_ostream.h"

#include <array>
#include <optional>

using namespace llvm;
using namespace feme::cpu;

namespace feme::cpu {

std::optional<WaveBodyEnv> getWaveBodyEnv(Function &F) {
  WaveBodyEnv Env;
  bool Found = false;
  for (Argument &Arg : F.args()) {
    if (Arg.getName() == "wave_group_id_x")
      Env.GroupIDX = &Arg, Found = true;
    else if (Arg.getName() == "wave_group_id_y")
      Env.GroupIDY = &Arg, Found = true;
    else if (Arg.getName() == "wave_group_id_z")
      Env.GroupIDZ = &Arg, Found = true;
    else if (Arg.getName() == "wave_group_count_x")
      Env.GroupCountX = &Arg, Found = true;
    else if (Arg.getName() == "wave_group_count_y")
      Env.GroupCountY = &Arg, Found = true;
    else if (Arg.getName() == "wave_group_count_z")
      Env.GroupCountZ = &Arg, Found = true;
    else if (Arg.getName() == "wave_index")
      Env.WaveIndex = &Arg, Found = true;
    else if (Arg.getName() == "wave_entry_mask")
      Env.EntryMask = &Arg, Found = true;
    else if (Arg.getName() == "wave_sideeffect_mask")
      Env.SideEffectMask = &Arg, Found = true;
    else if (Arg.getName() == "wave_groupshared")
      Env.GroupShared = &Arg, Found = true;
    else if (Arg.getName() == "wave_execution_guard")
      Env.ExecutionGuard = &Arg, Found = true;
    else if (Arg.getName() == "wave_bound_ranges")
      Env.BoundRanges = &Arg, Found = true;
    else if (Arg.getName() == "wave_bound_range_count")
      Env.BoundRangeCount = &Arg, Found = true;
  }
  if (!Found)
    return std::nullopt;
  return Env;
}

} // namespace feme::cpu

namespace {

/// A widened integer division or remainder still runs in lanes outside the
/// wave's entry mask, whose operands (e.g. a masked load's zero passthru) can
/// be zero. The host divide instruction faults on that, so those lanes divide
/// by one instead; their results are never observed.
Value *guardDivisor(const BinaryOperator &BO, Value *WideDivisor,
                    Value *EntryMask, IRBuilder<> &Builder) {
  if (!BO.isIntDivRem() || !EntryMask || !WideDivisor->getType()->isVectorTy())
    return WideDivisor;
  if (auto *C = dyn_cast<Constant>(WideDivisor))
    if (Constant *Splat = C->getSplatValue(); Splat && !Splat->isNullValue())
      return WideDivisor;
  return Builder.CreateSelect(EntryMask, WideDivisor,
                              ConstantInt::get(WideDivisor->getType(), 1),
                              "divisor.entry");
}

/// A shader entry point's thread group dimensions, from `hlsl.numthreads`
/// (see feme::dxil::MetadataRaisingPass). Defaults to `{1, 1, 1}` if absent
/// or malformed, matching a single-invocation dispatch rather than failing:
/// every later computation this pass does with it degrades gracefully to
/// "one thread" in that case.
std::array<uint32_t, 3> getThreadGroupSize(const Function &F) {
  std::array<uint32_t, 3> Size{1, 1, 1};
  if (!F.hasFnAttribute("hlsl.numthreads"))
    return Size;
  StringRef NumThreads = F.getFnAttribute("hlsl.numthreads").getValueAsString();
  SmallVector<StringRef, 3> Components;
  NumThreads.split(Components, ',');
  if (Components.size() != 3)
    return Size;
  std::array<uint32_t, 3> Result;
  for (unsigned I = 0; I != 3; ++I)
    if (!llvm::to_integer(Components[I], Result[I], 10))
      return Size;
  return Result;
}

/// (roadmap L69(a)) Whether \p F is a compute entry point whose SPIR-V
/// module declared `DerivativeGroupQuadsKHR` -- stamped as the
/// `feme.compute.derivative.group`=`"quads"` function attribute by
/// `feme::vulkan::compileComputePipeline` once it has validated that
/// entry point's thread-group X/Y dimensions are both even (this mode's
/// own spec precondition; see `feme/lib/Vulkan/Pipeline.cpp`). When set,
/// every per-invocation identity builtin this function reads gets widened
/// with `createBuiltinCall`'s `QuadTiled` flag, so `feme::cpu::
/// WaveLoweringPass` decomposes it through the quad-tiled mapping
/// (`WaveLowering.cpp`'s file comment) instead of the plain row-major one.
bool functionUsesQuadTiledComputeDerivatives(const Function &F) {
  return F.hasFnAttribute("feme.compute.derivative.group") &&
         F.getFnAttribute("feme.compute.derivative.group").getValueAsString() ==
             "quads";
}

/// The wave size `SIMDizePass` should widen \p F to: the pass's own
/// constructor option if given, else \p F's `feme.cpu.wavesize` attribute
/// (see feme::Driver, "Wave Size Selection"), else `feme::cpu::MinWaveSize`.
unsigned resolveWaveSizeForFunction(const Function &F,
                                    unsigned OptionWaveSize) {
  if (OptionWaveSize)
    return OptionWaveSize;
  if (F.hasFnAttribute("feme.cpu.wavesize")) {
    unsigned W;
    if (!F.getFnAttribute("feme.cpu.wavesize")
             .getValueAsString()
             .getAsInteger(10, W))
      return W;
  }
  return MinWaveSize;
}

/// Which per-lane-varying raised builtin \p ID is, if any (see
/// feme::cpu::BuiltinCallKind); `std::nullopt` for anything else, including
/// `llvm.{dx,spv}.group.id` (uniform, handled separately -- see the file
/// comment above). (V4) `llvm.spv.subgroup.local.invocation.id` -- the
/// `SPIRV_BuiltIn::SubgroupLocalInvocationId` a Vulkan shader's lane index
/// within its subgroup, per "Builtin and execution-shape mapping" in
/// feme/docs/FeMeVulkanDesign.md -- is the exact same per-lane value
/// `llvm.dx.wave.getlaneindex` already is, so it shares that
/// `BuiltinCallKind::LaneIndex` classification rather than needing its own.
std::optional<BuiltinCallKind> classifyBuiltin(Intrinsic::ID ID) {
  switch (ID) {
  case Intrinsic::dx_thread_id:
  case Intrinsic::spv_thread_id:
    return BuiltinCallKind::ThreadId;
  case Intrinsic::dx_thread_id_in_group:
  case Intrinsic::spv_thread_id_in_group:
    return BuiltinCallKind::ThreadIdInGroup;
  case Intrinsic::dx_flattened_thread_id_in_group:
  case Intrinsic::spv_flattened_thread_id_in_group:
    return BuiltinCallKind::FlattenedThreadIdInGroup;
  case Intrinsic::dx_wave_getlaneindex:
  case Intrinsic::spv_subgroup_local_invocation_id:
    return BuiltinCallKind::LaneIndex;
  default:
    return std::nullopt;
  }
}

// `classifyWaveCall` (which raised wave intrinsic canonicalizes to which
// `feme.cpu.wave.*` call) now lives in WaveCalls.h/.cpp -- shared with
// `feme::cpu::LinearizePass`, which needs the same recognition *before*
// widening (roadmap H124h; see `getReduceIdentity`'s own comment there).

bool isGroupIdCall(Intrinsic::ID ID) {
  return ID == Intrinsic::dx_group_id || ID == Intrinsic::spv_group_id;
}

/// `NumWorkgroups` (`llvm.spv.num.workgroups`, the dispatch's own grid
/// size -- `vkCmdDrawMeshTasksEXT`'s `groupCountX/Y/Z`, or `vkCmdDispatch`'s
/// own dimensions) -- roadmap H6o, found by the same full CTS re-run that
/// found H6n's `SubgroupId`/`NumSubgroups` gap. Uniform for this widened
/// function, exactly like `WorkgroupId`/`isGroupIdCall` above (the *same*
/// value for every group in the dispatch) -- but, unlike `NumSubgroups`
/// (H6n), it is a genuine *runtime* dispatch-time value, not a compile-time
/// constant derivable from `hlsl.numthreads`: a mesh dispatch's own group
/// count is supplied by the caller's `vkCmdDrawMeshTasksEXT` arguments (see
/// the CTS case name this gap was found in, `many_mesh_work_groups_x`,
/// which varies it directly), not fixed by the shader's own execution mode.
/// So, like `GroupIDX/Y/Z`, it must be threaded through the wave-body
/// interface as a genuine parameter (`Env.GroupCountX/Y/Z`, sourced from
/// `FemeDispatchArgs::GroupCount` by `feme::cpu::EntryWrapperPass`) rather
/// than folded away, and is handled inline exactly like `isGroupIdCall`/
/// `replaceGroupIdCall`, not deferred to a `BuiltinCallKind`/`WaveCallKind`
/// for the same reason `SubgroupId` was not.
bool isNumWorkgroupsCall(Intrinsic::ID ID) {
  return ID == Intrinsic::spv_num_workgroups;
}

/// `SubgroupId` (`llvm.spv.subgroup.id`, "which subgroup [wave] this
/// invocation belongs to within its workgroup") -- roadmap H6n. Uniform,
/// exactly like `WorkgroupId`/`isGroupIdCall` above, not per-lane-varying:
/// `feme/docs/FeMeCPUDesign.md`'s "wave loop" (`group = ceil(GroupSize / W)
/// waves`) already models a workgroup as a sequence of `W`-wide waves, one
/// `feme::cpu::SIMDizePass`-widened function call per wave, so "which
/// subgroup" *is* "which wave-loop iteration" -- exactly the `WaveIndex`
/// wave-body parameter every widened function already receives (see
/// `Env.WaveIndex`, threaded for `WorkgroupId`'s own sibling substitution
/// just above). Neither a `BuiltinCallKind` (reserved for a genuinely
/// per-lane-varying builtin `feme::cpu::WaveLoweringPass` still has to
/// decompose out of the group/wave-index parameters, see
/// `feme::cpu::BuiltinCallKind`'s own header comment) nor a `WaveCallKind`
/// (reserved for an actual wave-wide reduction/query over the mask of
/// currently-active lanes) fits this shape: it is a simple, direct,
/// uniform substitution, so it is handled inline exactly like
/// `isGroupIdCall`/`replaceGroupIdCall`, not deferred to either of those.
bool isSubgroupIdCall(Intrinsic::ID ID) {
  return ID == Intrinsic::spv_subgroup_id;
}

/// `NumSubgroups` (`llvm.spv.num.subgroups`, "how many subgroups [waves]
/// this workgroup dispatches as") -- roadmap H6n, the sibling gap
/// `isSubgroupIdCall` closes. Also uniform, but unlike `SubgroupId` it is
/// not merely a wave-body parameter already being threaded through: it is
/// a compile-time constant derivable the same way `feme/docs/
/// FeMeVulkanDesign.md`'s "Builtin and execution-shape mapping" table
/// already documents `WorkgroupSize` as one (`hlsl.numthreads`'s
/// `NumThreadsX/Y/Z`, known statically), matching `feme/docs/
/// FeMeCPUDesign.md`'s own `group = ceil(GroupSize / W) waves` formula --
/// so this call folds directly to a `ConstantInt`, computed once here from
/// this function's own `NumThreads`/`WaveSize` members, rather than
/// threading any new runtime value through the wave-body interface at
/// all.
bool isNumSubgroupsCall(Intrinsic::ID ID) {
  return ID == Intrinsic::spv_num_subgroups;
}

/// (roadmap H124a) Whether \p Kind is one of the nine `WaveActive*`
/// arithmetic-reduce kinds whose operand may itself be a vector (matching
/// `GroupNonUniformReducePattern`'s own vector-operand support in
/// `SPIRVToLLVMPatterns.cpp`: every `llvm.spv.wave.reduce.*`/`llvm.spv.
/// wave.product` intrinsic is `llvm_any_ty`-overloaded, so a `bvec2`-
/// `bvec4`-shaped `WaveActiveSum`/`Max`/`BitAnd`/... reaches this pass as
/// a genuine vector-operand call, exactly like `AllEqual`/`ReadLane`
/// above). Every one of these kinds is always uniform
/// (`isDivergentWaveCallResult` returns false for all nine), unlike
/// `ReadLane`'s own call-specific divergence, so `widenWaveCall`'s own
/// vector-decomposition branch for this case needs no
/// `UI.isDivergentAtDef` check at all: it always reassembles a uniform
/// `<N x T>` result.
bool isVectorOperandReduceKind(WaveCallKind Kind) {
  switch (Kind) {
  case WaveCallKind::ActiveSum:
  case WaveCallKind::ActiveProduct:
  case WaveCallKind::ActiveMax:
  case WaveCallKind::ActiveUMax:
  case WaveCallKind::ActiveMin:
  case WaveCallKind::ActiveUMin:
  case WaveCallKind::ActiveBitAnd:
  case WaveCallKind::ActiveBitOr:
  case WaveCallKind::ActiveBitXor:
    return true;
  default:
    return false;
  }
}

/// (roadmap H127) The `PrefixSum`/`PrefixProduct` counterpart of
/// `isVectorOperandReduceKind` above: `GroupNonUniformScanPattern`
/// (SPIRVToLLVMPatterns.cpp, H126) hands a vector operand straight to its
/// matching `llvm.spv.wave.prefix.sum`/`.product` intrinsic unscalarized
/// (both are `llvm_any_ty`-overloaded, exactly like the reduce
/// intrinsics), so a `int4`/`uint4`/`float4`-shaped `WavePrefixSum`/
/// `WavePrefixProduct` reaches this pass as a genuine vector-operand
/// call. Unlike `isVectorOperandReduceKind`'s nine kinds, a prefix scan's
/// *result* is never uniform (`isDivergentWaveCallResult` already
/// returns true for both): each lane's own prefix over the lanes before
/// it necessarily differs from every other lane's, exactly like
/// `PrefixBitCount`'s existing always-divergent `<W x i32>` result, just
/// overloaded on the operand's element type and reassembled component-
/// wise instead of a single scalar-typed result. So `widenWaveCall`'s own
/// vector-decomposition branch for this case decomposes the operand
/// per-component (like the reduce kinds), but -- like `ReadLane`'s own
/// divergent case -- keeps each component's own wide `<W x T>` result
/// decomposed in `WidenedVectorComponents` rather than reassembling a
/// single narrowed `<N x T>` value, since there is no single uniform
/// per-lane value to narrow down to.
bool isVectorOperandPrefixScanKind(WaveCallKind Kind) {
  return Kind == WaveCallKind::PrefixSum ||
        Kind == WaveCallKind::PrefixProduct;
}

/// Whether \p ID is trivially widenable to a vector-typed overload with the
/// same, single overloaded type shared by its return and every argument:
/// `llvm::isTriviallyVectorizable`'s target-independent intrinsics, plus the
/// handful of homogeneous, `LLVMMatchType`-shaped unary DXIL/SPIR-V math
/// intrinsics `feme::dxil::OpRaisingPass`'s `DirectOps` table raises that
/// utility does not itself know about (see `widenElementwise`).
bool isElementwiseVectorizableIntrinsic(Intrinsic::ID ID) {
  switch (ID) {
  case Intrinsic::dx_frac:
  case Intrinsic::spv_frac:
  case Intrinsic::dx_rsqrt:
  case Intrinsic::spv_rsqrt:
  case Intrinsic::dx_saturate:
  case Intrinsic::spv_saturate:
    return true;
  default:
    return isTriviallyVectorizable(ID);
  }
}

/// Describes how to widen a divergent call to a vectorizable intrinsic
/// (`isElementwiseVectorizableIntrinsic`) whose operand types are *not* all
/// identical to its own result type -- i.e. one that fails the simple
/// `Homogeneous` check `FunctionWidener::widenElementwise` otherwise uses,
/// but that is still widenable because at most one operand's type is
/// genuinely, independently overloaded from the rest. There are two
/// distinct ways an intrinsic's shape can end up "almost Homogeneous" like
/// this:
///  - `llvm.is.fpclass.fN(float, i32 immarg)`: its own overloaded type is
///    driven by argument 0 (the float), not the `i1`-typed result (whose
///    vector width merely follows argument 0's via `Intrinsics.td`'s
///    `LLVMScalarOrSameVectorWidth<0, i1>`) -- so `PrimaryOperandIndex` is
///    `0`, not `std::nullopt`. Its second (test-mask) argument is not
///    overloaded at all; it is a compile-time-constant `ImmArg`, detected
///    generically via `CallBase::paramHasAttr` rather than being named
///    here, and is passed through completely unwidened.
///  - `llvm.ldexp.fN(float, i32)`: its overloaded types are the float
///    result/argument-0 pair (`PrimaryOperandIndex = std::nullopt`, i.e.
///    the result type itself) *and* the independently-overloaded `i32`
///    exponent at argument 1 (`IndependentOperandIndex = 1`), which is a
///    genuine per-lane operand (not an `ImmArg`) that still needs widening,
///    just to its own `<W x i32>` rather than the result's `<W x float>`.
struct DivergentCallOverloadShape {
  /// The operand whose type is the intrinsic's "primary" overloaded type
  /// (shared with every other non-immarg, non-independent operand), or
  /// `std::nullopt` if that overloaded type is simply the call's own
  /// result type.
  std::optional<unsigned> PrimaryOperandIndex;
  /// A second operand, distinct from the primary overloaded type, that is
  /// still genuinely per-lane (not an `ImmArg`) and needs widening to its
  /// own independent `<W x T>` overload. `std::nullopt` if there is none.
  std::optional<unsigned> IndependentOperandIndex;
};

/// Returns \p ID's `DivergentCallOverloadShape` if it is one of the small,
/// explicitly-enumerated set of "almost-Homogeneous" intrinsics this
/// function widens despite failing the plain same-type-everywhere
/// `Homogeneous` check -- as opposed to a fully `Homogeneous` intrinsic
/// (widened by the caller's own generic path) or one not covered at all.
std::optional<DivergentCallOverloadShape>
getDivergentCallOverloadShape(Intrinsic::ID ID) {
  switch (ID) {
  case Intrinsic::is_fpclass:
    return DivergentCallOverloadShape{/*PrimaryOperandIndex=*/0u,
                                       /*IndependentOperandIndex=*/std::nullopt};
  case Intrinsic::ldexp:
    return DivergentCallOverloadShape{/*PrimaryOperandIndex=*/std::nullopt,
                                       /*IndependentOperandIndex=*/1u};
  // (Roadmap L266) `llvm.ctlz.iN(iN, i1 immarg)`/`llvm.cttz.iN(iN, i1
  // immarg)`: the overloaded type is shared by the result and argument 0
  // (`PrimaryOperandIndex = std::nullopt`, i.e. the result type itself,
  // exactly like a plain `Homogeneous` unary intrinsic), so the *only*
  // reason these fail the plain `Homogeneous` check at all is their
  // second `is_zero_poison` argument -- a compile-time-constant `ImmArg`
  // (per `Intrinsics.td`), not a genuinely-overloaded or per-lane operand,
  // detected generically the same way `is_fpclass`'s test-mask argument
  // is and passed through completely unwidened.
  case Intrinsic::ctlz:
  case Intrinsic::cttz:
  // `llvm.abs.iN(iN, i1 immarg)` (`dEQP-VK.spirv_assembly.instruction.
  // compute.signed_op.glsl_uint_sabs`, GLSL's `sAbs`/`OpSAbs` via
  // `ArithmeticSign.cpp`): identically shaped to `ctlz`/`cttz` above --
  // the overloaded type is shared by the result and argument 0, and its
  // second `is_int_min_poison` argument is the same kind of
  // compile-time-constant `ImmArg` (per `Intrinsics.td`'s
  // `LLVMMatchType<0>`/`i1`), not a per-lane operand.
  case Intrinsic::abs:
    return DivergentCallOverloadShape{/*PrimaryOperandIndex=*/std::nullopt,
                                       /*IndependentOperandIndex=*/std::nullopt};
  default:
    return std::nullopt;
  }
}

/// (Roadmap L266) Whether \p ID is one of the four `{iN, i1}
/// @llvm.{u,s}{add,sub,mul}.with.overflow.iN(iN, iN)` arithmetic-with-
/// overflow-flag intrinsics. Of these, only `uadd_with_overflow`/
/// `usub_with_overflow` are actually reachable from a real
/// `dEQP-VK.glsl.builtin.function.integer` shader: GLSL's `uaddCarry`/
/// `usubBorrow` lower to SPIR-V `OpIAddCarry`/`OpISubBorrow`, which
/// `mlir/lib/Conversion/SPIRVToLLVM/SPIRVToLLVM.cpp`'s
/// `ArithmeticWithOverflowPattern` converts straight to these two
/// intrinsics. `umulExtended`/`imulExtended` (`OpUMulExtended`/
/// `OpSMulExtended`) do **not** go through `umul_with_overflow`/
/// `smul_with_overflow` at all -- that same file's `MulExtendedPattern`
/// instead computes their `{low, high}` result with a plain
/// zext-then-multiply-then-truncate/shift sequence (LLVM has no intrinsic
/// that reports a full-width high product, only a 1-bit overflow flag),
/// so those two builtins never need this widening path in the first place:
/// their ordinary `BinaryOperator`/`CastInst` steps and `insertvalue`-built
/// result are already covered by `widenElementwise`/`widenVectorElementwise`
/// and the pre-existing `InsertValueInst` aggregate-producer case. The
/// `umul_with_overflow`/`smul_with_overflow` cases below are kept anyway
/// (harmless, and future-proof against some other lowering path emitting
/// them) but are not expected to be hit today. Unlike every other
/// intrinsic `isElementwiseVectorizableIntrinsic` covers, these four
/// return a genuinely aggregate (`{iN, i1}` struct, or `{<Nx iN>, <Nx i1>}`
/// for a vector-typed `uaddCarry`/`usubBorrow` overload) rather than a
/// scalar or vector one, so they need their own `WidenedAggregateComponents`-
/// based widening path (`widenOverflowArithIntrinsic`) rather than either of
/// `widenElementwise`'s two flat-`<W x T>`-result paths -- see
/// `checkAggregateValueSupported`'s new `CallInst` producer case and the
/// main dispatch cascade's new early routing for these four IDs.
bool isOverflowArithIntrinsic(Intrinsic::ID ID) {
  switch (ID) {
  case Intrinsic::uadd_with_overflow:
  case Intrinsic::usub_with_overflow:
  case Intrinsic::umul_with_overflow:
  case Intrinsic::smul_with_overflow:
    return true;
  default:
    return false;
  }
}

/// (Roadmap L450) Whether \p ID is `llvm.frexp`, the single remaining
/// aggregate-result intrinsic reachable from a real shader besides the
/// four `isOverflowArithIntrinsic` ones above. GLSL's `frexp(x, exp)`
/// out-parameter builtin lowers to SPIR-V `OpExtInst GLSL.std.450
/// FrexpStruct`, which `mlir/lib/Conversion/SPIRVToLLVM/SPIRVToLLVM.cpp`'s
/// `DirectConversionPattern<spirv::GLFrexpStructOp, LLVM::FractionExpOp>`
/// converts straight to a single `{T, iN} @llvm.frexp.*(T)` call (confirmed
/// by reducing a real `dEQP-VK.spirv_assembly.instruction.graphics.
/// float32.comparison_*.frexpstruct_*` failure down to its exact IR shape:
/// `call { float, i32 } @llvm.frexp.f32.i32(float %x)`). Unlike the
/// overflow-flag intrinsics, `llvm.frexp` takes only one operand and its
/// two result fields are independently-overloaded types (the fractional
/// part matches the operand's own float type; the exponent is always a
/// plain integer type, `i32` in every case reachable from GLSL/HLSL, but
/// not required to equal the operand's bit width the way `{iN, i1}`'s
/// first field always does) -- so it needs its own widening path
/// (`widenFrexpIntrinsic`) rather than reusing `widenOverflowArithIntrinsic`
/// unchanged, even though both share the same `WidenedAggregateComponents`
/// flattening convention.
bool isFrexpIntrinsic(Intrinsic::ID ID) { return ID == Intrinsic::frexp; }

/// (Roadmap L266) Whether every non-`ImmArg` argument of \p CI has type
/// \p Ty -- the "homogeneous" shape check both `widenElementwise`'s scalar
/// path and the vector-typed `CallInst` dispatch gates below use to decide
/// whether a call is a plain elementwise-widenable intrinsic, generalized
/// to skip an intrinsic's own `ImmArg` parameters (e.g. `llvm.ctlz`/
/// `cttz`'s `i1 is_zero_poison` flag) rather than requiring *every*
/// argument, including immediate-constant ones that are never widened in
/// the first place, to equal the overloaded operand/result type. Without
/// this, a vector-typed `llvm.ctlz`/`cttz` call (the shape GLSL's
/// `findMSB`/`findLSB` over an `ivec2`/`ivec3`/`ivec4` operand takes) never
/// matches either gate's plain `all_of` check and falls through to
/// `widenElementwise`'s scalar-only `getDivergentCallOverloadShape` path
/// instead, which builds an illegal `<W x <N x T>>` nested-vector overload.
bool callNonImmArgsHaveType(const CallInst *CI, Type *Ty) {
  for (unsigned Idx = 0, E = CI->arg_size(); Idx != E; ++Idx) {
    if (CI->paramHasAttr(Idx, Attribute::ImmArg))
      continue;
    if (CI->getArgOperand(Idx)->getType() != Ty)
      return false;
  }
  return true;
}

/// Roadmap H6g-b-a-i-a-i-b: whether \p ID is one of the `llvm.vector.reduce.*`
/// intrinsics `FunctionWidener::widenVectorReduce` can widen -- a real,
/// concrete GLSL/SPIR-V shape a component-wise vector comparison feeds,
/// e.g. glslang's `all(lessThanEqual(a, b))` lowering to
/// `llvm.vector.reduce.and.v4i1(fcmp ole <4 x float> %a, %b)`, confirmed by
/// a one-off diagnostic dump of the exact rejected producer/consumer pair
/// against a real failing `dEQP-VK.mesh_shader.ext.in_out.32_bits_only`
/// case. Each of these folds its vector operand's `N` components together
/// two at a time with the same scalar binary op/intrinsic, so a divergent,
/// per-lane-decomposed `<N x T>` operand widens into a single lane-wise
/// `<W x T>` result exactly the way any other divergent scalar-typed value
/// does -- no different from ordinary elementwise arithmetic, just applied
/// across components instead of across two whole operands. The
/// floating-point reductions (`fadd`/`fmul`/`fmax`/`fmin`, the latter two
/// also available as NaN-propagating `fmaximum`/`fminimum`) are excluded:
/// none of `fadd`/`fmul`'s extra scalar `start` operand is exercised by
/// any shape reaching this pass yet, and generalizing to it is left to a
/// future row if a real case needs it.
bool isSupportedVectorReduceIntrinsic(Intrinsic::ID ID) {
  switch (ID) {
  case Intrinsic::vector_reduce_and:
  case Intrinsic::vector_reduce_or:
  case Intrinsic::vector_reduce_xor:
  case Intrinsic::vector_reduce_add:
  case Intrinsic::vector_reduce_mul:
  case Intrinsic::vector_reduce_smax:
  case Intrinsic::vector_reduce_smin:
  case Intrinsic::vector_reduce_umax:
  case Intrinsic::vector_reduce_umin:
    return true;
  default:
    return false;
  }
}

/// Returns true if \p I is a `bitcast` reinterpreting a whole vector as one
/// equally-wide scalar integer (`bitcast <4 x i32> %m to i128`) -- the shape
/// GLSL's `subgroupBallotBitCount`/`gl_SubgroupEqMask`-family builtins take
/// once the `uvec4` ballot mask is folded back into a single wide integer to
/// be popcounted or shifted (roadmap L89g). Also covers a vector-of-*float*-
/// to-scalar-integer bitcast (`bitcast <2 x half> %v to i32`, roadmap
/// L184) -- the shape a packed-`f16x2` value takes on its way back into a
/// scalar SPIR-V-ABI slot; `widenVectorToScalarBitCast`'s own zext/shift/or
/// recomposition handles either source element kind identically once each
/// component is reinterpreted as an equally-wide integer first.
///
/// This is the one `CastInst` shape whose result is *not* a vector, so it
/// cannot go through `widenVectorElementwise`'s component-for-component
/// rule; `widenVectorToScalarBitCast` gives it its own lowering instead.
bool isVectorToScalarIntBitCast(const Instruction &I) {
  const auto *BC = dyn_cast<BitCastInst>(&I);
  if (!BC)
    return false;
  auto *SrcTy = dyn_cast<FixedVectorType>(BC->getSrcTy());
  if (!SrcTy)
    return false;
  return BC->getDestTy()->isIntegerTy();
}

/// Returns true if \p I is a `bitcast` reinterpreting one scalar integer as
/// an equally-wide vector (`bitcast i128 %m to <4 x i32>`) -- the exact
/// inverse of `isVectorToScalarIntBitCast`, and the shape a subgroup mask
/// builtin takes when its computed 128-bit value is repackaged into the
/// `uvec4` the SPIR-V ballot ABI spells it as (roadmap L89g). Also covers
/// a scalar-integer-to-vector-of-*float* bitcast (`bitcast i32 %m to
/// <2 x half>`, roadmap L184) -- the shape a packed-`f16x2` value arrives
/// in once SPIR-V-to-LLVM conversion widens a scalar-typed intermediate
/// (e.g. a `VectorInsertDynamic` chain's own final bitcast back to its
/// real vector type) back to its true element type; `widenScalarToVector
/// BitCast`'s own truncate-then-bitcast recomposition handles either
/// destination element kind identically once the bit-width split is done.
///
/// This is the one vector-*producing* `CastInst` whose operand is not a
/// vector, so `widenVectorElementwise`'s component-for-component rule
/// cannot line its operands up; `widenScalarToVectorBitCast` gives it its
/// own lowering instead.
bool isScalarToVectorIntBitCast(const Instruction &I) {
  const auto *BC = dyn_cast<BitCastInst>(&I);
  if (!BC)
    return false;
  auto *DestTy = dyn_cast<FixedVectorType>(BC->getDestTy());
  if (!DestTy)
    return false;
  return BC->getSrcTy()->isIntegerTy();
}

/// Returns true if \p I is a `bitcast` reinterpreting a narrower-element
/// vector as a wider-element one with proportionally fewer elements
/// (`bitcast <4 x i1> %v to <2 x i2>`) -- the shape a GLSL/SPIR-V-origin
/// boolean-vector reduction idiom takes (e.g. `any(notEqual(a.xy,
/// b.xy))`, reduced from a real `dEQP-VK.draw.renderpass.output_location.
/// array` failure, roadmap L134h): the source's `fcmp`/`icmp` result is
/// packed pairwise into a smaller vector of wider integers before the one
/// component actually needed is pulled back out with `extractelement`.
/// Also covers a narrower-*float*-element source (`bitcast <4 x half> %v
/// to <2 x i32>`, roadmap L201(c)): the shape an `OpCompositeInsert`/
/// `OpVectorInsertDynamic` on a 4-lane f16 vector takes on its way into a
/// pair of 32-bit SPIR-V-ABI slots, reduced from a real
/// `dEQP-VK.spirv_assembly.instruction.graphics.float16.{opcompositeinsert,
/// opvectorinsertdynamic}.v4f16_{frag,vert}` failure -- the destination
/// element type must still be an integer (there is no known real-world
/// shape needing a float destination yet), but the source's own element
/// type may be either an integer or a float of the same total width as
/// today's shorter-integer-source case, since `widenVectorNarrowingBitCast`
/// only needs each source component's bit pattern, not its type.
///
/// Like `isVectorToScalarIntBitCast`, this is a `CastInst` shape whose
/// operand has a different element count than its result, so
/// `widenVectorElementwise`'s component-for-component rule cannot express
/// it (there is no 1:1 pairing between the `N` source components and `M`
/// destination ones); `widenVectorNarrowingBitCast` gives it its own
/// lowering instead, generalizing `widenVectorToScalarBitCast`'s
/// zext/shift/or recomposition to a *vector* (rather than a fully scalar)
/// destination.
bool isVectorNarrowingBitCast(const Instruction &I) {
  const auto *BC = dyn_cast<BitCastInst>(&I);
  if (!BC)
    return false;
  auto *SrcTy = dyn_cast<FixedVectorType>(BC->getSrcTy());
  auto *DestTy = dyn_cast<FixedVectorType>(BC->getDestTy());
  if (!SrcTy || !DestTy ||
      !(SrcTy->getElementType()->isIntegerTy() ||
        SrcTy->getElementType()->isFloatingPointTy()) ||
      !DestTy->getElementType()->isIntegerTy())
    return false;
  unsigned SrcElts = SrcTy->getNumElements();
  unsigned DestElts = DestTy->getNumElements();
  // Only the "pack more, narrower elements into fewer, wider ones" shape
  // is handled -- the destination must have strictly fewer, evenly
  // divisible, elements than the source (a genuine 1-to-1 or
  // widening/unpacking bitcast, e.g. `<2 x i2>` to `<4 x i1>`, has no
  // known real-world shape to justify the extra complexity yet).
  return DestElts > 0 && DestElts < SrcElts && SrcElts % DestElts == 0;
}

/// Whether \p Ty is a pointer into groupshared (`addrspace(3)`) memory --
/// the address space `feme::cpu::GroupSharedAddressSpace` names (see
/// GroupShared.h). A divergent access through one of these needs its own
/// widening rule (see `FunctionWidener::widenGroupSharedGEP`/`Load`/
/// `Store`/`AtomicRMW` below) rather than the generic elementwise/
/// scalarization rules: those build a broadcast `insertelement`/
/// `shufflevector` for any uniform *instruction* operand (a `Constant`
/// like a direct global reference folds away instead, `ConstantFolder`
/// having already done the equivalent job) that
/// `feme::cpu::rewriteGroupSharedGlobals` cannot see through when
/// canonicalizing the address space away afterwards -- the "divergent
/// index"/"access through a getelementptr" shapes roadmap milestone 9
/// narrowed (feme/docs/Roadmap.md's §1.6, closed by roadmap step R23).
bool isGroupSharedPointerType(Type *Ty) {
  auto *PtrTy = dyn_cast<PointerType>(Ty);
  return PtrTy && PtrTy->getAddressSpace() == GroupSharedAddressSpace;
}

/// Whether every leaf reachable by recursing through \p Ty's own
/// `StructType`/`ArrayType` nesting is either a genuine scalar or a fixed
/// vector -- the shape `FunctionWidener`'s aggregate decomposition
/// (`WidenedAggregateComponents`, "Vectors become components, not nested
/// vectors" in "Phase 4: Widening", extended to aggregates by roadmap
/// milestone L21, and to vector-typed leaves by roadmap milestone L27)
/// supports. A `FixedVectorType` leaf (e.g. a struct field that is itself
/// a `<N x T>`, the shape a hull shader's patch-constant function returns
/// when one of its `HSPatchConstants` fields is itself an array/vector,
/// confirmed by reducing a real `HullSystemValues.test` failure down to
/// its exact IR shape) flattens to `N` scalar leaf slots -- one
/// `<W x T>` per vector component, exactly like a top-level divergent
/// vector's own decomposition (`getVectorComponents`) -- rather than a
/// single flat slot, since an `insertvalue`/`extractvalue` index path can
/// never descend into a vector itself (that needs `insertelement`/
/// `extractelement` instead); see `getAggregateComponents`/
/// `widenInsertValue`/`widenExtractValue`, which special-case a
/// vector-typed leaf the same way they already special-case a nested
/// sub-aggregate one. A scalable vector leaf remains unsupported (rejected
/// by `isa<FixedVectorType>` below): no real case has needed one, and this
/// pass's own `<W x T>` widening scheme is fixed-width throughout.
bool isSupportedAggregateLeafType(Type *Ty) {
  if (auto *StructTy = dyn_cast<StructType>(Ty))
    return llvm::all_of(StructTy->elements(), isSupportedAggregateLeafType);
  if (auto *ArrayTy = dyn_cast<ArrayType>(Ty))
    return isSupportedAggregateLeafType(ArrayTy->getElementType());
  return !Ty->isVectorTy() || isa<FixedVectorType>(Ty);
}

/// The total number of scalar leaves \p Ty flattens to -- i.e. the number
/// of `<W x leafT>` slots `WidenedAggregateComponents` stores for a
/// divergent value of this (a supported leaf shape throughout, per
/// `isSupportedAggregateLeafType`) type.
unsigned countAggregateLeafScalars(Type *Ty) {
  if (auto *StructTy = dyn_cast<StructType>(Ty)) {
    unsigned Count = 0;
    for (Type *ElemTy : StructTy->elements())
      Count += countAggregateLeafScalars(ElemTy);
    return Count;
  }
  if (auto *ArrayTy = dyn_cast<ArrayType>(Ty))
    return ArrayTy->getNumElements() *
           countAggregateLeafScalars(ArrayTy->getElementType());
  // Roadmap L27: a `FixedVectorType` leaf flattens to one slot per vector
  // element, not one slot for the whole vector (see
  // `isSupportedAggregateLeafType`'s own comment).
  if (auto *VecTy = dyn_cast<FixedVectorType>(Ty))
    return VecTy->getNumElements();
  return 1;
}

/// Recursively appends every leaf index path reachable from \p Ty (in
/// flattening order) to \p Paths, extending \p Prefix as it descends --
/// used by `FunctionWidener::getAggregateComponents` to build one real
/// `extractvalue` per leaf for a *uniform* aggregate value that has no
/// `WidenedAggregateComponents` entry of its own yet.
void collectAggregateLeafIndexPaths(
    Type *Ty, SmallVectorImpl<unsigned> &Prefix,
    SmallVectorImpl<SmallVector<unsigned, 4>> &Paths) {
  if (auto *StructTy = dyn_cast<StructType>(Ty)) {
    for (unsigned I = 0, E = StructTy->getNumElements(); I != E; ++I) {
      Prefix.push_back(I);
      collectAggregateLeafIndexPaths(StructTy->getElementType(I), Prefix,
                                     Paths);
      Prefix.pop_back();
    }
    return;
  }
  if (auto *ArrayTy = dyn_cast<ArrayType>(Ty)) {
    for (unsigned I = 0, E = ArrayTy->getNumElements(); I != E; ++I) {
      Prefix.push_back(I);
      collectAggregateLeafIndexPaths(ArrayTy->getElementType(), Prefix, Paths);
      Prefix.pop_back();
    }
    return;
  }
  Paths.emplace_back(Prefix.begin(), Prefix.end());
}

/// Returns the `[Offset, Offset + Count)` flat-slot range (into a
/// `WidenedAggregateComponents` entry for a value of type \p Ty) that an
/// `insertvalue`/`extractvalue` index path \p Indices selects -- mirroring
/// those instructions' own index semantics (each index selects one struct
/// field or array element in turn; an index path never descends into a
/// `FixedVectorType`, since reaching inside one needs `extractelement`/
/// `insertelement` instead). \p Count is `1` when \p Indices names a
/// genuine scalar leaf, greater than `1` when it names a nested
/// sub-aggregate instead (e.g. one whole array field of a larger struct),
/// and also greater than `1` (roadmap L27) when it names a whole
/// `FixedVectorType` leaf instead (its own `N` flattened component slots,
/// per `countAggregateLeafScalars`).
std::pair<unsigned, unsigned> getAggregateLeafRange(Type *Ty,
                                                    ArrayRef<unsigned> Indices) {
  unsigned Offset = 0;
  Type *Cur = Ty;
  for (unsigned Idx : Indices) {
    if (auto *StructTy = dyn_cast<StructType>(Cur)) {
      for (unsigned I = 0; I != Idx; ++I)
        Offset += countAggregateLeafScalars(StructTy->getElementType(I));
      Cur = StructTy->getElementType(Idx);
    } else {
      auto *ArrayTy = cast<ArrayType>(Cur);
      Offset += Idx * countAggregateLeafScalars(ArrayTy->getElementType());
      Cur = ArrayTy->getElementType();
    }
  }
  return {Offset, countAggregateLeafScalars(Cur)};
}

/// Recursively appends every scalar leaf type reachable from \p Ty (in
/// flattening order) to \p Leaves -- used by
/// `FunctionWidener::getAggregateComponents` to build one `<W x leafT>`
/// poison placeholder per leaf for an `undef`/`poison` aggregate value.
void flattenAggregateLeafScalarTypes(Type *Ty,
                                     SmallVectorImpl<Type *> &Leaves) {
  if (auto *StructTy = dyn_cast<StructType>(Ty)) {
    for (Type *ElemTy : StructTy->elements())
      flattenAggregateLeafScalarTypes(ElemTy, Leaves);
    return;
  }
  if (auto *ArrayTy = dyn_cast<ArrayType>(Ty)) {
    for (unsigned I = 0, E = ArrayTy->getNumElements(); I != E; ++I)
      flattenAggregateLeafScalarTypes(ArrayTy->getElementType(), Leaves);
    return;
  }
  // Roadmap L27: a `FixedVectorType` leaf pushes one entry per vector
  // element (its own scalar element type), matching
  // `countAggregateLeafScalars`'s own per-element flat-slot count, rather
  // than a single entry for the whole vector.
  if (auto *VecTy = dyn_cast<FixedVectorType>(Ty)) {
    for (unsigned I = 0, E = VecTy->getNumElements(); I != E; ++I)
      Leaves.push_back(VecTy->getElementType());
    return;
  }
  Leaves.push_back(Ty);
}

/// Walks back through zero or more `getelementptr`s off \p Ptr to find the
/// `alloca` it ultimately addresses, or `nullptr` if it does not bottom out
/// at one (e.g. a function argument, a groupshared global, or a
/// `feme.cpu.resource.*` heap pointer) -- used by
/// `FunctionWidener::collectMaskedAllocas` to recognize a masked
/// load/store's pointer operand as ultimately addressing a plain local
/// variable (roadmap L84).
AllocaInst *getUnderlyingAlloca(Value *Ptr) {
  while (auto *GEP = dyn_cast<GetElementPtrInst>(Ptr))
    Ptr = GEP->getPointerOperand();
  return dyn_cast<AllocaInst>(Ptr);
}

/// Widens a single acyclic, uniform-control-flow function to \p WaveSize
/// lanes. See the file comment above for the algorithm.
class FunctionWidener {
  /// The function being widened, up until `buildWidenedFunction` splices its
  /// body into `NewF` and erases it; null from that point on, so that a use
  /// of the old, freed function after widening has started asserts instead
  /// of silently reading freed memory.
  Function *OldF;
  /// The module's context, cached because it outlives `OldF` and so stays
  /// usable for the diagnostics `widen*` helpers emit after
  /// `buildWidenedFunction` has erased it.
  LLVMContext &Ctx;
  unsigned WaveSize;
  UniformityInfo &UI;
  Function *NewF = nullptr;
  WaveBodyEnv Env;
  std::array<uint32_t, 3> NumThreads;
  /// (roadmap L69(a)) See `functionUsesQuadTiledComputeDerivatives`'s
  /// comment; threaded into every per-invocation identity builtin this
  /// function widens.
  bool QuadTiledCompute;

  /// Divergent value (in the *old* function) -> its `<W x T>` replacement
  /// (in the new one).
  DenseMap<Value *, Value *> Widened;
  /// Uniform value -> the broadcast `<W x T>` `getWidened` has already built
  /// for it, memoized so a value used divergently more than once doesn't
  /// grow a broadcast per use.
  DenseMap<Value *, Value *> Broadcasts;
  /// A divergent, vector-typed `insertelement` chain (in the *old* function)
  /// -> its decomposed widened form: one `<W x elemT>` per vector lane (see
  /// `widenInsertElement`, and "Vectors become components, not nested
  /// vectors" in "Phase 4: Widening").
  DenseMap<Value *, SmallVector<Value *, 4>> WidenedVectorComponents;
  /// The aggregate analogue of `WidenedVectorComponents` (roadmap milestone
  /// L21): a divergent (`isSupportedAggregateLeafType`-leaved)
  /// struct-or-array value (in the *old* function) -> its decomposed
  /// widened form, one `<W x leafT>` per *flattened* scalar leaf, in
  /// flattening order (`countAggregateLeafScalars`/`getAggregateLeafRange`)
  /// -- see `widenInsertValue`/`widenExtractValue`.
  DenseMap<Value *, SmallVector<Value *, 8>> WidenedAggregateComponents;

  SmallVector<Instruction *, 16> ToErase;
  /// `feme.coopmat.var` markers, dropped once widening is done.
  SmallVector<CallInst *, 4> CoopMatVars;
  /// Uniform values this pass created to replace a uniform instruction
  /// (which `UI` never saw).
  DenseSet<Value *> UniformReplacements;
  Function *BoundIndexResolver = nullptr;
  void widenRuntimeBoundIndexCall(CallInst &Call, IRBuilder<> &Builder);
  Function *DescriptorValidator = nullptr;
  bool validatesDescriptors() const {
    auto *F = NewF ? NewF : OldF;
    auto *Flag = mdconst::dyn_extract_or_null<ConstantInt>(
        F->getParent()->getModuleFlag("feme.cpu.cooperative_execution"));
    return Flag && Flag->isOne() &&
           feme::getShaderStage(*F) == feme::ShaderStage::Compute;
  }
  Value *validateDescriptor(Value *Index, Value *Count, unsigned Class,
                            Value *Mask, IRBuilder<> &Builder);

  /// (Roadmap L84) Every plain (non-groupshared) local variable's `alloca`
  /// reached, directly or through a `getelementptr` chain, by at least one
  /// `feme.cpu.masked.load.*`/`.store.*` call's pointer operand --
  /// precomputed once, up front, by `collectMaskedAllocas`, since the
  /// ordinary per-instruction uniformity classification has no way to see
  /// that such an alloca's own *address* is uniform while the *value*
  /// stored through it differs by lane (see `widenMaskedAlloca`'s comment
  /// for the full explanation). `widenInstruction` special-cases any
  /// `AllocaInst`/`GetElementPtrInst` found in this set ahead of the
  /// ordinary `UI.isDivergentAtDef` gate, exactly like the existing
  /// groupshared/atomicrmw special cases.
  DenseSet<AllocaInst *> MaskedAllocas;

  /// (Roadmap L452(a)) Every value whose own, local, SSA-only
  /// `UI.isDivergentAtDef` verdict is "uniform" but that is nonetheless
  /// forced divergent by a memory round trip through a `MaskedAllocas`
  /// base -- i.e. a load `collectMaskedAllocas`'s own `MaskedAllocas` set
  /// already proves is memory-divergent (its alloca is written with a
  /// per-lane-varying value somewhere, even though every access address is
  /// itself uniform), plus every value transitively built from such a
  /// load. `UniformityInfo` has no memory model: a uniformly-indexed
  /// `result[i] = result[i] + operand;` round trip leaves the `fadd`
  /// itself -- not just the load -- looking perfectly uniform to `UI`,
  /// even once `widenMaskedAllocaLoad` has correctly force-widened the
  /// load it directly consumes into a real per-lane vector (reduced from
  /// a real `dEQP-VK.spirv_assembly.instruction.*.opphi.out_of_order_*`
  /// failure: the `fadd` silently collapsed the real per-lane vector down
  /// to one lane's value via the ordinary "give a uniform consumer its
  /// value back" fallback, then broadcast that single value to every
  /// lane's storage). `computeForcedDivergentValues` seeds this set from
  /// exactly those loads and propagates it forward to every downstream
  /// consumer a fixed-point worklist reaches; `isDivergent` is the gate
  /// that must be consulted, instead of raw `UI.isDivergentAtDef`, at
  /// every widening decision point downstream of such a load.
  DenseSet<Value *> ForcedDivergentValues;

  /// Set by any `widen*` helper that diagnoses an unsupported construct via
  /// `emitError` partway through Pass 2 of `widen()` below (unlike
  /// `checkSupportedControlFlow`/`checkVectorDecompositionSupported`, which
  /// run to completion *before* any widening starts and can simply return
  /// `false`). `LLVMContext::emitError` only reports a diagnostic -- it
  /// does not itself stop execution -- so `widen()` must check this flag
  /// after every instruction it widens and bail out immediately once it is
  /// set, before continuing to build widened uses of (or replace uses of)
  /// a value that was left without its usual `Widened`/`ToErase` entry.
  bool HadError = false;

  /// Memoized result of `getFirstActiveLaneIndex` -- computed at most once
  /// per widened function, since every leftover-uniform-use recovery site
  /// (`widen()`'s own final cleanup loop) needs the identical value and
  /// `Env.EntryMask` never changes within one widened function.
  Value *FirstActiveLaneIndex = nullptr;

public:
  FunctionWidener(Function &OldF, unsigned WaveSize, UniformityInfo &UI)
      : OldF(&OldF), Ctx(OldF.getContext()), WaveSize(WaveSize), UI(UI),
        NumThreads(getThreadGroupSize(OldF)),
        QuadTiledCompute(functionUsesQuadTiledComputeDerivatives(OldF)) {}

  /// Returns the widened function, or nullptr if \p OldF has a divergent
  /// branch left unhandled by `feme::cpu::LinearizePass` (a diagnostic is
  /// emitted; \p OldF is left untouched).
  Function *widen();

private:
  bool checkSupportedControlFlow();
  bool checkVectorDecompositionSupported();
  bool checkAggregateValueSupported(Instruction &I);
  void collectMaskedAllocas();
  void computeForcedDivergentValues();
  bool isDivergent(Value *V) const {
    if (UniformReplacements.contains(V))
      return false;
    return UI.isDivergentAtDef(V) || ForcedDivergentValues.contains(V);
  }
  Function *buildWidenedFunction();
  Value *getWidened(Value *V, IRBuilderBase &Builder);
  Value *getFirstActiveLaneIndex();
  SmallVector<Value *, 4> getVectorComponents(Value *V, IRBuilderBase &Builder);
  Value *packVectorRowComponents(ArrayRef<Value *> Components,
                                 IntegerType *PackedTy, IRBuilder<> &Builder,
                                 const Twine &Name);
  SmallVector<Value *, 4> unpackVectorRowComponents(Value *Packed,
                                                    unsigned NumComponents,
                                                    Type *ElemTy,
                                                    IRBuilder<> &Builder,
                                                    const Twine &Name);
  SmallVector<Value *, 8> getAggregateComponents(Value *V,
                                                 IRBuilderBase &Builder);
  PHINode *createWidenedPHIStub(PHINode &PN);
  void createWidenedVectorPHIStub(PHINode &PN);
  void createWidenedAggregatePHIStub(PHINode &PN);
  void fillWidenedPHIIncoming(PHINode &PN, PHINode &NewPN);
  void fillWidenedVectorPHIIncoming(PHINode &PN);
  void fillWidenedAggregatePHIIncoming(PHINode &PN);
  void widenBuiltin(CallInst &CI, BuiltinCallKind Kind, IRBuilder<> &Builder);
  void widenWaveCall(CallInst &CI, WaveCallKind Kind, IRBuilder<> &Builder);
  void widenStageOp(CallInst &CI, feme::StageOpKind Kind, IRBuilder<> &Builder);
  void widenMaskedOutputStore(CallInst &CI, IRBuilder<> &Builder);
  void widenMaskedStreamEmit(CallInst &CI, IRBuilder<> &Builder);
  void widenMaskedStreamCut(CallInst &CI, IRBuilder<> &Builder);
  void widenMaskedTaskPayloadStore(CallInst &CI, IRBuilder<> &Builder);
  void widenMaskedTaskPayloadAtomicRMW(CallInst &CI, IRBuilder<> &Builder);
  void widenMaskedTaskPayloadAtomicCmpXchg(CallInst &CI, IRBuilder<> &Builder);
  void widenMaskedSetMeshOutputs(CallInst &CI, IRBuilder<> &Builder);
  void widenMaskedEmitMeshTasks(CallInst &CI, IRBuilder<> &Builder);
  void widenReturnMasks(CallInst &CI, IRBuilder<> &Builder);
  void replaceGroupIdCall(CallInst &CI);
  void replaceNumWorkgroupsCall(CallInst &CI);
  void replaceSubgroupIdCall(CallInst &CI);
  void replaceNumSubgroupsCall(CallInst &CI);
  void widenResourceCall(CallInst &CI, const MatchedResourceCall &Matched,
                         IRBuilder<> &Builder);
  void widenImageCall(CallInst &CI, const MatchedImageCall &Matched,
                      IRBuilder<> &Builder);
  void widenRayQueryCall(CallInst &CI, RayQueryOp Op, IRBuilder<> &Builder);
  void widenLinAlgCall(CallInst &CI, StringRef Op, IRBuilder<> &Builder);
  void widenMaskAny(CallInst &CI, IRBuilder<> &Builder);
  /// Whether any active lane has \p Mask set, as a uniform `i1`.
  Value *getAnyActive(Value *Mask, IRBuilderBase &Builder);
  bool widenCoopMatCall(CallInst &CI, IRBuilder<> &Builder);
  void widenMaskedLoad(CallInst &CI, const MatchedMaskedMemOp &Matched,
                       IRBuilder<> &Builder);
  void widenMaskedStore(CallInst &CI, const MatchedMaskedMemOp &Matched,
                        IRBuilder<> &Builder);
  void widenMaskedAtomicRMW(CallInst &CI, const MatchedMaskedAtomicRMW &Matched,
                            IRBuilder<> &Builder);
  void widenGroupSharedGEP(GetElementPtrInst &GEP, IRBuilder<> &Builder);
  void widenGroupSharedLoad(LoadInst &LI, IRBuilder<> &Builder);
  void widenGroupSharedStore(StoreInst &SI, IRBuilder<> &Builder);
  void widenGroupSharedAtomicRMW(AtomicRMWInst &RMW, IRBuilder<> &Builder);
  void widenGroupSharedAtomicCmpXchg(AtomicCmpXchgInst &CmpXchg,
                                     IRBuilder<> &Builder);
  void widenMaskedAlloca(AllocaInst &AI, IRBuilder<> &Builder);
  void widenMaskedAllocaGEP(GetElementPtrInst &GEP, IRBuilder<> &Builder);
  void widenMaskedAllocaStore(StoreInst &SI, IRBuilder<> &Builder);
  void widenMaskedAllocaLoad(LoadInst &LI, IRBuilder<> &Builder);
  void widenInsertElement(InsertElementInst &IE, IRBuilder<> &Builder);
  void widenExtractElement(ExtractElementInst &EE, IRBuilder<> &Builder);
  void widenInsertValue(InsertValueInst &IV, IRBuilder<> &Builder);
  void widenExtractValue(ExtractValueInst &EV, IRBuilder<> &Builder);
  void widenShuffleVector(ShuffleVectorInst &SV, IRBuilder<> &Builder);
  void widenVectorSelect(SelectInst &SI, IRBuilder<> &Builder);
  void widenAggregateSelect(SelectInst &SI, IRBuilder<> &Builder);
  void widenOverflowArithIntrinsic(CallInst &CI, IRBuilder<> &Builder);
  void widenFrexpIntrinsic(CallInst &CI, IRBuilder<> &Builder);
  void widenVectorElementwise(Instruction &I, IRBuilder<> &Builder);
  void widenVectorToScalarBitCast(BitCastInst &BC, IRBuilder<> &Builder);
  void widenScalarToVectorBitCast(BitCastInst &BC, IRBuilder<> &Builder);
  void widenVectorNarrowingBitCast(BitCastInst &BC, IRBuilder<> &Builder);
  void widenVectorReduce(CallInst &CI, IRBuilder<> &Builder);
  void widenElementwise(Instruction &I, IRBuilder<> &Builder);
  void widenScalarizedFallback(Instruction &I, IRBuilder<> &Builder);
  bool widenInstruction(Instruction &I, IRBuilder<> &Builder);
};

bool FunctionWidener::checkSupportedControlFlow() {
  // A loop is supported as of roadmap milestone 7 provided it has no
  // divergent branch left in it: `feme::cpu::LinearizePass`'s
  // `LoopLinearizer` turns a loop's own divergent exit check into an
  // unconditional continuation gated by a loop-carried mask, with the
  // backedge condition itself made uniform (`feme.cpu.mask.any`, classified
  // `AlwaysUniform` by `feme::cpu::WaveTTIImpl`) -- so the divergent-branch
  // check below is what actually decides whether a cycle is widenable, not
  // the mere presence of one.
  for (BasicBlock &BB : *OldF) {
    auto *BI = dyn_cast<CondBrInst>(BB.getTerminator());
    if (BI && UI.isDivergentTerminator(BI)) {
      // Debug aid: with `FEME_DUMP_DIVERGENT_BRANCH` set in the
      // environment, print which block's terminator this check is
      // rejecting -- pinpoints the exact `feme::cpu::LinearizePass`
      // output block a `feme-cpu-simdize` "has a divergent branch"
      // diagnostic refers to, which the diagnostic's own function-wide
      // error text does not otherwise name.
      if (::getenv("FEME_DUMP_DIVERGENT_BRANCH")) {
        errs() << "feme-cpu-simdize: divergent branch in block '"
               << BB.getName() << "': " << *BI << "\n";
      }
      Ctx.emitError(
          "feme-cpu-simdize: function '" + OldF->getName() +
          "' has a divergent branch; the divergence transform "
          "(feme::cpu::LinearizePass) did not remove it, or produced a "
          "shape this pass cannot widen");
      return false;
    }
  }
  return true;
}

bool FunctionWidener::checkVectorDecompositionSupported() {
  // "Vectors become components, not nested vectors" in "Phase 4: Widening"
  // describes decomposing a divergent `<N x T>` (or aggregate) value into
  // `N` separate `<W x T>` components -- LLVM has no `<W x <N x T>>`.
  // Aggregates of any kind remain unimplemented (still diagnosed below), but
  // roadmap step C3 (feme/docs/Roadmap.md) closed the vector narrowing: the
  // producer shapes are now
  //
  //  - a chain of constant-index `insertelement`s assembling a vector from
  //    scalar components, the shape `raiseTypedBufferStore` in
  //    OpRaising.cpp produces (see `widenInsertElement`),
  //  - a vector-typed `feme.cpu.resource.*` load call (e.g. a typed-buffer
  //    load's `<N x T>` element), decomposed into `N` widened components
  //    directly as it is scalarized (see `widenResourceCall`'s per-lane
  //    loop), rather than one nested-vector `Widened` entry,
  //  - a `phi` of vector type, decomposed into `N` per-component `phi`s
  //    (see `createWidenedVectorPHIStub`/`fillWidenedVectorPHIIncoming`) --
  //    the shape `feme::cpu::LinearizePass`'s merge blocks give a value
  //    reconciled across a uniform diamond's arms,
  //  - a `select` of vector type, decomposed into `N` per-component
  //    `select`s (see `widenVectorSelect`) -- a scalar `i1` condition is
  //    shared unchanged by every component, while a per-lane `<N x i1>`
  //    condition (roadmap H6g-b-a-i-a-i-b) is itself decomposed into `N`
  //    widened components first, one per `select`, exactly like any other
  //    divergent vector operand,
  //  - a vector comparison (`fcmp`/`icmp`), producing a `<N x i1>` result
  //    (roadmap H6g-b-a-i-a-i-b), decomposed into `N` per-component
  //    `fcmp`/`icmp`s exactly like ordinary elementwise arithmetic (see
  //    `widenVectorElementwise`) -- the common component-wise
  //    `lessThanEqual`/`greaterThan`-style GLSL comparison feeding a
  //    per-lane `select` (`mix`/`select` intrinsics with a `bvec`
  //    condition), and
  //  - a `shufflevector` (its mask is always a compile-time constant in
  //    LLVM IR), decomposed at compile time into a selection among its two
  //    operands' own components with no runtime work at all (see
  //    `widenShuffleVector`) -- the common HLSL/GLSL swizzle shape, and
  //  - ordinary elementwise arithmetic/cast (`BinaryOperator`/
  //    `UnaryOperator`/`CastInst`) over a vector -- the "color = a + b"
  //    shape shader code is full of -- decomposed into `N` per-component
  //    scalar-element ops (see `widenVectorElementwise`), exactly the same
  //    rule `widenElementwise` already applies to a scalar-typed divergent
  //    value; a `CastInst` whose operand's element count would not line up
  //    component-for-component with the result (e.g. `bitcast <4 x i32> to
  //    <2 x i64>`) is excluded, unlike a `BinaryOperator`/`UnaryOperator`,
  //    whose operand and result element counts are always equal,
  //
  // each consumed only by another link of an insertelement chain, a matched
  // resource-store call's stored-value operand, an `extractelement` (a
  // constant index reads a component directly; a non-constant one chains
  // selects across every component instead, see `widenExtractElement`), a
  // vector-typed `select`'s condition, true, or false operand, a
  // `shufflevector`'s vector operand, a vector-typed `phi`'s incoming
  // value, another elementwise arithmetic/cast operand, an `fcmp`/`icmp`
  // operand (roadmap H6g-b-a-i-a-i-b: its own `<N x i1>` result is, in
  // turn, itself just another divergent vector value, most commonly
  // consumed by a `select`'s now-supported per-lane vector condition, or
  // by a `llvm.vector.reduce.and`/`or` call folding it into a single
  // per-lane boolean -- see below), a `llvm.vector.reduce.*` call's vector
  // operand (roadmap H6g-b-a-i-a-i-b: see
  // `isSupportedVectorReduceIntrinsic`/`widenVectorReduce` -- the shape a
  // component-wise vector comparison feeding glslang's `all`/`any`
  // GLSL builtins actually takes, confirmed by reducing a real failing
  // `dEQP-VK.mesh_shader.ext.in_out.32_bits_only` case down to its exact
  // IR shape), or (roadmap H6g-b-a-i-a-i-a) a matched
  // `feme.cpu.masked.store.*` call's stored-value operand -- the same
  // per-lane reassembly a matched resource-store call's stored-value
  // operand already gets (see `widenMaskedStore`), needed for a write with
  // no canonicalized `feme.stage.*`/`feme.cpu.resource.*` op of its own to
  // become instead (this used to name a mesh entry point's own
  // `gl_PrimitiveTriangleIndicesEXT[...] = uvec3(...)` as its example, but
  // roadmap H6l canonicalizes that shape and H29r lowers it, so the
  // fallback now covers only genuinely uncanonicalized writes), and
  //  - (roadmap H7o) an ordinary, non-groupshared `load` of vector type
  //    through a divergent address -- the common "local constant lookup
  //    table indexed by a per-invocation builtin" shape, e.g.
  //    `positions[gl_VertexIndex]` -- decomposed into `N` widened
  //    components by `widenScalarizedFallback`'s per-lane clone-and-
  //    reassemble, exactly like any divergent-address load whose result is
  //    already scalar, and
  //  - (roadmap L11) a groupshared `load` of vector type through a
  //    divergent address -- e.g. reading a whole `float4` row out of a
  //    `groupshared` matrix at a per-lane row index -- decomposed into `N`
  //    widened components by `widenGroupSharedLoad`'s own per-component
  //    gather (see that function's comment) rather than
  //    `widenScalarizedFallback`'s per-lane clone, since a groupshared
  //    address is already a real vector-of-pointers `getelementptr`
  //    (`widenGroupSharedGEP`) rather than a value needing per-lane
  //    extraction, and
  //  - (roadmap L15) a `feme.cpu.masked.load.*` call producing a
  //    vector-typed result -- `feme::cpu::LinearizePass`'s masked form of
  //    the L11 shape above, produced whenever that same groupshared
  //    vector `load` is itself inside genuinely divergent control flow
  //    (e.g. a real `if (ThreadID.x == 0)` guard, as
  //    `WaveOps/GroupSharedMatrixRowComponentDataRace.test` itself has) --
  //    decomposed into `N` per-component widened gathers exactly like the
  //    unmasked groupshared case, but against this call's own governing
  //    mask and its own (possibly divergent) passthru operand rather than
  //    the wave's bare entry mask and a constant zero (see
  //    `widenMaskedLoad`'s own vector case),
  //
  // A divergent *aggregate* (struct/array) value gets its own analogous
  // decomposition (roadmap milestone L21, extending roadmap step C3's
  // vector-only narrowing): a chain of `insertvalue`s assembling a struct
  // or array from scalar components (or from an already-decomposed
  // sub-aggregate value inserted whole), and an `extractvalue` reading
  // either a genuine scalar leaf or a nested sub-aggregate back out -- the
  // shape `feme::cpu::SPIRVResourceLoweringPass`'s own whole-aggregate
  // resource load/store decomposition (roadmap L20) produces once
  // reassembled through `feme::cpu::LinearizePass` (confirmed by reducing a
  // real `Feature/StructuredBuffer/packed.test` failure, its own `Doggo
  // Fido = Buf[GI]; ...; Buf[GI] = Fido;` whole-struct-copy idiom, down to
  // its exact IR shape) -- see `checkAggregateValueSupported`,
  // `widenInsertValue`/`widenExtractValue`. Every leaf this decomposition
  // reaches must itself be either a genuine scalar or a whole
  // `FixedVectorType` (roadmap L27, e.g. `HullSystemValues.test`'s own
  // `HSPatchConstants` struct field holding a whole `<4 x float>` position,
  // confirmed by reducing that real failure down to its exact IR shape --
  // see `isSupportedAggregateLeafType`'s own comment for why a vector leaf
  // flattens to `N` component slots rather than one). An aggregate-typed
  // `phi` at a *divergent* branch's merge point never itself reaches this
  // pass -- `feme::cpu::LinearizePass` always rewrites one into a `select`
  // there (see `Linearize.cpp`'s own per-`phi` merge-block rewrite) -- but
  // that `select` is not always itself scalarized field-by-field first:
  // when `mem2reg` promotes a whole locally-declared aggregate variable
  // straight to a single aggregate-typed `phi` (rather than splitting it
  // into one scalar `phi` per field, e.g. because a matrix-typed local is
  // reassigned as one whole value along each arm of a divergent branch,
  // confirmed by reducing a real `Graphics/VertexShaderResourceCube.test`
  // failure down to its exact IR shape), `LinearizePass` produces a single
  // aggregate-typed `select` instead -- `widenAggregateSelect` decomposes
  // it exactly like `widenVectorSelect` does for a vector-typed one, one
  // per-leaf `select` per flattened component. A *uniform*-branch merge
  // point (`DiamondFlattener`'s own real-branch-preserving path, kept
  // specifically so the untaken arm's side effects are never
  // unconditionally materialized) is different: `LinearizePass`
  // deliberately leaves every ordinary value `phi` there untouched,
  // aggregate-typed ones included, and merges only its own live/side-
  // effect masks -- so an aggregate-typed `phi` genuinely does reach this
  // pass whenever the value it merges is itself divergent even though the
  // branch choosing which arm produced it is not (confirmed by reducing a
  // real `dEQP-VK.spirv_assembly.instruction.compute.float16.
  // opcompositeinsert.struct16arr3` failure, roadmap `L185`, down to its
  // exact IR shape: a uniform `switch`-like chain of diamonds building a
  // `struct16arr3` value, each arm's own `insertvalue` chain itself
  // depending on the divergent thread ID). `createWidenedAggregatePHIStub`/
  // `fillWidenedAggregatePHIIncoming` decompose it exactly like
  // `createWidenedVectorPHIStub`/`fillWidenedVectorPHIIncoming` do for a
  // vector-typed one, one per-leaf `phi` per flattened component.
  //
  // Verify every divergent vector or aggregate value matches one of these
  // producer shapes, and every use of one matches one of the consumer
  // shapes, up front and bail with a diagnostic, matching every other
  // precondition this pass checks before mutating anything, rather than let
  // a later step build an invalid nested vector type and assert.
  for (Instruction &I : instructions(*OldF)) {
    if (!UI.isDivergentAtDef(&I))
      continue;

    if (I.getType()->isAggregateType()) {
      if (!checkAggregateValueSupported(I))
        return false;
      continue;
    }

    // A constant-index and a non-constant-index `extractelement` are both
    // supported *consumers* of a decomposed vector (validated from the
    // producer's side below, since every divergent vector-typed value in
    // this function is visited by this same loop); its own result is
    // scalar, so it does not fall through to the vector-producer checks
    // below. Likewise for a scalar-result `extractvalue` (its own
    // aggregate operand's validity is checked when that operand is itself
    // visited by this same loop, in `checkAggregateValueSupported`); an
    // aggregate-*result* `extractvalue` (a nested sub-aggregate extraction)
    // is instead caught by the `isAggregateType()` branch just above. A
    // vector-*result* `extractvalue` (roadmap L27, reading a whole
    // `FixedVectorType` leaf back out of a divergent aggregate, e.g.
    // `HullSystemValues.test`'s own position field) is *not* skipped here
    // -- its own producer validity was already established when its
    // aggregate operand was visited (`checkAggregateValueSupported`), but
    // its own uses still need the same vector-consumer validation as any
    // other divergent vector value, so it falls through to the
    // vector-typed checks below instead.
    if (isa<ExtractElementInst>(&I) ||
        (isa<ExtractValueInst>(&I) && !I.getType()->isVectorTy()))
      continue;

    if (!I.getType()->isVectorTy())
      continue;

    bool IsSupportedProducer = false;
    if (isa<ExtractValueInst>(&I)) {
      // Roadmap L27: a vector-result `extractvalue` reading a whole
      // `FixedVectorType` leaf out of a divergent aggregate -- its
      // producer validity was already checked when its aggregate operand
      // was visited by `checkAggregateValueSupported` above.
      IsSupportedProducer = true;
    } else if (isa<InsertElementInst>(&I)) {
      // Both a constant-index `insertelement` (the common "set one known
      // lane" shape) and a non-constant-index one (roadmap L184, the
      // dual of `widenExtractElement`'s own non-constant-index case just
      // below -- `widenInsertElement` builds a `select` chain over the
      // widened index instead of overwriting a single compile-time-known
      // component) are supported; see that function's comment.
      IsSupportedProducer = true;
    } else if (isa<PHINode>(&I)) {
      IsSupportedProducer = true;
    } else if (isa<SelectInst>(&I)) {
      // A scalar `i1` condition is shared unchanged by every per-component
      // `select`; a per-lane `<N x i1>` condition (roadmap
      // H6g-b-a-i-a-i-b) is itself just another divergent vector operand,
      // decomposed the same way any other one is (see `widenVectorSelect`),
      // so both shapes are supported unconditionally here.
      IsSupportedProducer = true;
    } else if (isa<ShuffleVectorInst>(&I)) {
      IsSupportedProducer = true;
    } else if (isa<CmpInst>(&I)) {
      // A vector `fcmp`/`icmp` (roadmap H6g-b-a-i-a-i-b) decomposes exactly
      // like ordinary elementwise arithmetic: one scalar-element comparison
      // per component, its `<N x i1>` result split into `N` `<W x i1>`
      // components instead of one illegal `<W x <N x i1>>` (see
      // `widenVectorElementwise`). Both of a `CmpInst`'s operands always
      // share the result's element count (an LLVM IR requirement), so
      // components always line up, exactly like a `BinaryOperator`.
      IsSupportedProducer = true;
    } else if (isa<BinaryOperator>(&I) || isa<UnaryOperator>(&I)) {
      // Ordinary elementwise arithmetic over a vector -- the common
      // "color = a + b" shape every shader is full of -- decomposes exactly
      // like a `phi`/`select`/`shufflevector`: one scalar-element op per
      // component instead of a single illegal `<W x <N x T>>` result (see
      // `widenVectorElementwise`). Every operand of a `BinaryOperator`/
      // `UnaryOperator` has the same element count as its result (an LLVM
      // IR requirement), so components always line up.
      IsSupportedProducer = true;
    } else if (auto *Cast = dyn_cast<CastInst>(&I)) {
      // A `CastInst`'s single operand need not share the result's element
      // count (`bitcast <4 x i32> to <2 x i64>`, unlike a `BinaryOperator`/
      // `UnaryOperator`): only accept the shapes `widenVectorElementwise`
      // can actually line up component-for-component -- one operand with
      // the same element count as the result (e.g. `sitofp <4 x i32> to
      // <4 x float>`, the common typed-load/store conversion) -- plus the
      // one vector-producing cast whose operand is a *scalar*
      // (`bitcast i128 to <4 x i32>`, roadmap L89g), which has no
      // component-for-component reading at all and gets its own lowering
      // in `widenScalarToVectorBitCast` -- plus the "pack narrower
      // elements into fewer, wider ones" vector-to-vector bitcast
      // (`bitcast <4 x i1> to <2 x i2>`, roadmap L134h) `widenVector
      // NarrowingBitCast` handles the same way.
      Value *Op = Cast->getOperand(0);
      IsSupportedProducer =
          isScalarToVectorIntBitCast(I) || isVectorNarrowingBitCast(I) ||
          (Op->getType()->isVectorTy() &&
           cast<FixedVectorType>(Op->getType())->getNumElements() ==
               cast<FixedVectorType>(I.getType())->getNumElements());
    } else if (auto *CI = dyn_cast<CallInst>(&I)) {
      std::optional<MatchedResourceCall> Matched = matchResourceCall(*CI);
      // A `feme.cpu.image.*` sample/load returns `<4 x float>` and is
      // decomposed into per-component wide vectors exactly like a typed
      // buffer load (see `widenImageCall`).
      if ((Matched && !Matched->StoredValue) || matchImageCall(*CI) ||
          matchLoweredLinAlgCall(*CI)) {
        IsSupportedProducer = true;
      } else if (Function *BallotCallee = CI->getCalledFunction();
                 BallotCallee &&
                 classifyWaveCall(BallotCallee->getIntrinsicID()) ==
                     WaveCallKind::Ballot) {
        // (Roadmap L85) A SPIR-V-origin `llvm.spv.subgroup.ballot` call's
        // own `<4 x i32>` result: unlike every other vector-typed
        // producer case here, it is control-flow-*dependent* (its
        // predicate operand may itself be divergent) but not
        // control-flow-*varying* -- every lane's own copy of the result
        // is, by `subgroupBallot()`'s own definition, the identical
        // whole-subgroup mask, so generic per-lane UniformityAnalysis
        // over-conservatively flags it divergent even though
        // `widenWaveCall`'s own dedicated `WaveCallKind::Ballot` handling
        // (see its comment) already produces one genuinely uniform
        // `<4 x i32>` value shared by every lane, exactly like the
        // DXIL-origin `WaveActiveBallot`'s `{i32,i32,i32,i32}` result
        // already does today (that struct type simply never tripped this
        // vector-typed-producer check in the first place).
        IsSupportedProducer = true;
      } else if (Function *ReadLaneCallee = CI->getCalledFunction();
                 ReadLaneCallee &&
                 classifyWaveCall(ReadLaneCallee->getIntrinsicID()) ==
                     WaveCallKind::ReadLane) {
        // (Roadmap L89d) A vector-typed `wave.readlane` result: unlike
        // every other `WaveCallKind` but `AllEqual`, `ReadLane`'s operand
        // (and therefore its result) may itself be a vector, because
        // `RotateConversionPattern` in SPIRVToLLVMPatterns.cpp converts
        // `spirv.GroupNonUniformRotateKHR` straight to
        // `llvm.spv.wave.readlane` at the op's own result type -- a
        // `bvec2`/`ivec3`/`vec4` `subgroupClusteredRotate` therefore
        // arrives here as a genuine `<N x T>` gather. `widenWaveCall`'s
        // own dedicated vector branch decomposes it into `N` independent
        // per-component gathers sharing one lane index (see its comment).
        IsSupportedProducer = true;
      } else if (Function *ScanCallee = CI->getCalledFunction();
                 ScanCallee && classifyWaveCall(ScanCallee->getIntrinsicID()) &&
                 isVectorOperandPrefixScanKind(
                     *classifyWaveCall(ScanCallee->getIntrinsicID()))) {
        // (Roadmap H127) A vector-typed `WavePrefixSum`/`WavePrefixProduct`
        // result: `GroupNonUniformScanPattern` (SPIRVToLLVMPatterns.cpp,
        // H126) converts a vector-operand `spirv.GroupNonUniform*`
        // exclusive scan straight to the matching `llvm.spv.wave.
        // prefix.*` intrinsic's own vector-typed overload, so a
        // `int4`/`uint4`/`float4`-shaped `WavePrefixSum`/
        // `WavePrefixProduct` reaches this pass as a genuine `<N x T>`
        // scan. `widenWaveCall`'s own dedicated vector-prefix-scan branch
        // decomposes it into `N` independent per-component scans, each
        // left as its own wide, divergent `<W x T>` value (see that
        // function's comment) -- the prefix-scan counterpart of the
        // `ReadLane` case just above.
        IsSupportedProducer = true;
      } else if (matchMaskedLoad(*CI)) {
        // (Roadmap L15) A `feme.cpu.masked.load.*` call producing a
        // vector-typed result -- `feme::cpu::LinearizePass`'s masked form
        // of the already-supported groupshared vector `load` (roadmap
        // L11), reached once that same access is itself inside genuinely
        // divergent control flow -- decomposes into `N` per-component
        // widened gathers exactly like an unmasked groupshared vector
        // `load` already does (see `widenMaskedLoad`'s own vector case),
        // rather than one illegal `<W x <N x T>>` `llvm.masked.gather`.
        IsSupportedProducer = true;
      } else if (feme::StageOpKind StageKind;
                 isStageOpCall(*CI, &StageKind) &&
                 (StageKind == feme::StageOpKind::DerivativeXFine ||
                  StageKind == feme::StageOpKind::DerivativeYFine ||
                  StageKind == feme::StageOpKind::DerivativeXCoarse ||
                  StageKind == feme::StageOpKind::DerivativeYCoarse ||
                  StageKind == feme::StageOpKind::QuadRead)) {
        // (Roadmap H171) A `dFdx`/`dFdy`/`fwidth`-family derivative, or a
        // `subgroupQuadSwap*`/`subgroupQuadBroadcast`-style quad-read,
        // applied to a whole GLSL/HLSL vector (e.g. `dFdx(vec2 coord)`) --
        // confirmed by reducing a real
        // `dEQP-VK.glsl.derivate.dfdx.private_store.vec2_highp` failure
        // down to its exact IR shape. Both operate purely component-wise
        // (each component's own derivative/gather never depends on its
        // siblings), so `widenStageOp`'s own vector-result branch
        // decomposes this into `N` separate per-component stage-op calls
        // exactly like ordinary elementwise arithmetic
        // (`widenVectorElementwise`), rather than building the illegal
        // `<W x <N x T>>` nested-vector result a naive
        // `FixedVectorType::get(CI.getType(), WaveSize)` would produce.
        // Deliberately *not* extended to every other vector-capable
        // `StageOpKind` (e.g. a hypothetical vector-typed
        // `TaskPayloadLoad`) here: those would need genuine per-component
        // *address* arithmetic (a distinct byte offset per component),
        // not just a shared, unmodified operand broadcast the way
        // `Derivative`'s lone operand or `QuadRead`'s constant direction
        // operand both already get -- unaudited, so left unsupported
        // until a real failing case demonstrates the actual addressing
        // rule needed.
        IsSupportedProducer = true;
      } else if (Function *Callee = CI->getCalledFunction()) {
        // Roadmap H6g-b-a-i-a-i-b: a vector-typed, homogeneous "trivially
        // vectorizable" intrinsic call (`llvm.minnum`/`llvm.maxnum`/
        // `llvm.smin`/`llvm.smax`/...) over an already-decomposed
        // divergent vector operand -- the shape a GLSL `min`/`max`/`clamp`
        // builtin over a vec-typed resource-load result takes (confirmed
        // by reducing a real failing `dEQP-VK.mesh_shader.ext.in_out`
        // case down to its exact IR shape once the row's own initial
        // `fcmp`/`icmp` fix let it progress this far) -- decomposes
        // exactly like ordinary elementwise arithmetic: one
        // scalar-element intrinsic call per component (see
        // `widenVectorElementwise`).
        Intrinsic::ID ID = Callee->getIntrinsicID();
        IsSupportedProducer = ID != Intrinsic::not_intrinsic &&
                             isElementwiseVectorizableIntrinsic(ID) &&
                             callNonImmArgsHaveType(CI, I.getType());
        // (Roadmap L456) `llvm.is.fpclass.vNfM(<N x fM>, i32 immarg) ->
        // <N x i1>` fails the plain homogeneous check just above (its
        // result's element type, `i1`, never equals its float operand's,
        // `fM`) even though it is otherwise just as decomposable as any
        // other elementwise intrinsic -- `getDivergentCallOverloadShape`'s
        // `PrimaryOperandIndex = 0` already tells `widenElementwise`
        // (producer-widening) that argument 0, not the result, carries
        // the call's true overloaded type, so accept it here the same
        // way regardless of the mismatched result type. Needed since
        // `flushSubnormalToZero` now wraps every f32 arithmetic operand/
        // result by default (L456), so a vector-typed divergent value
        // (e.g. a `float4` resource load) routinely produces this call's
        // vector-typed `<N x i1>` result now, not just the rare explicit-
        // `DenormFlushToZero` case this pass previously only had to
        // support.
        if (!IsSupportedProducer && ID == Intrinsic::is_fpclass)
          IsSupportedProducer = true;
      }
    } else if (auto *LI = dyn_cast<LoadInst>(&I)) {
      // An ordinary, non-groupshared divergent-address `load` producing a
      // vector-typed value -- e.g. `positions[gl_VertexIndex]` reading a
      // local constant lookup table indexed by a per-invocation builtin
      // like `gl_VertexIndex` (roadmap H7o, reduced from a real
      // `dEQP-VK.pipeline.monolithic.multisample.min_sample_shading_*`
      // vertex shader) -- decomposes into `N` widened per-component values
      // exactly like a vector-typed resource-call load already does (see
      // `widenScalarizedFallback`'s per-component reassembly), rather than
      // one illegal `<W x <N x T>>` result: its address, divergent because
      // the index feeding its `getelementptr` is, is scalarized into `W`
      // real per-lane loads, one through each lane's own extracted
      // pointer. A groupshared address's own vector-typed load (roadmap
      // L11, e.g. reading a whole `float4` row out of a `groupshared`
      // matrix at a divergent row index -- reduced from a real
      // `WaveOps/GroupSharedMatrixRowComponentDataRace.test` failure)
      // decomposes the same way, but via `widenGroupSharedLoad`'s own
      // per-component gather rather than this fallback's per-lane clone
      // (see that function's comment).
      IsSupportedProducer = LI->isSimple();
    }

    if (!IsSupportedProducer) {
      Ctx.emitError(
          "feme-cpu-simdize: function '" + OldF->getName() +
          "' has a divergent value '" + I.getName() +
          "' of vector type; only an insertelement chain, a "
          "phi, a select, a shufflevector, elementwise arithmetic/cast, a "
          "vector comparison, a homogeneous vectorizable intrinsic call, "
          "or a resource/image/ordinary load is supported (roadmap "
          "milestone 7 deviation)");
      return false;
    }

    for (User *U : I.users()) {
      if (auto *UserIE = dyn_cast<InsertElementInst>(U))
        if (UserIE->getOperand(0) == &I)
          continue;
      // Roadmap L27: an `insertvalue`'s own inserted-value operand, when
      // it is `I` itself, decomposes `I`'s components straight into the
      // corresponding flat leaf-slot range (`widenInsertValue`'s own
      // vector-typed-`Inserted` branch) -- the shape `HullSystemValues.
      // test`'s own `HSPatchConstants{ Edges[i] = someVec4 }`-style
      // whole-vector struct-field assignment takes.
      if (auto *UserIV = dyn_cast<InsertValueInst>(U))
        if (UserIV->getInsertedValueOperand() == &I)
          continue;
      // Roadmap L27: an ordinary (non-groupshared, non-masked) `store`'s
      // own value operand, when it is a genuinely divergent whole vector
      // (rather than the uniform-vector-constant, divergent-*address*
      // shape roadmap H6n already covers): `widenScalarizedFallback`
      // already reassembles each lane's own real vector value out of its
      // decomposed per-component form before cloning the store per lane
      // (see that function's own comment) -- this is simply the
      // preflight-check side of that same already-working mechanism,
      // needed once a divergent vector value (not just a divergent
      // address) can itself reach a plain `store`, the shape
      // `HullSystemValues.test`'s own per-control-point local array build
      // (`patch[i].Position = ...`-style struct-field extraction feeding
      // a local scratch array) takes. Excluded here: a groupshared
      // `store`'s own `widenGroupSharedStore` widens its value operand via
      // a plain `getWidened` broadcast, not `getVectorComponents`, so it
      // cannot (yet) accept a divergent vector value the way the generic
      // scalarization fallback can; a `feme.cpu.masked.store.*` call is a
      // `CallInst`, not a `StoreInst`, and already has its own dedicated
      // acceptance below.
      if (auto *UserStore = dyn_cast<StoreInst>(U))
        if (UserStore->getValueOperand() == &I &&
            !isGroupSharedPointerType(UserStore->getPointerOperandType()))
          continue;
      if (auto *UserCI = dyn_cast<CallInst>(U)) {
        std::optional<MatchedResourceCall> Matched = matchResourceCall(*UserCI);
        if (Matched && Matched->StoredValue == &I)
          continue;
        // Roadmap H19a: a `feme.cpu.image.store.2d.*` call's own stored
        // `Texel` operand is decomposed exactly like a matched
        // resource-store call's stored value above -- the shape an
        // `imageStore()` GLSL builtin's own per-lane divergent value
        // takes, confirmed by reducing a real failing
        // `dEQP-VK.image.load_store.with_format.2d.*` case down to its
        // exact IR shape.
        std::optional<MatchedImageCall> ImgMatched = matchImageCall(*UserCI);
        if (ImgMatched && ImgMatched->Texel == &I)
          continue;
        // (Roadmap H171) `I`'s own vector-typed value operand of a
        // `Derivative{X,Y}{Fine,Coarse}`/`QuadRead` stage op call (e.g.
        // `dFdx(vec2 coord)`'s own `coord` argument) -- the producer side
        // of this same call's vector-typed *result* is already validated
        // above (`isStageOpCall`'s dedicated branch); its argument is
        // decomposed alongside the result by `widenStageOp`'s own
        // vector-result branch (see that function's comment), exactly
        // like a matched resource-store call's stored-value operand just
        // above.
        if (feme::StageOpKind StageKind;
            isStageOpCall(*UserCI, &StageKind) &&
            (StageKind == feme::StageOpKind::DerivativeXFine ||
             StageKind == feme::StageOpKind::DerivativeYFine ||
             StageKind == feme::StageOpKind::DerivativeXCoarse ||
             StageKind == feme::StageOpKind::DerivativeYCoarse ||
             StageKind == feme::StageOpKind::QuadRead) &&
            UserCI->getArgOperand(0) == &I)
          continue;
        // A `feme.cpu.masked.store.*` call (see MaskIntrinsics.h) is
        // `feme::cpu::LinearizePass`'s masked form of an ordinary `store`
        // under divergent control flow -- the shape a mesh entry point's
        // shape any write with no canonicalized `feme.stage.*` op of its
        // own to become a `feme.cpu.resource.*`/masked-output-store call
        // instead still takes. (This used to name a mesh entry point's own
        // `gl_PrimitiveTriangleIndicesEXT[...] = uvec3(...)` write as its
        // example; roadmap H6l canonicalizes that shape and H29r lowers it,
        // so it no longer reaches here.) Its stored value is decomposed
        // exactly like a matched resource-store call's (see
        // `widenMaskedStore`).
        std::optional<MatchedMaskedMemOp> MaskedStore = matchMaskedStore(*UserCI);
        if (MaskedStore && MaskedStore->ValueOperand == &I)
          continue;
        // Roadmap H6g-b-a-i-a-i-b: a `llvm.vector.reduce.*` call folding
        // `I`'s own components together (see `isSupportedVectorReduceIntrinsic`/
        // `widenVectorReduce`) -- the shape glslang's `all`/`any`-style
        // GLSL builtins take over a component-wise vector comparison, e.g.
        // `llvm.vector.reduce.and.v4i1(fcmp ole <4 x float> %a, %b)`.
        Function *Callee = UserCI->getCalledFunction();
        if (Callee &&
            isSupportedVectorReduceIntrinsic(Callee->getIntrinsicID()) &&
            UserCI->getArgOperand(0) == &I)
          continue;
        // (roadmap L7t) A `subgroupAllEqual`/`WaveActiveAllEqual` call's
        // own vector-typed operand -- `widenWaveCall`'s own dedicated
        // `WaveCallKind::AllEqual` vector-operand branch decomposes it
        // into per-component `feme.cpu.wave.all_equal` reductions,
        // reassembled into `UserCI`'s own matching `<N x i1>` result (see
        // that function's comment; the immediately-following
        // `llvm.vector.reduce.and` this always feeds is the reduce-call
        // case just above), rather than needing a flat `getWidened`
        // broadcast the way every other `WaveCallKind`'s always-scalar
        // operand does.
        if (Callee &&
            classifyWaveCall(Callee->getIntrinsicID()) ==
                WaveCallKind::AllEqual &&
            UserCI->getArgOperand(0) == &I)
          continue;
        // A lowered `feme.cpu.linalg.*` call spills each vector operand
        // component-major into a per-lane buffer (see `widenLinAlgCall`).
        if (matchLoweredLinAlgCall(*UserCI))
          continue;
        // (Roadmap L89d) A vector-typed `subgroupClusteredRotate`/
        // `subgroupShuffle`-family gather's own value operand -- the
        // `ReadLane` counterpart of the `AllEqual` case just above, and
        // decomposed the same way by `widenWaveCall`'s own dedicated
        // vector branch (one `feme.cpu.wave.readlane` per component,
        // all sharing this call's single lane index). Only the value
        // operand qualifies: the lane index is always a scalar `i32`.
        if (Callee &&
            classifyWaveCall(Callee->getIntrinsicID()) ==
                WaveCallKind::ReadLane &&
            UserCI->getArgOperand(0) == &I)
          continue;
        // (Roadmap L148) `Broadcast`'s own value operand: the uniform-
        // index counterpart of the `ReadLane` case just above, decomposed
        // the same way by `widenWaveCall`'s dedicated `Broadcast` vector
        // branch (one `feme.cpu.wave.broadcast` per component, all
        // sharing this call's single widened lane index). Only the value
        // operand qualifies here too: the lane index is always scalar.
        if (Callee &&
            (classifyWaveCall(Callee->getIntrinsicID()) ==
                 WaveCallKind::Broadcast ||
             classifyWaveCall(Callee->getIntrinsicID()) ==
                 WaveCallKind::ReadFirstLane) &&
            UserCI->getArgOperand(0) == &I)
          continue;
        // (roadmap H124a) A vector-typed `WaveActiveSum`/`Max`/`BitAnd`/
        // ...'s own operand -- decomposed the same way by `widenWaveCall`'s
        // own dedicated vector-reduce branch (one per-component reduce
        // call, reassembled into the always-uniform `<N x T>` result), the
        // reduce-kind counterpart of the `AllEqual`/`ReadLane` cases above.
        if (Callee) {
          std::optional<WaveCallKind> ReduceKind =
              classifyWaveCall(Callee->getIntrinsicID());
          if (ReduceKind && isVectorOperandReduceKind(*ReduceKind) &&
              UserCI->getArgOperand(0) == &I)
            continue;
        }
        // (roadmap H127) A vector-typed `WavePrefixSum`/`WavePrefixProduct`'s
        // own operand -- decomposed the same way by `widenWaveCall`'s own
        // dedicated vector-prefix-scan branch (one per-component scan
        // call, left decomposed in `WidenedVectorComponents` since a
        // prefix scan's result is always divergent per-lane), the
        // prefix-scan counterpart of the reduce-kind case above.
        if (Callee) {
          std::optional<WaveCallKind> ScanKind =
              classifyWaveCall(Callee->getIntrinsicID());
          if (ScanKind && isVectorOperandPrefixScanKind(*ScanKind) &&
              UserCI->getArgOperand(0) == &I)
            continue;
        }
        // Roadmap H6g-b-a-i-a-i-b: an argument of a vector-typed,
        // homogeneous "trivially vectorizable" intrinsic call (see the
        // producer-side check above and `widenVectorElementwise`) -- `I`
        // is itself visited (and validated as a producer) by this same
        // top-level loop when its result is also vector-typed, so accept
        // it here unconditionally rather than re-checking argument
        // positions. (Roadmap L266) Uses `callNonImmArgsHaveType`, not a
        // plain `all_of`, so a vector-typed `llvm.ctlz`/`cttz` call's
        // non-`ImmArg` operand (e.g. `I` feeding its own value operand)
        // is still accepted even though its *other*, `ImmArg` operand
        // (`i1 is_zero_poison`) never matches the vector result type --
        // without this, `I` (e.g. this exact call's `xor` operand
        // computing `findMSB`'s sign-normalized value) would wrongly be
        // rejected as an unsupported consumer, even though the call
        // itself was already accepted as a producer just above.
        if (Callee) {
          Intrinsic::ID ID = Callee->getIntrinsicID();
          if (ID != Intrinsic::not_intrinsic &&
              isElementwiseVectorizableIntrinsic(ID) &&
              callNonImmArgsHaveType(UserCI, UserCI->getType()))
            continue;
        }
        // (Roadmap L456) `I`'s own vector-typed float operand of
        // `llvm.is.fpclass.vNfM(<N x fM>, i32 immarg)` -- unlike the
        // `ctlz`/`cttz` case just above, this call's *result* type
        // (`<N x i1>`) never equals its float operand's own type, so
        // `isElementwiseVectorizableIntrinsic`'s `callNonImmArgsHaveType`
        // check above never matches it; `getDivergentCallOverloadShape`'s
        // `PrimaryOperandIndex = 0` already tells `widenElementwise`
        // (producer side) that argument 0, not the result, carries this
        // call's true overloaded type, so accept exactly that operand
        // here too. Needed since `FloatControlArithmeticPattern`/
        // `FloatControlFmaPattern`'s `flushSubnormalToZero` now wraps
        // every f32 arithmetic operand/result by default (L456), so a
        // vector-typed divergent value (e.g. a `float4` resource load)
        // routinely feeds this intrinsic now, not just the rare
        // explicit-`DenormFlushToZero` case this pass previously only had
        // to support.
        if (Callee) {
          Intrinsic::ID ID = Callee->getIntrinsicID();
          if (ID == Intrinsic::is_fpclass && UserCI->getArgOperand(0) == &I)
            continue;
        }
        // (Roadmap L266/L450) `I`'s own vector-typed operand of one of the
        // four `isOverflowArithIntrinsic` arithmetic-with-overflow
        // intrinsics (e.g. `uaddCarry`'s two `uvec2`/`uvec3`/`uvec4`
        // operands), or of `isFrexpIntrinsic`'s single vector-typed operand
        // -- the call's own aggregate *result* is validated by
        // `checkAggregateValueSupported` (not this vector-decomposition
        // loop) when the call instruction itself is visited, but its
        // *operands* are ordinary vector-typed values that still need this
        // loop's own consumer acceptance -- `widenOverflowArithIntrinsic`/
        // `widenFrexpIntrinsic`'s vector-operand branches decompose each of
        // `I`'s own per-component values into its own genuinely wide call,
        // exactly like `widenVectorElementwise` does for an ordinary
        // elementwise intrinsic.
        if (Callee && (isOverflowArithIntrinsic(Callee->getIntrinsicID()) ||
                       isFrexpIntrinsic(Callee->getIntrinsicID())))
          continue;
      }
      if (isa<ExtractElementInst>(U))
        continue;
      // A `select`'s true/false operand is a supported consumer
      // unconditionally (widened by `widenVectorSelect`'s per-component
      // reassembly regardless of the condition's own shape); its
      // condition, when `I` itself, is accepted only when it is a vector
      // (roadmap H6g-b-a-i-a-i-b's own per-lane `<N x i1>` condition,
      // decomposed alongside the true/false operands rather than shared
      // unchanged the way a scalar condition is) -- a scalar `i1`
      // condition never reaches this loop at all, since only a
      // vector-typed divergent value is visited here in the first place.
      if (auto *UserSel = dyn_cast<SelectInst>(U))
        if (UserSel->getTrueValue() == &I || UserSel->getFalseValue() == &I ||
            (UserSel->getCondition() == &I && I.getType()->isVectorTy()))
          continue;
      if (isa<CmpInst>(U))
        continue;
      if (auto *UserShuffle = dyn_cast<ShuffleVectorInst>(U))
        if (UserShuffle->getOperand(0) == &I || UserShuffle->getOperand(1) == &I)
          continue;
      if (isa<PHINode>(U))
        continue;
      // A vector-typed elementwise arithmetic/cast user is itself visited
      // (and validated as a producer) by this same top-level loop, so
      // accept it here unconditionally rather than re-checking its operand
      // positions.
      if (U->getType()->isVectorTy() &&
          (isa<BinaryOperator>(U) || isa<UnaryOperator>(U) ||
           isa<CastInst>(U)))
        continue;
      // (Roadmap L89g) `bitcast <N x iM> %v to i(N*M)` reinterprets the
      // whole decomposed vector as one wide scalar integer. Its result is
      // scalar, so it is *not* covered by the vector-typed rule above and
      // gets its own recomposing lowering in
      // `widenVectorToScalarBitCast`.
      if (auto *UserI = dyn_cast<Instruction>(U);
          UserI && isVectorToScalarIntBitCast(*UserI) &&
          UserI->getOperand(0) == &I)
        continue;
      Ctx.emitError(
          "feme-cpu-simdize: function '" + OldF->getName() +
          "' has a divergent vector value '" + I.getName() +
          "' used outside a supported insertelement-chain/insertvalue/"
          "ordinary-store/resource-store/extractelement/select/"
          "shufflevector/phi/elementwise/comparison/reduce/"
          "vectorizable-intrinsic pattern; component decomposition is not "
          "yet supported for this use (roadmap milestone 7 deviation)");
      return false;
    }
  }
  return true;
}

/// The aggregate analogue of the vector-specific producer/consumer checks
/// inside `checkVectorDecompositionSupported` above (see that function's
/// own file comment for the full picture, roadmap milestone L21): verifies
/// that the divergent, aggregate-typed \p I is one of the four supported
/// producer shapes (an `insertvalue`, a nested sub-aggregate
/// `extractvalue`, a `select` -- the shape `feme::cpu::LinearizePass`
/// produces when `mem2reg` promotes a locally-declared aggregate variable
/// (e.g. a `float4x4` local reassigned along both arms of a divergent
/// `if`/`else`) straight to a single aggregate-typed `phi`, rather than
/// scalarizing every field into its own scalar `phi`/`select` first --
/// confirmed by reducing a real `Graphics/VertexShaderResourceCube.test`
/// failure (a per-vertex `float4x4 localToWorld` assigned a whole matrix
/// value along each arm of a divergent `SV_VertexID`-based branch) down to
/// its exact IR shape; an `AtomicCmpXchgInst` -- HLSL's
/// `InterlockedCompareExchange`/`InterlockedCompareStore` always lower to
/// a `cmpxchg` whose own `{T, i1}` result type is aggregate regardless of
/// address uniformity, confirmed by reducing a real
/// `Feature/HLSLLib/InterlockedCompareExchange.32.test` failure down to
/// its exact IR shape; or (roadmap L266) a `CallInst` to one of the four
/// `isOverflowArithIntrinsic` arithmetic-with-overflow intrinsics, whose
/// `{iN, i1}` result is aggregate for exactly the same structural reason
/// `cmpxchg`'s is -- all five producer shapes require every leaf
/// `isSupportedAggregateLeafType` reaches to be a genuine scalar or a
/// whole `FixedVectorType`, roadmap L27) and that every use of it is one
/// of the supported consumer shapes (another `insertvalue`'s aggregate-
/// base or inserted-value operand, an `extractvalue`'s aggregate operand,
/// a `select`'s true/false operand, or a `phi` -- roadmap L185, the
/// aggregate analogue of the vector-typed check's own unconditional `phi`
/// consumer acceptance further down this file, needed for exactly the
/// same "uniform-branch merge point, divergent merged value" shape).
bool FunctionWidener::checkAggregateValueSupported(Instruction &I) {
  bool IsSupportedProducer = false;
  if (isa<InsertValueInst>(&I) || isa<ExtractValueInst>(&I) ||
      isa<SelectInst>(&I) || isa<PHINode>(&I))
    IsSupportedProducer = isSupportedAggregateLeafType(I.getType());
  else if (auto *CmpXchg = dyn_cast<AtomicCmpXchgInst>(&I))
    // Only a groupshared-address `cmpxchg` has widening support today
    // (`widenGroupSharedAtomicCmpXchg`); a resource-heap
    // `InterlockedCompareExchange` never reaches this pass as a raw
    // `cmpxchg` at all (it lowers to a `feme.cpu.resource.atomic.*`
    // runtime call instead, handled by `widenMaskedAtomicRMW`'s own
    // machinery), so no other pointer address space has a real case to
    // support yet.
    IsSupportedProducer =
        isGroupSharedPointerType(CmpXchg->getPointerOperand()->getType()) &&
        isSupportedAggregateLeafType(I.getType());
  else if (auto *CI = dyn_cast<CallInst>(&I)) {
    // (Roadmap L266/L450) The only aggregate-*result* `CallInst` shapes
    // supported: one of the four `isOverflowArithIntrinsic` intrinsics
    // (widened by `widenOverflowArithIntrinsic` below), or `isFrexpIntrinsic`
    // (widened by `widenFrexpIntrinsic`) -- both via a single real
    // vector-typed overload of the same call (no per-lane cloning
    // needed -- unlike `cmpxchg`, these are pure computations with no
    // memory side effect to sequence).
    Function *Callee = CI->getCalledFunction();
    IsSupportedProducer =
        Callee &&
        (isOverflowArithIntrinsic(Callee->getIntrinsicID()) ||
         isFrexpIntrinsic(Callee->getIntrinsicID())) &&
        isSupportedAggregateLeafType(I.getType());
  }

  if (!IsSupportedProducer) {
    Ctx.emitError(
        "feme-cpu-simdize: function '" + OldF->getName() +
        "' has a divergent value '" + I.getName() +
        "' of aggregate type; component decomposition is not yet supported "
        "for this producer (only an insertvalue chain, a nested "
        "sub-aggregate extractvalue, a select, a phi, a cmpxchg, an "
        "arithmetic-with-overflow intrinsic call, or a frexp intrinsic "
        "call, over a "
        "struct/array whose every leaf is a genuine scalar or a whole "
        "fixed vector, is supported) (roadmap milestone 7/L21/L27/L185/L266/"
        "L450 deviation)");
    return false;
  }

  for (User *U : I.users()) {
    if (auto *UserIV = dyn_cast<InsertValueInst>(U))
      if (UserIV->getAggregateOperand() == &I ||
          UserIV->getInsertedValueOperand() == &I)
        continue;
    if (isa<ExtractValueInst>(U))
      continue;
    if (auto *UserSel = dyn_cast<SelectInst>(U))
      if (UserSel->getTrueValue() == &I || UserSel->getFalseValue() == &I)
        continue;
    if (isa<PHINode>(U))
      continue;
    if (auto *SI = dyn_cast<StoreInst>(U))
      if (SI->getValueOperand() == &I && !SI->isAtomic() &&
          !isGroupSharedPointerType(SI->getPointerOperandType()) &&
          getUnderlyingAlloca(SI->getPointerOperand()))
        continue;
    Ctx.emitError(
        "feme-cpu-simdize: function '" + OldF->getName() +
        "' has a divergent aggregate value '" + I.getName() +
        "' used outside a supported insertvalue/extractvalue/select/phi "
        "pattern; component decomposition is not yet supported for this "
        "use (roadmap milestone 7/L21/L185 deviation)");
    return false;
  }
  return true;
}


void FunctionWidener::collectMaskedAllocas() {
  // (Roadmap L84) Runs once, before any widening, over the *old* function's
  // instructions -- object identity survives `buildWidenedFunction`'s
  // `F->splice`, so it does not matter that this scan happens to run
  // before that splice moves them into `NewF`; the `AllocaInst`/
  // `GetElementPtrInst` pointers recorded here are exactly the ones
  // `widenInstruction` later visits inside `NewF`. See `getUnderlyingAlloca`
  // and `widenMaskedAlloca`'s comment for why this set exists at all: a
  // masked load/store's own operand-driven uniformity classification
  // cannot see that a memory location's *value* was written divergently
  // just because its *address* is uniform.
  for (Instruction &I : instructions(*OldF)) {
    if (auto *CI = dyn_cast<CallInst>(&I)) {
      std::optional<MatchedMaskedMemOp> Matched = matchMaskedLoad(*CI);
      if (!Matched)
        Matched = matchMaskedStore(*CI);
      if (Matched) {
        if (AllocaInst *AI = getUnderlyingAlloca(Matched->Ptr))
          MaskedAllocas.insert(AI);
      }
    }
  }

  // (Roadmap L498(a)) The masked-store-call scan above, and the plain
  // `UI.isDivergentAtDef` scan just below, each only recognize a
  // *directly* divergent store -- one whose value operand is itself
  // divergent (at the SSA level, or via a masked-store call). Neither
  // alone catches a store that merely *copies* a value round-tripped
  // through an *already-discovered* `MaskedAllocas` member -- e.g. an
  // aggregate (array/struct) "by-value parameter" copy idiom
  // (`load`/`insertvalue`/`extractvalue`/`store`) that SROA-like earlier
  // passes leave behind when inlining a callee that takes a
  // spec-constant-sized array parameter: the destination alloca's own
  // store is, by itself, perfectly uniform to `UI` (its value operand is
  // built purely from loads of a *different* alloca, one this same
  // function hasn't yet proven divergent at the point `UI` was computed),
  // so it is invisible to both scans above unless this fact is threaded
  // through. Reduced from `dEQP-VK.pipeline.*.spec_constant.graphics.*.
  // expression.array_size_pass_to_function`: a spec-constant-bounded
  // local array, correctly recognized above as a `MaskedAllocas` member
  // because `feme::cpu::LinearizePass` emits a masked-store call filling
  // it, gets copied element-by-element into a second, *fresh* alloca (the
  // callee's own by-value array parameter, after inlining) via this exact
  // idiom; left unrecognized, that second alloca stays a plain scalar
  // array shared by every lane, so `widenInstruction`'s ordinary
  // elementwise replay collapses every lane's own copy down to whichever
  // lane's copy happens to run last, corrupting every other lane's
  // "local" array contents with that one surviving lane's data before the
  // compute using it (`sumArrays`'s own per-lane-correct loop) ever runs.
  // Iterate the `UI`-driven scan below to a fixed point: adding a new
  // alloca to `MaskedAllocas` can only ever expose *further* copies out of
  // it (never retract an existing member), so a simple "did this pass add
  // anything" flag is enough to guarantee termination -- each iteration
  // either adds at least one alloca (bounded by the function's finite
  // alloca count) or leaves the set unchanged and the loop stops.
  bool Changed = true;
  while (Changed) {
    Changed = false;
    // Values forced divergent, for *this iteration's* purposes only, by a
    // memory round trip through a `MaskedAllocas` member already known at
    // the start of this iteration -- deliberately not the persistent
    // `ForcedDivergentValues` set `computeForcedDivergentValues` builds
    // later: that set is seeded from (and must stay consistent with) the
    // final, fully-closed `MaskedAllocas` this loop converges to, not an
    // intermediate snapshot of it.
    DenseSet<Value *> DivergentViaMemory;
    SmallVector<Value *, 16> Worklist;
    for (Instruction &I : instructions(*OldF)) {
      auto *LI = dyn_cast<LoadInst>(&I);
      if (!LI || LI->isAtomic() || UI.isDivergentAtDef(LI))
        continue;
      if (AllocaInst *AI = getUnderlyingAlloca(LI->getPointerOperand())) {
        if (MaskedAllocas.contains(AI) && DivergentViaMemory.insert(LI).second)
          Worklist.push_back(LI);
      }
    }
    while (!Worklist.empty()) {
      Value *V = Worklist.pop_back_val();
      for (User *U : V->users()) {
        auto *UserI = dyn_cast<Instruction>(U);
        if (!UserI || UI.isDivergentAtDef(UserI) ||
            !DivergentViaMemory.insert(UserI).second)
          continue;
        Worklist.push_back(UserI);
      }
    }

    // (Roadmap H170) An *unmasked* store -- one `feme::cpu::LinearizePass`
    // left as a plain `store` because it runs under uniform control flow
    // (e.g. an unconditional `intermediateStore = v_coord;` at the very
    // top of a shader, before any divergent branch) -- can still write a
    // genuinely per-lane-different *value* through a uniform *address*,
    // exactly like the masked-store-call case above. The masked-
    // store-call scan alone can never discover this, since no masked-
    // store call was ever created for it (`Masks.SideEffect` was a known
    // constant mask at that program point). `UI.isDivergentAtDef` sees
    // straight through the address's own uniformity: for a `store`, which
    // has no result of its own, it reflects whether the *value* operand
    // is divergent. Found reducing `dEQP-VK.glsl.derivate.dfdx.
    // private_store.*`'s own full-black-framebuffer failure to this exact
    // shape: a per-invocation `feme.stage.input.load` result stored,
    // unconditionally, into one address shared by every lane, silently
    // collapsing every lane's own write down to whichever lane's write
    // `widenScalarizedFallback`'s naive per-lane replay happened to run
    // last -- then broadcasting that one surviving lane's value back out
    // to every lane on the next (also uniform-address) read.
    // `isSimple()` (which also excludes a `volatile` store) would
    // otherwise silently exclude the exact
    // `dEQP-VK.spirv_assembly.instruction.compute.memory_access.
    // {volatile,aligned_volatile}` shape this clause exists for: a
    // `Volatile`-decorated SPIR-V store is still an ordinary, non-atomic
    // `StoreInst` that can carry a genuinely per-lane-divergent value
    // through a uniform address, so only `isAtomic()` (an actual
    // read-modify-write this analysis does not model) is excluded here.
    //
    // `DivergentViaMemory.contains(SI)` extends this to the copy-via-a-
    // different-alloca shape described above: `DivergentViaMemory`'s own
    // propagation already walked through the store's value operand (any
    // instruction, including a `StoreInst` itself, reachable from a
    // forced-divergent load is inserted), so this single membership check
    // covers both "value operand is divergent" and "value operand is
    // divergent only because of a memory round trip" without needing two
    // separate conditions.
    for (Instruction &I : instructions(*OldF)) {
      auto *SI = dyn_cast<StoreInst>(&I);
      if (!SI || SI->isAtomic())
        continue;
      if (!UI.isDivergentAtDef(SI) && !DivergentViaMemory.contains(SI))
        continue;
      if (AllocaInst *AI = getUnderlyingAlloca(SI->getPointerOperand())) {
        if (MaskedAllocas.insert(AI).second)
          Changed = true;
      }
    }
  }
}

void FunctionWidener::computeForcedDivergentValues() {
  // (Roadmap L452(a)) Must run after `collectMaskedAllocas` (consulted
  // here) but before any widening decision consults `isDivergent`/
  // `ForcedDivergentValues` (every `widen*` helper's own gate). Seed from
  // every load `UI` itself still calls uniform but that nonetheless reads
  // a `MaskedAllocas` base -- i.e. exactly the loads `widenMaskedAllocaLoad`
  // already force-widens into a real per-lane vector despite `UI`'s
  // verdict -- then propagate forward with a worklist: any instruction
  // using a forced-divergent value, that `UI` does not already call
  // divergent on its own, is itself forced divergent in turn (e.g. the
  // `fadd` consuming such a load's result). This is deliberately a
  // one-directional, SSA-use-edge-only propagation -- it does not, for
  // instance, re-examine `MaskedAllocas` membership itself, since that set
  // is already complete by the time this runs.
  SmallVector<Value *, 16> Worklist;
  for (Instruction &I : instructions(*OldF)) {
    if (auto *Call = dyn_cast<CallInst>(&I);
        Call && (isRuntimeBoundResourceIndexCall(*Call) ||
                 (validatesDescriptors() &&
                  (matchResourceCall(*Call) || matchImageCall(*Call))))) {
      // Resolution produces lane vectors even for uniform source indices.
      ForcedDivergentValues.insert(Call);
      Worklist.push_back(Call);
      continue;
    }
    // See `collectMaskedAllocas`'s own `!SI->isAtomic()` comment just
    // above: a `Volatile`-decorated load must not be excluded here
    // either, for the same reason (only a real atomic read-modify-write
    // is unmodeled by this analysis).
    auto *LI = dyn_cast<LoadInst>(&I);
    if (!LI || LI->isAtomic() || UI.isDivergentAtDef(LI))
      continue;
    if (AllocaInst *AI = getUnderlyingAlloca(LI->getPointerOperand())) {
      if (MaskedAllocas.contains(AI)) {
        if (ForcedDivergentValues.insert(LI).second)
          Worklist.push_back(LI);
      }
    }
  }

  while (!Worklist.empty()) {
    Value *V = Worklist.pop_back_val();
    for (User *U : V->users()) {
      auto *UserI = dyn_cast<Instruction>(U);
      if (!UserI || UI.isDivergentAtDef(UserI) ||
          !ForcedDivergentValues.insert(UserI).second)
        continue;
      Worklist.push_back(UserI);
    }
  }
}

Function *FunctionWidener::buildWidenedFunction() {
  Type *I32Ty = Type::getInt32Ty(Ctx);
  Type *PtrTy = PointerType::get(Ctx, 0);
  Type *MaskTy = FixedVectorType::get(Type::getInt1Ty(Ctx), WaveSize);

  SmallVector<Type *, 8> ParamTypes(OldF->getFunctionType()->params());
  ParamTypes.append(
      {I32Ty, I32Ty, I32Ty, I32Ty, I32Ty, I32Ty, I32Ty, MaskTy, MaskTy, PtrTy});
  bool RuntimeBindings = hasRuntimeBoundResourceIndexing(*OldF->getParent());
  if (RuntimeBindings)
    ParamTypes.append({PtrTy, I32Ty});
  bool DescriptorValidation = validatesDescriptors();
  if (DescriptorValidation)
    ParamTypes.push_back(PtrTy);

  FunctionType *NewTy = FunctionType::get(OldF->getReturnType(), ParamTypes,
                                          OldF->getFunctionType()->isVarArg());
  Function *F =
      Function::Create(NewTy, OldF->getLinkage(), OldF->getAddressSpace(), "",
                       OldF->getParent());
  F->copyAttributesFrom(OldF);
  if (RuntimeBindings || DescriptorValidation)
    F->setMemoryEffects(MemoryEffects::unknown());
  if (DescriptorValidation) {
    for (auto Attr :
         {Attribute::NoReturn, Attribute::NoCallback, Attribute::NoFree,
          Attribute::NoSync, Attribute::NoRecurse, Attribute::WillReturn,
          Attribute::Speculatable})
      F->removeFnAttr(Attr);
  }
  F->setComdat(OldF->getComdat());
  SmallVector<std::pair<unsigned, MDNode *>, 4> MDs;
  OldF->getAllMetadata(MDs);
  for (auto [Kind, Node] : MDs)
    F->setMetadata(Kind, Node);
  F->splice(F->begin(), OldF);

  for (auto [OldArg, NewArg] : llvm::zip(OldF->args(), F->args())) {
    NewArg.takeName(&OldArg);
    OldArg.replaceAllUsesWith(&NewArg);
  }

  auto ArgIt = F->arg_begin() + OldF->arg_size();
  Env.GroupIDX = &*ArgIt++;
  Env.GroupIDX->setName("wave_group_id_x");
  Env.GroupIDY = &*ArgIt++;
  Env.GroupIDY->setName("wave_group_id_y");
  Env.GroupIDZ = &*ArgIt++;
  Env.GroupIDZ->setName("wave_group_id_z");
  Env.GroupCountX = &*ArgIt++;
  Env.GroupCountX->setName("wave_group_count_x");
  Env.GroupCountY = &*ArgIt++;
  Env.GroupCountY->setName("wave_group_count_y");
  Env.GroupCountZ = &*ArgIt++;
  Env.GroupCountZ->setName("wave_group_count_z");
  Env.WaveIndex = &*ArgIt++;
  Env.WaveIndex->setName("wave_index");
  Env.EntryMask = &*ArgIt++;
  Env.EntryMask->setName("wave_entry_mask");
  Env.SideEffectMask = &*ArgIt++;
  Env.SideEffectMask->setName("wave_sideeffect_mask");
  Env.GroupShared = &*ArgIt++;
  Env.GroupShared->setName("wave_groupshared");
  if (RuntimeBindings) {
    Env.BoundRanges = &*ArgIt++;
    Env.BoundRanges->setName("wave_bound_ranges");
    Env.BoundRangeCount = &*ArgIt++;
    Env.BoundRangeCount->setName("wave_bound_range_count");
  }
  if (DescriptorValidation) {
    Env.ExecutionGuard = &*ArgIt++;
    Env.ExecutionGuard->setName("wave_execution_guard");
  }

  F->takeName(OldF);
  OldF->replaceAllUsesWith(F);
  OldF->eraseFromParent();
  OldF = nullptr;
  return F;
}

Value *FunctionWidener::getFirstActiveLaneIndex() {
  if (FirstActiveLaneIndex)
    return FirstActiveLaneIndex;

  // Roadmap L118: unlike a compute/task/mesh shader's `EntryMask`, whose
  // lane 0 is always a real invocation (`buildEntryMask`'s own
  // `w * WaveSize + L < GroupSizeTotal` comparison, `w` bounded by
  // `WavesPerGroup` -- see the H107 comment on this function's only
  // caller), a fragment shader's own `EntryMask` (`FragmentWrapper.cpp`'s
  // `buildQuadMaskValue`) is built per quad from each invocation's own
  // "live" bit and can leave *any* lane, including lane 0, inactive: a
  // whole quad is dispatched whenever at least one of its four pixels is
  // covered by the primitive being rasterized, so a pixel outside the
  // primitive but sharing a quad with a covered one (a "helper"
  // invocation, kept alive only so the covered pixel's own derivatives
  // have real neighbor data) can legitimately land at quad-lane 0. A
  // masked load/store's own governing mask always further narrows
  // `EntryMask`, never widens it, so any lane `EntryMask` itself already
  // excludes is excluded from every masked access for the rest of the
  // wave's execution too -- lane 0 is therefore not a safe stand-in for
  // "some real, active lane" in general, only in the compute-style case.
  //
  // The fix generalizes the recovery to pick whichever lane `EntryMask`
  // itself proves is real, computed once, up front, rather than assuming
  // it is always lane 0: every iterated wave has at least one active
  // lane by construction (a wave with none would never be dispatched at
  // all), so the lowest set bit of `EntryMask`, read as a bitmask, is
  // always a real invocation, in every shader stage -- and for the
  // compute-style case this reduces to exactly lane 0 (`EntryMask`'s
  // lane 0 is always set there), so no widened function changes
  // behavior other than the fragment-style case this was written for.
  IRBuilder<> Builder(&*NewF->getEntryBlock().getFirstInsertionPt());
  Type *MaskIntTy = Builder.getIntNTy(WaveSize);
  Value *MaskBits =
      Builder.CreateBitCast(Env.EntryMask, MaskIntTy, "entry_mask.bits");
  // Defends against a mask with no bits set, which should not be
  // reachable (see above) but would otherwise make `cttz` return
  // `WaveSize`, an out-of-range lane index -- clamp to lane 0 instead of
  // relying on that invariant holding under every future caller.
  Value *IsAllInactive = Builder.CreateICmpEQ(
      MaskBits, Constant::getNullValue(MaskIntTy), "entry_mask.is_zero");
  Value *SafeMaskBits = Builder.CreateSelect(
      IsAllInactive, ConstantInt::get(MaskIntTy, 1), MaskBits,
      "entry_mask.safe_bits");
  Value *LaneBits = Builder.CreateBinaryIntrinsic(
      Intrinsic::cttz, SafeMaskBits, Builder.getFalse(), nullptr,
      "entry_mask.first_active_lane");
  FirstActiveLaneIndex =
      Builder.CreateZExtOrTrunc(LaneBits, Builder.getInt64Ty(), "active.lane");
  return FirstActiveLaneIndex;
}

Value *FunctionWidener::getWidened(Value *V, IRBuilderBase &Builder) {
  // `getWidened` only ever produces a flat `<W x T>` for a *scalar*-typed
  // `V` (`T` itself must be a valid vector element type). A vector-typed
  // `V` (e.g. a whole `<4 x float>` being stored through a divergent
  // per-lane pointer -- roadmap H6n) has its own decomposed, per-component
  // widened form instead; route it through `getVectorComponents`, never
  // here (a caller reaching this assert has skipped that routing and would
  // otherwise build an illegal `<W x <N x T>>` nested vector).
  assert(!V->getType()->isVectorTy() &&
        "getWidened does not support a vector-typed value; use "
        "getVectorComponents instead");
  if (auto It = Widened.find(V); It != Widened.end())
    return It->second;
  if (auto It = Broadcasts.find(V); It != Broadcasts.end())
    return It->second;

  Value *Splat;
  if (auto *C = dyn_cast<Constant>(V)) {
    Splat = ConstantVector::getSplat(ElementCount::getFixed(WaveSize), C);
  } else if (auto *PN = dyn_cast<PHINode>(V)) {
    // A `phi`'s broadcast cannot be inserted right after it the way any
    // other instruction's can: another `phi` may follow it in the same
    // block (every `phi` must stay grouped at the block's top), and, for a
    // loop header specifically, "right after" could even be read as before
    // the block's other incoming edges are done executing. The first
    // non-`phi` insertion point is always valid: it dominates every
    // instruction in the block, including a divergent one this same call
    // might be widening operands for.
    IRBuilder<> B(&*PN->getParent()->getFirstInsertionPt());
    Splat = B.CreateVectorSplat(WaveSize, V, V->getName() + ".splat");
  } else if (auto *I = dyn_cast<Instruction>(V)) {
    IRBuilder<> B(I->getParent(), std::next(I->getIterator()));
    Splat = B.CreateVectorSplat(WaveSize, V, V->getName() + ".splat");
  } else {
    // An `Argument`: broadcast at the widened function's entry, which
    // dominates every use.
    IRBuilder<> B(&*NewF->getEntryBlock().getFirstInsertionPt());
    Splat = B.CreateVectorSplat(WaveSize, V, V->getName() + ".splat");
  }
  Broadcasts[V] = Splat;
  return Splat;
}

SmallVector<Value *, 4>
FunctionWidener::getVectorComponents(Value *V, IRBuilderBase &Builder) {
  // The dual of `getWidened` for a vector-typed value: either read back an
  // already-decomposed divergent vector's components, or build the widened
  // form of each of a *uniform* vector's (constant or not) components
  // directly, one `getWidened` broadcast per lane of the vector itself --
  // exactly what `widenInsertElement`'s non-decomposed-base case used to do
  // inline before this helper was factored out to be shared by every other
  // producer of a decomposed vector (`phi`/`select`/`shufflevector`).
  if (auto It = WidenedVectorComponents.find(V);
      It != WidenedVectorComponents.end())
    return It->second;

  auto *VecTy = cast<FixedVectorType>(V->getType());
  if (isa<UndefValue>(V))
    return SmallVector<Value *, 4>(
        VecTy->getNumElements(),
        PoisonValue::get(
            FixedVectorType::get(VecTy->getElementType(), WaveSize)));

  SmallVector<Value *, 4> Components;
  for (unsigned I = 0, E = VecTy->getNumElements(); I != E; ++I)
    Components.push_back(getWidened(
        Builder.CreateExtractElement(V, Builder.getInt32(I)), Builder));
  return Components;
}

Value *FunctionWidener::packVectorRowComponents(ArrayRef<Value *> Components,
                                                IntegerType *PackedTy,
                                                IRBuilder<> &Builder,
                                                const Twine &Name) {
  // The real fix for a row whose element type is not byte-addressable
  // (e.g. a `bool2`/`bool3`/`bool4` row, each lane's bits packed into the
  // *same* byte rather than each having its own addressable offset --
  // see `widenGroupSharedLoad`'s long comment on why a per-component
  // `getelementptr` has no defined address for such a row): bit-pack all
  // `N` of a (possibly divergent, already-decomposed-per-lane) vector
  // value's own `<WaveSize x i1>`-shaped components into a single
  // `<WaveSize x PackedTy>` integer, one bit of lane L's own integer per
  // component, component 0 in the least-significant bit -- the same
  // element-0-is-the-least-significant-bit convention LLVM's own
  // `bitcast <N x i1> to iN` defines, so the packed integer this builds
  // is bit-for-bit identical to what a plain (non-widened, non-divergent)
  // `load`/`store` of the same row already reads/writes via the
  // `BoolVectorLaneLoadPattern` precedent in `SPIRVToLLVMPatterns.cpp`.
  // This is the inverse of `unpackVectorRowComponents` below.
  auto *WidePackedTy = FixedVectorType::get(PackedTy, WaveSize);
  Value *Packed = Constant::getNullValue(WidePackedTy);
  for (unsigned Idx = 0, End = Components.size(); Idx != End; ++Idx) {
    Value *Bit =
        Builder.CreateZExt(Components[Idx], WidePackedTy,
                           Name + ".bit" + Twine(Idx));
    if (Idx)
      Bit = Builder.CreateShl(Bit, Idx, Name + ".shl" + Twine(Idx));
    Packed = Builder.CreateOr(Packed, Bit, Name + ".or" + Twine(Idx));
  }
  return Packed;
}

SmallVector<Value *, 4>
FunctionWidener::unpackVectorRowComponents(Value *Packed,
                                           unsigned NumComponents,
                                           Type *ElemTy, IRBuilder<> &Builder,
                                           const Twine &Name) {
  // The inverse of `packVectorRowComponents` above: split a single
  // `<WaveSize x PackedTy>` integer -- gathered wholesale from a
  // non-byte-addressable row's address, one gather for the *entire* row
  // rather than one per component, since no per-component sub-address is
  // definable -- back into `NumComponents` separate `<WaveSize x i1>`-
  // shaped components, one per element of the row's original vector type.
  SmallVector<Value *, 4> Components;
  auto *NarrowTy = FixedVectorType::get(ElemTy, WaveSize);
  for (unsigned Idx = 0; Idx != NumComponents; ++Idx) {
    Value *Shifted = Idx ? Builder.CreateLShr(Packed, Idx,
                                              Name + ".lshr" + Twine(Idx))
                         : Packed;
    Components.push_back(
        Builder.CreateTrunc(Shifted, NarrowTy, Name + ".elt" + Twine(Idx)));
  }
  return Components;
}

SmallVector<Value *, 8>
FunctionWidener::getAggregateComponents(Value *V, IRBuilderBase &Builder) {
  // The aggregate analogue of `getVectorComponents` (roadmap milestone
  // L21): either read back an already-decomposed divergent aggregate's
  // flat leaf components, or build the widened form of each of a
  // *uniform* aggregate's (constant or not) leaves directly, one
  // `getWidened` broadcast per genuine scalar leaf, or (roadmap L27) one
  // `getVectorComponents` decomposition (`N` widened components) per
  // `FixedVectorType` leaf instead -- the only two leaf shapes
  // `isSupportedAggregateLeafType` accepts; a nested sub-aggregate never
  // reaches this per-leaf loop, since `collectAggregateLeafIndexPaths`
  // only ever stops at a genuine leaf (scalar or vector), not partway
  // through a struct/array.
  if (auto It = WidenedAggregateComponents.find(V);
      It != WidenedAggregateComponents.end())
    return It->second;

  if (isa<UndefValue>(V)) {
    SmallVector<Type *, 8> LeafTypes;
    flattenAggregateLeafScalarTypes(V->getType(), LeafTypes);
    SmallVector<Value *, 8> Components;
    for (Type *LeafTy : LeafTypes)
      Components.push_back(
          PoisonValue::get(FixedVectorType::get(LeafTy, WaveSize)));
    return Components;
  }

  SmallVector<SmallVector<unsigned, 4>, 8> Paths;
  SmallVector<unsigned, 4> Prefix;
  collectAggregateLeafIndexPaths(V->getType(), Prefix, Paths);
  SmallVector<Value *, 8> Components;
  for (ArrayRef<unsigned> Path : Paths) {
    Value *Leaf = Builder.CreateExtractValue(V, Path);
    if (Leaf->getType()->isVectorTy()) {
      // Roadmap L27: a whole `FixedVectorType` leaf (an `insertvalue`
      // index path never descends into one) decomposes into its own `N`
      // widened components, exactly like any other divergent vector
      // value, rather than a single flat slot.
      llvm::append_range(Components, getVectorComponents(Leaf, Builder));
    } else {
      Components.push_back(getWidened(Leaf, Builder));
    }
  }
  return Components;
}

PHINode *FunctionWidener::createWidenedPHIStub(PHINode &PN) {
  Type *WideTy = FixedVectorType::get(PN.getType(), WaveSize);
  PHINode *NewPN = PHINode::Create(WideTy, PN.getNumIncomingValues(),
                                   PN.getName() + ".wide");
  NewPN->insertBefore(PN.getIterator());
  Widened[&PN] = NewPN;
  ToErase.push_back(&PN);
  return NewPN;
}

void FunctionWidener::createWidenedVectorPHIStub(PHINode &PN) {
  // The vector analogue of `createWidenedPHIStub`: one `<W x elemT>` `phi`
  // stub per component, recorded in `WidenedVectorComponents` rather than a
  // single (illegal, nested-vector) `Widened` entry -- see
  // `checkVectorDecompositionSupported`'s file comment for why a divergent
  // vector `phi` is a supported producer shape.
  auto *VecTy = cast<FixedVectorType>(PN.getType());
  Type *WideElemTy = FixedVectorType::get(VecTy->getElementType(), WaveSize);
  SmallVector<Value *, 4> Components;
  for (unsigned I = 0, E = VecTy->getNumElements(); I != E; ++I) {
    PHINode *NewPN = PHINode::Create(
        WideElemTy, PN.getNumIncomingValues(),
        PN.getName() + ".wide" + Twine(I));
    NewPN->insertBefore(PN.getIterator());
    Components.push_back(NewPN);
  }
  WidenedVectorComponents[&PN] = std::move(Components);
  ToErase.push_back(&PN);
}

void FunctionWidener::createWidenedAggregatePHIStub(PHINode &PN) {
  // The aggregate analogue of `createWidenedVectorPHIStub` (roadmap
  // L185): one `<W x leafScalarT>` `phi` stub per flattened leaf,
  // recorded in `WidenedAggregateComponents` rather than a single
  // (illegal, nested-aggregate) `Widened` entry -- see
  // `checkAggregateValueSupported`'s file comment for why a divergent
  // aggregate `phi` reaching this pass is a genuine, supported shape (a
  // uniform-branch merge point whose merged value is itself divergent),
  // not just a theoretical one. `flattenAggregateLeafScalarTypes` already
  // expands a whole `FixedVectorType` leaf into its own `N` per-element
  // scalar types (roadmap L27), so this needs no separate vector-leaf
  // case the way `createWidenedVectorPHIStub` itself does not either.
  SmallVector<Type *, 8> LeafTypes;
  flattenAggregateLeafScalarTypes(PN.getType(), LeafTypes);
  SmallVector<Value *, 8> Components;
  for (unsigned I = 0, E = LeafTypes.size(); I != E; ++I) {
    Type *WideElemTy = FixedVectorType::get(LeafTypes[I], WaveSize);
    PHINode *NewPN = PHINode::Create(
        WideElemTy, PN.getNumIncomingValues(),
        PN.getName() + ".wide" + Twine(I));
    NewPN->insertBefore(PN.getIterator());
    Components.push_back(NewPN);
  }
  WidenedAggregateComponents[&PN] = std::move(Components);
  ToErase.push_back(&PN);
}

void FunctionWidener::fillWidenedPHIIncoming(PHINode &PN, PHINode &NewPN) {
  // Filling every widened PHI's incoming values is deferred to its own pass
  // over the whole function (see `widen` below), run only after every
  // instruction (including one reached solely through a loop's backedge)
  // has its final widened form in `Widened`. A loop header's PHI has an
  // incoming value from its latch that is not widened yet when the header
  // is first reached in reverse post-order -- building its broadcast
  // eagerly here, as milestone 4's acyclic-only version of this function
  // did, would broadcast the *old*, soon-to-be-erased scalar value instead
  // of referencing the real widened one (roadmap milestone 7).
  for (unsigned I = 0, E = PN.getNumIncomingValues(); I != E; ++I) {
    IRBuilder<> IncomingBuilder(PN.getIncomingBlock(I)->getTerminator());
    NewPN.addIncoming(getWidened(PN.getIncomingValue(I), IncomingBuilder),
                      PN.getIncomingBlock(I));
  }
}

void FunctionWidener::fillWidenedVectorPHIIncoming(PHINode &PN) {
  // The vector analogue of `fillWidenedPHIIncoming`, run in the same third
  // pass and for the same reason (a loop header's backedge value is not
  // widened yet during pass 1/2): fill each per-component stub `phi` from
  // the matching component of the incoming value's own widened form,
  // whether that incoming value is itself a decomposed divergent vector or
  // a uniform one `getVectorComponents` broadcasts on demand.
  SmallVector<Value *, 4> &Components = WidenedVectorComponents[&PN];
  for (unsigned I = 0, E = PN.getNumIncomingValues(); I != E; ++I) {
    IRBuilder<> IncomingBuilder(PN.getIncomingBlock(I)->getTerminator());
    SmallVector<Value *, 4> IncomingComponents =
        getVectorComponents(PN.getIncomingValue(I), IncomingBuilder);
    for (unsigned C = 0, CE = Components.size(); C != CE; ++C)
      cast<PHINode>(Components[C])
          ->addIncoming(IncomingComponents[C], PN.getIncomingBlock(I));
  }
}

void FunctionWidener::fillWidenedAggregatePHIIncoming(PHINode &PN) {
  // The aggregate analogue of `fillWidenedVectorPHIIncoming` (roadmap
  // L185), run in the same third pass and for the same reason: fill each
  // per-leaf stub `phi` from the matching flattened component of the
  // incoming value's own widened form, whether that incoming value is
  // itself a decomposed divergent aggregate or a uniform one
  // `getAggregateComponents` builds (via real `extractvalue`s) on demand.
  SmallVector<Value *, 8> &Components = WidenedAggregateComponents[&PN];
  for (unsigned I = 0, E = PN.getNumIncomingValues(); I != E; ++I) {
    IRBuilder<> IncomingBuilder(PN.getIncomingBlock(I)->getTerminator());
    SmallVector<Value *, 8> IncomingComponents =
        getAggregateComponents(PN.getIncomingValue(I), IncomingBuilder);
    for (unsigned C = 0, CE = Components.size(); C != CE; ++C)
      cast<PHINode>(Components[C])
          ->addIncoming(IncomingComponents[C], PN.getIncomingBlock(I));
  }
}

void FunctionWidener::widenBuiltin(CallInst &CI, BuiltinCallKind Kind,
                                   IRBuilder<> &Builder) {
  BuiltinCallEnv BEnv;
  BEnv.GroupIDX = Env.GroupIDX;
  BEnv.GroupIDY = Env.GroupIDY;
  BEnv.GroupIDZ = Env.GroupIDZ;
  BEnv.WaveIndex = Env.WaveIndex;

  unsigned Component = 0;
  if (Kind == BuiltinCallKind::ThreadId ||
      Kind == BuiltinCallKind::ThreadIdInGroup)
    Component = static_cast<unsigned>(
        cast<ConstantInt>(CI.getArgOperand(0))->getZExtValue());

  CallInst *NewCall = createBuiltinCall(
      Builder, Kind, BEnv, WaveSize, NumThreads[0], NumThreads[1],
      NumThreads[2], Component, QuadTiledCompute, CI.getName());
  Widened[&CI] = NewCall;
  ToErase.push_back(&CI);
}

void FunctionWidener::widenWaveCall(CallInst &CI, WaveCallKind Kind,
                                    IRBuilder<> &Builder) {
  // Every wave op but `GetLaneCount` reduces over exactly the wave's
  // currently-active lanes (see "Phase 5: Wave and Builtin Lowering"), so
  // the wave's entry mask is the first canonical operand for every other
  // kind.
  Value *WideMask =
      Kind == WaveCallKind::GetLaneCount ? nullptr : Env.EntryMask;
  // A D3D pixel shader's wave operations skip helper lanes unless it opts in
  // with [WaveOpsIncludeHelperLanes]; `SideEffectMask` is `EntryMask` without
  // them.
  if (WideMask && NewF->hasFnAttribute("feme.wave.exclude-helper-lanes"))
    WideMask = Env.SideEffectMask;

  // (Roadmap H149, extended by L152) `IsFirstLane` has no operand of its
  // own for `feme::cpu::LinearizePass` to narrow the way `Ballot`'s
  // predicate or a reduce's value operand get narrowed there
  // (`int_dx_wave_is_first_lane`/`int_spv_wave_is_first_lane` are
  // fixed-arity, zero-operand intrinsics) -- that pass instead attaches
  // the region's own live mask as a `"feme.divergence.mask"` operand
  // bundle on `CI` whenever it is not known-constant-true (see
  // Linearize.cpp's own comment). AND its widened value into `WideMask`
  // here so `lowerIsFirstLane` finds the correct "first among the
  // invocations still active in this divergent region" lane, not "first
  // among the wave's whole original entry mask" -- `Env.EntryMask` alone
  // still covers the common, not-narrowed (no bundle) case unchanged.
  // `Broadcast` needs this exact same narrowing for an analogous reason
  // (roadmap `L152`): its own `Id` operand identifies the *source lane*,
  // not "is the current lane active", so it cannot narrow `WideMask` the
  // way `Ballot`'s predicate or a reduce's value operand can -- `feme::
  // cpu::WaveLoweringPass::lowerBroadcast`'s "any lane `WideMask` marks
  // active will do" logic (see that function's own comment) silently
  // picked an active-per-the-*whole-wave* lane that was not actually one
  // of the invocations calling this particular `Broadcast` at all
  // whenever it sat inside a divergent region narrower than the whole
  // wave (e.g. `dEQP-VK.subgroups.ballot_broadcast.compute.
  // subgroupbroadcast_nonconst_*`'s own "lane id that is only uniform
  // across active lanes" case), so `Linearize.cpp` attaches the same
  // bundle to a `Broadcast` call too.
  if (Kind == WaveCallKind::IsFirstLane || Kind == WaveCallKind::Broadcast ||
      Kind == WaveCallKind::ReadFirstLane) {
    if (auto Bundle = CI.getOperandBundle("feme.divergence.mask"))
      WideMask = Builder.CreateAnd(WideMask,
                                   getWidened(Bundle->Inputs[0], Builder),
                                   "wave.divergence.masked");
  }

  // (roadmap L7t) `subgroupAllEqual`/`WaveActiveAllEqual` is the one
  // `WaveCallKind` whose own operand may itself be a vector (`bvec2`/
  // `ivec3`/`vec4`/...), unlike every other kind's always-scalar operand
  // (`GetLaneCount`/`IsFirstLane` have none at all; every other kind's
  // `OverloadTy` is always a genuine scalar in both DXIL and SPIR-V).
  // `getWidened` only ever builds a flat `<W x T>` for a scalar `T` -- a
  // vector-typed operand needs `getVectorComponents`' own per-component
  // decomposition instead (see that function's comment; `getWidened`
  // itself asserts if handed a vector-typed value directly), one
  // component-wise `feme.cpu.wave.all_equal` reduction per component,
  // ANDed together into the single scalar `i1` result GLSL/HLSL's own
  // `subgroupAllEqual`/`WaveActiveAllEqual` always returns regardless of
  // its operand's own arity -- "equal" means every component matches,
  // exactly like GLSL's `subgroupAllEqual` spec text ("value is equal for
  // all active invocations in the group"), checked component-wise. Found
  // reducing a real `dEQP-VK.subgroups.vote.compute.subgroupallequal_bvec2`
  // failure (`subgroupAllEqual(bvec2(subgroupElect()))`, a genuinely
  // per-lane-divergent vector operand) down to its exact IR shape.
  //
  // Unlike every other `WaveCallKind`, this one's own *result* type is not
  // fixed either: `int_spv_wave_all_equal`/`int_dx_wave_all_equal`'s
  // `LLVMScalarOrSameVectorWidth<0, llvm_i1_ty>` definition means `CI`
  // itself is `<N x i1>`-typed here (matching its own vector operand's `N`
  // -- see `AllEqualConversionPattern`'s own comment in
  // SPIRVToLLVMPatterns.cpp for why: `spirv.GroupNonUniformAllEqualOp`'s
  // result is always a scalar `SPIRV_Bool` even for a vector `Value`, so
  // that pattern calls this intrinsic to get the per-component `<N x i1>`
  // first, then folds it down with a *separate* `llvm.vector.reduce.and`
  // call it emits alongside -- a call this pass already widens correctly
  // via `widenVectorReduce`, transparently over either a genuinely
  // divergent or a uniform operand). So `CI`'s own replacement here must
  // stay a genuine `<N x i1>` -- one scalar `i1` "all lanes agree on this
  // component" result per component (each already collapsed the wave-lane
  // axis via its own `createWaveCall`), reassembled via an ordinary
  // `insertelement` chain, *not* ANDed together here: that AND is the
  // separate `llvm.vector.reduce.and` call's own job, immediately
  // downstream in the IR `AllEqualConversionPattern` always emits.
  if (Kind == WaveCallKind::AllEqual && CI.getType()->isVectorTy()) {
    SmallVector<Value *, 4> Components =
        getVectorComponents(CI.getArgOperand(0), Builder);
    Value *Result = PoisonValue::get(CI.getType());
    for (auto [Idx, Component] : llvm::enumerate(Components)) {
      CallInst *ComponentCall =
          createWaveCall(Builder, Kind, WaveSize, WideMask, Component,
                         /*WideLaneIndex=*/nullptr, CI.getName());
      Result = Builder.CreateInsertElement(Result, ComponentCall,
                                           Builder.getInt32(Idx));
    }
    Result->takeName(&CI);
    CI.replaceAllUsesWith(Result);
    ToErase.push_back(&CI);
    return;
  }

  // (Roadmap L89d) The `ReadLane` counterpart of the `AllEqual` branch
  // above, and the only other `WaveCallKind` whose operand may be a
  // vector: `RotateConversionPattern` (SPIRVToLLVMPatterns.cpp) converts
  // `spirv.GroupNonUniformRotateKHR` directly to `llvm.spv.wave.readlane`
  // at the SPIR-V op's own result type, so a `bvec2`/`ivec3`/`vec4`
  // `subgroupClusteredRotate`/`subgroupShuffle` arrives here as a genuine
  // `<N x T>` gather. A gather is independent per component -- every
  // component of output lane `L` reads the same source lane `I[L]` -- so
  // this decomposes into `N` separate `feme.cpu.wave.readlane` calls, one
  // per `<W x elemT>` component, all sharing this call's single widened
  // lane index, rather than one illegal `<W x <N x T>>` call.
  //
  // Unlike `AllEqual`, whose per-component results are always scalar `i1`s
  // that reassemble into an ordinary `<N x i1>` vector, a gather's result
  // is only uniform when this specific call is (see the `ResultDivergent`
  // comment below): a divergent one stays decomposed as `N` wide
  // components for its downstream users, exactly like any other divergent
  // vector producer, while a uniform one narrows each component back to
  // its lane 0 and rebuilds the scalar `<N x T>` vector `CI`'s existing
  // users expect.
  if (Kind == WaveCallKind::ReadLane && CI.getType()->isVectorTy()) {
    SmallVector<Value *, 4> Components =
        getVectorComponents(CI.getArgOperand(0), Builder);
    Value *WideIndex = getWidened(CI.getArgOperand(1), Builder);

    SmallVector<Value *, 4> WideResults;
    for (Value *Component : Components)
      WideResults.push_back(createWaveCall(Builder, Kind, WaveSize, WideMask,
                                           Component, WideIndex, CI.getName()));

    if (UI.isDivergentAtDef(&CI)) {
      WidenedVectorComponents[&CI] = std::move(WideResults);
    } else {
      Value *Result = PoisonValue::get(CI.getType());
      for (auto [Idx, WideResult] : llvm::enumerate(WideResults))
        Result = Builder.CreateInsertElement(
            Result, Builder.CreateExtractElement(WideResult, uint64_t{0}),
            Builder.getInt32(Idx));
      Result->takeName(&CI);
      CI.replaceAllUsesWith(Result);
    }
    ToErase.push_back(&CI);
    return;
  }

  // Read-first shares this uniform, component-wise path without a lane index.
  // (Roadmap L148) The `Broadcast` counterpart of the `ReadLane` branch
  // just above, for a vector-operand `subgroupBroadcast`/
  // `OpGroupNonUniformBroadcast` (the group's `vec2`/`vec3`/`vec4` cases).
  // Unlike `ReadLane`, `Broadcast`'s result is *unconditionally* uniform
  // (see `WaveCallKind::Broadcast`'s own comment), so there is no
  // `UI.isDivergentAtDef` check here: every component's own per-call
  // result is already the scalar `T` `createWaveCall` now builds for this
  // kind (see its `RetTy` switch), reassembled directly into the `<N x T>`
  // vector `CI`'s users expect, exactly like the `AllEqual` branch above.
  if ((Kind == WaveCallKind::Broadcast ||
       Kind == WaveCallKind::ReadFirstLane) &&
      CI.getType()->isVectorTy()) {
    SmallVector<Value *, 4> Components =
        getVectorComponents(CI.getArgOperand(0), Builder);
    Value *WideIndex = Kind == WaveCallKind::Broadcast
                           ? getWidened(CI.getArgOperand(1), Builder)
                           : nullptr;

    Value *Result = PoisonValue::get(CI.getType());
    for (auto [Idx, Component] : llvm::enumerate(Components)) {
      CallInst *ComponentCall = createWaveCall(
          Builder, Kind, WaveSize, WideMask, Component, WideIndex, CI.getName());
      Result = Builder.CreateInsertElement(Result, ComponentCall,
                                           Builder.getInt32(Idx));
    }
    Result->takeName(&CI);
    CI.replaceAllUsesWith(Result);
    ToErase.push_back(&CI);
    return;
  }

  // (roadmap H124a) The reduce-kind counterpart of `AllEqual`/`ReadLane`
  // above: `GroupNonUniformReducePattern` (SPIRVToLLVMPatterns.cpp) hands
  // a vector operand straight to its matching `llvm.spv.wave.reduce.*`/
  // `llvm.spv.wave.product` intrinsic unscalarized (every one is
  // `llvm_any_ty`-overloaded), so a `bvec2`-`bvec4`-shaped
  // `WaveActiveSum`/`Max`/`BitAnd`/... arrives here as a genuine
  // vector-operand call. Unlike a gather, a reduction is independent per
  // component in the opposite sense -- each output component reduces only
  // its own component across every active lane, not a cross-component
  // read -- so this decomposes into `N` separate per-component reduce
  // calls, reassembled into the single, always-uniform `<N x T>` result
  // `isVectorOperandReduceKind`'s own comment explains every one of these
  // nine kinds always produces (no `UI.isDivergentAtDef` check needed,
  // unlike `ReadLane`).
  if (isVectorOperandReduceKind(Kind) && CI.getType()->isVectorTy()) {
    SmallVector<Value *, 4> Components =
        getVectorComponents(CI.getArgOperand(0), Builder);
    Value *Result = PoisonValue::get(CI.getType());
    for (auto [Idx, Component] : llvm::enumerate(Components)) {
      CallInst *ComponentCall =
          createWaveCall(Builder, Kind, WaveSize, WideMask, Component,
                         /*WideLaneIndex=*/nullptr, CI.getName());
      Result = Builder.CreateInsertElement(Result, ComponentCall,
                                           Builder.getInt32(Idx));
    }
    Result->takeName(&CI);
    CI.replaceAllUsesWith(Result);
    ToErase.push_back(&CI);
    return;
  }

  // (roadmap H127) The prefix-scan counterpart of the reduce-kind branch
  // just above: `GroupNonUniformScanPattern` (SPIRVToLLVMPatterns.cpp,
  // H126) hands a vector operand straight to its matching `llvm.spv.
  // wave.prefix.sum`/`.product` intrinsic unscalarized, so a
  // `int4`/`uint4`/`float4`-shaped `WavePrefixSum`/`WavePrefixProduct`
  // arrives here as a genuine vector-operand call. Unlike a reduce (whose
  // per-component result is a single uniform scalar, insertable directly
  // into the result vector), each component's own prefix scan is itself a
  // genuine per-lane `<W x T>` value (see `isVectorOperandPrefixScanKind`'s
  // own comment) -- there is no single uniform `<N x T>` value to
  // reassemble here, so (exactly like `ReadLane`'s own always-divergent
  // sibling case above) this leaves the `N` wide per-component results
  // decomposed in `WidenedVectorComponents` for `CI`'s own users to
  // consume piecewise, rather than ever attempting to narrow or
  // reassemble a scalar-typed `CI` replacement.
  if (isVectorOperandPrefixScanKind(Kind) && CI.getType()->isVectorTy()) {
    SmallVector<Value *, 4> Components =
        getVectorComponents(CI.getArgOperand(0), Builder);
    SmallVector<Value *, 4> WideResults;
    for (Value *Component : Components)
      WideResults.push_back(createWaveCall(Builder, Kind, WaveSize, WideMask,
                                           Component,
                                           /*WideLaneIndex=*/nullptr,
                                           CI.getName()));
    WidenedVectorComponents[&CI] = std::move(WideResults);
    ToErase.push_back(&CI);
    return;
  }

  Value *WideOperand = nullptr;
  if (Kind != WaveCallKind::GetLaneCount && Kind != WaveCallKind::IsFirstLane)
    WideOperand = getWidened(CI.getArgOperand(0), Builder);
  Value *WideLaneIndex = nullptr;
  if (Kind == WaveCallKind::ReadLane || Kind == WaveCallKind::Broadcast)
    WideLaneIndex = getWidened(CI.getArgOperand(1), Builder);

  CallInst *NewCall = createWaveCall(Builder, Kind, WaveSize, WideMask,
                                     WideOperand, WideLaneIndex, CI.getName());

  // `WaveCallKind::Ballot`'s own `createWaveCall` result is always DXIL's
  // fixed `{i32, i32, i32, i32}` ballot ABI (see that switch case's own
  // comment), which matches `CI`'s type exactly for a DXIL-origin
  // `WaveActiveBallot` call, but not for a SPIR-V-origin
  // `spirv.GroupNonUniformBallot` one (raised as
  // `Intrinsic::spv_subgroup_ballot`, see `classifyWaveCall` above):
  // `int_spv_subgroup_ballot`'s own result type is a `<4 x i32>` vector
  // instead (`BallotConversionPattern`'s own comment in
  // `SPIRVToLLVMPatterns.cpp` explains why the two frontends' ballot
  // results differ in packaging despite encoding the identical 128-bit
  // mask), so `CI`'s own users still expect that vector shape here. A
  // plain `CI.replaceAllUsesWith(NewCall)` would fail LLVM's own
  // same-type RAUW requirement in that case, so this repackages the
  // struct's four words into the vector shape `CI` itself already has
  // before replacing it, rather than falling through to the generic
  // `else` branch below.
  if (Kind == WaveCallKind::Ballot && CI.getType() != NewCall->getType()) {
    assert(CI.getType()->isVectorTy() &&
           "unexpected non-DXIL, non-SPIR-V Ballot result type");
    Value *Vec = PoisonValue::get(CI.getType());
    for (unsigned I = 0; I != 4; ++I) {
      Value *Word = Builder.CreateExtractValue(NewCall, I);
      Vec = Builder.CreateInsertElement(Vec, Word, Builder.getInt32(I));
    }
    Vec->takeName(&CI);
    CI.replaceAllUsesWith(Vec);
    ToErase.push_back(&CI);
    return;
  }

  // A divergent result (`IsFirstLane`/`PrefixBitCount`/`PrefixSum`/
  // `PrefixProduct`, see `isDivergentWaveCallResult`) is itself widened,
  // exactly like a builtin or resource-call result; a uniform one stands
  // in directly for the old scalar call the same way `widenMaskAny` RAUWs
  // its reduction.
  //
  // `ReadLane` is neither unconditionally: unlike the other rows in that
  // table, its actual divergence depends on its specific operands (its
  // lane index need not be uniform, see `WaveCallKind::ReadLane`'s
  // comment), so `feme::cpu::WaveTTIImpl` leaves it at the generic
  // operand-divergence rule rather than a fixed classification -- this
  // call's own `UI.isDivergentAtDef` result is what actually decides,
  // not a static per-`Kind` table entry. `createWaveCall` always builds a
  // genuinely wide `<W x T>` result for `ReadLane` (the lowering needs
  // that shape regardless), so the uniform case still needs one lane
  // extracted back to the scalar type `CI`'s existing (uniform) users
  // expect.
  //
  // `Broadcast` needs none of that special-casing: unlike `ReadLane`, its
  // index is always spec-guaranteed uniform (see its own enumerator
  // comment), so `isDivergentWaveCallResult` already always answers
  // `false` for it, and `createWaveCall` already builds its scalar `T`
  // result directly (not the wide `<W x T>` shape `ReadLane` needs) -- it
  // falls straight through to the plain `CI.replaceAllUsesWith(NewCall)`
  // branch below with no extraction step.
  bool ResultDivergent = Kind == WaveCallKind::ReadLane
                             ? UI.isDivergentAtDef(&CI)
                             : isDivergentWaveCallResult(Kind);
  if (ResultDivergent) {
    Widened[&CI] = NewCall;
  } else if (Kind == WaveCallKind::ReadLane) {
    Value *Scalar = Builder.CreateExtractElement(NewCall, uint64_t{0});
    Scalar->takeName(&CI);
    CI.replaceAllUsesWith(Scalar);
  } else {
    CI.replaceAllUsesWith(NewCall);
  }
  ToErase.push_back(&CI);
}

void FunctionWidener::widenStageOp(CallInst &CI, feme::StageOpKind Kind,
                                   IRBuilder<> &Builder) {
  assert(Kind != feme::StageOpKind::Discard &&
         Kind != feme::StageOpKind::Demote &&
         Kind != feme::StageOpKind::OutputStore &&
         Kind != feme::StageOpKind::NumStageOpKinds &&
         "unexpected stage op for widenStageOp");

  Module *M = NewF->getParent();
  SmallVector<Value *, 8> WideArgs;
  SmallVector<Type *, 8> WideArgTys;
  bool FirstOperandIsElementID =
      Kind == feme::StageOpKind::InputLoad ||
      Kind == feme::StageOpKind::OutputLoad ||
      Kind == feme::StageOpKind::InterpolateAtCentroid ||
      Kind == feme::StageOpKind::InterpolateAtSample ||
      Kind == feme::StageOpKind::InterpolateAtOffset;
  // (Roadmap L49) Not literally an `ElementID`, and unlike
  // `FirstOperandIsElementID`'s own operands above: `TaskPayloadLoad`'s
  // `offset` (see `StageOpKind::TaskPayloadLoad`'s comment) *used* to be
  // always a compile-time constant byte offset, identical for every lane,
  // but roadmap L47's `CanonicalizeStagePass` fix now also recognizes a
  // genuinely dynamic (per-invocation) payload index -- so, unlike a real
  // `ElementID` (always an IR `Constant`, spec-guaranteed identical for
  // every invocation), keep operand 0 scalar only when it really is a
  // `Constant` (safe to reference unchanged from this new, widened
  // function); a non-`Constant` `Value` from the *old* function is not
  // even a valid reference here at all, and must be widened into a real
  // per-lane `<W x i32>` vector like any other divergent operand instead
  // (mirroring `widenMaskedTaskPayloadStore`'s own identical treatment of
  // its own `Offset` operand).
  bool FirstOperandIsConstantTaskPayloadOffset =
      Kind == feme::StageOpKind::TaskPayloadLoad &&
      isa<Constant>(CI.getArgOperand(0));
  // `SubpassLoad`'s `component` operand (1) is always a compile-time
  // constant (the read's component selector), exactly like `InputLoad`'s
  // element ID above, so it stays scalar. Its `attachment_index` operand
  // (0) is usually a constant baked from the shader's own
  // `InputAttachmentIndex` decoration, but a dynamically (possibly
  // `NonUniform`-ly) indexed `subpassInput` array adds a runtime array
  // index to it (`SubpassLoadPattern`, SPIRVToLLVMPatterns.cpp) -- so it
  // stays scalar only while it is wave-uniform (not in `Widened`), and is
  // otherwise passed as its per-lane `<W x i32>` vector, which
  // `lowerFragmentSubpassLoad` (FragmentWrapper.cpp) reads lane by lane
  // (`extractLaneOrScalar`). Its third operand, `sample` (roadmap
  // F8c), is an ordinary value-like operand -- `SubpassLoadPattern`
  // (SPIRVToLLVMPatterns.cpp) synthesizes a constant `0` for the common
  // implicit-sample case, but a real `OpImageRead` `Sample` image operand
  // can be a genuinely divergent per-lane value -- so it is widened like
  // any other operand rather than forced scalar. Its fourth operand (ENV6(b)
  // (1)), present only once `SPIRVResourceLowering.cpp`'s
  // `getOrInsertResolvedSubpassLoadFunc` has already replaced the original
  // handle-typed call with the resolved-image-heap-index one (this pass
  // always runs after that resolution, so the handle-typed shape with its
  // non-numeric `target("spirv.Image", ...)` operand is never observed
  // here), is the resolved image-heap slot index -- treated exactly like
  // `attachment_index`: scalar while wave-uniform, per-lane once a
  // divergent array index feeds it.
  bool IsSubpassLoad = Kind == feme::StageOpKind::SubpassLoad;
  auto KeepOperandScalar = [&](unsigned I) {
    if (IsSubpassLoad)
      return I == 1 ||
             ((I == 0 || I == 3) && !Widened.contains(CI.getArgOperand(I)));
    return I == 0 &&
           (FirstOperandIsElementID || FirstOperandIsConstantTaskPayloadOffset);
  };

  // (Roadmap H171) `Derivative{X,Y}{Fine,Coarse}`/`QuadRead` are the only
  // `StageOpKind`s whose result may itself be a whole GLSL/HLSL vector
  // (e.g. `dFdx(vec2 coord)`) rather than one already-scalarized component
  // -- `checkVectorDecompositionSupported` only ever accepts these two
  // kinds as a vector-typed producer (see its own comment for why the
  // others are excluded). A plain `FixedVectorType::get(CI.getType(),
  // WaveSize)` below would build an illegal `<W x <N x T>>` nested-vector
  // callee/result, so decompose into `N` independent per-component stage
  // op calls first, exactly like `widenVectorElementwise` already does
  // for ordinary arithmetic: each component's own derivative/gather is
  // fully independent of its siblings, so no cross-component addressing
  // is needed, unlike a hypothetical vector-typed `TaskPayloadLoad`. A
  // vector-typed operand (the value being derived/gathered) decomposes
  // alongside the result, one `getVectorComponents` component per call; a
  // scalar operand (e.g. `QuadRead`'s own compile-time-constant
  // direction) is shared, unchanged, by every component.
  if (auto *VecTy = dyn_cast<FixedVectorType>(CI.getType())) {
    Type *WideComponentTy =
        FixedVectorType::get(VecTy->getElementType(), WaveSize);
    SmallVector<SmallVector<Value *, 4>, 2> ArgComponents;
    for (unsigned I = 0, E = CI.arg_size(); I != E; ++I) {
      Value *Operand = CI.getArgOperand(I);
      if (KeepOperandScalar(I))
        ArgComponents.push_back({Operand});
      else if (Operand->getType()->isVectorTy())
        ArgComponents.push_back(getVectorComponents(Operand, Builder));
      else
        ArgComponents.push_back({getWidened(Operand, Builder)});
    }

    SmallVector<Value *, 4> WideResults;
    for (unsigned Idx = 0, End = VecTy->getNumElements(); Idx != End; ++Idx) {
      SmallVector<Value *, 8> ComponentArgs;
      SmallVector<Type *, 8> ComponentArgTys;
      for (const SmallVector<Value *, 4> &Entries : ArgComponents) {
        // A shared (scalar-kept or non-decomposed) operand supplies its
        // one entry unchanged to every component; a decomposed vector
        // operand supplies one distinct entry per component.
        Value *Arg = Entries.size() == 1 ? Entries[0] : Entries[Idx];
        ComponentArgs.push_back(Arg);
        ComponentArgTys.push_back(Arg->getType());
      }
      FunctionCallee ComponentCallee =
          getOrInsertStageOp(*M, Kind, WideComponentTy, ComponentArgTys);
      WideResults.push_back(
          Builder.CreateCall(ComponentCallee, ComponentArgs, CI.getName()));
    }
    WidenedVectorComponents[&CI] = std::move(WideResults);
    ToErase.push_back(&CI);
    return;
  }

  for (unsigned I = 0, E = CI.arg_size(); I != E; ++I) {
    Value *Arg = KeepOperandScalar(I) ? CI.getArgOperand(I)
                                     : getWidened(CI.getArgOperand(I), Builder);
    WideArgs.push_back(Arg);
    WideArgTys.push_back(Arg->getType());
  }
  Type *WideTy = FixedVectorType::get(CI.getType(), WaveSize);
  FunctionCallee Callee = getOrInsertStageOp(*M, Kind, WideTy, WideArgTys);
  CallInst *WideCall = Builder.CreateCall(Callee, WideArgs, CI.getName());
  Widened[&CI] = WideCall;
  ToErase.push_back(&CI);
}

void FunctionWidener::widenMaskedOutputStore(CallInst &CI,
                                             IRBuilder<> &Builder) {
  Module *M = NewF->getParent();
  Value *Element = CI.getArgOperand(0);
  Value *Row = getWidened(CI.getArgOperand(1), Builder);
  Value *Component = getWidened(CI.getArgOperand(2), Builder);
  Value *ValueArg = getWidened(CI.getArgOperand(3), Builder);
  Value *Vertex = getWidened(CI.getArgOperand(4), Builder);
  Value *Mask = Builder.CreateAnd(Env.SideEffectMask,
                                  getWidened(CI.getArgOperand(5), Builder),
                                  "stage.output.mask");
  FunctionCallee Callee = getOrInsertMaskedOutputStore(
      *M, ValueArg->getType(), Row->getType(), Component->getType(),
      Vertex->getType(), Mask->getType());
  Builder.CreateCall(Callee, {Element, Row, Component, ValueArg, Vertex, Mask});
  ToErase.push_back(&CI);
}

void FunctionWidener::widenMaskedStreamEmit(CallInst &CI,
                                            IRBuilder<> &Builder) {
  Module *M = NewF->getParent();
  Value *Stream = getWidened(CI.getArgOperand(0), Builder);
  Value *Mask = Builder.CreateAnd(Env.SideEffectMask,
                                  getWidened(CI.getArgOperand(1), Builder),
                                  "stage.stream.emit.mask");
  FunctionCallee Callee =
      getOrInsertMaskedStreamEmit(*M, Stream->getType(), Mask->getType());
  Builder.CreateCall(Callee, {Stream, Mask});
  ToErase.push_back(&CI);
}

void FunctionWidener::widenMaskedStreamCut(CallInst &CI, IRBuilder<> &Builder) {
  Module *M = NewF->getParent();
  Value *Stream = getWidened(CI.getArgOperand(0), Builder);
  Value *Mask = Builder.CreateAnd(Env.SideEffectMask,
                                  getWidened(CI.getArgOperand(1), Builder),
                                  "stage.stream.cut.mask");
  FunctionCallee Callee =
      getOrInsertMaskedStreamCut(*M, Stream->getType(), Mask->getType());
  Builder.CreateCall(Callee, {Stream, Mask});
  ToErase.push_back(&CI);
}

// (Roadmap H6c-a-b) `Offset` (operand 0) stays scalar when it is a real
// compile-time constant byte offset (the common case, identical for every
// lane of this call, unlike `widenMaskedOutputStore`'s per-lane
// `Row`/`Component`/`Vertex`) -- but (roadmap L49) `CanonicalizeStagePass`
// (roadmap L47) can also produce a genuinely dynamic (per-invocation, not
// a `Constant`) `Offset`, which must be widened into a real per-lane
// `<W x i32>` vector exactly like `Value` (operand 1) already is: a raw
// non-`Constant` `Value` from the *old* (pre-widened) function is not even
// a valid reference in this new, widened function at all.
void FunctionWidener::widenMaskedTaskPayloadStore(CallInst &CI,
                                                  IRBuilder<> &Builder) {
  Module *M = NewF->getParent();
  Value *OffsetArg = CI.getArgOperand(0);
  Value *Offset = isa<Constant>(OffsetArg) ? OffsetArg
                                           : getWidened(OffsetArg, Builder);
  Value *ValueArg = getWidened(CI.getArgOperand(1), Builder);
  Value *Mask = Builder.CreateAnd(Env.SideEffectMask,
                                  getWidened(CI.getArgOperand(2), Builder),
                                  "task.payload.store.mask");
  FunctionCallee Callee = getOrInsertMaskedTaskPayloadStore(
      *M, Offset->getType(), ValueArg->getType(), Mask->getType());
  Builder.CreateCall(Callee, {Offset, ValueArg, Mask});
  ToErase.push_back(&CI);
}

// (Roadmap L275) Mirrors `widenMaskedTaskPayloadStore` immediately above
// exactly for the `Offset`/`Value` operands, but this call has a real
// result (the value stored at `Offset` immediately before the RMW
// applied) that must be recorded in `Widened`, unlike the store's
// void one. `Op` (operand 1, the `AtomicRMWInst::BinOp`) is always a
// scalar `i32` constant, spec-guaranteed identical for every lane -- never
// widened, exactly like `widenStageOp`'s own `QuadRead`/`SubpassLoad`
// constant operands.
void FunctionWidener::widenMaskedTaskPayloadAtomicRMW(CallInst &CI,
                                                      IRBuilder<> &Builder) {
  Module *M = NewF->getParent();
  Value *OffsetArg = CI.getArgOperand(0);
  Value *Offset = isa<Constant>(OffsetArg) ? OffsetArg
                                           : getWidened(OffsetArg, Builder);
  Value *Op = CI.getArgOperand(1);
  Value *ValueArg = getWidened(CI.getArgOperand(2), Builder);
  Value *Mask = Builder.CreateAnd(Env.SideEffectMask,
                                  getWidened(CI.getArgOperand(3), Builder),
                                  "task.payload.atomicrmw.mask");
  FunctionCallee Callee = getOrInsertMaskedTaskPayloadAtomicRMW(
      *M, Offset->getType(), ValueArg->getType(), Mask->getType());
  Value *Result =
      Builder.CreateCall(Callee, {Offset, Op, ValueArg, Mask}, CI.getName());
  Widened[&CI] = Result;
  ToErase.push_back(&CI);
}

// (Roadmap L275) The compare-and-swap counterpart of
// `widenMaskedTaskPayloadAtomicRMW` immediately above, for the identical
// reason -- `Compare`/`NewValue` (operands 1/2) both widen exactly like
// `Value` does there.
void FunctionWidener::widenMaskedTaskPayloadAtomicCmpXchg(
    CallInst &CI, IRBuilder<> &Builder) {
  Module *M = NewF->getParent();
  Value *OffsetArg = CI.getArgOperand(0);
  Value *Offset = isa<Constant>(OffsetArg) ? OffsetArg
                                           : getWidened(OffsetArg, Builder);
  Value *Compare = getWidened(CI.getArgOperand(1), Builder);
  Value *NewValue = getWidened(CI.getArgOperand(2), Builder);
  Value *Mask = Builder.CreateAnd(Env.SideEffectMask,
                                  getWidened(CI.getArgOperand(3), Builder),
                                  "task.payload.cmpxchg.mask");
  FunctionCallee Callee = getOrInsertMaskedTaskPayloadAtomicCmpXchg(
      *M, Offset->getType(), Compare->getType(), Mask->getType());
  Value *Result = Builder.CreateCall(Callee, {Offset, Compare, NewValue, Mask},
                                     CI.getName());
  Widened[&CI] = Result;
  ToErase.push_back(&CI);
}

// (Roadmap H6c-a-a-i) Unlike `widenMaskedTaskPayloadStore`'s scalar
// `Offset`, both `VertexCount` and `PrimitiveCount` are genuine per-lane
// values here (see `applyStageMasks`'s own comment) and are widened
// identically -- they share `getOrInsertMaskedSetMeshOutputs`'s single
// `CountTy` parameter since `StageOpKind::SetMeshOutputs` is not
// overloaded (both operands are always `i32`, so widening always leaves
// them the same vector type).
void FunctionWidener::widenMaskedSetMeshOutputs(CallInst &CI,
                                                IRBuilder<> &Builder) {
  Module *M = NewF->getParent();
  Value *VertexCount = getWidened(CI.getArgOperand(0), Builder);
  Value *PrimitiveCount = getWidened(CI.getArgOperand(1), Builder);
  Value *Mask = Builder.CreateAnd(Env.SideEffectMask,
                                  getWidened(CI.getArgOperand(2), Builder),
                                  "set.mesh.outputs.mask");
  FunctionCallee Callee = getOrInsertMaskedSetMeshOutputs(
      *M, VertexCount->getType(), Mask->getType());
  Builder.CreateCall(Callee, {VertexCount, PrimitiveCount, Mask});
  ToErase.push_back(&CI);
}

// (Roadmap H6s) Mirrors `widenMaskedSetMeshOutputs` immediately above
// exactly, just for three genuine per-lane operands (`group_count_x/y/z`)
// instead of two -- they share `getOrInsertMaskedEmitMeshTasks`'s single
// `CountTy` parameter since `StageOpKind::EmitMeshTasks` is likewise not
// overloaded (all three operands are always `i32`).
void FunctionWidener::widenMaskedEmitMeshTasks(CallInst &CI,
                                               IRBuilder<> &Builder) {
  Module *M = NewF->getParent();
  Value *GroupCountX = getWidened(CI.getArgOperand(0), Builder);
  Value *GroupCountY = getWidened(CI.getArgOperand(1), Builder);
  Value *GroupCountZ = getWidened(CI.getArgOperand(2), Builder);
  Value *Mask = Builder.CreateAnd(Env.SideEffectMask,
                                  getWidened(CI.getArgOperand(3), Builder),
                                  "emit.mesh.tasks.mask");
  FunctionCallee Callee = getOrInsertMaskedEmitMeshTasks(
      *M, GroupCountX->getType(), Mask->getType());
  Builder.CreateCall(Callee, {GroupCountX, GroupCountY, GroupCountZ, Mask});
  ToErase.push_back(&CI);
}

void FunctionWidener::widenReturnMasks(CallInst &CI, IRBuilder<> &Builder) {
  Module *M = NewF->getParent();
  Value *Live =
      Builder.CreateAnd(Env.EntryMask, getWidened(CI.getArgOperand(0), Builder),
                        "stage.return.live");
  Value *SideEffect = Builder.CreateAnd(
      Env.SideEffectMask, getWidened(CI.getArgOperand(1), Builder),
      "stage.return.sideeffect");
  FunctionCallee Callee =
      getOrInsertReturnMasks(*M, Live->getType(), SideEffect->getType());
  Builder.CreateCall(Callee, {Live, SideEffect});
  ToErase.push_back(&CI);
}

void FunctionWidener::replaceGroupIdCall(CallInst &CI) {
  unsigned Component = static_cast<unsigned>(
      cast<ConstantInt>(CI.getArgOperand(0))->getZExtValue());
  Value *Replacement = Component == 0   ? Env.GroupIDX
                       : Component == 1 ? Env.GroupIDY
                                        : Env.GroupIDZ;
  CI.replaceAllUsesWith(Replacement);
  ToErase.push_back(&CI);
}

// Roadmap H6o: `NumWorkgroups` is uniform for this widened function, like
// `WorkgroupId`, but a genuine runtime dispatch-time value rather than a
// compile-time constant -- see `isNumWorkgroupsCall`'s comment -- so it
// substitutes directly for `Env.GroupCountX/Y/Z`, threaded through the
// wave-body interface exactly like `Env.GroupIDX/Y/Z` above.
void FunctionWidener::replaceNumWorkgroupsCall(CallInst &CI) {
  unsigned Component = static_cast<unsigned>(
      cast<ConstantInt>(CI.getArgOperand(0))->getZExtValue());
  Value *Replacement = Component == 0   ? Env.GroupCountX
                       : Component == 1 ? Env.GroupCountY
                                        : Env.GroupCountZ;
  CI.replaceAllUsesWith(Replacement);
  ToErase.push_back(&CI);
}

// Roadmap H6n: `SubgroupId` is uniform for this widened, one-wave-loop-
// iteration-per-call function -- see `isSubgroupIdCall`'s comment -- so it
// substitutes directly for `Env.WaveIndex`, exactly like `WorkgroupId`
// substitutes for `Env.GroupIDX/Y/Z` in `replaceGroupIdCall` just above.
void FunctionWidener::replaceSubgroupIdCall(CallInst &CI) {
  CI.replaceAllUsesWith(Env.WaveIndex);
  ToErase.push_back(&CI);
}

// Roadmap H6n: `NumSubgroups` folds to a compile-time constant --
// `ceil(NumThreads.x * NumThreads.y * NumThreads.z / WaveSize)`, mirroring
// `feme/docs/FeMeCPUDesign.md`'s own `group = ceil(GroupSize / W) waves`
// formula for the wave loop's own trip count -- see `isNumSubgroupsCall`'s
// comment.
void FunctionWidener::replaceNumSubgroupsCall(CallInst &CI) {
  uint64_t GroupSize = uint64_t{NumThreads[0]} * NumThreads[1] * NumThreads[2];
  uint64_t WavesPerGroup = (GroupSize + WaveSize - 1) / WaveSize;
  Value *Replacement =
      ConstantInt::get(CI.getType(), WavesPerGroup, /*IsSigned=*/false);
  CI.replaceAllUsesWith(Replacement);
  ToErase.push_back(&CI);
}

Value *FunctionWidener::validateDescriptor(Value *Index, Value *Count,
                                           unsigned Class, Value *Mask,
                                           IRBuilder<> &Builder) {
  if (!validatesDescriptors())
    return Mask;
  if (!DescriptorValidator) {
    auto *PtrTy = Builder.getPtrTy();
    auto *I32Ty = Builder.getInt32Ty();
    auto *Ty = FunctionType::get(
        Builder.getInt1Ty(), {PtrTy, I32Ty, I32Ty, I32Ty, Builder.getInt1Ty()},
        false);
    DescriptorValidator = Function::Create(
        Ty, GlobalValue::InternalLinkage, "feme.cpu.descriptor.validate",
        Builder.GetInsertBlock()->getModule());
    DescriptorValidator->addFnAttr(Attribute::NoUnwind);
    auto *Entry = BasicBlock::Create(Ctx, "entry", DescriptorValidator);
    auto *Check = BasicBlock::Create(Ctx, "check", DescriptorValidator);
    auto *Invoke = BasicBlock::Create(Ctx, "invoke", DescriptorValidator);
    auto *Failure = BasicBlock::Create(Ctx, "failure", DescriptorValidator);
    auto *Done = BasicBlock::Create(Ctx, "done", DescriptorValidator);
    Value *Guard = DescriptorValidator->getArg(0);
    Value *HeapIndex = DescriptorValidator->getArg(1);
    Value *HeapCount = DescriptorValidator->getArg(2);
    Value *HeapClass = DescriptorValidator->getArg(3);
    Value *Active = DescriptorValidator->getArg(4);
    IRBuilder<> B(Entry);
    B.CreateCondBr(
        B.CreateOr(B.CreateIsNull(Guard),
                   B.CreateOr(B.CreateNot(Active),
                              B.CreateICmpUGE(HeapIndex, HeapCount))),
        Done, Check);
    B.SetInsertPoint(Check);
    auto *GuardTy = StructType::get(Ctx, {PtrTy, PtrTy, PtrTy, PtrTy});
    Value *Validate = B.CreateLoad(PtrTy, B.CreateStructGEP(GuardTy, Guard, 3));
    B.CreateCondBr(B.CreateIsNull(Validate), Done, Invoke);
    B.SetInsertPoint(Invoke);
    Value *Context = B.CreateLoad(PtrTy, B.CreateStructGEP(GuardTy, Guard, 2));
    auto *ValidateTy = FunctionType::get(I32Ty, {PtrTy, I32Ty, I32Ty}, false);
    Value *Status =
        B.CreateCall(ValidateTy, Validate, {Context, HeapClass, HeapIndex});
    B.CreateCondBr(B.CreateICmpEQ(Status, B.getInt32(0)), Done, Failure);
    B.SetInsertPoint(Failure);
    Value *Record = B.CreateLoad(PtrTy, B.CreateStructGEP(GuardTy, Guard, 1));
    auto *RecordTy = FunctionType::get(B.getVoidTy(), {PtrTy, I32Ty}, false);
    B.CreateCall(RecordTy, Record, {Context, Status});
    B.CreateRet(B.getFalse());
    B.SetInsertPoint(Done);
    B.CreateRet(Active);
  }
  return Builder.CreateCall(
      DescriptorValidator,
      {Env.ExecutionGuard, Index, Count, Builder.getInt32(Class), Mask},
      "descriptor.active");
}

void FunctionWidener::widenResourceCall(CallInst &CI,
                                        const MatchedResourceCall &Matched,
                                        IRBuilder<> &Builder) {
  // A vector-typed stored value ("Vectors become components, not nested
  // vectors" in "Phase 4: Widening") is decomposed into one `<W x elemT>`
  // per lane component rather than a single `<W x T>` (see
  // `widenInsertElement`); it counts as divergent for this call exactly
  // when its components were, i.e. it was recorded in
  // `WidenedVectorComponents` (a uniform vector stays whole, and identical
  // for every lane, like any other uniform operand).
  bool StoredValueIsVector =
      Matched.StoredValue && Matched.StoredValue->getType()->isVectorTy();
  bool StoredValueDivergent =
      Matched.StoredValue &&
      (StoredValueIsVector ? WidenedVectorComponents.count(Matched.StoredValue)
                           : Widened.count(Matched.StoredValue));

  // A divergent governing mask (see "masked feme.cpu.resource.* call") needs
  // scalarization exactly as much as a divergent address/value operand does:
  // even if every lane that's still active would compute the same address
  // and value (as in a resource write inside a masked loop whose address
  // does not itself depend on the lane), a deactivated lane must still be
  // prevented from touching memory at all. `Matched.Comparator`
  // (`AtomicCompareExchangeTyped` only, roadmap H8w) is an ordinary scalar
  // `i32` operand exactly like `StoredValue`, just never vector-typed
  // (SPIR-V's own comparator is always a scalar), so it needs no
  // `StoredValueIsVector`-style decomposition of its own.
  bool AnyDivergent =
      Widened.count(Matched.DescriptorIndex) ||
      (Matched.Offset && Widened.count(Matched.Offset)) ||
      (Matched.PrefixOffset && Widened.count(Matched.PrefixOffset)) ||
      StoredValueDivergent || Widened.count(Matched.Mask) ||
      (Matched.Comparator && Widened.count(Matched.Comparator));
  // An `Atomic*Typed`/`Atomic*Raw` resource call's effect accumulates
  // across lanes exactly like a groupshared `atomicrmw` does (see the
  // "always scalarize an atomicrmw" comment in `widenInstruction` below,
  // and `widenGroupSharedAtomicRMW`'s own identical reasoning): running it
  // once instead of once per active lane silently undercounts, even when
  // every operand -- descriptor index, offset, stored value -- is itself
  // uniform. Unlike an idempotent uniform load/store (every lane
  // reading/writing the identical value, so one execution and `W` give the
  // same final result), this call must never take the early-return below
  // (roadmap H146: `Out[0].IncrementCounter()`, called unconditionally by
  // every lane with a compile-time-constant array index and thus fully
  // uniform by every operand's own value, was otherwise executed exactly
  // once for the whole wave instead of once per lane, undercounting the
  // final counter value by a factor of the active lane count).
  if (!AnyDivergent && !isAtomic(Matched.Kind) && !validatesDescriptors())
    return; // Every operand is uniform and this call isn't atomic: leave
             // the scalar call as-is.

  // Scalarize: call the same scalar callee once per lane, feeding it that
  // lane's extracted operand values, ANDing the wave's entry mask with this
  // call's own governing mask (a real, possibly-divergent value once
  // `feme::cpu::LinearizePass` has masked a diamond arm or a loop iteration
  // -- the constant `true` `feme::cpu::ResourceLoweringPass` otherwise
  // leaves it as costs nothing to AND in) so an inactive lane never touches
  // memory (see "masked feme.cpu.resource.* call" in "Phase 4: Widening").
  Function *Callee = CI.getCalledFunction();
  Value *WideDescriptorIndex = getWidened(Matched.DescriptorIndex, Builder);
  Value *WideOffset =
      Matched.Offset ? getWidened(Matched.Offset, Builder) : nullptr;
  Value *WidePrefixOffset = Matched.PrefixOffset
                                ? getWidened(Matched.PrefixOffset, Builder)
                                : nullptr;
  Value *WideComparator =
      Matched.Comparator ? getWidened(Matched.Comparator, Builder) : nullptr;

  Value *WideStoredValue = nullptr;
  SmallVector<Value *, 4> WideStoredComponents;
  if (Matched.StoredValue && StoredValueIsVector && StoredValueDivergent)
    WideStoredComponents = WidenedVectorComponents.lookup(Matched.StoredValue);
  else if (Matched.StoredValue && !StoredValueIsVector)
    WideStoredValue = getWidened(Matched.StoredValue, Builder);

  Value *BaseMask = Matched.StoredValue ? Env.SideEffectMask : Env.EntryMask;
  Value *LaneMaskBase = BaseMask;
  if (Matched.Mask != Builder.getTrue()) {
    Value *WideCallMask = getWidened(Matched.Mask, Builder);
    LaneMaskBase = Builder.CreateAnd(BaseMask, WideCallMask, "resource.mask");
  }

  Value *Result = nullptr;
  SmallVector<Value *, 4> LoadComponents;
  // A plain store's call type is void (no result); a load's or, since
  // roadmap H8w, an `Atomic*Typed` call's is not -- the latter carries a
  // `StoredValue` operand too (the RMW/xchg value), so `CI.getType()`
  // itself, not `!Matched.StoredValue`, is what actually distinguishes
  // "produces a result to reassemble" from "a pure side effect" (mirroring
  // `widenImageCall`'s own identical `ResultIsVoid`/`ResultIsVector` split
  // for the same reason, roadmap H8v).
  bool ResultIsVoid = CI.getType()->isVoidTy();
  bool ResultIsVector = !ResultIsVoid && CI.getType()->isVectorTy();
  if (!ResultIsVoid) {
    if (ResultIsVector) {
      // "Vectors become components, not nested vectors": a vector-typed
      // load (e.g. a typed-buffer element) is decomposed into one `<W x
      // elemT>` per component as it is scalarized below, rather than one
      // illegal `<W x <N x elemT>>` (see `checkVectorDecompositionSupported`'s
      // file comment and `widenExtractElement`, which reads these back).
      auto *VecTy = cast<FixedVectorType>(CI.getType());
      LoadComponents.assign(VecTy->getNumElements(),
                            PoisonValue::get(FixedVectorType::get(
                                VecTy->getElementType(), WaveSize)));
    } else {
      Result = PoisonValue::get(FixedVectorType::get(CI.getType(), WaveSize));
    }
  }

  for (unsigned Lane = 0; Lane != WaveSize; ++Lane) {
    Value *LaneMask = Builder.CreateExtractElement(
        LaneMaskBase, Builder.getInt32(Lane), "lane.mask");
    Value *LaneDescriptorIndex = Builder.CreateExtractElement(
        WideDescriptorIndex, Builder.getInt32(Lane), "lane.desc");
    LaneMask = validateDescriptor(LaneDescriptorIndex, CI.getArgOperand(1), 0,
                                  LaneMask, Builder);
    if (validatesDescriptors())
      LaneDescriptorIndex = Builder.CreateSelect(LaneMask, LaneDescriptorIndex,
                                                 Builder.getInt32(UINT32_MAX));
    SmallVector<Value *, 6> CallArgs;
    CallArgs.push_back(CI.getArgOperand(0)); // ResourceHeap
    CallArgs.push_back(CI.getArgOperand(1)); // ResourceHeapCount
    CallArgs.push_back(LaneDescriptorIndex);
    if (WideOffset)
      CallArgs.push_back(Builder.CreateExtractElement(
          WideOffset, Builder.getInt32(Lane), "lane.offset"));
    if (WidePrefixOffset)
      CallArgs.push_back(Builder.CreateExtractElement(
          WidePrefixOffset, Builder.getInt32(Lane), "lane.prefix"));
    if (Matched.Comparator) {
      // `AtomicCompareExchangeTyped` only (roadmap H8w): the comparator
      // operand comes ahead of the value operand (see
      // `feme::cpu::createAtomicCompareExchangeTyped`'s own argument
      // order).
      CallArgs.push_back(Builder.CreateExtractElement(
          WideComparator, Builder.getInt32(Lane), "lane.comparator"));
    }
    if (Matched.StoredValue) {
      if (StoredValueIsVector) {
        if (StoredValueDivergent) {
          Value *LaneVector = PoisonValue::get(Matched.StoredValue->getType());
          for (unsigned Component = 0,
                        NumComponents = WideStoredComponents.size();
               Component != NumComponents; ++Component) {
            Value *LaneScalar = Builder.CreateExtractElement(
                WideStoredComponents[Component], Builder.getInt32(Lane),
                "lane.value.elt");
            LaneVector = Builder.CreateInsertElement(
                LaneVector, LaneScalar, Builder.getInt32(Component));
          }
          CallArgs.push_back(LaneVector);
        } else {
          // Uniform vector: identical for every lane, so it needs no
          // per-lane extraction.
          CallArgs.push_back(Matched.StoredValue);
        }
      } else {
        CallArgs.push_back(Builder.CreateExtractElement(
            WideStoredValue, Builder.getInt32(Lane), "lane.value"));
      }
    }
    CallArgs.push_back(LaneMask);

    Value *LaneResult = Builder.CreateCall(Callee, CallArgs);
    if (ResultIsVector) {
      for (unsigned Component = 0, NumComponents = LoadComponents.size();
           Component != NumComponents; ++Component) {
        Value *LaneScalar = Builder.CreateExtractElement(
            LaneResult, Builder.getInt32(Component), "lane.result.elt");
        LoadComponents[Component] = Builder.CreateInsertElement(
            LoadComponents[Component], LaneScalar, Builder.getInt32(Lane));
      }
    } else if (Result) {
      Result = Builder.CreateInsertElement(Result, LaneResult,
                                           Builder.getInt32(Lane));
    }
  }

  if (ResultIsVector)
    WidenedVectorComponents[&CI] = std::move(LoadComponents);
  else if (Result)
    Widened[&CI] = Result;
  ToErase.push_back(&CI);
}

void FunctionWidener::widenImageCall(CallInst &CI,
                                     const MatchedImageCall &Matched,
                                     IRBuilder<> &Builder) {
  // Roadmap R30's remaining SIMD gap. A `feme.cpu.image.*` call does not
  // fit `widenResourceCall`'s fixed (heap, index, offset, [value], mask)
  // shape -- it carries two heaps, two descriptor indices and several
  // coordinate operands (see ImageCalls.h's file comment) -- but its
  // scalarization is the same shape: call the scalar helper once per lane
  // with that lane's operands, then reassemble the result.
  //
  // Every operand except the trailing mask is widened generically, so a
  // divergent coordinate, LOD, comparison reference, or descriptor index
  // is handled without this function knowing which kind of call it is; the
  // leading heap pointer/count operands are entry-point parameters and
  // therefore never divergent. Roadmap H19a: the sole exception is a
  // `feme.cpu.image.store.2d.*` call's `Texel` operand, since (unlike every
  // other operand this function widens) it is itself vector-typed and, when
  // divergent, is decomposed into per-component wide vectors
  // (`WidenedVectorComponents`) rather than a single `<W x T>`
  // (`Widened`) -- the same distinction `widenResourceCall` already makes
  // for its own vector-typed `StoredValue`.
  //
  // Roadmap L267: `QueryLevels`/`QuerySamples` (`createQueryLevels`/
  // `createQuerySamples`, `ImageCalls.cpp`) are the sole `feme.cpu.image.*`
  // kinds with *no* trailing mask operand at all (see their own
  // `MatchedImageCall::Mask` doc -- "no per-invocation side effect to
  // guard against"), so unconditionally treating the last operand as a
  // mask (`CI.arg_size() - 1`) previously misread their own last *real*
  // operand (`ImageIndex`) as the mask, silently dropping it from the
  // generic per-operand widening loop below and instead re-adding it,
  // wrongly typed `i1`, as the rebuilt scalar call's own trailing operand
  // -- producing an ill-typed call the verifier rejected outright (a real
  // `dEQP-VK.glsl.texture_functions.query.texturequerylevels.*`/
  // `texturesamples.*` repro). `Matched.Mask` itself (null for these two
  // kinds, non-null for every other) is the authoritative signal for
  // whether a trailing mask operand exists at all, rather than assuming
  // one from the call's own arity.
  bool HasMask = Matched.Mask != nullptr;
  unsigned MaskIdx = HasMask ? CI.arg_size() - 1 : CI.arg_size();
  // A mask-less query inside a flattened branch carries that region's live
  // mask as a bundle (see Linearize.cpp). Such a call is always scalarized
  // so the bundle never reaches codegen.
  Value *DivergenceMask = nullptr;
  if (auto Bundle = CI.getOperandBundle("feme.divergence.mask"))
    DivergenceMask = Bundle->Inputs[0];
  int TexelArgIdx = -1;
  if (Matched.Texel)
    for (unsigned I = 0; I != MaskIdx; ++I)
      if (CI.getArgOperand(I) == Matched.Texel) {
        TexelArgIdx = static_cast<int>(I);
        break;
      }
  bool TexelDivergent =
      Matched.Texel && WidenedVectorComponents.count(Matched.Texel);

  bool AnyDivergent = (HasMask && Widened.count(Matched.Mask) != 0) ||
                      TexelDivergent || DivergenceMask;
  for (unsigned I = 0; I != MaskIdx; ++I) {
    if (static_cast<int>(I) == TexelArgIdx)
      continue;
    AnyDivergent |= Widened.count(CI.getArgOperand(I)) != 0;
  }
  // (Roadmap H166) An image atomic's effect accumulates across lanes
  // exactly like a resource-heap atomic does (see `widenResourceCall`'s own
  // identical `isAtomic(Matched.Kind)` override, added for roadmap H146):
  // running it once instead of once per active lane silently undercounts,
  // even when every coordinate/value operand is itself uniform.
  // `InterlockedAdd(Tex2D[uint2(0, 0)], 1u)`, called unconditionally by
  // every lane with a compile-time-constant coordinate and thus fully
  // uniform by every operand's own value, was otherwise executed exactly
  // once for the whole wave instead of once per lane, undercounting by a
  // factor of the active lane count.
  if (!AnyDivergent && !Matched.AtomicValue && !validatesDescriptors())
    return; // A uniform sample/store: leave the scalar call as-is.

  SmallVector<Value *, 12> WideArgs(MaskIdx, nullptr);
  for (unsigned I = 0; I != MaskIdx; ++I) {
    if (static_cast<int>(I) == TexelArgIdx)
      continue;
    if (Widened.count(CI.getArgOperand(I)))
      WideArgs[I] = getWidened(CI.getArgOperand(I), Builder);
  }
  SmallVector<Value *, 4> WideTexelComponents;
  if (TexelDivergent)
    WideTexelComponents = WidenedVectorComponents.lookup(Matched.Texel);

  // A store's governing mask must gate the real memory side effect it
  // causes (matching `widenResourceCall`'s own `Env.SideEffectMask` choice
  // for its `StoredValue` case); a read only needs the wave's entry mask.
  // (Roadmap H8v) An atomic (`AtomicValue` non-null) is likewise a real
  // memory side effect -- an inactive/helper lane must never perform one
  // -- so it needs `SideEffectMask` too, exactly like a store's `Texel`.
  Value *LaneMaskBase = (Matched.Texel || Matched.AtomicValue)
                           ? Env.SideEffectMask
                           : Env.EntryMask;
  if (HasMask && Matched.Mask != Builder.getTrue())
    LaneMaskBase = Builder.CreateAnd(
        LaneMaskBase, getWidened(Matched.Mask, Builder), "image.mask");
  if (DivergenceMask)
    LaneMaskBase =
        Builder.CreateAnd(LaneMaskBase, getWidened(DivergenceMask, Builder),
                          "image.divergence.masked");

  Function *Callee = CI.getCalledFunction();
  Value *Result = nullptr;
  SmallVector<Value *, 4> LoadComponents;
  bool ResultIsVoid = CI.getType()->isVoidTy();
  bool ResultIsVector = !ResultIsVoid && CI.getType()->isVectorTy();
  if (ResultIsVector) {
    auto *VecTy = cast<FixedVectorType>(CI.getType());
    LoadComponents.assign(VecTy->getNumElements(),
                          PoisonValue::get(FixedVectorType::get(
                              VecTy->getElementType(), WaveSize)));
  } else if (!ResultIsVoid) {
    Result = PoisonValue::get(FixedVectorType::get(CI.getType(), WaveSize));
  }

  for (unsigned Lane = 0; Lane != WaveSize; ++Lane) {
    SmallVector<Value *, 12> CallArgs;
    unsigned ImageIndexArg = Matched.SamplerIndex ? 4 : 2;
    for (unsigned I = 0; I != MaskIdx; ++I) {
      if (static_cast<int>(I) == TexelArgIdx) {
        if (!TexelDivergent) {
          // A uniform stored texel is identical for every lane, so it
          // needs no per-lane extraction.
          CallArgs.push_back(Matched.Texel);
          continue;
        }
        Value *LaneVector = PoisonValue::get(Matched.Texel->getType());
        for (unsigned Component = 0,
                      NumComponents = WideTexelComponents.size();
             Component != NumComponents; ++Component) {
          Value *LaneScalar = Builder.CreateExtractElement(
              WideTexelComponents[Component], Builder.getInt32(Lane),
              "lane.texel.elt");
          LaneVector = Builder.CreateInsertElement(
              LaneVector, LaneScalar, Builder.getInt32(Component));
        }
        CallArgs.push_back(LaneVector);
        continue;
      }
      CallArgs.push_back(WideArgs[I] ? Builder.CreateExtractElement(
                                           WideArgs[I], Builder.getInt32(Lane),
                                           "lane.image.arg")
                                     : CI.getArgOperand(I));
    }
    Value *LaneMask = Builder.CreateExtractElement(
        LaneMaskBase, Builder.getInt32(Lane), "lane.mask");
    assert(CI.getArgOperand(ImageIndexArg) == Matched.ImageIndex &&
           "matched image call must have a canonical index operand");
    LaneMask =
        validateDescriptor(CallArgs[ImageIndexArg], Matched.Env.ImageHeapCount,
                           1, LaneMask, Builder);
    if (Matched.SamplerIndex && validatesDescriptors()) {
      LaneMask = Builder.CreateAnd(
          LaneMask, Builder.CreateICmpULT(CallArgs[ImageIndexArg],
                                          Matched.Env.ImageHeapCount));
      LaneMask = validateDescriptor(CallArgs[5], Matched.Env.SamplerHeapCount,
                                    2, LaneMask, Builder);
    }
    if (HasMask)
      CallArgs.push_back(LaneMask);
    if (validatesDescriptors())
      CallArgs[ImageIndexArg] = Builder.CreateSelect(
          LaneMask, CallArgs[ImageIndexArg], Builder.getInt32(UINT32_MAX));

    Value *LaneResult = Builder.CreateCall(Callee, CallArgs);
    if (ResultIsVoid)
      continue;
    if (!ResultIsVector) {
      Result = Builder.CreateInsertElement(Result, LaneResult,
                                           Builder.getInt32(Lane));
      continue;
    }
    for (unsigned Component = 0, NumComponents = LoadComponents.size();
         Component != NumComponents; ++Component) {
      Value *LaneScalar = Builder.CreateExtractElement(
          LaneResult, Builder.getInt32(Component), "lane.result.elt");
      LoadComponents[Component] = Builder.CreateInsertElement(
          LoadComponents[Component], LaneScalar, Builder.getInt32(Lane));
    }
  }

  if (ResultIsVector)
    WidenedVectorComponents[&CI] = std::move(LoadComponents);
  else if (Result)
    Widened[&CI] = Result;
  ToErase.push_back(&CI);
}

void FunctionWidener::widenRayQueryCall(CallInst &CI, RayQueryOp Op,
                                        IRBuilder<> &Builder) {
  // A lowered inline ray-query call (`feme::cpu::RayLoweringPass`) is
  // always scalarized: every lane owns its own query state slot, so even a
  // fully uniform call must run once per active lane against that lane's
  // own slot. Operands are (Ctx, State, Q, <op operands>, i1 Active); Ctx
  // and State are entry-point values and so never divergent.
  unsigned MaskIdx = CI.arg_size() - 1;
  Value *Ctx = CI.getArgOperand(0);
  Value *State = CI.getArgOperand(1);
  SmallVector<Value *, 12> WideArgs(MaskIdx, nullptr);
  for (unsigned I = 2; I != MaskIdx; ++I)
    if (Widened.count(CI.getArgOperand(I)))
      WideArgs[I] = getWidened(CI.getArgOperand(I), Builder);
  Value *Mask = CI.getArgOperand(MaskIdx);
  Value *LaneMaskBase = Env.EntryMask;
  if (Mask != Builder.getTrue())
    LaneMaskBase = Builder.CreateAnd(LaneMaskBase, getWidened(Mask, Builder),
                                     "ray.query.mask");

  Value *Result = nullptr;
  if (!CI.getType()->isVoidTy())
    Result = PoisonValue::get(FixedVectorType::get(CI.getType(), WaveSize));
  for (unsigned Lane = 0; Lane != WaveSize; ++Lane) {
    auto laneArg = [&](unsigned I) -> Value * {
      return WideArgs[I] ? Builder.CreateExtractElement(WideArgs[I],
                                                        Builder.getInt32(Lane),
                                                        "lane.ray.arg")
                         : CI.getArgOperand(I);
    };
    SmallVector<Value *, 12> OpArgs;
    for (unsigned I = 3; I != MaskIdx; ++I)
      OpArgs.push_back(laneArg(I));
    Value *Slot =
        emitRayQueryStatePtr(Builder, State, laneArg(2), WaveSize, Lane);
    Value *LaneMask = Builder.CreateExtractElement(
        LaneMaskBase, Builder.getInt32(Lane), "lane.mask");
    Value *LaneResult =
        emitRayQueryHostCall(Builder, Op, Ctx, Slot, LaneMask, OpArgs);
    if (Result)
      Result = Builder.CreateInsertElement(Result, LaneResult,
                                           Builder.getInt32(Lane));
  }
  if (Result)
    Widened[&CI] = Result;
  ToErase.push_back(&CI);
}

void FunctionWidener::widenLinAlgCall(CallInst &CI, StringRef Op,
                                      IRBuilder<> &Builder) {
  // A lowered `feme.cpu.linalg.*` call (`feme::cpu::LinAlgLoweringPass`)
  // becomes one runtime call for the whole wave: every per-lane `i32`
  // operand is spilled to a `[W x i32]` buffer, a `<K x i32>` operand to a
  // component-major `[K*W x i32]` buffer, and the result is read back the
  // same way. Pointer and `i64` operands (matrix storage, groupshared and
  // descriptor-heap bases) are wave-invariant and passed through.
  IRBuilder<> EntryB(&*NewF->getEntryBlock().getFirstInsertionPt());
  Type *I32 = Builder.getInt32Ty();
  auto spillVector = [&](unsigned K, const Twine &Name) {
    AllocaInst *A =
        EntryB.CreateAlloca(ArrayType::get(I32, K * WaveSize), nullptr, Name);
    A->setAlignment(Align(16));
    return A;
  };
  auto componentPtr = [&](AllocaInst *A, unsigned K) {
    return Builder.CreateConstInBoundsGEP1_32(I32, A, K * WaveSize);
  };

  unsigned MaskIdx = CI.arg_size() - 1;
  SmallVector<Value *, 12> Args;
  AllocaInst *Out = nullptr;
  unsigned OutK = 0;
  if (!CI.getType()->isVoidTy()) {
    auto *VT = dyn_cast<FixedVectorType>(CI.getType());
    OutK = VT ? VT->getNumElements() : 1;
    Out = spillVector(OutK, "linalg.out");
    Args.push_back(Out);
  }
  for (unsigned I = 0; I != MaskIdx; ++I) {
    Value *A = CI.getArgOperand(I);
    Type *T = A->getType();
    if (T->isPointerTy() || T->isIntegerTy(64)) {
      if (Widened.count(A)) {
        Ctx.emitError("feme-cpu-simdize: function '" + NewF->getName() +
                      "' passes a per-lane matrix, groupshared or "
                      "descriptor-heap base to '" +
                      CI.getCalledFunction()->getName() +
                      "'; it must be wave-invariant");
        HadError = true;
        return;
      }
      Args.push_back(A);
      continue;
    }
    if (auto *VT = dyn_cast<FixedVectorType>(T)) {
      SmallVector<Value *, 4> Comps = getVectorComponents(A, Builder);
      AllocaInst *Spill = spillVector(VT->getNumElements(), "linalg.arg");
      for (unsigned K = 0, E = Comps.size(); K != E; ++K)
        Builder.CreateAlignedStore(Comps[K], componentPtr(Spill, K), Align(4));
      Args.push_back(Spill);
      continue;
    }
    AllocaInst *Spill = spillVector(1, "linalg.arg");
    Builder.CreateAlignedStore(getWidened(A, Builder), Spill, Align(4));
    Args.push_back(Spill);
  }

  Value *Mask = isLinAlgSideEffectOp(Op) ? Env.SideEffectMask : Env.EntryMask;
  Value *CallMask = CI.getArgOperand(MaskIdx);
  if (CallMask != Builder.getTrue())
    Mask =
        Builder.CreateAnd(Mask, getWidened(CallMask, Builder), "linalg.mask");
  AllocaInst *MaskSpill = spillVector(1, "linalg.mask");
  Builder.CreateAlignedStore(
      Builder.CreateZExt(Mask, FixedVectorType::get(I32, WaveSize)), MaskSpill,
      Align(4));
  Args.push_back(MaskSpill);
  Args.push_back(Builder.getInt32(WaveSize));
  Builder.CreateCall(getLinAlgRuntimeCallee(CI), Args);

  if (Out) {
    auto *WideTy = FixedVectorType::get(I32, WaveSize);
    if (CI.getType()->isVectorTy()) {
      SmallVector<Value *, 4> Comps;
      for (unsigned K = 0; K != OutK; ++K)
        Comps.push_back(
            Builder.CreateAlignedLoad(WideTy, componentPtr(Out, K), Align(4),
                                      CI.getName() + ".c" + Twine(K)));
      WidenedVectorComponents[&CI] = std::move(Comps);
    } else {
      Widened[&CI] =
          Builder.CreateAlignedLoad(WideTy, Out, Align(4), CI.getName());
    }
  }
  ToErase.push_back(&CI);
}

Value *FunctionWidener::getAnyActive(Value *Mask, IRBuilderBase &Builder) {
  if (!isDivergent(Mask))
    return Mask;
  return Builder.CreateOrReduce(
      Builder.CreateAnd(Env.EntryMask, getWidened(Mask, Builder), "any.mask"));
}

bool FunctionWidener::widenCoopMatCall(CallInst &CI, IRBuilder<> &Builder) {
  // A cooperative matrix is one wave-uniform `<R*C x T>` vector; element
  // `i` of lane `l` is vector index `i * WaveSize + l` (see "Cooperative
  // matrices" in feme/docs/FeMeVulkanDesign.md). The matrix operand is
  // always uniform, the element index normally is (it may still be widened
  // if not). Cooperative-matrix operations require every invocation of the
  // subgroup to be active, so no mask is consulted.
  Function *Callee = CI.getCalledFunction();
  if (!Callee)
    return false;
  StringRef Name = Callee->getName();
  // A cooperative-matrix variable (`feme.coopmat.var`) is one subgroup-shared
  // allocation. A whole-matrix masked access to it is uniform: load it
  // unconditionally (an `alloca` is always dereferenceable) and store only if
  // any lane is active.
  if (Name == "feme.coopmat.var") {
    CoopMatVars.push_back(&CI);
    return true;
  }
  if (std::optional<MatchedMaskedMemOp> Matched = matchMaskedLoad(CI);
      Matched && isCoopMatVariablePointer(Matched->Ptr)) {
    LoadInst *Load = Builder.CreateAlignedLoad(CI.getType(), Matched->Ptr,
                                               MaybeAlign(Matched->Align));
    Load->takeName(&CI);
    CI.replaceAllUsesWith(Load);
    UniformReplacements.insert(Load);
    ToErase.push_back(&CI);
    return true;
  }
  if (std::optional<MatchedMaskedMemOp> Matched = matchMaskedStore(CI);
      Matched && isCoopMatVariablePointer(Matched->Ptr)) {
    if (isDivergent(Matched->ValueOperand)) {
      Ctx.emitError("feme-cpu-simdize: function '" + NewF->getName() +
                    "' stores a divergent value to a cooperative-matrix "
                    "variable");
      HadError = true;
      return true;
    }
    Type *ValTy = Matched->ValueOperand->getType();
    Value *Old = Builder.CreateAlignedLoad(ValTy, Matched->Ptr,
                                           MaybeAlign(Matched->Align));
    Builder.CreateAlignedStore(
        Builder.CreateSelect(getAnyActive(Matched->Mask, Builder),
                             Matched->ValueOperand, Old),
        Matched->Ptr, MaybeAlign(Matched->Align));
    ToErase.push_back(&CI);
    return true;
  }
  // A whole-matrix load or store (see `CoopMatLoadPattern` in
  // feme/lib/Conversion/SPIRVToLLVM/CooperativeMatrix.cpp): one
  // `feme.cpu.rt.coopmat.copy` of every element, performed if any lane is
  // active.
  if (bool IsLoad = Name.starts_with("feme.coopmat.load.");
      IsLoad || Name.starts_with("feme.coopmat.store.")) {
    unsigned PtrIdx = IsLoad ? 0 : 1;
    Value *MaskArg = CI.getArgOperand(CI.arg_size() - 1);
    if (!IsLoad && isDivergent(CI.getArgOperand(0))) {
      Ctx.emitError("feme-cpu-simdize: function '" + NewF->getName() +
                    "' stores a divergent cooperative matrix");
      HadError = true;
      return true;
    }
    // SPIR-V requires the pointer and stride to be the same for every
    // invocation in the scope, but uniformity analysis may not prove it (for
    // example a push constant read under a divergent mask, whose masked-off
    // lanes see the passthru). Use the first active lane's value.
    Value *FirstLane = nullptr;
    auto Uniformize = [&](Value *V) -> Value * {
      if (!isDivergent(V))
        return V;
      if (!FirstLane) {
        Type *MaskIntTy = Builder.getIntNTy(WaveSize);
        Value *Bits = Builder.CreateBitCast(
            isDivergent(MaskArg)
                ? Builder.CreateAnd(Env.EntryMask, getWidened(MaskArg, Builder))
                : Env.EntryMask,
            MaskIntTy);
        // No active lane yields `WaveSize`; the access is then masked off,
        // so wrap to lane 0 just to stay in bounds.
        FirstLane =
            Builder.CreateAnd(Builder.CreateBinaryIntrinsic(
                                  Intrinsic::cttz, Bits, Builder.getFalse()),
                              ConstantInt::get(MaskIntTy, WaveSize - 1));
      }
      return Builder.CreateExtractElement(getWidened(V, Builder), FirstLane);
    };
    Value *Base = Uniformize(CI.getArgOperand(PtrIdx));
    Value *StrideBytes = Uniformize(CI.getArgOperand(PtrIdx + 1));
    auto ConstArg = [&](unsigned Idx) {
      return cast<ConstantInt>(CI.getArgOperand(Idx))->getZExtValue();
    };
    unsigned Rows = ConstArg(PtrIdx + 2), Cols = ConstArg(PtrIdx + 3);
    bool ColMajor = ConstArg(PtrIdx + 4) != 0;
    auto *VecTy = cast<FixedVectorType>(
        IsLoad ? CI.getType() : CI.getArgOperand(0)->getType());
    Type *ElemTy = VecTy->getElementType();
    uint64_t ElemSize =
        CI.getModule()->getDataLayout().getTypeStoreSize(ElemTy);
    // The copy is a runtime helper over a packed row-major stack buffer
    // rather than a masked gather or scatter: X86 instruction selection of
    // those takes seconds for a 1024-element vector and does not finish for
    // a 768-element one.
    IRBuilder<> EntryBuilder(&*NewF->getEntryBlock().getFirstInsertionPt());
    AllocaInst *Packed = EntryBuilder.CreateAlloca(
        ElemTy, EntryBuilder.getInt32(VecTy->getNumElements()),
        "coopmat.packed");
    Packed->setAlignment(Align(ElemSize));
    Value *Active = getAnyActive(CI.getArgOperand(CI.arg_size() - 1), Builder);
    if (!IsLoad)
      Builder.CreateAlignedStore(CI.getArgOperand(0), Packed, Align(ElemSize));
    // Addresses are passed as integers: a `ptrtoint` is a use
    // `rewriteGroupSharedGlobals` retargets in place, whatever `Base`'s
    // address space.
    Type *I32 = Builder.getInt32Ty();
    Type *I64 = Builder.getInt64Ty();
    // A matrix in a groupshared array is confined to that array: elements
    // outside it read as zero and are not written. CTS shaders load unused
    // operands with strides that overrun their array, which a GPU tolerates
    // but which would run off the end of the dispatch's groupshared stack
    // block here.
    Value *BoundLo = ConstantInt::get(I64, 0);
    Value *BoundSize = ConstantInt::get(I64, ~uint64_t{0});
    if (auto *GV = dyn_cast<GlobalVariable>(
            getUnderlyingObject(CI.getArgOperand(PtrIdx)));
        GV && GV->getAddressSpace() == GroupSharedAddressSpace &&
        GV->getValueType()->isSized()) {
      BoundLo = Builder.CreatePtrToInt(GV, I64);
      BoundSize = ConstantInt::get(
          I64,
          CI.getModule()->getDataLayout().getTypeAllocSize(GV->getValueType()));
    }
    FunctionCallee Copy = NewF->getParent()->getOrInsertFunction(
        "feme.cpu.rt.coopmat.copy", Builder.getVoidTy(), Builder.getPtrTy(),
        I64, I64, I64, I64, I32, I32, I32, I32, I32, I32);
    Builder.CreateCall(
        Copy, {Packed, Builder.CreatePtrToInt(Base, I64),
               Builder.CreateSExtOrTrunc(StrideBytes, I64), BoundLo, BoundSize,
               Builder.getInt32(Rows), Builder.getInt32(Cols),
               Builder.getInt32(ColMajor), Builder.getInt32(ElemSize),
               Builder.getInt32(!IsLoad), Builder.CreateZExt(Active, I32)});
    if (IsLoad) {
      Value *Load = Builder.CreateAlignedLoad(VecTy, Packed, Align(ElemSize));
      Load->takeName(&CI);
      CI.replaceAllUsesWith(Load);
      UniformReplacements.insert(Load);
    }
    ToErase.push_back(&CI);
    return true;
  }
  if (!Name.starts_with("feme.coopmat."))
    return false;
  Type *I32 = Builder.getInt32Ty();
  auto LaneIndex = [&](Value *WideIndex, unsigned Lane) {
    Value *Index = Builder.CreateExtractElement(WideIndex, uint64_t{Lane});
    return Builder.CreateAdd(
        Builder.CreateMul(Builder.CreateZExtOrTrunc(Index, I32),
                          Builder.getInt32(WaveSize)),
        Builder.getInt32(Lane));
  };

  if (Name.starts_with("feme.coopmat.extract.")) {
    Value *Mat = CI.getArgOperand(0);
    Value *WideIndex = getWidened(CI.getArgOperand(1), Builder);
    Value *Result =
        PoisonValue::get(FixedVectorType::get(CI.getType(), WaveSize));
    for (unsigned Lane = 0; Lane != WaveSize; ++Lane)
      Result = Builder.CreateInsertElement(
          Result, Builder.CreateExtractElement(Mat, LaneIndex(WideIndex, Lane)),
          uint64_t{Lane});
    Widened[&CI] = Result;
    ToErase.push_back(&CI);
    return true;
  }
  if (Name.starts_with("feme.coopmat.insert.")) {
    Value *Mat = CI.getArgOperand(0);
    Value *WideValue = getWidened(CI.getArgOperand(1), Builder);
    Value *WideIndex = getWidened(CI.getArgOperand(2), Builder);
    for (unsigned Lane = 0; Lane != WaveSize; ++Lane)
      Mat = Builder.CreateInsertElement(
          Mat, Builder.CreateExtractElement(WideValue, uint64_t{Lane}),
          LaneIndex(WideIndex, Lane));
    Mat->takeName(&CI);
    CI.replaceAllUsesWith(Mat);
    UniformReplacements.insert(Mat);
    ToErase.push_back(&CI);
    return true;
  }
  if (Name.starts_with("feme.coopmat.splat.")) {
    Value *Scalar = CI.getArgOperand(0);
    auto *VecTy = cast<FixedVectorType>(CI.getType());
    Value *Mat;
    if (!isDivergent(Scalar)) {
      Mat = Builder.CreateVectorSplat(VecTy->getElementCount(), Scalar);
    } else {
      SmallVector<int, 256> Mask;
      for (unsigned I = 0, E = VecTy->getNumElements(); I != E; ++I)
        Mask.push_back(I % WaveSize);
      Mat = Builder.CreateShuffleVector(getWidened(Scalar, Builder), Mask);
    }
    Mat->takeName(&CI);
    CI.replaceAllUsesWith(Mat);
    UniformReplacements.insert(Mat);
    ToErase.push_back(&CI);
    return true;
  }
  if (Name.starts_with("feme.coopmat.elemptr.")) {
    Value *Base = CI.getArgOperand(0);
    Value *WideIndex = getWidened(CI.getArgOperand(1), Builder);
    Value *ElemSize =
        Builder.CreateZExt(CI.getArgOperand(2), Builder.getInt64Ty());
    Value *Offsets =
        PoisonValue::get(FixedVectorType::get(Builder.getInt64Ty(), WaveSize));
    for (unsigned Lane = 0; Lane != WaveSize; ++Lane)
      Offsets = Builder.CreateInsertElement(
          Offsets,
          Builder.CreateMul(Builder.CreateZExt(LaneIndex(WideIndex, Lane),
                                               Builder.getInt64Ty()),
                            ElemSize),
          uint64_t{Lane});
    Widened[&CI] =
        Builder.CreateGEP(Builder.getInt8Ty(), Base, Offsets, CI.getName());
    ToErase.push_back(&CI);
    return true;
  }
  return false;
}

void FunctionWidener::widenMaskAny(CallInst &CI, IRBuilder<> &Builder) {
  // `feme.cpu.mask.any` is uniform (see `feme::cpu::WaveTTIImpl`), so the
  // generic `!UI.isDivergentAtDef` rule in `widenInstruction` would leave it
  // alone -- wrong here, since its operand is a divergent value about to be
  // replaced. Lower it in place to the real cross-lane reduction over the
  // widened mask ("Mask representation between phases" in
  // feme/docs/FeMeCPUDesign.md) and RAUW with the (uniform, scalar `i1`)
  // result directly, rather than recording it in `Widened`, since nothing
  // needs to broadcast a value that is already what every other use expects.
  //
  // Roadmap H72: the operand's own loop-entry value (`active.live`'s
  // predecessor-from-outside-the-cycle incoming value in
  // `LoopLinearizer::makeActivePNPair`) is a plain scalar `true` -- correct
  // in the single-invocation model `feme::cpu::LinearizePass` reasons in,
  // where there is no such thing as a lane that is not a real invocation.
  // Widening broadcasts that `true` across every lane of the wave,
  // including any padding lane past the wave's real invocation count (the
  // last, partial wave of a workgroup whose size is not a multiple of the
  // configured wave width) -- with nothing else in this loop's own body
  // ever narrowing a padding lane's mask back to `false`, such a lane keeps
  // this reduction (and so the loop it gates) running forever. AND the
  // widened mask with `Env.EntryMask` here, exactly like every other
  // widened construct in this file that needs to know whether a lane is a
  // real invocation before using its value for anything real, so only
  // genuine invocations can keep the loop alive.
  Value *WideMask = getWidened(CI.getArgOperand(0), Builder);
  Value *RealMask =
      Builder.CreateAnd(WideMask, Env.EntryMask, "mask.any.real");
  Value *Reduced = Builder.CreateOrReduce(RealMask);
  Reduced->takeName(&CI);
  CI.replaceAllUsesWith(Reduced);
  ToErase.push_back(&CI);
}

void FunctionWidener::widenMaskedLoad(CallInst &CI,
                                      const MatchedMaskedMemOp &Matched,
                                      IRBuilder<> &Builder) {
  // Every masked load lowers to `llvm.masked.gather` over a `<W x ptr>`
  // vector of addresses -- correct whether that vector turns out to hold
  // the same pointer in every lane (`feme::cpu::LinearizePass`'s uniform
  // address case) or a genuinely different one per lane, so it is used
  // uniformly here rather than special-casing either. The "Mask
  // representation between phases" table's finer per-case lowerings (a
  // broadcast scalar load for a wave-invariant uniform address, a real
  // `llvm.masked.load` for a contiguous divergent address) are pure
  // performance work this milestone defers -- see the roadmap's "General
  // performance work" item -- `llvm.masked.gather` is correct, if not
  // optimal, for all of them.
  Value *WideMask = getWidened(Matched.Mask, Builder);
  Value *EffectiveMask =
      Builder.CreateAnd(Env.EntryMask, WideMask, "masked.mask");
  Value *WidePtr = getWidened(Matched.Ptr, Builder);

  // (Roadmap L15) A vector-typed result -- e.g. a masked read of a whole
  // `float4` row out of a `groupshared float4x4` at a per-lane row index,
  // the shape `feme::cpu::LinearizePass`'s `maskMemoryOps` produces once
  // that same L11 access is itself inside genuinely divergent control flow
  // (a real `if (ThreadID.x == 0)` guard, as
  // `WaveOps/GroupSharedMatrixRowComponentDataRace.test` itself has) --
  // cannot gather directly into one illegal `<W x <N x T>>`; it decomposes
  // into `N` separate per-component gathers instead, mirroring
  // `widenGroupSharedLoad`'s own vector case exactly (one `getelementptr`
  // per component off the same `<W x ptr>` row address, LLVM's
  // fixed-vector-source-element-type GEP indexing plus its
  // vector-base-pointer scalar-index broadcast), except that each
  // component's own passthru is this call's own (possibly divergent, so
  // itself already-decomposed) `ValueOperand`, sliced into its own `N`
  // widened components by `getVectorComponents` rather than the constant
  // `zeroinitializer` `widenGroupSharedLoad`'s unmasked raw load always
  // uses, and gathers using this call's own `EffectiveMask` (the entry
  // mask further narrowed by this masked load's own governing mask)
  // instead of the bare `Env.EntryMask` an unmasked raw load gathers with.
  if (auto *VecTy = dyn_cast<FixedVectorType>(CI.getType())) {
    Type *ElemTy = VecTy->getElementType();
    const DataLayout &DL = NewF->getParent()->getDataLayout();
    // See `widenGroupSharedLoad`'s identical check and fix for why a
    // non-byte-addressable element type (e.g. a `bool` row's `i1` lanes,
    // which share a single packed byte rather than each having its own
    // byte offset) makes the per-component `getelementptr` below invalid,
    // and why such a row instead gathers its whole packed representation
    // in one shot. This masked load's own passthru value needs the same
    // treatment: pack its already-decomposed `<WaveSize x i1>` components
    // into one `<WaveSize x iBits>` passthru (`packVectorRowComponents`)
    // before gathering, then unpack the gathered result the same way the
    // unmasked case does.
    if (!DL.typeSizeEqualsStoreSize(ElemTy)) {
      auto *PackedTy =
          Builder.getIntNTy(DL.getTypeSizeInBits(VecTy).getFixedValue());
      SmallVector<Value *, 4> PassthruComponents =
          getVectorComponents(Matched.ValueOperand, Builder);
      Value *PackedPassthru = packVectorRowComponents(
          PassthruComponents, PackedTy, Builder, CI.getName() + ".passthru");
      Value *Packed = Builder.CreateMaskedGather(
          FixedVectorType::get(PackedTy, WaveSize), WidePtr,
          Align(Matched.Align ? Matched.Align : 1), EffectiveMask,
          PackedPassthru, CI.getName() + ".packed");
      WidenedVectorComponents[&CI] = unpackVectorRowComponents(
          Packed, VecTy->getNumElements(), ElemTy, Builder, CI.getName());
      ToErase.push_back(&CI);
      return;
    }
    uint64_t ElemSize = DL.getTypeAllocSize(ElemTy);
    SmallVector<Value *, 4> PassthruComponents =
        getVectorComponents(Matched.ValueOperand, Builder);
    SmallVector<Value *, 4> Components;
    for (unsigned Idx = 0, End = VecTy->getNumElements(); Idx != End; ++Idx) {
      Value *ElemPtr = Builder.CreateGEP(
          VecTy, WidePtr, {Builder.getInt32(0), Builder.getInt32(Idx)},
          CI.getName() + ".elt" + Twine(Idx) + ".ptr");
      Align ElemAlign =
          commonAlignment(Align(Matched.Align ? Matched.Align : 1),
                          Idx * ElemSize);
      Components.push_back(Builder.CreateMaskedGather(
          FixedVectorType::get(ElemTy, WaveSize), ElemPtr, ElemAlign,
          EffectiveMask, PassthruComponents[Idx],
          CI.getName() + ".elt" + Twine(Idx)));
    }
    WidenedVectorComponents[&CI] = std::move(Components);
    ToErase.push_back(&CI);
    return;
  }

  Value *WidePassthru = getWidened(Matched.ValueOperand, Builder);

  Value *Result = Builder.CreateMaskedGather(
      FixedVectorType::get(CI.getType(), WaveSize), WidePtr,
      Align(Matched.Align ? Matched.Align : 1), EffectiveMask, WidePassthru,
      CI.getName());
  Widened[&CI] = Result;
  ToErase.push_back(&CI);
}

void FunctionWidener::widenMaskedStore(CallInst &CI,
                                       const MatchedMaskedMemOp &Matched,
                                       IRBuilder<> &Builder) {
  // See `widenMaskedLoad` above: `llvm.masked.scatter` over a `<W x ptr>`
  // vector of addresses is correct for a uniform or a divergent address
  // alike, at the cost of the same deferred performance work.
  //
  // Roadmap L118: which mask narrows `Env.EntryMask` down to this masked
  // store's own governing predicate depends on what `Matched.Ptr`
  // ultimately addresses, though. `Env.SideEffectMask` (`EntryMask`
  // further narrowed to exclude a fragment shader's own helper
  // invocations -- kept alive only so a covered quad-mate's derivatives
  // see real neighbor data, but never allowed to produce an observable
  // side effect of their own) is the right choice for a genuine
  // device-visible write -- a groupshared/resource store another
  // invocation's own load could read back, which a helper invocation must
  // never actually perform. A `MaskedAllocas` base (`collectMaskedAllocas`,
  // roadmap L84) is different: it is one function's own per-invocation
  // *local* variable (a `Private`-storage global `LocalizePrivateGlobals`
  // localized to an alloca, or an ordinary local array/struct too large to
  // promote), invisible to every other invocation regardless of live or
  // helper status -- so masking its own write with `SideEffectMask`
  // instead of `EntryMask` incorrectly skips a helper invocation's write
  // to *its own* local copy, leaving that lane's own later read of the
  // same local variable stale (found root-causing a real CTS regression,
  // `dEQP-VK.graphicsfuzz.cov-function-loop-condition-constant-array-
  // always-false`, see roadmap C8b/L118's own text for the full
  // narrative: runtime instrumentation showed the masked store's own
  // mask genuinely differing between a wave's helper and non-helper
  // lanes, `SideEffectMask`-shaped, even though every lane's own control
  // flow was otherwise provably uniform).
  AllocaInst *UnderlyingAlloca = getUnderlyingAlloca(Matched.Ptr);
  Value *GoverningMask = (UnderlyingAlloca && MaskedAllocas.contains(UnderlyingAlloca))
                            ? Env.EntryMask
                            : Env.SideEffectMask;
  Value *WideMask = getWidened(Matched.Mask, Builder);
  Value *EffectiveMask =
      Builder.CreateAnd(GoverningMask, WideMask, "masked.mask");
  Value *WidePtr = getWidened(Matched.Ptr, Builder);

  // "Vectors become components, not nested vectors" (roadmap H6g-b-a-i-a-i-a):
  // a vector-typed stored value -- historically a mesh entry point's own
  // `gl_PrimitiveTriangleIndicesEXT[...] = uvec3(...)`, the shape a
  // dEQP-VK.mesh_shader.* re-run first surfaced this gap with, since
  // canonicalized by roadmap H6l and lowered by H29r -- is
  // decomposed into per-component wide values exactly like a matched
  // resource-store call's stored value (`widenResourceCall`), not one
  // illegal `<W x <N x T>>` `getWidened` would otherwise try to broadcast.
  // `llvm.masked.scatter` has no vector-of-vector-element form to lower
  // that to anyway, so each lane's own reassembled vector is written
  // individually instead, guarded by the same load-select-store idiom
  // `MeshOutputWrapper.cpp`'s `lowerMeshOutputStore` already uses for its
  // own per-lane conditional writes.
  if (Matched.ValueOperand->getType()->isVectorTy()) {
    // (Roadmap L15) A groupshared address (e.g. a masked write to a whole
    // `float4` row of a `groupshared float4x4` at a per-lane row index,
    // reduced from a real `WaveOps/GroupSharedMatrixRowComponentDataRace
    // .test` failure) cannot use the generic per-lane load-select-store
    // idiom below: that idiom extracts each lane's own scalar pointer out
    // of `WidePtr` with an `extractelement`, a leaf `feme::cpu::
    // rewriteGroupSharedGlobals` does not (and, since a groupshared
    // address is retargeted to an entirely different, real per-wave
    // buffer rather than an ordinary heap address, safely cannot)
    // recognize as one of its own supported groupshared leaf users. A
    // groupshared address instead decomposes into `N` per-component
    // `llvm.masked.scatter`s, mirroring `widenMaskedLoad`'s own vector
    // case exactly (one `getelementptr` per component off the same
    // `<W x ptr>` row address, each scattering that component's own
    // widened value) -- the second-level-getelementptr-feeding-a-
    // masked-gather-or-scatter shape `rewriteGroupSharedGlobals`'s own
    // validation and retargeting already generically support (see its
    // own comments), so no further change is needed there.
    if (isGroupSharedPointerType(Matched.Ptr->getType())) {
      auto *VecTy = cast<FixedVectorType>(Matched.ValueOperand->getType());
      Type *ElemTy = VecTy->getElementType();
      const DataLayout &DL = NewF->getParent()->getDataLayout();
      // See `widenGroupSharedLoad`'s identical check and fix for why a
      // non-byte-addressable element type makes the per-component
      // `getelementptr` below invalid, and why such a row instead packs
      // all of its components into one `<WaveSize x iBits>` integer
      // (`packVectorRowComponents`) and scatters that single packed value
      // to the whole row's own address, rather than decomposing the
      // scatter itself.
      if (!DL.typeSizeEqualsStoreSize(ElemTy)) {
        auto *PackedTy =
            Builder.getIntNTy(DL.getTypeSizeInBits(VecTy).getFixedValue());
        SmallVector<Value *, 4> Components =
            getVectorComponents(Matched.ValueOperand, Builder);
        Value *Packed = packVectorRowComponents(Components, PackedTy, Builder,
                                                CI.getName() + ".packed");
        Builder.CreateMaskedScatter(
            Packed, WidePtr, Align(Matched.Align ? Matched.Align : 1),
            EffectiveMask);
        ToErase.push_back(&CI);
        return;
      }
      uint64_t ElemSize = DL.getTypeAllocSize(ElemTy);
      SmallVector<Value *, 4> Components =
          getVectorComponents(Matched.ValueOperand, Builder);
      for (unsigned Idx = 0, End = VecTy->getNumElements(); Idx != End;
           ++Idx) {
        Value *ElemPtr = Builder.CreateGEP(
            VecTy, WidePtr, {Builder.getInt32(0), Builder.getInt32(Idx)},
            CI.getName() + ".elt" + Twine(Idx) + ".ptr");
        Align ElemAlign =
            commonAlignment(Align(Matched.Align ? Matched.Align : 1),
                            Idx * ElemSize);
        Builder.CreateMaskedScatter(Components[Idx], ElemPtr, ElemAlign,
                                    EffectiveMask);
      }
      ToErase.push_back(&CI);
      return;
    }

    SmallVector<Value *, 4> Components =
        getVectorComponents(Matched.ValueOperand, Builder);
    Type *ValueTy = Matched.ValueOperand->getType();
    Align StoreAlign(Matched.Align ? Matched.Align : 1);
    for (unsigned Lane = 0; Lane != WaveSize; ++Lane) {
      Value *LaneMask = Builder.CreateExtractElement(
          EffectiveMask, Builder.getInt32(Lane), "lane.mask");
      Value *LanePtr = Builder.CreateExtractElement(
          WidePtr, Builder.getInt32(Lane), "lane.ptr");
      Value *LaneVector = PoisonValue::get(ValueTy);
      for (unsigned Component = 0, NumComponents = Components.size();
           Component != NumComponents; ++Component) {
        Value *LaneScalar = Builder.CreateExtractElement(
            Components[Component], Builder.getInt32(Lane), "lane.value.elt");
        LaneVector = Builder.CreateInsertElement(
            LaneVector, LaneScalar, Builder.getInt32(Component));
      }
      Value *OldVal = Builder.CreateAlignedLoad(ValueTy, LanePtr, StoreAlign);
      Value *NewVal = Builder.CreateSelect(LaneMask, LaneVector, OldVal);
      Builder.CreateAlignedStore(NewVal, LanePtr, StoreAlign);
    }
    ToErase.push_back(&CI);
    return;
  }

  Value *WideVal = getWidened(Matched.ValueOperand, Builder);

  Builder.CreateMaskedScatter(WideVal, WidePtr,
                              Align(Matched.Align ? Matched.Align : 1),
                              EffectiveMask);
  ToErase.push_back(&CI);
}

void FunctionWidener::widenScalarizedFallback(Instruction &I,
                                              IRBuilder<> &Builder) {
  // The generic, "always applicable" fallback ("Scalarization fallback" in
  // "Phase 4: Widening"): extract each operand's per-lane value, clone `I`
  // once per lane with those scalar operands substituted, and reassemble a
  // result vector from the per-lane results (if `I` produces one). This is
  // what makes widening total -- it never has to reject an unsupported
  // divergent opcode. An `AtomicRMWInst` no longer reaches this fallback
  // when it needs masking (`feme::cpu::LinearizePass`'s `maskMemoryOps` now
  // rewrites one under a divergent mask into `feme.cpu.masked.atomicrmw`,
  // widened by `widenMaskedAtomicRMW` below instead); an `AtomicRMWInst`
  // with no divergent operand at all (so never masked, and not divergent
  // enough to be widened in the first place) and an `AtomicCmpXchgInst`
  // (whose `{T, i1}` result is an aggregate `feme::cpu::SIMDizePass`
  // already rejects before this would run) are this fallback's only
  // remaining atomic-instruction callers. A vector-typed `I` (roadmap H7o:
  // an ordinary, non-groupshared divergent-address `load` reading a local
  // constant lookup table, e.g. `positions[gl_VertexIndex]`, is this
  // shape's only producer today) decomposes its per-lane clone's own
  // result into `N` widened components -- recorded in
  // `WidenedVectorComponents`, exactly like every other vector-typed
  // producer `checkVectorDecompositionSupported` accepts -- rather than
  // building one illegal `<W x <N x T>>` `Result`.
  //
  // An *operand* can itself be vector-typed too (e.g. a divergently
  // per-lane-indexed `store <4 x float> ...` writing a whole vector, not
  // just a scalar or fixed-vector *result* -- roadmap H6n): `getWidened`
  // alone cannot widen such an operand, since it always broadcasts/gathers
  // into a flat `<W x T>` and a vector-typed `T` is not a valid vector
  // element type (`getWidened(<4 x float> value)` would build an illegal
  // `<W x <4 x float>>`). Route any vector-typed operand through
  // `getVectorComponents` instead -- the same per-component decomposition
  // every other vector-typed consumer already uses -- and reassemble each
  // lane's own real `<4 x float>` value (one `extractelement` +
  // `insertelement` chain per component) right before that lane's clone,
  // rather than ever materializing a nested wide vector.
  SmallVector<Value *, 4> WideOps;
  SmallVector<SmallVector<Value *, 4>, 4> WideVectorOps;
  BitVector IsVectorOp(I.getNumOperands());
  unsigned OpIdx = 0;
  for (Value *Op : I.operands()) {
    if (Op->getType()->isVectorTy()) {
      IsVectorOp.set(OpIdx);
      WideVectorOps.push_back(getVectorComponents(Op, Builder));
      WideOps.push_back(nullptr);
    } else {
      WideVectorOps.push_back({});
      WideOps.push_back(getWidened(Op, Builder));
    }
    ++OpIdx;
  }

  bool HasResult = !I.getType()->isVoidTy();
  auto *ResultVecTy =
      HasResult ? dyn_cast<FixedVectorType>(I.getType()) : nullptr;
  Value *Result = (HasResult && !ResultVecTy)
                      ? PoisonValue::get(FixedVectorType::get(I.getType(), WaveSize))
                      : nullptr;
  SmallVector<Value *, 4> Components;
  if (ResultVecTy)
    Components.assign(ResultVecTy->getNumElements(),
                      PoisonValue::get(FixedVectorType::get(
                          ResultVecTy->getElementType(), WaveSize)));

  for (unsigned Lane = 0; Lane != WaveSize; ++Lane) {
    Instruction *Clone = I.clone();
    for (unsigned OpIdx = 0, E = WideOps.size(); OpIdx != E; ++OpIdx) {
      if (IsVectorOp.test(OpIdx)) {
        // Reassemble this lane's own real vector value, one component at
        // a time, from its decomposed `<W x componentT>` widened form --
        // see the comment above this fallback's operand-widening loop.
        const SmallVector<Value *, 4> &Comps = WideVectorOps[OpIdx];
        auto *VecTy = cast<FixedVectorType>(I.getOperand(OpIdx)->getType());
        Value *LaneVector = PoisonValue::get(VecTy);
        for (unsigned Component = 0, NumComponents = Comps.size();
             Component != NumComponents; ++Component) {
          Value *LaneScalar = Builder.CreateExtractElement(
              Comps[Component], Builder.getInt32(Lane), "lane.op.elt");
          LaneVector = Builder.CreateInsertElement(
              LaneVector, LaneScalar, Builder.getInt32(Component));
        }
        Clone->setOperand(OpIdx, LaneVector);
      } else {
        Clone->setOperand(OpIdx,
                          Builder.CreateExtractElement(
                              WideOps[OpIdx], Builder.getInt32(Lane), "lane.op"));
      }
    }
    // A void-typed `I` (e.g. a masked output store with no widened handler
    // of its own) clones to a void `Clone`: naming it would assert (`Value::
    // setNameImpl`'s "Cannot assign a name to void values!"), so only a
    // `HasResult` clone gets the ".lane" name.
    Builder.Insert(Clone, HasResult ? I.getName() + ".lane" : Twine());
    if (ResultVecTy) {
      for (unsigned Component = 0, NumComponents = ResultVecTy->getNumElements();
           Component != NumComponents; ++Component) {
        Value *LaneScalar = Builder.CreateExtractElement(
            Clone, Builder.getInt32(Component), "lane.op.elt");
        Components[Component] = Builder.CreateInsertElement(
            Components[Component], LaneScalar, Builder.getInt32(Lane));
      }
    } else if (Result) {
      Result =
          Builder.CreateInsertElement(Result, Clone, Builder.getInt32(Lane));
    }
  }

  if (ResultVecTy)
    WidenedVectorComponents[&I] = std::move(Components);
  else if (Result)
    Widened[&I] = Result;
  ToErase.push_back(&I);
}

void FunctionWidener::widenMaskedAtomicRMW(
    CallInst &CI, const MatchedMaskedAtomicRMW &Matched, IRBuilder<> &Builder) {
  // Groupshared pointers retain identity-based masking: a masked-off lane's
  // `atomicrmw` still executes, but with its value operand replaced by
  // `Op`'s identity element (`getAtomicRMWIdentity`), making the memory
  // access a real but observably-inert no-op. `Xchg` has no such identity
  // (any value it writes is observable), so a masked-off lane instead
  // writes back the value already there: a plain (non-atomic) load of the
  // same address immediately beforehand is safe only because dispatch is
  // still sequential, one lane at a time (see the "Dispatch is sequential,
  // not thread-pooled" P1 narrowing in feme/docs/Roadmap.md's §1.6) -- a
  // genuinely concurrent lane could observe a torn or stale value between
  // that load and this lane's `atomicrmw`, the same caveat thread-pooling
  // will need to revisit this for. `Nand`/`UIncWrap`/`UDecWrap` have no
  // identity and no such substitute either (see `getAtomicRMWIdentity`'s
  // comment) -- HLSL's `Interlocked*` builtins never produce them, so this
  // is diagnosed rather than silently wrong.
  Value *WideMask = getWidened(Matched.Mask, Builder);
  Value *EffectiveMask =
      Builder.CreateAnd(Env.SideEffectMask, WideMask, "atomicrmw.mask");

  // A uniform groupshared address (the common case: an array element at a
  // compile-time-constant index) must reuse `Matched.Ptr` directly instead
  // of `getWidened`'s usual broadcast: unlike a direct, unindexed global
  // reference (a `Constant`, which `ConstantFolder` broadcasts-then-folds
  // right back to itself), a `getelementptr` off one is an `Instruction`,
  // so the broadcast survives as a real `insertelement`/`shufflevector`
  // `feme::cpu::rewriteGroupSharedGlobals` cannot see through when
  // canonicalizing the address space away afterwards -- the "access
  // through a getelementptr" shape roadmap milestone 9 narrowed
  // (feme/docs/Roadmap.md's §1.6, closed by roadmap step R23). A
  // genuinely divergent groupshared index still needs one real address
  // extracted per lane, from the real vector `getelementptr`
  // `widenGroupSharedGEP` builds for it.
  bool PtrUniform = !isa<Instruction>(Matched.Ptr) ||
                    !UI.isDivergentAtDef(cast<Instruction>(Matched.Ptr));
  bool ReuseScalarPtr =
      PtrUniform && isGroupSharedPointerType(Matched.Ptr->getType());
  Value *WidePtr = ReuseScalarPtr ? nullptr : getWidened(Matched.Ptr, Builder);
  Value *WideVal = getWidened(Matched.Val, Builder);

  Type *ValTy = Matched.Val->getType();
  std::optional<Constant *> Identity = getAtomicRMWIdentity(Matched.Op, ValTy);
  if (!Identity && Matched.Op != AtomicRMWInst::Xchg) {
    Ctx.emitError("feme-cpu-simdize: function '" + NewF->getName() +
                  "' has a divergent atomicrmw '" +
                  AtomicRMWInst::getOperationName(Matched.Op) +
                  "' with no maskable identity element (roadmap milestone 7 "
                  "deviation)");
    HadError = true;
    return;
  }

  Function *GuardedRMW = nullptr;
  if (!isGroupSharedPointerType(Matched.Ptr->getType())) {
    // An inactive physical address can be invalid, so even an identity RMW
    // must not dereference it. Keep control flow in a scalar helper rather
    // than splitting a block while the widening driver traverses it.
    auto *FT = FunctionType::get(
        ValTy, {Matched.Ptr->getType(), ValTy, Builder.getInt1Ty()}, false);
    GuardedRMW = Function::Create(FT, GlobalValue::InternalLinkage,
                                  NewF->getName() + ".masked.atomicrmw",
                                  NewF->getParent());
    BasicBlock *Entry = BasicBlock::Create(Ctx, "entry", GuardedRMW);
    BasicBlock *Active = BasicBlock::Create(Ctx, "active", GuardedRMW);
    BasicBlock *Inactive = BasicBlock::Create(Ctx, "inactive", GuardedRMW);
    IRBuilder<> HB(Entry);
    HB.CreateCondBr(GuardedRMW->getArg(2), Active, Inactive);
    HB.SetInsertPoint(Active);
    Value *Old = HB.CreateAtomicRMW(Matched.Op, GuardedRMW->getArg(0),
                                    GuardedRMW->getArg(1),
                                    Align(Matched.Align ? Matched.Align : 1),
                                    AtomicOrdering::SequentiallyConsistent);
    HB.CreateRet(Old);
    HB.SetInsertPoint(Inactive);
    HB.CreateRet(Constant::getNullValue(ValTy));
  }

  Value *Result = PoisonValue::get(FixedVectorType::get(ValTy, WaveSize));
  for (unsigned Lane = 0; Lane != WaveSize; ++Lane) {
    Value *LaneMask = Builder.CreateExtractElement(
        EffectiveMask, Builder.getInt32(Lane), "lane.mask");
    Value *LanePtr = ReuseScalarPtr
                         ? Matched.Ptr
                         : Builder.CreateExtractElement(
                               WidePtr, Builder.getInt32(Lane), "lane.ptr");
    Value *LaneVal = Builder.CreateExtractElement(
        WideVal, Builder.getInt32(Lane), "lane.val");
    if (GuardedRMW) {
      Value *LaneResult =
          Builder.CreateCall(GuardedRMW, {LanePtr, LaneVal, LaneMask});
      Result = Builder.CreateInsertElement(Result, LaneResult,
                                           Builder.getInt32(Lane));
      continue;
    }
    Value *IdentityVal = Identity
                             ? static_cast<Value *>(*Identity)
                             : Builder.CreateLoad(ValTy, LanePtr, "lane.old");
    Value *MaskedVal =
        Builder.CreateSelect(LaneMask, LaneVal, IdentityVal, "lane.rmw.val");
    Value *LaneResult =
        Builder.CreateAtomicRMW(Matched.Op, LanePtr, MaskedVal,
                                Align(Matched.Align ? Matched.Align : 1),
                                AtomicOrdering::SequentiallyConsistent);
    Result =
        Builder.CreateInsertElement(Result, LaneResult, Builder.getInt32(Lane));
  }

  Widened[&CI] = Result;
  ToErase.push_back(&CI);
}

void FunctionWidener::widenGroupSharedGEP(GetElementPtrInst &GEP,
                                          IRBuilder<> &Builder) {
  // A genuinely divergent groupshared index -- the common
  // `groupshared[threadIdInGroup]` pattern -- widens into a real
  // vector-of-pointers `getelementptr` instead of
  // `widenScalarizedFallback`'s per-lane clone-and-reassemble: LLVM allows
  // a scalar base with one or more vector index operands (implicitly
  // broadcasting the base to match), so every index that is itself
  // divergent is widened, and every uniform one (most commonly a leading
  // constant `0`) is left scalar. This gives
  // `feme::cpu::rewriteGroupSharedGlobals` one real divergent access to
  // retarget later, rather than `W` separate uniform accesses hidden
  // behind an `insertelement` chain it cannot see through -- the
  // "divergent index" shape roadmap milestone 9 narrowed
  // (feme/docs/Roadmap.md's §1.6, closed by roadmap step R23).
  //
  // `GEP`'s own pointer operand needs the exact same `Widened`-or-as-is
  // substitution as every index below (K6y): for a first-level GEP off
  // the raw global, `GEP.getPointerOperand()` is a `Constant` (the global
  // itself, never present in `Widened`), so this is a no-op there -- but
  // a *nested* groupshared GEP's own base can itself be another,
  // genuinely divergent `getelementptr` (already visited and widened
  // earlier in `FunctionWidener::widen`'s one-pass-forward instruction
  // order, since a GEP's base always precedes it in that order), whose
  // widened `<W x ptr addrspace(N)>` form lives only in `Widened`, keyed
  // by its *old*-function identity. Using the stale, unwidened base
  // directly, as this used to, built a `getelementptr` instruction whose
  // pointer operand was a dangling `OldF`-scope `Value*` once `OldF`'s
  // own instructions were erased -- `getelementptr`'s own vector-base
  // form (a vector base implicitly broadcasts any scalar index to match
  // it, the same way a vector index broadcasts a scalar base) is exactly
  // what is needed to correctly reflect a divergent base here, the same
  // way a divergent index already was.
  Value *Base = GEP.getPointerOperand();
  if (Widened.count(Base))
    Base = Widened[Base];
  SmallVector<Value *, 4> Indices;
  for (Value *Idx : GEP.indices())
    Indices.push_back(Widened.count(Idx) ? Widened[Idx] : Idx);

  Value *NewGEP =
      Builder.CreateGEP(GEP.getSourceElementType(), Base, Indices,
                        GEP.getName() + ".wide", GEP.isInBounds());
  // `GEP` only reaches here because `UniformityInfo` judged its *result*
  // divergent (see `widenInstruction`'s dispatch gate) -- but that is a
  // more holistic judgment than "some index in `Indices` above was
  // actually widened": a loop-carried index that is itself uniform (e.g.
  // a lane-invariant trip count) can still leave every entry of `Indices`
  // scalar, so `NewGEP` comes back exactly as uniform/scalar-pointer-typed
  // as `GEP` itself was (K6y). `getWidened`'s own invariant (every `Widened`/
  // `Broadcasts` cache entry is vector-typed, see its leading assert) does
  // not hold for a bare scalar `NewGEP` -- caching it there as-is let a
  // later divergent consumer (observed: a `ptrtoint` of this groupshared
  // pointer, further combined with a genuinely divergent operand) read
  // back a scalar `Widened` entry where it required a `<W x T>`, crashing
  // `CastInst::Create`'s "Invalid cast!" assertion in `widenElementwise`.
  // Route a still-scalar `NewGEP` through `getWidened` once here instead,
  // exactly like every other producer of a uniform value that a divergent
  // consumer might need widened: it broadcasts it into a real `<W x ptr>`
  // splat on demand and memoizes that splat, so the cache invariant holds
  // for every later lookup of this `GEP` by its *old* identity.
  Widened[&GEP] =
      NewGEP->getType()->isVectorTy() ? NewGEP : getWidened(NewGEP, Builder);
  ToErase.push_back(&GEP);
}

void FunctionWidener::widenMaskedAlloca(AllocaInst &AI, IRBuilder<> &Builder) {
  // (Roadmap L84) `AI` is in `MaskedAllocas`: at least one
  // `feme.cpu.masked.load.*`/`.store.*` call reads or writes it, which
  // `feme::cpu::LinearizePass` only ever emits for a genuinely
  // conditionally-executed access -- so some lane stored a different
  // value through `AI` than another lane did, even though `AI`'s own
  // address is the same scalar pointer in every lane (a plain, non-
  // dynamically-promotable local variable, e.g. one only mem2reg/SROA
  // could not promote due to a dynamic index into it -- see "Promote what
  // can be promoted" in feme/docs/FeMeCPUDesign.md). The ordinary
  // per-instruction uniformity analysis has no dataflow edge from a store
  // to a later load through memory, so it cannot see this and classifies
  // both the alloca and any load of it uniform; left alone, every lane
  // would keep sharing this one address, and whichever lane's masked
  // store runs last would silently overwrite every other lane's own
  // value (the exact bug this roadmap row's own re-run found).
  //
  // The fix, exactly as `FeMeCPUDesign.md`'s own "Phase 4: Widening" table
  // already prescribes ("alloca T -> alloca [W x T], indexed by lane"):
  // give this alloca real per-lane storage. `Widened[&AI]` is seeded here
  // with a genuine `<W x ptr>`, one distinct address per lane, so that
  // every later masked load/store gathering/scattering through it (see
  // `widenMaskedLoad`/`widenMaskedStore`, both already unconditionally
  // dispatched regardless of this instruction's own uniformity
  // classification) reads back exactly the value the matching lane
  // itself stored.
  Type *ElemTy = AI.getAllocatedType();
  auto *ArrTy = ArrayType::get(ElemTy, WaveSize);
  AllocaInst *NewAI =
      Builder.CreateAlloca(ArrTy, nullptr, AI.getName() + ".perlane");
  NewAI->setAlignment(AI.getAlign());

  Value *WidePtr = PoisonValue::get(
      FixedVectorType::get(PointerType::get(Ctx, 0), WaveSize));
  for (unsigned Lane = 0; Lane != WaveSize; ++Lane) {
    Value *LanePtr = Builder.CreateGEP(
        ArrTy, NewAI, {Builder.getInt32(0), Builder.getInt32(Lane)},
        AI.getName() + ".lane" + Twine(Lane));
    WidePtr = Builder.CreateInsertElement(WidePtr, LanePtr, Builder.getInt32(Lane),
                                          AI.getName() + ".perlane.ptrs");
  }
  Widened[&AI] = WidePtr;
  ToErase.push_back(&AI);
}

void FunctionWidener::widenMaskedAllocaGEP(GetElementPtrInst &GEP,
                                           IRBuilder<> &Builder) {
  // The dual of `widenGroupSharedGEP` above for a `widenMaskedAlloca`-
  // widened base: there, a divergent *index* off a single, intentionally-
  // shared base is what needs widening; here, the *base* itself was
  // replaced by a real `<W x ptr>` of distinct per-lane addresses (see
  // `widenMaskedAlloca`). `GEP`'s own indices are usually lane-uniform
  // (e.g. this row's own motivating case: a dynamic-but-lane-uniform loop
  // index into a `Function`-storage `int4x4` local) and can stay scalar --
  // `getelementptr`'s vector-base/scalar-index form broadcasts a scalar
  // index across every lane of the base automatically. But an index can
  // itself be genuinely divergent too (e.g. a per-lane vertex index used
  // to read back a masked-alloca'd per-vertex array, roadmap H97's own
  // motivating case): substitute that index's own widened `<W x T>` form,
  // exactly like `widenGroupSharedGEP` above already does for its indices,
  // rather than reusing the stale scalar `Value*` from `OldF` (dead once
  // that function's own instructions are erased, so this reused unchecked
  // it silently turned into `poison`).
  Value *WideBase = Widened.lookup(GEP.getPointerOperand());
  SmallVector<Value *, 4> Indices;
  for (Value *Idx : GEP.indices())
    Indices.push_back(Widened.count(Idx) ? Widened[Idx] : Idx);
  Value *NewGEP =
      Builder.CreateGEP(GEP.getSourceElementType(), WideBase, Indices,
                        GEP.getName() + ".wide", GEP.isInBounds());
  Widened[&GEP] = NewGEP;
  ToErase.push_back(&GEP);
}

void FunctionWidener::widenMaskedAllocaStore(StoreInst &SI,
                                            IRBuilder<> &Builder) {
  // (Roadmap H111(b)) `SI` addresses a `MaskedAllocas` base (directly, or
  // through a `widenMaskedAllocaGEP`-widened `getelementptr`) but is
  // itself *not* one of the masked-store calls `collectMaskedAllocas`
  // scanned for -- i.e. it runs unconditionally, writing the identical
  // value into what `widenMaskedAlloca` has since split into `WaveSize`
  // separate per-lane copies (e.g. a mesh shader's local `const float4
  // positions[4] = {...}` initializer, later read back with a per-vertex
  // dynamic index -- the exact shape a real `dEQP-VK.mesh_shader.ext.
  // smoke.*.fullscreen_gradient` shader reduces to). Left as an ordinary
  // "uniform: leave it exactly as it is" instruction (the general gate
  // just below this function's only caller), only *one* of those per-lane
  // copies -- whichever the H107 "leftover stale use" recovery in
  // `widen()`'s own erasure loop narrows this store's now-widened pointer
  // operand down to (lane 0) -- would ever actually get initialized,
  // leaving every other lane's copy to be read back as poison/garbage by
  // a later masked load through it (the actual bug this row's own session
  // reduced down to: a real triangle rendered with well-formed *position*
  // data but garbage *color* data, or vice-versa, depending on which
  // array happened to still resolve to lane 0's copy). The fix: actually
  // execute this store once per lane, into that lane's own real address,
  // exactly as if every lane's masked-store predicate had been `true` --
  // correct whether `SI`'s value operand is uniform (the common case;
  // every lane's write is identical, exactly like this store's single
  // pre-widening execution already was) or itself divergent (rarer, but
  // not excluded: an unconditional, per-lane-varying scalar/vector store
  // into a *constant*-indexed slot of a `MaskedAllocas` array that some
  // other, genuinely masked access elsewhere also touches).
  Value *WideBase = Widened.lookup(SI.getPointerOperand());
  assert(WideBase && "a MaskedAllocas base pointer must already be widened "
                     "by the time a store through it is reached, since "
                     "reverse post-order visits a def before any use in "
                     "the same acyclic block");

  Value *Val = SI.getValueOperand();
  Type *ValTy = Val->getType();
  bool ValueDivergent =
      isDivergent(&SI) || WidenedAggregateComponents.contains(Val);

  Value *WideScalar = nullptr;
  SmallVector<Value *, 4> WideVectorComponents;
  SmallVector<Value *, 8> WideAggregateComponents;
  SmallVector<SmallVector<unsigned, 4>, 8> AggregatePaths;
  if (ValueDivergent) {
    if (isa<FixedVectorType>(ValTy))
      WideVectorComponents = getVectorComponents(Val, Builder);
    else if (ValTy->isAggregateType()) {
      WideAggregateComponents = getAggregateComponents(Val, Builder);
      SmallVector<unsigned, 4> Prefix;
      collectAggregateLeafIndexPaths(ValTy, Prefix, AggregatePaths);
    } else {
      WideScalar = getWidened(Val, Builder);
    }
  }

  for (unsigned Lane = 0; Lane != WaveSize; ++Lane) {
    Value *LanePtr = Builder.CreateExtractElement(
        WideBase, Builder.getInt32(Lane), SI.getName() + ".lane" + Twine(Lane));
    Value *LaneVal = Val;
    if (ValueDivergent) {
      if (!WideVectorComponents.empty()) {
        auto *VecTy = cast<FixedVectorType>(ValTy);
        Value *LaneVector = PoisonValue::get(VecTy);
        for (unsigned Component = 0, End = VecTy->getNumElements();
             Component != End; ++Component) {
          Value *LaneScalar = Builder.CreateExtractElement(
              WideVectorComponents[Component], Builder.getInt32(Lane));
          LaneVector = Builder.CreateInsertElement(LaneVector, LaneScalar,
                                                   Builder.getInt32(Component));
        }
        LaneVal = LaneVector;
      } else if (ValTy->isAggregateType()) {
        LaneVal = PoisonValue::get(ValTy);
        unsigned Component = 0;
        for (ArrayRef<unsigned> Path : AggregatePaths) {
          Type *LeafTy = ExtractValueInst::getIndexedType(ValTy, Path);
          Value *Leaf;
          if (auto *VecTy = dyn_cast<FixedVectorType>(LeafTy)) {
            Leaf = PoisonValue::get(VecTy);
            for (unsigned I = 0; I != VecTy->getNumElements(); ++I) {
              Value *Scalar = Builder.CreateExtractElement(
                  WideAggregateComponents[Component++], Builder.getInt32(Lane));
              Leaf = Builder.CreateInsertElement(Leaf, Scalar,
                                                 Builder.getInt32(I));
            }
          } else {
            Leaf = Builder.CreateExtractElement(
                WideAggregateComponents[Component++], Builder.getInt32(Lane));
          }
          LaneVal = Builder.CreateInsertValue(LaneVal, Leaf, Path);
        }
      } else {
        LaneVal = Builder.CreateExtractElement(WideScalar, Builder.getInt32(Lane));
      }
    }
    // Keep one whole store per lane, including volatility and memory metadata.
    auto *LaneStore = cast<StoreInst>(SI.clone());
    LaneStore->setOperand(0, LaneVal);
    LaneStore->setOperand(1, LanePtr);
    Builder.Insert(LaneStore);
  }
  ToErase.push_back(&SI);
}

void FunctionWidener::widenMaskedAllocaLoad(LoadInst &LI,
                                            IRBuilder<> &Builder) {
  // (Roadmap H170) The dual of `widenMaskedAllocaStore` above: `LI` reads
  // a `MaskedAllocas` base but is itself neither a masked-load call
  // `collectMaskedAllocas` scanned for nor a divergent-at-def instruction
  // the ordinary uniformity gate would otherwise widen -- e.g. an
  // unconditional `res = intermediateStore;` read straight back after an
  // equally-unconditional, but per-lane-divergent-*value*, store into the
  // very same local a moment earlier (found reducing `dEQP-VK.glsl.
  // derivate.dfdx.private_store.*`'s own full-black-framebuffer failure
  // to this exact shape). Left alone, the ordinary "uniform: leave it
  // exactly as it is" path would read only lane 0's own now-real per-lane
  // copy and broadcast that single value to every lane, instead of
  // reading each lane's own value back -- the same "only one lane's data
  // survives" failure `widenMaskedAllocaStore`'s own comment already
  // documents for the write side. The fix: actually read once per lane,
  // from that lane's own real address, exactly as if this load's own
  // governing mask had been the (all-true) entry mask throughout.
  Value *WideBase = Widened.lookup(LI.getPointerOperand());
  assert(WideBase && "a MaskedAllocas base pointer must already be widened "
                     "by the time a load through it is reached, since "
                     "reverse post-order visits a def before any use in "
                     "the same acyclic block");

  Type *ValTy = LI.getType();
  if (auto *VecTy = dyn_cast<FixedVectorType>(ValTy)) {
    SmallVector<Value *, 4> Components(
        VecTy->getNumElements(),
        PoisonValue::get(FixedVectorType::get(VecTy->getElementType(),
                                              WaveSize)));
    for (unsigned Lane = 0; Lane != WaveSize; ++Lane) {
      Value *LanePtr = Builder.CreateExtractElement(
          WideBase, Builder.getInt32(Lane),
          LI.getName() + ".lane" + Twine(Lane));
      Value *LaneVector = Builder.CreateAlignedLoad(ValTy, LanePtr,
                                                    LI.getAlign(),
                                                    LI.isVolatile());
      for (unsigned Component = 0, End = VecTy->getNumElements();
           Component != End; ++Component) {
        Value *LaneScalar = Builder.CreateExtractElement(
            LaneVector, Builder.getInt32(Component));
        Components[Component] = Builder.CreateInsertElement(
            Components[Component], LaneScalar, Builder.getInt32(Lane));
      }
    }
    WidenedVectorComponents[&LI] = std::move(Components);
    ToErase.push_back(&LI);
    return;
  }

  Value *Wide = PoisonValue::get(FixedVectorType::get(ValTy, WaveSize));
  for (unsigned Lane = 0; Lane != WaveSize; ++Lane) {
    Value *LanePtr = Builder.CreateExtractElement(
        WideBase, Builder.getInt32(Lane), LI.getName() + ".lane" + Twine(Lane));
    Value *LaneVal = Builder.CreateAlignedLoad(ValTy, LanePtr, LI.getAlign(),
                                               LI.isVolatile());
    Wide = Builder.CreateInsertElement(Wide, LaneVal, Builder.getInt32(Lane));
  }
  Widened[&LI] = Wide;
  ToErase.push_back(&LI);
}

void FunctionWidener::widenGroupSharedLoad(LoadInst &LI, IRBuilder<> &Builder) {
  // A raw `load` from a divergent groupshared address -- one
  // `feme::cpu::LinearizePass` never masked into a `feme.cpu.masked.load`
  // call because it is not conditionally executed, only lane-varying in
  // its address -- still needs a real gather, exactly like an already-
  // masked one does (see `widenMaskedLoad` above); the only difference is
  // there is no extra governing mask to fold in besides the wave's own
  // entry mask. `LI`'s pointer operand is always already in `Widened`: a
  // `load`'s divergence tracks its pointer operand's exactly, and that
  // operand, being divergent, was necessarily widened earlier in reverse
  // post-order by `widenGroupSharedGEP` above.
  Value *WidePtr = Widened.lookup(LI.getPointerOperand());

  // (Roadmap L11) A vector-typed result -- e.g. reading a whole `float4`
  // row out of a `groupshared` matrix at a per-lane row index, reduced
  // from a real `WaveOps/GroupSharedMatrixRowComponentDataRace.test`
  // failure -- cannot gather directly into one illegal `<W x <N x T>>`;
  // it decomposes into `N` separate per-component gathers instead, one
  // per element of `LI`'s own vector type, recorded in
  // `WidenedVectorComponents` exactly like every other vector-typed
  // producer `checkVectorDecompositionSupported` accepts. `WidePtr` is a
  // `<W x ptr>` pointing at the *whole row* in every lane; LLVM's `getelementptr`
  // treats a fixed-vector source element type as an indexable sequential
  // type exactly like an array (a leading `0` index stays at the same
  // row, a second index selects one of its `N` elements), and broadcasts
  // that scalar index across every lane of a vector base pointer
  // automatically, so one such `getelementptr` per component gives each
  // lane's own per-component address without any extra per-lane
  // extraction.
  if (auto *VecTy = dyn_cast<FixedVectorType>(LI.getType())) {
    Type *ElemTy = VecTy->getElementType();
    // `OldF` is already null by Pass 2 (see its declaration comment above);
    // `NewF` is the live function being built and shares the same module
    // (and therefore the same `DataLayout`) as `OldF` did.
    const DataLayout &DL = NewF->getParent()->getDataLayout();
    // Per-component `getelementptr VecTy, Ptr, {0, Idx}` below computes a
    // *byte* offset for component `Idx` -- only valid when `ElemTy` is
    // itself byte-addressable (`DL.typeSizeEqualsStoreSize`). A `bool`
    // (`i1`) row -- e.g. a `groupshared bool2` -- packs every lane's bits
    // into the *same* byte rather than giving each one its own byte
    // offset, so indexing component 1+ this way has no well-defined
    // address (LLVM's own `getelementptr`-offset machinery asserts
    // "Not byte-addressable" on exactly this shape; see
    // `GetElementPtrTypeIterator.h`). Such a row instead gathers its
    // whole packed representation in one shot -- as a single
    // `<WaveSize x iBits>` integer, `iBits` the row's own total bit
    // width -- and bit-extracts each component afterward
    // (`unpackVectorRowComponents`), rather than decomposing the gather
    // itself.
    if (!DL.typeSizeEqualsStoreSize(ElemTy)) {
      auto *PackedTy =
          Builder.getIntNTy(DL.getTypeSizeInBits(VecTy).getFixedValue());
      Value *PackedPassthru =
          Constant::getNullValue(FixedVectorType::get(PackedTy, WaveSize));
      Value *Packed = Builder.CreateMaskedGather(
          FixedVectorType::get(PackedTy, WaveSize), WidePtr, LI.getAlign(),
          Env.EntryMask, PackedPassthru, LI.getName() + ".packed");
      WidenedVectorComponents[&LI] = unpackVectorRowComponents(
          Packed, VecTy->getNumElements(), ElemTy, Builder, LI.getName());
      ToErase.push_back(&LI);
      return;
    }
    uint64_t ElemSize = DL.getTypeAllocSize(ElemTy);
    Value *ElemPassthru =
        Constant::getNullValue(FixedVectorType::get(ElemTy, WaveSize));
    SmallVector<Value *, 4> Components;
    for (unsigned Idx = 0, End = VecTy->getNumElements(); Idx != End; ++Idx) {
      Value *ElemPtr = Builder.CreateGEP(
          VecTy, WidePtr, {Builder.getInt32(0), Builder.getInt32(Idx)},
          LI.getName() + ".elt" + Twine(Idx) + ".ptr");
      // `LI`'s own alignment only bounds the *row's* address, not every
      // component's: e.g. a 16-byte-aligned `<4 x float>` row's second
      // element sits at a 4-byte-aligned offset, not a 16-byte-aligned
      // one, so using `LI.getAlign()` unmodified for every component
      // would overstate a non-zero-offset component's real alignment.
      Align ElemAlign = commonAlignment(LI.getAlign(), Idx * ElemSize);
      Components.push_back(Builder.CreateMaskedGather(
          FixedVectorType::get(ElemTy, WaveSize), ElemPtr, ElemAlign,
          Env.EntryMask, ElemPassthru, LI.getName() + ".elt" + Twine(Idx)));
    }
    WidenedVectorComponents[&LI] = std::move(Components);
    ToErase.push_back(&LI);
    return;
  }

  Value *Passthru =
      Constant::getNullValue(FixedVectorType::get(LI.getType(), WaveSize));

  Value *Result = Builder.CreateMaskedGather(
      FixedVectorType::get(LI.getType(), WaveSize), WidePtr, LI.getAlign(),
      Env.EntryMask, Passthru, LI.getName());
  Widened[&LI] = Result;
  ToErase.push_back(&LI);
}

void FunctionWidener::widenGroupSharedStore(StoreInst &SI,
                                            IRBuilder<> &Builder) {
  // See `widenGroupSharedLoad` above: a real scatter is correct for a raw,
  // divergent-address groupshared `store` for the same reason a real
  // gather is for a `load`. Unlike a `load`, though, this store can reach
  // here with a *uniform* pointer and only a divergent *value* (e.g.
  // `groupshared int Shared; Shared = ThreadID;`, every lane racing to
  // write its own value to the same fixed address) -- `SI`'s divergence
  // tracks the more divergent of its two operands, not its pointer alone.
  // A uniform pointer is never widened by `widenGroupSharedGEP` (there is
  // nothing divergent about it to widen), so looking it up in `Widened`
  // directly (as a `load`'s always-divergent pointer safely can) returned
  // null here, and `CreateMaskedScatter` crashed dereferencing it.
  // `getWidened` handles both cases uniformly: it returns the already-
  // widened vector for a genuinely divergent pointer, or broadcasts a
  // uniform one into a `<W x ptr>` splat (every lane's clone pointing at
  // the identical address, exactly matching the raw, unwidened program's
  // own last-writer-wins race) otherwise.
  Value *WidePtr = getWidened(SI.getPointerOperand(), Builder);
  Value *WideVal = getWidened(SI.getValueOperand(), Builder);

  Builder.CreateMaskedScatter(WideVal, WidePtr, SI.getAlign(),
                              Env.SideEffectMask);
  ToErase.push_back(&SI);
}

void FunctionWidener::widenGroupSharedAtomicRMW(AtomicRMWInst &RMW,
                                                IRBuilder<> &Builder) {
  // An `atomicrmw` always executes once per lane regardless of its own
  // operands' uniformity (see the "always scalarize an atomicrmw" comment
  // in `widenInstruction` below) -- but cloning it through the generic
  // `widenScalarizedFallback` reaches its pointer operand through
  // `getWidened`'s usual broadcast-then-extract, which (unlike a direct,
  // unindexed global reference, a `Constant` `ConstantFolder` broadcasts
  // and folds straight back to itself) survives as a real
  // `insertelement`/`shufflevector` when the pointer is a `getelementptr`
  // instruction, even a uniform one -- exactly the "access through a
  // getelementptr" shape roadmap milestone 9 narrowed
  // (feme/docs/Roadmap.md's §1.6, closed by roadmap step R23; see
  // `feme/test/Transforms/CPU/simdize-groupshared-atomic-scalar.ll`'s
  // comment for the narrower, direct-global-only case this generalizes).
  // Reusing the pointer operand directly, once per lane, when it is
  // uniform sidesteps that broadcast entirely: every lane's clone then
  // shares the identical, untouched `getelementptr`/global operand, the
  // same way multiple ordinary `load`/`store` users of one already can. A
  // genuinely divergent index (widened into a real vector `getelementptr`
  // by `widenGroupSharedGEP` above) still needs one real address
  // extracted per lane.
  //
  // (Roadmap L240) Every lane's clone must still be masked against
  // `Env.SideEffectMask`, exactly like `widenMaskedAtomicRMW`'s own
  // resource-heap atomic path already is (see that function's comment):
  // an inactive lane (a padding lane in a workgroup's last wave, when its
  // total invocation count isn't a multiple of `WaveSize` -- e.g. a
  // `local_size_{x,y,z}_id`-specialized 105-invocation dispatch's last
  // wave has only 1 of 4 lanes real) otherwise still executed a real,
  // unmasked `atomicAdd`, silently over-counting a groupshared accumulator
  // by one per padding lane (confirmed via
  // `dEQP-VK.pipeline.monolithic.spec_constant.compute.local_size.*`:
  // every case whose resolved total invocation count wasn't a multiple of
  // the default `WaveSize` (4) failed this exact way, while the one case
  // that was (`xy`, 24) passed). Reuses `getAtomicRMWIdentity`'s existing
  // no-op substitution (a masked-off lane contributes `Op`'s identity
  // element instead of its real value operand) rather than real branching,
  // for the same "widen()'s driver cannot split blocks mid-walk" reason
  // `widenMaskedAtomicRMW` itself cannot.
  Value *Ptr = RMW.getPointerOperand();
  bool PtrDivergent = Widened.count(Ptr) != 0;
  Value *WidePtr = PtrDivergent ? Widened[Ptr] : nullptr;
  Value *WideVal = getWidened(RMW.getValOperand(), Builder);

  Type *ValTy = RMW.getType();
  std::optional<Constant *> Identity =
      getAtomicRMWIdentity(RMW.getOperation(), ValTy);
  if (!Identity && RMW.getOperation() != AtomicRMWInst::Xchg) {
    Ctx.emitError("feme-cpu-simdize: function '" + NewF->getName() +
                  "' has a groupshared atomicrmw '" +
                  AtomicRMWInst::getOperationName(RMW.getOperation()) +
                  "' with no maskable identity element (roadmap L240)");
    HadError = true;
    return;
  }

  Value *Result =
      PoisonValue::get(FixedVectorType::get(RMW.getType(), WaveSize));
  for (unsigned Lane = 0; Lane != WaveSize; ++Lane) {
    Value *LanePtr = PtrDivergent
                         ? Builder.CreateExtractElement(
                               WidePtr, Builder.getInt32(Lane), "lane.ptr")
                         : Ptr;
    Value *LaneVal = Builder.CreateExtractElement(
        WideVal, Builder.getInt32(Lane), "lane.val");
    Value *LaneMask = Builder.CreateExtractElement(
        Env.SideEffectMask, Builder.getInt32(Lane), "lane.mask");
    // `Xchg` has no identity element (any value it writes is observable);
    // a masked-off lane instead writes back the value already there, via
    // a plain (non-atomic) load immediately beforehand -- safe only
    // because dispatch is still sequential, one lane at a time (see
    // `widenMaskedAtomicRMW`'s own identical comment/caveat).
    Value *IdentityVal = Identity
                             ? static_cast<Value *>(*Identity)
                             : Builder.CreateLoad(ValTy, LanePtr, "lane.old");
    Value *MaskedVal = Builder.CreateSelect(LaneMask, LaneVal, IdentityVal,
                                            "lane.val.masked");
    Instruction *Clone = RMW.clone();
    Clone->setOperand(0, LanePtr);
    Clone->setOperand(1, MaskedVal);
    Builder.Insert(Clone, RMW.getName() + ".lane");
    Result = Builder.CreateInsertElement(Result, Clone, Builder.getInt32(Lane));
  }

  Widened[&RMW] = Result;
  ToErase.push_back(&RMW);
}

void FunctionWidener::widenGroupSharedAtomicCmpXchg(AtomicCmpXchgInst &CmpXchg,
                                                    IRBuilder<> &Builder) {
  // The aggregate-result analogue of `widenGroupSharedAtomicRMW` above --
  // same reasoning applies verbatim (a `cmpxchg` always executes once per
  // lane, and reusing a uniform pointer operand directly per lane instead
  // of `getWidened`'s broadcast-then-extract avoids rebuilding a real
  // `getelementptr` unnecessarily) -- but a `cmpxchg`'s own `{T, i1}`
  // result is aggregate, not scalar, so each lane's clone is decomposed
  // into its two leaf components (`extractvalue ... 0`/`1`) and stored in
  // `WidenedAggregateComponents` instead of collected into one `Widened`
  // vector, mirroring `widenAggregateSelect`/`widenInsertValue`'s own
  // per-leaf storage convention.
  //
  // (Roadmap L240) Same masking gap `widenGroupSharedAtomicRMW` had: a
  // masked-off lane's clone must not modify memory. A `cmpxchg` has no
  // identity operand the way an `atomicrmw` does, but forcing the
  // comparison to fail achieves the same no-op: load the current value
  // and compare against its bitwise complement instead (guaranteed to
  // differ from the loaded value for any integer width, and HLSL's
  // groupshared `InterlockedCompareExchange` is only ever integer-typed),
  // so the masked-off lane's `cmpxchg` always takes its "no match" path --
  // no store, and its returned "old value" is the value already there.
  // Safe for the same "dispatch is sequential, not thread-pooled" reason
  // `widenGroupSharedAtomicRMW`'s own masked `Xchg` load-then-write-back
  // is.
  Value *Ptr = CmpXchg.getPointerOperand();
  bool PtrDivergent = Widened.count(Ptr) != 0;
  Value *WidePtr = PtrDivergent ? Widened[Ptr] : nullptr;
  Value *WideCmp = getWidened(CmpXchg.getCompareOperand(), Builder);
  Value *WideNew = getWidened(CmpXchg.getNewValOperand(), Builder);

  Type *ValueTy = CmpXchg.getCompareOperand()->getType();
  Value *ValueResult =
      PoisonValue::get(FixedVectorType::get(ValueTy, WaveSize));
  Value *SuccessResult =
      PoisonValue::get(FixedVectorType::get(Builder.getInt1Ty(), WaveSize));
  for (unsigned Lane = 0; Lane != WaveSize; ++Lane) {
    Value *LanePtr = PtrDivergent
                         ? Builder.CreateExtractElement(
                               WidePtr, Builder.getInt32(Lane), "lane.ptr")
                         : Ptr;
    Value *LaneCmp = Builder.CreateExtractElement(
        WideCmp, Builder.getInt32(Lane), "lane.cmp");
    Value *LaneNew = Builder.CreateExtractElement(
        WideNew, Builder.getInt32(Lane), "lane.new");
    Value *LaneMask = Builder.CreateExtractElement(
        Env.SideEffectMask, Builder.getInt32(Lane), "lane.mask");
    Value *LoadedVal = Builder.CreateLoad(ValueTy, LanePtr, "lane.old");
    Value *MismatchedCmp = Builder.CreateNot(LoadedVal, "lane.cmp.mismatch");
    Value *MaskedCmp = Builder.CreateSelect(LaneMask, LaneCmp, MismatchedCmp,
                                            "lane.cmp.masked");
    Instruction *Clone = CmpXchg.clone();
    Clone->setOperand(0, LanePtr);
    Clone->setOperand(1, MaskedCmp);
    Clone->setOperand(2, LaneNew);
    Builder.Insert(Clone, CmpXchg.getName() + ".lane");
    Value *LaneValue = Builder.CreateExtractValue(Clone, 0, "lane.value");
    Value *LaneSuccess = Builder.CreateExtractValue(Clone, 1, "lane.success");
    ValueResult = Builder.CreateInsertElement(ValueResult, LaneValue,
                                              Builder.getInt32(Lane));
    SuccessResult = Builder.CreateInsertElement(SuccessResult, LaneSuccess,
                                                Builder.getInt32(Lane));
  }

  WidenedAggregateComponents[&CmpXchg] = {ValueResult, SuccessResult};
  ToErase.push_back(&CmpXchg);
}

void FunctionWidener::widenOverflowArithIntrinsic(CallInst &CI,
                                                  IRBuilder<> &Builder) {
  // (Roadmap L266) `{iN, i1} @llvm.{u,s}{add,sub,mul}.with.overflow.iN(iN,
  // iN)` (`isOverflowArithIntrinsic`): unlike `widenGroupSharedAtomicCmpXchg`
  // just above, this has no memory side effect to sequence one lane at a
  // time, so it widens like any other pure elementwise intrinsic
  // (`widenElementwise`'s own `Homogeneous` path) rather than a per-lane
  // clone loop: a single call to the same intrinsic ID's one real
  // vector-typed overload (`Intrinsics.td`'s `LLVMMatchType<0>` shape means
  // both `iN` operands and the `iN` half of the result share one
  // overloaded type slot, exactly like `llvm.ctlz`/`cttz`) computes every
  // lane's `{iN, i1}` pair at once; the two flat `<W x iN>`/`<W x i1>`
  // fields are then split out of that single wide aggregate result via
  // `extractvalue` and stored in `WidenedAggregateComponents`, mirroring
  // `widenGroupSharedAtomicCmpXchg`'s own per-leaf storage convention (just
  // without needing that function's own per-lane loop to get there).
  //
  // (Roadmap L266) `uaddCarry`/`usubBorrow` also have `uvec2`/`uvec3`/
  // `uvec4` overloads (e.g. `findMSB`'s own vector overloads, confirmed by
  // the same CTS `dEQP-VK.glsl.builtin.function.integer` group), which
  // lower to a `CallInst` whose own operands are themselves already a
  // fixed vector type (`<N x iN>`), not a scalar `iN` -- calling the wide
  // intrinsic overload directly on those would build an illegal
  // `<W x <N x iN>>` nested-vector operand/result. In that case, this
  // decomposes per vector-component exactly like `widenVectorElementwise`
  // does for an ordinary elementwise call: one genuinely wide call per
  // component, each yielding its own `{<W x iN>, <W x i1>}` pair, flattened
  // in `isSupportedAggregateLeafType`/`countAggregateLeafScalars`'s own
  // leaf order (all of field 0's `N` components, then all of field 1's).
  Function *Callee = CI.getCalledFunction();
  Intrinsic::ID ID = Callee->getIntrinsicID();
  Type *OperandTy = CI.getArgOperand(0)->getType();
  auto *OperandVecTy = dyn_cast<FixedVectorType>(OperandTy);
  Type *ScalarElemTy =
      OperandVecTy ? OperandVecTy->getElementType() : OperandTy;
  Type *WideElemTy = FixedVectorType::get(ScalarElemTy, WaveSize);
  Function *WideCallee =
      Intrinsic::getOrInsertDeclaration(NewF->getParent(), ID, {WideElemTy});

  if (!OperandVecTy) {
    Value *WideLHS = getWidened(CI.getArgOperand(0), Builder);
    Value *WideRHS = getWidened(CI.getArgOperand(1), Builder);
    Value *WideCall = Builder.CreateCall(WideCallee, {WideLHS, WideRHS},
                                         CI.getName() + ".wide");
    Value *WideResult = Builder.CreateExtractValue(
        WideCall, 0, CI.getName() + ".wide.result");
    Value *WideOverflow = Builder.CreateExtractValue(
        WideCall, 1, CI.getName() + ".wide.overflow");
    WidenedAggregateComponents[&CI] = {WideResult, WideOverflow};
    ToErase.push_back(&CI);
    return;
  }

  SmallVector<Value *, 4> LHSComponents =
      getVectorComponents(CI.getArgOperand(0), Builder);
  SmallVector<Value *, 4> RHSComponents =
      getVectorComponents(CI.getArgOperand(1), Builder);
  SmallVector<Value *, 4> ResultComponents;
  SmallVector<Value *, 4> OverflowComponents;
  for (unsigned C = 0, E = OperandVecTy->getNumElements(); C != E; ++C) {
    Value *WideCall =
        Builder.CreateCall(WideCallee, {LHSComponents[C], RHSComponents[C]},
                           CI.getName() + ".wide" + Twine(C));
    ResultComponents.push_back(Builder.CreateExtractValue(
        WideCall, 0, CI.getName() + ".wide.result" + Twine(C)));
    OverflowComponents.push_back(Builder.CreateExtractValue(
        WideCall, 1, CI.getName() + ".wide.overflow" + Twine(C)));
  }
  SmallVector<Value *, 8> Flattened(ResultComponents.begin(),
                                    ResultComponents.end());
  Flattened.append(OverflowComponents.begin(), OverflowComponents.end());
  WidenedAggregateComponents[&CI] = std::move(Flattened);
  ToErase.push_back(&CI);
}

void FunctionWidener::widenFrexpIntrinsic(CallInst &CI, IRBuilder<> &Builder) {
  // (Roadmap L450) `{T, iN} @llvm.frexp.*(T)` (`isFrexpIntrinsic`): a pure
  // computation with no memory side effect, so -- exactly like
  // `widenOverflowArithIntrinsic` above -- it widens via a single call to
  // the same intrinsic's one real vector-typed overload rather than a
  // per-lane clone loop. Unlike that function's four intrinsics, `frexp`
  // takes only one operand, and its two result fields (`result[0]`, the
  // fractional part; `result[1]`, the exponent) are independently-
  // overloaded types rather than sharing one `LLVMMatchType<0>` slot, so
  // the wide exponent type is derived from the *result* struct's own
  // second field type, not reused from the operand's element type.
  Function *Callee = CI.getCalledFunction();
  Type *OperandTy = CI.getArgOperand(0)->getType();
  auto *OperandVecTy = dyn_cast<FixedVectorType>(OperandTy);
  Type *ScalarFloatTy =
      OperandVecTy ? OperandVecTy->getElementType() : OperandTy;
  auto *ResultStructTy = cast<StructType>(CI.getType());
  Type *ExpTy = ResultStructTy->getElementType(1);
  Type *ScalarExpTy =
      OperandVecTy ? cast<FixedVectorType>(ExpTy)->getElementType() : ExpTy;
  Type *WideFloatTy = FixedVectorType::get(ScalarFloatTy, WaveSize);
  Type *WideExpTy = FixedVectorType::get(ScalarExpTy, WaveSize);
  Function *WideCallee = Intrinsic::getOrInsertDeclaration(
      NewF->getParent(), Callee->getIntrinsicID(), {WideFloatTy, WideExpTy});

  if (!OperandVecTy) {
    Value *WideArg = getWidened(CI.getArgOperand(0), Builder);
    Value *WideCall =
        Builder.CreateCall(WideCallee, {WideArg}, CI.getName() + ".wide");
    Value *WideFrac = Builder.CreateExtractValue(
        WideCall, 0, CI.getName() + ".wide.frac");
    Value *WideExp = Builder.CreateExtractValue(
        WideCall, 1, CI.getName() + ".wide.exp");
    WidenedAggregateComponents[&CI] = {WideFrac, WideExp};
    ToErase.push_back(&CI);
    return;
  }

  SmallVector<Value *, 4> OperandComponents =
      getVectorComponents(CI.getArgOperand(0), Builder);
  SmallVector<Value *, 4> FracComponents;
  SmallVector<Value *, 4> ExpComponents;
  for (unsigned C = 0, E = OperandVecTy->getNumElements(); C != E; ++C) {
    Value *WideCall = Builder.CreateCall(
        WideCallee, {OperandComponents[C]}, CI.getName() + ".wide" + Twine(C));
    FracComponents.push_back(Builder.CreateExtractValue(
        WideCall, 0, CI.getName() + ".wide.frac" + Twine(C)));
    ExpComponents.push_back(Builder.CreateExtractValue(
        WideCall, 1, CI.getName() + ".wide.exp" + Twine(C)));
  }
  SmallVector<Value *, 8> Flattened(FracComponents.begin(),
                                    FracComponents.end());
  Flattened.append(ExpComponents.begin(), ExpComponents.end());
  WidenedAggregateComponents[&CI] = std::move(Flattened);
  ToErase.push_back(&CI);
}

void FunctionWidener::widenInsertElement(InsertElementInst &IE,
                                         IRBuilder<> &Builder) {
  // Decompose a divergent `insertelement` into its widened per-component
  // form (see `checkVectorDecompositionSupported`'s file comment): start
  // from the base's own components (`getVectorComponents` handles both a
  // decomposed divergent base and a uniform one, including `poison`/
  // `undef`), fill in the inserted element's widened value at its
  // (constant, or -- roadmap L184 -- widened non-constant) index, and
  // record the result for the next link (or a select/shuffle/
  // resource-store/`extractelement` consumer) -- this instruction itself
  // never gets a single widened `<W x T>` replacement.
  SmallVector<Value *, 4> Components =
      getVectorComponents(IE.getOperand(0), Builder);
  Value *InsertedValue = getWidened(IE.getOperand(1), Builder);

  if (auto *ConstIdx = dyn_cast<ConstantInt>(IE.getOperand(2))) {
    Components[ConstIdx->getZExtValue()] = InsertedValue;
    WidenedVectorComponents[&IE] = std::move(Components);
    ToErase.push_back(&IE);
    return;
  }

  // A non-constant index (roadmap L184, the dual of
  // `widenExtractElement`'s own non-constant-index case just below): no
  // single component is known to be overwritten at compile time, so
  // splice a `select` per component instead, comparing the widened index
  // against that component's compile-time position -- the surviving
  // lanes keep the base's own (possibly already-widened) component, and
  // the matching lane takes the inserted value.
  Value *WideIndex = getWidened(IE.getOperand(2), Builder);
  for (unsigned I = 0, E = Components.size(); I != E; ++I) {
    Value *Splat = ConstantVector::getSplat(
        ElementCount::getFixed(WaveSize),
        ConstantInt::get(IE.getOperand(2)->getType(), I));
    Value *Match = Builder.CreateICmpEQ(WideIndex, Splat);
    Components[I] = Builder.CreateSelect(Match, InsertedValue, Components[I],
                                         IE.getName() + ".wide");
  }

  WidenedVectorComponents[&IE] = std::move(Components);
  ToErase.push_back(&IE);
}

void FunctionWidener::widenExtractElement(ExtractElementInst &EE,
                                          IRBuilder<> &Builder) {
  // The dual of `widenInsertElement`: reads one already-decomposed `<W x
  // elemT>` component straight out of `getVectorComponents` rather than
  // extracting a per-lane scalar out of a single widened vector (there is
  // none -- see `checkVectorDecompositionSupported`'s file comment for why
  // a divergent vector is never given one).
  SmallVector<Value *, 4> Components =
      getVectorComponents(EE.getVectorOperand(), Builder);

  if (auto *ConstIdx = dyn_cast<ConstantInt>(EE.getIndexOperand())) {
    Widened[&EE] = Components[ConstIdx->getZExtValue()];
    ToErase.push_back(&EE);
    return;
  }

  // A non-constant index ("a shuffle or a dynamic index becomes selects
  // across the components", "Vectors become components, not nested
  // vectors" in "Phase 4: Widening"): there is no single `<W x elemT>`
  // vector a real per-lane-varying `extractelement` could read a component
  // out of, so chain a `select` per component instead, comparing the
  // widened index against that component's compile-time position.
  Value *WideIndex = getWidened(EE.getIndexOperand(), Builder);
  Value *Result = PoisonValue::get(Components[0]->getType());
  for (unsigned I = 0, E = Components.size(); I != E; ++I) {
    Value *Splat = ConstantVector::getSplat(
        ElementCount::getFixed(WaveSize),
        ConstantInt::get(EE.getIndexOperand()->getType(), I));
    Value *Match = Builder.CreateICmpEQ(WideIndex, Splat);
    Result = Builder.CreateSelect(Match, Components[I], Result,
                                  EE.getName() + ".wide");
  }
  Widened[&EE] = Result;
  ToErase.push_back(&EE);
}

void FunctionWidener::widenInsertValue(InsertValueInst &IV,
                                       IRBuilder<> &Builder) {
  // The aggregate analogue of `widenInsertElement` (roadmap milestone
  // L21): start from the aggregate base's own flat leaf components
  // (`getAggregateComponents` handles both a decomposed divergent base and
  // a uniform one, including `poison`/`undef`), overwrite the leaf range
  // `IV`'s own index path selects (`getAggregateLeafRange`) with the
  // inserted value's own widened form -- a single wide scalar
  // (`getWidened`) when it names a genuine scalar leaf, a flat component
  // list read via `getVectorComponents` (roadmap L27) when it names a
  // whole `FixedVectorType` leaf instead (e.g. `HullSystemValues.test`'s
  // own `HSPatchConstants` struct field holding a whole `<4 x float>`
  // position), or another flat component list read via
  // `getAggregateComponents` when it names a whole sub-aggregate inserted
  // at once (e.g. `packed.test`'s own `Legs` sub-array inserted whole into
  // `Doggo`'s field 0) -- and record the result for the next link (or an
  // extractvalue/insertvalue consumer); this instruction itself never gets
  // a single widened `<W x T>` replacement, exactly like
  // `widenInsertElement`.
  SmallVector<Value *, 8> Components =
      getAggregateComponents(IV.getAggregateOperand(), Builder);

  auto [Offset, Count] =
      getAggregateLeafRange(IV.getAggregateOperand()->getType(), IV.getIndices());
  Value *Inserted = IV.getInsertedValueOperand();
  if (Inserted->getType()->isAggregateType()) {
    SmallVector<Value *, 8> InsertedComponents =
        getAggregateComponents(Inserted, Builder);
    for (unsigned I = 0; I != Count; ++I)
      Components[Offset + I] = InsertedComponents[I];
  } else if (Inserted->getType()->isVectorTy()) {
    SmallVector<Value *, 4> InsertedComponents =
        getVectorComponents(Inserted, Builder);
    for (unsigned I = 0; I != Count; ++I)
      Components[Offset + I] = InsertedComponents[I];
  } else {
    Components[Offset] = getWidened(Inserted, Builder);
  }

  WidenedAggregateComponents[&IV] = std::move(Components);
  ToErase.push_back(&IV);
}

void FunctionWidener::widenExtractValue(ExtractValueInst &EV,
                                        IRBuilder<> &Builder) {
  // The dual of `widenInsertValue`: reads the leaf range `EV`'s own index
  // path selects straight out of `getAggregateComponents` rather than
  // extracting from a single widened aggregate (there is none -- see
  // `checkVectorDecompositionSupported`'s file comment for why a divergent
  // aggregate is never given one). A scalar-result `EV` (a genuine leaf)
  // gets the usual single `Widened` entry; an aggregate-result `EV` (a
  // nested sub-aggregate extraction, e.g. `packed.test`'s own two-level
  // extractvalue chain reading a whole array field before reading its
  // final scalar element) instead gets its own `WidenedAggregateComponents`
  // slice; a vector-result `EV` (roadmap L27, e.g. reading
  // `HullSystemValues.test`'s own whole `<4 x float>` position field back
  // out of its `HSPatchConstants` struct) instead gets its own
  // `WidenedVectorComponents` slice, exactly like any other vector-typed
  // producer.
  SmallVector<Value *, 8> Components =
      getAggregateComponents(EV.getAggregateOperand(), Builder);

  auto [Offset, Count] =
      getAggregateLeafRange(EV.getAggregateOperand()->getType(), EV.getIndices());
  if (EV.getType()->isAggregateType()) {
    WidenedAggregateComponents[&EV] = SmallVector<Value *, 8>(
        Components.begin() + Offset, Components.begin() + Offset + Count);
  } else if (EV.getType()->isVectorTy()) {
    WidenedVectorComponents[&EV] = SmallVector<Value *, 4>(
        Components.begin() + Offset, Components.begin() + Offset + Count);
  } else {
    Widened[&EV] = Components[Offset];
  }
  ToErase.push_back(&EV);
}

void FunctionWidener::widenAggregateSelect(SelectInst &SI,
                                           IRBuilder<> &Builder) {
  // The aggregate analogue of `widenVectorSelect` (roadmap L21/L27,
  // extended to a `select` producer): unlike a vector-typed `select`,
  // whose condition may itself be a per-lane `<N x i1>` vector, LLVM IR
  // requires an aggregate-typed `select`'s condition to be a scalar `i1`
  // (there is no per-leaf condition shape to decompose), so only the
  // single-`WideCond`-broadcast case applies here. Build one real `select`
  // per flattened leaf component (`getAggregateComponents` on both the
  // true and false operands), mirroring `widenVectorSelect`'s own
  // per-component loop exactly.
  Value *WideCond = getWidened(SI.getCondition(), Builder);

  SmallVector<Value *, 8> TrueComponents =
      getAggregateComponents(SI.getTrueValue(), Builder);
  SmallVector<Value *, 8> FalseComponents =
      getAggregateComponents(SI.getFalseValue(), Builder);

  SmallVector<Value *, 8> Components;
  for (unsigned I = 0, E = TrueComponents.size(); I != E; ++I)
    Components.push_back(Builder.CreateSelect(
        WideCond, TrueComponents[I], FalseComponents[I],
        SI.getName() + ".wide" + Twine(I)));

  WidenedAggregateComponents[&SI] = std::move(Components);
  ToErase.push_back(&SI);
}

void FunctionWidener::widenShuffleVector(ShuffleVectorInst &SV,
                                         IRBuilder<> &Builder) {
  // "A shuffle ... becomes selects across the components" ("Vectors become
  // components, not nested vectors"): a `shufflevector`'s mask is always a
  // compile-time constant in LLVM IR, so each output component is simply
  // one of the two operands' already-widened components, chosen at compile
  // time -- no runtime select needed, unlike a dynamic-index
  // `extractelement` (`widenExtractElement`).
  SmallVector<Value *, 4> LHS = getVectorComponents(SV.getOperand(0), Builder);
  SmallVector<Value *, 4> RHS = getVectorComponents(SV.getOperand(1), Builder);
  unsigned NumSrcElts =
      cast<FixedVectorType>(SV.getOperand(0)->getType())->getNumElements();
  Type *WideElemTy = FixedVectorType::get(
      cast<FixedVectorType>(SV.getType())->getElementType(), WaveSize);

  SmallVector<Value *, 4> Components;
  for (int Idx : SV.getShuffleMask()) {
    if (Idx < 0) {
      Components.push_back(PoisonValue::get(WideElemTy));
      continue;
    }
    Components.push_back(static_cast<unsigned>(Idx) < NumSrcElts
                              ? LHS[Idx]
                              : RHS[Idx - NumSrcElts]);
  }

  WidenedVectorComponents[&SV] = std::move(Components);
  ToErase.push_back(&SV);
}

void FunctionWidener::widenVectorSelect(SelectInst &SI, IRBuilder<> &Builder) {
  // A vector-typed `select`'s condition is either scalar `i1`, shared
  // unchanged by every per-component `select` below (a single broadcast
  // covers every lane and every vector component alike), or -- roadmap
  // H6g-b-a-i-a-i-b -- itself a per-lane `<N x i1>` vector (e.g. the
  // `<N x i1>` result of a component-wise `fcmp`/`icmp`), decomposed into
  // `N` widened `<W x i1>` components exactly like any other divergent
  // vector operand, one used per `select`. Either way, "Vectors become
  // components, not nested vectors" applies to a `select` exactly like a
  // `phi`/`shufflevector`/`insertelement` chain.
  Value *Cond = SI.getCondition();
  Value *WideCond = nullptr;
  SmallVector<Value *, 4> CondComponents;
  if (Cond->getType()->isVectorTy())
    CondComponents = getVectorComponents(Cond, Builder);
  else
    WideCond = getWidened(Cond, Builder);

  SmallVector<Value *, 4> TrueComponents =
      getVectorComponents(SI.getTrueValue(), Builder);
  SmallVector<Value *, 4> FalseComponents =
      getVectorComponents(SI.getFalseValue(), Builder);

  SmallVector<Value *, 4> Components;
  for (unsigned I = 0, E = TrueComponents.size(); I != E; ++I)
    Components.push_back(Builder.CreateSelect(
        CondComponents.empty() ? WideCond : CondComponents[I],
        TrueComponents[I], FalseComponents[I], SI.getName() + ".wide" + Twine(I)));

  WidenedVectorComponents[&SI] = std::move(Components);
  ToErase.push_back(&SI);
}

void FunctionWidener::widenVectorElementwise(Instruction &I,
                                             IRBuilder<> &Builder) {
  // The vector analogue of `widenElementwise`'s generic `BinaryOperator`/
  // `UnaryOperator`/`CastInst` rule: apply the same scalar-element op once
  // per decomposed component instead of building a single, illegal
  // `<W x <N x T>>` result -- "Vectors become components, not nested
  // vectors" covers ordinary elementwise arithmetic on a vector exactly
  // like a `phi`/`select`/`shufflevector`. Every vector-typed operand of
  // one of these instructions has the same element count as the result
  // (an LLVM IR requirement), so all of a multi-operand op's operand
  // component lists line up component-for-component. A `CallInst`'s own
  // "operands" include its callee (the last one), which is never widened,
  // so `I.args()` is used instead for that case (roadmap
  // H6g-b-a-i-a-i-b's homogeneous vectorizable-intrinsic shape).
  auto *ICall = dyn_cast<CallInst>(&I);
  SmallVector<SmallVector<Value *, 4>, 2> OperandComponents;
  for (Value *Op : ICall ? iterator_range(ICall->arg_begin(), ICall->arg_end())
                          : iterator_range(I.op_begin(), I.op_end()))
    OperandComponents.push_back(
        Op->getType()->isVectorTy() ? getVectorComponents(Op, Builder)
                                     : SmallVector<Value *, 4>());

  Type *WideElemTy = FixedVectorType::get(
      cast<FixedVectorType>(I.getType())->getElementType(), WaveSize);
  unsigned NumComponents =
      cast<FixedVectorType>(I.getType())->getNumElements();

  SmallVector<Value *, 4> Components;
  for (unsigned C = 0; C != NumComponents; ++C) {
    auto ComponentOperand = [&](unsigned OpIdx) -> Value * {
      return OperandComponents[OpIdx].empty()
                 ? getWidened((ICall ? ICall->getArgOperand(OpIdx)
                                     : I.getOperand(OpIdx)),
                              Builder)
                 : OperandComponents[OpIdx][C];
    };
    Value *NewV = nullptr;
    if (auto *BO = dyn_cast<BinaryOperator>(&I)) {
      NewV = Builder.CreateBinOp(
          BO->getOpcode(), ComponentOperand(0),
          guardDivisor(*BO, ComponentOperand(1), Env.EntryMask, Builder),
          I.getName() + ".wide" + Twine(C));
    } else if (auto *Cast = dyn_cast<CastInst>(&I)) {
      NewV = Builder.CreateCast(Cast->getOpcode(), ComponentOperand(0),
                                WideElemTy, I.getName() + ".wide" + Twine(C));
    } else if (auto *Cmp = dyn_cast<CmpInst>(&I)) {
      // A vector `fcmp`/`icmp` (roadmap H6g-b-a-i-a-i-b): its `<N x i1>`
      // result decomposes into `N` per-component `<W x i1>` comparisons
      // exactly like a `BinaryOperator`'s two operands do -- `WideElemTy`
      // above is already `<W x i1>` here, since it is derived from `I`'s
      // own (boolean-vector) result type.
      NewV = Builder.CreateCmp(Cmp->getPredicate(), ComponentOperand(0),
                               ComponentOperand(1),
                               I.getName() + ".wide" + Twine(C));
    } else if (ICall) {
      // Roadmap H6g-b-a-i-a-i-b: a homogeneous "trivially vectorizable"
      // intrinsic call (`llvm.minnum`/`llvm.maxnum`/`llvm.smin`/
      // `llvm.smax`/...) over an already-decomposed divergent vector
      // operand -- the shape a GLSL `min`/`max`/`clamp` builtin over a
      // vec-typed resource-load result takes -- widens to the identical
      // intrinsic's `<W x elemT>` overload, called once per component,
      // mirroring `widenElementwise`'s equivalent uniform-broadcast case.
      // (Roadmap L266) An `ImmArg` parameter (e.g. `llvm.ctlz`/`cttz`'s
      // `i1 is_zero_poison` flag, the shape GLSL's `findMSB`/`findLSB`
      // over an `ivec2`/`ivec3`/`ivec4` operand takes) is passed through
      // unchanged for every component instead -- it is a shared immediate
      // constant, not a per-component operand, and is never itself
      // vector-typed or widened.
      Intrinsic::ID ID = ICall->getCalledFunction()->getIntrinsicID();
      // (Roadmap L456) `llvm.is.fpclass.vNfM(<N x fM>, i32 immarg) ->
      // <N x i1>`'s overloaded type is its float operand (argument 0),
      // not its `i1`-element result -- unlike every other intrinsic this
      // widening loop otherwise handles, where the result's own element
      // type (`WideElemTy`, derived from `I.getType()`) is exactly the
      // overload to re-declare. Using `WideElemTy` (here, `<W x i1>`)
      // for this call would wrongly declare `llvm.is.fpclass` as if its
      // float operand were itself `i1`-typed. `getDivergentCallOverloadShape`
      // already records this via `PrimaryOperandIndex = 0`; the overload
      // instead comes from the wide operand's own type, matching
      // `flushSubnormalToZero`'s (L456) `is.fpclass` calls over a
      // vector-typed f32 operand (e.g. a `float4` resource load).
      Type *CallOverloadTy = WideElemTy;
      if (ID == Intrinsic::is_fpclass)
        CallOverloadTy = ComponentOperand(0)->getType();
      Function *WideCallee = Intrinsic::getOrInsertDeclaration(
          NewF->getParent(), ID, {CallOverloadTy});
      SmallVector<Value *, 4> WideArgs;
      for (unsigned OpIdx = 0, E = ICall->arg_size(); OpIdx != E; ++OpIdx)
        WideArgs.push_back(ICall->paramHasAttr(OpIdx, Attribute::ImmArg)
                               ? ICall->getArgOperand(OpIdx)
                               : ComponentOperand(OpIdx));
      NewV = Builder.CreateCall(WideCallee, WideArgs,
                                I.getName() + ".wide" + Twine(C));
    } else {
      auto *UO = cast<UnaryOperator>(&I);
      NewV = Builder.CreateUnOp(UO->getOpcode(), ComponentOperand(0),
                               I.getName() + ".wide" + Twine(C));
    }
    Components.push_back(NewV);
  }

  WidenedVectorComponents[&I] = std::move(Components);
  ToErase.push_back(&I);
}

void FunctionWidener::widenVectorReduce(CallInst &CI, IRBuilder<> &Builder) {
  // Roadmap H6g-b-a-i-a-i-b: fold a (possibly divergent, possibly
  // per-lane-decomposed) vector operand's `N` components together two at a
  // time with the same scalar op `getVectorComponents` retrieves them for
  // -- exactly the shape glslang's `all`/`any`-style GLSL builtins take
  // over a component-wise vector comparison
  // (`llvm.vector.reduce.and.v4i1(fcmp ole <4 x float> %a, %b)`), confirmed
  // against a real failing `dEQP-VK.mesh_shader.ext.in_out.32_bits_only`
  // case. `getVectorComponents` already handles either a genuinely
  // divergent, decomposed operand or a uniform one transparently, so this
  // widens correctly either way. Unlike every other `widen*` helper here,
  // the *result* is not itself vector-typed (an `llvm.vector.reduce.*`
  // call always returns its vector operand's scalar element type) -- one
  // `<W x T>` lane-wise scalar result, recorded in the ordinary `Widened`
  // map exactly like any other divergent scalar-typed value's widened
  // form, not `WidenedVectorComponents`.
  SmallVector<Value *, 4> Components =
      getVectorComponents(CI.getArgOperand(0), Builder);
  Intrinsic::ID ID = CI.getCalledFunction()->getIntrinsicID();
  Value *Acc = Components[0];
  for (Value *Rhs : ArrayRef(Components).drop_front()) {
    switch (ID) {
    case Intrinsic::vector_reduce_and:
      Acc = Builder.CreateAnd(Acc, Rhs);
      break;
    case Intrinsic::vector_reduce_or:
      Acc = Builder.CreateOr(Acc, Rhs);
      break;
    case Intrinsic::vector_reduce_xor:
      Acc = Builder.CreateXor(Acc, Rhs);
      break;
    case Intrinsic::vector_reduce_add:
      Acc = Builder.CreateAdd(Acc, Rhs);
      break;
    case Intrinsic::vector_reduce_mul:
      Acc = Builder.CreateMul(Acc, Rhs);
      break;
    case Intrinsic::vector_reduce_smax:
      Acc = Builder.CreateBinaryIntrinsic(Intrinsic::smax, Acc, Rhs);
      break;
    case Intrinsic::vector_reduce_smin:
      Acc = Builder.CreateBinaryIntrinsic(Intrinsic::smin, Acc, Rhs);
      break;
    case Intrinsic::vector_reduce_umax:
      Acc = Builder.CreateBinaryIntrinsic(Intrinsic::umax, Acc, Rhs);
      break;
    case Intrinsic::vector_reduce_umin:
      Acc = Builder.CreateBinaryIntrinsic(Intrinsic::umin, Acc, Rhs);
      break;
    default:
      llvm_unreachable(
          "isSupportedVectorReduceIntrinsic accepted an unhandled ID");
    }
  }
  Acc->setName(CI.getName() + ".wide");
  // (roadmap L7t) Unlike the `all`/`any`-over-a-divergent-comparison shape
  // this function was originally written for (where `CI`'s own remaining
  // uses are always another divergent instruction that resolves its
  // operand explicitly via `getWidened`/`Widened`, never `CI`'s raw SSA
  // use), the same reduce-intrinsic shape can also feed a genuinely
  // *uniform* consumer -- e.g. `subgroupAllEqual`'s own
  // `AllEqualConversionPattern`-emitted `llvm.vector.reduce.and` (see
  // `widenWaveCall`'s own `WaveCallKind::AllEqual` comment), whose result
  // stays wave-uniform regardless of its operand's divergence. A uniform
  // consumer is left "exactly as it is" by `widenInstruction`'s generic
  // fallback (see that function's own comment), meaning it never queries
  // `Widened` at all and still needs `CI`'s *raw* SSA uses fixed up
  // directly -- exactly the same `ReadLane` precedent immediately above
  // (`widenWaveCall`) already established for a uniform result built from
  // a genuinely wide value.
  if (UI.isDivergentAtDef(&CI)) {
    Widened[&CI] = Acc;
  } else {
    Value *Scalar = Builder.CreateExtractElement(Acc, uint64_t{0});
    Scalar->takeName(&CI);
    CI.replaceAllUsesWith(Scalar);
  }
  ToErase.push_back(&CI);
}

// (Roadmap L89g) `bitcast <N x iM> %v to i(N*M)` over a divergent,
// per-lane-decomposed vector: the shape GLSL's `subgroupBallotBitCount`
// and the `gl_Subgroup{Eq,Ge,Gt,Le,Lt}Mask` builtins take once their
// `uvec4` ballot mask is folded back into one wide integer to be
// popcounted, shifted or compared.
//
// Unlike every other `CastInst`, this one's result is a *scalar*, so
// `widenVectorElementwise`'s component-for-component rule cannot express
// it: there is no per-component wide value to produce. Instead the `N`
// already-decomposed `<W x iM>` components are recomposed into a single
// `<W x i(N*M)>` by zero-extending each and OR-ing it into place at its
// own bit offset -- lane-wise exactly what the scalar `bitcast` meant for
// one lane. `bitcast`'s own element-to-byte ordering is the target's, so
// component 0 occupies the *least* significant bits on a little-endian
// target and the most significant ones on a big-endian target.
void FunctionWidener::widenVectorToScalarBitCast(BitCastInst &BC,
                                                 IRBuilder<> &Builder) {
  SmallVector<Value *, 4> Components =
      getVectorComponents(BC.getOperand(0), Builder);
  unsigned ElemBits = BC.getSrcTy()->getScalarSizeInBits();
  unsigned NumComponents = Components.size();
  auto *WideTy = FixedVectorType::get(BC.getDestTy(), WaveSize);
  // (Roadmap L184) A non-integer source element (e.g. `half`/`float`)
  // can't be the direct operand of a `zext`, so always reinterpret each
  // component as an equally-wide integer first -- a no-op cast when it
  // already was one.
  auto *WideIntElemTy =
      FixedVectorType::get(Builder.getIntNTy(ElemBits), WaveSize);
  bool IsLittleEndian = NewF->getDataLayout().isLittleEndian();

  Value *Acc = Constant::getNullValue(WideTy);
  for (unsigned C = 0; C != NumComponents; ++C) {
    Value *Component = Components[C];
    if (!Component->getType()->isIntOrIntVectorTy())
      Component = Builder.CreateBitCast(Component, WideIntElemTy);
    Value *Wide = Builder.CreateZExt(Component, WideTy);
    unsigned Shift = (IsLittleEndian ? C : NumComponents - 1 - C) * ElemBits;
    if (Shift != 0)
      Wide = Builder.CreateShl(
          Wide,
          ConstantInt::get(WideTy,
                           APInt(BC.getDestTy()->getIntegerBitWidth(), Shift)));
    Acc = C == 0 ? Wide : Builder.CreateOr(Acc, Wide);
  }
  Acc->setName(BC.getName() + ".wide");
  Widened[&BC] = Acc;
  ToErase.push_back(&BC);
}

// (Roadmap L89g) `bitcast iM to <N x i(M/N)>` over a divergent scalar: the
// exact inverse of `widenVectorToScalarBitCast`, and the shape a subgroup
// mask builtin (`gl_Subgroup{Eq,Ge,Gt,Le,Lt}Mask`) takes when its computed
// 128-bit value is repackaged into the `uvec4` the SPIR-V ballot ABI
// spells it as.
//
// This is the one vector-producing `CastInst` whose operand is a scalar, so
// `widenVectorElementwise`'s component-for-component rule cannot express it
// (it would build an invalid `bitcast <W x iM> to <W x i(M/N)>`, which is
// not even a legal cast). Instead the single `<W x iM>` widened operand is
// split into the `N` `<W x i(M/N)>` components the rest of the pass expects
// by shifting each component's bits down to the bottom and truncating --
// lane-wise exactly what the scalar `bitcast` meant for one lane, and the
// mirror of the zext/shift/or recomposition on the way back.
void FunctionWidener::widenScalarToVectorBitCast(BitCastInst &BC,
                                                 IRBuilder<> &Builder) {
  Value *Wide = getWidened(BC.getOperand(0), Builder);
  auto *DestTy = cast<FixedVectorType>(BC.getDestTy());
  unsigned NumComponents = DestTy->getNumElements();
  unsigned ElemBits = DestTy->getScalarSizeInBits();
  unsigned SrcBits = BC.getSrcTy()->getIntegerBitWidth();
  auto *WideSrcTy = cast<VectorType>(Wide->getType());
  Type *DestElemTy = DestTy->getElementType();
  // (Roadmap L184) A non-integer destination element (e.g. `half`/
  // `float`) can't be the direct target of a `trunc`, so always truncate
  // to an equally-wide integer first, then `bitcast` that integer
  // component to the real element type -- a no-op cast when it already
  // was one.
  auto *WideIntElemTy =
      FixedVectorType::get(Builder.getIntNTy(ElemBits), WaveSize);
  auto *WideElemTy = FixedVectorType::get(DestElemTy, WaveSize);
  bool IsLittleEndian = NewF->getDataLayout().isLittleEndian();

  SmallVector<Value *, 4> Components;
  for (unsigned C = 0; C != NumComponents; ++C) {
    unsigned Shift = (IsLittleEndian ? C : NumComponents - 1 - C) * ElemBits;
    Value *Bits = Wide;
    if (Shift != 0)
      Bits = Builder.CreateLShr(
          Bits, ConstantInt::get(WideSrcTy, APInt(SrcBits, Shift)));
    Value *Component = Builder.CreateTrunc(
        Bits, WideIntElemTy, BC.getName() + ".wide" + Twine(C));
    if (!DestElemTy->isIntegerTy())
      Component = Builder.CreateBitCast(Component, WideElemTy);
    Components.push_back(Component);
  }

  WidenedVectorComponents[&BC] = std::move(Components);
  ToErase.push_back(&BC);
}

// (Roadmap L134h) `bitcast <N x iA> %v to <M x iB> (M < N, N % M == 0,
// B == A * (N/M))` over a divergent, per-lane-decomposed vector: the
// shape a GLSL/SPIR-V-origin boolean-vector reduction idiom takes (e.g.
// `any(notEqual(a.xy, b.xy))`), reduced from a real `dEQP-VK.draw.
// renderpass.output_location.array` failure whose verify shader packs an
// `fcmp`'s `<4 x i1>` result pairwise into a `<2 x i2>` before pulling the
// one component actually needed back out with `extractelement`.
//
// This generalizes `widenVectorToScalarBitCast`'s recomposition (itself
// this shape's `M == 1` special case, whose destination is a bare
// scalar rather than a length-1 vector) to a genuinely vector
// destination: the `N` already-decomposed `<W x iA>` source components
// are grouped into `M` runs of `N/M`, each recomposed into one `<W x iB>`
// destination component by zero-extending and OR-ing every run member
// into place at its own bit offset -- lane-wise exactly what the scalar
// `bitcast` meant for one lane, and the same little/big-endian
// component-to-byte ordering `widenVectorToScalarBitCast`/
// `widenScalarToVectorBitCast` already use.
void FunctionWidener::widenVectorNarrowingBitCast(BitCastInst &BC,
                                                  IRBuilder<> &Builder) {
  SmallVector<Value *, 4> SrcComponents =
      getVectorComponents(BC.getOperand(0), Builder);
  auto *DestTy = cast<FixedVectorType>(BC.getDestTy());
  unsigned DestElts = DestTy->getNumElements();
  unsigned SrcElts = SrcComponents.size();
  unsigned Ratio = SrcElts / DestElts;
  unsigned ElemBits = BC.getSrcTy()->getScalarSizeInBits();
  auto *WideElemTy = FixedVectorType::get(DestTy->getElementType(), WaveSize);
  // (Roadmap L201(c)) A floating-point source element (e.g. `half`) has
  // no `zext` of its own -- reinterpret each already-widened component's
  // bit pattern as the equally-wide integer type first, exactly like
  // `widenVectorToScalarBitCast` already does for its own float-source
  // case.
  auto *WideSrcIntTy = FixedVectorType::get(
      IntegerType::get(BC.getContext(), ElemBits), WaveSize);
  bool IsLittleEndian = NewF->getDataLayout().isLittleEndian();

  SmallVector<Value *, 4> DestComponents;
  for (unsigned D = 0; D != DestElts; ++D) {
    Value *Acc = Constant::getNullValue(WideElemTy);
    for (unsigned R = 0; R != Ratio; ++R) {
      unsigned SrcIdx = D * Ratio + R;
      Value *SrcComponent = SrcComponents[SrcIdx];
      if (!SrcComponent->getType()->isIntOrIntVectorTy())
        SrcComponent = Builder.CreateBitCast(SrcComponent, WideSrcIntTy);
      Value *Wide = Builder.CreateZExt(SrcComponent, WideElemTy);
      unsigned Shift = (IsLittleEndian ? R : Ratio - 1 - R) * ElemBits;
      if (Shift != 0)
        Wide = Builder.CreateShl(
            Wide, ConstantInt::get(
                      WideElemTy,
                      APInt(DestTy->getScalarSizeInBits(), Shift)));
      Acc = R == 0 ? Wide : Builder.CreateOr(Acc, Wide);
    }
    Acc->setName(BC.getName() + ".wide" + Twine(D));
    DestComponents.push_back(Acc);
  }

  WidenedVectorComponents[&BC] = std::move(DestComponents);
  ToErase.push_back(&BC);
}

void FunctionWidener::widenElementwise(Instruction &I, IRBuilder<> &Builder) {
  if (auto *CI = dyn_cast<CallInst>(&I)) {
    // A divergent call to a "trivially vectorizable" LLVM intrinsic (see
    // `isElementwiseVectorizableIntrinsic` above) whose signature is a
    // single overloaded type shared by its return and every argument --
    // exactly the shape of a simple elementwise math libcall like
    // `llvm.sqrt.f32`, `llvm.log2.f32`, or `llvm.dx.frac.f32` ("Call to a
    // math libcall" in "Phase 4: Widening") -- widens directly to that
    // intrinsic's vector-typed overload, letting the host's own vectorized
    // math library/scalarizer handle it, rather than the generic
    // scalarization fallback below (whose per-lane clone would otherwise
    // try to broadcast/extract the callee itself, one of `I.operands()`).
    // A divergent call whose operand types are not all identical to its
    // result type ("not `Homogeneous`" below) is still widenable if
    // `getDivergentCallOverloadShape` recognizes its specific shape (e.g.
    // `llvm.is.fpclass`'s argument-0-driven overload, roadmap H124p, or
    // `llvm.ldexp`'s independently-overloaded `i32` exponent, roadmap
    // L121) -- any other shape remains unsupported.
    Function *Callee = CI->getCalledFunction();
    Intrinsic::ID ID =
        Callee ? Callee->getIntrinsicID() : Intrinsic::not_intrinsic;
    bool Homogeneous = ID != Intrinsic::not_intrinsic &&
                       llvm::all_of(CI->args(), [&](const Value *Arg) {
                         return Arg->getType() == I.getType();
                       });
    if (ID != Intrinsic::not_intrinsic &&
        isElementwiseVectorizableIntrinsic(ID) && Homogeneous) {
      Type *WideTy = FixedVectorType::get(I.getType(), WaveSize);
      // `OldF` has already been spliced into `NewF` and erased from its
      // module by `buildWidenedFunction` by the time this runs, so its
      // parent module is null; look the declaration up in `NewF`'s module
      // instead.
      Function *WideCallee =
          Intrinsic::getOrInsertDeclaration(NewF->getParent(), ID, {WideTy});
      SmallVector<Value *, 4> WideArgs;
      for (Value *Arg : CI->args())
        WideArgs.push_back(getWidened(Arg, Builder));
      Value *NewCall =
          Builder.CreateCall(WideCallee, WideArgs, I.getName() + ".wide");
      Widened[&I] = NewCall;
      ToErase.push_back(&I);
      return;
    }
    if (ID != Intrinsic::not_intrinsic &&
        isElementwiseVectorizableIntrinsic(ID)) {
      if (std::optional<DivergentCallOverloadShape> Shape =
              getDivergentCallOverloadShape(ID)) {
        Type *PrimaryTy =
            Shape->PrimaryOperandIndex
                ? FixedVectorType::get(
                      CI->getArgOperand(*Shape->PrimaryOperandIndex)
                          ->getType(),
                      WaveSize)
                : FixedVectorType::get(I.getType(), WaveSize);
        SmallVector<Type *, 2> Tys = {PrimaryTy};
        if (Shape->IndependentOperandIndex)
          Tys.push_back(FixedVectorType::get(
              CI->getArgOperand(*Shape->IndependentOperandIndex)->getType(),
              WaveSize));
        Function *WideCallee =
            Intrinsic::getOrInsertDeclaration(NewF->getParent(), ID, Tys);
        SmallVector<Value *, 4> WideArgs;
        for (unsigned Idx = 0, End = CI->arg_size(); Idx != End; ++Idx) {
          Value *Arg = CI->getArgOperand(Idx);
          // An `ImmArg`-attributed operand (e.g. `llvm.is.fpclass`'s
          // test-mask) is a compile-time constant, never a per-lane
          // vector operand, and is passed through unwidened.
          WideArgs.push_back(CI->paramHasAttr(Idx, Attribute::ImmArg)
                                  ? Arg
                                  : getWidened(Arg, Builder));
        }
        Value *NewCall =
            Builder.CreateCall(WideCallee, WideArgs, I.getName() + ".wide");
        Widened[&I] = NewCall;
        ToErase.push_back(&I);
        return;
      }
    }
    // (Roadmap L276) `llvm.assume`/`llvm.expect.iN` (`AssumeTrueConversion
    // Pattern`/`ExpectConversionPattern`, SPIRVToLLVMPatterns.cpp --
    // `VK_KHR_shader_expect_assume`) are both pure compiler hints with no
    // runtime-observable side effect of their own: `llvm.assume(i1 %cond)`
    // is UB only if `%cond` is false, never mandatory to preserve for
    // *correct* output, and `llvm.expect.iN(iN %val, iN %expected)`'s only
    // defined behavior (see "llvm.expect" in LangRef.md) is to return
    // `%val` completely unchanged -- `%expected` is never consulted for
    // anything but a branch-weight hint. Neither has any vector-typed
    // overload to widen a divergent (per-lane-different) operand to in
    // the first place (`Intrinsics.td` declares both scalar-only), so
    // widening either into a real per-lane masked/reduced call the way
    // e.g. `TaskPayloadAtomicRMW` does (roadmap L275) would need its own
    // bespoke masking logic purely to preserve an optimizer hint neither
    // intrinsic's own defined semantics require -- unlike a real memory
    // side effect, simply dropping the hint changes no observable
    // behavior, so that is what both do here.
    if (ID == Intrinsic::assume) {
      ToErase.push_back(&I);
      return;
    }
    if (ID == Intrinsic::expect) {
      Widened[&I] = getWidened(CI->getArgOperand(0), Builder);
      ToErase.push_back(&I);
      return;
    }
    Ctx.emitError("feme-cpu-simdize: unsupported divergent call to '" +
                  Twine(Callee ? Callee->getName() : "<indirect>") +
                  "' (roadmap milestone 7 does not cover a generic vector-call "
                  "rewrite)");
    HadError = true;
    return;
  }

  // Only compute an eager, flat `<W x T>` widening for a *scalar*-typed
  // operand here: the `BinaryOperator`/`CmpInst`/`CastInst`/`SelectInst`/
  // `UnaryOperator` cases just below are the only ones that consume
  // `WideOps` directly, and every one of them keeps a scalar-typed operand
  // scalar-typed except a same-width vector<->scalar `bitcast` (rare, and
  // still handled correctly since only *its* operand would ever be
  // vector-typed while its own result stays scalar here -- see
  // `widenInstruction`'s `isVectorTy()` gate routing every vector-*result*
  // case to `widenVectorElementwise` before this function ever runs).
  // A vector-typed operand (e.g. a whole `<4 x float>` value operand of a
  // divergently-indexed `store` -- roadmap H6n) is left unwidened here:
  // `getWidened` cannot widen it (a vector is not a valid vector element
  // type, so `getWidened(<4 x float> value)` would build an illegal
  // `<W x <4 x float>>`), and no branch below actually needs it --
  // anything reaching the final `widenScalarizedFallback` call widens its
  // own operands afresh, correctly routing a vector-typed one through
  // `getVectorComponents` instead.
  SmallVector<Value *, 4> WideOps;
  for (Value *Op : I.operands()) {
    WideOps.push_back(Op->getType()->isVectorTy() ? nullptr
                                                   : getWidened(Op, Builder));
  }

  Value *NewI = nullptr;
  if (auto *BO = dyn_cast<BinaryOperator>(&I)) {
    NewI = Builder.CreateBinOp(
        BO->getOpcode(), WideOps[0],
        guardDivisor(*BO, WideOps[1], Env.EntryMask, Builder),
        I.getName() + ".wide");
  } else if (auto *Cmp = dyn_cast<CmpInst>(&I)) {
    NewI = Builder.CreateCmp(Cmp->getPredicate(), WideOps[0], WideOps[1],
                             I.getName() + ".wide");
  } else if (auto *Cast = dyn_cast<CastInst>(&I)) {
    Type *WideTy = FixedVectorType::get(I.getType(), WaveSize);
    NewI = Builder.CreateCast(Cast->getOpcode(), WideOps[0], WideTy,
                              I.getName() + ".wide");
  } else if (isa<SelectInst>(&I)) {
    NewI = Builder.CreateSelect(WideOps[0], WideOps[1], WideOps[2],
                                I.getName() + ".wide");
  } else if (auto *UO = dyn_cast<UnaryOperator>(&I)) {
    NewI =
        Builder.CreateUnOp(UO->getOpcode(), WideOps[0], I.getName() + ".wide");
  } else {
    widenScalarizedFallback(I, Builder);
    return;
  }
  Widened[&I] = NewI;
  ToErase.push_back(&I);
}

void FunctionWidener::widenRuntimeBoundIndexCall(CallInst &Call,
                                                 IRBuilder<> &Builder) {
  if (!Env.BoundRanges || !Env.BoundRangeCount) {
    Ctx.emitError("runtime bound index requires the compute module opt-in");
    return;
  }
  Type *I32Ty = Builder.getInt32Ty();
  if (!BoundIndexResolver) {
    Module &M = *Builder.GetInsertBlock()->getModule();
    auto *Ty = FunctionType::get(
        I32Ty, {PointerType::get(Ctx, 0), I32Ty, I32Ty, I32Ty}, false);
    BoundIndexResolver = Function::Create(Ty, GlobalValue::InternalLinkage,
                                          "feme.cpu.bound.index.resolve", M);
    BoundIndexResolver->addFnAttr(Attribute::NoUnwind);
    BoundIndexResolver->addFnAttr(Attribute::WillReturn);
    BoundIndexResolver->setMemoryEffects(MemoryEffects::readOnly());
    auto *Entry = BasicBlock::Create(Ctx, "entry", BoundIndexResolver);
    auto *Valid = BasicBlock::Create(Ctx, "valid", BoundIndexResolver);
    auto *Invalid = BasicBlock::Create(Ctx, "invalid", BoundIndexResolver);
    IRBuilder<> B(Entry);
    Value *Table = BoundIndexResolver->getArg(0);
    Value *TableCount = BoundIndexResolver->getArg(1);
    Value *RangeID = BoundIndexResolver->getArg(2);
    Value *Index = BoundIndexResolver->getArg(3);
    B.CreateCondBr(
        B.CreateOr(B.CreateIsNull(Table), B.CreateICmpUGE(RangeID, TableCount)),
        Invalid, Valid);
    B.SetInsertPoint(Invalid);
    B.CreateRet(B.getInt32(UINT32_MAX));
    B.SetInsertPoint(Valid);
    auto *RangeTy = StructType::get(Ctx, {I32Ty, I32Ty});
    Value *Range = B.CreateGEP(RangeTy, Table, RangeID);
    Value *Base = B.CreateLoad(I32Ty, B.CreateStructGEP(RangeTy, Range, 0));
    Value *Count = B.CreateLoad(I32Ty, B.CreateStructGEP(RangeTy, Range, 1));
    Value *Sum = B.CreateAdd(B.CreateZExt(Base, B.getInt64Ty()),
                             B.CreateZExt(Index, B.getInt64Ty()));
    Value *OutOfRange =
        B.CreateOr(B.CreateICmpUGE(Index, Count),
                   B.CreateICmpUGT(Sum, B.getInt64(UINT32_MAX)));
    B.CreateRet(B.CreateSelect(OutOfRange, B.getInt32(UINT32_MAX),
                               B.CreateTrunc(Sum, I32Ty)));
  }
  Value *Indices = getWidened(Call.getArgOperand(1), Builder);
  Value *Result = PoisonValue::get(FixedVectorType::get(I32Ty, WaveSize));
  for (unsigned Lane = 0; Lane != WaveSize; ++Lane) {
    Value *Index =
        Builder.CreateExtractElement(Indices, Builder.getInt32(Lane));
    Value *Resolved = Builder.CreateCall(
        BoundIndexResolver,
        {Env.BoundRanges, Env.BoundRangeCount, Call.getArgOperand(0), Index});
    Result =
        Builder.CreateInsertElement(Result, Resolved, Builder.getInt32(Lane));
  }
  Widened[&Call] = Result;
  ToErase.push_back(&Call);
}

bool FunctionWidener::widenInstruction(Instruction &I, IRBuilder<> &Builder) {
  if (auto *CI = dyn_cast<CallInst>(&I)) {
    if (isRuntimeBoundResourceIndexCall(*CI)) {
      widenRuntimeBoundIndexCall(*CI, Builder);
      return true;
    }
    if (std::optional<MatchedResourceCall> Matched = matchResourceCall(*CI)) {
      widenResourceCall(*CI, *Matched, Builder);
      return true;
    }
    if (std::optional<MatchedImageCall> Matched = matchImageCall(*CI)) {
      widenImageCall(*CI, *Matched, Builder);
      return true;
    }
    if (std::optional<RayQueryOp> Op = matchLoweredRayQueryCall(*CI)) {
      widenRayQueryCall(*CI, *Op, Builder);
      return true;
    }
    if (std::optional<StringRef> Op = matchLoweredLinAlgCall(*CI)) {
      widenLinAlgCall(*CI, *Op, Builder);
      return true;
    }
    if (isMaskAnyCall(*CI)) {
      widenMaskAny(*CI, Builder);
      return true;
    }
    if (widenCoopMatCall(*CI, Builder))
      return true;
    if (isMaskEntryHelperCall(*CI)) {
      Value *Helper = Builder.CreateAnd(
          Env.EntryMask, Builder.CreateNot(Env.SideEffectMask), "entry.helper");
      Widened[CI] = Helper;
      ToErase.push_back(CI);
      return true;
    }
    if (Function *Callee = CI->getCalledFunction();
        Callee && isSupportedVectorReduceIntrinsic(Callee->getIntrinsicID())) {
      widenVectorReduce(*CI, Builder);
      return true;
    }
    if (Function *Callee = CI->getCalledFunction(); Callee &&
        CI->getType()->isVectorTy() &&
        isElementwiseVectorizableIntrinsic(Callee->getIntrinsicID()) &&
        callNonImmArgsHaveType(CI, CI->getType())) {
      // Roadmap H6g-b-a-i-a-i-b: `llvm.minnum`/`llvm.maxnum`/`llvm.smin`/
      // `llvm.smax`/... over an already-decomposed divergent vector
      // operand (see `widenVectorElementwise`). Gated on `isDivergentAtDef`
      // exactly like every other producer/consumer shape below (roadmap
      // H6m): unlike the resource/image/masked-call shapes above, a
      // vector-typed elementwise-vectorizable intrinsic call has an
      // ordinary, un-widened equivalent when uniform (e.g. `{abs(v.xyz),
      // abs(v.w)}`'s `llvm.fabs.v3f32` over a uniform load, confirmed by
      // reducing a real `dEQP`-adjacent HLSL `abs.32.test` failure down to
      // its exact IR shape) -- widening it unconditionally here, ahead of
      // the general uniformity gate below, erased and replaced a value
      // that its own `extractelement` users, correctly gated on
      // uniformity, left unchanged, leaving them referencing a
      // since-erased (RAUW'd-to-poison) operand.
      if (UI.isDivergentAtDef(CI)) {
        widenVectorElementwise(*CI, Builder);
        return true;
      }
    }
    // (Roadmap L456) `llvm.is.fpclass.vNfM(<N x fM>, i32 immarg) ->
    // <N x i1>` is just as "elementwise vectorizable" as the homogeneous
    // case just above, but its mismatched result/operand element types
    // (`i1` vs. `fM`) never satisfy that case's own `callNonImmArgsHaveType`
    // check, so it needs this identical, dedicated gate -- the earlier-
    // dispatch counterpart of `widenInstruction`'s later general-cascade
    // gate (see that gate's own comment for the full rationale and the
    // crash this fixes).
    if (Function *Callee = CI->getCalledFunction(); Callee &&
        CI->getType()->isVectorTy() &&
        Callee->getIntrinsicID() == Intrinsic::is_fpclass) {
      if (UI.isDivergentAtDef(CI)) {
        widenVectorElementwise(*CI, Builder);
        return true;
      }
    }

    if (std::optional<MatchedMaskedMemOp> Matched = matchMaskedLoad(*CI)) {
      widenMaskedLoad(*CI, *Matched, Builder);
      return true;
    }
    if (std::optional<MatchedMaskedMemOp> Matched = matchMaskedStore(*CI)) {
      widenMaskedStore(*CI, *Matched, Builder);
      return true;
    }
    if (std::optional<MatchedMaskedAtomicRMW> Matched =
            matchMaskedAtomicRMW(*CI)) {
      widenMaskedAtomicRMW(*CI, *Matched, Builder);
      return true;
    }
    Intrinsic::ID ID = CI->getCalledFunction()
                           ? CI->getCalledFunction()->getIntrinsicID()
                           : Intrinsic::not_intrinsic;
    if (isGroupIdCall(ID)) {
      replaceGroupIdCall(*CI);
      return true;
    }
    if (isNumWorkgroupsCall(ID)) {
      replaceNumWorkgroupsCall(*CI);
      return true;
    }
    if (isSubgroupIdCall(ID)) {
      replaceSubgroupIdCall(*CI);
      return true;
    }
    if (isNumSubgroupsCall(ID)) {
      replaceNumSubgroupsCall(*CI);
      return true;
    }
    if (std::optional<BuiltinCallKind> Kind = classifyBuiltin(ID)) {
      widenBuiltin(*CI, *Kind, Builder);
      return true;
    }
    if (std::optional<WaveCallKind> Kind = classifyWaveCall(ID)) {
      widenWaveCall(*CI, *Kind, Builder);
      return true;
    }
    if (isMaskedOutputStoreCall(*CI)) {
      widenMaskedOutputStore(*CI, Builder);
      return true;
    }
    if (isMaskedStreamEmitCall(*CI)) {
      widenMaskedStreamEmit(*CI, Builder);
      return true;
    }
    if (isMaskedStreamCutCall(*CI)) {
      widenMaskedStreamCut(*CI, Builder);
      return true;
    }
    if (isMaskedTaskPayloadStoreCall(*CI)) {
      widenMaskedTaskPayloadStore(*CI, Builder);
      return true;
    }
    if (isMaskedTaskPayloadAtomicRMWCall(*CI)) {
      widenMaskedTaskPayloadAtomicRMW(*CI, Builder);
      return true;
    }
    if (isMaskedTaskPayloadAtomicCmpXchgCall(*CI)) {
      widenMaskedTaskPayloadAtomicCmpXchg(*CI, Builder);
      return true;
    }
    if (isMaskedSetMeshOutputsCall(*CI)) {
      widenMaskedSetMeshOutputs(*CI, Builder);
      return true;
    }
    if (isMaskedEmitMeshTasksCall(*CI)) {
      widenMaskedEmitMeshTasks(*CI, Builder);
      return true;
    }
    if (isReturnMasksCall(*CI)) {
      widenReturnMasks(*CI, Builder);
      return true;
    }
    feme::StageOpKind StageKind;
    if (isStageOpCall(*CI, &StageKind)) {
      switch (StageKind) {
      case feme::StageOpKind::InputLoad:
      case feme::StageOpKind::OutputLoad:
      case feme::StageOpKind::IsHelper:
      case feme::StageOpKind::DerivativeXFine:
      case feme::StageOpKind::DerivativeYFine:
      case feme::StageOpKind::DerivativeXCoarse:
      case feme::StageOpKind::DerivativeYCoarse:
      case feme::StageOpKind::QuadRead:
      case feme::StageOpKind::InterpolateAtCentroid:
      case feme::StageOpKind::InterpolateAtSample:
      case feme::StageOpKind::InterpolateAtOffset:
      case feme::StageOpKind::SubpassLoad:
      case feme::StageOpKind::TaskPayloadLoad:
      case feme::StageOpKind::TargetSamplePosition:
      case feme::StageOpKind::TargetSampleCount:
        widenStageOp(*CI, StageKind, Builder);
        return true;
      case feme::StageOpKind::OutputStore:
      case feme::StageOpKind::Discard:
      case feme::StageOpKind::Demote:
      case feme::StageOpKind::StreamEmit:
      case feme::StageOpKind::StreamCut:
      case feme::StageOpKind::TaskPayloadStore:
      case feme::StageOpKind::TaskPayloadAtomicRMW:
      case feme::StageOpKind::TaskPayloadAtomicCmpXchg:
      case feme::StageOpKind::SetMeshOutputs:
      case feme::StageOpKind::EmitMeshTasks:
      case feme::StageOpKind::NumStageOpKinds:
        break;
      }
    }
  }

  // An `atomicrmw` always needs scalarization, even when its own operands
  // classify as uniform: unlike a pure computation or an idempotent
  // uniform `store` (every lane writing the identical value to the
  // identical address, so one execution and `W` give the same final
  // memory content), an atomic read-modify-write's effect accumulates --
  // running it once instead of once per active lane silently undercounts
  // (see the P0 "masked" fix in `widenMaskedAtomicRMW`/
  // `getAtomicRMWIdentity` above, and `feme/test/Tools/feme-run/HLSL/
  // histogram.hlsl`, the roadmap step R2 regression test this fixes: a
  // groupshared counter every lane increments unconditionally is uniform
  // by every operand's own value, but must still execute once per lane).
  // A groupshared address gets its own scalarization
  // (`widenGroupSharedAtomicRMW`), which reuses a uniform address directly
  // per lane instead of `widenElementwise`'s generic broadcast-then-
  // extract (roadmap step R23; see that function's comment).
  // `AtomicCmpXchgInst` is handled by its own dedicated branch just below
  // (its `{T, i1}` aggregate result is never a fit for this scalar/vector
  // `AtomicRMWInst` path, groupshared or not).
  if (auto *RMW = dyn_cast<AtomicRMWInst>(&I)) {
    if (isGroupSharedPointerType(RMW->getPointerOperand()->getType()))
      widenGroupSharedAtomicRMW(*RMW, Builder);
    else
      widenElementwise(I, Builder);
    return true;
  }

  // See `widenGroupSharedAtomicCmpXchg`'s own comment: a groupshared
  // `cmpxchg`, like a groupshared `atomicrmw` above, always executes once
  // per lane and is scalarized directly rather than routed through the
  // generic elementwise fallback (which has no aggregate-result support).
  // A resource-heap `InterlockedCompareExchange` never reaches this pass
  // as a raw `cmpxchg` at all -- see `checkAggregateValueSupported`'s own
  // comment -- so no other address space has a real case to support yet.
  if (auto *CmpXchg = dyn_cast<AtomicCmpXchgInst>(&I)) {
    widenGroupSharedAtomicCmpXchg(*CmpXchg, Builder);
    return true;
  }

  // (Roadmap L84) See `widenMaskedAlloca`'s comment: a masked-load/masked-
  // store-touched local variable's `alloca` (and any `getelementptr`
  // chained off it) must be widened into real per-lane storage
  // regardless of the ordinary uniformity classification below, which has
  // no way to see that this address's *stored value* differs by lane.
  if (auto *AI = dyn_cast<AllocaInst>(&I)) {
    if (MaskedAllocas.contains(AI)) {
      widenMaskedAlloca(*AI, Builder);
      return true;
    }
  }
  if (auto *GEP = dyn_cast<GetElementPtrInst>(&I)) {
    if (!isGroupSharedPointerType(GEP->getPointerOperandType()) &&
        MaskedAllocas.contains(
            getUnderlyingAlloca(GEP->getPointerOperand()))) {
      widenMaskedAllocaGEP(*GEP, Builder);
      return true;
    }
  }
  // (Roadmap H111(b)) An unconditional, *not itself* masked, store into a
  // `MaskedAllocas` base -- e.g. the single uniform initializer store of a
  // local constant lookup table some other, genuinely masked access to
  // the same alloca also touches -- must still run once per lane, into
  // that lane's own now-separate storage, exactly like the alloca/GEP
  // cases just above; see `widenMaskedAllocaStore`'s own comment for why
  // this can't simply fall through to the ordinary uniformity gate below.
  // `!isAtomic()`, not `isSimple()`: a `Volatile`-decorated store must
  // still reach `widenMaskedAllocaStore` (which already forwards
  // `SI.isVolatile()` into each per-lane store it emits) rather than
  // falling through below -- see `collectMaskedAllocas`'s own comment.
  if (auto *SI = dyn_cast<StoreInst>(&I)) {
    if (!SI->isAtomic() &&
        !isGroupSharedPointerType(SI->getPointerOperandType()) &&
        MaskedAllocas.contains(getUnderlyingAlloca(SI->getPointerOperand()))) {
      widenMaskedAllocaStore(*SI, Builder);
      return true;
    }
  }
  // (Roadmap H170) The load-side dual of the store case just above: an
  // unconditional, *not itself* masked, read of a `MaskedAllocas` base
  // (e.g. `res = intermediateStore;` read back straight after an equally
  // unconditional, per-lane-divergent-valued store into the very same
  // local) must likewise run once per lane, from that lane's own
  // now-separate storage, rather than falling through to the ordinary
  // uniformity gate below, which would read only lane 0's copy and
  // broadcast it -- see `widenMaskedAllocaLoad`'s own comment.
  if (auto *LI = dyn_cast<LoadInst>(&I)) {
    if (!LI->isAtomic() &&
        !isGroupSharedPointerType(LI->getPointerOperandType()) &&
        MaskedAllocas.contains(getUnderlyingAlloca(LI->getPointerOperand()))) {
      widenMaskedAllocaLoad(*LI, Builder);
      return true;
    }
  }

  // (Roadmap L191(a)) `L134(c)`/`L191` each added a narrow, hand-written
  // special case here for one specific consumer instruction *type*
  // (`ExtractElementInst`, then `ShuffleVectorInst`/`InsertElementInst`)
  // reading a vector value an earlier, unconditionally-decomposing
  // producer (`widenMaskedAllocaLoad`, `widenMaskedLoad`) had *already*
  // force-decomposed into `WidenedVectorComponents` and erased,
  // regardless of whether `UI.isDivergentAtDef` judged that *producer*
  // itself divergent. Both were found the same way: `UI` judges the
  // *consumer* uniform too (from its own, genuinely-uniform-looking
  // operands -- the mask/address driving the producer's real divergence
  // isn't visible to a uniformity analysis over the consumer's own
  // operands), so it fell through to the general gate below,
  // misclassified "uniform: leave it exactly as it is", and was left
  // permanently referencing the since-erased producer -- silently
  // replaced with `poison` by `eraseFromParent` (`L134(c)` found reducing
  // `dEQP-VK.draw.renderpass.multiple_interpolation.*`'s own
  // all-transparent-black-pixel failure to this shape; `L191` found
  // reducing `dEQP-VK.graphicsfuzz.complex-nested-loops-and-call`'s own
  // all-black-pixel failure (expected red) to it, one producer over).
  //
  // A systematic audit of every `WidenedVectorComponents`-populating
  // producer in this file (roadmap `L191(a)`) found this is not confined
  // to those three instruction types: *any* instruction with at least one
  // operand already present in `WidenedVectorComponents` is exposed to
  // the identical bug if `UI` separately (and, by the same reasoning as
  // above, incorrectly) judges *it* uniform too -- a `select` between a
  // decomposed vector and an ordinary one, an arbitrary call taking a
  // decomposed vector argument directly, or a plain `store` of a whole
  // decomposed vector value, are all just as exposed, and none of them
  // had a special case here. Rather than keep hand-adding one more
  // narrow, per-instruction-type special case each time a new consumer
  // shape turns up, replace all three of the above with a single general
  // check instead: skip the ordinary gate for *any* instruction with a
  // decomposed operand, regardless of what `UI` says about the
  // instruction itself, and let it fall through to whichever dispatch
  // case below already exists for its own concrete type. This is a strict
  // widening of which instructions reach that dispatch cascade (the new
  // condition below is a logical AND with the old one, so it can only add
  // early-return exceptions, never remove one that existed before), and
  // every dispatch case it can newly reach was individually confirmed
  // (roadmap `L191(a)`) to already reconstruct a decomposed operand
  // correctly and generically via `getVectorComponents`/`getWidened`,
  // independently of *why* it is being widened -- see `widenVectorSelect`,
  // `widenScalarizedFallback`, and the new homogeneous-intrinsic-`CallInst`
  // dispatch case added below for `widenVectorElementwise` alongside this
  // change, which closes the one gap the audit did find in that cascade
  // (a vector-typed homogeneous "trivially vectorizable" intrinsic call,
  // e.g. `llvm.fabs.v3f32`, previously reached `widenElementwise`'s
  // scalar-only homogeneous-intrinsic path instead, which assumes `I`'s
  // own type is scalar and would build an illegal `<W x <N x T>>` nested
  // vector type for a vector-typed one).
  // (Roadmap L191(b)) A follow-up audit of every `WidenedAggregateComponents`
  // producer -- the struct/array analogue of `WidenedVectorComponents`,
  // deferred from `L191(a)`'s own vector-only pass -- found no *live* bug
  // of this kind on the aggregate side: `InsertValueInst`/
  // `ExtractValueInst`/`SelectInst`/`PHINode` are all already gated behind
  // this very check (so none of them can independently create hidden
  // divergence the way `widenMaskedLoad` does), and the one producer that
  // *is* dispatched unconditionally, ahead of this gate
  // (`widenGroupSharedAtomicCmpXchg`), is safe by construction --
  // `AtomicCmpXchgInst` is hard-coded `ValueUniformity::NeverUniform` in
  // `WaveUniformity.cpp`, so `UI.isDivergentAtDef` always judges it
  // divergent regardless of its own operands, and ordinary forward
  // divergence propagation then correctly classifies every consumer of
  // its result divergent too. `WidenedAggregateComponents` is nonetheless
  // added to this check anyway, for parity with the vector-side fix above
  // and as a zero-cost defense against a future aggregate producer being
  // added with `widenMaskedLoad`'s own unsafe (shape-only,
  // ahead-of-the-gate) pattern instead.
  bool AnyOperandDecomposed = llvm::any_of(I.operands(), [&](Use &U) {
    return WidenedVectorComponents.contains(U.get()) ||
           WidenedAggregateComponents.contains(U.get());
  });

  if (!AnyOperandDecomposed && !isDivergent(&I))
    return true; // Uniform, and no operand was force-decomposed: leave it
                 // exactly as it is.

  if (isa<CondBrInst>(I) || isa<UncondBrInst>(I) || isa<ReturnInst>(I))
    return true; // Handled/verified by checkSupportedControlFlow already.

  // A divergent groupshared `getelementptr`/`load`/`store` gets its own
  // widening rules (`widenGroupSharedGEP`/`Load`/`Store`) rather than the
  // generic elementwise/scalarization ones below, so
  // `feme::cpu::rewriteGroupSharedGlobals` sees a real vector access (or a
  // real gather/scatter) to retarget afterwards instead of a broadcast it
  // cannot see through (roadmap step R23).
  if (auto *GEP = dyn_cast<GetElementPtrInst>(&I)) {
    if (isGroupSharedPointerType(GEP->getPointerOperandType())) {
      widenGroupSharedGEP(*GEP, Builder);
      return true;
    }
  }

  if (auto *LI = dyn_cast<LoadInst>(&I)) {
    if (LI->isSimple() &&
        isGroupSharedPointerType(LI->getPointerOperandType())) {
      widenGroupSharedLoad(*LI, Builder);
      return true;
    }
  }

  if (auto *SI = dyn_cast<StoreInst>(&I)) {
    if (SI->isSimple() &&
        isGroupSharedPointerType(SI->getPointerOperandType())) {
      widenGroupSharedStore(*SI, Builder);
      return true;
    }
  }

  if (auto *IE = dyn_cast<InsertElementInst>(&I)) {
    widenInsertElement(*IE, Builder);
    return true;
  }

  if (auto *EE = dyn_cast<ExtractElementInst>(&I)) {
    widenExtractElement(*EE, Builder);
    return true;
  }

  if (auto *IV = dyn_cast<InsertValueInst>(&I)) {
    widenInsertValue(*IV, Builder);
    return true;
  }

  if (auto *EV = dyn_cast<ExtractValueInst>(&I)) {
    widenExtractValue(*EV, Builder);
    return true;
  }

  if (auto *SV = dyn_cast<ShuffleVectorInst>(&I)) {
    widenShuffleVector(*SV, Builder);
    return true;
  }

  if (auto *VSel = dyn_cast<SelectInst>(&I); VSel && I.getType()->isVectorTy()) {
    widenVectorSelect(*VSel, Builder);
    return true;
  }

  if (auto *ASel = dyn_cast<SelectInst>(&I);
      ASel && I.getType()->isAggregateType()) {
    widenAggregateSelect(*ASel, Builder);
    return true;
  }

  if (auto *BC = dyn_cast<BitCastInst>(&I);
      BC && isVectorToScalarIntBitCast(*BC)) {
    widenVectorToScalarBitCast(*BC, Builder);
    return true;
  }

  if (auto *BC = dyn_cast<BitCastInst>(&I);
      BC && isScalarToVectorIntBitCast(*BC)) {
    widenScalarToVectorBitCast(*BC, Builder);
    return true;
  }

  if (auto *BC = dyn_cast<BitCastInst>(&I);
      BC && isVectorNarrowingBitCast(*BC)) {
    widenVectorNarrowingBitCast(*BC, Builder);
    return true;
  }

  if (I.getType()->isVectorTy() &&
      (isa<BinaryOperator>(&I) || isa<UnaryOperator>(&I) ||
       isa<CastInst>(&I) || isa<CmpInst>(&I))) {
    widenVectorElementwise(I, Builder);
    return true;
  }

  // (Roadmap L191(a)) A vector-typed homogeneous "trivially vectorizable"
  // intrinsic call (e.g. `llvm.fabs.v3f32`) reaching *this* general
  // dispatch cascade -- rather than the identically-shaped, earlier check
  // in the initial `CallInst` dispatch block above, gated on
  // `UI.isDivergentAtDef(CI)` -- can now happen because of the
  // `AnyOperandDecomposed` gate-widening just above this function's own
  // general gate: a call itself classified uniform by `UI`, but taking a
  // `WidenedVectorComponents`-decomposed vector argument, no longer
  // early-returns there. `widenElementwise`'s own homogeneous-intrinsic
  // path (reached by falling all the way through to the bottom
  // `widenElementwise(I, Builder)` call below) assumes its `CallInst`'s
  // type is *scalar* (building a `<W x T>` overload from it) and would
  // build an illegal `<W x <N x T>>` nested vector type for a vector-typed
  // one instead -- route it to `widenVectorElementwise` here first, which
  // already handles this exact `CallInst`-over-vector-typed-arguments
  // shape correctly (each argument reconstructed generically via
  // `getVectorComponents`, independently of why it is being widened).
  if (auto *CI = dyn_cast<CallInst>(&I); CI && I.getType()->isVectorTy()) {
    if (Function *Callee = CI->getCalledFunction()) {
      Intrinsic::ID ID = Callee->getIntrinsicID();
      bool IsHomogeneousVectorizable =
          isElementwiseVectorizableIntrinsic(ID) &&
          callNonImmArgsHaveType(CI, I.getType());
      // (Roadmap L456) `llvm.is.fpclass.vNfM(<N x fM>, i32 immarg) ->
      // <N x i1>` reaches this same gate-widening dispatch (e.g. a
      // `float4` resource load's own result feeding a `flushSubnormalToZero`
      // in a shader whose vector decomposition is otherwise uniform until
      // this call) but, like the other two `is_fpclass`-specific gates
      // above (`checkVectorDecompositionSupported`'s consumer/producer
      // checks), never satisfies `IsHomogeneousVectorizable`'s equal-
      // types check -- without this, it would fall through to this
      // function's bottom-of-cascade `widenElementwise(I, Builder)` call,
      // whose own scalar-only homogeneous-intrinsic path would then try
      // to build an illegal `<W x <N x fM>>` nested-vector overload type
      // from `I.getType()` being a vector (the exact crash this
      // comment's commit fixes). Route it to `widenVectorElementwise`
      // instead, the same as the homogeneous case, which already special-
      // cases `is_fpclass`'s own argument-0-driven overload.
      if (IsHomogeneousVectorizable || ID == Intrinsic::is_fpclass) {
        widenVectorElementwise(I, Builder);
        return true;
      }
    }
  }

  // (Roadmap L266/L450) A `CallInst` to one of the four
  // `isOverflowArithIntrinsic` arithmetic-with-overflow intrinsics, or to
  // `isFrexpIntrinsic`'s `llvm.frexp`, has an aggregate result type, so --
  // like the vector-typed `CallInst` case just above -- it cannot fall
  // through to `widenElementwise`'s own scalar-only homogeneous-intrinsic
  // path (which would try to build an illegal `<W x {T, iN}>` aggregate-of-
  // vector type); route it to its own dedicated widening function instead,
  // gated by the same `checkAggregateValueSupported` acceptance any other
  // aggregate-typed producer already goes through.
  if (auto *CI = dyn_cast<CallInst>(&I); CI && I.getType()->isAggregateType()) {
    if (Function *Callee = CI->getCalledFunction()) {
      if (isOverflowArithIntrinsic(Callee->getIntrinsicID())) {
        widenOverflowArithIntrinsic(*CI, Builder);
        return true;
      }
      if (isFrexpIntrinsic(Callee->getIntrinsicID())) {
        widenFrexpIntrinsic(*CI, Builder);
        return true;
      }
    }
  }

  widenElementwise(I, Builder);
  return true;
}

Function *FunctionWidener::widen() {
  if (!checkSupportedControlFlow())
    return nullptr;
  if (!checkVectorDecompositionSupported())
    return nullptr;

  collectMaskedAllocas();
  computeForcedDivergentValues();

  NewF = buildWidenedFunction();

  ReversePostOrderTraversal<Function *> RPOT(NewF);

  // Pass 1: create every divergent PHI's widened stub, across the whole
  // function, before any other instruction is widened -- see
  // `fillWidenedPHIIncoming`'s comment for why a loop needs this to happen
  // strictly before pass 2, not interleaved with it the way milestone 4's
  // acyclic-only version of this function did.
  SmallVector<PHINode *, 8> DivergentPHIs;
  for (BasicBlock *BB : RPOT) {
    for (PHINode &PN : BB->phis()) {
      if (isDivergent(&PN))
        DivergentPHIs.push_back(&PN);
    }
  }
  for (PHINode *PN : DivergentPHIs) {
    if (PN->getType()->isVectorTy())
      createWidenedVectorPHIStub(*PN);
    else if (PN->getType()->isAggregateType())
      createWidenedAggregatePHIStub(*PN);
    else
      createWidenedPHIStub(*PN);
  }

  // Pass 2: widen every non-phi instruction. Reverse post-order is
  // sufficient here even for a loop body: only a `phi` can observe a value
  // defined later in this order (through a backedge), and every `phi` was
  // already given its final (empty) widened form in pass 1 above.
  for (BasicBlock *BB : RPOT) {
    for (Instruction &I : make_early_inc_range(*BB)) {
      if (isa<PHINode>(I))
        continue;
      IRBuilder<> Builder(&I);
      widenInstruction(I, Builder);
      // A `widen*` helper above may have diagnosed an unsupported
      // construct (see `HadError`'s comment) and returned without giving
      // `I` its usual `Widened`/`ToErase` entry. Bail out immediately
      // instead of letting pass 3 or the erasure loop below dereference
      // that missing entry.
      if (HadError)
        return nullptr;
    }
  }

  // Pass 3: fill in every widened PHI's incoming values, now that every
  // instruction anywhere in the function (including one reachable only
  // through a backedge) has its final widened form.
  for (PHINode *PN : DivergentPHIs) {
    if (PN->getType()->isVectorTy())
      fillWidenedVectorPHIIncoming(*PN);
    else if (PN->getType()->isAggregateType())
      fillWidenedAggregatePHIIncoming(*PN);
    else
      fillWidenedPHIIncoming(*PN, *cast<PHINode>(Widened[PN]));
  }

  // Every instruction being erased may still be used by another
  // soon-to-be-erased instruction: a loop header's old scalar `phi` and its
  // own backedge value can each hold a use of the other (the `phi`'s
  // incoming-from-latch operand uses the backedge value; that value's own
  // defining instruction may in turn use the `phi`) -- an honest cycle in
  // the old, soon-to-be-fully-replaced IR that no erasure order alone can
  // resolve. More generally, nothing about `NewF`'s block layout guarantees
  // a "uses before defs" erasure order either: `feme::cpu::LinearizePass`'s
  // "Flow"-style merge blocks routinely land earlier in a function's block
  // list than a cycle-exit block whose value they still use (LLVM requires
  // a def to dominate its uses, not to precede them in a function's block
  // list). Sever every remaining use of a to-be-erased instruction's result
  // up front, across the whole set, before erasing anything -- every read
  // of an old value that widening still needed (a widened `phi`'s old
  // incoming values, in pass 3 above; a resource call's stored-value
  // operand; ...) has already happened by this point, so nothing is lost,
  // and it makes every remaining erasure order equally safe.
  //
  // Roadmap H107: a to-be-erased instruction's *scalar* result can still
  // have a genuine remaining use here, not just the "honest cycle" case
  // the paragraph above describes -- a `phi` (or other instruction) this
  // pass's own `UI.isDivergentAtDef` correctly classified as uniform (see
  // e.g. `SPIRVPushConstantLoweringPass`'s own `push_const.value` merge
  // phi) is never widened or RAUW'd via `getWidened` at all (only
  // `DivergentPHIs`/divergent producers go through that path), yet one of
  // *its* incoming values can still be a masked load/store call this pass
  // unconditionally widens into a real `<W x T>` (`widenMaskedLoad`'s own
  // comment notwithstanding -- unlike the elementwise-vectorizable-
  // intrinsic case a few hundred lines up, whose `UI.isDivergentAtDef`
  // gate this mirrors, a masked load/store's own callee is this pass's own
  // opaque, always-widened `feme.cpu.masked.*` declaration, never a real
  // LLVM instruction a uniform consumer could keep referencing unwidened).
  // Blindly poisoning that remaining use silently zeroed out a real,
  // uniform value -- found reducing a `with_task_shader` CTS mesh-shader
  // failure down to a task shader's own `EmitMeshTasksEXT(pc.one, pc.one,
  // pc.one)` call reading a `poison` `pc.one` instead of the real,
  // uniform push-constant value, itself gathered under a divergent-shaped
  // but dynamically-uniform `if (pc.dimCoord == ...)` chain. For a value
  // this pass's own analysis already proved is uniform, meaning every
  // active lane necessarily agrees, *some* active lane of `Widened[I]`
  // is exactly the scalar value such a leftover use expects, recovered
  // instead of poisoned.
  //
  // Roadmap L118: which lane that is cannot simply be lane 0, though,
  // once `Widened[I]` can be sourced from genuinely independent per-lane
  // storage or a real masked gather (`MaskedAllocas`-widened via
  // `widenMaskedAllocaLoad`/`widenMaskedLoad`) -- unlike a compute/task/
  // mesh shader, whose `EntryMask` lane 0 is always a real invocation
  // (`feme::cpu::EntryWrapperPass`'s own `WavesPerGroup` loop bound
  // guarantees `wave_index * WaveSize < GroupSizeTotal` for every
  // iterated `wave_index`, see `buildEntryMask`'s own comment), a
  // fragment shader's own per-quad `EntryMask` (`FragmentWrapper.cpp`'s
  // `buildQuadMaskValue`) can leave lane 0 itself inactive -- a "helper"
  // invocation kept alive only for a covered quad-mate's derivatives,
  // never a real one. Broadcasting *that* lane's own masked-off
  // load/store slot (whatever passthru or stale garbage it holds)
  // instead of a real active lane's is exactly this row's bug (found
  // root-causing a real CTS regression, `dEQP-VK.graphicsfuzz.
  // cov-function-loop-condition-constant-array-always-false`, see
  // roadmap C8b/L118's own text for the full narrative).
  // `getFirstActiveLaneIndex` fixes this by deriving the lane to extract
  // from `EntryMask` itself -- always real, in every stage -- rather
  // than assuming lane 0, at zero behavior change for the compute-style
  // case (`EntryMask`'s lane 0 is always set there too).
  //
  // Only a use whose *user* survives this whole cleanup (is not itself a
  // `ToErase` entry) needs that real recovery, though: the "honest cycle"
  // case just above -- one `ToErase` entry using another -- only ever
  // needs its edge severed, never narrowed, because the user is about to
  // be erased (or fully replaced) in its own right regardless of what its
  // stale operand momentarily reads. Narrowing that edge anyway is not
  // merely wasted work: the new `extractelement` this builds is a real,
  // surviving instruction (nothing later erases it, since it is never
  // itself a `ToErase` entry) that can still read through a `ToErase`
  // pointer-typed producer -- e.g. a groupshared `getelementptr` -- into
  // exactly the "unsupported user" shape `feme::cpu::
  // rewriteGroupSharedGlobals` (this same pass's own final step) rejects,
  // even though the whole edge is dead code by construction. Building the
  // real narrowed value lazily, only once a genuine surviving use is
  // found, keeps every `ToErase`-to-`ToErase` edge exactly as harmlessly
  // poisoned as before this fix.
  SmallPtrSet<Instruction *, 32> ErasedSet(ToErase.begin(), ToErase.end());
  for (Instruction *I : ToErase) {
    if (I->getType()->isVoidTy() || I->use_empty())
      continue;
    Value *UniformReplacement = nullptr;
    for (Use &U : llvm::make_early_inc_range(I->uses())) {
      if (ErasedSet.contains(cast<Instruction>(U.getUser()))) {
        U.set(PoisonValue::get(I->getType()));
        continue;
      }
      if (!UniformReplacement) {
        // A `phi` must stay grouped with every other `phi` at its
        // block's own top (LLVM's own well-formedness rule) --
        // inserting straight "before `I`" the way every non-`phi`
        // producer safely can would land this `extractelement`/
        // `insertelement` chain in the middle of that group whenever
        // another, later-in-the-group `phi` still follows `I` (exactly
        // `Linearize.cpp`'s own "live.merge"/"sideeffect.merge"
        // multi-`phi` merge blocks). The block's first *non*-`phi`
        // insertion point, mirroring `FunctionWidener::getWidened`'s own
        // identical `phi` special case a few hundred lines up, is always
        // both legal and -- because it dominates every instruction in
        // the block -- sufficient.
        IRBuilder<> B(isa<PHINode>(I) ? &*I->getParent()->getFirstInsertionPt()
                                      : I);
        auto It = Widened.find(I);
        if (It != Widened.end()) {
          UniformReplacement = B.CreateExtractElement(
              It->second, getFirstActiveLaneIndex(),
              I->getName() + ".uniform");
        } else if (auto VecIt = WidenedVectorComponents.find(I);
                   VecIt != WidenedVectorComponents.end()) {
          // (Roadmap L195) The vector analogue of the scalar case just
          // above: `I`'s own force-decomposed form left its `N`
          // components independently widened (`WidenedVectorComponents`)
          // rather than producing a single scalar `Widened` entry -- see
          // e.g. `widenMaskedLoad`'s/`widenMaskedAllocaLoad`'s own
          // vector-typed branch. A surviving use expects `I`'s original
          // narrow `<N x elemT>` value, so rebuild it one component at a
          // time: extract each component's own first-active-lane scalar
          // (the same real, entry-mask-derived lane the scalar case
          // above uses) and reassemble them with `insertelement`,
          // mirroring `getVectorComponents`'s opposite (broadcast a
          // uniform narrow vector out to `N` wide components) direction.
          Value *Lane = getFirstActiveLaneIndex();
          Value *Result = PoisonValue::get(I->getType());
          for (unsigned C = 0, E = VecIt->second.size(); C != E; ++C) {
            Value *Scalar = B.CreateExtractElement(
                VecIt->second[C], Lane,
                I->getName() + ".uniform.elt" + Twine(C));
            Result = B.CreateInsertElement(Result, Scalar, B.getInt32(C),
                                           I->getName() + ".uniform");
          }
          UniformReplacement = Result;
        } else {
          UniformReplacement = PoisonValue::get(I->getType());
        }
      }
      U.set(UniformReplacement);
    }
  }
  for (Instruction *I : llvm::reverse(ToErase))
    I->eraseFromParent();
  for (CallInst *Var : CoopMatVars) {
    Var->replaceAllUsesWith(Var->getArgOperand(0));
    Var->eraseFromParent();
  }

  // Canonicalize every groupshared (`addrspace(3)`) global's uses into a
  // `getelementptr` off `wave_groupshared`, now that widening has settled
  // -- see GroupShared.h's file comment for why this must run after the
  // walk above rather than before it, and roadmap milestone 9 for why it
  // lives here at all (Phase 6, `feme::cpu::EntryWrapperPass`, does the
  // actual allocation once every access has been canonicalized this way).
  GroupSharedLayout GSLayout = computeGroupSharedLayout(*NewF->getParent());
  if (!GSLayout.Offsets.empty() &&
      !rewriteGroupSharedGlobals(*NewF, Env.GroupShared, GSLayout))
    return nullptr;

  return NewF;
}

} // namespace

PreservedAnalyses SIMDizePass::run(Module &M, ModuleAnalysisManager &) {
  bool Changed = false;
  // Snapshot the functions to widen before mutating the module:
  // `FunctionWidener::widen` replaces a function with a new one (different
  // signature) appended at the end of `M`'s function list, which a
  // `make_early_inc_range` over that same list would otherwise walk into
  // and re-widen.
  SmallVector<Function *, 4> Entries;
  for (Function &F : M)
    if (!F.isDeclaration() && feme::isShaderEntryPoint(F))
      Entries.push_back(&F);

  for (Function *F : Entries) {
    unsigned W = resolveWaveSizeForFunction(*F, WaveSize);
    DominatorTree DT(*F);
    CycleInfo CI;
    CI.compute(*F);
    UniformityInfo UI = computeWaveUniformity(*F, DT, CI);

    FunctionWidener Widener(*F, W, UI);
    if (Widener.widen())
      Changed = true;
  }
  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}
