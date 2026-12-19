//===- EntryWrapper.cpp - CPU target Phase 6: group execution ------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Roadmap milestone 4's barrier-free wrapper (see EntryWrapper.h): given a
// widened, wave-lowered function with a `feme::cpu::WaveBodyEnv` (Phase 4's
// interface -- group id, wave index, entry mask, groupshared pointer, plus
// any resource/root-constant parameters `feme::cpu::ResourceLoweringPass`
// appended before it), this pass builds
//
//   void feme_cpu_entry_<name>(const FemeDispatchArgs *Args) {
//     for (w = 0; w < WavesPerGroup; ++w)
//       wave_body(<resource/root-constant fields from *Args>,
//                 Args->GroupID[0..2], w, entry_mask(w), groupshared);
//   }
//
// per "Phase 6: Group Execution and Barriers" and "Kernel ABI" in
// feme/docs/FeMeCPUDesign.md, where `WavesPerGroup` and `entry_mask` follow
// directly from the entry point's `hlsl.numthreads` dimensions and Phase 4's
// resolved wave size -- both compile-time constants, so `WavesPerGroup`
// needs no runtime computation and `entry_mask(w)` is a small vector
// comparison.
//
// Roadmap milestone 9 adds this pass's other two jobs:
//
//  - **Groupshared allocation**: `feme::cpu::SIMDizePass` (Phase 4) already
//    canonicalized every groupshared access into a `getelementptr` off the
//    wave body's `wave_groupshared` parameter (see GroupShared.h); this
//    pass computes the identical layout, allocates the backing buffer --
//    on the wrapper's own stack if it fits under `GroupSharedStackLimit`,
//    else from `FemeDispatchArgs::GroupShared` (a host-supplied buffer) --
//    zeroes it (roadmap milestone E13,
//    `VK_KHR_zero_initialize_workgroup_memory`) if any groupshared global in
//    the module requested it
//    (`GroupSharedLayout::NeedsZeroInit`), and erases the now-dead groupshared
//    globals once done with them.
//  - **Barrier region splitting**: a `..._with_group_sync` barrier
//    (`feme::cpu::matchBarrierCall`, see BarrierCalls.h) requires every
//    invocation in the group to arrive before any proceeds, which the wave
//    loop above cannot honor on its own -- it runs each wave to completion
//    before starting the next. `splitAtGroupSyncBarriers` below cuts the
//    wave body into one region per barrier and wraps *each* region in its
//    own wave loop, with a memory fence between consecutive loops (see
//    "Barriers" in "Phase 6"). A barrier with no group-sync requirement is
//    memory-ordering-only and needs no split: it becomes an in-place
//    `fence`.
//
// Roadmap step R5 (feme/docs/Roadmap.md) closes milestone 9's two
// remaining narrowings:
//
//  - **Values live across a barrier**: any SSA value defined in one
//    barrier-split region and used by a later one is spilled into a
//    per-wave context array (`spillValuesLiveAcrossBarriers` below) --
//    `[WavesPerGroup x SpillTy]`, allocated by the wrapper alongside
//    groupshared memory, indexed by `wave_index` -- rather than being
//    diagnosed: the defining region stores into its own slot right after
//    computing the value, and every later region reloads from the same
//    slot in place of the (now cross-function-invalid) original use. Every
//    region function gains a trailing `barrier_spill` parameter once any
//    value needs this.
//  - **Barriers inside a uniform loop**: `matchLoopShape` recognizes the
//    canonical header-tested loop shape a stride-halving reduction (or
//    similar) compiles to -- see `LoopShape`'s doc comment -- and
//    `buildWrapperForLoop` clones its header/latch (a pure, side-effect-
//    free scalar recurrence, safe to run once per iteration rather than
//    once per wave) directly into the wrapper as an ordinary scalar loop,
//    while the loop body's barrier-split regions each still run through
//    the usual per-wave `buildWaveLoop`, once per iteration (see "A barrier
//    inside a uniform loop" in "Phase 6: Group Execution and Barriers").
//    The loop's own induction variable(s) become a `loopvarN` parameter
//    threaded through every body region. Other nonlinear shapes use
//    per-wave continuations rather than cloning the recurrence.
//
// Roadmap step R24 closes milestone 9's remaining two narrowings:
//
//  - **Barrier inside a surviving branch**: `matchBranchShape` recognizes a
//    uniform two-way branch -- guaranteed uniform, since a divergent branch
//    a barrier could survive inside is already gone by this point
//    (`feme::cpu::LinearizePass`) -- whose arms are each a linear chain
//    (possibly empty, for a plain `if` with no `else`) reconverging at a
//    merge block with no phi of its own. `buildWrapperForBranch` clones
//    the branch's own uniform condition (computed once, not once per wave)
//    directly into the wrapper as an ordinary scalar `br`, and
//    barrier-splits each arm exactly like a straight-line wave body
//    (`splitArmAtBarriers`), with the wrapper's own real control flow
//    choosing which arm's wave loops run. A merge block with a phi (a
//    value one arm computes differently from the other, needed after the
//    branch) uses the continuation fallback instead of this hoisted-branch
//    path. A value live across a barrier *within* one arm
//    (not across the branch itself) is also still diagnosed, for the same
//    reason `buildWaveLoop`'s simple argument-name dispatch narrowed
//    milestone 9 in the first place: each arm would need its own spill
//    buffer, and there is only one `barrier_spill` parameter name to go
//    around.
//  - **A `phi` live across a barrier**: spilled exactly like any other
//    value (`spillValuesLiveAcrossBarriers` below), with its spill store
//    placed after its own block's last phi rather than immediately after
//    itself (a phi must stay grouped with any others at the top of a
//    block).
//
// Nonlinear multi-wave bodies outside these recognized shapes use a
// continuation: a per-wave context stores the resume point, cross-block
// registers, and fixed private allocations. Every wave runs to its next
// barrier or return before the wrapper starts another round. Single-wave
// bodies need only in-place fences. The existing specialized paths remain
// unchanged; continuation lowering rejects dynamic private allocations.
//
// The emitted `FemeDispatchArgs` field accesses assume an LLVM struct built
// from exactly feme/include/feme/Target/CPU/RuntimeABI.h's field types, in
// order, with ordinary (non-packed) LLVM struct layout -- which matches that
// header's C layout on every target FeMe supports today, the same
// implicit assumption feme::cpu::ResourceInfo's serialized layout and the
// runtime helper library's own mirrored struct make.
//
//===----------------------------------------------------------------------===//

#include "feme/Transforms/CPU/EntryWrapper.h"

#include "BarrierCalls.h"
#include "DispatchArgsLayout.h"
#include "GroupShared.h"
#include "feme/Core/ShaderStage.h"
#include "feme/Target/CPU/RuntimeABI.h"
#include "feme/Transforms/CPU/BoundResourceNormalization.h"
#include "feme/Transforms/CPU/RayCalls.h"
#include "feme/Transforms/CPU/SIMDize.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/ModRef.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/Local.h"
#include "llvm/Transforms/Utils/ValueMapper.h"

#include <array>
#include <optional>

using namespace llvm;
using namespace feme::cpu;

namespace feme::cpu {

std::string getEntrySymbolName(StringRef EntryName) {
  return ("feme_cpu_entry_" + EntryName).str();
}

} // namespace feme::cpu

namespace {

bool hasCooperativeExecution(const Module &M) {
  auto *Flag = mdconst::dyn_extract_or_null<ConstantInt>(
      M.getModuleFlag("feme.cpu.cooperative_execution"));
  return Flag && Flag->isOne();
}

Function *executionContinueFunction(Module &M) {
  LLVMContext &Ctx = M.getContext();
  Type *PtrTy = PointerType::get(Ctx, 0);
  Type *I32Ty = Type::getInt32Ty(Ctx);
  Type *I1Ty = Type::getInt1Ty(Ctx);
  auto *F = Function::Create(FunctionType::get(I1Ty, {PtrTy}, false),
                             GlobalValue::InternalLinkage,
                             "feme_cpu_execution_continue", M);
  F->addFnAttr("feme.cpu.execution.guard.helper");
  auto *Entry = BasicBlock::Create(Ctx, "entry", F);
  auto *Validate = BasicBlock::Create(Ctx, "validate", F);
  auto *Failed = BasicBlock::Create(Ctx, "failed", F);
  auto *Continue = BasicBlock::Create(Ctx, "continue", F);
  IRBuilder<> B(Entry);
  Value *Guard = F->getArg(0);
  B.CreateCondBr(B.CreateIsNull(Guard), Continue, Validate);
  B.SetInsertPoint(Validate);
  auto *GuardTy = StructType::get(Ctx, {PtrTy, PtrTy, PtrTy});
  Value *Callback = B.CreateLoad(PtrTy, B.CreateStructGEP(GuardTy, Guard, 0),
                                 "validate.callback");
  Value *Context =
      B.CreateLoad(PtrTy, B.CreateStructGEP(GuardTy, Guard, 2), "context");
  Value *Result = B.CreateCall(FunctionType::get(I32Ty, {PtrTy}, false),
                               Callback, {Context});
  B.CreateCondBr(B.CreateICmpEQ(Result, B.getInt32(0)), Continue, Failed);
  B.SetInsertPoint(Failed);
  Value *Record = B.CreateLoad(PtrTy, B.CreateStructGEP(GuardTy, Guard, 1),
                               "record.callback");
  B.CreateCall(FunctionType::get(B.getVoidTy(), {PtrTy, I32Ty}, false), Record,
               {Context, Result});
  B.CreateRet(B.getFalse());
  B.SetInsertPoint(Continue);
  B.CreateRet(B.getTrue());
  return F;
}

Function *appendExecutionGuard(Function &Old) {
  auto Env = getWaveBodyEnv(Old);
  Function *F = &Old;
  if (!Env || !Env->ExecutionGuard) {
    SmallVector<Type *, 16> Types(Old.getFunctionType()->params());
    Types.push_back(PointerType::get(Old.getContext(), 0));
    F = Function::Create(FunctionType::get(Old.getReturnType(), Types, false),
                         Old.getLinkage(), Old.getAddressSpace(), "",
                         Old.getParent());
    F->copyAttributesFrom(&Old);
    F->setComdat(Old.getComdat());
    SmallVector<std::pair<unsigned, MDNode *>, 4> Metadata;
    Old.getAllMetadata(Metadata);
    for (auto [Kind, Node] : Metadata)
      F->setMetadata(Kind, Node);
    F->splice(F->begin(), &Old);
    for (auto [Before, After] : zip(Old.args(), F->args())) {
      After.takeName(&Before);
      Before.replaceAllUsesWith(&After);
    }
    F->getArg(F->arg_size() - 1)->setName("wave_execution_guard");
    F->takeName(&Old);
    Old.replaceAllUsesWith(F);
    Old.eraseFromParent();
  }
  F->removeFnAttr(Attribute::NoReturn);
  F->removeFnAttr(Attribute::NoCallback);
  F->removeFnAttr(Attribute::NoFree);
  F->removeFnAttr(Attribute::NoSync);
  F->removeFnAttr(Attribute::NoRecurse);
  F->removeFnAttr(Attribute::WillReturn);
  F->removeFnAttr(Attribute::Speculatable);
  F->setMemoryEffects(MemoryEffects::unknown());
  return F;
}

void pollExecution(IRBuilder<> &B, Value *Guard, Function *Continue) {
  Function *F = B.GetInsertBlock()->getParent();
  auto *Running = BasicBlock::Create(F->getContext(), "execution.running", F);
  auto *Canceled = BasicBlock::Create(F->getContext(), "execution.canceled", F);
  B.CreateCondBr(B.CreateCall(Continue, {Guard}), Running, Canceled);
  IRBuilder<>(Canceled).CreateRetVoid();
  B.SetInsertPoint(Running);
}

void guardWaveLoops(Function &F, Value *Guard, Function *Continue) {
  DominatorTree DT(F);
  LoopInfo LI(DT);
  SmallVector<BasicBlock *, 8> Headers;
  for (Loop *L : LI.getLoopsInPreorder())
    Headers.push_back(L->getHeader());
  for (BasicBlock *Header : Headers) {
    Instruction *Insert = &*Header->getFirstInsertionPt();
    auto *Running = Header->splitBasicBlock(Insert, "execution.loop");
    Header->getTerminator()->eraseFromParent();
    IRBuilder<> B(Header);
    auto *Canceled =
        BasicBlock::Create(F.getContext(), "execution.canceled", &F);
    B.CreateCondBr(B.CreateCall(Continue, {Guard}), Running, Canceled);
    IRBuilder<>(Canceled).CreateRetVoid();
  }
}

/// The largest groupshared allocation this pass will place on the
/// wrapper's own stack; a shader declaring more falls back to a
/// host-supplied buffer (`FemeDispatchArgs::GroupShared`), per "Groupshared
/// memory" in "Phase 6: Group Execution and Barriers". 16 KiB matches the
/// smallest groupshared limit HLSL's source APIs guarantee (D3D11-class
/// hardware), a conservative choice for what's safe to put on a host
/// thread's stack.
constexpr uint64_t GroupSharedStackLimit = 16 * 1024;

/// The largest barrier-spill context (`[WavesPerGroup x SpillTy]`) the
/// wrapper places on its own stack. Host worker threads may have only the
/// platform-default stack (1 MiB on Windows), and a context holding large
/// entry-block allocas -- inline ray query state, for example -- for every
/// wave of a big group would overflow it; a larger one lives in the
/// host-supplied per-group buffer after the groupshared region instead.
constexpr uint64_t BarrierSpillStackLimit = 64 * 1024;

/// Builds the entry-mask lane comparison for wave \p W (see the file
/// comment above): lane `L` of wave `w` is active iff
/// `w * WaveSize + L < GroupSizeTotal`.
Value *buildEntryMask(IRBuilder<> &Builder, Value *W, unsigned WaveSize,
                      uint32_t GroupSizeTotal) {
  Type *I32Ty = Builder.getInt32Ty();
  Value *Base = Builder.CreateMul(W, ConstantInt::get(I32Ty, WaveSize));
  Value *WideBase = Builder.CreateVectorSplat(WaveSize, Base);
  SmallVector<Constant *, 32> Lanes;
  for (unsigned I = 0; I != WaveSize; ++I)
    Lanes.push_back(ConstantInt::get(I32Ty, I));
  Value *LaneIdx = Builder.CreateAdd(WideBase, ConstantVector::get(Lanes));
  Value *WideLimit = Builder.CreateVectorSplat(
      WaveSize, ConstantInt::get(I32Ty, GroupSizeTotal));
  return Builder.CreateICmpULT(LaneIdx, WideLimit);
}

/// The `FemeDispatchArgs`-derived values every wave-body call site needs,
/// gathered once in the wrapper's entry block (see `buildWrapper`).
struct WrapperEnv {
  Value *ExecutionGuard = nullptr;
  Function *ExecutionContinue = nullptr;
  Value *BoundRanges = nullptr;
  Value *BoundRangeCount = nullptr;
  /// `FemeDispatchArgs::RayContext` (or the task or mesh args' own),
  /// for a body with inline ray queries
  /// (see `feme::cpu::RayLoweringPass`).
  Value *RayContext = nullptr;
  Value *ResourceHeap;
  Value *ResourceHeapCount;
  Value *SamplerHeap;
  Value *SamplerHeapCount;
  Value *RootConstants;
  Value *RootConstantSize;
  /// The image heap/count (roadmap R30); see `ResourceCallEnv::ImageHeap`'s
  /// comment in ResourceCalls.h for why these are always loaded here even
  /// for a shader with no image access of its own.
  Value *ImageHeap;
  Value *ImageHeapCount;
  Value *GroupIDX;
  Value *GroupIDY;
  Value *GroupIDZ;
  /// This dispatch's own group-count triple (`FemeDispatchArgs::GroupCount`,
  /// roadmap H6o -- source of SPIR-V's `NumWorkgroups` builtin), the same
  /// value for every group in the dispatch, unlike `GroupIDX/Y/Z`.
  Value *GroupCountX;
  Value *GroupCountY;
  Value *GroupCountZ;
  /// This group's flat groupshared buffer -- either a stack `alloca` this
  /// pass created or `Args->GroupShared`, depending on
  /// `GroupSharedStackLimit` (see the file comment above).
  Value *GroupShared;
  /// This group's barrier-context spill buffer -- `ptr` to
  /// `[WavesPerGroup x SpillTy]`, one slot per wave -- or null if no SSA
  /// value is live across a barrier in this shader (see "Values live
  /// across a barrier" in the file comment above). Every wave of every
  /// region writes and reads only its own slot (index `wave_index`), so
  /// this needs no synchronization beyond the barrier's own fence.
  Value *BarrierSpill;
  Value *BarrierPending = nullptr;
  /// Host-supplied inline ray query storage for a wave body taking a
  /// `ray_query_storage` parameter (see `feme::cpu::RayLoweringPass`), and
  /// the byte stride between waves' regions (0 when every wave shares one
  /// region because the waves never interleave).
  Value *RayQueryStorage = nullptr;
  uint64_t RayQueryStorageStride = 0;

  /// The `FemeMeshArgs`-only fields `feme::cpu::MeshOutputWrapperPass`
  /// (roadmap H6c-a-a) appends to a mesh entry's wave body before this
  /// pass runs, or null for every non-mesh stage (see `buildWrapperEnv`'s
  /// own `IsMesh` parameter). See MeshOutputWrapper.h for what each one
  /// means; this pass only threads them through to the wave body by name,
  /// the same way it already does for `resource_heap`/`wave_groupshared`/
  /// etc. -- see `buildWaveLoop`'s dispatch below.
  Value *MeshVertexOutputLayout = nullptr;
  Value *MeshVertexOutputs = nullptr;
  Value *MeshPrimitiveOutputLayout = nullptr;
  Value *MeshPrimitiveOutputs = nullptr;
  Value *MeshMaxOutputVertices = nullptr;
  Value *MeshMaxOutputPrimitives = nullptr;
  /// (Roadmap H6c-a-a-i) `FemeMeshArgs::ActualVertexCount`/
  /// `ActualPrimitiveCount`, the pair of `uint32_t*` pointers a compiled
  /// entry's lowered `feme.stage.set_mesh_outputs` call writes through,
  /// threaded by name exactly like `MeshVertexOutputLayout` et al. above.
  Value *MeshActualVertexCount = nullptr;
  Value *MeshActualPrimitiveCount = nullptr;
  /// (Roadmap H6p) `FemeMeshArgs::DrawID`, SPIR-V's `DrawIndex` builtin
  /// (`gl_DrawID`): workgroup-uniform (unlike a vertex entry's own
  /// per-invocation `VertexID`/`InstanceID`), so threaded exactly like
  /// `MeshMaxOutputVertices` et al. above rather than per-lane.
  Value *MeshDrawID = nullptr;
  /// (Roadmap H29r) `FemeMeshArgs::PrimitiveIndices`, the flat
  /// primitive-major index array a lowered
  /// `SignatureSystemValue::PrimitiveIndices` output store writes through.
  Value *MeshPrimitiveIndices = nullptr;
  /// (Roadmap L30) `FemeMeshArgs::Payload`, the bound task stage's own
  /// payload bytes (or null if no task stage is bound), threaded through
  /// exactly like `MeshMaxOutputVertices` et al. above -- read-only here
  /// (only a task entry's own `Env.TaskPayload` below is ever written
  /// through), mirroring `TaskPayload`'s own comment but for the mesh
  /// stage's read side instead of the task stage's write side.
  Value *MeshPayload = nullptr;

