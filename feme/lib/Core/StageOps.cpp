//===- StageOps.cpp - Canonical `feme.stage.*` operation family ----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Core/StageOps.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"

using namespace llvm;
using namespace feme;

namespace {

struct StageOpInfo {
  StageOpKind Kind;
  StringLiteral Name;
  bool Overloaded;
};

// clang-format off
constexpr StageOpInfo StageOpTable[] = {
    {StageOpKind::InputLoad, "feme.stage.input.load", true},
    {StageOpKind::OutputStore, "feme.stage.output.store", true},
    {StageOpKind::OutputLoad, "feme.stage.output.load", true},
    {StageOpKind::Discard, "feme.stage.discard", false},
    {StageOpKind::Demote, "feme.stage.demote", false},
    {StageOpKind::IsHelper, "feme.stage.is_helper", false},
    {StageOpKind::DerivativeXFine, "feme.stage.derivative.x.fine", true},
    {StageOpKind::DerivativeYFine, "feme.stage.derivative.y.fine", true},
    {StageOpKind::DerivativeXCoarse, "feme.stage.derivative.x.coarse", true},
    {StageOpKind::DerivativeYCoarse, "feme.stage.derivative.y.coarse", true},
    {StageOpKind::QuadRead, "feme.stage.quad.read", true},
    {StageOpKind::InterpolateAtCentroid, "feme.stage.interpolate.at.centroid",
     true},
    {StageOpKind::InterpolateAtSample, "feme.stage.interpolate.at.sample",
     true},
    {StageOpKind::InterpolateAtOffset, "feme.stage.interpolate.at.offset",
     true},
    {StageOpKind::StreamEmit, "feme.stage.stream.emit", false},
    {StageOpKind::StreamCut, "feme.stage.stream.cut", false},
    {StageOpKind::SubpassLoad, "feme.stage.subpass.load", true},
    {StageOpKind::TaskPayloadStore, "feme.stage.task.payload.store", true},
    {StageOpKind::TaskPayloadLoad, "feme.stage.task.payload.load", true},
    {StageOpKind::TaskPayloadAtomicRMW, "feme.stage.task.payload.atomicrmw",
     true},
    {StageOpKind::TaskPayloadAtomicCmpXchg, "feme.stage.task.payload.cmpxchg",
     true},
    {StageOpKind::SetMeshOutputs, "feme.stage.set_mesh_outputs", false},
    {StageOpKind::EmitMeshTasks, "feme.stage.emit_mesh_tasks", false},
    {StageOpKind::TargetSamplePosition, "feme.stage.target.sample.position",
     true},
    {StageOpKind::TargetSampleCount, "feme.stage.target.sample.count", true},
};
// clang-format on

static_assert(std::size(StageOpTable) ==
                  static_cast<size_t>(StageOpKind::NumStageOpKinds),
              "StageOpTable must cover every StageOpKind");

const StageOpInfo &getStageOpInfo(StageOpKind Kind) {
  return StageOpTable[static_cast<unsigned>(Kind)];
}

/// A short, unambiguous type suffix for \p Ty, in the same spirit as
/// `dx.op.*`'s own per-type callee suffix (e.g. `dx.op.loadInput.f32`):
/// scalar element type/width, prefixed with the vector length when \p Ty is
/// a fixed vector.
void appendTypeSuffix(SmallVectorImpl<char> &Out, Type *Ty) {
  raw_svector_ostream OS(Out);
  Type *Scalar = Ty;
  if (auto *VecTy = dyn_cast<FixedVectorType>(Ty)) {
    OS << 'v' << VecTy->getNumElements();
    Scalar = VecTy->getElementType();
  }
  if (Scalar->isFloatTy())
    OS << "f32";
  else if (Scalar->isDoubleTy())
    OS << "f64";
  else if (Scalar->isHalfTy())
    OS << "f16";
  else if (auto *IntTy = dyn_cast<IntegerType>(Scalar))
    OS << 'i' << IntTy->getBitWidth();
  else if (Scalar->isTargetExtTy())
    // (ENV6(b)(1)) A `Dim::SubpassData` handle still awaiting resolution
    // (`SPIRVResourceLowering.cpp`'s `getOrInsertResolvedSubpassLoadFunc`,
    // the "poisoned" direct-depth/stencil-read case `SubpassLoadPattern`
    // (SPIRVToLLVMPatterns.cpp) never gives a real handle producer to
    // resolve) is a `target("spirv.Image", ...)` operand -- distinct from
    // every other scalar type this function mangles, so it needs its own
    // recognizable suffix rather than falling into the generic "unknown"
    // case below (which every genuinely-unexpected type still should).
    OS << "handle";
  else
    OS << "unknown";
}

} // namespace

