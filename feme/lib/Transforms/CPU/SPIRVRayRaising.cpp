//===- SPIRVRayRaising.cpp - Raise SPIR-V ray ops to feme.ray.* -----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Transforms/CPU/SPIRVRayRaising.h"

#include "feme/Core/ShaderStage.h"
#include "feme/Target/CPU/RuntimeABI.h"
#include "feme/Transforms/CPU/RayCalls.h"

#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/ReplaceConstant.h"

using namespace llvm;

namespace feme::cpu {
namespace {

constexpr StringLiteral OpPrefix = "feme.spv.ray.op.";
constexpr StringLiteral BuiltInPrefix = "feme.spv.ray.builtin.";
constexpr StringLiteral IncomingPayloadName =
    "feme.spv.ray.var.incoming_payload";
constexpr StringLiteral IncomingCallableName =
    "feme.spv.ray.var.incoming_callable";
constexpr StringLiteral HitAttributeName = "feme.spv.ray.var.hit_attribute";
constexpr StringLiteral ShaderRecordName = "feme.spv.ray.var.shader_record";

enum SPIRVRayOpcode : unsigned {
  OpTraceRayKHR = 4445,
  OpExecuteCallableKHR = 4446,
  OpIgnoreIntersectionKHR = 4448,
  OpTerminateRayKHR = 4449,
  OpRayQueryInitializeKHR = 4473,
  OpRayQueryTerminateKHR = 4474,
  OpRayQueryGenerateIntersectionKHR = 4475,
  OpRayQueryConfirmIntersectionKHR = 4476,
  OpRayQueryProceedKHR = 4477,
  OpRayQueryGetIntersectionTypeKHR = 4479,
  OpReportIntersectionKHR = 5334,
  OpRayQueryGetIntersectionTriangleVertexPositionsKHR = 5340,
  OpRayQueryGetRayTMinKHR = 6016,
  OpRayQueryGetRayFlagsKHR = 6017,
  OpRayQueryGetIntersectionTKHR = 6018,
  OpRayQueryGetIntersectionInstanceCustomIndexKHR = 6019,
  OpRayQueryGetIntersectionInstanceIdKHR = 6020,
  OpRayQueryGetIntersectionInstanceShaderBindingTableRecordOffsetKHR = 6021,
  OpRayQueryGetIntersectionGeometryIndexKHR = 6022,
  OpRayQueryGetIntersectionPrimitiveIndexKHR = 6023,
  OpRayQueryGetIntersectionBarycentricsKHR = 6024,
  OpRayQueryGetIntersectionFrontFaceKHR = 6025,
  OpRayQueryGetIntersectionCandidateAABBOpaqueKHR = 6026,
  OpRayQueryGetIntersectionObjectRayDirectionKHR = 6027,
  OpRayQueryGetIntersectionObjectRayOriginKHR = 6028,
  OpRayQueryGetWorldRayDirectionKHR = 6029,
  OpRayQueryGetWorldRayOriginKHR = 6030,
  OpRayQueryGetIntersectionObjectToWorldKHR = 6031,
  OpRayQueryGetIntersectionWorldToObjectKHR = 6032,
};

/// Relaxes every memory access reached through \p Incoming -- a pointer to
/// incoming storage another party owns -- to byte alignment. A shader record
/// follows a group handle inside an application-built SBT, and a
/// `scalar`-layout block only guarantees scalar alignment for its members;
/// an incoming payload, callable data or hit attribute is the caller's own
/// storage, whose alignment (e.g. 8 for a packed struct) the callee cannot
/// see. Keeping the natural vector alignment the SPIR-V import assigned
/// (e.g. 16 for a `vec4`) would turn either into a misaligned aligned access.
void relaxIncomingAlignment(Value *Incoming) {
  SmallVector<Value *, 16> Worklist{Incoming};
  SmallPtrSet<Value *, 16> Seen{Incoming};
  while (!Worklist.empty()) {
    Value *V = Worklist.pop_back_val();
    for (User *U : V->users()) {
      if (auto *LI = dyn_cast<LoadInst>(U)) {
        LI->setAlignment(Align(1));
      } else if (auto *SI = dyn_cast<StoreInst>(U)) {
        if (SI->getPointerOperand() == V)
          SI->setAlignment(Align(1));
      } else if (auto *MI = dyn_cast<MemTransferInst>(U)) {
        if (MI->getRawDest() == V)
          MI->setDestAlignment(Align(1));
        if (MI->getRawSource() == V)
          MI->setSourceAlignment(Align(1));
      } else if (auto *MS = dyn_cast<MemSetInst>(U)) {
        MS->setDestAlignment(Align(1));
      } else if (isa<GetElementPtrInst, CastInst, PHINode, SelectInst>(U) &&
                 U->getType()->isPointerTy() && Seen.insert(U).second) {
        Worklist.push_back(U);
      }
    }
  }
}

/// The largest alignment any memory access reached through \p Base assumes.
/// Explicit-layout members keep their natural vector alignment (e.g. 16 for a
/// `vec4` at offset 16) even when the block's own type is a packed struct.
Align maxAccessAlignment(Value *Base) {
  Align Result(1);
  SmallVector<Value *, 16> Worklist{Base};
  SmallPtrSet<Value *, 16> Seen{Base};
  while (!Worklist.empty()) {
    Value *V = Worklist.pop_back_val();
    for (User *U : V->users()) {
      if (auto *LI = dyn_cast<LoadInst>(U)) {
        Result = std::max(Result, LI->getAlign());
      } else if (auto *SI = dyn_cast<StoreInst>(U)) {
        if (SI->getPointerOperand() == V)
          Result = std::max(Result, SI->getAlign());
      } else if (auto *MI = dyn_cast<MemIntrinsic>(U)) {
        if (MI->getRawDest() == V)
          Result = std::max(Result, MI->getDestAlign().valueOrOne());
        if (auto *MT = dyn_cast<MemTransferInst>(MI);
            MT && MT->getRawSource() == V)
          Result = std::max(Result, MT->getSourceAlign().valueOrOne());
      } else if (isa<GetElementPtrInst, CastInst, PHINode, SelectInst>(U) &&
                 U->getType()->isPointerTy() && Seen.insert(U).second) {
        Worklist.push_back(U);
      }
    }
  }
  return std::min(Result, Align(64));
}

/// How an aggregate result's (outer, inner) element maps to a field index.
enum class ElementLayout {
  /// A scalar or vector: index = inner.
  Linear,
  /// A 4x3 matrix stored as four 3-component columns: index = row * 4 +
  /// column, i.e. inner * 4 + outer.
  Matrix,
  /// Three vertices of three components: index = outer * 3 + inner.
  Positions,
};

/// The `RayQueryField` and layout a value-returning query getter reads,
/// and whether the field depends on the committed/candidate operand.
struct QueryGetter {
  uint32_t Field;
  ElementLayout Layout;
  bool HasIntersection;
};

std::optional<QueryGetter> getQueryGetter(unsigned Opcode) {
  auto F = [](RayQueryField Field) { return static_cast<uint32_t>(Field); };
  switch (Opcode) {
  case OpRayQueryGetRayTMinKHR:
    return QueryGetter{F(RayQueryField::RayTMin), ElementLayout::Linear, false};
  case OpRayQueryGetRayFlagsKHR:
    return QueryGetter{F(RayQueryField::RayFlags), ElementLayout::Linear,
                       false};
  case OpRayQueryGetWorldRayDirectionKHR:
    return QueryGetter{F(RayQueryField::WorldRayDirection),
                       ElementLayout::Linear, false};
  case OpRayQueryGetWorldRayOriginKHR:
    return QueryGetter{F(RayQueryField::WorldRayOrigin), ElementLayout::Linear,
                       false};
  case OpRayQueryGetIntersectionTKHR:
    return QueryGetter{F(RayQueryField::T), ElementLayout::Linear, true};
  case OpRayQueryGetIntersectionInstanceCustomIndexKHR:
    return QueryGetter{F(RayQueryField::InstanceId), ElementLayout::Linear,
                       true};
  case OpRayQueryGetIntersectionInstanceIdKHR:
    return QueryGetter{F(RayQueryField::InstanceIndex), ElementLayout::Linear,
                       true};
  case OpRayQueryGetIntersectionInstanceShaderBindingTableRecordOffsetKHR:
    return QueryGetter{F(RayQueryField::SbtRecordOffset), ElementLayout::Linear,
                       true};
  case OpRayQueryGetIntersectionGeometryIndexKHR:
    return QueryGetter{F(RayQueryField::GeometryIndex), ElementLayout::Linear,
                       true};
  case OpRayQueryGetIntersectionPrimitiveIndexKHR:
    return QueryGetter{F(RayQueryField::PrimitiveIndex), ElementLayout::Linear,
                       true};
  case OpRayQueryGetIntersectionBarycentricsKHR:
    return QueryGetter{F(RayQueryField::Barycentrics), ElementLayout::Linear,
                       true};
  case OpRayQueryGetIntersectionFrontFaceKHR:
    return QueryGetter{F(RayQueryField::FrontFace), ElementLayout::Linear,
                       true};
  case OpRayQueryGetIntersectionObjectRayDirectionKHR:
    return QueryGetter{F(RayQueryField::ObjectRayDirection),
                       ElementLayout::Linear, true};
  case OpRayQueryGetIntersectionObjectRayOriginKHR:
    return QueryGetter{F(RayQueryField::ObjectRayOrigin), ElementLayout::Linear,
                       true};
  case OpRayQueryGetIntersectionObjectToWorldKHR:
    return QueryGetter{F(RayQueryField::ObjectToWorld), ElementLayout::Matrix,
                       true};
  case OpRayQueryGetIntersectionWorldToObjectKHR:
    return QueryGetter{F(RayQueryField::WorldToObject), ElementLayout::Matrix,
                       true};
  case OpRayQueryGetIntersectionTriangleVertexPositionsKHR:
    return QueryGetter{F(RayQueryField::TrianglePositions),
                       ElementLayout::Positions, true};
  default:
    return std::nullopt;
  }
}

/// The `RaySystemValue` and layout of ray built-in \p BuiltIn.
std::optional<std::pair<RaySystemValue, ElementLayout>>
getBuiltInSystemValue(unsigned BuiltIn) {
  using SV = RaySystemValue;
  auto L = [](SV V, ElementLayout Layout = ElementLayout::Linear) {
    return std::make_pair(V, Layout);
  };
  switch (BuiltIn) {
  case 5319: // LaunchIdKHR
    return L(SV::LaunchIndex);
  case 5320: // LaunchSizeKHR
    return L(SV::LaunchSize);
  case 5321: // WorldRayOriginKHR
    return L(SV::WorldRayOrigin);
  case 5322: // WorldRayDirectionKHR
    return L(SV::WorldRayDirection);
  case 5323: // ObjectRayOriginKHR
    return L(SV::ObjectRayOrigin);
  case 5324: // ObjectRayDirectionKHR
    return L(SV::ObjectRayDirection);
  case 5325: // RayTminKHR
    return L(SV::RayTMin);
  case 5326: // RayTmaxKHR
    return L(SV::RayTCurrent);
  case 5351: // IncomingRayFlagsKHR
    return L(SV::IncomingRayFlags);
  case 6021: // CullMaskKHR
    return L(SV::CullMask);
  case 6: // InstanceId
    return L(SV::InstanceIndex);
  case 5327: // InstanceCustomIndexKHR
    return L(SV::InstanceId);
  case 5352: // RayGeometryIndexKHR
    return L(SV::GeometryIndex);
  case 7: // PrimitiveId
    return L(SV::PrimitiveIndex);
  case 5333: // HitKindKHR
    return L(SV::HitKind);
  case 5330: // ObjectToWorldKHR
    return L(SV::ObjectToWorld, ElementLayout::Matrix);
  case 5331: // WorldToObjectKHR
    return L(SV::WorldToObject, ElementLayout::Matrix);
  case 5335: // HitTriangleVertexPositionsKHR
    return L(SV::TrianglePositions, ElementLayout::Positions);
  default:
    return std::nullopt;
  }
}

unsigned getElementIndex(ElementLayout Layout, unsigned Outer, unsigned Inner) {
  switch (Layout) {
  case ElementLayout::Linear:
    return Inner;
  case ElementLayout::Matrix:
    return Inner * 4 + Outer;
  case ElementLayout::Positions:
    return Outer * 3 + Inner;
  }
  llvm_unreachable("unknown ElementLayout");
}

/// Builds a value of type \p Ty from per-element reads. \p Read returns
/// the element at field index `Index` as an `i32` or `float`, according
/// to \p WantFloat. Returns null for an unsupported type.
Value *buildValue(IRBuilder<> &B, Type *Ty, ElementLayout Layout,
                  function_ref<Value *(unsigned Index, bool WantFloat)> Read) {
  auto Scalar = [&](Type *ElemTy, unsigned Index) -> Value * {
    if (ElemTy->isFloatTy())
      return Read(Index, true);
    if (!ElemTy->isIntegerTy())
      return nullptr;
    Value *V = Read(Index, false);
    if (ElemTy->isIntegerTy(1))
      return B.CreateICmpNE(V, B.getInt32(0));
    return B.CreateZExtOrTrunc(V, ElemTy);
  };
  auto Vector = [&](Type *VTy, unsigned Outer) -> Value * {
    auto *FVTy = dyn_cast<FixedVectorType>(VTy);
    if (!FVTy)
      return Scalar(VTy, getElementIndex(Layout, Outer, 0));
    Value *V = PoisonValue::get(FVTy);
    for (unsigned I = 0, E = FVTy->getNumElements(); I != E; ++I) {
      Value *Elem =
          Scalar(FVTy->getElementType(), getElementIndex(Layout, Outer, I));
      if (!Elem)
        return nullptr;
      V = B.CreateInsertElement(V, Elem, B.getInt32(I));
    }
    return V;
  };
  auto *ATy = dyn_cast<ArrayType>(Ty);
  if (!ATy)
    return Vector(Ty, 0);
  Value *V = PoisonValue::get(ATy);
  for (unsigned I = 0, E = ATy->getNumElements(); I != E; ++I) {
    Value *Elem = Vector(ATy->getElementType(), I);
    if (!Elem)
      return nullptr;
    V = B.CreateInsertValue(V, Elem, I);
  }
  return V;
}

class RayRaiser {
public:
  RayRaiser(Module &M)
      : M(M), Ctx(M.getContext()), I32(Type::getInt32Ty(Ctx)),
        F32(Type::getFloatTy(Ctx)), Ptr(PointerType::get(Ctx, 0)) {}

