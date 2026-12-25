//===- RayLowering.cpp - Lower canonical ray-tracing calls ----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Transforms/CPU/RayLowering.h"

#include "BarrierCalls.h"
#include "StageArgsLayout.h"
#include "feme/Core/ShaderStage.h"
#include "feme/Target/CPU/RuntimeABI.h"
#include "feme/Transforms/CPU/EntryWrapper.h"
#include "feme/Transforms/CPU/RayCalls.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Transforms/Utils/Local.h"

using namespace llvm;

namespace feme::cpu {
namespace {

void diagnose(const Function &F, const Twine &Msg) {
  F.getContext().emitError("feme-cpu-ray-lowering: '" + F.getName() +
                           "': " + Msg);
}

unsigned getRayQueryOperandCount(RayQueryOp Op) {
  switch (Op) {
  case RayQueryOp::Allocate:
  case RayQueryOp::Proceed:
  case RayQueryOp::Abort:
  case RayQueryOp::CommitTriangle:
    return 1;
  case RayQueryOp::CommitProcedural:
    return 2;
  case RayQueryOp::GetU32:
  case RayQueryOp::GetF32:
    return 3;
  case RayQueryOp::Initialize:
    return 12;
  }
  llvm_unreachable("unknown RayQueryOp");
}

unsigned getRayPipelineOperandCount(RayPipelineOp Op) {
  switch (Op) {
  case RayPipelineOp::TraceRay:
    return 16;
  case RayPipelineOp::ReportHit:
    return 4;
  case RayPipelineOp::IgnoreHit:
  case RayPipelineOp::AcceptHitAndEndSearch:
    return 0;
  case RayPipelineOp::CallShader:
    return 3;
  case RayPipelineOp::SystemValueU32:
  case RayPipelineOp::SystemValueF32:
    return 2;
  case RayPipelineOp::Incoming:
  case RayPipelineOp::HitObjectFromQuery:
    return 1;
  case RayPipelineOp::HitObjectLoadLocalRootTableConstant:
    return 2;
  case RayPipelineOp::HitObjectInvoke:
  case RayPipelineOp::MaybeReorderThread:
    return 3;
  case RayPipelineOp::HitObjectFromQueryWithAttributes:
    return 4;
  case RayPipelineOp::HitObjectTraceRay:
    return 16;
  }
  llvm_unreachable("unknown RayPipelineOp");
}

/// Replaces \p F with an identical function taking one more trailing `ptr`
/// parameter named \p Name, moving the body across (see
/// `addResourceEnvParams` in ResourceLowering.cpp).
Function *appendPtrParam(Function &F, StringRef Name) {
  SmallVector<Type *, 12> Params(F.getFunctionType()->params());
  Params.push_back(PointerType::get(F.getContext(), 0));
  FunctionType *NewTy = FunctionType::get(F.getReturnType(), Params,
                                          F.getFunctionType()->isVarArg());
  Function *NewF = Function::Create(NewTy, F.getLinkage(), F.getAddressSpace(),
                                    "", F.getParent());
  NewF->copyAttributesFrom(&F);
  NewF->copyMetadata(&F, /*Offset=*/0);
  NewF->setComdat(F.getComdat());
  NewF->splice(NewF->begin(), &F);
  for (auto [OldArg, NewArg] : llvm::zip(F.args(), NewF->args())) {
    NewArg.takeName(&OldArg);
    OldArg.replaceAllUsesWith(&NewArg);
  }
  NewF->getArg(NewF->arg_size() - 1)->setName(Name);
  NewF->takeName(&F);
  F.replaceAllUsesWith(NewF);
  F.eraseFromParent();
  return NewF;
}

/// Ends the current invocation right after \p CI: splits its block there
/// and returns \p Done (or `ret void` when null) in place of the
/// fallthrough. Returns the new continuation block.
BasicBlock *splitForReturn(CallInst &CI, Value *ReturnIf) {
  BasicBlock *BB = CI.getParent();
  // The shader may have been noreturn because every path ended in, e.g.,
  // IgnoreHit; it now returns.
  BB->getParent()->removeFnAttr(Attribute::NoReturn);
  BasicBlock *Tail = BB->splitBasicBlock(CI.getNextNode(), "ray.cont");
  Instruction *Br = BB->getTerminator();
  IRBuilder<> B(Br);
  if (!ReturnIf) {
    B.CreateRetVoid();
  } else {
    BasicBlock *Ret =
        BasicBlock::Create(CI.getContext(), "ray.return", BB->getParent());
    IRBuilder<>(Ret).CreateRetVoid();
    B.CreateCondBr(ReturnIf, Ret, Tail);
  }
  Br->eraseFromParent();
  return Tail;
}

Value *loadContextFn(IRBuilder<> &B, Value *Ctx, RayContextFn Fn) {
  Value *Slot = B.CreateConstInBoundsGEP1_32(B.getInt8Ty(), Ctx,
                                             static_cast<uint32_t>(Fn));
  return B.CreateLoad(B.getPtrTy(), Slot, "ray.fn");
}

struct RayFunctionLowering {
  Function *F;
  unsigned WaveSize;
  ShaderStage Stage;
  bool IsRayStage;
  Value *Ctx = nullptr;
  Value *Args = nullptr;
  Value *State = nullptr;
  /// The `FemeHitObject` hit-object calls pass to and from the host.
  AllocaInst *HitObject = nullptr;