bool feme::isStageOpKindOverloaded(StageOpKind Kind) {
  return getStageOpInfo(Kind).Overloaded;
}

StringRef feme::getStageOpName(StageOpKind Kind) {
  return getStageOpInfo(Kind).Name;
}

std::optional<StageOpKind> feme::getStageOpKind(const Function &F) {
  StringRef Name = F.getName();
  for (const StageOpInfo &Info : StageOpTable) {
    if (Name == Info.Name)
      return Info.Kind;
    // An overloaded op's declaration is named "<prefix>.<suffix>"; match the
    // prefix up to (and including) the separating '.'.
    if (Info.Overloaded && Name.starts_with(Info.Name) &&
        Name.size() > Info.Name.size() && Name[Info.Name.size()] == '.')
      return Info.Kind;
  }
  return std::nullopt;
}

bool feme::isStageOpCall(const CallInst &CI, StageOpKind *Kind) {
  const Function *Callee = CI.getCalledFunction();
  if (!Callee)
    return false;
  std::optional<StageOpKind> Found = getStageOpKind(*Callee);
  if (!Found)
    return false;
  if (Kind)
    *Kind = *Found;
  return true;
}

FunctionCallee feme::getOrInsertStageOp(Module &M, StageOpKind Kind,
                                        Type *ResultTy,
                                        ArrayRef<Type *> ArgTys) {
  const StageOpInfo &Info = getStageOpInfo(Kind);
  SmallString<64> Name(Info.Name);
  if (Info.Overloaded) {
    Name.push_back('.');
    // The type that varies across an overload of this op is its result, for
    // every overloaded kind except `OutputStore`/`TaskPayloadStore`, whose
    // only "value" is its (void-returning) `value` operand -- the fourth
    // argument for `OutputStore` (per its own comment), the second for
    // `TaskPayloadStore` (its `offset` operand is the first).
    Type *OverloadTy = ResultTy;
    if (Kind == StageOpKind::OutputStore)
      OverloadTy = ArgTys[3];
    else if (Kind == StageOpKind::TaskPayloadStore)
      OverloadTy = ArgTys[1];
    appendTypeSuffix(Name, OverloadTy);
    // (Roadmap L49) `TaskPayloadLoad`'s own `offset` operand (`ArgTys[0]`)
    // needs its own *additional* mangled suffix, independent of the
    // `ResultTy`-based one above: unlike every other overloaded op here,
    // whose only varying operand tracks the same widened-or-not state as
    // its result, `TaskPayloadLoad`'s `Offset` can independently stay
    // scalar `i32` (a real compile-time constant) even when its own result
    // has been widened into a vector, so two declarations sharing the same
    // `ResultTy` but different `Offset` shapes must not collide under one
    // mangled name (mirroring `getOrInsertMaskedTaskPayloadStore`'s own
    // identical, independent `OffsetTy` mangling in `StageMaskCalls.cpp`).
    // (Roadmap L275) `TaskPayloadAtomicRMW`/`TaskPayloadAtomicCmpXchg`'s
    // own `offset` operand is `ArgTys[0]` too, so they need the identical
    // independent mangling `TaskPayloadLoad` does, for the identical
    // reason.
    if (Kind == StageOpKind::TaskPayloadLoad ||
        Kind == StageOpKind::TaskPayloadAtomicRMW ||
        Kind == StageOpKind::TaskPayloadAtomicCmpXchg) {
      Name.push_back('.');
      appendTypeSuffix(Name, ArgTys[0]);
    }
    // (ENV6(b)(1)) `SubpassLoad`'s fourth operand needs the identical
    // independent mangling for the identical reason: its own type varies
    // -- a resolved `i32` image-heap index (`SPIRVResourceLowering.cpp`'s
    // `getOrInsertResolvedSubpassLoadFunc` already ran) vs. the still-
    // unresolved `target("spirv.Image", ...)` handle `SubpassLoadPattern`
    // (SPIRVToLLVMPatterns.cpp) leaves in place for a direct (no-index)
    // depth/stencil read, whose own handle producer `collectHandles`
    // never finds a real use to resolve against -- independently of
    // `ResultTy`, which both shapes can share (e.g. both widen to the
    // same `<W x i32>` for an `isubpassInput`/`usubpassInput` direct
    // stencil read). Without this, `widenStageOp`
    // (SIMDize.cpp) would have both shapes collide on one mangled name,
    // and whichever widened first would silently donate its declaration
    // (and its, now wrong, fourth-operand type) to the other -- producing
    // a call site whose actual argument type disagrees with its callee's
    // declared parameter type, which crashes `SelectionDAGBuilder`
    // (`getCopyToParts`'s "illegal type" assertion) rather than failing
    // any earlier, clearer diagnostic.
    // `ArgTys.size() > 3` guards `feme::createStageSubpassLoad`'s own
    // synthetic 3-argument shape (`StageOpsTest.cpp`'s only caller),
    // which predates `SubpassLoadPattern`'s (SPIRVToLLVMPatterns.cpp)
    // fourth operand and never supplies one.
    else if (Kind == StageOpKind::SubpassLoad && ArgTys.size() > 3) {
      Name.push_back('.');
      appendTypeSuffix(Name, ArgTys[3]);
      // A divergently indexed `subpassInput` array's `attachment_index`
      // (`ArgTys[0]`) is widened to a per-lane vector (SIMDize.cpp's
      // `widenStageOp`) independently of the other operands, so it needs
      // its own suffix too; the common scalar case keeps its old name.
      if (ArgTys[0]->isVectorTy()) {
        Name.append(".idx");
        appendTypeSuffix(Name, ArgTys[0]);
      }
    }
  }
  FunctionType *FTy = FunctionType::get(ResultTy, ArgTys, /*isVarArg=*/false);
  return M.getOrInsertFunction(Name, FTy);
}