  bool run();

private:
  Module &M;
  LLVMContext &Ctx;
  Type *I32, *F32, *Ptr;
  bool Failed = false;

  void diagnose(const Twine &Msg) {
    Ctx.emitError("feme-cpu-spirv-ray-raising: " + Msg);
    Failed = true;
  }

  FunctionCallee getQueryFn(RayQueryOp Op, Type *Ret, ArrayRef<Type *> Params) {
    return M.getOrInsertFunction(getRayQueryCallName(Op),
                                 FunctionType::get(Ret, Params, false));
  }
  FunctionCallee getPipelineFn(RayPipelineOp Op, Type *Ret,
                               ArrayRef<Type *> Params) {
    return M.getOrInsertFunction(getRayPipelineCallName(Op),
                                 FunctionType::get(Ret, Params, false));
  }

  Value *readSystemValue(IRBuilder<> &B, RaySystemValue SV, unsigned Index,
                         bool WantFloat) {
    FunctionCallee Fn = getPipelineFn(WantFloat ? RayPipelineOp::SystemValueF32
                                                : RayPipelineOp::SystemValueU32,
                                      WantFloat ? F32 : I32, {I32, I32});
    return B.CreateCall(
        Fn, {B.getInt32(static_cast<uint32_t>(SV)), B.getInt32(Index)});
  }