  bool lowerQuery(CallInst &CI, RayQueryOp Op);
  bool lowerPipeline(CallInst &CI, RayPipelineOp Op);
  Value *getHitObjectSlot();
};

Value *RayFunctionLowering::getHitObjectSlot() {
  if (!HitObject) {
    IRBuilder<> EB(&*F->getEntryBlock().getFirstInsertionPt());
    HitObject =
        EB.CreateAlloca(ArrayType::get(EB.getInt32Ty(), FemeHitObjectWords),
                        nullptr, "ray.hitobject");
    HitObject->setAlignment(Align(alignof(FemeHitObject)));
  }
  return HitObject;
}

bool isHitObjectValue(const Value *V) {
  const auto *Ty = dyn_cast<ArrayType>(V->getType());
  return Ty && Ty->getNumElements() == FemeHitObjectWords &&
         Ty->getElementType()->isIntegerTy(32);
}

bool RayFunctionLowering::lowerQuery(CallInst &CI, RayQueryOp Op) {
  IRBuilder<> B(&CI);
  Value *Q = CI.getArgOperand(0);
  SmallVector<Value *, 12> OpArgs(drop_begin(CI.args()));
  if (Op == RayQueryOp::Initialize)
    OpArgs[1] =
        B.CreateOr(OpArgs[1], B.CreateLShr(Q, RayQueryFlagsShift), "ray.flags");
  Value *Result;
  if (WaveSize == 1) {
    Value *Slot = emitRayQueryStatePtr(B, State, Q, 1, 0);
    Result = emitRayQueryHostCall(B, Op, Ctx, Slot, B.getTrue(), OpArgs);
  } else {
    SmallVector<Type *, 16> Params = {B.getPtrTy(), B.getPtrTy(),
                                      B.getInt32Ty()};
    for (Value *V : OpArgs)
      Params.push_back(V->getType());
    Params.push_back(B.getInt1Ty());
    FunctionCallee Callee = F->getParent()->getOrInsertFunction(
        getLoweredRayQueryCallName(Op),
        FunctionType::get(CI.getType(), Params, false));
    SmallVector<Value *, 16> CallArgs = {Ctx, State, Q};
    CallArgs.append(OpArgs.begin(), OpArgs.end());
    CallArgs.push_back(B.getTrue());
    Result = B.CreateCall(Callee, CallArgs);
  }
  if (Result)
    CI.replaceAllUsesWith(Result);
  CI.eraseFromParent();
  return true;
}

bool RayFunctionLowering::lowerPipeline(CallInst &CI, RayPipelineOp Op) {
  LLVMContext &C = CI.getContext();
  StructType *ArgsTy = getRayStageArgsType(C);
  IRBuilder<> B(&CI);
  Type *I32Ty = B.getInt32Ty();
  Type *PtrTy = B.getPtrTy();
  Type *FloatTy = B.getFloatTy();
  StringRef Name = getRayPipelineCallName(Op);

  auto requireStage = [&](std::initializer_list<ShaderStage> Stages) {
    if (is_contained(Stages, Stage))
      return true;
    diagnose(*F, "'" + Name + "' is not valid in stage '" +
                     getShaderStageName(Stage) + "'");
    return false;
  };

  switch (Op) {
  case RayPipelineOp::SystemValueU32:
  case RayPipelineOp::SystemValueF32: {
    auto *FieldC = dyn_cast<ConstantInt>(CI.getArgOperand(0));
    auto Field = static_cast<RaySystemValue>(FieldC ? FieldC->getZExtValue()
                                                    : UINT32_MAX);
    uint32_t Count = FieldC ? getRaySystemValueCount(Field) : 0;
    bool WantFloat = Op == RayPipelineOp::SystemValueF32;
    if (!Count || isRaySystemValueFloat(Field) != WantFloat) {
      diagnose(*F, "'" + Name + "' needs a constant " +
                       (WantFloat ? "float" : "integer") +
                       " system-value field");
      return false;
    }
    Value *Index = CI.getArgOperand(1);
    if (auto *IndexC = dyn_cast<ConstantInt>(Index);
        IndexC && IndexC->getZExtValue() >= Count) {
      diagnose(*F, "'" + Name + "' element index is out of range");
      return false;
    }
    Value *Base = B.CreateStructGEP(ArgsTy, Args, RayStageArgsSystemValues);
    Value *Offset = B.CreateAdd(B.getInt32(getRaySystemValueOffset(Field)),
                                B.CreateMul(Index, B.getInt32(4)));
    Value *Ptr = B.CreateInBoundsGEP(B.getInt8Ty(), Base, Offset);
    CI.replaceAllUsesWith(
        B.CreateLoad(WantFloat ? FloatTy : I32Ty, Ptr, "ray.sysval"));
    break;
  }
  case RayPipelineOp::Incoming: {
    auto *KindC = dyn_cast<ConstantInt>(CI.getArgOperand(0));
    unsigned FieldIdx;
    switch (KindC ? KindC->getZExtValue() : UINT64_MAX) {
    case static_cast<uint64_t>(RayIncoming::Payload):
      FieldIdx = RayStageArgsPayload;
      break;
    case static_cast<uint64_t>(RayIncoming::Attributes):
      FieldIdx = RayStageArgsAttributes;
      break;
    case static_cast<uint64_t>(RayIncoming::ShaderRecord):
      FieldIdx = RayStageArgsShaderRecord;
      break;
    default:
      diagnose(*F, "'" + Name + "' needs a constant RayIncoming kind");
      return false;
    }
    CI.replaceAllUsesWith(B.CreateLoad(
        PtrTy, B.CreateStructGEP(ArgsTy, Args, FieldIdx), "ray.incoming"));
    break;
  }
  case RayPipelineOp::TraceRay: {
    if (!requireStage({ShaderStage::RayGeneration, ShaderStage::ClosestHit,
                       ShaderStage::Miss}))
      return false;
    SmallVector<Type *, 18> Params = {PtrTy, PtrTy, B.getInt64Ty()};
    Params.append(5, I32Ty);
    Params.append(8, FloatTy);
    Params.append({PtrTy, I32Ty});
    SmallVector<Value *, 18> CallArgs = {Ctx, Args};
    append_range(CallArgs, CI.args());
    B.CreateCall(FunctionType::get(B.getVoidTy(), Params, false),
                 loadContextFn(B, Ctx, RayContextFn::TraceRay), CallArgs);
    break;
  }
  case RayPipelineOp::HitObjectTraceRay:
  case RayPipelineOp::HitObjectFromQuery:
  case RayPipelineOp::HitObjectFromQueryWithAttributes:
  case RayPipelineOp::HitObjectInvoke:
  case RayPipelineOp::HitObjectLoadLocalRootTableConstant:
  case RayPipelineOp::MaybeReorderThread: {
    // MaybeReorderThread is ray generation only; everything else on hit
    // objects is also valid in closest-hit and miss.
    if (Op == RayPipelineOp::MaybeReorderThread
            ? !requireStage({ShaderStage::RayGeneration})
            : !requireStage({ShaderStage::RayGeneration,
                             ShaderStage::ClosestHit, ShaderStage::Miss}))
      return false;
    bool Produces = Op == RayPipelineOp::HitObjectTraceRay ||
                    Op == RayPipelineOp::HitObjectFromQuery ||
                    Op == RayPipelineOp::HitObjectFromQueryWithAttributes;
    if (Produces ? !isHitObjectValue(&CI)
                 : !isHitObjectValue(CI.getArgOperand(0))) {
      diagnose(*F, "malformed '" + Name + "' call");
      return false;
    }
    Value *Slot = getHitObjectSlot();
    if (!Produces)
      B.CreateStore(CI.getArgOperand(0), Slot);
    SmallVector<Type *, 20> Params;
    SmallVector<Value *, 20> CallArgs;
    Type *RetTy = B.getVoidTy();
    RayContextFn Fn;
    switch (Op) {
    case RayPipelineOp::HitObjectTraceRay:
      Fn = RayContextFn::HitObjectTraceRay;
      Params = {PtrTy, PtrTy, PtrTy, B.getInt64Ty()};
      Params.append(5, I32Ty);
      Params.append(8, FloatTy);
      Params.append({PtrTy, I32Ty});
      CallArgs = {Ctx, Args, Slot};
      append_range(CallArgs, CI.args());
      break;
    case RayPipelineOp::HitObjectFromQuery:
    case RayPipelineOp::HitObjectFromQueryWithAttributes: {
      Fn = RayContextFn::HitObjectFromQuery;
      Params = {PtrTy, PtrTy, PtrTy, I32Ty, PtrTy, I32Ty};
      bool WithAttributes =
          Op == RayPipelineOp::HitObjectFromQueryWithAttributes;
      CallArgs = {Ctx,
                  emitRayQueryStatePtr(B, State, CI.getArgOperand(0), 1, 0),
                  Slot,
                  WithAttributes ? CI.getArgOperand(1) : B.getInt32(0),
                  WithAttributes ? CI.getArgOperand(2)
                                 : ConstantPointerNull::get(B.getPtrTy()),
                  WithAttributes ? CI.getArgOperand(3) : B.getInt32(0)};
      break;
    }
    case RayPipelineOp::HitObjectInvoke:
      Fn = RayContextFn::HitObjectInvoke;
      Params = {PtrTy, PtrTy, PtrTy, PtrTy, I32Ty};
      CallArgs = {Ctx, Args, Slot, CI.getArgOperand(1), CI.getArgOperand(2)};
      break;
    case RayPipelineOp::HitObjectLoadLocalRootTableConstant:
      Fn = RayContextFn::HitObjectLoadLocalRootTableConstant;
      Params = {PtrTy, PtrTy, PtrTy, I32Ty};
      CallArgs = {Ctx, Args, Slot, CI.getArgOperand(1)};
      RetTy = I32Ty;
      break;
    default:
      Fn = RayContextFn::MaybeReorderThread;
      Params = {PtrTy, PtrTy, PtrTy, I32Ty, I32Ty};
      CallArgs = {Ctx, Args, Slot, CI.getArgOperand(1), CI.getArgOperand(2)};
      break;
    }
    Value *Result = B.CreateCall(FunctionType::get(RetTy, Params, false),
                                 loadContextFn(B, Ctx, Fn), CallArgs);
    if (Produces)
      Result = B.CreateLoad(CI.getType(), Slot, "ray.hitobject.value");
    if (!CI.getType()->isVoidTy())
      CI.replaceAllUsesWith(Result);
    break;
  }
  case RayPipelineOp::CallShader: {
    if (!requireStage({ShaderStage::RayGeneration, ShaderStage::ClosestHit,
                       ShaderStage::Miss, ShaderStage::Callable}))
      return false;
    SmallVector<Value *, 5> CallArgs = {Ctx, Args};
    append_range(CallArgs, CI.args());
    B.CreateCall(FunctionType::get(B.getVoidTy(),
                                   {PtrTy, PtrTy, I32Ty, PtrTy, I32Ty}, false),
                 loadContextFn(B, Ctx, RayContextFn::CallShader), CallArgs);
    break;
  }
  case RayPipelineOp::ReportHit: {
    if (!requireStage({ShaderStage::Intersection}))
      return false;
    SmallVector<Value *, 6> CallArgs = {Ctx, Args};
    append_range(CallArgs, CI.args());
    Value *Bits = B.CreateCall(
        FunctionType::get(I32Ty, {PtrTy, PtrTy, FloatTy, I32Ty, PtrTy, I32Ty},
                          false),
        loadContextFn(B, Ctx, RayContextFn::ReportHit), CallArgs, "ray.report");
    Value *Accepted = B.CreateICmpNE(
        B.CreateAnd(Bits, B.getInt32(FEME_RAY_REPORT_HIT_ACCEPTED)),
        B.getInt32(0), "ray.accepted");
    Value *Terminate = B.CreateICmpNE(
        B.CreateAnd(Bits, B.getInt32(FEME_RAY_REPORT_HIT_TERMINATE)),
        B.getInt32(0), "ray.terminate");
    CI.replaceAllUsesWith(Accepted);
    splitForReturn(CI, Terminate);
    break;
  }
  case RayPipelineOp::IgnoreHit:
  case RayPipelineOp::AcceptHitAndEndSearch: {
    if (!requireStage({ShaderStage::AnyHit}))
      return false;
    RayHitStatus Status = Op == RayPipelineOp::IgnoreHit
                              ? RayHitStatus::Ignore
                              : RayHitStatus::AcceptAndEndSearch;
    B.CreateStore(B.getInt32(static_cast<uint32_t>(Status)),
                  B.CreateStructGEP(ArgsTy, Args, RayStageArgsStatus));
    splitForReturn(CI, nullptr);
    break;
  }
  }
  CI.eraseFromParent();
  return true;
}

bool lowerFunction(Function &F, unsigned WaveSize) {
  std::optional<ShaderStage> Stage = getShaderStage(F);
  if (!Stage)
    return false;
  bool IsRayStage = isRayTracingStage(*Stage);

  SmallVector<std::pair<CallInst *, RayQueryOp>, 8> Queries;
  SmallVector<std::pair<CallInst *, RayPipelineOp>, 8> PipelineOps;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    if (!CI)
      continue;
    if (std::optional<RayQueryOp> Op = matchRayQueryCall(*CI)) {
      Queries.push_back({CI, *Op});
      continue;
    }
    if (std::optional<RayPipelineOp> Op = matchRayPipelineCall(*CI)) {
      PipelineOps.push_back({CI, *Op});
      continue;
    }
    if (Function *Callee = CI->getCalledFunction();
        Callee && isRayCallName(Callee->getName())) {
      diagnose(F, "unknown ray-tracing operation '" + Callee->getName() + "'");
      return false;
    }
  }
  if (!IsRayStage && Queries.empty() && PipelineOps.empty())
    return false;