  /// The `FemeTaskArgs`-only fields `feme::cpu::TaskPayloadWrapperPass`
  /// (roadmap H6c-a-b) appends to a task entry's wave body before this
  /// pass runs, or null for every non-task stage (see `buildWrapperEnv`'s
  /// own `IsTask` parameter), mirroring `MeshVertexOutputLayout` et al.
  /// above exactly.
  Value *TaskPayload = nullptr;
  Value *TaskMaxPayloadBytes = nullptr;
  /// (Roadmap H6s) `FemeTaskArgs::MeshGroupCount`, the `uint32_t*` pointer
  /// a compiled task entry's lowered `feme.stage.emit_mesh_tasks` call
  /// writes the requested mesh dispatch's 3D group count through --
  /// threaded exactly like `TaskPayload`/`TaskMaxPayloadBytes` above, and
  /// like `MeshActualVertexCount`/`ActualPrimitiveCount`, an output
  /// pointer rather than an input value.
  Value *TaskMeshGroupCount = nullptr;
  /// (Roadmap H6t) `FemeTaskArgs::DrawID`, SPIR-V's `DrawIndex` builtin
  /// (`gl_DrawID`): workgroup-uniform, mirroring `MeshDrawID` above
  /// exactly -- a task stage entry can read this builtin too, not only a
  /// mesh stage entry.
  Value *TaskDrawID = nullptr;
};

/// Builds the `FemeDispatchArgs`-derived values every region's wave loop
/// shares, and, if \p GSLayout is non-empty, this group's groupshared
/// buffer -- on the wrapper's own stack if it fits, else the host-supplied
/// `Args->GroupShared` (see the file comment above). If \p SpillTy is
/// non-null, also allocates the barrier-context spill buffer sized for
/// \p WavesPerGroup waves. If \p IsMesh, \p ArgsTy is actually
/// `getMeshArgsType`'s longer struct (see `WrapperEnv::MeshVertexOutputLayout`
/// et al.'s own comment), and this also loads its mesh-only fields; if
/// \p IsTask, \p ArgsTy is `getTaskArgsType`'s longer struct instead, and
/// this loads its own task-only fields (`WrapperEnv::TaskPayload`/
/// `TaskMaxPayloadBytes`/`TaskMeshGroupCount`/`TaskDrawID`) the same way.
/// \p IsMesh and
/// \p IsTask are never both true (a function is tagged with exactly one
/// `ShaderStage`).
WrapperEnv buildWrapperEnv(IRBuilder<> &Entry, StructType *ArgsTy, Value *Args,
                           const GroupSharedLayout &GSLayout,
                           StructType *SpillTy, uint32_t WavesPerGroup,
                           bool IsMesh = false, bool IsTask = false,
                           Function *ExecutionContinue = nullptr,
                           Align SpillAlign = Align(1),
                           bool ShareRayQueryStorage = false) {
  Type *PtrTy = PointerType::get(Entry.getContext(), 0);
  Type *I32Ty = Entry.getInt32Ty();
  Type *I32x3 = ArrayType::get(I32Ty, 3);

  WrapperEnv Env;
  if (!IsMesh && !IsTask &&
      hasRuntimeBoundResourceIndexing(*Entry.GetInsertBlock()->getModule())) {
    Env.BoundRanges = loadArgsField(Entry, ArgsTy, Args,
                                    DispatchArgsField::BoundRanges, PtrTy);
    Env.BoundRangeCount = loadArgsField(
        Entry, ArgsTy, Args, DispatchArgsField::BoundRangeCount, I32Ty);
  }
  if (!IsMesh && !IsTask &&
      hasCooperativeExecution(*Entry.GetInsertBlock()->getModule())) {
    Env.ExecutionGuard = loadArgsField(
        Entry, ArgsTy, Args, DispatchArgsField::ExecutionGuard, PtrTy);
    Env.ExecutionContinue = ExecutionContinue;
  }
  if (IsMesh || IsTask)
    Env.RayContext = Entry.CreateLoad(
        PtrTy,
        Entry.CreateStructGEP(ArgsTy, Args,
                              IsMesh ? MeshArgsFieldRayContext
                                     : TaskArgsFieldRayContext),
        "ray.context");
  else
    Env.RayContext = loadArgsField(Entry, ArgsTy, Args,
                                   DispatchArgsField::RayContext, PtrTy);
  Env.ResourceHeap = loadResourcesField(
      Entry, ArgsTy, Args, ShaderResourcesFieldResourceHeap, PtrTy);
  Env.ResourceHeapCount = loadResourcesField(
      Entry, ArgsTy, Args, ShaderResourcesFieldResourceHeapCount, I32Ty);
  Env.SamplerHeap = loadResourcesField(Entry, ArgsTy, Args,
                                       ShaderResourcesFieldSamplerHeap, PtrTy);
  Env.SamplerHeapCount = loadResourcesField(
      Entry, ArgsTy, Args, ShaderResourcesFieldSamplerHeapCount, I32Ty);
  Env.RootConstants = loadResourcesField(
      Entry, ArgsTy, Args, ShaderResourcesFieldRootConstants, PtrTy);
  Env.RootConstantSize = loadResourcesField(
      Entry, ArgsTy, Args, ShaderResourcesFieldRootConstantSize, I32Ty);
  Env.ImageHeap = loadResourcesField(Entry, ArgsTy, Args,
                                     ShaderResourcesFieldImageHeap, PtrTy);
  Env.ImageHeapCount = loadResourcesField(
      Entry, ArgsTy, Args, ShaderResourcesFieldImageHeapCount, I32Ty);
  Value *GroupIDVec =
      loadArgsField(Entry, ArgsTy, Args, DispatchArgsField::GroupID, I32x3);
  Env.GroupIDX = Entry.CreateExtractValue(GroupIDVec, 0);
  Env.GroupIDY = Entry.CreateExtractValue(GroupIDVec, 1);
  Env.GroupIDZ = Entry.CreateExtractValue(GroupIDVec, 2);
  Value *GroupCountVec = loadArgsField(Entry, ArgsTy, Args,
                                       DispatchArgsField::GroupCount, I32x3);
  Env.GroupCountX = Entry.CreateExtractValue(GroupCountVec, 0);
  Env.GroupCountY = Entry.CreateExtractValue(GroupCountVec, 1);
  Env.GroupCountZ = Entry.CreateExtractValue(GroupCountVec, 2);

  if (GSLayout.TotalSize == 0 || GSLayout.TotalSize > GroupSharedStackLimit) {
    Env.GroupShared = loadArgsField(Entry, ArgsTy, Args,
                                    DispatchArgsField::GroupShared, PtrTy);
  } else {
    AllocaInst *Buf = Entry.CreateAlloca(
        ArrayType::get(Entry.getInt8Ty(), GSLayout.TotalSize), nullptr,
        "groupshared");
    Buf->setAlignment(Align(GSLayout.Alignment));
    Env.GroupShared = Buf;
  }

  // `VK_KHR_zero_initialize_workgroup_memory` (roadmap milestone E13):
  // this group's flat buffer -- a fresh stack `alloca` above, or a
  // host-supplied one this dispatch's caller reuses across every group in
  // the same `vkCmdDispatch` (see `runDispatch` in
  // feme/lib/Vulkan/CommandBuffer.cpp) -- is otherwise left holding
  // whatever the host's allocator or a previous group's own invocation
  // happened to leave behind. Zeroing it here, once per group, is what
  // gives a `zero_initialized` groupshared global (`GSLayout.NeedsZeroInit`)
  // its own guarantee regardless of which of those two backing stores it
  // ended up in.
  if (GSLayout.NeedsZeroInit) {
    Entry.CreateMemSet(Env.GroupShared, Entry.getInt8(0), GSLayout.TotalSize,
                       Align(GSLayout.Alignment));
  }

  // Scratch placed after the groupshared region of the host-supplied
  // per-group buffer; each region is realigned at run time, since the host
  // only guarantees the groupshared alignment.
  Module &M = *Entry.GetInsertBlock()->getModule();
  uint64_t HostScratchEnd = GSLayout.TotalSize;
  auto AllocateHostScratch = [&](uint64_t Bytes, Align Alignment,
                                 const Twine &Name) -> Value * {
    Value *Base = loadArgsField(Entry, ArgsTy, Args,
                                DispatchArgsField::GroupShared, PtrTy);
    Value *Unaligned = Entry.CreateConstInBoundsGEP1_64(
        Entry.getInt8Ty(), Base, HostScratchEnd + Alignment.value() - 1);
    HostScratchEnd += Alignment.value() - 1 + Bytes;
    recordEntryWrapperGroupScratch(M, HostScratchEnd);
    return Entry.CreateIntrinsic(
        Intrinsic::ptrmask, {PtrTy, Entry.getInt64Ty()},
        {Unaligned, Entry.getInt64(~(Alignment.value() - 1))}, nullptr, Name);
  };

  Env.BarrierSpill = nullptr;
  if (SpillTy) {
    const DataLayout &DL = M.getDataLayout();
    Type *SpillArrayTy = ArrayType::get(SpillTy, WavesPerGroup);
    uint64_t SpillBytes = DL.getTypeAllocSize(SpillArrayTy).getFixedValue();
    Align Alignment =
        std::max({SpillAlign, DL.getPrefTypeAlign(SpillTy), Align(16)});
    if (SpillBytes > BarrierSpillStackLimit) {
      Env.BarrierSpill =
          AllocateHostScratch(SpillBytes, Alignment, "barrier.spill");
    } else {
      AllocaInst *Buf =
          Entry.CreateAlloca(SpillArrayTy, nullptr, "barrier.spill");
      Buf->setAlignment(Alignment);
      Env.BarrierSpill = Buf;
    }
  }

  if (std::optional<uint64_t> Bytes = getRayQueryHostStorageSize(M)) {
    Env.RayQueryStorageStride = ShareRayQueryStorage ? 0 : *Bytes;
    Env.RayQueryStorage = AllocateHostScratch(
        ShareRayQueryStorage ? *Bytes : *Bytes * WavesPerGroup,
        Align(FemeRayQueryStateAlign), "ray.query.storage");
  }

  if (IsMesh) {
    Env.MeshVertexOutputLayout = loadArgsField(
        Entry, ArgsTy, Args, MeshArgsFieldVertexOutputLayout, PtrTy);
    Env.MeshVertexOutputs =
        loadArgsField(Entry, ArgsTy, Args, MeshArgsFieldVertexOutputs, PtrTy);
    Env.MeshPrimitiveOutputLayout = loadArgsField(
        Entry, ArgsTy, Args, MeshArgsFieldPrimitiveOutputLayout, PtrTy);
    Env.MeshPrimitiveOutputs = loadArgsField(
        Entry, ArgsTy, Args, MeshArgsFieldPrimitiveOutputs, PtrTy);
    Env.MeshMaxOutputVertices = loadArgsField(
        Entry, ArgsTy, Args, MeshArgsFieldMaxOutputVertices, I32Ty);
    Env.MeshMaxOutputPrimitives = loadArgsField(
        Entry, ArgsTy, Args, MeshArgsFieldMaxOutputPrimitives, I32Ty);
    Env.MeshActualVertexCount = loadArgsField(
        Entry, ArgsTy, Args, MeshArgsFieldActualVertexCount, PtrTy);
    Env.MeshActualPrimitiveCount = loadArgsField(
        Entry, ArgsTy, Args, MeshArgsFieldActualPrimitiveCount, PtrTy);
    Env.MeshDrawID =
        loadArgsField(Entry, ArgsTy, Args, MeshArgsFieldDrawID, I32Ty);
    Env.MeshPrimitiveIndices = loadArgsField(
        Entry, ArgsTy, Args, MeshArgsFieldPrimitiveIndices, PtrTy);
    Env.MeshPayload =
        loadArgsField(Entry, ArgsTy, Args, MeshArgsFieldPayload, PtrTy);
  }
  if (IsTask) {
    Env.TaskPayload =
        loadArgsField(Entry, ArgsTy, Args, TaskArgsFieldPayload, PtrTy);
    Env.TaskMaxPayloadBytes =
        loadArgsField(Entry, ArgsTy, Args, TaskArgsFieldMaxPayloadBytes, I32Ty);
    Env.TaskMeshGroupCount =
        loadArgsField(Entry, ArgsTy, Args, TaskArgsFieldMeshGroupCount, PtrTy);
    Env.TaskDrawID =
        loadArgsField(Entry, ArgsTy, Args, TaskArgsFieldDrawID, I32Ty);
  }
  return Env;
}

/// Builds one region's wave loop -- `for (w = 0; w < WavesPerGroup; ++w)
/// RegionFn(..., w, entry_mask(w), ...);` -- branching into it from \p Pred
/// and returning its exit block, left with no terminator so the caller can
/// either chain a fence into the next region's loop or return. Block names
/// get \p Suffix appended (empty for the common single-region case, to
/// match the names milestone 4's tests already check for). \p LoopScalars,
/// if non-empty, supplies the current value of each "Barriers inside a
/// uniform loop" induction variable (see the file comment above), matched
/// by \p RegionFn's `loopvarN` parameters the same way every other
/// `WaveBodyEnv`/`barrier_spill` parameter is matched by name.
/// Every parameter name the wave-body call below knows how to supply an
/// argument for: the `feme::cpu::WaveBodyEnv` ABI `SIMDizePass` gives a
/// widened wave body, plus the `loopvarN` scalars `buildWrapperForLoop`
/// adds. `checkWaveBodyParameters` rejects anything else up front, so the
/// dispatch below can treat an unrecognized name as unreachable.
bool isKnownWaveBodyParameter(StringRef Name) {
  static constexpr StringLiteral Known[] = {
      "resource_heap",
      "resource_heap_count",
      "sampler_heap",
      "sampler_heap_count",
      "root_constants",
      "root_constant_size",
      "image_heap",
      "image_heap_count",
      "ray_context",
      "ray_query_storage",
      "wave_group_id_x",
      "wave_group_id_y",
      "wave_group_id_z",
      "wave_group_count_x",
      "wave_group_count_y",
      "wave_group_count_z",
      "wave_index",
      "wave_entry_mask",
      "wave_sideeffect_mask",
      "wave_groupshared",
      "wave_execution_guard",
      "wave_bound_ranges",
      "wave_bound_range_count",
      "barrier_spill",
      "barrier_pending",
      "mesh_vertex_output_layout",
      "mesh_vertex_outputs",
      "mesh_primitive_output_layout",
      "mesh_primitive_outputs",
      "mesh_max_output_vertices",
      "mesh_max_output_primitives",
      "mesh_actual_vertex_count",
      "mesh_actual_primitive_count",
      "mesh_draw_id",
      "mesh_primitive_indices",
      "mesh_payload",
      "task_payload",
      "task_max_payload_bytes",
      "task_mesh_group_count",
      "task_draw_id",
  };
  if (Name.starts_with("loopvar"))
    return true;
  return is_contained(Known, Name);
}

/// Diagnoses a wave body \p F carrying a parameter this pass has no
/// argument to supply -- an entry point that reached `SIMDizePass` with a
/// parameter of its own (a shader entry point takes none; its inputs
/// arrive through stage-IO or resource accesses), whose widened body
/// therefore keeps that parameter ahead of the `WaveBodyEnv` ABI ones.
/// Reported through the module's diagnostic handler, which
/// `feme::cpu::runPipeline`'s `ErrorDiagnosticGuard` turns into a clean
/// pipeline failure, rather than crashing in `buildWaveLoop`'s dispatch.
bool checkWaveBodyParameters(Function &F) {
  for (const Argument &Arg : F.args()) {
    if (isKnownWaveBodyParameter(Arg.getName()))
      continue;
    F.getContext().emitError(
        "feme-cpu-wrap-entry: function '" + F.getName() +
        "' has an unsupported parameter '" + Arg.getName() +
        "'; a shader entry point takes no parameters of its own");
    return false;
  }
  return true;
}

BasicBlock *buildWaveLoop(Function &Wrapper, BasicBlock *Pred,
                          Function &RegionFn, const WrapperEnv &Env,
                          unsigned WaveSize, uint32_t GroupSizeTotal,
                          uint32_t WavesPerGroup, const Twine &Suffix,
                          ArrayRef<Value *> LoopScalars = {}) {
  LLVMContext &Ctx = Wrapper.getContext();
  Type *I32Ty = Type::getInt32Ty(Ctx);

  BasicBlock *HeaderBB =
      BasicBlock::Create(Ctx, "wave.loop.header" + Suffix, &Wrapper);
  BasicBlock *BodyBB =
      BasicBlock::Create(Ctx, "wave.loop.body" + Suffix, &Wrapper);
  BasicBlock *ExitBB =
      BasicBlock::Create(Ctx, "wave.loop.exit" + Suffix, &Wrapper);

  IRBuilder<>(Pred).CreateBr(HeaderBB);

  IRBuilder<> Header(HeaderBB);
  PHINode *W = Header.CreatePHI(I32Ty, 2, "w" + Suffix);
  W->addIncoming(Header.getInt32(0), Pred);
  Value *Cond = Header.CreateICmpULT(W, Header.getInt32(WavesPerGroup),
                                     "wave.cond" + Suffix);
  Header.CreateCondBr(Cond, BodyBB, ExitBB);

  IRBuilder<> Body(BodyBB);
  Value *Mask = buildEntryMask(Body, W, WaveSize, GroupSizeTotal);

  SmallVector<Value *, 12> CallArgs;
  for (const Argument &Arg : RegionFn.args()) {
    if (Arg.getName() == "resource_heap")
      CallArgs.push_back(Env.ResourceHeap);
    else if (Arg.getName() == "resource_heap_count")
      CallArgs.push_back(Env.ResourceHeapCount);
    else if (Arg.getName() == "sampler_heap")
      CallArgs.push_back(Env.SamplerHeap);
    else if (Arg.getName() == "sampler_heap_count")
      CallArgs.push_back(Env.SamplerHeapCount);
    else if (Arg.getName() == "root_constants")
      CallArgs.push_back(Env.RootConstants);
    else if (Arg.getName() == "root_constant_size")
      CallArgs.push_back(Env.RootConstantSize);
    else if (Arg.getName() == "image_heap")
      CallArgs.push_back(Env.ImageHeap);
    else if (Arg.getName() == "image_heap_count")
      CallArgs.push_back(Env.ImageHeapCount);
    else if (Arg.getName() == RayContextParamName)
      CallArgs.push_back(Env.RayContext);
    else if (Arg.getName() == RayQueryStorageParamName)
      CallArgs.push_back(
          Env.RayQueryStorageStride
              ? Body.CreateGEP(
                    Body.getInt8Ty(), Env.RayQueryStorage,
                    Body.CreateMul(Body.CreateZExt(W, Body.getInt64Ty()),
                                   Body.getInt64(Env.RayQueryStorageStride)),
                    "ray.query.storage.wave")
              : Env.RayQueryStorage);
    else if (Arg.getName() == "wave_group_id_x")
      CallArgs.push_back(Env.GroupIDX);
    else if (Arg.getName() == "wave_group_id_y")
      CallArgs.push_back(Env.GroupIDY);
    else if (Arg.getName() == "wave_group_id_z")
      CallArgs.push_back(Env.GroupIDZ);
    else if (Arg.getName() == "wave_group_count_x")
      CallArgs.push_back(Env.GroupCountX);
    else if (Arg.getName() == "wave_group_count_y")
      CallArgs.push_back(Env.GroupCountY);
    else if (Arg.getName() == "wave_group_count_z")
      CallArgs.push_back(Env.GroupCountZ);
    else if (Arg.getName() == "wave_index")
      CallArgs.push_back(W);
    else if (Arg.getName() == "wave_entry_mask")
      CallArgs.push_back(Mask);
    else if (Arg.getName() == "wave_sideeffect_mask")
      CallArgs.push_back(Mask);
    else if (Arg.getName() == "wave_groupshared")
      CallArgs.push_back(Env.GroupShared);
    else if (Arg.getName() == "wave_execution_guard")
      CallArgs.push_back(Env.ExecutionGuard);
    else if (Arg.getName() == "wave_bound_ranges")
      CallArgs.push_back(Env.BoundRanges);
    else if (Arg.getName() == "wave_bound_range_count")
      CallArgs.push_back(Env.BoundRangeCount);
    else if (Arg.getName() == "barrier_spill")
      CallArgs.push_back(Env.BarrierSpill);
    else if (Arg.getName() == "barrier_pending")
      CallArgs.push_back(Env.BarrierPending);
    else if (Arg.getName() == "mesh_vertex_output_layout")
      CallArgs.push_back(Env.MeshVertexOutputLayout);
    else if (Arg.getName() == "mesh_vertex_outputs")
      CallArgs.push_back(Env.MeshVertexOutputs);
    else if (Arg.getName() == "mesh_primitive_output_layout")
      CallArgs.push_back(Env.MeshPrimitiveOutputLayout);
    else if (Arg.getName() == "mesh_primitive_outputs")
      CallArgs.push_back(Env.MeshPrimitiveOutputs);
    else if (Arg.getName() == "mesh_max_output_vertices")
      CallArgs.push_back(Env.MeshMaxOutputVertices);
    else if (Arg.getName() == "mesh_max_output_primitives")
      CallArgs.push_back(Env.MeshMaxOutputPrimitives);
    else if (Arg.getName() == "mesh_actual_vertex_count")
      CallArgs.push_back(Env.MeshActualVertexCount);
    else if (Arg.getName() == "mesh_actual_primitive_count")
      CallArgs.push_back(Env.MeshActualPrimitiveCount);
    else if (Arg.getName() == "mesh_draw_id")
      CallArgs.push_back(Env.MeshDrawID);
    else if (Arg.getName() == "mesh_primitive_indices")
      CallArgs.push_back(Env.MeshPrimitiveIndices);
    else if (Arg.getName() == "mesh_payload")
      CallArgs.push_back(Env.MeshPayload);
    else if (Arg.getName() == "task_payload")
      CallArgs.push_back(Env.TaskPayload);
    else if (Arg.getName() == "task_max_payload_bytes")
      CallArgs.push_back(Env.TaskMaxPayloadBytes);
    else if (Arg.getName() == "task_mesh_group_count")
      CallArgs.push_back(Env.TaskMeshGroupCount);
    else if (Arg.getName() == "task_draw_id")
      CallArgs.push_back(Env.TaskDrawID);
    else if (Arg.getName().starts_with("loopvar")) {
      unsigned N;
      bool Failed =
          Arg.getName().drop_front(strlen("loopvar")).getAsInteger(10, N);
      if (Failed || N >= LoopScalars.size())
      assert(!Failed && N < LoopScalars.size());
      (void)Failed;
      CallArgs.push_back(LoopScalars[N]);
    } else
      // Unreachable: `checkWaveBodyParameters` rejected every name this
      // dispatch does not handle before any wrapper was built.
      llvm_unreachable("unexpected wave-body parameter for EntryWrapperPass");
  }
  if (Env.ExecutionGuard)
    pollExecution(Body, Env.ExecutionGuard, Env.ExecutionContinue);
  Body.CreateCall(&RegionFn, CallArgs);
  if (Env.ExecutionGuard)
    pollExecution(Body, Env.ExecutionGuard, Env.ExecutionContinue);
  Value *WNext = Body.CreateAdd(W, Body.getInt32(1), "w.next" + Suffix);
  Body.CreateBr(HeaderBB);
  W->addIncoming(WNext, Body.GetInsertBlock());

  return ExitBB;
}

/// Maps `feme::cpu::BarrierMemoryScope` to the `fence`'s sync scope: a
/// group-only barrier orders groupshared memory only, which every wave of
/// this group already accesses on the same host thread in program order --
/// no cross-thread visibility is needed for that (see "Groupshared memory"
/// in "Phase 6"), so `SyncScope::SingleThread` suffices. `Device`/`All`
/// order the descriptor-heap-backed resource memory a *different* group,
/// running on a different host thread, may concurrently touch, and need
/// `SyncScope::System`. `Device` and `All` are not distinguished further
/// (see BarrierCalls.h's `BarrierMemoryScope` doc comment).
SyncScope::ID syncScopeFor(BarrierMemoryScope Scope) {
  return Scope == BarrierMemoryScope::Group ? SyncScope::SingleThread
                                            : SyncScope::System;
}

/// Replaces barriers needing no inter-wave convergence with in-place fences.
/// A single-wave group already executes all active lanes in lockstep, so its
/// group-sync barriers also need only their memory-ordering effects.
void replaceInPlaceBarriers(Function &F, bool SingleWave = false) {
  for (Instruction &I : make_early_inc_range(instructions(F))) {
    auto *CI = dyn_cast<CallInst>(&I);
    if (!CI)
      continue;
    std::optional<MatchedBarrier> Matched = matchBarrierCall(*CI);
    if (!Matched || (Matched->GroupSync && !SingleWave))
      continue;
    IRBuilder<> Builder(CI);
    Builder.CreateFence(AtomicOrdering::AcquireRelease,
                        syncScopeFor(Matched->MemoryScope));
    CI->eraseFromParent();
  }
}

/// Recreates \p F with one extra trailing parameter of type \p ExtraType
/// named \p ExtraName appended to its signature, moving every existing
/// block/instruction over unchanged -- the same technique
/// `feme::cpu::FunctionWidener::buildWidenedFunction` uses to append
/// `SIMDizePass`'s own trailing parameters (see SIMDize.cpp) -- and
/// replacing \p F in its module. \p F itself is erased; instructions and
/// basic blocks keep their identity (only \p F's own `Argument`s do not),
/// so any pointer into \p F's body other than to one of its old arguments
/// remains valid after this call.
std::pair<Function *, Argument *>
appendTrailingParam(Function &F, Type *ExtraType, const Twine &ExtraName) {
  SmallVector<Type *, 8> ParamTypes(F.getFunctionType()->params());
  ParamTypes.push_back(ExtraType);
  FunctionType *NewTy = FunctionType::get(F.getReturnType(), ParamTypes,
                                          F.getFunctionType()->isVarArg());
  Function *NewF = Function::Create(NewTy, F.getLinkage(), F.getAddressSpace(),
                                    "", F.getParent());
  NewF->copyAttributesFrom(&F);
  NewF->setComdat(F.getComdat());
  NewF->splice(NewF->begin(), &F);

  for (auto [OldArg, NewArg] : llvm::zip(F.args(), NewF->args())) {
    NewArg.takeName(&OldArg);
    OldArg.replaceAllUsesWith(&NewArg);
  }
  Argument *Extra = NewF->getArg(NewF->arg_size() - 1);
  Extra->setName(ExtraName);

  NewF->takeName(&F);
  F.replaceAllUsesWith(NewF);
  F.eraseFromParent();
  return {NewF, Extra};
}

// Forward declaration: `walkBarrierFreeArm` (roadmap L321) absorbs a
// nested barrier-free diamond/region via `matchBarrierFreeRegion`, defined
// further below.
BasicBlock *matchBarrierFreeRegion(BasicBlock *BB,
                                   SmallPtrSetImpl<BasicBlock *> &Visited,
                                   SmallVectorImpl<BasicBlock *> &Order);

/// Walks from \p Start following only single-successor unconditional
/// branches, appending every block visited to \p Order, stopping as soon
/// as a block already present in \p Visited is reached (either an arm's
/// reconvergence point with more than one predecessor, or -- roadmap
/// H72 -- a genuine loop backedge closing back to some earlier block in
/// the very walk that reached \p Start, e.g. \p Start's own containing
/// block for a direct self-loop) -- returned without being added to
/// \p Order -- or returning nullptr (not a shape `isLinearChain` can use)
/// if a cycle among blocks *not* already in \p Visited is found first,
/// the chain ends in anything other than an unconditional branch or a
/// roadmap-H94b nested loop-closing `CondBr` (see below) before
/// reconverging or closing, or any block visited contains a
/// `..._with_group_sync` barrier call: such a barrier would need its own
/// region split *inside* this one arm or loop, which this milestone's
/// flat, whole-region `outlineChain` has no way to represent (see
/// "Barrier inside a surviving branch" in the file comment above).
///
/// Roadmap H94b: `feme::cpu::SIMDizePass`'s own widening of a
/// divergent-trip-count loop (roadmap milestone 4) can produce a loop
/// whose real closing decision sits one level deeper than a plain
/// unconditional backedge -- an outer, uniform, compile-time-bounded
/// "for" loop (recognized directly by `isLinearChain`'s own top-level
/// walk) wrapping an inner, widened "is any lane still active"
/// reduction (`llvm.vector.reduce.or` feeding a `CondBr`) that is the
/// shape's *real* loop-closing test, reached only after this arm's own
/// straight walk through the uniform loop's barrier-free body. A `CondBr`
/// found mid-walk is tolerated in exactly this one shape: when precisely
/// one of its two successors is already in \p Visited (a backedge to an
/// established block, exactly like `isLinearChain`'s own top-level
/// `Succ0Seen != Succ1Seen` case), the walk simply continues from the
/// other, fresh successor instead of failing -- the loop-closing block
/// itself is appended to \p Order like any other barrier-free block
/// (still barrier-checked above), and whatever this walk eventually
/// reconverges or closes to afterward is unaffected.
///
/// Roadmap L321: a loop body is not always a plain straight chain before
/// it closes -- real DXC output routinely puts a barrier-free `if`/`if`-
/// `else` (or deeper nest) ahead of the backedge, e.g. `for (...) { if
/// (cond) ...; <store>; }`. When this walk's current block is itself a
/// barrier-free diamond/region header (neither successor already a
/// backedge to an established block -- `matchBarrierFreeRegion`'s own
/// shape), the whole region is absorbed into this arm and the walk
/// continues from its exit, rather than failing outright. The exit may
/// itself have more than one predecessor (the region's own internal
/// merge block) without that meaning a genuine external reconvergence:
/// the usual "stop at a 2+-predecessor block" rule only applies once none
/// of those predecessors were blocks this same arm just walked.
BasicBlock *walkBarrierFreeArm(BasicBlock *Start,
                               const SmallPtrSetImpl<BasicBlock *> &Visited,
                               SmallVectorImpl<BasicBlock *> &Order) {
  SmallPtrSet<BasicBlock *, 8> LocalVisited;
  BasicBlock *BB = Start;
  while (true) {
    bool StopsHere =
        BB->hasNPredecessorsOrMore(2) &&
        any_of(predecessors(BB),
               [&](BasicBlock *P) { return !LocalVisited.contains(P); });
    if (StopsHere || Visited.contains(BB))
      return BB;
    if (!LocalVisited.insert(BB).second)
      return nullptr;
    for (Instruction &I : *BB)
      if (auto *CI = dyn_cast<CallInst>(&I))
        if (std::optional<MatchedBarrier> Matched = matchBarrierCall(*CI);
            Matched && Matched->GroupSync)
          return nullptr;
    if (auto *Br = dyn_cast<UncondBrInst>(BB->getTerminator())) {
      Order.push_back(BB);
      BB = Br->getSuccessor(0);
      continue;
    }
    auto *CondBr = dyn_cast<CondBrInst>(BB->getTerminator());
    if (!CondBr)
      return nullptr;
    bool Succ0Seen = Visited.contains(CondBr->getSuccessor(0));
    bool Succ1Seen = Visited.contains(CondBr->getSuccessor(1));
    if (Succ0Seen != Succ1Seen) {
      Order.push_back(BB);
      BB = Succ0Seen ? CondBr->getSuccessor(1) : CondBr->getSuccessor(0);
      continue;
    }
    // Roadmap L321: neither successor is a backedge yet -- try this as a
    // nested barrier-free diamond/region before giving up; its exit
    // becomes this arm's next block to examine.
    SmallPtrSet<BasicBlock *, 8> Combined(Visited.begin(), Visited.end());
    Combined.insert(LocalVisited.begin(), LocalVisited.end());
    SmallVector<BasicBlock *, 8> RegionOrder;
    BasicBlock *Exit = matchBarrierFreeRegion(BB, Combined, RegionOrder);
    if (!Exit)
      return nullptr; // Neither a nested backedge, a fresh exit, nor a
                      // barrier-free region -- some other, unsupported
                      // branch shape.
    Order.push_back(BB);
    for (BasicBlock *RB : RegionOrder) {
      if (!LocalVisited.insert(RB).second)
        return nullptr; // A region block reachable from elsewhere too.
      Order.push_back(RB);
    }
    BB = Exit;
  }
}

/// Tries to match \p BB's own terminator as the header of a "safe
/// diamond": a uniform two-way `CondBr` whose two successors are each the
/// entry to their own barrier-free straight chain (`walkBarrierFreeArm`),
/// both reconverging at one common, not-yet-\p Visited merge block. On
/// success, both arms' blocks are appended to \p Order (and registered in
/// \p Visited) and the merge block is returned; returns nullptr (leaving
/// \p Order and \p Visited untouched) if \p BB's terminator is not a
/// `CondBr`, or the diamond does not reconverge this safely -- shared by
/// `isLinearChain`'s own identical "roadmap L45" case and
/// `matchLoopShape`'s body-chain walk (roadmap H154), since a diamond
/// like this can never itself need a region split -- it can only ever
/// land entirely inside whichever single region contains it, whether
/// that region is a whole straight-line function or one loop's own body
/// chain.
BasicBlock *matchSafeDiamond(BasicBlock *BB,
                             SmallPtrSetImpl<BasicBlock *> &Visited,
                             SmallVectorImpl<BasicBlock *> &Order) {
  auto *CondBr = dyn_cast<CondBrInst>(BB->getTerminator());
  if (!CondBr)
    return nullptr;
  BasicBlock *Succ0 = CondBr->getSuccessor(0);
  BasicBlock *Succ1 = CondBr->getSuccessor(1);
  SmallVector<BasicBlock *, 4> TrueOrder, FalseOrder;
  BasicBlock *TrueMerge = walkBarrierFreeArm(Succ0, Visited, TrueOrder);
  BasicBlock *FalseMerge = walkBarrierFreeArm(Succ1, Visited, FalseOrder);
  if (!TrueMerge || !FalseMerge || TrueMerge != FalseMerge ||
      Visited.contains(TrueMerge))
    return nullptr; // Not a safe diamond: let the caller fall back.
  for (BasicBlock *Arm : TrueOrder)
    if (!Visited.insert(Arm).second)
      return nullptr; // An arm block reachable from elsewhere too.
  for (BasicBlock *Arm : FalseOrder)
    if (!Visited.insert(Arm).second)
      return nullptr;
  Order.append(TrueOrder.begin(), TrueOrder.end());
  Order.append(FalseOrder.begin(), FalseOrder.end());
  return TrueMerge;
}

/// Tries to match \p BB's own terminator as the first header of an N-deep
/// short-circuit chain (roadmap L205): each header is a uniform two-way
/// `CondBr` whose *false* arm targets one shared merge block common to
/// every header in the chain, and whose *true* arm targets either the
/// next header (itself a private, single-predecessor `CondBr` with that
/// same false-arm merge block) or, for the chain's last link, the merge
/// block directly (a `br label`, no condition of its own) -- the shape
/// `dEQP-VK.memory_model.shared.16bit.*`'s source-level `&&`/`||` chains
/// of per-field equality checks routinely compile to. Unlike
/// `matchSafeDiamond`, an arm here computes no side effects of its own --
/// only each header's own condition -- so the shared merge block may
/// freely have a phi (one incoming value per header, typically the
/// boolean the whole chain is "short-circuiting" toward): this match, like
/// `matchSafeDiamond`, only cares about CFG shape and barrier-freedom, not
/// what the merge block's own phi (if any) combines. On success, returns
/// the shared merge block, having appended every header but \p BB (i.e.
/// every "next" link in the chain) to \p Order (and registered in
/// \p Visited); returns nullptr (leaving \p Order and \p Visited
/// untouched) if \p BB's terminator is not a `CondBr`, the chain is only
/// one header deep (a plain `if`, already `matchSafeDiamond`'s shape), or
/// the chain does not converge this way -- shared by `isLinearChain`'s own
/// "roadmap L45" diamond case, since a shape like this can never itself
/// need a region split: with no barrier anywhere inside, it can only ever
/// land entirely inside whichever single region contains it.
BasicBlock *matchShortCircuitChain(BasicBlock *BB,
                                   SmallPtrSetImpl<BasicBlock *> &Visited,
                                   SmallVectorImpl<BasicBlock *> &Order) {
  auto *CondBr = dyn_cast<CondBrInst>(BB->getTerminator());
  if (!CondBr)
    return nullptr;
  BasicBlock *Merge = CondBr->getSuccessor(1);
  BasicBlock *Next = CondBr->getSuccessor(0);
  SmallVector<BasicBlock *, 4> Chain;
  while (Next != Merge) {
    if (Visited.contains(Next) || Next->hasNPredecessorsOrMore(2))
      return nullptr; // Reachable from elsewhere: not a private chain link.
    for (Instruction &I : *Next)
      if (auto *CI = dyn_cast<CallInst>(&I))
        if (std::optional<MatchedBarrier> Matched = matchBarrierCall(*CI);
            Matched && Matched->GroupSync)
          return nullptr; // A barrier this shape can't split.
    Chain.push_back(Next);
    Instruction *Term = Next->getTerminator();
    if (auto *UncondBr = dyn_cast<UncondBrInst>(Term)) {
      if (UncondBr->getSuccessor(0) != Merge)
        return nullptr; // Not the chain's own closing link.
      Next = Merge;
      break;
    }
    auto *NextBr = dyn_cast<CondBrInst>(Term);
    if (!NextBr || NextBr->getSuccessor(1) != Merge)
      return nullptr; // Not another link sharing the same merge block.
    Next = NextBr->getSuccessor(0);
  }
  if (Chain.empty() || Visited.contains(Merge))
    return nullptr; // A single plain `if` is `matchSafeDiamond`'s shape.
  for (BasicBlock *Link : Chain)
    if (!Visited.insert(Link).second)
      return nullptr; // A chain link reachable from elsewhere too.
  Order.append(Chain.begin(), Chain.end());
  return Merge;
}

/// Tries to match \p BB's own terminator as the entry to a barrier-free
/// single-entry/single-exit region: an arbitrary acyclic nest of uniform
/// branches, none of whose blocks contains a group-sync barrier, all
/// reconverging at one common exit block (roadmap H163). This is the
/// general form of `matchSafeDiamond` -- real DXC output routinely emits
/// a chain of source-level `if`s as a multi-level merge that is not a
/// plain diamond -- and it is accepted for exactly the same reason: with
/// no barrier anywhere inside, such a region can only ever land entirely
/// inside whichever single region function contains it, so it never needs
/// a split of its own. On success, every block but \p BB and the exit
/// block is appended to \p Order (and registered in \p Visited) and the
/// exit block is returned; returns nullptr (leaving \p Order and
/// \p Visited untouched) otherwise.
BasicBlock *matchBarrierFreeRegion(BasicBlock *BB,
                                   SmallPtrSetImpl<BasicBlock *> &Visited,
                                   SmallVectorImpl<BasicBlock *> &Order) {
  if (!isa<CondBrInst>(BB->getTerminator()))
    return nullptr;
  SmallVector<BasicBlock *, 8> Local;
  SmallPtrSet<BasicBlock *, 8> InRegion;
  InRegion.insert(BB);
  SetVector<BasicBlock *> Pending;
  for (BasicBlock *S : successors(BB))
    Pending.insert(S);
  auto AllPredsInRegion = [&](BasicBlock *C) {
    return all_of(predecessors(C),
                  [&](BasicBlock *P) { return InRegion.contains(P); });
  };
  // Bounded so a pathological CFG cannot make this walk quadratic-ish on
  // every failed match attempt; well beyond any structurizer output.
  for (unsigned Step = 0; Step != 64; ++Step) {
    if (Pending.size() == 1 && AllPredsInRegion(Pending.front())) {
      BasicBlock *Exit = Pending.front();
      if (Visited.contains(Exit))
        return nullptr;
      for (BasicBlock *B : Local)
        if (!Visited.insert(B).second)
          return nullptr; // Reachable from outside this region too.
      Order.append(Local.begin(), Local.end());
      return Exit;
    }
    BasicBlock *Next = nullptr;
    for (BasicBlock *C : Pending)
      if (AllPredsInRegion(C)) {
        Next = C;
        break;
      }
    if (!Next || Visited.contains(Next))
      return nullptr;
    for (Instruction &I : *Next)
      if (auto *CI = dyn_cast<CallInst>(&I))
        if (std::optional<MatchedBarrier> Matched = matchBarrierCall(*CI);
            Matched && Matched->GroupSync)
          return nullptr;
    Instruction *Term = Next->getTerminator();
    if (!isa<UncondBrInst>(Term) && !isa<CondBrInst>(Term))
      return nullptr;
    Pending.remove(Next);
    Local.push_back(Next);
    InRegion.insert(Next);
    for (BasicBlock *S : successors(Next)) {
      if (InRegion.contains(S))
        return nullptr; // A backedge: this is a loop, not an acyclic region.
      Pending.insert(S);
    }
  }
  return nullptr;
}

/// Whether \p F's control flow is a single straight chain from its entry
/// block to a `ret`, filling \p Order with its blocks in that order if
/// so -- with two exceptions: a uniform two-way branch whose arms are
/// each a barrier-free straight chain (`walkBarrierFreeArm`) reconverging
/// at one common merge block is also accepted (roadmap L45), its header
/// and both arms appended to \p Order in turn before the walk continues
/// linearly from the merge block, since such a diamond can never itself
/// need a region split -- it can only ever land entirely inside whichever
/// single region contains it. So is a barrier-free natural loop (roadmap
/// H72): a `while` spin-wait (e.g. `while (flags[other] != 1u) { }`,
/// polling a groupshared flag another invocation writes) has no
/// compile-time-constant trip count at all, unlike `LoopShape`'s "pure
/// scalar recurrence" requirement, so it cannot use `matchLoopShape`'s
/// clone-the-recurrence-into-the-wrapper strategy. Such a loop's own
/// closing branch can appear in two places: directly at the two-way
/// branch under consideration here (one successor is some *earlier*
/// block already in \p Order, e.g. a header this same walk passed
/// through many blocks ago -- the shape `feme::cpu::SIMDizePass`'s own
/// mask-based handling of a divergent-trip-count loop like this one,
/// roadmap milestone 4, produces), or at the end of one of the two arms'
/// own `walkBarrierFreeArm` walk (that arm looping back to an
/// already-visited block instead of reconverging at a fresh merge point
/// -- the shape a `while` loop with a non-empty, straight-line body more
/// commonly compiles to, before any widening). Either way, once such a
/// closing point is found, if every block from it through the current
/// branch (already in \p Order) plus any newly-walked arm blocks contain
/// no barrier, the loop needs no split of its own for the identical
/// reason a diamond doesn't -- it can only ever land entirely inside
/// whichever single region contains it, whether or not its exit
/// condition is a compile-time-computable recurrence -- and the walk
/// simply continues from the branch's other successor (the loop's own
/// exit). If the span contains a barrier, this is not a shape either
/// exception above supports, and the walk fails same as it always has.
bool isLinearChain(Function &F, SmallVectorImpl<BasicBlock *> &Order) {
  SmallPtrSet<BasicBlock *, 8> Visited;
  DenseMap<BasicBlock *, unsigned> OrderIndex;
  auto hasBarrierInSpan = [&](unsigned FromIdx) {
    for (unsigned I = FromIdx, E = Order.size(); I != E; ++I)
      for (Instruction &SpanInst : *Order[I])
        if (auto *CI = dyn_cast<CallInst>(&SpanInst))
          if (std::optional<MatchedBarrier> Matched = matchBarrierCall(*CI);
              Matched && Matched->GroupSync)
            return true;
    return false;
  };
  BasicBlock *BB = &F.getEntryBlock();
  while (true) {
    if (!Visited.insert(BB).second)
      return false; // A cycle: not a loop-free chain.
    OrderIndex[BB] = Order.size();
    Order.push_back(BB);
    Instruction *Term = BB->getTerminator();
    if (isa<ReturnInst>(Term))
      break;
    if (auto *Br = dyn_cast<UncondBrInst>(Term)) {
      BB = Br->getSuccessor(0);
      continue;
    }
    auto *CondBr = dyn_cast<CondBrInst>(Term);
    if (!CondBr)
      return false; // Something other than a branch or a `ret`.

    BasicBlock *Succ0 = CondBr->getSuccessor(0);
    BasicBlock *Succ1 = CondBr->getSuccessor(1);
    bool Succ0Seen = Visited.contains(Succ0);
    bool Succ1Seen = Visited.contains(Succ1);
    if (Succ0Seen != Succ1Seen) {
      // Exactly one successor is a backedge to an earlier block in this
      // same chain: a barrier-free natural loop closing from `BB` back to
      // that block directly, per this function's own doc comment.
      BasicBlock *Header = Succ0Seen ? Succ0 : Succ1;
      BasicBlock *Exit = Succ0Seen ? Succ1 : Succ0;
      if (hasBarrierInSpan(OrderIndex.lookup(Header)))
        return false; // Barrier inside a loop this shape can't split.
      BB = Exit;
      continue;
    }

    // Neither successor is a backedge yet: try each as the entry to a
    // barrier-free straight chain that either reconverges with the other
    // (the L45 diamond) or itself closes a loop back to an earlier block
    // (a `while` loop with a non-empty body, closing one level deeper
    // than the branch under consideration here).
    for (unsigned I = 0; I != 2; ++I) {
      BasicBlock *BodyEntry = I == 0 ? Succ0 : Succ1;
      BasicBlock *OtherSucc = I == 0 ? Succ1 : Succ0;
      SmallVector<BasicBlock *, 4> ArmOrder;
      BasicBlock *ClosesTo = walkBarrierFreeArm(BodyEntry, Visited, ArmOrder);
      if (!ClosesTo || !Visited.contains(ClosesTo))
        continue; // Not a loop backedge (an unvisited, fresh merge block
                   // is `walkBarrierFreeArm`'s *other* stopping case,
                   // handled by the diamond attempt below instead).
      if (hasBarrierInSpan(OrderIndex.lookup(ClosesTo)))
        return false; // Barrier inside a loop this shape can't split.
      for (BasicBlock *Arm : ArmOrder)
        if (!Visited.insert(Arm).second)
          return false; // An arm block reachable from elsewhere too.
      for (BasicBlock *Arm : ArmOrder) {
        OrderIndex[Arm] = Order.size();
        Order.push_back(Arm);
      }
      BB = OtherSucc;
      goto ContinueOuterWalk;
    }

    {
      size_t OrderSizeBefore = Order.size();
      BasicBlock *Merge = matchSafeDiamond(BB, Visited, Order);
      if (!Merge)
        // Roadmap L205: not a plain diamond -- try the N-deep
        // short-circuit chain shape instead before giving up.
        Merge = matchShortCircuitChain(BB, Visited, Order);
      if (!Merge)
        return false; // Not a supported shape: fall back to diagnosing.
      for (size_t I = OrderSizeBefore, E = Order.size(); I != E; ++I)
        OrderIndex[Order[I]] = I;
      BB = Merge;
    }
  ContinueOuterWalk:;
  }
  // Every block reached by exactly one step from the last: if some block
  // was never visited, it either merges into this chain from elsewhere (a
  // second predecessor this walk didn't need to take) or is unreachable
  // dead code -- either way, not the simple chain this milestone supports.
  return Order.size() == F.size();
}

/// One region boundary: the memory scope its `..._with_group_sync` barrier
/// requested, used to pick the fence `feme::cpu::EntryWrapperPass` places
/// between the two regions' wave loops.
struct RegionBoundary {
  BarrierMemoryScope MemoryScope;
};

/// One genuinely per-lane loop induction whose recurrence is computed
/// inside a per-wave region, and so cannot be cloned into the wrapper's
/// own group-wide scalar loop the way an ordinary scalar induction is
/// (roadmap H159(b)). Such a value instead lives in the same
/// `[WavesPerGroup x SpillTy]` per-wave context array
/// `spillValuesLiveAcrossBarriers` already builds for values live across
/// a barrier: that array is allocated once outside the wrapper's loop, so
/// a slot in it persists across the loop's own backedge for free.
struct WavePersistentValue {
  /// The loop header's own phi, replaced by a reload at each of its uses
  /// inside a per-wave region.
  PHINode *HeaderPhi;
  /// The value the phi starts at, stored into every wave's slot once
  /// before the loop begins (at \c SeedInsertBefore). Usually a
  /// compile-time constant, but roadmap L425(a): a loop-invariant
  /// induction (\c NextValue is \c HeaderPhi itself) may instead carry a
  /// genuine, wave-lane-specific \c Value -- safe here, unlike for an
  /// ordinary \c LoopInduction cloned into the wrapper, because the seed
  /// store this builds still runs as per-wave code, before any region is
  /// outlined (see \c SeedInsertBefore).
  Value *InitialValue;
  /// The phi's own backedge value, stored back into the wave's slot right
  /// after it is computed -- unless it is \c HeaderPhi itself (roadmap
  /// L425(a): a loop-invariant induction, which needs no store-back at
  /// all, since the seeded value never changes). Every use of
  /// \c HeaderPhi is required either to precede this or to share its
  /// barrier region (roadmap H163), so the region-top reload each use
  /// gets can never observe the next
  /// iteration's value.
  Instruction *NextValue;
  /// Where the once-per-wave seeding store goes -- the terminator of the
  /// loop's own prefix chain, which runs once per wave before the loop.
  Instruction *SeedInsertBefore;
  /// The loop body's own region chain, and the post-loop (suffix) chain.
  /// A use's reload goes at the top of its own barrier region *within
  /// whichever of these two chains contains it* (roadmap H163) -- the
  /// wave body's blocks span the prefix, loop and suffix chains, but each
  /// is outlined separately, so a region top has to be found within the
  /// use's own chain rather than across all of them.
  ArrayRef<BasicBlock *> LoopOrder;
  ArrayRef<BasicBlock *> ExitOrder;
};

struct BarrierContinuationInfo {
  bool Enabled = false;
  Align Alignment{4};
  BarrierMemoryScope MemoryScope = BarrierMemoryScope::Group;
};

/// Suspend a wave at each barrier and resume it on the next group-wide round.
/// Cross-block registers and fixed private allocations live in a per-wave
/// context, so re-entry does not recreate loop state or private pointers.
bool lowerBarrierContinuations(Function *&WaveBody, StructType *&SpillTy,
                               BarrierContinuationInfo &Info) {
  for (Instruction &I : instructions(*WaveBody))
    if (auto *AI = dyn_cast<AllocaInst>(&I);
        AI && (!AI->isStaticAlloca() || AI->getAddressSpace() != 0)) {
      WaveBody->getContext().emitError(
          "feme-cpu-wrap-entry: nonlinear barrier continuation requires "
          "fixed-size entry-block private allocations in address space zero");
      return false;
    }

  LLVMContext &Ctx = WaveBody->getContext();
  Type *PtrTy = PointerType::get(Ctx, 0);
  WaveBody = appendTrailingParam(*WaveBody, PtrTy, "barrier_spill").first;
  WaveBody = appendTrailingParam(*WaveBody, PtrTy, "barrier_pending").first;
  WaveBody->removeFnAttr(Attribute::NoReturn);
  WaveBody->removeFnAttr(Attribute::NoSync);
  WaveBody->setMemoryEffects(WaveBody->getMemoryEffects() |
                             MemoryEffects::argMemOnly());
  Argument *SpillArg = WaveBody->getArg(WaveBody->arg_size() - 2);
  Argument *PendingArg = WaveBody->getArg(WaveBody->arg_size() - 1);
  Value *WaveIndex = getWaveBodyEnv(*WaveBody)->WaveIndex;

  SmallVector<CallInst *, 8> Barriers;
  for (Instruction &I : make_early_inc_range(instructions(*WaveBody))) {
    if (auto *II = dyn_cast<IntrinsicInst>(&I);
        II && II->isLifetimeStartOrEnd()) {
      II->eraseFromParent();
      continue;
    }
    if (auto *CI = dyn_cast<CallInst>(&I))
      if (auto Matched = matchBarrierCall(*CI); Matched && Matched->GroupSync) {
        Barriers.push_back(CI);
        if (Matched->MemoryScope != BarrierMemoryScope::Group)
          Info.MemoryScope = Matched->MemoryScope;
      }
  }
  SmallVector<BasicBlock *, 8> Resumes;
  for (CallInst *Barrier : Barriers)
    Resumes.push_back(SplitBlock(Barrier->getParent(), Barrier->getNextNode(),
                                 static_cast<DominatorTree *>(nullptr)));

  // Match reg2mem's two-stage demotion, including PHI users on same-block
  // backedges: simultaneous recurrences must read the old values first.
  SplitAllCriticalEdges(*WaveBody);
  SmallVector<Instruction *, 32> Escaping;
  for (Instruction &I : instructions(*WaveBody)) {
    if (isa<AllocaInst>(I) || I.getType()->isVoidTy())
      continue;
    if (any_of(I.users(), [&](User *U) {
          auto *UI = cast<Instruction>(U);
          return UI->getParent() != I.getParent() || isa<PHINode>(UI);
        }))
      Escaping.push_back(&I);
  }
  for (Instruction *I : Escaping)
    DemoteRegToStack(*I);
  SmallVector<PHINode *, 16> Phis;
  for (BasicBlock &BB : *WaveBody)
    for (PHINode &Phi : BB.phis())
      Phis.push_back(&Phi);
  for (PHINode *Phi : Phis)
    DemotePHIToStack(Phi);

  const DataLayout &DL = WaveBody->getDataLayout();
  SmallVector<AllocaInst *, 32> Allocas;
  SmallVector<unsigned, 32> Fields;
  SmallVector<Type *, 32> Types{Type::getInt32Ty(Ctx)};
  uint64_t Offset = DL.getTypeAllocSize(Types.front()).getFixedValue();
  auto padTo = [&](uint64_t Aligned) {
    if (Aligned != Offset)
      Types.push_back(ArrayType::get(Type::getInt8Ty(Ctx), Aligned - Offset));
    Offset = Aligned;
  };
  for (Instruction &I : instructions(*WaveBody))
    if (auto *AI = dyn_cast<AllocaInst>(&I)) {
      Align Alignment =
          std::max(AI->getAlign(), DL.getABITypeAlign(AI->getAllocatedType()));
      Info.Alignment = std::max(Info.Alignment, Alignment);
      padTo(alignTo(Offset, Alignment.value()));
      Allocas.push_back(AI);
      Fields.push_back(Types.size());
      Type *Storage =
          ArrayType::get(AI->getAllocatedType(),
                         cast<ConstantInt>(AI->getArraySize())->getZExtValue());
      Types.push_back(Storage);
      Offset += DL.getTypeAllocSize(Storage).getFixedValue();
    }
  // Both the allocation and every array element must honor over-alignment.
  padTo(alignTo(Offset, Info.Alignment.value()));
  SpillTy = StructType::create(Ctx, Types,
                               (WaveBody->getName() + ".continuation").str());

  BasicBlock *Start = &WaveBody->getEntryBlock();
  BasicBlock *Dispatch =
      BasicBlock::Create(Ctx, "barrier.dispatch", WaveBody, Start);
  BasicBlock *Done = BasicBlock::Create(Ctx, "barrier.done", WaveBody);
  IRBuilder<> Entry(Dispatch);
  Value *Slot =
      Entry.CreateGEP(SpillTy, SpillArg, WaveIndex, "barrier.context");
  Value *PC = Entry.CreateStructGEP(SpillTy, Slot, 0, "barrier.pc");
  for (auto [AI, Field] : zip(Allocas, Fields)) {
    AI->replaceAllUsesWith(Entry.CreateStructGEP(SpillTy, Slot, Field));
    AI->eraseFromParent();
  }
  SmallVector<ReturnInst *, 4> Returns;
  for (Instruction &I : instructions(*WaveBody))
    if (auto *Ret = dyn_cast<ReturnInst>(&I))
      Returns.push_back(Ret);
  for (ReturnInst *Ret : Returns)
    IRBuilder<>(Ret).CreateStore(Entry.getInt32(-1), PC);
  IRBuilder<>(Done).CreateRetVoid();
  SwitchInst *Resume = Entry.CreateSwitch(
      Entry.CreateLoad(Entry.getInt32Ty(), PC), Done, Resumes.size() + 1);
  Resume->addCase(Entry.getInt32(0), Start);
  for (auto [Index, Barrier] : enumerate(Barriers)) {
    Resume->addCase(Entry.getInt32(Index + 1), Resumes[Index]);
    IRBuilder<> Yield(Barrier);
    Yield.CreateFence(AtomicOrdering::AcquireRelease,
                      syncScopeFor(matchBarrierCall(*Barrier)->MemoryScope));
    Yield.CreateStore(Yield.getInt32(Index + 1), PC);
    Yield.CreateStore(Yield.getTrue(), PendingArg);
    Barrier->getParent()->getTerminator()->eraseFromParent();
    Yield.CreateRetVoid();
    Barrier->eraseFromParent();
  }
  Info.Enabled = true;
  return true;
}

/// Spills every SSA value in \p Order that is live across one of
/// \p Barriers (defined before it, used strictly after -- see "Values
/// live across a barrier" in the file comment above) into a per-wave
/// context array, appending a new trailing `barrier_spill` parameter to
/// \p WaveBody if any such value is found. \p WaveBody is reassigned to
/// the recreated function in that case (see `appendTrailingParam`);
/// \p Order/\p IndexOf/\p Barriers's `BasicBlock*`/`Instruction*` pointers
/// stay valid regardless. A `phi` is spilled exactly like any other
/// instruction (see "Barrier inside a surviving branch, and a `phi` live
/// across a barrier" in the file comment above), except its spill store
/// goes after its block's last phi rather than right after itself, since a
/// phi must stay grouped with any others at the top of its block. Returns
/// false (having emitted a diagnostic, leaving \p WaveBody unmodified) if a
/// live value's shape is not one this milestone's spilling supports.
///
/// Each of \p Persistent additionally gets its own slot in the same
/// per-wave context array, seeded once before the loop and threaded
/// across the loop's own backedge (roadmap H159(b)); see
/// `WavePersistentValue`.
bool spillValuesLiveAcrossBarriers(
    Function *&WaveBody, ArrayRef<BasicBlock *> Order,
    ArrayRef<CallInst *> Barriers,
    const DenseMap<Instruction *, unsigned> &IndexOf, StructType *&SpillTyOut,
    ArrayRef<WavePersistentValue> Persistent = {},
    ArrayRef<unsigned> ExtraBoundaries = {}) {
  SpillTyOut = nullptr;
  SmallSetVector<Instruction *, 4> SpilledDefs;
  SmallVector<std::tuple<Instruction *, Instruction *, unsigned>, 8>
      SpilledUses;
  // Roadmap H163: a region boundary is not always a barrier. A loop's
  // prefix, body and suffix chains are outlined into separate region
  // functions whether or not a barrier separates them, so a value
  // crossing one of those chain boundaries has to be spilled exactly like
  // one crossing a barrier. \p ExtraBoundaries carries each such
  // boundary's own \p IndexOf position.
  SmallVector<unsigned, 4> BoundaryIdxs(ExtraBoundaries.begin(),
                                        ExtraBoundaries.end());
  for (CallInst *Barrier : Barriers)
    BoundaryIdxs.push_back(IndexOf.lookup(Barrier));
  for (unsigned BarrierIdx : BoundaryIdxs) {
    for (BasicBlock *BB : Order) {
      for (Instruction &I : *BB) {
        if (IndexOf.lookup(&I) <= BarrierIdx)
          continue;
        for (Use &Op : I.operands()) {
          auto *OpI = dyn_cast<Instruction>(Op.get());
          if (!OpI)
            continue;
          auto It = IndexOf.find(OpI);
          if (It != IndexOf.end() && It->second < BarrierIdx) {
            SpilledDefs.insert(OpI);
            SpilledUses.emplace_back(OpI, &I, Op.getOperandNo());
          }
        }
      }
    }
  }

  if (SpilledDefs.empty() && Persistent.empty())
    return true;

  LLVMContext &Ctx = WaveBody->getContext();
  SmallVector<Type *, 4> FieldTypes;
  DenseMap<Instruction *, unsigned> FieldOf;
  for (Instruction *Def : SpilledDefs) {
    FieldOf[Def] = FieldTypes.size();
    FieldTypes.push_back(Def->getType());
  }
  // A wave-persistent induction's header phi lives outside \p Order
  // entirely (in the loop header, which is cloned into the wrapper rather
  // than outlined), so it can never also be one of `SpilledDefs` above --
  // it simply gets the next field of the very same context struct.
  for (const WavePersistentValue &P : Persistent) {
    FieldOf[P.HeaderPhi] = FieldTypes.size();
    FieldTypes.push_back(P.HeaderPhi->getType());
  }
  auto *SpillTy = StructType::create(
      Ctx, FieldTypes, (WaveBody->getName() + ".barrier_spill").str());
  SpillTyOut = SpillTy;

  std::optional<WaveBodyEnv> Env = getWaveBodyEnv(*WaveBody);
  unsigned WaveIndexArgNo = cast<Argument>(Env->WaveIndex)->getArgNo();

  Type *PtrTy = PointerType::get(Ctx, 0);
  auto AppendResult = appendTrailingParam(*WaveBody, PtrTy, "barrier_spill");
  Function *NewWaveBody = AppendResult.first;
  Argument *SpillArg = AppendResult.second;
  WaveBody = NewWaveBody;
  Argument *WaveIndex = WaveBody->getArg(WaveIndexArgNo);

  auto buildFieldPtr = [&](IRBuilder<> &Builder, Instruction *Def,
                           const Twine &Name) {
    Value *Slot =
        Builder.CreateGEP(SpillTy, SpillArg, {WaveIndex}, Name + ".slot");
    return Builder.CreateStructGEP(SpillTy, Slot, FieldOf[Def], Name);
  };

  for (Instruction *Def : SpilledDefs) {
    // A phi's own block may hold further phis right after it (LLVM
    // requires every phi in a block to precede every non-phi instruction),
    // so a spilled phi's store goes after the block's last phi rather than
    // right after the phi itself.
    Instruction *InsertPt = isa<PHINode>(Def)
                                ? &*Def->getParent()->getFirstNonPHIIt()
                                : Def->getNextNode();
    IRBuilder<> Builder(InsertPt);
    Value *Field = buildFieldPtr(Builder, Def, Def->getName() + ".spill");
    Builder.CreateStore(Def, Field);
  }
  for (auto &[Def, User, OperandNo] : SpilledUses) {
    // Roadmap H95a: a `phi`'s operand is only ever "used" along its
    // incoming edge, not at the `phi` itself -- inserting the reload
    // immediately before the `phi` (as for any other user) would place it
    // in the `phi`'s own block, ahead of a later `phi` there, violating
    // "every phi in a block precedes every non-phi instruction" the same
    // way a spilled `phi`'s own store (above) has to avoid. Insert at the
    // end of the incoming block this specific operand corresponds to
    // instead, exactly like any other value only ever produced/consumed
    // across that one edge.
    Instruction *InsertPt = User;
    if (auto *UserPN = dyn_cast<PHINode>(User))
      InsertPt = UserPN->getIncomingBlock(OperandNo)->getTerminator();
    IRBuilder<> Builder(InsertPt);
    Value *Field = buildFieldPtr(Builder, Def, Def->getName() + ".reload");
    Value *Reloaded = Builder.CreateLoad(Def->getType(), Field,
                                         Def->getName() + ".reload.val");
    User->setOperand(OperandNo, Reloaded);
  }

  // Roadmap H159(b): thread each per-lane induction through its own slot
  // of the same array -- seeded once per wave ahead of the loop, reloaded
  // at every use inside a region, and stored back right after its
  // recurrence is computed, so the next iteration's reload picks it up.
  SmallPtrSet<BasicBlock *, 8> OrderSet(Order.begin(), Order.end());
  for (const WavePersistentValue &P : Persistent) {
    IRBuilder<> Seed(P.SeedInsertBefore);
    Value *SeedField =
        buildFieldPtr(Seed, P.HeaderPhi, P.HeaderPhi->getName() + ".init");
    Seed.CreateStore(P.InitialValue, SeedField);

    // Roadmap H163: the reload goes at the top of the use's own barrier
    // region rather than at the use itself. A use may legitimately sit
    // *after* the recurrence's own store below (the classic "compare the
    // old accumulator against the newly loaded value" idiom real DXC
    // output produces), and only a reload hoisted ahead of that store
    // still observes this iteration's value. Every use is guaranteed
    // (`matchLoopShape`) to be either before the recurrence or in the
    // very same barrier region as it, so a region-top reload always
    // dominates the use and always precedes the store.
    auto RegionTop = [&](Instruction *Ref) -> Instruction * {
      ArrayRef<BasicBlock *> Chain = is_contained(P.ExitOrder, Ref->getParent())
                                         ? P.ExitOrder
                                         : P.LoopOrder;
      Instruction *Last = nullptr;
      for (BasicBlock *BB : Chain) {
        for (Instruction &I : *BB) {
          if (BB == Ref->getParent() && !I.comesBefore(Ref))
            break;
          if (auto *CI = dyn_cast<CallInst>(&I))
            if (std::optional<MatchedBarrier> Matched = matchBarrierCall(*CI);
                Matched && Matched->GroupSync)
              Last = &I;
        }
        if (BB == Ref->getParent())
          break;
      }
      return Last ? Last->getNextNode()
                  : &*Chain.front()->getFirstNonPHIIt();
    };

    SmallVector<Use *, 8> Uses;
    for (Use &U : P.HeaderPhi->uses())
      if (auto *UI = dyn_cast<Instruction>(U.getUser());
          UI && OrderSet.contains(UI->getParent()))
        Uses.push_back(&U);
    for (Use *U : Uses) {
      auto *User = cast<Instruction>(U->getUser());
      Instruction *Ref = User;
      if (auto *UserPN = dyn_cast<PHINode>(User))
        Ref = UserPN->getIncomingBlock(*U)->getTerminator();
      IRBuilder<> Builder(RegionTop(Ref));
      Value *Field = buildFieldPtr(Builder, P.HeaderPhi,
                                   P.HeaderPhi->getName() + ".reload");
      U->set(Builder.CreateLoad(P.HeaderPhi->getType(), Field,
                                P.HeaderPhi->getName() + ".reload.val"));
    }

    // Roadmap L425(a): a loop-invariant induction's own recurrence is
    // `HeaderPhi` itself -- the seeded value never changes, so no
    // store-back is needed (or safe: `HeaderPhi` lives in the loop
    // header, which is cloned into the wrapper rather than outlined into
    // any per-wave region, so a store inserted there would be cloned
    // into the wrapper too, referencing a per-wave spill pointer that
    // does not exist there).
    if (P.NextValue == P.HeaderPhi)
      continue;

    Instruction *StoreAt =
        isa<PHINode>(P.NextValue)
            ? &*P.NextValue->getParent()->getFirstNonPHIIt()
            : P.NextValue->getNextNode();
    IRBuilder<> Builder(StoreAt);
    Value *Field =
        buildFieldPtr(Builder, P.HeaderPhi, P.HeaderPhi->getName() + ".carry");
    Builder.CreateStore(P.NextValue, Field);
  }
  return true;
}

/// Splits \p WaveBody into one function per `..._with_group_sync` barrier
/// region (see the file comment above), returning every region function in
/// order (the last one is \p WaveBody itself, left with only its final
/// region's blocks) and each boundary's memory scope, or `std::nullopt`
/// (having emitted a diagnostic) if \p WaveBody's shape is not one this
/// milestone supports. Any SSA value live across a barrier is spilled
/// (see `spillValuesLiveAcrossBarriers`), which may recreate \p WaveBody
/// with an extra trailing parameter -- \p WaveBody is reassigned in that
/// case, so callers must use its new value afterward -- and sets
/// \p SpillTyOut to the spill context's struct type (null if no value
/// needed spilling).
std::optional<SmallVector<Function *, 4>>
splitAtGroupSyncBarriers(Function *&WaveBody,
                         SmallVectorImpl<RegionBoundary> &Boundaries,
                         StructType *&SpillTyOut, bool SingleWave,
                         BarrierContinuationInfo &Continuation) {
  // Roadmap L229: SIMDizePass's own if-conversion (predicating an
  // `if`-statement into straight-line masked code rather than a real
  // branch) can leave genuinely unreachable blocks behind (e.g. a stale
  // `..._crit_edge` landing pad with "No predecessors" that used to be a
  // live successor before predication folded its guard away). Such a
  // block is dead code, not a surviving branch this milestone's
  // `isLinearChain` needs to reason about -- prune it first so its own
  // `Order.size() == F.size()` sanity check only counts blocks the live
  // control flow can actually reach.
  EliminateUnreachableBlocks(*WaveBody);
  SmallVector<BasicBlock *, 8> Order;
  if (!isLinearChain(*WaveBody, Order)) {
    if (SingleWave) {
      replaceInPlaceBarriers(*WaveBody, /*SingleWave=*/true);
      SpillTyOut = nullptr;
      return SmallVector<Function *, 4>{WaveBody};
    }
    if (!lowerBarrierContinuations(WaveBody, SpillTyOut, Continuation))
      return std::nullopt;
    return SmallVector<Function *, 4>{WaveBody};
  }

  SmallVector<CallInst *, 4> Barriers;
  SmallVector<BarrierMemoryScope, 4> Scopes;
  DenseMap<Instruction *, unsigned> IndexOf;
  unsigned Idx = 0;
  for (BasicBlock *BB : Order) {
    for (Instruction &I : *BB) {
      IndexOf[&I] = Idx++;
      if (auto *CI = dyn_cast<CallInst>(&I))
        if (std::optional<MatchedBarrier> Matched = matchBarrierCall(*CI);
            Matched && Matched->GroupSync) {
          Barriers.push_back(CI);
          Scopes.push_back(Matched->MemoryScope);
        }
    }
  }

  // Spilling a private allocation's address across a barrier would leave a
  // later region pointing into an earlier region's dead frame; only the
  // continuation lowering moves the allocation itself into the per-wave
  // context.
  auto UsedAfterBarrier = [&](AllocaInst *AI) {
    unsigned Def = IndexOf.lookup(AI);
    auto Next = find_if(Barriers, [&](CallInst *Barrier) {
      return IndexOf.lookup(Barrier) > Def;
    });
    if (Next == Barriers.end())
      return false;
    unsigned Cut = IndexOf.lookup(*Next);
    SmallVector<Instruction *, 16> Work{AI};
    SmallPtrSet<Instruction *, 16> Seen{AI};
    while (!Work.empty()) {
      Instruction *I = Work.pop_back_val();
      for (User *U : I->users()) {
        auto *UI = cast<Instruction>(U);
        auto It = IndexOf.find(UI);
        if (It == IndexOf.end() || It->second > Cut)
          return true;
        if (UI->getType()->isPtrOrPtrVectorTy() && Seen.insert(UI).second)
          Work.push_back(UI);
      }
    }
    return false;
  };
  if (any_of(instructions(*WaveBody), [&](Instruction &I) {
        auto *AI = dyn_cast<AllocaInst>(&I);
        return AI && UsedAfterBarrier(AI);
      })) {
    if (SingleWave) {
      replaceInPlaceBarriers(*WaveBody, /*SingleWave=*/true);
      SpillTyOut = nullptr;
      return SmallVector<Function *, 4>{WaveBody};
    }
    if (!lowerBarrierContinuations(WaveBody, SpillTyOut, Continuation))
      return std::nullopt;
    return SmallVector<Function *, 4>{WaveBody};
  }

  if (!spillValuesLiveAcrossBarriers(WaveBody, Order, Barriers, IndexOf,
                                     SpillTyOut))
    return std::nullopt;

  // Cut the chain at each barrier call: `SplitBlock` gives the boundary
  // block, then the (now-redundant, convergence is what region splitting
  // itself provides) barrier call is dropped.
  SmallPtrSet<BasicBlock *, 4> BoundaryBlocks;
  for (CallInst *Barrier : Barriers) {
    BasicBlock *After = SplitBlock(Barrier->getParent(), Barrier,
                                   static_cast<DominatorTree *>(nullptr));
    BoundaryBlocks.insert(After);
    Barrier->eraseFromParent();
  }
  for (BarrierMemoryScope Scope : Scopes)
    Boundaries.push_back({Scope});

  // `Order` (computed above, before any splitting) cannot be reused
  // directly to bucket blocks into regions: every barrier's own original
  // parent block keeps its identity as the "before" half of the split
  // (and so still appears in `Order`), while `BoundaryBlocks` holds only
  // the *new* "after" halves `SplitBlock` just created, which by
  // construction cannot appear in `Order` at all. Re-derive the
  // logically-correct order by re-running `isLinearChain` over the now-
  // fully-split, now-barrier-free function instead -- exactly mirroring
  // `splitLoopBodyAtBarriers`/`splitArmAtBarriers`'s own post-split
  // successor-walk technique for their own (structurally simpler, no
  // surviving-diamond) shapes. This also fixes a distinct, real bug
  // (roadmap L7m): walking `WaveBody`'s raw physical block-list order
  // (this function's previous approach) assumed that order always
  // matched logical/CFG order, which does not hold once `isLinearChain`'s
  // "uniform two-way branch" exception (roadmap L45) lets a genuine,
  // unflattened diamond survive into this function -- nothing guarantees
  // the SPIR-V import (or any earlier pass) laid such a diamond's blocks
  // out in the function's ilist in the order they actually execute in,
  // and a real case was found where the diamond's true-arm block
  // physically sat after this function's one barrier's own boundary
  // block, bucketing it into the wrong region and leaving a dangling
  // branch to a block that no longer existed in its own function once the
  // correct region's blocks were spliced elsewhere.
  SmallVector<BasicBlock *, 8> PostSplitOrder;
  bool StillLinear = isLinearChain(*WaveBody, PostSplitOrder);
  (void)StillLinear;
  assert(StillLinear &&
        "splitting an already-validated linear chain at its own barriers "
        "must not itself change its shape");

  SmallVector<SmallVector<BasicBlock *, 8>, 4> RegionBlocks(1);
  for (BasicBlock *BB : PostSplitOrder) {
    if (BoundaryBlocks.contains(BB))
      RegionBlocks.emplace_back();
    RegionBlocks.back().push_back(BB);
  }

  SmallVector<Function *, 4> Regions;
  for (unsigned R = 0; R + 1 < RegionBlocks.size(); ++R) {
    ArrayRef<BasicBlock *> Blocks = RegionBlocks[R];
    Function *RegionFn = Function::Create(
        WaveBody->getFunctionType(), GlobalValue::InternalLinkage,
        WaveBody->getAddressSpace(), WaveBody->getName() + ".region" + Twine(R),
        WaveBody->getParent());
    RegionFn->copyAttributesFrom(WaveBody);
    RegionFn->setComdat(WaveBody->getComdat());
    for (auto [OldArg, NewArg] : llvm::zip(WaveBody->args(), RegionFn->args()))
      NewArg.setName(OldArg.getName());

    // `Blocks` is `PostSplitOrder`-derived and so is not guaranteed to be
    // a contiguous run in `WaveBody`'s own ilist (see the comment above);
    // move each block over individually, in `PostSplitOrder`'s sequence,
    // rather than assuming a single contiguous-range splice would carry
    // exactly (and only) this bucket's blocks.
    for (BasicBlock *BB : Blocks)
      RegionFn->splice(RegionFn->end(), WaveBody, BB->getIterator());

    // The region's last block still ends with the unconditional branch
    // `SplitBlock` created to the (now-elsewhere) next region's first
    // block; replace it with the `ret void` this region's own function
    // needs instead.
    Instruction *Term = RegionFn->back().getTerminator();
    assert(isa<UncondBrInst>(Term));
    Term->eraseFromParent();
    IRBuilder<>(&RegionFn->back()).CreateRetVoid();

    for (Instruction &I : instructions(*RegionFn))
      for (Use &U : I.operands())
        if (auto *Arg = dyn_cast<Argument>(U.get());
            Arg && Arg->getParent() == WaveBody)
          U.set(RegionFn->getArg(Arg->getArgNo()));

    Regions.push_back(RegionFn);
  }

  // `WaveBody` itself keeps the final bucket -- every earlier bucket was
  // just spliced out of it above, so only those blocks remain, but not
  // necessarily in `PostSplitOrder`'s sequence (the same physical-vs-
  // logical mismatch the comment above describes could equally scramble
  // the final region's own block-list order). Normalize it the same way,
  // via a same-function self-splice, purely for a sane, predictable entry
  // block/layout order -- `WaveBody`'s CFG itself does not actually
  // depend on ilist order for correctness, but a future pass or a human
  // reading a debug dump both benefit from it matching `PostSplitOrder`.
  for (BasicBlock *BB : RegionBlocks.back())
    WaveBody->splice(WaveBody->end(), WaveBody, BB->getIterator());

  Regions.push_back(WaveBody);
  return Regions;
}

/// One induction variable driving a "Barriers inside a uniform loop" shape
/// (see the file comment above): \p Header's own phi node, and the value
/// it starts at (the incoming value from outside the loop). Ordinarily a
/// compile-time constant, e.g. a stride-halving reduction loop's
/// `GroupSize / 2` -- the only kind a genuine (non-invariant) induction
/// supports, since it must be embeddable directly in the wrapper's own
/// scalar loop, a separate function with no access to any per-wave value.
/// Roadmap L425(a): a loop-invariant induction (one whose own recurrence
/// feeds back itself unchanged, `IsWavePersistent` with no store-back --
/// see `WavePersistentValue`) may instead carry a non-constant,
/// wave-lane-specific `Value`, since its seed store still runs as
/// per-wave code.
struct LoopInduction {
  PHINode *HeaderPhi;
  Value *InitialValue;
  /// Roadmap H159(b): whether this induction is genuinely per-lane -- its
  /// recurrence is computed inside a per-wave region, so it cannot drive a
  /// cloned scalar phi in the wrapper and is threaded through the per-wave
  /// spill array across the loop's own backedge instead (see
  /// `WavePersistentValue`). Such an induction is never referenced by the
  /// header itself, and so never takes part in the loop's own uniform
  /// trip-count condition. Roadmap L425(a): also set, with no
  /// store-back, for a loop-invariant induction whose own recurrence is
  /// `HeaderPhi` itself -- see `LoopInduction::InitialValue`.
  bool IsWavePersistent = false;
};

/// The natural, header-tested loop shape this milestone's region splitting
/// supports for "Barriers inside a uniform loop" (see the file comment
/// above): a header block containing only phis, a single comparison and a
/// conditional branch to the loop body or the loop's exit; a body chain
/// reached in a straight line from the header's body successor, containing
/// this function's group-sync barrier(s), that reaches a latch block
/// whose non-terminator instructions are a pure, side-effect-free
/// recurrence over the header's own phis (and constants) feeding back into
/// them (or, roadmap H159(a), a latch that is itself wave-lane-specific,
/// outlined per-wave like a body block instead of cloned -- see
/// `LoopShape::LatchIsWaveRegion`); and linear prefix/suffix chains (from the
/// function's entry to the header, and from the loop's exit block to a `ret`)
/// that may themselves contain group-sync barriers (roadmap H155: split by
/// `outlineChainAtBarriers` exactly like `BodyOrder`, each running its own
/// per-wave loop with a fence between consecutive regions -- see
/// `buildWrapperForLoop`). Every block of the function belongs to exactly
/// one of these four regions.
///
/// Roadmap H124e(a): a body chain whose barrier(s) and pure recurrence
/// collapse into one single physical block (the block reached from the
/// header's body successor is itself the one whose own unconditional
/// branch targets the header directly) is also supported: `matchLoopShape`
/// splits that single block into its own trailing `BodyOrder` entry (up to
/// and including the last barrier) and `Latch` (the remaining pure
/// tail) once every other check has already passed. This shape is common
/// once a `feme::cpu::EntryWrapperPass`-preceding `JumpThreadingPass` run
/// (see `feme::cpu::runPipeline`, `feme/lib/Target/CPU/Pipeline.cpp`) has
/// already collapsed the SPIR-V structurizer's own loop-merge block into
/// the loop body proper.
struct LoopShape {
  BasicBlock *Header = nullptr;
  BasicBlock *Latch = nullptr;
  BasicBlock *ExitBlock = nullptr;
  SmallVector<BasicBlock *, 4> PrefixOrder;
  /// The header's body successor .. the block just before `Latch`
  /// (exclusive of `Latch` itself -- see `matchLoopShape`'s doc comment).
  SmallVector<BasicBlock *, 4> BodyOrder;
  SmallVector<BasicBlock *, 4> SuffixOrder;
  SmallVector<LoopInduction, 2> Inductions;
  /// Roadmap H159(a): whether `Latch` must itself be outlined into a
  /// per-wave region (appended to `BodyOrder`'s own regions, running
  /// inside the wrapper's scalar loop body) rather than cloned into the
  /// wrapper as ordinary once-per-iteration scalar code, because it
  /// contains wave-lane-specific code -- side effects, or references to
  /// per-lane values that simply do not exist in the wrapper's own
  /// group-wide scalar latch block. When set, no induction's recurrence
  /// may be defined in `Latch` (see `matchLoopShape`).
  bool LatchIsWaveRegion = false;

