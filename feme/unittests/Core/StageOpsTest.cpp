//===- StageOpsTest.cpp - Tests for feme::StageOps -----------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Core/StageOps.h"

#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "gtest/gtest.h"

using namespace feme;
using namespace llvm;

namespace {

class StageOpsTest : public ::testing::Test {
protected:
  LLVMContext Ctx;
  std::unique_ptr<Module> M = std::make_unique<Module>("m", Ctx);
  Function *F =
      Function::Create(FunctionType::get(Type::getVoidTy(Ctx), false),
                       GlobalValue::ExternalLinkage, "entry", M.get());
  BasicBlock *BB = BasicBlock::Create(Ctx, "", F);
  IRBuilder<> B{BB};
};

TEST_F(StageOpsTest, InputLoadRoundTrips) {
  Type *I32 = B.getInt32Ty();
  Value *Row = ConstantInt::get(I32, 0);
  Value *Component = ConstantInt::get(I32, 1);
  Value *Vertex = ConstantInt::get(I32, 0);
  CallInst *CI =
      createStageInputLoad(B, B.getFloatTy(), 3, Row, Component, Vertex);
  ASSERT_TRUE(CI);
  EXPECT_EQ(CI->getType(), B.getFloatTy());
  EXPECT_EQ(CI->getCalledFunction()->getName(), "feme.stage.input.load.f32");

  StageOpKind Kind;
  ASSERT_TRUE(isStageOpCall(*CI, &Kind));
  EXPECT_EQ(Kind, StageOpKind::InputLoad);

  ASSERT_EQ(getStageOpConstantOperand(*CI, 0), 3u);
  ASSERT_EQ(getStageOpConstantOperand(*CI, 1), 0u);
  ASSERT_EQ(getStageOpConstantOperand(*CI, 2), 1u);
  B.CreateRetVoid();
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

TEST_F(StageOpsTest, DifferentOverloadsGetDistinctDeclarations) {
  Type *I32 = B.getInt32Ty();
  Value *Zero = ConstantInt::get(I32, 0);
  CallInst *FloatLoad =
      createStageInputLoad(B, B.getFloatTy(), 0, Zero, Zero, Zero);
  CallInst *IntLoad = createStageInputLoad(B, I32, 1, Zero, Zero, Zero);
  EXPECT_NE(FloatLoad->getCalledFunction(), IntLoad->getCalledFunction());
  EXPECT_EQ(IntLoad->getCalledFunction()->getName(),
            "feme.stage.input.load.i32");
}

TEST_F(StageOpsTest, OutputStoreIsVoidAndOverloadedOnValue) {
  Type *I32 = B.getInt32Ty();
  Value *Zero = ConstantInt::get(I32, 0);
  Value *Val = ConstantFP::get(B.getFloatTy(), 1.0);
  CallInst *CI = createStageOutputStore(B, 2, Zero, Zero, Val, Zero);
  EXPECT_TRUE(CI->getType()->isVoidTy());
  EXPECT_EQ(CI->getCalledFunction()->getName(), "feme.stage.output.store.f32");
  ASSERT_EQ(getStageOpConstantOperand(*CI, 0), 2u);
}

TEST_F(StageOpsTest, DiscardAndDemoteAreNotOverloaded) {
  Value *Cond = B.getInt1(true);
  CallInst *Discard = createStageDiscard(B, Cond);
  CallInst *Demote = createStageDemote(B, Cond);
  EXPECT_EQ(Discard->getCalledFunction()->getName(), "feme.stage.discard");
  EXPECT_EQ(Demote->getCalledFunction()->getName(), "feme.stage.demote");

  StageOpKind Kind;
  ASSERT_TRUE(isStageOpCall(*Discard, &Kind));
  EXPECT_EQ(Kind, StageOpKind::Discard);
  ASSERT_TRUE(isStageOpCall(*Demote, &Kind));
  EXPECT_EQ(Kind, StageOpKind::Demote);
}

TEST_F(StageOpsTest, IsHelperTakesNoOperands) {
  CallInst *CI = createStageIsHelper(B);
  EXPECT_EQ(CI->arg_size(), 0u);
  EXPECT_TRUE(CI->getType()->isIntegerTy(1));
  EXPECT_EQ(CI->getCalledFunction()->getName(), "feme.stage.is_helper");
}

TEST_F(StageOpsTest, DerivativesPreserveKindAndType) {
  Value *Val = ConstantFP::get(B.getFloatTy(), 1.0);
  CallInst *DdxFine =
      createStageDerivative(B, StageOpKind::DerivativeXFine, Val);
  EXPECT_EQ(DdxFine->getCalledFunction()->getName(),
            "feme.stage.derivative.x.fine.f32");
  StageOpKind Kind;
  ASSERT_TRUE(isStageOpCall(*DdxFine, &Kind));
  EXPECT_EQ(Kind, StageOpKind::DerivativeXFine);
}

TEST_F(StageOpsTest, QuadReadCarriesDirection) {
  Value *Val = ConstantInt::get(B.getInt32Ty(), 7);
  CallInst *CI = createStageQuadRead(B, Val, /*Direction=*/2);
  EXPECT_EQ(CI->getCalledFunction()->getName(), "feme.stage.quad.read.i32");
  ASSERT_EQ(getStageOpConstantOperand(*CI, 1), 2u);
}

TEST_F(StageOpsTest, InterpolateAtVariants) {
  Type *I32 = B.getInt32Ty();
  Value *Zero = ConstantInt::get(I32, 0);
  CallInst *Centroid =
      createStageInterpolateAtCentroid(B, B.getFloatTy(), 4, Zero, Zero);
  CallInst *Sample =
      createStageInterpolateAtSample(B, B.getFloatTy(), 4, Zero, Zero, Zero);
  CallInst *Offset = createStageInterpolateAtOffset(B, B.getFloatTy(), 4, Zero,
                                                    Zero, Zero, Zero);
  EXPECT_EQ(Centroid->getCalledFunction()->getName(),
            "feme.stage.interpolate.at.centroid.f32");
  EXPECT_EQ(Sample->getCalledFunction()->getName(),
            "feme.stage.interpolate.at.sample.f32");
  EXPECT_EQ(Offset->getCalledFunction()->getName(),
            "feme.stage.interpolate.at.offset.f32");
  EXPECT_EQ(Centroid->arg_size(), 3u);
  EXPECT_EQ(Sample->arg_size(), 4u);
  EXPECT_EQ(Offset->arg_size(), 5u);
}

TEST_F(StageOpsTest, StreamEmitAndCutCarryStreamIndex) {
  CallInst *Emit = createStageStreamEmit(B, /*Stream=*/1);
  CallInst *Cut = createStageStreamCut(B, /*Stream=*/1);
  EXPECT_EQ(Emit->getCalledFunction()->getName(), "feme.stage.stream.emit");
  EXPECT_EQ(Cut->getCalledFunction()->getName(), "feme.stage.stream.cut");
  EXPECT_FALSE(isStageOpKindOverloaded(StageOpKind::StreamEmit));
  ASSERT_EQ(getStageOpConstantOperand(*Emit, 0), 1u);
  ASSERT_EQ(getStageOpConstantOperand(*Cut, 0), 1u);
  StageOpKind Kind;
  ASSERT_TRUE(isStageOpCall(*Emit, &Kind));
  EXPECT_EQ(Kind, StageOpKind::StreamEmit);
}

TEST_F(StageOpsTest, SubpassLoadCarriesAttachmentIndexAndComponent) {
  CallInst *CI = createStageSubpassLoad(B, /*AttachmentIndex=*/2,
                                        /*Component=*/1);
  EXPECT_EQ(CI->getCalledFunction()->getName(), "feme.stage.subpass.load.f32");
  // Marked overloaded purely to give SIMDizePass's widened `<W x f32>` form
  // its own distinct symbol from this scalar declaration -- see
  // StageOpKind::SubpassLoad's comment -- not because a real call ever
  // varies its result type.
  EXPECT_TRUE(isStageOpKindOverloaded(StageOpKind::SubpassLoad));
  EXPECT_TRUE(CI->getType()->isFloatTy());
  ASSERT_EQ(getStageOpConstantOperand(*CI, 0), 2u);
  ASSERT_EQ(getStageOpConstantOperand(*CI, 1), 1u);
  // Roadmap F8c: an absent `Sample` argument defaults to a constant 0, so
  // single-sample callers that predate this operand see the same behavior
  // as before.
  ASSERT_EQ(getStageOpConstantOperand(*CI, 2), 0u);
  StageOpKind Kind;
  ASSERT_TRUE(isStageOpCall(*CI, &Kind));
  EXPECT_EQ(Kind, StageOpKind::SubpassLoad);
}

TEST_F(StageOpsTest, SubpassLoadCarriesExplicitSample) {
  Value *Sample = ConstantInt::get(Type::getInt32Ty(Ctx), 3);
  CallInst *CI = createStageSubpassLoad(B, /*AttachmentIndex=*/0,
                                        /*Component=*/2, Sample);
  ASSERT_EQ(getStageOpConstantOperand(*CI, 2), 3u);
}

// Roadmap L179: an `isubpassInput`/`usubpassInput` attachment reads back an
// `i32`, not `SubpassLoad`'s default `f32` -- both must round-trip through
// `isStageOpCall`/`getCalledFunction` distinctly, mirroring every other
// overloaded `feme.stage.*` op's own per-type mangled name.
TEST_F(StageOpsTest, SubpassLoadCanReadIntegerFormatAttachment) {
  CallInst *CI = createStageSubpassLoad(B, /*AttachmentIndex=*/1,
                                        /*Component=*/0, /*Sample=*/nullptr,
                                        B.getInt32Ty());
  EXPECT_EQ(CI->getCalledFunction()->getName(), "feme.stage.subpass.load.i32");
  EXPECT_TRUE(CI->getType()->isIntegerTy(32));
  ASSERT_EQ(getStageOpConstantOperand(*CI, 0), 1u);
  StageOpKind Kind;
  ASSERT_TRUE(isStageOpCall(*CI, &Kind));
  EXPECT_EQ(Kind, StageOpKind::SubpassLoad);
}

/// (ENV6(b)(1)) `SubpassLoad`'s own fourth operand (added for
/// `SPIRVResourceLowering.cpp`'s `getOrInsertResolvedSubpassLoadFunc`
/// resolution, threaded by `SPIRVToLLVMPatterns.cpp`'s
/// `SubpassLoadPattern`) varies independently of the `ResultTy`-based
/// overload suffix above: a resolved image-heap-index read's fourth
/// operand is a scalar `i32`, while a still-unresolved direct (no-index)
/// depth/stencil read's is a `target("spirv.Image", ...)` handle
/// `collectHandles` never finds a real use to resolve against. Before this
/// test's fix, both shapes shared one mangled name whenever `ResultTy`
/// happened to match (e.g. both widening to `<W x i32>` for an
/// `isubpassInput`/`usubpassInput` direct stencil read), so
/// `getOrInsertFunction` silently reused whichever declaration widened
/// first -- producing a call site whose actual argument type disagreed
/// with its callee's declared parameter type. That reached
/// `SelectionDAGBuilder` unflagged by the IR verifier and crashed there
/// (`getCopyToParts`'s "illegal type" assertion) rather than failing any
/// earlier, clearer diagnostic; this test instead asserts the two shapes
/// always get distinct declarations.
TEST_F(StageOpsTest, SubpassLoadFourthOperandTypeIsMangledIndependently) {
  Value *IndexOperand = ConstantInt::get(B.getInt32Ty(), 0);
  Value *ComponentOperand = ConstantInt::get(B.getInt32Ty(), 0);
  Value *SampleOperand = ConstantInt::get(B.getInt32Ty(), 0);
  Value *ResolvedHeapIndex = ConstantInt::get(B.getInt32Ty(), 0);
  Type *HandleTy = TargetExtType::get(Ctx, "spirv.Image", B.getInt32Ty(),
                                      {6, 0, 0, 0, 2, 0});
  Value *UnresolvedHandle = PoisonValue::get(HandleTy);

  FunctionCallee ResolvedCallee = getOrInsertStageOp(
      *M, StageOpKind::SubpassLoad, B.getInt32Ty(),
      {IndexOperand->getType(), ComponentOperand->getType(),
       SampleOperand->getType(), ResolvedHeapIndex->getType()});
  FunctionCallee UnresolvedCallee = getOrInsertStageOp(
      *M, StageOpKind::SubpassLoad, B.getInt32Ty(),
      {IndexOperand->getType(), ComponentOperand->getType(),
       SampleOperand->getType(), UnresolvedHandle->getType()});

  EXPECT_NE(ResolvedCallee.getCallee(), UnresolvedCallee.getCallee());
  EXPECT_EQ(ResolvedCallee.getCallee()->getName(),
            "feme.stage.subpass.load.i32.i32");
  EXPECT_EQ(UnresolvedCallee.getCallee()->getName(),
            "feme.stage.subpass.load.i32.handle");
}

/// A divergently indexed `subpassInput` array (`descriptorIndexing`'s
/// `shaderInputAttachmentArrayNonUniformIndexing`) widens only
/// `attachment_index` (operand 0) to a per-lane vector when the resolved
/// image-heap index (operand 3) happens to stay wave-uniform. Neither the
/// result type nor operand 3 then distinguishes the two shapes, so operand
/// 0's own type must be mangled too -- but only when it is a vector, so the
/// common scalar case keeps its existing name.
TEST_F(StageOpsTest, SubpassLoadVectorAttachmentIndexIsMangledIndependently) {
  Type *I32 = B.getInt32Ty();
  Type *V4I32 = FixedVectorType::get(I32, 4);
  Type *V4F32 = FixedVectorType::get(B.getFloatTy(), 4);

  FunctionCallee ScalarIndex = getOrInsertStageOp(
      *M, StageOpKind::SubpassLoad, V4F32, {I32, I32, V4I32, I32});
  FunctionCallee VectorIndex = getOrInsertStageOp(
      *M, StageOpKind::SubpassLoad, V4F32, {V4I32, I32, V4I32, I32});

  EXPECT_NE(ScalarIndex.getCallee(), VectorIndex.getCallee());
  EXPECT_EQ(ScalarIndex.getCallee()->getName(),
            "feme.stage.subpass.load.v4f32.i32");
  EXPECT_EQ(VectorIndex.getCallee()->getName(),
            "feme.stage.subpass.load.v4f32.i32.idxv4i32");
}
/// (Roadmap H6i) `TaskPayloadStore` is overloaded on its `value` operand --
/// the second argument, unlike `OutputStore`'s fourth -- and its first
/// (`offset`) operand round-trips as an ordinary constant `i32`.
TEST_F(StageOpsTest, TaskPayloadStoreIsVoidAndOverloadedOnValue) {
  Value *Val = ConstantInt::get(B.getInt32Ty(), 42);
  CallInst *CI = createStageTaskPayloadStore(B, /*Offset=*/8, Val);
  EXPECT_TRUE(CI->getType()->isVoidTy());
  EXPECT_EQ(CI->getCalledFunction()->getName(),
            "feme.stage.task.payload.store.i32");
  ASSERT_EQ(getStageOpConstantOperand(*CI, 0), 8u);
  EXPECT_EQ(CI->getArgOperand(1), Val);

  StageOpKind Kind;
  ASSERT_TRUE(isStageOpCall(*CI, &Kind));
  EXPECT_EQ(Kind, StageOpKind::TaskPayloadStore);
}

/// (Roadmap L30) `TaskPayloadLoad` is overloaded on its own *result*, not a
/// `value` operand -- the default `getOrInsertStageOp` overload-suffix path,
/// unlike `TaskPayloadStore`'s special-cased one -- and its `offset`
/// operand round-trips as an ordinary constant `i32` exactly like
/// `TaskPayloadStore`'s own. (Roadmap L49) The callee name also carries an
/// extra, independent `.i32` suffix for `offset`'s own type -- unconditional
/// even for this ordinary constant-offset case, since a widened
/// `TaskPayloadLoad` call's `offset` can independently become a vector
/// (see `SIMDizeTest`'s own dynamic-offset coverage) while its result stays
/// whatever type it already was, so the two dimensions must always be
/// mangled independently to avoid a same-name/different-`FunctionType`
/// collision once both can vary.
TEST_F(StageOpsTest, TaskPayloadLoadIsOverloadedOnResult) {
  CallInst *CI = createStageTaskPayloadLoad(B, B.getFloatTy(), /*Offset=*/12);
  EXPECT_TRUE(CI->getType()->isFloatTy());
  EXPECT_EQ(CI->getCalledFunction()->getName(),
            "feme.stage.task.payload.load.f32.i32");
  ASSERT_EQ(getStageOpConstantOperand(*CI, 0), 12u);

  StageOpKind Kind;
  ASSERT_TRUE(isStageOpCall(*CI, &Kind));
  EXPECT_EQ(Kind, StageOpKind::TaskPayloadLoad);
}

/// (Roadmap H6c-a-a-i) `SetMeshOutputs` is not overloaded (both operands
/// are always `i32`, unlike `TaskPayloadStore`'s `value`), so its callee
/// name carries no type-mangling suffix.
TEST_F(StageOpsTest, SetMeshOutputsIsVoidAndNotOverloaded) {
  Value *VertexCount = ConstantInt::get(B.getInt32Ty(), 3);
  Value *PrimitiveCount = ConstantInt::get(B.getInt32Ty(), 1);
  CallInst *CI = createStageSetMeshOutputs(B, VertexCount, PrimitiveCount);
  EXPECT_TRUE(CI->getType()->isVoidTy());
  EXPECT_EQ(CI->getCalledFunction()->getName(), "feme.stage.set_mesh_outputs");
  EXPECT_EQ(CI->getArgOperand(0), VertexCount);
  EXPECT_EQ(CI->getArgOperand(1), PrimitiveCount);

  StageOpKind Kind;
  ASSERT_TRUE(isStageOpCall(*CI, &Kind));
  EXPECT_EQ(Kind, StageOpKind::SetMeshOutputs);
}

/// (Roadmap H6s) `EmitMeshTasks` mirrors `SetMeshOutputs` exactly: all
/// three operands are always `i32`, so its callee name likewise carries no
/// type-mangling suffix.
TEST_F(StageOpsTest, EmitMeshTasksIsVoidAndNotOverloaded) {
  Value *GroupCountX = ConstantInt::get(B.getInt32Ty(), 4);
  Value *GroupCountY = ConstantInt::get(B.getInt32Ty(), 5);
  Value *GroupCountZ = ConstantInt::get(B.getInt32Ty(), 6);
  CallInst *CI =
      createStageEmitMeshTasks(B, GroupCountX, GroupCountY, GroupCountZ);
  EXPECT_TRUE(CI->getType()->isVoidTy());
  EXPECT_EQ(CI->getCalledFunction()->getName(), "feme.stage.emit_mesh_tasks");
  EXPECT_EQ(CI->getArgOperand(0), GroupCountX);
  EXPECT_EQ(CI->getArgOperand(1), GroupCountY);
  EXPECT_EQ(CI->getArgOperand(2), GroupCountZ);

  StageOpKind Kind;
  ASSERT_TRUE(isStageOpCall(*CI, &Kind));
  EXPECT_EQ(Kind, StageOpKind::EmitMeshTasks);
}

TEST_F(StageOpsTest, NonStageOpCallIsRejected) {
  FunctionCallee Callee =
      M->getOrInsertFunction("not.a.stage.op", B.getVoidTy());
  CallInst *CI = B.CreateCall(Callee, {});
  EXPECT_FALSE(isStageOpCall(*CI));
}

TEST_F(StageOpsTest, NonConstantOperandIsRejected) {
  // Re-declare an entry point with one argument, to get a non-constant
  // value to probe (the fixture's `entry` is a no-argument `void()`).
  FunctionType *FTy =
      FunctionType::get(B.getInt32Ty(), {B.getInt32Ty()}, false);
  Function *F2 =
      Function::Create(FTy, GlobalValue::ExternalLinkage, "f2", M.get());
  Value *Arg = F2->getArg(0);
  Value *Zero = ConstantInt::get(B.getInt32Ty(), 0);
  CallInst *CI = createStageInputLoad(B, B.getFloatTy(), 0, Arg, Zero, Zero);
  EXPECT_FALSE(getStageOpConstantOperand(*CI, 1).has_value());
}

} // namespace