  for (auto [CI, Op] : Queries)
    if (CI->arg_size() != getRayQueryOperandCount(Op)) {
      diagnose(F, "malformed '" + getRayQueryCallName(Op) + "' call");
      return false;
    }
  for (auto [CI, Op] : PipelineOps)
    if (CI->arg_size() != getRayPipelineOperandCount(Op)) {
      diagnose(F, "malformed '" + getRayPipelineCallName(Op) + "' call");
      return false;
    }

  if (!IsRayStage) {
    if (!PipelineOps.empty()) {
      diagnose(F, "'" + getRayPipelineCallName(PipelineOps.front().second) +
                      "' is only valid in a ray-tracing stage");
      return false;
    }
    switch (*Stage) {
    case ShaderStage::Compute:
    case ShaderStage::Vertex:
    case ShaderStage::Hull:
    case ShaderStage::Domain:
    case ShaderStage::Geometry:
    case ShaderStage::Fragment:
    case ShaderStage::Mesh:
    case ShaderStage::Amplification:
      break;
    default:
      diagnose(F, "inline ray queries are only supported in compute, graphics, "
                  "mesh, amplification and ray-tracing stages");
      return false;
    }
  }
  unsigned W = IsRayStage ? 1 : WaveSize;

  // Assign each allocation a constant slot handle.
  uint32_t NumSlots = 0;
  bool HasQueryOps = false;
  for (auto [CI, Op] : Queries) {
    if (Op != RayQueryOp::Allocate) {
      HasQueryOps = true;
      continue;
    }
    auto *Flags = dyn_cast<ConstantInt>(CI->getArgOperand(0));
    if (!Flags || Flags->getZExtValue() > RayQuerySlotMask) {
      diagnose(F, "'feme.ray.query.allocate' needs constant ray flags");
      return false;
    }
    if (NumSlots > RayQuerySlotMask) {
      diagnose(F, "too many inline ray queries");
      return false;
    }
    uint32_t Handle =
        static_cast<uint32_t>(Flags->getZExtValue() << RayQueryFlagsShift) |
        NumSlots++;
    CI->replaceAllUsesWith(ConstantInt::get(CI->getType(), Handle));
    CI->eraseFromParent();
  }
  // HitObject::FromRayQuery reads a query's state.
  HasQueryOps |= any_of(PipelineOps, [](auto Entry) {
    return Entry.second == RayPipelineOp::HitObjectFromQuery ||
           Entry.second == RayPipelineOp::HitObjectFromQueryWithAttributes;
  });
  if (HasQueryOps && NumSlots == 0)
    NumSlots = 1;
  uint64_t StateBytes = uint64_t(NumSlots) * W * FemeRayQueryStateSize;
  // Storage too large for the native stack comes from the wrapper's
  // host-supplied per-group buffer instead, one region per wave, so it
  // also stays private to each wave across group barriers.
  bool HostStorage =
      StateBytes > FemeRayQueryStorageLimit &&
      (*Stage == ShaderStage::Compute || *Stage == ShaderStage::Amplification ||
       *Stage == ShaderStage::Mesh) &&
      StateBytes <= RayQueryHostStorageLimit;
  if (StateBytes > FemeRayQueryStorageLimit && !HostStorage) {
    diagnose(F, "inline ray query storage (" + Twine(StateBytes) +
                    " bytes) exceeds the " + Twine(FemeRayQueryStorageLimit) +
                    "-byte limit");
    return false;
  }