static CallInst *createCall(IRBuilderBase &B, StageOpKind Kind, Type *ResultTy,
                            ArrayRef<Value *> Args, const Twine &Name = "") {
  Module *M = B.GetInsertBlock()->getModule();
  SmallVector<Type *, 8> ArgTys;
  for (Value *Arg : Args)
    ArgTys.push_back(Arg->getType());
  FunctionCallee Callee = getOrInsertStageOp(*M, Kind, ResultTy, ArgTys);
  return B.CreateCall(Callee, Args, Name);
}

CallInst *feme::createStageInputLoad(IRBuilderBase &B, Type *ResultTy,
                                     uint32_t ElementID, Value *Row,
                                     Value *Component, Value *Vertex,
                                     const Twine &Name) {
  Type *I32 = B.getInt32Ty();
  Value *Element = ConstantInt::get(I32, ElementID);
  return createCall(B, StageOpKind::InputLoad, ResultTy,
                    {Element, Row, Component, Vertex}, Name);
}

CallInst *feme::createStageOutputStore(IRBuilderBase &B, uint32_t ElementID,
                                       Value *Row, Value *Component, Value *Val,
                                       Value *Vertex) {
  Type *I32 = B.getInt32Ty();
  Value *Element = ConstantInt::get(I32, ElementID);
  return createCall(B, StageOpKind::OutputStore, B.getVoidTy(),
                    {Element, Row, Component, Val, Vertex});
}

CallInst *feme::createStageOutputLoad(IRBuilderBase &B, Type *ResultTy,
                                      uint32_t ElementID, Value *Row,
                                      Value *Component, Value *Vertex,
                                      const Twine &Name) {
  Type *I32 = B.getInt32Ty();
  Value *Element = ConstantInt::get(I32, ElementID);
  return createCall(B, StageOpKind::OutputLoad, ResultTy,
                    {Element, Row, Component, Vertex}, Name);
}

