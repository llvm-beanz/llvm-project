//===- RayCalls.cpp - Canonical ray-tracing calls -------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Transforms/CPU/RayCalls.h"

#include "StageArgsLayout.h"
#include "feme/Target/CPU/RuntimeABI.h"

#include "llvm/ADT/StringSwitch.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"

using namespace llvm;

namespace feme::cpu {

StringRef getRayQueryCallName(RayQueryOp Op) {
  switch (Op) {
  case RayQueryOp::Allocate:
    return "feme.ray.query.allocate";
  case RayQueryOp::Initialize:
    return "feme.ray.query.trace_inline";
  case RayQueryOp::Proceed:
    return "feme.ray.query.proceed";
  case RayQueryOp::Abort:
    return "feme.ray.query.abort";
  case RayQueryOp::CommitTriangle:
    return "feme.ray.query.commit_triangle";
  case RayQueryOp::CommitProcedural:
    return "feme.ray.query.commit_procedural";
  case RayQueryOp::GetU32:
    return "feme.ray.query.get.i32";
  case RayQueryOp::GetF32:
    return "feme.ray.query.get.f32";
  }
  llvm_unreachable("unknown RayQueryOp");
}

StringRef getLoweredRayQueryCallName(RayQueryOp Op) {
  switch (Op) {
  case RayQueryOp::Allocate:
    llvm_unreachable("allocate has no lowered form");
  case RayQueryOp::Initialize:
    return "feme.cpu.ray.query.trace_inline";
  case RayQueryOp::Proceed:
    return "feme.cpu.ray.query.proceed";
  case RayQueryOp::Abort:
    return "feme.cpu.ray.query.abort";
  case RayQueryOp::CommitTriangle:
    return "feme.cpu.ray.query.commit_triangle";
  case RayQueryOp::CommitProcedural:
    return "feme.cpu.ray.query.commit_procedural";
  case RayQueryOp::GetU32:
    return "feme.cpu.ray.query.get.i32";
  case RayQueryOp::GetF32:
    return "feme.cpu.ray.query.get.f32";
  }
  llvm_unreachable("unknown RayQueryOp");
}

StringRef getRayPipelineCallName(RayPipelineOp Op) {
  switch (Op) {
  case RayPipelineOp::TraceRay:
    return "feme.ray.trace";
  case RayPipelineOp::ReportHit:
    return "feme.ray.report_hit";
  case RayPipelineOp::IgnoreHit:
    return "feme.ray.ignore_hit";
  case RayPipelineOp::AcceptHitAndEndSearch:
    return "feme.ray.accept_hit_and_end_search";
  case RayPipelineOp::CallShader:
    return "feme.ray.call_shader";
  case RayPipelineOp::SystemValueU32:
    return "feme.ray.sysval.i32";
  case RayPipelineOp::SystemValueF32:
    return "feme.ray.sysval.f32";
  case RayPipelineOp::Incoming:
    return "feme.ray.incoming";
  case RayPipelineOp::HitObjectTraceRay:
    return "feme.ray.hitobject.trace";
  case RayPipelineOp::HitObjectFromQuery:
    return "feme.ray.hitobject.from_query";
  case RayPipelineOp::HitObjectFromQueryWithAttributes:
    return "feme.ray.hitobject.from_query_attrs";
  case RayPipelineOp::HitObjectInvoke:
    return "feme.ray.hitobject.invoke";
  case RayPipelineOp::HitObjectLoadLocalRootTableConstant:
    return "feme.ray.hitobject.load_local_root";
  case RayPipelineOp::MaybeReorderThread:
    return "feme.ray.hitobject.reorder";
  }
  llvm_unreachable("unknown RayPipelineOp");
}

static StringRef getCalleeName(const CallInst &CI) {
  if (const Function *F = CI.getCalledFunction())
    return F->getName();
  return {};
}

std::optional<RayQueryOp> matchRayQueryCall(const CallInst &CI) {
  StringRef Name = getCalleeName(CI);
  if (!Name.consume_front("feme.ray.query."))
    return std::nullopt;
  return StringSwitch<std::optional<RayQueryOp>>(Name)
      .Case("allocate", RayQueryOp::Allocate)
      .Case("trace_inline", RayQueryOp::Initialize)
      .Case("proceed", RayQueryOp::Proceed)
      .Case("abort", RayQueryOp::Abort)
      .Case("commit_triangle", RayQueryOp::CommitTriangle)
      .Case("commit_procedural", RayQueryOp::CommitProcedural)
      .Case("get.i32", RayQueryOp::GetU32)
      .Case("get.f32", RayQueryOp::GetF32)
      .Default(std::nullopt);
}

std::optional<RayQueryOp> matchLoweredRayQueryCall(const CallInst &CI) {
  StringRef Name = getCalleeName(CI);
  if (!Name.consume_front("feme.cpu.ray.query."))
    return std::nullopt;
  return StringSwitch<std::optional<RayQueryOp>>(Name)
      .Case("trace_inline", RayQueryOp::Initialize)
      .Case("proceed", RayQueryOp::Proceed)
      .Case("abort", RayQueryOp::Abort)
      .Case("commit_triangle", RayQueryOp::CommitTriangle)
      .Case("commit_procedural", RayQueryOp::CommitProcedural)
      .Case("get.i32", RayQueryOp::GetU32)
      .Case("get.f32", RayQueryOp::GetF32)
      .Default(std::nullopt);
}

std::optional<RayPipelineOp> matchRayPipelineCall(const CallInst &CI) {
  StringRef Name = getCalleeName(CI);
  if (!Name.consume_front("feme.ray."))
    return std::nullopt;
  return StringSwitch<std::optional<RayPipelineOp>>(Name)
      .Case("trace", RayPipelineOp::TraceRay)
      .Case("report_hit", RayPipelineOp::ReportHit)
      .Case("ignore_hit", RayPipelineOp::IgnoreHit)
      .Case("accept_hit_and_end_search", RayPipelineOp::AcceptHitAndEndSearch)
      .Case("call_shader", RayPipelineOp::CallShader)
      .Case("sysval.i32", RayPipelineOp::SystemValueU32)
      .Case("sysval.f32", RayPipelineOp::SystemValueF32)
      .Case("incoming", RayPipelineOp::Incoming)
      .Case("hitobject.trace", RayPipelineOp::HitObjectTraceRay)
      .Case("hitobject.from_query", RayPipelineOp::HitObjectFromQuery)
      .Case("hitobject.from_query_attrs",
            RayPipelineOp::HitObjectFromQueryWithAttributes)
      .Case("hitobject.invoke", RayPipelineOp::HitObjectInvoke)
      .Case("hitobject.load_local_root",
            RayPipelineOp::HitObjectLoadLocalRootTableConstant)
      .Case("hitobject.reorder", RayPipelineOp::MaybeReorderThread)
      .Default(std::nullopt);
}

bool isRayCallName(StringRef Name) {
  return Name.starts_with("feme.ray.") || Name.starts_with("feme.cpu.ray.");
}

/// Loads the `FemeRayContext` function pointer at byte offset \p Fn.
static Value *loadContextFn(IRBuilder<> &B, Value *Ctx, RayContextFn Fn) {
  Value *Slot = B.CreateConstInBoundsGEP1_32(B.getInt8Ty(), Ctx,
                                             static_cast<uint32_t>(Fn));
  return B.CreateLoad(B.getPtrTy(), Slot, "ray.fn");
}

Value *emitRayQueryHostCall(IRBuilder<> &B, RayQueryOp Op, Value *Ctx,
                            Value *State, Value *Active,
                            ArrayRef<Value *> OpArgs) {
  Type *PtrTy = B.getPtrTy();
  Type *I32Ty = B.getInt32Ty();
  Type *I64Ty = B.getInt64Ty();
  Type *FloatTy = B.getFloatTy();
  Type *VoidTy = B.getVoidTy();
  SmallVector<Type *, 16> Params = {PtrTy, PtrTy, I32Ty};
  SmallVector<Value *, 16> Args = {Ctx, State,
                                   B.CreateZExt(Active, I32Ty, "ray.active")};
  Type *RetTy = VoidTy;
  RayContextFn Fn;
  switch (Op) {
  case RayQueryOp::Allocate:
    llvm_unreachable("allocate has no host call");
  case RayQueryOp::Initialize:
    Fn = RayContextFn::QueryInitialize;
    Params.append({I64Ty, I32Ty, I32Ty});
    Params.append(8, FloatTy);
    break;
  case RayQueryOp::Proceed:
    Fn = RayContextFn::QueryProceed;
    RetTy = I32Ty;
    break;
  case RayQueryOp::Abort:
    Fn = RayContextFn::QueryAbort;
    break;
  case RayQueryOp::CommitTriangle:
    Fn = RayContextFn::QueryCommitTriangle;
    break;
  case RayQueryOp::CommitProcedural:
    Fn = RayContextFn::QueryCommitProcedural;
    Params.push_back(FloatTy);
    break;
  case RayQueryOp::GetU32:
    Fn = RayContextFn::QueryGetU32;
    Params.append({I32Ty, I32Ty});
    RetTy = I32Ty;
    break;
  case RayQueryOp::GetF32:
    Fn = RayContextFn::QueryGetF32;
    Params.append({I32Ty, I32Ty});
    RetTy = FloatTy;
    break;
  }
  assert(Params.size() == Args.size() + OpArgs.size() &&
         "operand count mismatch for ray query host call");
  Args.append(OpArgs.begin(), OpArgs.end());
  FunctionType *FnTy = FunctionType::get(RetTy, Params, false);
  CallInst *Call = B.CreateCall(FnTy, loadContextFn(B, Ctx, Fn), Args);
  if (Op == RayQueryOp::Proceed)
    return B.CreateICmpNE(Call, B.getInt32(0), "ray.proceed");
  return RetTy->isVoidTy() ? nullptr : Call;
}

Value *emitRayQueryStatePtr(IRBuilder<> &B, Value *StateBase, Value *Q,
                            unsigned WaveSize, unsigned Lane) {
  Value *Slot = B.CreateAnd(Q, B.getInt32(RayQuerySlotMask), "ray.slot");
  Value *Index = B.CreateAdd(B.CreateMul(Slot, B.getInt32(WaveSize)),
                             B.getInt32(Lane), "ray.state.index");
  Value *Offset =
      B.CreateMul(B.CreateZExt(Index, B.getInt64Ty()),
                  B.getInt64(FemeRayQueryStateSize), "ray.state.offset");
  return B.CreateInBoundsGEP(B.getInt8Ty(), StateBase, Offset, "ray.state");
}

StructType *getRayStageArgsType(LLVMContext &Ctx) {
  Type *PtrTy = PointerType::get(Ctx, 0);
  Type *I32Ty = Type::getInt32Ty(Ctx);
  return StructType::get(
      Ctx,
      {I32Ty, I32Ty, getShaderResourcesType(Ctx), PtrTy, PtrTy, PtrTy, PtrTy,
       PtrTy, ArrayType::get(I32Ty, sizeof(FemeRaySystemValues) / 4),
       ArrayType::get(PtrTy, 4)});
}

std::optional<uint64_t> getRayQueryHostStorageSize(const Module &M) {
  const NamedMDNode *MD = M.getNamedMetadata(RayQueryStorageMDName);
  if (!MD || MD->getNumOperands() != 1 ||
      MD->getOperand(0)->getNumOperands() != 1)
    return std::nullopt;
  if (auto *Size =
          mdconst::dyn_extract<ConstantInt>(MD->getOperand(0)->getOperand(0)))
    return Size->getZExtValue();
  return std::nullopt;
}
} // namespace feme::cpu