  Function *NF = appendPtrParam(F, IsRayStage ? RayStageArgsParamName
                                              : RayContextParamName);
  Argument *Param = NF->getArg(NF->arg_size() - 1);
  if (HostStorage && HasQueryOps) {
    NF = appendPtrParam(*NF, RayQueryStorageParamName);
    Param = NF->getArg(NF->arg_size() - 2);
    Module &M = *NF->getParent();
    NamedMDNode *MD = M.getOrInsertNamedMetadata(RayQueryStorageMDName);
    MD->clearOperands();
    MD->addOperand(MDNode::get(
        M.getContext(), ConstantAsMetadata::get(ConstantInt::get(
                            Type::getInt64Ty(M.getContext()), StateBytes))));
  }
  RayFunctionLowering L{NF, W, *Stage, IsRayStage};
  IRBuilder<> EB(&*NF->getEntryBlock().getFirstInsertionPt());
  if (IsRayStage) {
    L.Args = Param;
    L.Ctx =
        EB.CreateLoad(EB.getPtrTy(),
                      EB.CreateStructGEP(getRayStageArgsType(NF->getContext()),
                                         Param, RayStageArgsRayContext),
                      "ray.context");
  } else {
    L.Ctx = Param;
  }
  if (HostStorage && HasQueryOps) {
    L.State = NF->getArg(NF->arg_size() - 1);
  } else if (HasQueryOps) {
    AllocaInst *State = EB.CreateAlloca(
        ArrayType::get(EB.getInt8Ty(), StateBytes), nullptr, "ray.query.state");
    State->setAlignment(Align(FemeRayQueryStateAlign));
    L.State = State;
  }