  /// Stores built-in \p GV's current system value into it at \p B.
  bool storeBuiltIn(IRBuilder<> &B, GlobalVariable &GV, unsigned BuiltIn);
  /// The byte size of the storage \p P points to, for a payload, callable
  /// data or hit attribute operand.
  std::optional<uint32_t> getPointeeSize(Value *P);
  bool raiseQueryOp(CallInst &CI, unsigned Opcode);
  bool raisePipelineOp(CallInst &CI, unsigned Opcode);
  void localizeGlobals(Function &Entry);
};

bool RayRaiser::storeBuiltIn(IRBuilder<> &B, GlobalVariable &GV,
                             unsigned BuiltIn) {
  auto SV = getBuiltInSystemValue(BuiltIn);
  if (!SV) {
    diagnose("unsupported ray built-in " + Twine(BuiltIn));
    return false;
  }
  Value *V = buildValue(
      B, GV.getValueType(), SV->second, [&](unsigned Index, bool WantFloat) {
        return readSystemValue(B, SV->first, Index, WantFloat);
      });
  if (!V) {
    diagnose("ray built-in " + Twine(BuiltIn) + " has an unsupported type");
    return false;
  }
  B.CreateStore(V, &GV);
  return true;
}

std::optional<uint32_t> RayRaiser::getPointeeSize(Value *P) {
  const DataLayout &DL = M.getDataLayout();
  Value *Base = getUnderlyingObject(P);
  Type *Ty = nullptr;
  if (auto *GV = dyn_cast<GlobalVariable>(Base))
    Ty = GV->getValueType();
  else if (auto *AI = dyn_cast<AllocaInst>(Base); AI && AI->isStaticAlloca())
    Ty = AI->getAllocatedType();
  if (!Ty || Base != P)
    return std::nullopt;
  return static_cast<uint32_t>(DL.getTypeAllocSize(Ty).getFixedValue());
}

bool RayRaiser::raiseQueryOp(CallInst &CI, unsigned Opcode) {
  IRBuilder<> B(&CI);
  Value *Q = B.CreateLoad(I32, CI.getArgOperand(0), "ray.query");
  auto replace = [&](Value *V) {
    if (V)
      CI.replaceAllUsesWith(V);
    CI.eraseFromParent();
    return true;
  };
  auto Void = Type::getVoidTy(Ctx);
  switch (Opcode) {
  case OpRayQueryInitializeKHR: {
    if (CI.arg_size() != 8)
      break;
    SmallVector<Value *, 12> Args = {Q, CI.getArgOperand(1),
                                     CI.getArgOperand(2), CI.getArgOperand(3)};
    auto Split = [&](Value *V) {
      for (unsigned I = 0; I != 3; ++I)
        Args.push_back(B.CreateExtractElement(V, B.getInt32(I)));
    };
    Split(CI.getArgOperand(4));
    Args.push_back(CI.getArgOperand(5));
    Split(CI.getArgOperand(6));
    Args.push_back(CI.getArgOperand(7));
    SmallVector<Type *, 12> Params = {I32, B.getInt64Ty(), I32, I32};
    Params.append(8, F32);
    B.CreateCall(getQueryFn(RayQueryOp::Initialize, Void, Params), Args);
    return replace(nullptr);
  }
  case OpRayQueryProceedKHR:
    return replace(B.CreateCall(
        getQueryFn(RayQueryOp::Proceed, B.getInt1Ty(), {I32}), {Q}));
  case OpRayQueryTerminateKHR:
    B.CreateCall(getQueryFn(RayQueryOp::Abort, Void, {I32}), {Q});
    return replace(nullptr);
  case OpRayQueryConfirmIntersectionKHR:
    B.CreateCall(getQueryFn(RayQueryOp::CommitTriangle, Void, {I32}), {Q});
    return replace(nullptr);
  case OpRayQueryGenerateIntersectionKHR:
    if (CI.arg_size() != 2)
      break;
    B.CreateCall(getQueryFn(RayQueryOp::CommitProcedural, Void, {I32, F32}),
                 {Q, CI.getArgOperand(1)});
    return replace(nullptr);
  default:
    break;
  }

  auto readField = [&](uint32_t Field, unsigned Index, bool WantFloat) {
    FunctionCallee Fn =
        getQueryFn(WantFloat ? RayQueryOp::GetF32 : RayQueryOp::GetU32,
                   WantFloat ? F32 : I32, {I32, I32, I32});
    return B.CreateCall(Fn, {Q, B.getInt32(Field), B.getInt32(Index)});
  };
  // Every remaining getter that takes an intersection operand requires it
  // to be a constant: 0 is the candidate, 1 the committed intersection.
  auto isCandidate = [&]() -> std::optional<bool> {
    if (CI.arg_size() != 2)
      return std::nullopt;
    auto *C = dyn_cast<ConstantInt>(CI.getArgOperand(1));
    if (!C)
      return std::nullopt;
    return C->isZero();
  };

  if (Opcode == OpRayQueryGetIntersectionTypeKHR) {
    std::optional<bool> Candidate = isCandidate();
    if (!Candidate) {
      diagnose("OpRayQueryGetIntersectionTypeKHR needs a constant "
               "intersection operand");
      return false;
    }
    Value *V = readField(
        static_cast<uint32_t>(*Candidate ? RayQueryField::CandidateType
                                         : RayQueryField::CommittedStatus),
        0, false);
    return replace(B.CreateZExtOrTrunc(V, CI.getType()));
  }
  if (Opcode == OpRayQueryGetIntersectionCandidateAABBOpaqueKHR) {
    Value *NonOpaque =
        readField(static_cast<uint32_t>(RayQueryField::NonOpaque) |
                      static_cast<uint32_t>(RayQueryField::Candidate),
                  0, false);
    return replace(B.CreateICmpEQ(NonOpaque, B.getInt32(0)));
  }

  std::optional<QueryGetter> Getter = getQueryGetter(Opcode);
  if (!Getter) {
    diagnose("unsupported ray-query opcode " + Twine(Opcode));
    return false;
  }
  uint32_t Field = Getter->Field;
  if (Getter->HasIntersection) {
    std::optional<bool> Candidate = isCandidate();
    if (!Candidate) {
      diagnose("ray-query opcode " + Twine(Opcode) +
               " needs a constant intersection operand");
      return false;
    }
    if (*Candidate)
      Field |= static_cast<uint32_t>(RayQueryField::Candidate);
  }
  Value *V = buildValue(B, CI.getType(), Getter->Layout,
                        [&](unsigned Index, bool WantFloat) {
                          return readField(Field, Index, WantFloat);
                        });
  if (!V) {
    diagnose("ray-query opcode " + Twine(Opcode) +
             " has an unsupported result type");
    return false;
  }
  return replace(V);
}

bool RayRaiser::raisePipelineOp(CallInst &CI, unsigned Opcode) {
  IRBuilder<> B(&CI);
  Type *Void = Type::getVoidTy(Ctx);
  switch (Opcode) {
  case OpTraceRayKHR: {
    if (CI.arg_size() != 11)
      break;
    std::optional<uint32_t> Size = getPointeeSize(CI.getArgOperand(10));
    if (!Size) {
      diagnose("OpTraceRayKHR's payload is not a variable");
      return false;
    }
    SmallVector<Value *, 16> Args;
    for (unsigned I = 0; I != 6; ++I)
      Args.push_back(CI.getArgOperand(I));
    auto Split = [&](Value *V) {
      for (unsigned I = 0; I != 3; ++I)
        Args.push_back(B.CreateExtractElement(V, B.getInt32(I)));
    };
    Split(CI.getArgOperand(6));
    Args.push_back(CI.getArgOperand(7));
    Split(CI.getArgOperand(8));
    Args.push_back(CI.getArgOperand(9));
    Args.push_back(CI.getArgOperand(10));
    Args.push_back(B.getInt32(*Size));
    SmallVector<Type *, 16> Params = {B.getInt64Ty()};
    Params.append(5, I32);
    Params.append(8, F32);
    Params.append({Ptr, I32});
    B.CreateCall(getPipelineFn(RayPipelineOp::TraceRay, Void, Params), Args);
    CI.eraseFromParent();
    return true;
  }
  case OpExecuteCallableKHR: {
    if (CI.arg_size() != 2)
      break;
    std::optional<uint32_t> Size = getPointeeSize(CI.getArgOperand(1));
    if (!Size) {
      diagnose("OpExecuteCallableKHR's callable data is not a variable");
      return false;
    }
    B.CreateCall(
        getPipelineFn(RayPipelineOp::CallShader, Void, {I32, Ptr, I32}),
        {CI.getArgOperand(0), CI.getArgOperand(1), B.getInt32(*Size)});
    CI.eraseFromParent();
    return true;
  }
  case OpReportIntersectionKHR: {
    if (CI.arg_size() != 2)
      break;
    Value *Attrs = ConstantPointerNull::get(cast<PointerType>(Ptr));
    uint32_t Size = 0;
    if (GlobalVariable *GV = M.getNamedGlobal(HitAttributeName)) {
      Attrs = GV;
      Size = *getPointeeSize(GV);
    }
    Value *Accepted = B.CreateCall(
        getPipelineFn(RayPipelineOp::ReportHit, B.getInt1Ty(),
                      {F32, I32, Ptr, I32}),
        {CI.getArgOperand(0), CI.getArgOperand(1), Attrs, B.getInt32(Size)});
    Accepted = B.CreateZExtOrTrunc(Accepted, CI.getType());
    CI.replaceAllUsesWith(Accepted);
    // A committed hit shortens the ray: refresh `RayTmaxKHR`.
    if (GlobalVariable *Tmax =
            M.getNamedGlobal((BuiltInPrefix + Twine(5326)).str());
        Tmax && Tmax->getValueType()->isFloatTy())
      if (!storeBuiltIn(B, *Tmax, 5326))
        return false;
    CI.eraseFromParent();
    return true;
  }
  case OpIgnoreIntersectionKHR:
    B.CreateCall(getPipelineFn(RayPipelineOp::IgnoreHit, Void, {}));
    CI.eraseFromParent();
    return true;
  case OpTerminateRayKHR:
    B.CreateCall(getPipelineFn(RayPipelineOp::AcceptHitAndEndSearch, Void, {}));
    CI.eraseFromParent();
    return true;
  default:
    break;
  }
  diagnose("malformed or unsupported ray-tracing opcode " + Twine(Opcode));
  return false;
}

void RayRaiser::localizeGlobals(Function &Entry) {
  BasicBlock &EntryBB = Entry.getEntryBlock();
  IRBuilder<> B(EntryBB.begin());
  for (GlobalVariable &GV : make_early_inc_range(M.globals())) {
    if (GV.getAddressSpace() != 0 || GV.isDeclaration() || GV.isConstant() ||
        !GV.hasLocalLinkage())
      continue;
    convertUsersOfConstantsToInstructions({&GV});
    if (!all_of(GV.users(), [&](User *U) {
          auto *I = dyn_cast<Instruction>(U);
          return I && I->getFunction() == &Entry;
        }))
      continue;
    AllocaInst *AI = B.CreateAlloca(GV.getValueType(), nullptr, GV.getName());
    AI->setAlignment(
        std::max({GV.getAlign().valueOrOne(),
                  M.getDataLayout().getPrefTypeAlign(GV.getValueType()),
                  maxAccessAlignment(&GV)}));
    if (GV.hasInitializer() && !isa<UndefValue>(GV.getInitializer()))
      B.CreateStore(GV.getInitializer(), AI);
    GV.replaceAllUsesWith(AI);
    GV.eraseFromParent();
  }
}

bool RayRaiser::run() {
  SmallVector<std::pair<CallInst *, unsigned>, 16> Calls;
  SmallVector<Function *, 16> Decls;
  for (Function &F : M) {
    if (!F.isDeclaration() || !F.getName().starts_with(OpPrefix))
      continue;
    StringRef Rest = F.getName().drop_front(OpPrefix.size());
    unsigned Opcode;
    if (Rest.split('.').first.getAsInteger(10, Opcode)) {
      diagnose("malformed ray-op declaration '" + F.getName() + "'");
      return false;
    }
    Decls.push_back(&F);
    for (User *U : F.users())
      if (auto *CI = dyn_cast<CallInst>(U); CI && CI->getCalledFunction() == &F)
        Calls.push_back({CI, Opcode});
  }
  SmallVector<GlobalVariable *, 16> BuiltIns;
  for (GlobalVariable &GV : M.globals())
    if (GV.getName().starts_with(BuiltInPrefix))
      BuiltIns.push_back(&GV);
  bool HasIncoming = M.getNamedGlobal(IncomingPayloadName) ||
                     M.getNamedGlobal(IncomingCallableName) ||
                     M.getNamedGlobal(HitAttributeName) ||
                     M.getNamedGlobal(ShaderRecordName);
  if (Calls.empty() && BuiltIns.empty() && !HasIncoming)
    return false;

  // Graphics stages may already be split into several entries (e.g. a
  // hull shader's control-point and patch-constant phases); ray stages
  // always have exactly one.
  SmallVector<Function *, 2> Entries;
  for (Function &F : M)
    if (!F.isDeclaration() && isShaderEntryPoint(F))
      Entries.push_back(&F);
  if (Entries.empty()) {
    diagnose("a module using ray tracing has no entry point");
    return true;
  }
  Function *Entry = Entries.front();
  std::optional<ShaderStage> Stage = getShaderStage(*Entry);
  bool IsRayStage = Stage && isRayTracingStage(*Stage);
  if (IsRayStage && Entries.size() != 1) {
    diagnose("a ray-tracing module must have one entry point");
    return true;
  }
  BasicBlock &EntryBB = Entry->getEntryBlock();

  // Give every ray-query object its own handle, up front, in the entry
  // block: a SPIR-V ray query is an opaque variable, not a value.
  DenseSet<Value *> QueryObjects;
  for (auto [CI, Opcode] : Calls) {
    bool IsQuery =
        (Opcode >= OpRayQueryInitializeKHR &&
         Opcode <= OpRayQueryGetIntersectionTypeKHR) ||
        Opcode == OpRayQueryGetIntersectionTriangleVertexPositionsKHR ||
        (Opcode >= OpRayQueryGetRayTMinKHR &&
         Opcode <= OpRayQueryGetIntersectionWorldToObjectKHR);
    if (!IsQuery)
      continue;
    if (CI->arg_size() == 0 ||
        !CI->getArgOperand(0)->getType()->isPointerTy()) {
      diagnose("malformed ray-query call");
      return true;
    }
    Value *Obj = getUnderlyingObject(CI->getArgOperand(0), 0);
    if (!isa<GlobalVariable, AllocaInst>(Obj)) {
      diagnose("a ray query must be a variable");
      return true;
    }
    QueryObjects.insert(Obj);
  }
  {
    IRBuilder<> B(EntryBB.getFirstInsertionPt());
    for (Value *Obj : QueryObjects) {
      // A function-local query is initialized where it is allocated; a
      // module-scope one at the start of every entry.
      SmallVector<Instruction *, 2> InsertPts;
      if (auto *AI = dyn_cast<AllocaInst>(Obj))
        InsertPts.push_back(AI->getNextNode());
      else
        for (Function *E : Entries)
          InsertPts.push_back(&*E->getEntryBlock().getFirstInsertionPt());
      Type *Ty = isa<GlobalVariable>(Obj)
                     ? cast<GlobalVariable>(Obj)->getValueType()
                     : cast<AllocaInst>(Obj)->getAllocatedType();
      SmallVector<Value *, 4> Path = {B.getInt32(0)};
      std::function<bool(Type *)> Init = [&](Type *T) {
        if (T->isIntegerTy(32)) {
          Value *Handle = B.CreateCall(
              getQueryFn(RayQueryOp::Allocate, I32, {I32}), {B.getInt32(0)});
          B.CreateStore(Handle, B.CreateInBoundsGEP(Ty, Obj, Path));
          return true;
        }
        auto *ATy = dyn_cast<ArrayType>(T);
        if (!ATy)
          return false;
        for (unsigned I = 0, E = ATy->getNumElements(); I != E; ++I) {
          Path.push_back(B.getInt32(I));
          if (!Init(ATy->getElementType()))
            return false;
          Path.pop_back();
        }
        return true;
      };
      for (Instruction *IP : InsertPts) {
        B.SetInsertPoint(IP);
        if (!Init(Ty)) {
          diagnose("unsupported ray-query variable type");
          return true;
        }
      }
    }
  }

  // Ray built-ins hold their system value from the start of the stage.
  {
    IRBuilder<> B(EntryBB.getFirstInsertionPt());
    for (GlobalVariable *GV : BuiltIns) {
      unsigned BuiltIn;
      if (GV->getName()
              .drop_front(BuiltInPrefix.size())
              .getAsInteger(10, BuiltIn)) {
        diagnose("malformed ray built-in '" + GV->getName() + "'");
        return true;
      }
      if (!IsRayStage) {
        diagnose("ray built-in " + Twine(BuiltIn) +
                 " used outside a ray-tracing stage");
        return true;
      }
      if (!storeBuiltIn(B, *GV, BuiltIn))
        return true;
    }
  }

  for (auto [CI, Opcode] : Calls) {
    bool OK;
    if (Opcode == OpTraceRayKHR || Opcode == OpExecuteCallableKHR ||
        Opcode == OpReportIntersectionKHR ||
        Opcode == OpIgnoreIntersectionKHR || Opcode == OpTerminateRayKHR)
      OK = raisePipelineOp(*CI, Opcode);
    else
      OK = raiseQueryOp(*CI, Opcode);
    if (!OK)
      return true;
  }
  for (Function *F : Decls)
    if (F->use_empty())
      F->eraseFromParent();

  // Bind incoming storage to the stage's arguments. The hit attribute is
  // the intersection stage's own output storage, so it is incoming only
  // to the hit stages.
  auto bindIncoming = [&](StringRef Name, RayIncoming Kind) {
    GlobalVariable *GV = M.getNamedGlobal(Name);
    if (!GV)
      return;
    IRBuilder<> B(EntryBB.getFirstInsertionPt());
    Value *P =
        B.CreateCall(getPipelineFn(RayPipelineOp::Incoming, Ptr, {I32}),
                     {B.getInt32(static_cast<uint32_t>(Kind))}, GV->getName());
    convertUsersOfConstantsToInstructions({GV});
    GV->replaceAllUsesWith(P);
    GV->eraseFromParent();
    relaxIncomingAlignment(P);
  };
  if (IsRayStage) {
    bindIncoming(IncomingPayloadName, RayIncoming::Payload);
    bindIncoming(IncomingCallableName, RayIncoming::Payload);
    bindIncoming(ShaderRecordName, RayIncoming::ShaderRecord);
    if (*Stage == ShaderStage::AnyHit || *Stage == ShaderStage::ClosestHit)
      bindIncoming(HitAttributeName, RayIncoming::Attributes);
    localizeGlobals(*Entry);
  } else if (HasIncoming) {
    diagnose("ray-tracing storage used outside a ray-tracing stage");
  }
  return true;
}

} // namespace

PreservedAnalyses SPIRVRayRaisingPass::run(Module &M, ModuleAnalysisManager &) {
  return RayRaiser(M).run() ? PreservedAnalyses::none()
                            : PreservedAnalyses::all();
}

} // namespace feme::cpu