CallInst *feme::createStageDiscard(IRBuilderBase &B, Value *Condition) {
  return createCall(B, StageOpKind::Discard, B.getVoidTy(), {Condition});
}

CallInst *feme::createStageDemote(IRBuilderBase &B, Value *Condition) {
  return createCall(B, StageOpKind::Demote, B.getVoidTy(), {Condition});
}

CallInst *feme::createStageIsHelper(IRBuilderBase &B) {
  return createCall(B, StageOpKind::IsHelper, B.getInt1Ty(), {});
}

CallInst *feme::createStageDerivative(IRBuilderBase &B, StageOpKind Kind,
                                      Value *Val) {
  assert((Kind == StageOpKind::DerivativeXFine ||
          Kind == StageOpKind::DerivativeYFine ||
          Kind == StageOpKind::DerivativeXCoarse ||
          Kind == StageOpKind::DerivativeYCoarse) &&
         "not a derivative StageOpKind");
  return createCall(B, Kind, Val->getType(), {Val});
}

CallInst *feme::createStageQuadRead(IRBuilderBase &B, Value *Val,
                                    uint8_t Direction) {
  Value *Dir = ConstantInt::get(B.getInt8Ty(), Direction);
  return createCall(B, StageOpKind::QuadRead, Val->getType(), {Val, Dir});
}

CallInst *feme::createStageInterpolateAtCentroid(IRBuilderBase &B,
                                                 Type *ResultTy,
                                                 uint32_t ElementID,
                                                 Value *Row,
                                                 Value *Component) {
  Value *Element = ConstantInt::get(B.getInt32Ty(), ElementID);
  return createCall(B, StageOpKind::InterpolateAtCentroid, ResultTy,
                    {Element, Row, Component});
}

CallInst *feme::createStageInterpolateAtSample(IRBuilderBase &B, Type *ResultTy,
                                               uint32_t ElementID, Value *Row,
                                               Value *Component,
                                               Value *Sample) {
  Value *Element = ConstantInt::get(B.getInt32Ty(), ElementID);
  return createCall(B, StageOpKind::InterpolateAtSample, ResultTy,
                    {Element, Row, Component, Sample});
}

CallInst *feme::createStageInterpolateAtOffset(IRBuilderBase &B, Type *ResultTy,
                                               uint32_t ElementID, Value *Row,
                                               Value *Component, Value *OffsetX,
                                               Value *OffsetY) {
  Value *Element = ConstantInt::get(B.getInt32Ty(), ElementID);
  return createCall(B, StageOpKind::InterpolateAtOffset, ResultTy,
                    {Element, Row, Component, OffsetX, OffsetY});
}

CallInst *feme::createStageStreamEmit(IRBuilderBase &B, uint32_t Stream) {
  Value *StreamVal = ConstantInt::get(B.getInt32Ty(), Stream);
  return createCall(B, StageOpKind::StreamEmit, B.getVoidTy(), {StreamVal});
}

CallInst *feme::createStageStreamCut(IRBuilderBase &B, uint32_t Stream) {
  Value *StreamVal = ConstantInt::get(B.getInt32Ty(), Stream);
  return createCall(B, StageOpKind::StreamCut, B.getVoidTy(), {StreamVal});
}

CallInst *feme::createStageSubpassLoad(IRBuilderBase &B,
                                       uint32_t AttachmentIndex,
                                       uint32_t Component, Value *Sample,
                                       Type *ResultTy) {
  Value *IndexVal = ConstantInt::get(B.getInt32Ty(), AttachmentIndex);
  Value *ComponentVal = ConstantInt::get(B.getInt32Ty(), Component);
  Value *SampleVal = Sample ? Sample : ConstantInt::get(B.getInt32Ty(), 0);
  return createCall(B, StageOpKind::SubpassLoad,
                    ResultTy ? ResultTy : B.getFloatTy(),
                    {IndexVal, ComponentVal, SampleVal});
}