  bool OK = true;
  for (auto [CI, Op] : Queries)
    if (Op != RayQueryOp::Allocate)
      OK &= L.lowerQuery(*CI, Op);
  for (auto [CI, Op] : PipelineOps)
    if (OK)
      OK &= L.lowerPipeline(*CI, Op);
  removeUnreachableBlocks(*NF);
  return true;
}

/// Lowers every raised memory barrier in a ray-tracing stage to a `fence`.
/// A ray stage runs one invocation per call (width 1) with no workgroup, so
/// only the memory-ordering half of a barrier needs code; every scope maps
/// to `System`, since a ray stage's memory may be shared with any thread
/// running other invocations of the same dispatch.
void lowerRayStageBarriers(Function &F) {
  for (Instruction &I : make_early_inc_range(instructions(F))) {
    auto *CI = dyn_cast<CallInst>(&I);
    if (!CI || !matchBarrierCall(*CI))
      continue;
    IRBuilder<> B(CI);
    B.CreateFence(AtomicOrdering::AcquireRelease, SyncScope::System);
    CI->eraseFromParent();
  }
}

} // namespace

PreservedAnalyses RayLoweringPass::run(Module &M, ModuleAnalysisManager &) {
  SmallVector<Function *, 4> Entries;
  for (Function &F : M)
    if (!F.isDeclaration() && isShaderEntryPoint(F))
      Entries.push_back(&F);
  bool Changed = false;
  for (Function *F : Entries)
    Changed |= lowerFunction(*F, WaveSize);
  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}

