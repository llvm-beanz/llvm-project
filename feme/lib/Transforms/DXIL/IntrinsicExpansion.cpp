//===- IntrinsicExpansion.cpp - Expand llvm.dx.* math intrinsics ---------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Transforms/DXIL/IntrinsicExpansion.h"

#include "llvm/ADT/FloatingPointMode.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/IntrinsicsDirectX.h"
#include "llvm/IR/Module.h"

using namespace llvm;
using namespace feme::dxil;

namespace {

/// Builds the dot product of the two \p N-component vectors DXIL's `Dot2`..
/// `Dot4` ops pass as 2*N interleaved scalar operands (all of a, then all of
/// b), as a chain of `llvm.fmuladd` calls so the expansion keeps the
/// intrinsic's own fused-multiply-add semantics.
Value *expandDot(IRBuilder<> &Builder, CallInst &CI, unsigned N) {
  if (CI.arg_size() != 2 * N)
    return nullptr;
  Type *Ty = CI.getType();
  Function *FMulAdd =
      Intrinsic::getOrInsertDeclaration(CI.getModule(), Intrinsic::fmuladd, Ty);

  Value *Result = Builder.CreateFMul(CI.getArgOperand(0), CI.getArgOperand(N));
  for (unsigned I = 1; I != N; ++I)
    Result = Builder.CreateCall(
        FMulAdd, {CI.getArgOperand(I), CI.getArgOperand(N + I), Result});
  return Result;
}

/// Builds the dot product of `llvm.dx.fdot`'s two vector operands (SM6.9's
/// unified, arity-agnostic replacement for `Dot2`..`Dot4`, see the `FDot`
/// comment in OpRaising.cpp) as a chain of `llvm.fmuladd` calls over each
/// lane, the same way `expandDot` does for its interleaved-scalar-operand
/// predecessors. Returns nullptr if \p CI's first operand isn't a fixed
/// vector, which is the only shape `int_dx_fdot` is ever raised with.
Value *expandFDot(IRBuilder<> &Builder, CallInst &CI) {
  Value *A = CI.getArgOperand(0);
  Value *B = CI.getArgOperand(1);
  auto *VecTy = dyn_cast<FixedVectorType>(A->getType());
  if (!VecTy)
    return nullptr;

  unsigned N = VecTy->getNumElements();
  Type *ElemTy = VecTy->getElementType();
  Function *FMulAdd = Intrinsic::getOrInsertDeclaration(
      CI.getModule(), Intrinsic::fmuladd, ElemTy);

  Value *A0 = Builder.CreateExtractElement(A, uint64_t(0));
  Value *B0 = Builder.CreateExtractElement(B, uint64_t(0));
  Value *Result = Builder.CreateFMul(A0, B0);
  for (unsigned I = 1; I != N; ++I) {
    Value *Ai = Builder.CreateExtractElement(A, I);
    Value *Bi = Builder.CreateExtractElement(B, I);
    Result = Builder.CreateCall(FMulAdd, {Ai, Bi, Result});
  }
  return Result;
}

/// Returns the expansion of \p CI, a call to the `llvm.dx.*` intrinsic \p ID,
/// or nullptr if this pass has no context-free definition for it.
Value *expandCall(IRBuilder<> &Builder, CallInst &CI, Intrinsic::ID ID) {
  Type *Ty = CI.getType();
  Module &M = *CI.getModule();

  switch (ID) {
  case Intrinsic::dx_frac: {
    // HLSL's frac() is the *floor*-relative fractional part, so it is
    // positive for negative inputs too -- unlike `llvm.trunc`-based
    // truncation towards zero.
    Function *Floor =
        Intrinsic::getOrInsertDeclaration(&M, Intrinsic::floor, Ty);
    Value *Whole = Builder.CreateCall(Floor, {CI.getArgOperand(0)});
    return Builder.CreateFSub(CI.getArgOperand(0), Whole);
  }
  case Intrinsic::dx_saturate: {
    // saturate(x) == clamp(x, 0, 1). `maxnum`/`minnum` (rather than
    // `fcmp`+`select`) match DXIL's own NaN behaviour: saturate(NaN) is 0.
    Function *MaxNum =
        Intrinsic::getOrInsertDeclaration(&M, Intrinsic::maxnum, Ty);
    Function *MinNum =
        Intrinsic::getOrInsertDeclaration(&M, Intrinsic::minnum, Ty);
    Value *Low = Builder.CreateCall(
        MaxNum, {CI.getArgOperand(0), ConstantFP::get(Ty, 0.0)});
    return Builder.CreateCall(MinNum, {Low, ConstantFP::get(Ty, 1.0)});
  }
  case Intrinsic::dx_rsqrt: {
    Function *Sqrt = Intrinsic::getOrInsertDeclaration(&M, Intrinsic::sqrt, Ty);
    Value *Root = Builder.CreateCall(Sqrt, {CI.getArgOperand(0)});
    return Builder.CreateFDiv(ConstantFP::get(Ty, 1.0), Root);
  }
  case Intrinsic::dx_imad:
  case Intrinsic::dx_umad: {
    // Signed and unsigned multiply-add differ only in the overflow flags
    // DXIL's own ops carry, which plain `mul`/`add` do not claim at all.
    Value *Product =
        Builder.CreateMul(CI.getArgOperand(0), CI.getArgOperand(1));
    return Builder.CreateAdd(Product, CI.getArgOperand(2));
  }
  case Intrinsic::dx_imul:
  case Intrinsic::dx_umul: {
    Value *A = CI.getArgOperand(0);
    Value *B = CI.getArgOperand(1);
    Type *WordTy = A->getType();
    if (!WordTy->isIntegerTy(32))
      return nullptr;
    Type *WideTy = Builder.getInt64Ty();
    bool Signed = ID == Intrinsic::dx_imul;
    Value *WideA = Builder.CreateIntCast(A, WideTy, Signed);
    Value *WideB = Builder.CreateIntCast(B, WideTy, Signed);
    Value *Product = Builder.CreateMul(WideA, WideB);
    Value *Hi = Builder.CreateTrunc(Builder.CreateLShr(Product, 32), WordTy);
    Value *Lo = Builder.CreateTrunc(Product, WordTy);
    // DXIL orders the high half first.
    Value *Result = Builder.CreateInsertValue(PoisonValue::get(Ty), Hi, 0);
    return Builder.CreateInsertValue(Result, Lo, 1);
  }
  case Intrinsic::dx_dot2:
    return expandDot(Builder, CI, 2);
  case Intrinsic::dx_dot3:
    return expandDot(Builder, CI, 3);
  case Intrinsic::dx_dot4:
    return expandDot(Builder, CI, 4);
  case Intrinsic::dx_fdot:
    return expandFDot(Builder, CI);
  case Intrinsic::dx_dot2add: {
    // acc + ax*bx + ay*by, with the half operands widened to the float
    // accumulator's precision first.
    if (CI.arg_size() != 5)
      return nullptr;
    auto Wide = [&](unsigned I) {
      return Builder.CreateFPExt(CI.getArgOperand(I), Ty);
    };
    Function *FMulAdd =
        Intrinsic::getOrInsertDeclaration(&M, Intrinsic::fmuladd, Ty);
    Value *Result =
        Builder.CreateCall(FMulAdd, {Wide(1), Wide(3), CI.getArgOperand(0)});
    return Builder.CreateCall(FMulAdd, {Wide(2), Wide(4), Result});
  }
  case Intrinsic::dx_dot4add_i8packed:
  case Intrinsic::dx_dot4add_u8packed: {
    // acc + sum of the four byte-wise products, each byte sign- or
    // zero-extended to 32 bits.
    bool Signed = ID == Intrinsic::dx_dot4add_i8packed;
    Value *Result = CI.getArgOperand(0);
    for (unsigned I = 0; I != 4; ++I) {
      auto Byte = [&](Value *Packed) {
        Value *B = Builder.CreateTrunc(
            Builder.CreateLShr(Packed, Builder.getInt32(8 * I)),
            Builder.getInt8Ty());
        return Builder.CreateIntCast(B, Ty, Signed);
      };
      Result = Builder.CreateAdd(Result,
                                 Builder.CreateMul(Byte(CI.getArgOperand(1)),
                                                   Byte(CI.getArgOperand(2))));
    }
    return Result;
  }
  case Intrinsic::dx_firstbituhigh:
  case Intrinsic::dx_firstbitshigh:
  case Intrinsic::dx_firstbitlow: {
    // DXIL's FirstbitHi/FirstbitSHi count from the most significant bit
    // (the HLSL front end subtracts from the width itself), FirstbitLo from
    // the least significant; all return -1 when no bit qualifies.
    Value *X = CI.getArgOperand(0);
    Type *XTy = X->getType();
    if (ID == Intrinsic::dx_firstbitshigh)
      X = Builder.CreateSelect(
          Builder.CreateICmpSLT(X, Constant::getNullValue(XTy)),
          Builder.CreateNot(X), X);
    Intrinsic::ID CountID =
        ID == Intrinsic::dx_firstbitlow ? Intrinsic::cttz : Intrinsic::ctlz;
    Function *Count = Intrinsic::getOrInsertDeclaration(&M, CountID, XTy);
    Value *Bits = Builder.CreateZExtOrTrunc(
        Builder.CreateCall(Count, {X, Builder.getTrue()}), Ty);
    return Builder.CreateSelect(
        Builder.CreateICmpEQ(X, Constant::getNullValue(XTy)),
        Constant::getAllOnesValue(Ty), Bits);
  }
  case Intrinsic::dx_legacyf32tof16: {
    if (!CI.getArgOperand(0)->getType()->isFloatTy() || !Ty->isIntegerTy(32))
      return nullptr;
    Value *Half =
        Builder.CreateFPTrunc(CI.getArgOperand(0), Builder.getHalfTy());
    return Builder.CreateZExt(Builder.CreateBitCast(Half, Builder.getInt16Ty()),
                              Ty);
  }
  case Intrinsic::dx_legacyf16tof32: {
    if (!CI.getArgOperand(0)->getType()->isIntegerTy(32) || !Ty->isFloatTy())
      return nullptr;
    Value *Bits =
        Builder.CreateTrunc(CI.getArgOperand(0), Builder.getInt16Ty());
    return Builder.CreateFPExt(Builder.CreateBitCast(Bits, Builder.getHalfTy()),
                               Ty);
  }
  case Intrinsic::dx_isinf:
  case Intrinsic::dx_isnan: {
    Function *IsFPClass = Intrinsic::getOrInsertDeclaration(
        &M, Intrinsic::is_fpclass, {CI.getArgOperand(0)->getType()});
    FPClassTest Mask = ID == Intrinsic::dx_isinf ? fcInf : fcNan;
    return Builder.CreateCall(IsFPClass,
                              {CI.getArgOperand(0), Builder.getInt32(Mask)});
  }
  // Doubles are little-endian: the low word comes first.
  case Intrinsic::dx_asdouble: {
    if (!Ty->getScalarType()->isDoubleTy())
      return nullptr;
    Type *I64Ty = Ty->getWithNewType(Builder.getInt64Ty());
    Value *Lo = Builder.CreateZExt(CI.getArgOperand(0), I64Ty);
    Value *Hi = Builder.CreateZExt(CI.getArgOperand(1), I64Ty);
    Value *Bits = Builder.CreateOr(
        Lo, Builder.CreateShl(Hi, ConstantInt::get(I64Ty, 32)));
    return Builder.CreateBitCast(Bits, Ty);
  }
  case Intrinsic::dx_splitdouble: {
    Value *X = CI.getArgOperand(0);
    auto *STy = dyn_cast<StructType>(Ty);
    if (!X->getType()->getScalarType()->isDoubleTy() || !STy ||
        STy->getNumElements() != 2)
      return nullptr;
    Type *I64Ty = X->getType()->getWithNewType(Builder.getInt64Ty());
    Type *PartTy = STy->getElementType(0);
    Value *Bits = Builder.CreateBitCast(X, I64Ty);
    Value *Lo = Builder.CreateTrunc(Bits, PartTy);
    Value *Hi = Builder.CreateTrunc(
        Builder.CreateLShr(Bits, ConstantInt::get(I64Ty, 32)), PartTy);
    Value *Pair = Builder.CreateInsertValue(PoisonValue::get(STy), Lo, 0);
    return Builder.CreateInsertValue(Pair, Hi, 1);
  }
  default:
    return nullptr;
  }
}

} // namespace

PreservedAnalyses IntrinsicExpansionPass::run(Module &M,
                                              ModuleAnalysisManager &) {
  bool Changed = false;
  for (Function &F : llvm::make_early_inc_range(M.functions())) {
    Intrinsic::ID ID = F.getIntrinsicID();
    if (ID == Intrinsic::not_intrinsic)
      continue;

    for (User *U : llvm::make_early_inc_range(F.users())) {
      auto *CI = dyn_cast<CallInst>(U);
      if (!CI || CI->getCalledFunction() != &F)
        continue;

      IRBuilder<> Builder(CI);
      if (isa<FPMathOperator>(CI))
        Builder.setFastMathFlags(CI->getFastMathFlags());
      Value *Expansion = expandCall(Builder, *CI, ID);
      if (!Expansion)
        continue;

      Expansion->takeName(CI);
      CI->replaceAllUsesWith(Expansion);
      CI->eraseFromParent();
      Changed = true;
    }

    if (F.use_empty() && F.isDeclaration())
      F.eraseFromParent();
  }

  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}