  /// Pure scalar instructions to clone into the wrapper's own scalar
  /// latch, in dependency order (roadmap H163). An induction's recurrence
  /// is normally either a constant or an instruction in the wrapper-cloned
  /// latch tail, but a loop whose latch is outlined whole
  /// (\c LatchIsWaveRegion) keeps its trip counter's own `add` inside that
  /// outlined region. Such a recurrence depends on nothing but constants
  /// and the header's own phis, so it can simply be cloned into the
  /// wrapper alongside the header's condition instead.
  SmallVector<Instruction *, 4> ClonedRecurrences;
};

/// Walks from \p Start following only single-successor unconditional
/// branches, appending every block visited to \p Order, stopping (without
/// failing) at a block whose own terminator is not such a branch --
/// returned as the walk's final block, or nullptr if a cycle was found
/// before reaching one (an inner loop/diamond this milestone doesn't
/// support in a prefix/suffix chain).
BasicBlock *walkLinearChain(BasicBlock *Start,
                            SmallVectorImpl<BasicBlock *> &Order) {
  SmallPtrSet<BasicBlock *, 8> Visited;
  BasicBlock *BB = Start;
  while (true) {
    if (!Visited.insert(BB).second)
      return nullptr;
    Instruction *Term = BB->getTerminator();
    if (auto *Br = dyn_cast<UncondBrInst>(Term)) {
      Order.push_back(BB);
      BB = Br->getSuccessor(0);
      continue;
    }
    // Roadmap H163: a barrier-free nest of uniform branches reconverging
    // at one exit block is part of this chain -- it can never need a
    // region split of its own. Anything else (in particular a loop
    // header, whose backedge this match rejects) ends the chain here.
    Order.push_back(BB);
    BasicBlock *Exit = matchBarrierFreeRegion(BB, Visited, Order);
    if (!Exit) {
      Order.pop_back();
      return BB;
    }
    BB = Exit;
  }
}

/// Whether every instruction in \p Blocks other than a trailing terminator
/// has no side effects, with every operand either a `Constant`, another
/// instruction within \p Blocks, a phi in \p AllowedPhis, or (if
/// \p AllowArgument is set) one of \p Blocks' enclosing function's own
/// parameters \p AllowArgument accepts -- the "pure, closed scalar
/// recurrence" `LoopShape`'s header condition and latch recurrence must be
/// (see its doc comment), or `BranchShape`'s header condition must be (see
/// its doc comment): safe to clone directly into the wrapper as ordinary,
/// once-per-iteration (or once-per-branch) scalar code, run outside any
/// per-wave loop.
bool isPureClosedChain(ArrayRef<BasicBlock *> Blocks,
                       ArrayRef<PHINode *> AllowedPhis,
                       function_ref<bool(Argument &)> AllowArgument = nullptr) {
  SmallPtrSet<Instruction *, 8> Local;
  for (BasicBlock *BB : Blocks)
    for (Instruction &I : *BB)
      if (!I.isTerminator())
        Local.insert(&I);
  for (BasicBlock *BB : Blocks) {
    for (Instruction &I : *BB) {
      if (I.isTerminator())
        continue;
      // Only the loop's header phis are mapped into wrapper phis. Other
      // phis still depend on predecessor control flow outside this clone.
      if (auto *PN = dyn_cast<PHINode>(&I)) {
        if (!is_contained(AllowedPhis, PN))
          return false;
        continue;
      }
      if (I.mayHaveSideEffects())
        return false;
      for (Value *Op : I.operands()) {
        if (isa<Constant>(Op))
          continue;
        if (auto *OpI = dyn_cast<Instruction>(Op); OpI && Local.contains(OpI))
          continue;
        if (auto *PN = dyn_cast<PHINode>(Op);
            PN && is_contained(AllowedPhis, PN))
          continue;
        if (auto *Arg = dyn_cast<Argument>(Op);
            Arg && AllowArgument && AllowArgument(*Arg))
          continue;
        return false;
      }
    }
  }
  return true;
}

/// The same "pure, closed scalar recurrence" check `isPureClosedChain`
/// performs (see its doc comment), but over only the instructions of a
/// single block \p BB strictly after \p SplitAfter (exclusive), rather
/// than the whole block -- used when a loop's body and latch have
/// collapsed into one physical block (see `matchLoopShape`'s "a
/// barrier-and-recurrence-collapsed single latch block" case): unlike
/// `isPureClosedChain`, no instruction at or before \p SplitAfter is ever
/// considered "local" here, so a tail instruction referencing one is
/// correctly rejected as impure, exactly as it would be if that earlier
/// instruction lived in a separate, non-latch block instead.
bool isPureClosedChainAfter(BasicBlock *BB, Instruction *SplitAfter,
                           ArrayRef<PHINode *> AllowedPhis) {
  SmallPtrSet<Instruction *, 8> Local;
  for (auto It = std::next(SplitAfter->getIterator()), End = BB->end();
       It != End && !It->isTerminator(); ++It)
    Local.insert(&*It);
  for (auto It = std::next(SplitAfter->getIterator()), End = BB->end();
       It != End && !It->isTerminator(); ++It) {
    Instruction &I = *It;
    if (isa<PHINode>(I))
      continue;
    if (I.mayHaveSideEffects())
      return false;
    for (Value *Op : I.operands()) {
      if (isa<Constant>(Op))
        continue;
      if (auto *OpI = dyn_cast<Instruction>(Op); OpI && Local.contains(OpI))
        continue;
      if (auto *PN = dyn_cast<PHINode>(Op); PN && is_contained(AllowedPhis, PN))
        continue;
      return false;
    }
  }
  return true;
}

/// Collects \p I and every instruction it transitively depends on into
/// \p Out, in dependency order, if all of them are pure scalar
/// computations over nothing but constants and \p AllowedPhis -- i.e. if
/// \p I can simply be cloned into the wrapper's own scalar loop
/// (roadmap H163), exactly like the loop header's condition already is,
/// even though it physically lives in a per-wave region. Returns false
/// (leaving \p Out as it found it) otherwise.
bool collectClonableScalarRecurrence(Instruction *I,
                                     ArrayRef<PHINode *> AllowedPhis,
                                     SmallVectorImpl<Instruction *> &Out) {
  if (is_contained(Out, I))
    return true;
  size_t Mark = Out.size();
  auto Fail = [&] {
    Out.truncate(Mark);
    return false;
  };
  // Roadmap L426: a genuinely per-lane (vector-typed) value can never be
  // "simply cloned into the wrapper's own scalar loop" -- the wrapper has
  // no per-lane representation of anything at all, only ordinary scalar
  // `loopvarN`s -- regardless of whether every operand it transitively
  // depends on is otherwise a header phi/constant. Without this check, a
  // wave-persistent mask induction's own recurrence (e.g.
  // `select i1 %narrow, <4 x i1> %mask, <4 x i1> zeroinitializer`, which
  // depends on nothing but the mask's own header phi and a constant) was
  // wrongly accepted here, producing a wrapper-side clone that referenced
  // the mask header phi -- a value the wrapper never actually has, since
  // it is threaded through the per-wave spill array instead
  // (`IsWavePersistent`) rather than cloned.
  if (isa<PHINode>(I) || I->isTerminator() || I->mayHaveSideEffects() ||
      I->mayReadFromMemory() || I->getType()->isVectorTy())
    return Fail();
  for (Value *Op : I->operands()) {
    if (isa<Constant>(Op))
      continue;
    auto *OpI = dyn_cast<Instruction>(Op);
    if (!OpI)
      return Fail();
    if (auto *PN = dyn_cast<PHINode>(OpI)) {
      if (PN->getType()->isVectorTy() || !is_contained(AllowedPhis, PN))
        return Fail();
      continue;
    }
    if (!collectClonableScalarRecurrence(OpI, AllowedPhis, Out))
      return Fail();
  }
  Out.push_back(I);
  return true;
}

/// Recognizes \p F's shape as the header-tested loop `LoopShape` describes
/// (see its doc comment), or `std::nullopt` if it is not -- without
/// emitting any diagnostic: an unrecognized shape here just means the
/// existing straight-line `splitAtGroupSyncBarriers` path should be tried
/// (and will emit its own diagnostic if that fails too).
std::optional<LoopShape> matchLoopShape(Function &F) {
  LoopShape Shape;
  BasicBlock *H = walkLinearChain(&F.getEntryBlock(), Shape.PrefixOrder);
  if (!H)
    return std::nullopt;
  auto *HeaderBr = dyn_cast<CondBrInst>(H->getTerminator());
  if (!HeaderBr)
    return std::nullopt;
  Shape.Header = H;

  for (PHINode &PN : H->phis())
    Shape.Inductions.push_back({&PN, nullptr});
  if (Shape.Inductions.empty())
    return std::nullopt; // No loop-carried state: not this shape.

  SmallVector<PHINode *, 2> HeaderPhis;
  for (LoopInduction &Ind : Shape.Inductions)
    HeaderPhis.push_back(Ind.HeaderPhi);
  if (!isPureClosedChain({H}, HeaderPhis))
    return std::nullopt;

  // Figure out which successor continues the loop (its own chain reaches
  // a block that branches back to `H`) and which exits it. Walked
  // manually rather than via `walkLinearChain`, which doesn't know to stop
  // at the block that branches back to `H` -- it would otherwise keep
  // going straight through `H` itself.
  BasicBlock *Succ0 = HeaderBr->getSuccessor(0);
  BasicBlock *Succ1 = HeaderBr->getSuccessor(1);
  for (BasicBlock *BodyEntry : {Succ0, Succ1}) {
    BasicBlock *ExitCandidate = BodyEntry == Succ0 ? Succ1 : Succ0;
    SmallVector<BasicBlock *, 4> Body;
    SmallPtrSet<BasicBlock *, 8> Visited;
    BasicBlock *Cur = BodyEntry;
    BasicBlock *Latch = nullptr;
    while (Visited.insert(Cur).second) {
      Body.push_back(Cur);
      if (auto *Br = dyn_cast<UncondBrInst>(Cur->getTerminator())) {
        if (Br->getSuccessor(0) == H) {
          Latch = Cur;
          break;
        }
        Cur = Br->getSuccessor(0);
        continue;
      }
      // Roadmap H158: a uniform mid-body "safe diamond" -- both arms
      // barrier-free, reconverging at one common merge block -- is part
      // of the body chain, exactly as `isLinearChain` already treats the
      // identical shape on the non-loop straight-line path. It never
      // needs a region split of its own, and (since H158)
      // `outlineChainAtBarriers` can outline a region containing one.
      BasicBlock *Merge = matchSafeDiamond(Cur, Visited, Body);
      // A "diamond" reconverging at the header itself is really the
      // loop's own closing branch, not a mid-body diamond -- that is the
      // barrier-free-loop shape `isLinearChain`'s own
      // `walkBarrierFreeArm` handles, so decline here and let the caller
      // fall back to it.
      if (!Merge || Merge == H)
        break; // Not a shape this milestone supports.
      Cur = Merge;
    }
    if (!Latch)
      continue;
    Shape.BodyOrder.assign(Body.begin(), std::prev(Body.end()));
    Shape.Latch = Latch;
    Shape.ExitBlock = ExitCandidate;
    break;
  }
  if (!Shape.Latch)
    return std::nullopt; // No matching backedge found: not this shape.

  // Roadmap H124e(a)/H154: `Shape.Latch` may itself contain the loop's
  // own group-sync barrier(s), whether or not `Shape.BodyOrder` is empty
  // -- both a fully collapsed single body+latch block (`BodyOrder`
  // empty, typically because a preceding `JumpThreadingPass` run already
  // eliminated the SPIR-V structurizer's own loop-merge block) and a
  // `BodyOrder` already populated by an ordinary earlier body block (not
  // a diamond -- see H158 in `feme/docs/Roadmap.md` for why a mid-body
  // "safe diamond" isn't tolerated here yet) whose own successor happens
  // to be this same barrier-containing block. Either way, if
  // `Shape.Latch` contains a barrier, split it right after that
  // barrier's *last* occurrence: everything up to and including it
  // becomes this loop's own final `BodyOrder` entry (still free to
  // contain arbitrary per-wave side effects, exactly like any other
  // `BodyOrder` block), and only the remaining tail is checked below as
  // the loop's own pure recurrence, matching the ordinary case's own
  // check just below. No mutation happens unless every other check below
  // also succeeds -- this function must leave \p F untouched on any
  // `std::nullopt` return, since its caller falls back to
  // `matchBranchShape`/`splitAtGroupSyncBarriers` on the original,
  // unmodified \p F otherwise.
  Instruction *LatchSplitAfter = nullptr;
  for (Instruction &I : *Shape.Latch) {
    if (auto *CI = dyn_cast<CallInst>(&I)) {
      if (std::optional<MatchedBarrier> Matched = matchBarrierCall(*CI);
          Matched && Matched->GroupSync)
        LatchSplitAfter = CI;
    }
  }
  if (LatchSplitAfter) {
    if (!isPureClosedChainAfter(Shape.Latch, LatchSplitAfter, HeaderPhis))
      Shape.LatchIsWaveRegion = true;
  } else if (!isPureClosedChain({Shape.Latch}, HeaderPhis)) {
    Shape.LatchIsWaveRegion = true;
  }
  // Roadmap H159(a): a latch holding wave-lane-specific code is outlined
  // whole, exactly like any `BodyOrder` entry, so the split that would
  // otherwise separate its pure recurrence tail serves no purpose --
  // `outlineChainAtBarriers` splits the region at its own barriers on its
  // own anyway.
  if (Shape.LatchIsWaveRegion)
    LatchSplitAfter = nullptr;

  // Verify every induction's own recurrence value -- the value fed back
  // into its header phi along the loop's backedge -- is provably safe to
  // reference once cloned into the wrapper: either a compile-time
  // constant, or an instruction that will actually live in `Shape.Latch`
  // once the collapsed-single-block case's own split above (if any) has
  // happened. Without this, an induction whose recurrence is instead
  // computed in the (barrier-containing, side-effecting) body portion --
  // outlined into its own separate function, not cloned into the wrapper
  // -- would leave `buildWrapperForLoop`'s own `HeaderMap` lookup for it
  // null, crashing rather than being declined like any other unsupported
  // shape. `isPureClosedChain`/`isPureClosedChainAfter` above only check
  // instructions *within* the examined region's own operands, not this
  // (the header phi's incoming edge itself, which is not one of that
  // region's own instructions).
  //
  // When `Shape.Latch` is itself outlined (roadmap H159(a)) none of its
  // instructions reach the wrapper either, so only a constant or a value
  // the header's own clone already provides can drive the recurrence.
  // Threading a genuinely per-lane recurrence across the backedge is
  // H159(b), still unimplemented.
  //
  // Roadmap H159(b): a recurrence computed inside a per-wave region is
  // still supported, but only as a genuinely per-lane
  // ("wave-persistent") induction threaded through the per-wave spill
  // array instead of a cloned scalar phi -- which additionally requires
  // that the header never reads the induction itself (a per-lane value
  // could not drive the loop's own uniform scalar trip-count condition
  // anyway), and that every use of it inside a region precedes its own
  // recurrence, so no reload can observe the next iteration's value.
  //
  // `Shape.BodyOrder` plus `Shape.Latch` is the region chain in program
  // order here, whether or not the latch is later split in two: both
  // halves of a split latch stay in the same relative order, so
  // `comesBefore` within the unsplit block answers the same question.
  SmallVector<BasicBlock *, 8> RegionOrder(Shape.BodyOrder.begin(),
                                           Shape.BodyOrder.end());
  RegionOrder.push_back(Shape.Latch);
  auto RegionRank = [&](Instruction *I) -> std::optional<unsigned> {
    auto It = find(RegionOrder, I->getParent());
    if (It == RegionOrder.end())
      return std::nullopt;
    return std::distance(RegionOrder.begin(), It);
  };
  // Walked here, before the recurrence checks below, because a
  // wave-persistent induction may legitimately be read after the loop
  // (roadmap H163) and that check needs to know which blocks make up the
  // post-loop chain.
  BasicBlock *SuffixEnd = walkLinearChain(Shape.ExitBlock, Shape.SuffixOrder);
  if (!SuffixEnd || !isa<ReturnInst>(SuffixEnd->getTerminator()))
    return std::nullopt;
  Shape.SuffixOrder.push_back(SuffixEnd);

  // True if a group-sync barrier lies strictly between \p A and \p B,
  // which must be in region order (`PrecedesInRegions(A, B)`).
  auto hasBarrierBetween = [&](Instruction *A, Instruction *B) {
    unsigned RA = *RegionRank(A), RB = *RegionRank(B);
    for (unsigned R = RA; R <= RB; ++R)
      for (Instruction &I : *RegionOrder[R]) {
        if (R == RA && !A->comesBefore(&I))
          continue;
        if (R == RB && !I.comesBefore(B))
          continue;
        auto *CI = dyn_cast<CallInst>(&I);
        if (!CI)
          continue;
        if (std::optional<MatchedBarrier> Matched = matchBarrierCall(*CI);
            Matched && Matched->GroupSync)
          return true;
      }
    return false;
  };
  auto PrecedesInRegions = [&](Instruction *A, Instruction *B) {
    std::optional<unsigned> RA = RegionRank(A);
    std::optional<unsigned> RB = RegionRank(B);
    if (!RA || !RB)
      return false;
    if (*RA != *RB)
      return *RA < *RB;
    return A->comesBefore(B);
  };

  for (LoopInduction &Ind : Shape.Inductions) {
    Value *NextVal = Ind.HeaderPhi->getIncomingValueForBlock(Shape.Latch);
    if (isa<Constant>(NextVal))
      continue;
    auto *NextInst = dyn_cast<Instruction>(NextVal);
    if (!NextInst)
      return std::nullopt;
    if (NextInst->getParent() == Shape.Header)
      continue; // Cloned into the wrapper along with the rest of the header.
    if (!Shape.LatchIsWaveRegion && NextInst->getParent() == Shape.Latch &&
        (!LatchSplitAfter || LatchSplitAfter->comesBefore(NextInst)))
      continue; // The pure recurrence tail, cloned into the wrapper.

    // Everything else is computed inside a per-wave region.
    if (!RegionRank(NextInst))
      return std::nullopt;
    // Roadmap H163: a pure scalar recurrence over nothing but constants
    // and the header's own phis (the loop trip counter's own `add`, left
    // inside an outlined latch by H159(a)) is simply cloned into the
    // wrapper instead, exactly like the header's condition -- it is not
    // per-lane state at all, and the header itself may legitimately read
    // it.
    if (collectClonableScalarRecurrence(NextInst, HeaderPhis,
                                        Shape.ClonedRecurrences))
      continue;
    if (any_of(Ind.HeaderPhi->users(), [&](User *U) {
          auto *UI = dyn_cast<Instruction>(U);
          if (!UI)
            return true;
          if (UI == NextInst || PrecedesInRegions(UI, NextInst))
            return false;
          // Roadmap H165: a use inside `Shape.Header` itself (e.g. a
          // per-iteration broadcast/splat of the phi's *current*
          // iteration value, computed in the header and only consumed
          // later, possibly after the loop) is always fine: the header
          // is cloned into the wrapper whole, once per iteration (see
          // the `NextInst->getParent() == Shape.Header` check just
          // above), so every such use already sees that same clone's
          // value -- including on the exiting iteration, whose header
          // clone is exactly what is live into `Shape.ExitBlock`. This
          // is the same guarantee the `Shape.SuffixOrder` check below
          // gives a direct use after the loop, just one level removed:
          // the header value itself (not the phi) is what the suffix
          // actually reads, and the header's own re-execution each
          // iteration already keeps that value correct without needing
          // its own per-use barrier/order check.
          if (UI->getParent() == Shape.Header)
            return false;
          // Roadmap H163: a read after the loop has finished is always
          // fine -- the slot then holds exactly the value the header phi
          // would have on the exiting edge (the last iteration's
          // store-back, or the seeded initial value if the body never
          // ran), and the post-loop chain gets its own region-top reload
          // just like any in-loop use.
          if (is_contained(Shape.SuffixOrder, UI->getParent()))
            return false;
          // Roadmap H163: a use *after* the recurrence is still fine as
          // long as no group-sync barrier separates the two, because the
          // reload it gets is hoisted to the top of its own barrier
          // region -- ahead of the recurrence's store
          // (`spillValuesLiveAcrossBarriers`). Across a barrier that no
          // longer holds: the two land in different region functions, so
          // the later one's reload would observe the stored next value.
          return !PrecedesInRegions(NextInst, UI) ||
                 hasBarrierBetween(NextInst, UI);
        }))
      return std::nullopt;
    Ind.IsWavePersistent = true;
  }

  for (LoopInduction &Ind : Shape.Inductions) {
    Value *Initial = Ind.HeaderPhi->getIncomingValueForBlock(
        Shape.PrefixOrder.empty() ? &F.getEntryBlock()
                                  : Shape.PrefixOrder.back());
    if (auto *InitialConst = dyn_cast<Constant>(Initial)) {
      Ind.InitialValue = InitialConst;
      continue;
    }
    // Roadmap L425(a): a header phi whose own recurrence feeds back
    // itself unchanged (`NextValue == HeaderPhi`) is loop-invariant, not
    // a genuine per-iteration induction -- common for a per-lane
    // divergence mask computed once ahead of the loop and held constant
    // for its duration (e.g. `active.live.wide`/`active.sideeffect.wide`
    // in a reduction loop whose own exit check never re-diverges). Such
    // a value may legitimately be wave-lane-specific and non-constant,
    // so it can never be cloned into the wrapper's own scalar loop like
    // an ordinary induction is (that clone lives in a separate function
    // with no access to any per-wave value) -- thread it through the
    // per-wave spill array instead, exactly like a genuinely per-lane
    // recurrence (`IsWavePersistent`, roadmap H159(b)), except with no
    // store-back needed, since the seeded value provably never changes
    // (`spillValuesLiveAcrossBarriers`'s own `NextValue == HeaderPhi`
    // case skips it).
    //
    // Roadmap L426: a *genuine* (non-invariant) per-lane induction may
    // also carry a non-constant seed -- e.g. a per-lane divergence mask
    // that both starts from a per-lane-computed value ahead of the loop
    // *and* keeps narrowing every iteration (a collapsed body+latch
    // block's own recurrence, not merely held constant). This needs no
    // extra support beyond what `IsWavePersistent` already provides for
    // a non-constant seed: `spillValuesLiveAcrossBarriers` seeds
    // `Ind.InitialValue` immediately after its own definition rather than
    // unconditionally at the prefix chain's end (so it is never stranded
    // in the wrong `.prefixN` region, see the H155 comment there) and
    // stores `NextValue` back after every recurrence regardless of
    // whether it differs from `HeaderPhi` -- the only two cases that
    // actually differ are whether a store-back is needed at all (skipped
    // above when `NextValue == HeaderPhi`) and whether `NextValue` is
    // itself an `Instruction` (required by `buildWrapperForLoop`'s own
    // `cast<Instruction>`, since a constant or argument recurrence can
    // never need a store-back in the first place).
    Instruction *NextValue = dyn_cast<Instruction>(
        Ind.HeaderPhi->getIncomingValueForBlock(Shape.Latch));
    if (!NextValue)
      return std::nullopt;
    Ind.IsWavePersistent = true;
    Ind.InitialValue = Initial;
  }

  // Every block of `F` must belong to exactly one region: otherwise some
  // other block reaches this shape from elsewhere (a second predecessor
  // this match didn't account for), which is not a shape this milestone
  // supports.
  size_t Covered = Shape.PrefixOrder.size() + 1 /* Header */ +
                   Shape.BodyOrder.size() + 1 /* Latch */ +
                   Shape.SuffixOrder.size();
  if (Covered != F.size())
    return std::nullopt;

  // Every check above has now passed, so this match is final: physically
  // split the collapsed single block (see above) into its own `BodyOrder`
  // entry and `Latch`, the one remaining mutation this function performs
  // (deferred this late so every earlier `std::nullopt` return above
  // still leaves \p F completely untouched). `Shape.Latch`'s own identity
  // does not survive this split -- it becomes the new `BodyOrder` entry,
  // while the freshly split-off tail block becomes the new `Shape.Latch`.
  if (LatchSplitAfter) {
    BasicBlock *OldLatch = Shape.Latch;
    BasicBlock *NewLatch = SplitBlock(OldLatch, LatchSplitAfter->getNextNode(),
                                      static_cast<DominatorTree *>(nullptr));
    Shape.BodyOrder.push_back(OldLatch);
    Shape.Latch = NewLatch;
  }

  return Shape;
}

/// One of `feme::cpu::WaveBodyEnv`'s (or `SIMDizePass`'s trailing
/// resource/root-constant parameters') own parameters that is the *same*
/// value for every wave of a group, not just every lane of one wave --
/// group id, group count (roadmap H6o), the resource/sampler heap, and
/// root constants -- as opposed
/// to a genuinely per-wave one (`wave_index`, `wave_entry_mask`,
/// `wave_groupshared`, `barrier_spill`, any `loopvarN`). A `BranchShape`
/// header condition referencing only these (see `matchBranchShape`) is
/// what makes cloning it into the wrapper as ordinary, once-per-group
/// scalar code (rather than once per wave) sound: a divergent branch a
/// barrier could survive inside has already been turned into masked data
/// flow by this point (`feme::cpu::LinearizePass`), so a *genuinely*
/// per-wave-varying condition here would mean this function's own
/// uniformity classification was wrong, not a shape this milestone should
/// try to support.
bool isUniformWaveBodyArgument(Argument &Arg) {
  StringRef Name = Arg.getName();
  return Name == "resource_heap" || Name == "resource_heap_count" ||
         Name == "sampler_heap" || Name == "sampler_heap_count" ||
         Name == "root_constants" || Name == "root_constant_size" ||
         Name == "image_heap" || Name == "image_heap_count" ||
         Name == "ray_context" || Name == "wave_group_id_x" ||
         Name == "wave_group_id_y" || Name == "wave_group_id_z" ||
         Name == "wave_group_count_x" || Name == "wave_group_count_y" ||
         Name == "wave_group_count_z";
}

/// The shape "Barrier inside a surviving branch" (see the file comment
/// above) supports: a uniform two-way branch -- \p Header's own condition
/// references only constants and `isUniformWaveBodyArgument`-accepted
/// parameters, verified pure/side-effect-free by `isPureClosedChain`, so
/// it is safe to compute once, scalar, in the wrapper -- whose two arms
/// are each a linear chain (\p TrueOrder/\p FalseOrder, empty for a plain
/// `if` with no `else`) that reconverge at \p MergeBlock without a phi of
/// its own (a value one arm computes differently from the other, needed
/// after the branch, is not yet supported -- see `buildWrapperForBranch`),
/// followed by a linear \p SuffixOrder to a `ret`. Every block of the
/// function belongs to exactly one of \p PrefixOrder/\p Header/
/// \p TrueOrder/\p FalseOrder/\p MergeBlock/\p SuffixOrder.
struct BranchShape {
  BasicBlock *Header;
  SmallVector<BasicBlock *, 4> PrefixOrder;
  SmallVector<BasicBlock *, 4> TrueOrder;
  SmallVector<BasicBlock *, 4> FalseOrder;
  BasicBlock *MergeBlock;
  SmallVector<BasicBlock *, 4> SuffixOrder;
};

/// Walks from \p Start following only single-successor unconditional
/// branches, appending every block visited to \p Order, stopping as soon
/// as a block with more than one predecessor is reached (the arms'
/// reconvergence point, per `BranchShape`'s doc comment) -- returned
/// without being added to \p Order -- or returning nullptr (a shape this
/// milestone doesn't support) if a cycle is found first or the chain ends
/// in anything other than an unconditional branch before reconverging.
BasicBlock *walkBranchArm(BasicBlock *Start,
                          SmallVectorImpl<BasicBlock *> &Order) {
  SmallPtrSet<BasicBlock *, 8> Visited;
  BasicBlock *BB = Start;
  while (true) {
    if (BB->hasNPredecessorsOrMore(2))
      return BB;
    if (!Visited.insert(BB).second)
      return nullptr;
    auto *Br = dyn_cast<UncondBrInst>(BB->getTerminator());
    if (!Br)
      return nullptr;
    Order.push_back(BB);
    BB = Br->getSuccessor(0);
  }
}

/// Recognizes \p F's shape as the uniform two-way branch `BranchShape`
/// describes (see its doc comment), or `std::nullopt` if it is not --
/// without emitting any diagnostic, exactly like `matchLoopShape`: an
/// unrecognized shape here just means the existing straight-line
/// `splitAtGroupSyncBarriers` path should be tried (and will emit its own
/// diagnostic if that fails too).
std::optional<BranchShape> matchBranchShape(Function &F) {
  BranchShape Shape;
  BasicBlock *H = walkLinearChain(&F.getEntryBlock(), Shape.PrefixOrder);
  if (!H)
    return std::nullopt;
  auto *HeaderBr = dyn_cast<CondBrInst>(H->getTerminator());
  if (!HeaderBr)
    return std::nullopt;
  Shape.Header = H;
  if (!isPureClosedChain({H}, {}, isUniformWaveBodyArgument))
    return std::nullopt;

  BasicBlock *TrueMerge =
      walkBranchArm(HeaderBr->getSuccessor(0), Shape.TrueOrder);
  BasicBlock *FalseMerge =
      walkBranchArm(HeaderBr->getSuccessor(1), Shape.FalseOrder);
  if (!TrueMerge || !FalseMerge || TrueMerge != FalseMerge)
    return std::nullopt;
  Shape.MergeBlock = TrueMerge;

  // A value one arm computes differently from the other, needed after the
  // branch, would show up here as a phi -- not yet supported (see
  // `BranchShape`'s doc comment).
  if (!Shape.MergeBlock->phis().empty())
    return std::nullopt;

  BasicBlock *SuffixEnd = walkLinearChain(Shape.MergeBlock, Shape.SuffixOrder);
  if (!SuffixEnd || !isa<ReturnInst>(SuffixEnd->getTerminator()))
    return std::nullopt;
  Shape.SuffixOrder.push_back(SuffixEnd);

  // Every block of `F` must belong to exactly one region: otherwise some
  // other block reaches this shape from elsewhere, which is not a shape
  // this milestone supports (see `matchLoopShape`'s identical check).
  size_t Covered = Shape.PrefixOrder.size() + 1 /* Header */ +
                   Shape.TrueOrder.size() + Shape.FalseOrder.size() +
                   Shape.SuffixOrder.size();
  if (Covered != F.size())
    return std::nullopt;

  return Shape;
}

/// into its own new function named \p WaveBody's name + \p NameSuffix,
/// splicing those blocks out of \p WaveBody and, unless \p EndsInRet
/// (the chain's last block already ends with a `ret`), redirecting every
/// terminator edge that leaves \p Chain to a `ret void`. Every reference
/// to one of \p WaveBody's own parameters is rewritten to the new
/// function's corresponding one (see `splitAtGroupSyncBarriers`'s
/// identical rewrite).
///
/// Roadmap L323: the chain's *last* block is not always the only one
/// whose terminator leaves \p Chain. A uniform safe diamond
/// (`matchSafeDiamond`) inside the chain may have an empty "false" arm,
/// in which case its header block branches straight from inside the
/// chain to the chain's own external successor (e.g. a loop's `Latch`)
/// -- a real, pre-existing block earlier than `Chain.back()`, not the
/// synthetic single exit a plain linear chain always ends with. Only
/// ever patching `Chain.back()`'s own terminator left that earlier
/// block's edge dangling, referencing a `BasicBlock` that had just been
/// spliced into a *different* function -- invalid IR that only
/// surfaced later, as an IR-verifier "use after def destroyed" assertion
/// once something finally tried to erase that now-cross-function-
/// referenced block. Every such edge is now found and redirected,
/// however many blocks it spans, not just assumed to be exactly one and
/// exactly last.
Function *outlineChain(Function &WaveBody, ArrayRef<BasicBlock *> Chain,
                       const Twine &NameSuffix, bool EndsInRet) {
  Function *Fn =
      Function::Create(WaveBody.getFunctionType(), GlobalValue::InternalLinkage,
                       WaveBody.getAddressSpace(),
                       WaveBody.getName() + NameSuffix, WaveBody.getParent());
  Fn->copyAttributesFrom(&WaveBody);
  Fn->setComdat(WaveBody.getComdat());
  for (auto [OldArg, NewArg] : llvm::zip(WaveBody.args(), Fn->args()))
    NewArg.setName(OldArg.getName());

  // Move each block over individually, in `Chain`'s own (logical) order,
  // rather than as a single contiguous-range splice: nothing guarantees
  // `Chain`'s blocks are ilist-adjacent in `WaveBody` (see the identical
  // reasoning -- and the real bug this fixed -- in
  // `splitAtGroupSyncBarriers`, roadmap L7m); a range splice there would
  // silently carry along unrelated blocks physically in between, or (for
  // a not-yet-observed `Chain` whose own blocks aren't ilist-contiguous)
  // leave some of `Chain`'s own blocks behind instead.
  SmallPtrSet<BasicBlock *, 8> ChainBlocks(Chain.begin(), Chain.end());
  for (BasicBlock *BB : Chain)
    Fn->splice(Fn->end(), &WaveBody, BB->getIterator());

  if (!EndsInRet) {
    // A lazily-created, single shared `ret void` block every out-of-chain
    // edge is redirected to -- only materialized if a `CondBr` actually
    // needs one (see below); a plain `UncondBr` whose sole successor
    // leaves `Chain` is instead rewritten in place, exactly as before,
    // needing no extra block at all.
    BasicBlock *RetBB = nullptr;
    auto GetRetBB = [&]() -> BasicBlock * {
      if (!RetBB) {
        RetBB = BasicBlock::Create(Fn->getContext(), "exit", Fn);
        IRBuilder<>(RetBB).CreateRetVoid();
      }
      return RetBB;
    };
    bool FoundExit = false;
    for (BasicBlock &BB : *Fn) {
      Instruction *Term = BB.getTerminator();
      if (auto *UBr = dyn_cast<UncondBrInst>(Term)) {
        if (ChainBlocks.contains(UBr->getSuccessor(0)))
          continue;
        FoundExit = true;
        Term->eraseFromParent();
        IRBuilder<>(&BB).CreateRetVoid();
        continue;
      }
      auto *CBr = dyn_cast<CondBrInst>(Term);
      if (!CBr)
        continue;
      for (unsigned S = 0; S != 2; ++S) {
        if (ChainBlocks.contains(CBr->getSuccessor(S)))
          continue;
        FoundExit = true;
        CBr->setSuccessor(S, GetRetBB());
      }
    }
    assert(FoundExit &&
          "no out-of-chain terminator edge found in a !EndsInRet chain");
  }

  for (Instruction &I : instructions(*Fn))
    for (Use &U : I.operands())
      if (auto *Arg = dyn_cast<Argument>(U.get());
          Arg && Arg->getParent() == &WaveBody)
        U.set(Fn->getArg(Arg->getArgNo()));
  return Fn;
}

/// Rebuilds the (possibly now-longer, thanks to an earlier `SplitBlock`
/// call) linear chain of blocks starting at \p Start, walking each block's
/// own unconditional-branch successor until either that successor is
/// \p StopBefore (excluded from the result -- the chain's own logical
/// "next" region after this one, e.g. a loop's `Latch`, a branch's
/// `MergeBlock`, or a loop's `Header` for its own prefix chain) or the
/// current block's own terminator is a `ReturnInst` (included, and the
/// walk stops there instead -- a chain whose own last block already ends
/// in `ret`, e.g. a `LoopShape`/`BranchShape`'s suffix; pass `nullptr` for
/// \p StopBefore in that case).
SmallVector<BasicBlock *, 8> rebuildSplitChainOrder(BasicBlock *Start,
                                                    BasicBlock *StopBefore) {
  SmallVector<BasicBlock *, 8> Order;
  SmallPtrSet<BasicBlock *, 8> Visited;
  BasicBlock *Cur = Start;
  while (true) {
    Order.push_back(Cur);
    Visited.insert(Cur);
    if (isa<ReturnInst>(Cur->getTerminator()))
      break;
    if (auto *Br = dyn_cast<UncondBrInst>(Cur->getTerminator())) {
      if (Br->getSuccessor(0) == StopBefore)
        break;
      Cur = Br->getSuccessor(0);
      continue;
    }
    // Roadmap H158: the chain may contain a uniform "safe diamond" of its
    // own (`matchSafeDiamond`, the same shape `isLinearChain` and
    // `matchLoopShape` already recognize while establishing the chain).
    // Both its arms are barrier-free by construction, so the whole
    // diamond always lands inside whichever single region contains it --
    // it just has to be walked through here, with both arms' blocks
    // appended in turn, rather than assumed away as an unconditional
    // branch.
    BasicBlock *Merge = matchSafeDiamond(Cur, Visited, Order);
    if (!Merge)
      Merge = matchBarrierFreeRegion(Cur, Visited, Order);
    assert(Merge && "chain shape not established by its own matcher");
    if (Merge == StopBefore)
      break;
    Cur = Merge;
  }
  return Order;
}

/// Splits \p ChainOrder (a linear chain already established by
/// `walkLinearChain`, e.g. a `LoopShape`/`BranchShape`'s prefix, body, or
/// suffix region) at each `..._with_group_sync` barrier found within it,
/// exactly like `splitAtGroupSyncBarriers` does for a whole straight-line
/// function, but outlining every resulting chunk -- including the last --
/// into its own new function named \p WaveBody's name + \p NameSuffix plus
/// its own index (see `outlineChain`), rather than reusing \p WaveBody's
/// own identity for one of them, since \p WaveBody has other blocks left
/// to deal with once this returns. \p StopBefore is the chain's own
/// logical successor once rebuilt after `SplitBlock` (see
/// `rebuildSplitChainOrder`); pass `nullptr` if \p ChainOrder's own last
/// block already ends in a `ret`, in which case only the final outlined
/// region gets `EndsInRet=true`. Appends each boundary's memory scope, in
/// barrier order, to \p Boundaries.
SmallVector<Function *, 4>
outlineChainAtBarriers(Function &WaveBody, ArrayRef<BasicBlock *> ChainOrder,
                       BasicBlock *StopBefore, const Twine &NameSuffix,
                       SmallVectorImpl<RegionBoundary> &Boundaries) {
  SmallVector<CallInst *, 4> Barriers;
  SmallVector<BarrierMemoryScope, 4> Scopes;
  for (BasicBlock *BB : ChainOrder)
    for (Instruction &I : *BB)
      if (auto *CI = dyn_cast<CallInst>(&I))
        if (std::optional<MatchedBarrier> Matched = matchBarrierCall(*CI);
            Matched && Matched->GroupSync) {
          Barriers.push_back(CI);
          Scopes.push_back(Matched->MemoryScope);
        }

  SmallPtrSet<BasicBlock *, 4> BoundaryBlocks;
  for (CallInst *Barrier : Barriers) {
    BasicBlock *After = SplitBlock(Barrier->getParent(), Barrier,
                                   static_cast<DominatorTree *>(nullptr));
    BoundaryBlocks.insert(After);
    Barrier->eraseFromParent();
  }
  for (BarrierMemoryScope Scope : Scopes)
    Boundaries.push_back({Scope});

  SmallVector<BasicBlock *, 8> PostSplitOrder =
      rebuildSplitChainOrder(ChainOrder.front(), StopBefore);

  SmallVector<SmallVector<BasicBlock *, 8>, 4> RegionBlocks(1);
  for (BasicBlock *BB : PostSplitOrder) {
    if (BoundaryBlocks.contains(BB))
      RegionBlocks.emplace_back();
    RegionBlocks.back().push_back(BB);
  }

  bool LastEndsInRet = isa<ReturnInst>(PostSplitOrder.back()->getTerminator());
  SmallVector<Function *, 4> Regions;
  for (unsigned R = 0, E = RegionBlocks.size(); R != E; ++R)
    Regions.push_back(outlineChain(WaveBody, RegionBlocks[R],
                                   NameSuffix + Twine(R),
                                   /*EndsInRet=*/LastEndsInRet && R + 1 == E));
  return Regions;
}

/// Splits \p BodyOrder (the loop-body portion of a `LoopShape`, not
/// including its `Latch`) at each `..._with_group_sync` barrier found
/// within it (see `outlineChainAtBarriers`) into its own `.bodyN`-suffixed
/// functions.
SmallVector<Function *, 4>
splitLoopBodyAtBarriers(Function &WaveBody, ArrayRef<BasicBlock *> BodyOrder,
                        BasicBlock *Latch,
                        SmallVectorImpl<RegionBoundary> &Boundaries) {
  return outlineChainAtBarriers(WaveBody, BodyOrder, Latch, ".body",
                                Boundaries);
}

/// Builds the exported `feme_cpu_entry_<name>` wrapper for a wave body
/// matching `LoopShape` -- "Barriers inside a uniform loop" in the file
/// comment above. \p WaveBody's header/latch (pure, side-effect-free
/// scalar recurrence, verified by `matchLoopShape`) are cloned directly
/// into the wrapper as an ordinary scalar loop, run once per iteration
/// rather than once per wave; its prefix chain, body chain, and suffix
/// chain are each split at their own group-sync barrier(s) (roadmap H155)
/// into one or more region functions, invoked through the usual per-wave
/// `buildWaveLoop`, with a fence between consecutive regions of the same
/// chain. Returns nullptr (having emitted a diagnostic) if a region's
/// cross-barrier liveness is not one this milestone's spilling supports.
/// Roadmap L429: true if \p I (a `Shape.Header`-local, non-phi
/// instruction) transitively depends -- following only other
/// `Header`-local, non-phi instructions -- on any phi in \p
/// PersistentPhis. Such a value is genuinely per-lane/per-wave (it reads
/// a `WavePersistentValue` whose slot differs across waves), so it can
/// never be correctly computed just once, in the wrapper's own scalar
/// `LoopHeaderBB` clone of `Shape.Header` -- unlike an ordinary
/// `HeaderDerivedValues` entry (see `buildWrapperForLoop` below), whose
/// operands are all loop-invariant or driven by a `ScalarInduction`'s own
/// per-iteration wrapper phi, and so really is the same for every wave.
/// A `Header` phi that is *not* itself one of \p PersistentPhis (i.e. a
/// `ScalarInduction`) does not propagate the dependency: the wrapper's own
/// `LoopHeaderBB` clone already recomputes it correctly every iteration.
bool dependsOnPersistentInduction(Instruction *I, BasicBlock *Header,
                                  const SmallPtrSetImpl<PHINode *> &PersistentPhis,
                                  SmallPtrSetImpl<Instruction *> &Visited) {
  if (!Visited.insert(I).second)
    return false;
  for (Value *Op : I->operand_values()) {
    auto *OpI = dyn_cast<Instruction>(Op);
    if (!OpI || OpI->getParent() != Header)
      continue;
    if (auto *PN = dyn_cast<PHINode>(OpI)) {
      if (PersistentPhis.contains(PN))
        return true;
      continue;
    }
    if (dependsOnPersistentInduction(OpI, Header, PersistentPhis, Visited))
      return true;
  }
  return false;
}

/// Roadmap L429: clones \p I -- and, recursively, any `Header`-local,
/// non-phi instruction it depends on that is not already in \p LocalMap --
/// in place immediately before \p InsertBefore, caching each clone in
/// \p LocalMap so a chain with a diamond-shaped dependency (two
/// instructions sharing a common `Header`-local ancestor) still only
/// clones that ancestor once per call site. Any operand that is *not* a
/// `Header`-local, non-phi instruction -- a constant, an already-available
/// value, or (deliberately) one of `Header`'s own phis, including a
/// `WavePersistentValue`'s -- passes through unchanged: left pointing at
/// the original phi, a `PersistentInduction`'s own use there is then
/// picked up and reload-rewritten by `spillValuesLiveAcrossBarriers`'s
/// usual per-wave-phi scan exactly like any other in-region use, since
/// this clone now lives inside \p InsertBefore's own region.
Instruction *cloneHeaderChainAt(Instruction *I, BasicBlock *Header,
                                Instruction *InsertBefore,
                                ValueToValueMapTy &LocalMap) {
  if (auto It = LocalMap.find(I); It != LocalMap.end())
    return cast<Instruction>(&*It->second);
  Instruction *Clone = I->clone();
  // Roadmap L429: remap every `Header`-local operand -- which may itself
  // insert further clones immediately before `InsertBefore` -- *before*
  // inserting `Clone` there too, so each such ancestor clone ends up
  // ordered ahead of (and so dominates) every descendant that reads it;
  // reversing this order would insert `Clone` first, ahead of operand
  // clones it depends on.
  LocalMap[I] = Clone;
  for (Use &Op : Clone->operands()) {
    auto *OpI = dyn_cast<Instruction>(Op.get());
    if (!OpI || OpI->getParent() != Header || isa<PHINode>(OpI))
      continue;
    Op.set(cloneHeaderChainAt(OpI, Header, InsertBefore, LocalMap));
  }
  Clone->insertBefore(InsertBefore->getIterator());
  return Clone;
}

/// Roadmap H159(a): a latch that is itself wave-lane-specific
/// (`LoopShape::LatchIsWaveRegion`) is instead outlined as the body
/// chain's own last region rather than cloned, in which case every
/// induction's recurrence comes from the header's clone (or is a
/// constant).
Function *buildWrapperForLoop(Function &WaveBodyIn, LoopShape Shape,
                              unsigned WaveSize, uint32_t GroupSizeTotal,
                              uint32_t WavesPerGroup,
                              Function *ExecutionContinue) {
  bool IsMesh = feme::getShaderStage(WaveBodyIn) == feme::ShaderStage::Mesh;
  bool IsTask =
      feme::getShaderStage(WaveBodyIn) == feme::ShaderStage::Amplification;
  Function *WaveBody = &WaveBodyIn;
  Module &M = *WaveBody->getParent();
  LLVMContext &Ctx = M.getContext();

  // Roadmap H159(a): the loop's per-wave region chain is `Shape.BodyOrder`
  // plus, when the latch holds wave-lane-specific code, `Shape.Latch`
  // itself -- the one set of blocks outlined out of `WaveBody` and run
  // once per wave inside the wrapper's own scalar loop body, as opposed
  // to the header (and, otherwise, the latch) cloned into the wrapper as
  // once-per-iteration scalar code.
  SmallVector<BasicBlock *, 8> WaveRegionOrder(Shape.BodyOrder.begin(),
                                               Shape.BodyOrder.end());
  if (Shape.LatchIsWaveRegion)
    WaveRegionOrder.push_back(Shape.Latch);
  auto IsInWaveRegion = [&](BasicBlock *BB) {
    return is_contained(WaveRegionOrder, BB);
  };
  auto IsInWaveRegionOrSuffix = [&](BasicBlock *BB) {
    return IsInWaveRegion(BB) || is_contained(Shape.SuffixOrder, BB);
  };

  // Roadmap H159(b): split the loop's inductions into the ordinary scalar
  // ones -- cloned into the wrapper as its own scalar loop phis, and
  // passed into each region by `loopvarN` parameter -- and the genuinely
  // per-lane ones, which instead live in a slot of the per-wave spill
  // array across the loop's backedge (see `WavePersistentValue`) and so
  // need neither a wrapper phi nor a `loopvarN` parameter.
  SmallVector<LoopInduction, 2> ScalarInductions;
  SmallVector<LoopInduction, 2> PersistentInductions;
  for (const LoopInduction &Ind : Shape.Inductions)
    (Ind.IsWavePersistent ? PersistentInductions : ScalarInductions)
        .push_back(Ind);

  // Each induction's recurrence value must be read before any outlining
  // moves `Shape.Latch` (and so invalidates walking the header phi's
  // incoming blocks) into its own region function.
  SmallVector<Value *, 2> NextValues;
  for (LoopInduction &Ind : ScalarInductions)
    NextValues.push_back(Ind.HeaderPhi->getIncomingValueForBlock(Shape.Latch));
  // Roadmap H163: a stranded scalar recurrence is cloned into the
  // wrapper's own latch far below, but its operands must be snapshotted
  // here -- the `loopvarN` rewriting just below replaces its uses of the
  // header's phis with the region function's own arguments (leaving the
  // original, now dead, copy behind in the outlined region), which the
  // wrapper-side clone must not inherit.
  SmallVector<SmallVector<Value *, 4>, 4> ClonedRecurrenceOperands;
  for (Instruction *I : Shape.ClonedRecurrences)
    ClonedRecurrenceOperands.emplace_back(I->operand_values().begin(),
                                          I->operand_values().end());

  SmallVector<WavePersistentValue, 2> Persistent;
  assert(PersistentInductions.empty() || !Shape.PrefixOrder.empty());
  for (LoopInduction &Ind : PersistentInductions) {
    // Roadmap L425(a): the seed store must land before any later
    // group-sync barrier still ahead of it in the prefix chain (roadmap
    // H155: a prefix may contain its own barriers, each outlined into
    // its own separate `.prefixN` region) -- `spillValuesLiveAcrossBarriers`
    // only spills values already live in \p F when it runs, not a new
    // store this loop is about to insert, so a non-constant
    // `InitialValue` (roadmap L425(a)'s own loop-invariant case; a
    // constant needs no such care, since it is never a barrier-crossing
    // SSA value at all) must be seeded immediately after its own
    // definition instead of unconditionally at the prefix chain's very
    // end, which could otherwise strand the seed store in a later
    // `.prefixN` region than the value it reads.
    Instruction *SeedInsertBefore = Shape.PrefixOrder.back()->getTerminator();
    if (auto *InitialInst = dyn_cast<Instruction>(Ind.InitialValue))
      SeedInsertBefore = isa<PHINode>(InitialInst)
                             ? &*InitialInst->getParent()->getFirstNonPHIIt()
                             : InitialInst->getNextNode();
    Persistent.push_back(
        {Ind.HeaderPhi, Ind.InitialValue,
         cast<Instruction>(
             Ind.HeaderPhi->getIncomingValueForBlock(Shape.Latch)),
         SeedInsertBefore, WaveRegionOrder, Shape.SuffixOrder});
  }

  // Give the body/suffix chains' uses of each header induction phi their own
  // trailing `loopvarN` parameter (see the file comment's "Barriers inside
  // a uniform loop" case): the phi itself does not survive into any region
  // function, since `Shape.Header` is cloned into the wrapper, not
  // outlined.
  SmallVector<unsigned, 2> LoopVarArgNo;
  for (auto [N, Ind] : llvm::enumerate(ScalarInductions)) {
    SmallVector<Use *, 4> UsesInBody;
    for (Use &U : Ind.HeaderPhi->uses())
      if (auto *UI = dyn_cast<Instruction>(U.getUser());
          UI && IsInWaveRegionOrSuffix(UI->getParent()))
        UsesInBody.push_back(&U);

    auto AppendResult = appendTrailingParam(*WaveBody, Ind.HeaderPhi->getType(),
                                            "loopvar" + Twine(N));
    WaveBody = AppendResult.first;
    Argument *NewArg = AppendResult.second;
    LoopVarArgNo.push_back(NewArg->getArgNo());
    for (Use *U : UsesInBody)
      U->set(NewArg);
  }

  // Roadmap H124e(a)/H165: the body chain -- or, per H165, `Shape.Suffix`
  // after the loop has exited -- may also directly reference some OTHER
  // (non-phi) instruction still local to `Shape.Header`: e.g. a
  // `feme::cpu::SIMDizePass`-inserted per-iteration "splat" of an
  // induction variable, computed once in the header and either reused
  // unchanged by the barrier region(s) (H124e(a)) or read once more,
  // post-loop, to store out that induction's final value (H165) --
  // previously untested, since a loop whose body chain referenced a
  // header-local value like this never successfully matched
  // `matchLoopShape` at all until this milestone's collapsed-single-block-
  // latch case started recognizing this shape. `Shape.Header` is cloned
  // (not outlined) exactly like its own phis above, so give each such
  // value the same trailing-parameter treatment, continuing the same
  // `loopvarN` numbering right after the real inductions --
  // `buildWaveLoop`'s own by-name dispatch already threads any `loopvarN`
  // parameter through `LoopScalars` without needing to know the
  // difference between a genuine induction and one of these, and
  // `SuffixRegions` below is built from the same, already-extended
  // `WaveBody`/`LoopScalars` as every other region.
  SmallPtrSet<PHINode *, 2> PersistentPhis;
  for (LoopInduction &Ind : PersistentInductions)
    PersistentPhis.insert(Ind.HeaderPhi);

  SmallVector<Instruction *, 2> HeaderDerivedValues;
  for (Instruction &I : *Shape.Header) {
    if (isa<PHINode>(I) || I.isTerminator())
      continue;
    if (any_of(I.uses(), [&](Use &U) {
          auto *UI = dyn_cast<Instruction>(U.getUser());
          return UI && IsInWaveRegionOrSuffix(UI->getParent());
        })) {
      // Roadmap L429: a header-local value that (transitively) reads a
      // `WavePersistentValue`'s own phi is genuinely per-wave -- unlike
      // every other `HeaderDerivedValues` entry, it cannot be given the
      // ordinary "clone once into the wrapper's scalar `LoopHeaderBB`"
      // treatment below (there is no single per-wave value to clone: the
      // phi's real value lives in a slot that differs across waves, and
      // `LoopHeaderBB` itself runs once per iteration, outside any
      // per-wave loop, with no `WaveIndex` to read a slot by). Recompute
      // it fresh at each of its own uses instead, directly inside
      // whichever per-wave region that use lives in: `spillValuesLive-
      // AcrossBarriers` below has not run yet, so the `PersistentPhis`
      // it is about to rewrite into a per-wave reload are still fully
      // live, and this clone's own brand-new use of one, now sitting
      // inside that region for the first time, is simply one more
      // genuine in-region use for that same reload-rewriting pass to
      // find and handle exactly like any other -- no further special
      // casing is needed downstream.
      SmallPtrSet<Instruction *, 4> Visited;
      if (dependsOnPersistentInduction(&I, Shape.Header, PersistentPhis,
                                       Visited)) {
        SmallVector<Use *, 4> UsesInBody;
        for (Use &U : I.uses())
          if (auto *UI = dyn_cast<Instruction>(U.getUser());
              UI && IsInWaveRegionOrSuffix(UI->getParent()))
            UsesInBody.push_back(&U);
        for (Use *U : UsesInBody) {
          auto *User = cast<Instruction>(U->getUser());
          Instruction *InsertBefore = User;
          if (auto *UserPN = dyn_cast<PHINode>(User))
            InsertBefore = UserPN->getIncomingBlock(*U)->getTerminator();
          ValueToValueMapTy LocalMap;
          U->set(cloneHeaderChainAt(&I, Shape.Header, InsertBefore, LocalMap));
        }
        continue;
      }
      HeaderDerivedValues.push_back(&I);
    }
  }
  for (auto [M, HV] : llvm::enumerate(HeaderDerivedValues)) {
    unsigned N = ScalarInductions.size() + M;
    SmallVector<Use *, 4> UsesInBody;
    for (Use &U : HV->uses())
      if (auto *UI = dyn_cast<Instruction>(U.getUser());
          UI && IsInWaveRegionOrSuffix(UI->getParent()))
        UsesInBody.push_back(&U);

    auto AppendResult =
        appendTrailingParam(*WaveBody, HV->getType(), "loopvar" + Twine(N));
    WaveBody = AppendResult.first;
    Argument *NewArg = AppendResult.second;
    for (Use *U : UsesInBody)
      U->set(NewArg);
  }
  // Refresh `Shape`'s pointers: `appendTrailingParam` moved every
  // instruction/block into a new function unchanged, so only `WaveBody`
  // itself (and the header/latch phi/instruction identities, unaffected by
  // that move) matter going forward -- `Shape.Header`/`Shape.Latch`/
  // `Shape.*Order`'s `BasicBlock*`s remain valid.

  SmallVector<CallInst *, 4> Barriers;
  DenseMap<Instruction *, unsigned> IndexOf;
  unsigned Idx = 0;
  // Roadmap H155: `Shape.PrefixOrder`/`Shape.SuffixOrder` may now contain
  // their own group-sync barrier(s), exactly like `Shape.BodyOrder` --
  // index and collect barriers from all three chains, in their natural
  // temporal order, so `spillValuesLiveAcrossBarriers`'s own
  // def-before-barrier check below recognizes a value defined in one
  // chain (e.g. a wave-invariant computation hoisted ahead of the loop)
  // and used after any barrier in any later chain, exactly like the
  // straight-line (non-loop) path's `splitAtGroupSyncBarriers` already
  // does by indexing its whole linear chain in one pass.
  SmallVector<BasicBlock *, 8> SpillOrder;
  auto IndexChain = [&](ArrayRef<BasicBlock *> Chain) {
    for (BasicBlock *BB : Chain) {
      SpillOrder.push_back(BB);
      for (Instruction &I : *BB) {
        IndexOf[&I] = Idx++;
        if (auto *CI = dyn_cast<CallInst>(&I))
          if (std::optional<MatchedBarrier> Matched = matchBarrierCall(*CI);
              Matched && Matched->GroupSync)
            Barriers.push_back(CI);
      }
    }
  };
  IndexChain(Shape.PrefixOrder);
  IndexChain(WaveRegionOrder);
  IndexChain(Shape.SuffixOrder);
  // Roadmap H163: the prefix/loop/suffix chain boundaries are region
  // boundaries in their own right -- each chain is outlined separately --
  // so a value crossing one needs spilling even with no barrier there.
  SmallVector<unsigned, 2> ChainBoundaries;
  if (!Shape.PrefixOrder.empty())
    ChainBoundaries.push_back(
        IndexOf[Shape.PrefixOrder.back()->getTerminator()]);
  if (!WaveRegionOrder.empty())
    ChainBoundaries.push_back(IndexOf[WaveRegionOrder.back()->getTerminator()]);
  StructType *SpillTy = nullptr;
  if (!spillValuesLiveAcrossBarriers(WaveBody, SpillOrder, Barriers, IndexOf,
                                     SpillTy, Persistent, ChainBoundaries))
    return nullptr;

  // Every wave-persistent induction now reads and writes its own per-wave
  // slot instead of the header phi, which no region references any more:
  // drop it before outlining moves its incoming value out of this
  // function entirely.
  for (LoopInduction &Ind : PersistentInductions) {
    Ind.HeaderPhi->replaceAllUsesWith(
        PoisonValue::get(Ind.HeaderPhi->getType()));
    Ind.HeaderPhi->eraseFromParent();
  }

  SmallVector<RegionBoundary, 4> PrefixBoundaries;
  SmallVector<Function *, 4> PrefixRegions =
      Shape.PrefixOrder.empty()
          ? SmallVector<Function *, 4>()
          : outlineChainAtBarriers(*WaveBody, Shape.PrefixOrder, Shape.Header,
                                   ".prefix", PrefixBoundaries);
  SmallVector<RegionBoundary, 4> Boundaries;
  // An outlined latch (roadmap H159(a)) is just this chain's own last
  // entry; the chain then runs right up to the loop's backedge, so the
  // walk stops before `Shape.Header` rather than before `Shape.Latch`.
  SmallVector<Function *, 4> BodyRegions = splitLoopBodyAtBarriers(
      *WaveBody, WaveRegionOrder,
      Shape.LatchIsWaveRegion ? Shape.Header : Shape.Latch, Boundaries);
  SmallVector<RegionBoundary, 4> SuffixBoundaries;
  SmallVector<Function *, 4> SuffixRegions = outlineChainAtBarriers(
      *WaveBody, Shape.SuffixOrder, nullptr, ".suffix", SuffixBoundaries);

  // `WaveBody` now contains only the (dead) header/latch; clone their
  // instructions directly into the wrapper below, then discard it.
  GroupSharedLayout GSLayout = computeGroupSharedLayout(M);
  StructType *ArgsTy = IsMesh   ? getMeshArgsType(Ctx)
                       : IsTask ? getTaskArgsType(Ctx)
                                : getDispatchArgsType(Ctx);
  Type *PtrTy = PointerType::get(Ctx, 0);
  std::string WrapperName = getEntrySymbolName(WaveBody->getName());
  FunctionType *WrapperTy =
      FunctionType::get(Type::getVoidTy(Ctx), {PtrTy}, false);
  Function *Wrapper =
      Function::Create(WrapperTy, GlobalValue::ExternalLinkage, WrapperName, M);
  Argument *Args = Wrapper->getArg(0);
  Args->setName("args");

  BasicBlock *EntryBB = BasicBlock::Create(Ctx, "entry", Wrapper);
  IRBuilder<> Entry(EntryBB);
  WrapperEnv WEnv =
      buildWrapperEnv(Entry, ArgsTy, Args, GSLayout, SpillTy, WavesPerGroup,
                      IsMesh, IsTask, ExecutionContinue);

  // The prefix region's own wave loop runs before the wrapper's scalar
  // loop phi(s) exist; it never actually reads its `loopvarN` parameter
  // (only the loop body does), so a poison placeholder is safe there --
  // needed for every `loopvarN` slot, not just the genuine inductions:
  // `outlineChain` always copies `WaveBody`'s *current* (already fully
  // extended) function type verbatim, so each `PrefixRegions` entry
  // carries a `loopvarN` parameter for each `HeaderDerivedValues` entry
  // too, even though its own body never references one.
  SmallVector<Value *, 2> LoopScalars;
  for (LoopInduction &Ind : ScalarInductions)
    LoopScalars.push_back(PoisonValue::get(Ind.HeaderPhi->getType()));
  for (Instruction *HV : HeaderDerivedValues)
    LoopScalars.push_back(PoisonValue::get(HV->getType()));

  BasicBlock *Pred = EntryBB;
  for (unsigned R = 0, E = PrefixRegions.size(); R != E; ++R) {
    std::string Suffix = (Twine(".prefix") + Twine(R)).str();
    BasicBlock *ExitBB =
        buildWaveLoop(*Wrapper, Pred, *PrefixRegions[R], WEnv, WaveSize,
                      GroupSizeTotal, WavesPerGroup, Suffix, LoopScalars);
    if (R + 1 != E) {
      IRBuilder<> ExitBuilder(ExitBB);
      ExitBuilder.CreateFence(AtomicOrdering::AcquireRelease,
                              syncScopeFor(PrefixBoundaries[R].MemoryScope));
    }
    Pred = ExitBB;
  }

  BasicBlock *LoopHeaderBB = BasicBlock::Create(Ctx, "loop.header", Wrapper);
  BasicBlock *LoopBodyBB = BasicBlock::Create(Ctx, "loop.body.iter", Wrapper);
  BasicBlock *LoopLatchBB = BasicBlock::Create(Ctx, "loop.latch", Wrapper);
  BasicBlock *LoopExitBB = BasicBlock::Create(Ctx, "loop.exit", Wrapper);
  IRBuilder<>(Pred).CreateBr(LoopHeaderBB);

  // Clone the header's phis and its pure comparison directly as the
  // wrapper's own scalar loop condition (see the file comment's "Barriers
  // inside a uniform loop" case): this runs once per iteration, not once
  // per wave.
  IRBuilder<> LoopHeader(LoopHeaderBB);
  SmallVector<PHINode *, 2> WrapperPhis;
  for (auto [N, Ind] : llvm::enumerate(ScalarInductions)) {
    PHINode *NewPhi =
        LoopHeader.CreatePHI(Ind.HeaderPhi->getType(), 2, "loopvar" + Twine(N));
    NewPhi->addIncoming(Ind.InitialValue, Pred);
    WrapperPhis.push_back(NewPhi);
    LoopScalars[N] = NewPhi;
  }
  ValueToValueMapTy HeaderMap;
  for (auto [Ind, NewPhi] : llvm::zip(ScalarInductions, WrapperPhis))
    HeaderMap[Ind.HeaderPhi] = NewPhi;
  Instruction *ClonedCond = nullptr;
  for (Instruction &I : *Shape.Header) {
    if (isa<PHINode>(&I) || I.isTerminator())
      continue;
    Instruction *Clone = I.clone();
    RemapInstruction(Clone, HeaderMap, RF_IgnoreMissingLocals);
    LoopHeader.Insert(Clone);
    HeaderMap[&I] = Clone;
    ClonedCond = Clone;
  }
  // Overwrite each `HeaderDerivedValues` entry's placeholder (reserved
  // above) with its own cloned wrapper-side value: unlike a genuine
  // induction, no phi is needed here at all -- `LoopHeaderBB` itself
  // re-executes (and so recomputes this value fresh) every iteration,
  // ahead of `LoopBodyBB`, so the plain cloned `Instruction*` already
  // dominates every body region's own call site.
  for (auto [M, HV] : llvm::enumerate(HeaderDerivedValues))
    LoopScalars[ScalarInductions.size() + M] = HeaderMap[HV];
  auto *HeaderBr = cast<CondBrInst>(Shape.Header->getTerminator());
  Value *Cond = ClonedCond
                    ? static_cast<Value *>(ClonedCond)
                    : static_cast<Value *>(HeaderMap[HeaderBr->getCondition()]);
  bool BodyIsSucc0 = HeaderBr->getSuccessor(0) != Shape.ExitBlock;
  LoopHeader.CreateCondBr(Cond, BodyIsSucc0 ? LoopBodyBB : LoopExitBB,
                          BodyIsSucc0 ? LoopExitBB : LoopBodyBB);

  BasicBlock *BodyPred = LoopBodyBB;
  for (unsigned R = 0, E = BodyRegions.size(); R != E; ++R) {
    // Materialize to a `std::string` immediately (`.str()`) rather than
    // storing the `Twine` concatenation itself: `Twine`'s own nodes hold
    // pointers to their (here, temporary) operands, which are destroyed
    // at the end of this full expression -- storing the result and using
    // it on the next statement (as `buildWaveLoop` below does) is a
    // stack-use-after-scope (see DXSAToLLVMIRTranslator.cpp's
    // `breakc`/`breakc_nz` handling for the identical bug, confirmed via
    // ASan).
    std::string Suffix = (Twine(".body") + Twine(R)).str();
    BasicBlock *ExitBB =
        buildWaveLoop(*Wrapper, BodyPred, *BodyRegions[R], WEnv, WaveSize,
                      GroupSizeTotal, WavesPerGroup, Suffix, LoopScalars);
    if (R + 1 != E) {
      IRBuilder<> ExitBuilder(ExitBB);
      ExitBuilder.CreateFence(AtomicOrdering::AcquireRelease,
                              syncScopeFor(Boundaries[R].MemoryScope));
    }
    BodyPred = ExitBB;
  }
  IRBuilder<>(BodyPred).CreateBr(LoopLatchBB);

  // Clone the latch's pure recurrence the same way as the header's
  // condition above, then close the wrapper's own backedge. An outlined
  // latch (roadmap H159(a)) has already run as this loop's last per-wave
  // region instead, and contributes nothing to clone here.
  IRBuilder<> LoopLatch(LoopLatchBB);
  // Roadmap H163: a pure scalar recurrence stranded inside a per-wave
  // region is cloned here instead, in dependency order.
  for (auto [Idx, I] : llvm::enumerate(Shape.ClonedRecurrences)) {
    Instruction *Clone = I->clone();
    for (auto [OpNo, Op] : llvm::enumerate(ClonedRecurrenceOperands[Idx])) {
      auto It = HeaderMap.find(Op);
      Clone->setOperand(
          OpNo, It != HeaderMap.end() ? static_cast<Value *>(It->second) : Op);
    }
    LoopLatch.Insert(Clone);
    HeaderMap[I] = Clone;
  }
  if (!Shape.LatchIsWaveRegion)
    for (Instruction &I : *Shape.Latch) {
      if (I.isTerminator())
        continue;
      Instruction *Clone = I.clone();
      RemapInstruction(Clone, HeaderMap, RF_IgnoreMissingLocals);
      LoopLatch.Insert(Clone);
      HeaderMap[&I] = Clone;
    }
  LoopLatch.CreateBr(LoopHeaderBB);
  for (auto [NextValIn, NewPhi] : llvm::zip(NextValues, WrapperPhis)) {
    // `NextValIn` is either a `Constant` (used as-is) or an instruction
    // cloned into the wrapper above -- from the latch, or (when the latch
    // is outlined) from the header, `matchLoopShape` having verified as
    // much. A `PHINode` is also an `Instruction`, so this covers the rare
    // "another header phi feeds this one directly" case too.
    Value *NextVal = NextValIn;
    if (auto *NextInst = dyn_cast<Instruction>(NextVal))
      NextVal = HeaderMap[NextInst];
    assert(NextVal && "recurrence value not available in the wrapper");
    NewPhi->addIncoming(NextVal, LoopLatchBB);
  }

  BasicBlock *SuffixPred = LoopExitBB;
  for (unsigned R = 0, E = SuffixRegions.size(); R != E; ++R) {
    std::string Suffix = (Twine(".suffix") + Twine(R)).str();
    BasicBlock *ExitBB =
        buildWaveLoop(*Wrapper, SuffixPred, *SuffixRegions[R], WEnv, WaveSize,
                      GroupSizeTotal, WavesPerGroup, Suffix, LoopScalars);
    if (R + 1 != E) {
      IRBuilder<> ExitBuilder(ExitBB);
      ExitBuilder.CreateFence(AtomicOrdering::AcquireRelease,
                              syncScopeFor(SuffixBoundaries[R].MemoryScope));
    }
    SuffixPred = ExitBB;
  }
  IRBuilder<>(SuffixPred).CreateRetVoid();

  for (Function *Region : BodyRegions)
    Region->setLinkage(GlobalValue::InternalLinkage);
  for (Function *Region : PrefixRegions)
    Region->setLinkage(GlobalValue::InternalLinkage);
  for (Function *Region : SuffixRegions)
    Region->setLinkage(GlobalValue::InternalLinkage);

  if (GSLayout.TotalSize != 0)
    for (auto &[GVConst, Offset] : GSLayout.Offsets) {
      auto *GV = const_cast<GlobalVariable *>(GVConst);
      if (GV->use_empty())
        GV->eraseFromParent();
    }

  WaveBody->eraseFromParent();
  return Wrapper;
}

/// Splits one arm (\p ArmOrder, possibly empty) of a `BranchShape` at each
/// `..._with_group_sync` barrier within it -- exactly like
/// `splitLoopBodyAtBarriers` does for a loop body, and reusing
/// `spillValuesLiveAcrossBarriers` for any value live across one of those
/// barriers *within this arm* -- outlining every resulting chunk into its
/// own new function suffixed \p NameSuffix + `N`. \p WaveBody is
/// reassigned if spilling recreated it (see `spillValuesLiveAcrossBarriers`);
/// returns an empty vector, having changed neither \p WaveBody nor
/// \p Boundaries, if \p ArmOrder is empty (no arm to run at all -- a plain
/// `if` with no `else`). Returns `std::nullopt` (having emitted a
/// diagnostic) if spilling failed, or if a value needed spilling at all:
/// `buildWrapperForBranch` allocates no spill buffer for a branch shape
/// today (each arm would need its own, which `buildWaveLoop`'s
/// argument-name dispatch cannot yet tell apart), so this is a deliberate
/// narrowing rather than a silent null-buffer miscompile.
std::optional<SmallVector<Function *, 4>>
splitArmAtBarriers(Function *&WaveBody, ArrayRef<BasicBlock *> ArmOrder,
                   BasicBlock *MergeBlock, const Twine &NameSuffix,
                   SmallVectorImpl<RegionBoundary> &Boundaries) {
  if (ArmOrder.empty())
    return SmallVector<Function *, 4>();

  SmallVector<CallInst *, 4> Barriers;
  DenseMap<Instruction *, unsigned> IndexOf;
  unsigned Idx = 0;
  for (BasicBlock *BB : ArmOrder)
    for (Instruction &I : *BB) {
      IndexOf[&I] = Idx++;
      if (auto *CI = dyn_cast<CallInst>(&I))
        if (std::optional<MatchedBarrier> Matched = matchBarrierCall(*CI);
            Matched && Matched->GroupSync)
          Barriers.push_back(CI);
    }

  StructType *SpillTy = nullptr;
  if (!spillValuesLiveAcrossBarriers(WaveBody, ArmOrder, Barriers, IndexOf,
                                     SpillTy))
    return std::nullopt;
  if (SpillTy) {
    // `buildWrapperForBranch` never allocates a spill buffer for a branch
    // shape (each arm would need its own -- `buildWaveLoop`'s simple
    // argument-name dispatch has no way to tell one arm's `barrier_spill`
    // parameter from the other's, since both would need the same name to
    // match `spillValuesLiveAcrossBarriers`'s own convention), so a value
    // live across a barrier *within* a branch arm is diagnosed rather than
    // silently passed a null spill buffer.
    WaveBody->getContext().emitError(
        "feme-cpu-wrap-entry: function '" + WaveBody->getName() +
        "' has a value live across a group-sync barrier inside a branch "
        "arm; only a barrier inside a straight-line wave body or a "
        "uniform loop supports spilling for now (roadmap step R24 "
        "deviation)");
    return std::nullopt;
  }

  return outlineChainAtBarriers(*WaveBody, ArmOrder, MergeBlock, NameSuffix,
                                Boundaries);
}

/// Builds the exported `feme_cpu_entry_<name>` wrapper for a wave body
/// matching `BranchShape` -- "Barrier inside a surviving branch" in the
/// file comment above. \p WaveBody's header condition (verified pure and
/// referencing only uniform parameters by `matchBranchShape`) is cloned
/// directly into the wrapper as an ordinary scalar `br`, run once for the
/// whole group rather than once per wave; each arm's barrier-split
/// regions (`splitArmAtBarriers`) run through the usual per-wave
/// `buildWaveLoop`, with the wrapper's own real control flow choosing
/// which arm's wave loops run at all. Returns nullptr (having emitted a
/// diagnostic) if either arm's cross-barrier liveness is not one this
/// milestone's spilling supports.
Function *buildWrapperForBranch(Function &WaveBodyIn, BranchShape Shape,
                                unsigned WaveSize, uint32_t GroupSizeTotal,
                                uint32_t WavesPerGroup,
                                Function *ExecutionContinue) {
  bool IsMesh = feme::getShaderStage(WaveBodyIn) == feme::ShaderStage::Mesh;
  bool IsTask =
      feme::getShaderStage(WaveBodyIn) == feme::ShaderStage::Amplification;
  Function *WaveBody = &WaveBodyIn;
  Module &M = *WaveBody->getParent();
  LLVMContext &Ctx = M.getContext();

  Function *PrefixFn = Shape.PrefixOrder.empty()
                           ? nullptr
                           : outlineChain(*WaveBody, Shape.PrefixOrder,
                                          ".prefix", /*EndsInRet=*/false);

  SmallVector<RegionBoundary, 4> TrueBoundaries, FalseBoundaries;
  std::optional<SmallVector<Function *, 4>> TrueRegions =
      splitArmAtBarriers(WaveBody, Shape.TrueOrder, Shape.MergeBlock,
                         ".true.body", TrueBoundaries);
  if (!TrueRegions)
    return nullptr;
  std::optional<SmallVector<Function *, 4>> FalseRegions =
      splitArmAtBarriers(WaveBody, Shape.FalseOrder, Shape.MergeBlock,
                         ".false.body", FalseBoundaries);
  if (!FalseRegions)
    return nullptr;

  Function *SuffixFn = outlineChain(*WaveBody, Shape.SuffixOrder, ".suffix",
                                    /*EndsInRet=*/true);

  // `WaveBody` now contains only the (dead) header; clone its instructions
  // directly into the wrapper below, then discard it.
  GroupSharedLayout GSLayout = computeGroupSharedLayout(M);
  StructType *ArgsTy = IsMesh   ? getMeshArgsType(Ctx)
                       : IsTask ? getTaskArgsType(Ctx)
                                : getDispatchArgsType(Ctx);
  Type *PtrTy = PointerType::get(Ctx, 0);
  std::string WrapperName = getEntrySymbolName(WaveBody->getName());
  FunctionType *WrapperTy =
      FunctionType::get(Type::getVoidTy(Ctx), {PtrTy}, false);
  Function *Wrapper =
      Function::Create(WrapperTy, GlobalValue::ExternalLinkage, WrapperName, M);
  Argument *Args = Wrapper->getArg(0);
  Args->setName("args");

  BasicBlock *EntryBB = BasicBlock::Create(Ctx, "entry", Wrapper);
  IRBuilder<> Entry(EntryBB);
  WrapperEnv WEnv = buildWrapperEnv(Entry, ArgsTy, Args, GSLayout,
                                    /*SpillTy=*/nullptr, WavesPerGroup, IsMesh,
                                    IsTask, ExecutionContinue);

  BasicBlock *Pred = EntryBB;
  if (PrefixFn)
    Pred = buildWaveLoop(*Wrapper, Pred, *PrefixFn, WEnv, WaveSize,
                         GroupSizeTotal, WavesPerGroup, "");

  // Clone the header's own condition computation directly into the
  // wrapper: `matchBranchShape` verified it references only constants and
  // this wave body's own uniform parameters, mapped below to `WEnv` the
  // same way every region function's call site is (see `buildWaveLoop`),
  // so it is safe to run once, scalar, for the whole group.
  ValueToValueMapTy HeaderMap;
  for (Argument &Arg : WaveBody->args()) {
    StringRef Name = Arg.getName();
    Value *EnvVal = nullptr;
    if (Name == "resource_heap")
      EnvVal = WEnv.ResourceHeap;
    else if (Name == "resource_heap_count")
      EnvVal = WEnv.ResourceHeapCount;
    else if (Name == "sampler_heap")
      EnvVal = WEnv.SamplerHeap;
    else if (Name == "sampler_heap_count")
      EnvVal = WEnv.SamplerHeapCount;
    else if (Name == "root_constants")
      EnvVal = WEnv.RootConstants;
    else if (Name == "root_constant_size")
      EnvVal = WEnv.RootConstantSize;
    else if (Name == "image_heap")
      EnvVal = WEnv.ImageHeap;
    else if (Name == "image_heap_count")
      EnvVal = WEnv.ImageHeapCount;
    else if (Name == "ray_context")
      EnvVal = WEnv.RayContext;
    else if (Name == "wave_group_id_x")
      EnvVal = WEnv.GroupIDX;
    else if (Name == "wave_group_id_y")
      EnvVal = WEnv.GroupIDY;
    else if (Name == "wave_group_id_z")
      EnvVal = WEnv.GroupIDZ;
    else if (Name == "wave_group_count_x")
      EnvVal = WEnv.GroupCountX;
    else if (Name == "wave_group_count_y")
      EnvVal = WEnv.GroupCountY;
    else if (Name == "wave_group_count_z")
      EnvVal = WEnv.GroupCountZ;
    if (EnvVal)
      HeaderMap[&Arg] = EnvVal;
  }

  BasicBlock *CondBB = BasicBlock::Create(Ctx, "branch.cond", Wrapper);
  IRBuilder<>(Pred).CreateBr(CondBB);
  IRBuilder<> CondBuilder(CondBB);
  Instruction *ClonedCond = nullptr;
  for (Instruction &I : *Shape.Header) {
    if (I.isTerminator())
      continue;
    Instruction *Clone = I.clone();
    RemapInstruction(Clone, HeaderMap, RF_IgnoreMissingLocals);
    CondBuilder.Insert(Clone);
    HeaderMap[&I] = Clone;
    ClonedCond = Clone;
  }
  auto *HeaderBr = cast<CondBrInst>(Shape.Header->getTerminator());
  Value *RawCond = HeaderBr->getCondition();
  Value *Cond = ClonedCond ? ClonedCond
                           : (isa<Constant>(RawCond)
                                  ? RawCond
                                  : static_cast<Value *>(HeaderMap[RawCond]));

  BasicBlock *TrueEntryBB = BasicBlock::Create(Ctx, "branch.true", Wrapper);
  BasicBlock *FalseEntryBB = BasicBlock::Create(Ctx, "branch.false", Wrapper);
  BasicBlock *MergeBB = BasicBlock::Create(Ctx, "branch.merge", Wrapper);
  CondBuilder.CreateCondBr(Cond, TrueEntryBB, FalseEntryBB);

  BasicBlock *TrueExit = TrueEntryBB;
  for (unsigned R = 0, E = TrueRegions->size(); R != E; ++R) {
    // See BodyRegions' loop above for why this must be a `std::string`
    // rendered eagerly via `.str()`, not a stored `Twine`.
    std::string Suffix = (Twine(".true.body") + Twine(R)).str();
    BasicBlock *ExitBB =
        buildWaveLoop(*Wrapper, TrueExit, *(*TrueRegions)[R], WEnv, WaveSize,
                      GroupSizeTotal, WavesPerGroup, Suffix);
    if (R + 1 != E) {
      IRBuilder<> ExitBuilder(ExitBB);
      ExitBuilder.CreateFence(AtomicOrdering::AcquireRelease,
                              syncScopeFor(TrueBoundaries[R].MemoryScope));
    }
    TrueExit = ExitBB;
  }
  IRBuilder<>(TrueExit).CreateBr(MergeBB);

  BasicBlock *FalseExit = FalseEntryBB;
  for (unsigned R = 0, E = FalseRegions->size(); R != E; ++R) {
    // See BodyRegions' loop above for why this must be a `std::string`
    // rendered eagerly via `.str()`, not a stored `Twine`.
    std::string Suffix = (Twine(".false.body") + Twine(R)).str();
    BasicBlock *ExitBB =
        buildWaveLoop(*Wrapper, FalseExit, *(*FalseRegions)[R], WEnv, WaveSize,
                      GroupSizeTotal, WavesPerGroup, Suffix);
    if (R + 1 != E) {
      IRBuilder<> ExitBuilder(ExitBB);
      ExitBuilder.CreateFence(AtomicOrdering::AcquireRelease,
                              syncScopeFor(FalseBoundaries[R].MemoryScope));
    }
    FalseExit = ExitBB;
  }
  IRBuilder<>(FalseExit).CreateBr(MergeBB);

  BasicBlock *FinalBB =
      buildWaveLoop(*Wrapper, MergeBB, *SuffixFn, WEnv, WaveSize,
                    GroupSizeTotal, WavesPerGroup, "");
  IRBuilder<>(FinalBB).CreateRetVoid();

  for (Function *Region : *TrueRegions)
    Region->setLinkage(GlobalValue::InternalLinkage);
  for (Function *Region : *FalseRegions)
    Region->setLinkage(GlobalValue::InternalLinkage);
  if (PrefixFn)
    PrefixFn->setLinkage(GlobalValue::InternalLinkage);
  SuffixFn->setLinkage(GlobalValue::InternalLinkage);

  if (GSLayout.TotalSize != 0)
    for (auto &[GVConst, Offset] : GSLayout.Offsets) {
      auto *GV = const_cast<GlobalVariable *>(GVConst);
      if (GV->use_empty())
        GV->eraseFromParent();
    }

  WaveBody->eraseFromParent();
  return Wrapper;
}

/// Builds the exported `feme_cpu_entry_<name>` wrapper around \p WaveBodyIn
/// (see the file comment above), or nullptr if \p WaveBodyIn was not widened
/// by `feme::cpu::SIMDizePass` (has no `WaveBodyEnv`) -- nothing for this
/// pass to wrap in that case -- or if barrier splitting failed (a
/// diagnostic has already been emitted).
Function *buildWrapper(Function &WaveBodyIn, Function *ExecutionContinue) {
  bool IsMesh = feme::getShaderStage(WaveBodyIn) == feme::ShaderStage::Mesh;
  bool IsTask =
      feme::getShaderStage(WaveBodyIn) == feme::ShaderStage::Amplification;
  std::optional<WaveBodyEnv> Env = getWaveBodyEnv(WaveBodyIn);
  if (!Env)
    return nullptr;

  if (!checkWaveBodyParameters(WaveBodyIn))
    return nullptr;

  Function *WaveBody = &WaveBodyIn;
  Module &M = *WaveBody->getParent();
  LLVMContext &Ctx = M.getContext();
  unsigned WaveSize =
      cast<FixedVectorType>(Env->EntryMask->getType())->getNumElements();
  std::array<uint32_t, 3> NumThreads = getThreadGroupSize(*WaveBody);
  uint32_t GroupSizeTotal = NumThreads[0] * NumThreads[1] * NumThreads[2];
  uint32_t WavesPerGroup =
      GroupSizeTotal == 0 ? 0 : (GroupSizeTotal + WaveSize - 1) / WaveSize;

  replaceInPlaceBarriers(*WaveBody);

  SmallVector<RegionBoundary, 4> Boundaries;
  SmallVector<Function *, 4> Regions;
  StructType *SpillTy = nullptr;
  BarrierContinuationInfo Continuation;
  bool HasGroupSyncBarrier =
      any_of(instructions(*WaveBody), [](Instruction &I) {
        auto *CI = dyn_cast<CallInst>(&I);
        if (!CI)
          return false;
        std::optional<MatchedBarrier> Matched = matchBarrierCall(*CI);
        return Matched && Matched->GroupSync;
      });
  if (HasGroupSyncBarrier) {
    if (std::optional<LoopShape> Shape = matchLoopShape(*WaveBody)) {
      return buildWrapperForLoop(*WaveBody, *Shape, WaveSize, GroupSizeTotal,
                                 WavesPerGroup, ExecutionContinue);
    }
    if (std::optional<BranchShape> Shape = matchBranchShape(*WaveBody)) {
      return buildWrapperForBranch(*WaveBody, *Shape, WaveSize, GroupSizeTotal,
                                   WavesPerGroup, ExecutionContinue);
    }
    std::optional<SmallVector<Function *, 4>> Split = splitAtGroupSyncBarriers(
        WaveBody, Boundaries, SpillTy,
        /*SingleWave=*/WavesPerGroup == 1, Continuation);
    if (!Split)
      return nullptr;
    Regions = std::move(*Split);
  } else {
    Regions.push_back(WaveBody);
  }

  GroupSharedLayout GSLayout = computeGroupSharedLayout(M);

  StructType *ArgsTy = IsMesh   ? getMeshArgsType(Ctx)
                       : IsTask ? getTaskArgsType(Ctx)
                                : getDispatchArgsType(Ctx);
  Type *PtrTy = PointerType::get(Ctx, 0);

  std::string WrapperName = getEntrySymbolName(WaveBody->getName());
  FunctionType *WrapperTy =
      FunctionType::get(Type::getVoidTy(Ctx), {PtrTy}, false);
  Function *Wrapper =
      Function::Create(WrapperTy, GlobalValue::ExternalLinkage, WrapperName, M);
  Argument *Args = Wrapper->getArg(0);
  Args->setName("args");

  BasicBlock *EntryBB = BasicBlock::Create(Ctx, "entry", Wrapper);
  IRBuilder<> Entry(EntryBB);
  WrapperEnv WEnv = buildWrapperEnv(
      Entry, ArgsTy, Args, GSLayout, SpillTy, WavesPerGroup, IsMesh, IsTask,
      ExecutionContinue,
      Continuation.Enabled ? Continuation.Alignment : Align(1),
      /*ShareRayQueryStorage=*/Regions.size() == 1 && !Continuation.Enabled);

  BasicBlock *Pred = EntryBB;
  BasicBlock *Phase = nullptr;
  if (Continuation.Enabled) {
    Entry.CreateMemSet(
        WEnv.BarrierSpill, Entry.getInt8(0),
        M.getDataLayout().getTypeAllocSize(SpillTy).getFixedValue() *
            WavesPerGroup,
        Continuation.Alignment);
    WEnv.BarrierPending =
        Entry.CreateAlloca(Entry.getInt1Ty(), nullptr, "barrier.pending");
    Phase = BasicBlock::Create(Ctx, "barrier.phase", Wrapper);
    Entry.CreateBr(Phase);
    IRBuilder<>(Phase).CreateStore(Entry.getFalse(), WEnv.BarrierPending);
    Pred = Phase;
  }
  for (unsigned R = 0, E = Regions.size(); R != E; ++R) {
    // See BodyRegions' loop above for why this must be a `std::string`
    // rendered eagerly via `.str()`, not a stored `Twine`.
    std::string Suffix = (E == 1 ? Twine() : Twine(".") + Twine(R)).str();
    BasicBlock *ExitBB =
        buildWaveLoop(*Wrapper, Pred, *Regions[R], WEnv, WaveSize,
                      GroupSizeTotal, WavesPerGroup, Suffix);
    if (R + 1 != E) {
      IRBuilder<> ExitBuilder(ExitBB);
      ExitBuilder.CreateFence(AtomicOrdering::AcquireRelease,
                              syncScopeFor(Boundaries[R].MemoryScope));
    }
    Pred = ExitBB;
  }
  if (Phase) {
    BasicBlock *Done = BasicBlock::Create(Ctx, "barrier.complete", Wrapper);
    IRBuilder<> EndPhase(Pred);
    EndPhase.CreateFence(AtomicOrdering::AcquireRelease,
                         syncScopeFor(Continuation.MemoryScope));
    EndPhase.CreateCondBr(
        EndPhase.CreateLoad(EndPhase.getInt1Ty(), WEnv.BarrierPending), Phase,
        Done);
    Pred = Done;
  }
  IRBuilder<>(Pred).CreateRetVoid();

  // The wave body/region functions are implementation details behind the
  // exported wrapper (see "Kernel ABI"): give them internal linkage so
  // later optimization can inline/specialize them freely.
  for (Function *Region : Regions)
    Region->setLinkage(GlobalValue::InternalLinkage);

  // The groupshared globals `feme::cpu::SIMDizePass` already rewired every
  // access away from (see GroupShared.h) are now dead; drop them.
  if (GSLayout.TotalSize != 0) {
    for (auto &[GVConst, Offset] : GSLayout.Offsets) {
      auto *GV = const_cast<GlobalVariable *>(GVConst);
      if (GV->use_empty())
        GV->eraseFromParent();
    }
  }

  return Wrapper;
}

} // namespace

PreservedAnalyses EntryWrapperPass::run(Module &M, ModuleAnalysisManager &) {
  bool Changed = false;
  SmallVector<Function *, 4> Candidates;
  for (Function &F : M)
    if (!F.isDeclaration() && feme::isShaderEntryPoint(F))
      Candidates.push_back(&F);

  Function *Continue = hasCooperativeExecution(M) && !Candidates.empty()
                           ? executionContinueFunction(M)
                           : nullptr;
  Changed |= Continue != nullptr;
  for (Function *F : Candidates) {
    if (hasCooperativeExecution(M) &&
        feme::getShaderStage(*F) == feme::ShaderStage::Compute)
      F = appendExecutionGuard(*F);
    if (buildWrapper(*F, Continue))
      Changed = true;
  }

  if (Changed && hasCooperativeExecution(M)) {
    // Keep cancellation CFG out of barrier-shape recognition and outlining.
    for (Function &F : M)
      if (!F.isDeclaration())
        if (auto Env = getWaveBodyEnv(F); Env && Env->ExecutionGuard) {
          F.removeFnAttr(Attribute::NoReturn);
          guardWaveLoops(F, Env->ExecutionGuard, Continue);
        }
  }

  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}