PreservedAnalyses RayStageWrapperPass::run(Module &M, ModuleAnalysisManager &) {
  SmallVector<Function *, 4> Bodies;
  for (Function &F : M) {
    std::optional<ShaderStage> Stage = getShaderStage(F);
    if (!F.isDeclaration() && Stage && isRayTracingStage(*Stage))
      Bodies.push_back(&F);
  }
  LLVMContext &Ctx = M.getContext();
  StructType *ArgsTy = getRayStageArgsType(Ctx);
  StructType *ResourcesTy = getShaderResourcesType(Ctx);
  Type *PtrTy = PointerType::get(Ctx, 0);
  Type *I32Ty = Type::getInt32Ty(Ctx);
  bool Changed = false;
  for (Function *Body : Bodies) {
    if (Body->arg_empty() || Body->getArg(Body->arg_size() - 1)->getName() !=
                                 RayStageArgsParamName) {
      Ctx.emitError("feme-cpu-wrap-ray-stage: '" + Body->getName() +
                    "' was not lowered by feme-cpu-ray-lowering");
      continue;
    }
    lowerRayStageBarriers(*Body);
    Function *Wrapper = Function::Create(
        FunctionType::get(Type::getVoidTy(Ctx), {PtrTy}, false),
        GlobalValue::ExternalLinkage, getEntrySymbolName(Body->getName()), M);
    Argument *Args = Wrapper->getArg(0);
    Args->setName("args");
    IRBuilder<> B(BasicBlock::Create(Ctx, "entry", Wrapper));
    Value *Resources = B.CreateStructGEP(ArgsTy, Args, RayStageArgsResources);
    auto loadResource = [&](unsigned Field, Type *Ty) {
      return B.CreateLoad(Ty, B.CreateStructGEP(ResourcesTy, Resources, Field));
    };
    SmallVector<Value *, 10> CallArgs;
    bool OK = true;
    for (const Argument &Arg : Body->args()) {
      StringRef Name = Arg.getName();
      if (Name == "resource_heap")
        CallArgs.push_back(
            loadResource(ShaderResourcesFieldResourceHeap, PtrTy));
      else if (Name == "resource_heap_count")
        CallArgs.push_back(
            loadResource(ShaderResourcesFieldResourceHeapCount, I32Ty));
      else if (Name == "sampler_heap")
        CallArgs.push_back(
            loadResource(ShaderResourcesFieldSamplerHeap, PtrTy));
      else if (Name == "sampler_heap_count")
        CallArgs.push_back(
            loadResource(ShaderResourcesFieldSamplerHeapCount, I32Ty));
      else if (Name == "root_constants")
        CallArgs.push_back(
            loadResource(ShaderResourcesFieldRootConstants, PtrTy));
      else if (Name == "root_constant_size")
        CallArgs.push_back(
            loadResource(ShaderResourcesFieldRootConstantSize, I32Ty));
      else if (Name == "image_heap")
        CallArgs.push_back(loadResource(ShaderResourcesFieldImageHeap, PtrTy));
      else if (Name == "image_heap_count")
        CallArgs.push_back(
            loadResource(ShaderResourcesFieldImageHeapCount, I32Ty));
      else if (Name == RayStageArgsParamName)
        CallArgs.push_back(Args);
      else {
        Ctx.emitError("feme-cpu-wrap-ray-stage: '" + Body->getName() +
                      "' has an unsupported parameter '" + Name +
                      "'; a ray-tracing entry point takes no parameters of "
                      "its own");
        OK = false;
        break;
      }
    }
    if (!OK) {
      Wrapper->eraseFromParent();
      continue;
    }
    B.CreateCall(Body, CallArgs);
    B.CreateRetVoid();
    Body->setLinkage(GlobalValue::InternalLinkage);
    Changed = true;
  }
  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}

} // namespace feme::cpu