CallInst *feme::createStageTaskPayloadStore(IRBuilderBase &B, uint64_t Offset,
                                            Value *Val) {
  return createStageTaskPayloadStore(
      B, ConstantInt::get(B.getInt32Ty(), Offset), Val);
}

CallInst *feme::createStageTaskPayloadStore(IRBuilderBase &B, Value *Offset,
                                            Value *Val) {
  return createCall(B, StageOpKind::TaskPayloadStore, B.getVoidTy(),
                    {Offset, Val});
}

CallInst *feme::createStageTaskPayloadLoad(IRBuilderBase &B, Type *ResultTy,
                                           uint64_t Offset) {
  return createStageTaskPayloadLoad(
      B, ResultTy, ConstantInt::get(B.getInt32Ty(), Offset));
}

CallInst *feme::createStageTaskPayloadLoad(IRBuilderBase &B, Type *ResultTy,
                                           Value *Offset) {
  return createCall(B, StageOpKind::TaskPayloadLoad, ResultTy, {Offset});
}

CallInst *feme::createStageTaskPayloadAtomicRMW(IRBuilderBase &B,
                                                uint64_t Offset,
                                                AtomicRMWInst::BinOp Op,
                                                Value *Val) {
  return createStageTaskPayloadAtomicRMW(
      B, ConstantInt::get(B.getInt32Ty(), Offset), Op, Val);
}

CallInst *feme::createStageTaskPayloadAtomicRMW(IRBuilderBase &B,
                                                Value *Offset,
                                                AtomicRMWInst::BinOp Op,
                                                Value *Val) {
  Value *OpVal = ConstantInt::get(B.getInt32Ty(), static_cast<uint64_t>(Op));
  return createCall(B, StageOpKind::TaskPayloadAtomicRMW, Val->getType(),
                    {Offset, OpVal, Val});
}

CallInst *feme::createStageTaskPayloadAtomicCmpXchg(IRBuilderBase &B,
                                                    uint64_t Offset,
                                                    Value *Compare,
                                                    Value *NewVal) {
  return createStageTaskPayloadAtomicCmpXchg(
      B, ConstantInt::get(B.getInt32Ty(), Offset), Compare, NewVal);
}

CallInst *feme::createStageTaskPayloadAtomicCmpXchg(IRBuilderBase &B,
                                                    Value *Offset,
                                                    Value *Compare,
                                                    Value *NewVal) {
  return createCall(B, StageOpKind::TaskPayloadAtomicCmpXchg,
                    Compare->getType(), {Offset, Compare, NewVal});
}

CallInst *feme::createStageSetMeshOutputs(IRBuilderBase &B, Value *VertexCount,
                                          Value *PrimitiveCount) {
  return createCall(B, StageOpKind::SetMeshOutputs, B.getVoidTy(),
                    {VertexCount, PrimitiveCount});
}

CallInst *feme::createStageEmitMeshTasks(IRBuilderBase &B, Value *GroupCountX,
                                         Value *GroupCountY,
                                         Value *GroupCountZ) {
  return createCall(B, StageOpKind::EmitMeshTasks, B.getVoidTy(),
                    {GroupCountX, GroupCountY, GroupCountZ});
}

CallInst *feme::createStageTargetSamplePosition(IRBuilderBase &B, Value *Sample,
                                                unsigned Axis) {
  return createCall(B, StageOpKind::TargetSamplePosition, B.getFloatTy(),
                    {Sample, B.getInt32(Axis)});
}

CallInst *feme::createStageTargetSampleCount(IRBuilderBase &B) {
  return createCall(B, StageOpKind::TargetSampleCount, B.getInt32Ty(), {});
}

std::optional<uint64_t> feme::getStageOpConstantOperand(const CallInst &CI,
                                                        unsigned Idx) {
  if (Idx >= CI.arg_size())
    return std::nullopt;
  const auto *CInt = dyn_cast<ConstantInt>(CI.getArgOperand(Idx));
  if (!CInt)
    return std::nullopt;
  return CInt->getZExtValue();
}
