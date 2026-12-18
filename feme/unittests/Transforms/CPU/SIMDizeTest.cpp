//===- SIMDizeTest.cpp - Tests for SIMDizePass ----------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Transforms/CPU/SIMDize.h"

#include "feme/Transforms/CPU/BuiltinCalls.h"
#include "feme/Transforms/CPU/Linearize.h"
#include "feme/Transforms/CPU/ResourceCalls.h"
#include "llvm/AsmParser/Parser.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/DiagnosticInfo.h"
#include "llvm/IR/DiagnosticPrinter.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/IntrinsicsSPIRV.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PassManager.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"

using namespace feme::cpu;
using namespace llvm;

namespace {

std::unique_ptr<Module> parseIR(LLVMContext &Ctx, StringRef Assembly) {
  SMDiagnostic Err;
  std::unique_ptr<Module> M = parseAssemblyString(Assembly, Err, Ctx);
  if (!M)
    Err.print("SIMDizeTest", errs());
  return M;
}

void runPass(Module &M, unsigned WaveSize = 4) {
  ModuleAnalysisManager MAM;
  SIMDizePass(WaveSize).run(M, MAM);
}

TEST(SIMDizeTest, AppendsWaveBodyInterfaceParams) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      ret void
    }
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  std::optional<WaveBodyEnv> Env = getWaveBodyEnv(*F);
  ASSERT_TRUE(Env);
  EXPECT_TRUE(Env->GroupIDX);
  EXPECT_TRUE(Env->GroupIDY);
  EXPECT_TRUE(Env->GroupIDZ);
  EXPECT_TRUE(Env->WaveIndex);
  EXPECT_TRUE(Env->EntryMask);
  EXPECT_TRUE(Env->GroupShared);
  EXPECT_EQ(cast<FixedVectorType>(Env->EntryMask->getType())->getNumElements(),
            4u);
}

TEST(SIMDizeTest, WidensDivergentThreadId) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %doubled = mul i32 %tid, 2
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  bool FoundBuiltinCall = false;
  bool FoundWideMul = false;
  for (Instruction &I : instructions(F)) {
    if (auto *CI = dyn_cast<CallInst>(&I)) {
      if (std::optional<MatchedBuiltinCall> Matched = matchBuiltinCall(*CI)) {
        FoundBuiltinCall = true;
        EXPECT_EQ(Matched->Kind, BuiltinCallKind::ThreadId);
        EXPECT_EQ(Matched->WaveSize, 4u);
      }
    }
    if (auto *BO = dyn_cast<BinaryOperator>(&I))
      if (BO->getOpcode() == Instruction::Mul && BO->getType()->isVectorTy())
        FoundWideMul = true;
  }
  EXPECT_TRUE(FoundBuiltinCall);
  EXPECT_TRUE(FoundWideMul);
}

TEST(SIMDizeTest, LeavesUniformFunctionUnchanged) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(i32 %v) #0 {
      %r = add i32 %v, 1
      ret void
    }

    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  for (Instruction &I : instructions(F))
    if (auto *BO = dyn_cast<BinaryOperator>(&I))
      EXPECT_FALSE(BO->getType()->isVectorTy());
}

TEST(SIMDizeTest, ScalarizesNonUniformBufferDimensions) {
  LLVMContext Ctx;
  auto M = parseIR(Ctx, R"(
    define void @main(ptr %heap, i32 %count) #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %active = icmp ult i32 %tid, 3
      %prefix = zext i32 %tid to i64
      %typed = call i32 @feme.cpu.resource.getdimensions.typed.i32(
          ptr %heap, i32 %count, i32 %tid, i1 %active)
      %raw = call i32 @feme.cpu.resource.getdimensions.raw.i32(
          ptr %heap, i32 %count, i32 0, i64 12, i64 %prefix, i1 %active)
      %masked = call i32 @feme.cpu.resource.getdimensions.typed.i32(
          ptr %heap, i32 %count, i32 %tid, i1 false)
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare i32 @feme.cpu.resource.getdimensions.typed.i32(ptr, i32, i32, i1)
    declare i32 @feme.cpu.resource.getdimensions.raw.i32(ptr, i32, i32, i64, i64, i1)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);
  ASSERT_FALSE(verifyModule(*M, &errs()));
  auto *F = M->getFunction("main");
  ASSERT_TRUE(F);
  auto Env = getWaveBodyEnv(*F);
  ASSERT_TRUE(Env);
  unsigned Typed = 0, Raw = 0, Masked = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    if (!CI)
      continue;
    auto Matched = matchResourceCall(*CI);
    if (!Matched)
      continue;
    auto *Mask = dyn_cast<ExtractElementInst>(Matched->Mask);
    ASSERT_TRUE(Mask);
    auto *Combined = dyn_cast<BinaryOperator>(Mask->getVectorOperand());
    ASSERT_TRUE(Combined);
    EXPECT_EQ(Combined->getOpcode(), Instruction::And);
    EXPECT_EQ(Combined->getOperand(0), Env->EntryMask);
    if (Matched->Kind == ResourceCallKind::GetDimensionsRaw) {
      ++Raw;
      EXPECT_EQ(cast<ConstantInt>(Matched->Offset)->getZExtValue(), 12u);
      EXPECT_TRUE(isa<ExtractElementInst>(Matched->PrefixOffset));
    } else {
      ++Typed;
      EXPECT_EQ(Matched->Offset, nullptr);
      EXPECT_TRUE(isa<ExtractElementInst>(Matched->DescriptorIndex));
      if (auto *C = dyn_cast<Constant>(Combined->getOperand(1)))
        if (C->isNullValue())
          ++Masked;
    }
  }
  EXPECT_EQ(Typed, 8u);
  EXPECT_EQ(Raw, 4u);
  EXPECT_EQ(Masked, 4u);
}
TEST(SIMDizeTest, WidensMaskedLoopBackedge) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(i32 %n) #0 {
    entry:
      br label %loop
    loop:
      %i = phi i32 [0, %entry], [%inc, %latch]
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %break.cond = icmp eq i32 %tid, %i
      br i1 %break.cond, label %exit, label %latch
    latch:
      %inc = add i32 %i, 1
      %loop.cond = icmp slt i32 %inc, %n
      br i1 %loop.cond, label %loop, label %exit
    exit:
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  feme::cpu::LinearizePass().run(*M, MAM);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  bool FoundWidePHI = false;
  bool FoundReduceOr = false;
  for (Instruction &I : instructions(F)) {
    if (auto *PN = dyn_cast<PHINode>(&I))
      if (PN->getType()->isVectorTy())
        FoundWidePHI = true;
    if (auto *CI = dyn_cast<CallInst>(&I))
      if (CI->getCalledFunction() &&
          CI->getCalledFunction()->getIntrinsicID() ==
              Intrinsic::vector_reduce_or)
        FoundReduceOr = true;
  }
  EXPECT_TRUE(FoundWidePHI);
  EXPECT_TRUE(FoundReduceOr);
}

TEST(SIMDizeTest, GuardsMaskedPhysicalAtomicRMW) {
  LLVMContext Ctx;
  auto M = parseIR(Ctx, R"(
    define void @main(ptr %addresses) #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %active = icmp ult i32 %tid, 2
      br i1 %active, label %write, label %merge
    write:
      %base = load ptr, ptr %addresses
      %ptr = getelementptr i32, ptr %base, i32 1
      %old = atomicrmw add ptr %ptr, i32 13 monotonic
      br label %merge
    merge:
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  ModuleAnalysisManager MAM;
  feme::cpu::LinearizePass().run(*M, MAM);
  runPass(*M);
  EXPECT_FALSE(verifyModule(*M, &errs()));
  unsigned GuardedAtomics = 0;
  for (Function &F : *M)
    for (Instruction &I : instructions(F))
      if (isa<AtomicRMWInst>(I)) {
        EXPECT_NE(&F, M->getFunction("main"));
        BasicBlock *Pred = I.getParent()->getSinglePredecessor();
        ASSERT_TRUE(Pred);
        auto *Branch = dyn_cast<CondBrInst>(Pred->getTerminator());
        ASSERT_TRUE(Branch);
        EXPECT_EQ(Branch->getSuccessor(0), I.getParent());
        ++GuardedAtomics;
      }
  EXPECT_EQ(GuardedAtomics, 1u);
}

TEST(SIMDizeTest, ScalarizesAtomicRMWFallback) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %p) #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %tid64 = zext i32 %tid to i64
      %ptr = getelementptr i32, ptr %p, i64 %tid64
      %old = atomicrmw add ptr %ptr, i32 1 monotonic
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  unsigned AtomicRMWCount = 0;
  for (Instruction &I : instructions(F))
    if (isa<AtomicRMWInst>(&I))
      ++AtomicRMWCount;
  EXPECT_EQ(AtomicRMWCount, 4u);
}

// Roadmap E29: a divergent `store` -- like `atomicrmw` above, void-typed,
// and reaching the same generic `widenScalarizedFallback` since it is
// neither a masked-store intrinsic call nor a groupshared address -- must
// not be named: `Builder.Insert` used to pass `I.getName() + ".lane"`
// unconditionally, asserting (`Value::setNameImpl`'s "Cannot assign a name
// to void values!") once a real divergent store reached it
// (dEQP-VK.renderpasses.dynamic_rendering...low_resolution_z.blend.
// color_masked_after_color_depth's own crash, through a masked color write
// that lowers to a plain divergent store rather than the masked-output-
// store intrinsic).
TEST(SIMDizeTest, ScalarizesDivergentStoreFallbackWithoutCrashing) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %buf = alloca i32
      store i32 %tid, ptr %buf
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  unsigned StoreCount = 0;
  for (Instruction &I : instructions(F))
    if (isa<StoreInst>(&I))
      ++StoreCount;
  EXPECT_EQ(StoreCount, 4u);
}

// A divergent `atomicrmw nand` (unlike `add`/`and`/... -- see
// `ScalarizesAtomicRMWFallback` above and `getAtomicRMWIdentity`'s comment
// in SIMDize.cpp) has no identity element a masked-off lane's operand can
// be replaced with, so `widenMaskedAtomicRMW` diagnoses it via `emitError`
// instead of masking it. This regression-tests that `widen()` bails out
// cleanly right there instead of continuing to widen the rest of the
// function with a value that was never given its usual `Widened` entry
// (previously a null-pointer dereference/crash later in the same pass).
TEST(SIMDizeTest, DiagnosesUnmaskableAtomicRMWWithoutCrashing) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %c = icmp eq i32 %tid, 0
      br i1 %c, label %t, label %f
    t:
      %old = atomicrmw nand ptr @g, i32 1 monotonic
      br label %end
    f:
      br label %end
    end:
      ret void
    }
    @g = global i32 0
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  bool SawError = false;
  M->getContext().setDiagnosticHandlerCallBack(
      [](const DiagnosticInfo *DI, void *Ctx) {
        if (DI->getSeverity() == DS_Error)
          *reinterpret_cast<bool *>(Ctx) = true;
      },
      &SawError);

  ModuleAnalysisManager MAM;
  feme::cpu::LinearizePass().run(*M, MAM);
  runPass(*M);

  EXPECT_TRUE(SawError);
}

// A divergent call to an ordinary function has no widened form yet, so
// `widenElementwise` diagnoses it via `emitError`. Like every other
// mid-widening diagnostic, it is emitted after `buildWidenedFunction` has
// erased the pre-widening function, which is why the widener must not
// reach through that function for the context (previously a use-after-free
// that crashed on macOS arm64).
TEST(SIMDizeTest, DiagnosesUnsupportedDivergentCall) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %r = call i32 @foo(i32 %tid)
      ret void
    }
    declare i32 @foo(i32)
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  std::string ErrorMessage;
  M->getContext().setDiagnosticHandlerCallBack(
      [](const DiagnosticInfo *DI, void *Ctx) {
        if (DI->getSeverity() != DS_Error)
          return;
        std::string &Out = *reinterpret_cast<std::string *>(Ctx);
        raw_string_ostream OS(Out);
        DiagnosticPrinterRawOStream Printer(OS);
        DI->print(Printer);
      },
      &ErrorMessage);

  runPass(*M);

  EXPECT_NE(ErrorMessage.find("unsupported divergent call to 'foo'"),
            std::string::npos)
      << "actual diagnostic: " << ErrorMessage;
}

// Roadmap H124p: `llvm.is.fpclass.f32(float, i32 immarg)` over a divergent
// float -- the shape `isnan()`/`isinf()`-style HLSL checks lower to, and
// exactly what `Basic/Mandelbrot.test`'s own per-pixel-varying
// escape-iteration loop reduces to -- has its own dedicated widening case,
// distinct from the ordinary "same overloaded type shared by result and
// every argument" homogeneous-intrinsic rule every other math libcall
// (`llvm.sqrt.fN`, `llvm.dx.frac.fN`, ...) uses, since its own result
// (`i1`) is never the same type as its first (float) argument.
TEST(SIMDizeTest, WidensDivergentIsFPClassCall) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %out) #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %f = sitofp i32 %tid to float
      %isnan = call i1 @llvm.is.fpclass.f32(float %f, i32 3)
      %r = zext i1 %isnan to i32
      store i32 %r, ptr %out
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare i1 @llvm.is.fpclass.f32(float, i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  bool FoundWideIsFPClass = false;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    if (!CI || !CI->getCalledFunction())
      continue;
    if (CI->getCalledFunction()->getIntrinsicID() != Intrinsic::is_fpclass)
      continue;
    FoundWideIsFPClass = true;
    // Argument 0 (the float being tested) widens to a real `<W x float>`
    // vector; argument 1 (the test-mask immarg) stays a scalar constant,
    // never widened, mirroring the intrinsic's own vector overload shape.
    EXPECT_TRUE(CI->getArgOperand(0)->getType()->isVectorTy());
    EXPECT_TRUE(isa<ConstantInt>(CI->getArgOperand(1)));
    EXPECT_TRUE(CI->getType()->isVectorTy());
  }
  EXPECT_TRUE(FoundWideIsFPClass);
}

// Roadmap L456: `llvm.is.fpclass.v4f32(<4 x float>, i32 immarg) -> <4 x i1>`
// over a divergent, *already-vector-typed* float operand -- the shape
// `FloatControlArithmeticPattern`'s `flushSubnormalToZero` (now applied to
// every f32 arithmetic operand/result by default, L456) produces for a
// `float4` SPIR-V arithmetic op, exactly what `Basic/simple.test`'s
// `Out[GI] = In[GI] * In[GI]` reduces to. Distinct from
// `WidensDivergentIsFPClassCall` above (a *scalar* divergent float reaching
// the ordinary scalar `widenElementwise` path): here `is_fpclass` is
// itself a genuinely vector-typed `CallInst` (its own `I.getType()` is
// `<4 x i1>`, not scalar), which used to crash
// (`FixedVectorType::get`'s own element-type assertion, trying to build a
// `<W x <4 x float>>` nested vector) across three separate dispatch sites
// in `widenInstruction`/`widenVectorElementwise` before each one's own
// dedicated `is_fpclass` special case was added.
TEST(SIMDizeTest, WidensDivergentVectorIsFPClassCall) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %out) #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %f = sitofp i32 %tid to float
      %v0 = insertelement <4 x float> poison, float %f, i64 0
      %v1 = insertelement <4 x float> %v0, float %f, i64 1
      %v2 = insertelement <4 x float> %v1, float %f, i64 2
      %v = insertelement <4 x float> %v2, float %f, i64 3
      %issub = call <4 x i1> @llvm.is.fpclass.v4f32(<4 x float> %v, i32 144)
      %r = bitcast <4 x i1> %issub to i4
      %r32 = zext i4 %r to i32
      store i32 %r32, ptr %out
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare <4 x i1> @llvm.is.fpclass.v4f32(<4 x float>, i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  bool FoundWideIsFPClass = false;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    if (!CI || !CI->getCalledFunction())
      continue;
    if (CI->getCalledFunction()->getIntrinsicID() != Intrinsic::is_fpclass)
      continue;
    FoundWideIsFPClass = true;
    // Argument 0 widens to `<W x float>` (never a nested `<W x <4 x
    // float>>`); argument 1 (the test-mask immarg) stays scalar.
    Type *Arg0Ty = CI->getArgOperand(0)->getType();
    ASSERT_TRUE(Arg0Ty->isVectorTy());
    EXPECT_TRUE(cast<VectorType>(Arg0Ty)->getElementType()->isFloatTy());
    EXPECT_TRUE(isa<ConstantInt>(CI->getArgOperand(1)));
    Type *ResultTy = CI->getType();
    ASSERT_TRUE(ResultTy->isVectorTy());
    EXPECT_TRUE(cast<VectorType>(ResultTy)->getElementType()->isIntegerTy(1));
  }
  EXPECT_TRUE(FoundWideIsFPClass);
}

// Roadmap L121: `llvm.ldexp.f32(float, i32)` over a divergent float -- the
// shape `spirv.GL.Ldexp`'s own feme-side lowering pattern (L120) compiles
// down to -- also fails the ordinary "same overloaded type shared by result
// and every argument" `Homogeneous` rule: its `i32` exponent operand is
// independently overloaded from its `float` result/first-argument pair, per
// `Intrinsics.td`'s own `[LLVMMatchType<0>, llvm_anyint_ty]` shape. Unlike
// `is_fpclass`'s `i32 immarg` (never widened at all), this exponent is a
// genuine per-lane operand and must widen to its own `<W x i32>`, distinct
// from the result's `<W x float>`.
TEST(SIMDizeTest, WidensDivergentLdexpCall) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %out) #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %f = sitofp i32 %tid to float
      %r = call float @llvm.ldexp.f32.i32(float %f, i32 %tid)
      store float %r, ptr %out
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare float @llvm.ldexp.f32.i32(float, i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  bool FoundWideLdexp = false;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    if (!CI || !CI->getCalledFunction())
      continue;
    if (CI->getCalledFunction()->getIntrinsicID() != Intrinsic::ldexp)
      continue;
    FoundWideLdexp = true;
    // Both operands widen, but to their own independently-overloaded
    // types: the float being scaled widens to the same `<W x float>` as
    // the result, while the integer exponent widens to its own, distinct
    // `<W x i32>`.
    EXPECT_TRUE(CI->getArgOperand(0)->getType()->isVectorTy());
    EXPECT_TRUE(CI->getArgOperand(1)->getType()->isVectorTy());
    EXPECT_TRUE(CI->getArgOperand(1)->getType()->getScalarType()->isIntegerTy(32));
    EXPECT_TRUE(CI->getType()->isVectorTy());
  }
  EXPECT_TRUE(FoundWideLdexp);
}

// `dEQP-VK.spirv_assembly.instruction.compute.signed_op.glsl_uint_sabs`:
// `llvm.abs.i32(i32, i1 immarg)` over a divergent integer -- GLSL's
// `sAbs`/SPIR-V's `OpSAbs` lowering shape. Identically shaped to
// `ctlz`/`cttz` (roadmap L266): the overloaded type is shared by the
// result and argument 0 (`Homogeneous` fails only because of the second,
// `is_int_min_poison` `ImmArg`), so -- unlike `ldexp`'s independently
// overloaded exponent above -- only argument 0 widens; the immarg stays a
// scalar constant. Before this fix, a divergent `llvm.abs` call hit the
// generic "unsupported divergent call" error (`widenElementwise`'s
// default case), since `getDivergentCallOverloadShape` did not yet know
// its shape.
TEST(SIMDizeTest, WidensDivergentAbsCall) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %out) #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %neg = sub i32 0, %tid
      %r = call i32 @llvm.abs.i32(i32 %neg, i1 false)
      store i32 %r, ptr %out
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare i32 @llvm.abs.i32(i32, i1)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  bool FoundWideAbs = false;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    if (!CI || !CI->getCalledFunction())
      continue;
    if (CI->getCalledFunction()->getIntrinsicID() != Intrinsic::abs)
      continue;
    FoundWideAbs = true;
    // Argument 0 (the value being negated-if-negative) widens to a real
    // `<W x i32>`; argument 1 (`is_int_min_poison`) stays a scalar
    // constant, never widened, mirroring the intrinsic's own vector
    // overload shape.
    EXPECT_TRUE(CI->getArgOperand(0)->getType()->isVectorTy());
    EXPECT_TRUE(isa<ConstantInt>(CI->getArgOperand(1)));
    EXPECT_TRUE(CI->getType()->isVectorTy());
  }
  EXPECT_TRUE(FoundWideAbs);
}

// Roadmap L450: GLSL's `frexp(x, exp)` out-parameter builtin lowers to
// SPIR-V `OpExtInst GLSL.std.450 FrexpStruct`, which
// `mlir/lib/Conversion/SPIRVToLLVM/SPIRVToLLVM.cpp` converts straight to a
// single `{T, iN} @llvm.frexp.*(T)` call -- confirmed by reducing a real
// `dEQP-VK.spirv_assembly.instruction.graphics.float32.comparison_*.
// frexpstruct_*` CTS failure down to this exact IR shape. Unlike the
// `isOverflowArithIntrinsic` intrinsics (which this `WidenedAggregateComponents`
// machinery already supported), `llvm.frexp` takes only one operand and its
// two result fields are independently-overloaded types, so it needed its
// own `widenFrexpIntrinsic` widening path rather than reusing
// `widenOverflowArithIntrinsic` unchanged. Confirm both the fractional-part
// and exponent fields widen to their own distinct vector overloads, and
// that each is readable back out via `extractvalue` on the real (not
// per-lane-cloned) wide call result.
TEST(SIMDizeTest, WidensDivergentFrexpCall) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %out_frac, ptr %out_exp) #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %f = sitofp i32 %tid to float
      %pair = call { float, i32 } @llvm.frexp.f32.i32(float %f)
      %frac = extractvalue { float, i32 } %pair, 0
      %exp = extractvalue { float, i32 } %pair, 1
      store float %frac, ptr %out_frac
      store i32 %exp, ptr %out_exp
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare { float, i32 } @llvm.frexp.f32.i32(float)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  bool FoundWideFrexp = false;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    if (!CI || !CI->getCalledFunction())
      continue;
    if (CI->getCalledFunction()->getIntrinsicID() != Intrinsic::frexp)
      continue;
    FoundWideFrexp = true;
    EXPECT_TRUE(CI->getArgOperand(0)->getType()->isVectorTy());
    auto *ResultTy = cast<StructType>(CI->getType());
    EXPECT_TRUE(ResultTy->getElementType(0)->isVectorTy());
    EXPECT_TRUE(ResultTy->getElementType(1)->isVectorTy());
    EXPECT_TRUE(
        ResultTy->getElementType(1)->getScalarType()->isIntegerTy(32));

    bool FoundFracExtract = false, FoundExpExtract = false;
    for (User *U : CI->users()) {
      auto *EV = dyn_cast<ExtractValueInst>(U);
      if (!EV)
        continue;
      if (EV->getIndices()[0] == 0) {
        FoundFracExtract = true;
        EXPECT_TRUE(EV->getType()->isVectorTy());
      } else if (EV->getIndices()[0] == 1) {
        FoundExpExtract = true;
        EXPECT_TRUE(EV->getType()->isVectorTy());
      }
    }
    EXPECT_TRUE(FoundFracExtract);
    EXPECT_TRUE(FoundExpExtract);
  }
  EXPECT_TRUE(FoundWideFrexp);
}

// Roadmap H149: `feme::cpu::LinearizePass` attaches a divergent region's own
// live mask to a `WaveIsFirstLane`/`llvm.dx.wave.is.first.lane` call as a
// `"feme.divergence.mask"` operand bundle (see LinearizeTest.cpp's own test
// of that side), since the intrinsic has no operand of its own to narrow.
// Confirm `FunctionWidener::widenWaveCall` ANDs that bundle's widened value
// into the resulting `feme.cpu.wave.is_first_lane` runtime call's mask,
// instead of leaving it at the wave's whole, unnarrowed `EntryMask` --
// otherwise a lane that is the sole active lane of its own divergent region
// (but not the wave's lowest-numbered lane overall) wrongly reports
// `WaveIsFirstLane() == false`, exactly as `Feature/WaveOps/
// WaveIsFirstLane.test` (offload-test-suite issue #681) reduces to.
TEST(SIMDizeTest, NarrowsIsFirstLaneMaskWithDivergenceMaskBundle) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %out) #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %cond = icmp eq i32 %tid, 0
      %first = call i1 @llvm.dx.wave.is.first.lane() [ "feme.divergence.mask"(i1 %cond) ]
      %r = zext i1 %first to i32
      store i32 %r, ptr %out
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare i1 @llvm.dx.wave.is.first.lane()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  CallInst *WideIsFirstLane = nullptr;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    if (CI && CI->getCalledFunction() &&
        CI->getCalledFunction()->getName().starts_with(
            "feme.cpu.wave.is_first_lane"))
      WideIsFirstLane = CI;
  }
  ASSERT_TRUE(WideIsFirstLane)
      << "expected a widened feme.cpu.wave.is_first_lane runtime call";

  // The mask argument should be a fresh `and`, not `Env.EntryMask` used
  // directly -- confirming the bundle's value actually got folded in
  // rather than silently ignored.
  auto *Mask = dyn_cast<BinaryOperator>(WideIsFirstLane->getArgOperand(0));
  ASSERT_TRUE(Mask);
  EXPECT_EQ(Mask->getOpcode(), Instruction::And);
}

// (Roadmap H7z) A divergent (per-lane) value of aggregate type -- e.g. an
// ordinary array-typed `load` through a divergent address -- has no
// per-lane component-decomposition support in this pass at all (unlike a
// divergent vector, which this file's own many `Decomposes*` cases already
// widen into `N` per-lane scalars). This is exactly the shape H7x's own
// stage-IO fragment-input consumer used to produce for a
// `gl_ClipDistance`/`gl_CullDistance` read, before roadmap H7y's own,
// unrelated fix (StageIOAddressOfPattern keeping an array-typed `Input`
// variable as a real pointer, so only a scalar element is ever loaded, not
// the whole array) incidentally stopped that particular case from ever
// reaching this pass as a divergent aggregate. The generic protection
// itself -- diagnosing rather than miscompiling/asserting on a divergent
// aggregate this pass cannot yet decompose -- remains load-bearing for any
// other producer of one (this test's own synthetic array load, a struct
// load, etc.), so it needs its own direct test independent of H7y's fix.
TEST(SIMDizeTest, DiagnosesUnsupportedDivergentAggregate) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %p) #0 {
    entry:
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %off = zext i32 %tid to i64
      %addr = getelementptr [2 x float], ptr %p, i64 %off
      %loaded = load [2 x float], ptr %addr
      %v0 = extractvalue [2 x float] %loaded, 0
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  std::string ErrorMessage;
  M->getContext().setDiagnosticHandlerCallBack(
      [](const DiagnosticInfo *DI, void *Ctx) {
        if (DI->getSeverity() != DS_Error)
          return;
        std::string &Out = *reinterpret_cast<std::string *>(Ctx);
        raw_string_ostream OS(Out);
        DiagnosticPrinterRawOStream Printer(OS);
        DI->print(Printer);
      },
      &ErrorMessage);

  runPass(*M);

  EXPECT_NE(ErrorMessage.find("has a divergent value 'loaded' of aggregate "
                              "type; component decomposition is not yet "
                              "supported"),
            std::string::npos)
      << "actual diagnostic: " << ErrorMessage;
}

// (Roadmap L21) A divergent struct value assembled by a chain of
// `insertvalue`s (mixing a whole sub-array inserted at once with genuine
// scalar leaves) and read back apart by a chain of `extractvalue`s (again
// mixing a whole sub-array extraction with individual scalar-leaf
// extractions) -- the exact shape `feme::cpu::SPIRVResourceLoweringPass`'s
// own whole-aggregate resource load/store decomposition (roadmap L20)
// produces once reassembled through `feme::cpu::LinearizePass`, reduced
// from a real `Feature/StructuredBuffer/packed.test` failure -- now
// decomposes into one `<W x T>` per flattened scalar leaf
// (`WidenedAggregateComponents`) instead of `checkVectorDecompositionSupported`'s
// former unconditional aggregate bail.
TEST(SIMDizeTest, DecomposesInsertValueChainIntoResourceStore) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %resource_heap, i32 %resource_heap_count) #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %off = zext i32 %tid to i64
      %e0 = call i32 @feme.cpu.resource.load.raw.i32(
          ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 %off, i1 true)
      %off1 = add i64 %off, 4
      %e1 = call i32 @feme.cpu.resource.load.raw.i32(
          ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 %off1, i1 true)
      %off2 = add i64 %off, 8
      %scalar = call i32 @feme.cpu.resource.load.raw.i32(
          ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 %off2, i1 true)

      %a0 = insertvalue [2 x i32] poison, i32 %e0, 0
      %a1 = insertvalue [2 x i32] %a0, i32 %e1, 1
      %s0 = insertvalue { [2 x i32], i32 } poison, [2 x i32] %a1, 0
      %s1 = insertvalue { [2 x i32], i32 } %s0, i32 %scalar, 1

      %arr = extractvalue { [2 x i32], i32 } %s1, 0
      %r0 = extractvalue [2 x i32] %arr, 0
      %r1 = extractvalue [2 x i32] %arr, 1
      %r2 = extractvalue { [2 x i32], i32 } %s1, 1

      call void @feme.cpu.resource.store.raw.i32(
          ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 %off, i32 %r0, i1 true)
      call void @feme.cpu.resource.store.raw.i32(
          ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 %off1, i32 %r1, i1 true)
      call void @feme.cpu.resource.store.raw.i32(
          ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 %off2, i32 %r2, i1 true)
      ret void
    }
    declare i32 @feme.cpu.resource.load.raw.i32(ptr, i32, i32, i64, i1)
    declare void @feme.cpu.resource.store.raw.i32(ptr, i32, i32, i64, i32, i1)
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  // Decomposition never builds an illegal `<4 x {[2 x i32], i32}>`, and
  // every per-lane scalarized store's own value operand stays a genuine
  // scalar `i32` (never a nested vector or an aggregate).
  unsigned StoreCallCount = 0, LoadCallCount = 0;
  for (Instruction &I : instructions(F)) {
    EXPECT_FALSE(I.getType()->isAggregateType());
    auto *CI = dyn_cast<CallInst>(&I);
    if (!CI || !CI->getCalledFunction())
      continue;
    StringRef Name = CI->getCalledFunction()->getName();
    if (Name == "feme.cpu.resource.store.raw.i32") {
      ++StoreCallCount;
      EXPECT_TRUE(CI->getArgOperand(4)->getType()->isIntegerTy(32));
    } else if (Name == "feme.cpu.resource.load.raw.i32") {
      ++LoadCallCount;
    }
  }
  EXPECT_EQ(LoadCallCount, 3u * 4u);
  EXPECT_EQ(StoreCallCount, 3u * 4u);
}

// (Roadmap L21/L27, `FunctionWidener::widenAggregateSelect`) A whole
// aggregate-typed value merged across a divergent `if`/`else` diamond as a
// single `select` (rather than scalarized field-by-field into a plain
// scalar `select` before the struct/array is rebuilt) -- the exact shape
// `feme::cpu::LinearizePass` produces when `mem2reg` promotes a whole
// locally-declared aggregate variable straight to one aggregate-typed
// `phi`, reduced from a real `Graphics/VertexShaderResourceCube.test`
// failure where a per-vertex `float4x4 localToWorld` local is reassigned a
// whole matrix value along each arm of a divergent `SV_VertexID`-based
// branch -- now decomposes into one `select` per flattened scalar leaf
// (`WidenedAggregateComponents`) instead of `checkAggregateValueSupported`
// bailing on an unsupported producer shape.
TEST(SIMDizeTest, DecomposesAggregateSelect) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %resource_heap, i32 %resource_heap_count) #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %cond = icmp ult i32 %tid, 2
      %off = zext i32 %tid to i64
      %e0 = call i32 @feme.cpu.resource.load.raw.i32(
          ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 %off, i1 true)
      %off1 = add i64 %off, 4
      %e1 = call i32 @feme.cpu.resource.load.raw.i32(
          ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 %off1, i1 true)
      %off2 = add i64 %off, 8
      %f0 = call i32 @feme.cpu.resource.load.raw.i32(
          ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 %off2, i1 true)
      %off3 = add i64 %off, 12
      %f1 = call i32 @feme.cpu.resource.load.raw.i32(
          ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 %off3, i1 true)

      %ta = insertvalue [2 x i32] poison, i32 %e0, 0
      %tb = insertvalue [2 x i32] %ta, i32 %e1, 1

      %fa = insertvalue [2 x i32] poison, i32 %f0, 0
      %fb = insertvalue [2 x i32] %fa, i32 %f1, 1

      %sel = select i1 %cond, [2 x i32] %tb, [2 x i32] %fb

      %r0 = extractvalue [2 x i32] %sel, 0
      %r1 = extractvalue [2 x i32] %sel, 1

      call void @feme.cpu.resource.store.raw.i32(
          ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 %off, i32 %r0, i1 true)
      call void @feme.cpu.resource.store.raw.i32(
          ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 %off1, i32 %r1, i1 true)
      ret void
    }
    declare i32 @feme.cpu.resource.load.raw.i32(ptr, i32, i32, i64, i1)
    declare void @feme.cpu.resource.store.raw.i32(ptr, i32, i32, i64, i32, i1)
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  // Decomposition never builds an illegal `<4 x [2 x i32]>` select, and
  // every per-lane scalarized store's own value operand stays a genuine
  // scalar `i32` (never a nested vector or an aggregate).
  unsigned StoreCallCount = 0, LoadCallCount = 0, WideSelectCount = 0;
  for (Instruction &I : instructions(F)) {
    EXPECT_FALSE(I.getType()->isAggregateType());
    if (auto *SI = dyn_cast<SelectInst>(&I))
      if (SI->getType() == FixedVectorType::get(Type::getInt32Ty(Ctx), 4))
        ++WideSelectCount;
    auto *CI = dyn_cast<CallInst>(&I);
    if (!CI || !CI->getCalledFunction())
      continue;
    StringRef Name = CI->getCalledFunction()->getName();
    if (Name == "feme.cpu.resource.store.raw.i32") {
      ++StoreCallCount;
      EXPECT_TRUE(CI->getArgOperand(4)->getType()->isIntegerTy(32));
    } else if (Name == "feme.cpu.resource.load.raw.i32") {
      ++LoadCallCount;
    }
  }
  EXPECT_EQ(LoadCallCount, 4u * 4u);
  EXPECT_EQ(StoreCallCount, 2u * 4u);
  // One wide (SIMD-width) `select` per flattened leaf: 2 leaves.
  EXPECT_EQ(WideSelectCount, 2u);
}

// (Roadmap L185, `FunctionWidener::createWidenedAggregatePHIStub`/
// `fillWidenedAggregatePHIIncoming`) A divergent `phi` of *aggregate* type
// at a *uniform* diamond's merge block -- the aggregate analogue of
// `DecomposesVectorPHIAcrossUniformDiamond` above -- decomposes into one
// per-flattened-leaf `phi` instead of being diagnosed. This is the shape
// `feme::cpu::LinearizePass`'s `DiamondFlattener` leaves behind at a
// *uniform* branch's real (unconverted) merge block, since it
// deliberately keeps every ordinary value `phi` there untouched (only its
// own live/side-effect masks get a real `phi` too) rather than rewriting
// it into a `select` the way it always does at a *divergent* branch's
// merge block -- reduced from a real
// `dEQP-VK.spirv_assembly.instruction.compute.float16.
// opcompositeinsert.struct16arr3` failure. Both arms build their own
// aggregate from a divergent (thread-ID-addressed) load, matching that
// real case's own shape, so no genuinely uniform aggregate value is left
// for this test to also (correctly) leave undecomposed.
TEST(SIMDizeTest, DecomposesAggregatePHIAcrossUniformDiamond) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %resource_heap, i32 %resource_heap_count, i1 %cond) #0 {
    entry:
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %off = zext i32 %tid to i64
      br i1 %cond, label %a, label %b
    a:
      %e0 = call i32 @feme.cpu.resource.load.raw.i32(
          ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 %off, i1 true)
      %ta = insertvalue [2 x i32] poison, i32 %e0, 0
      br label %end
    b:
      %off1 = add i64 %off, 4
      %e1 = call i32 @feme.cpu.resource.load.raw.i32(
          ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 %off1, i1 true)
      %fb = insertvalue [2 x i32] poison, i32 %e1, 0
      br label %end
    end:
      %v = phi [2 x i32] [ %ta, %a ], [ %fb, %b ]
      %r0 = extractvalue [2 x i32] %v, 0
      call void @feme.cpu.resource.store.raw.i32(
          ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 %off, i32 %r0, i1 true)
      ret void
    }
    declare i32 @feme.cpu.resource.load.raw.i32(ptr, i32, i32, i64, i1)
    declare void @feme.cpu.resource.store.raw.i32(ptr, i32, i32, i64, i32, i1)
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  unsigned WidePHICount = 0;
  for (Instruction &I : instructions(F)) {
    EXPECT_FALSE(I.getType()->isAggregateType());
    if (auto *PN = dyn_cast<PHINode>(&I))
      if (PN->getType() == FixedVectorType::get(Type::getInt32Ty(Ctx), 4))
        ++WidePHICount;
  }
  // One per-leaf `phi` for each of the array's two flattened `i32` leaves.
  EXPECT_EQ(WidePHICount, 2u);
}

// (Roadmap L21, `FunctionWidener::widenGroupSharedAtomicCmpXchg`) A
// groupshared `cmpxchg` (HLSL's `InterlockedCompareExchange` on a
// `groupshared` variable) always produces an aggregate `{T, i1}` result
// regardless of address uniformity -- reduced from a real
// `Feature/HLSLLib/InterlockedCompareExchange.32.test` failure, where
// `checkAggregateValueSupported` used to reject the `cmpxchg` itself as
// an unsupported producer of a divergent aggregate value. Mirrors
// `WidensGroupSharedAtomicRMWThroughUniformGEP` above but through a
// `cmpxchg`, whose own `{T, i1}` result is read back apart by a pair of
// `extractvalue`s.
TEST(SIMDizeTest, WidensGroupSharedAtomicCmpXchg) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id.in.group(i32 0)
      %pair = cmpxchg ptr addrspace(3) @shared, i32 %tid, i32 42 seq_cst seq_cst
      %val = extractvalue { i32, i1 } %pair, 0
      %ok = extractvalue { i32, i1 } %pair, 1
      ret void
    }
    @shared = internal addrspace(3) global i32 undef
    declare i32 @llvm.dx.thread.id.in.group(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  // Every per-lane clone stays a genuine scalar `cmpxchg` over `i32` (a
  // single lane's own `{i32, i1}` result is ordinary, legal LLVM IR --
  // unlike a *widened*, SIMD-width aggregate, which never appears: no
  // instruction's type is ever `<4 x {i32, i1}>` or any other
  // vector-of-aggregate shape).
  unsigned CmpXchgCount = 0;
  for (Instruction &I : instructions(F)) {
    EXPECT_FALSE(I.getType()->isVectorTy() &&
                 cast<VectorType>(I.getType())->getElementType()->isAggregateType());
    if (auto *CX = dyn_cast<AtomicCmpXchgInst>(&I)) {
      ++CmpXchgCount;
      EXPECT_TRUE(CX->getCompareOperand()->getType()->isIntegerTy(32));
    }
  }
  EXPECT_EQ(CmpXchgCount, 4u);
}

// Roadmap L191(b): a systematic audit of `WidenedAggregateComponents`
// (the aggregate analogue of `WidenedVectorComponents`, deferred from
// `L191(a)`'s own vector-only audit) for the identical `L134(c)`/`L191`
// bug class: is there an aggregate producer that unconditionally
// decomposes and erases regardless of `UI.isDivergentAtDef`'s own verdict
// on it, the way `widenMaskedLoad`/`widenMaskedAllocaLoad` do for
// vectors? `checkAggregateValueSupported`'s file comment enumerates the
// entire supported set: `InsertValueInst`/`ExtractValueInst`/`SelectInst`/
// `PHINode` (all four gated behind the *same* general uniformity check
// this file's whole dispatch cascade already uses, so none of them can
// introduce hidden divergence independently -- unlike `widenMaskedLoad`,
// which decomposes *ahead* of that gate), and a groupshared `cmpxchg`
// (`widenGroupSharedAtomicCmpXchg`, dispatched unconditionally, ahead of
// the gate, exactly like `widenMaskedLoad` -- the one real candidate for
// this bug class). Unlike `widenMaskedLoad`'s masked-load call, though,
// `AtomicCmpXchgInst` is hard-coded `ValueUniformity::NeverUniform` in
// `WaveUniformity.cpp` (roadmap `H164`): `UI.isDivergentAtDef` always
// judges a `cmpxchg` divergent, regardless of how uniform its own
// address/compare/new-value operands look, so a consumer reading its
// result is, via ordinary forward divergence propagation from an
// always-divergent operand, always correctly classified divergent too --
// safe by construction, the same reasoning `L191(a)`'s own audit already
// found for `widenWaveCall`'s prefix-scan branch and `widenStageOp`'s
// vector branch. This test confirms that reasoning holds in practice: a
// groupshared `cmpxchg` whose address, compare, and new-value operands
// are *all* genuinely uniform (a fixed global address and two literal
// constants -- as uniform-looking as the shape can get) still decomposes
// correctly, and neither of its two `extractvalue` consumers is ever
// left dangling on a poison operand.
//
// No live bug was found in this audit -- `AnyOperandDecomposed`
// (`L191(a)`) is nonetheless extended below to also check
// `WidenedAggregateComponents`, not because any producer in this file
// currently needs it, but for parity with the vector-side fix and as a
// zero-cost defense against a *future* aggregate producer being added
// with `widenMaskedLoad`'s own unsafe (shape-only, ahead-of-the-gate)
// pattern instead of `widenGroupSharedAtomicCmpXchg`'s safe one.
TEST(SIMDizeTest, WidensUniformlyOperandedGroupSharedAtomicCmpXchg) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %pair = cmpxchg ptr addrspace(3) @shared, i32 0, i32 42 seq_cst seq_cst
      %val = extractvalue { i32, i1 } %pair, 0
      %ok = extractvalue { i32, i1 } %pair, 1
      ret void
    }
    @shared = internal addrspace(3) global i32 undef
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  // Neither `%val` nor `%ok` may survive as the original, unrewritten
  // `extractvalue`, dangling on the since-erased `%pair` -- confirming
  // the whole `cmpxchg`/`extractvalue` chain was actually widened, not
  // left alone as "uniform".
  for (Instruction &I : instructions(F))
    EXPECT_NE(I.getName(), "val");
  for (Instruction &I : instructions(F))
    EXPECT_NE(I.getName(), "ok");

  unsigned CmpXchgCount = 0;
  for (Instruction &I : instructions(F)) {
    if (auto *CX = dyn_cast<AtomicCmpXchgInst>(&I)) {
      ++CmpXchgCount;
      for (Value *Op : CX->operands())
        EXPECT_FALSE(isa<PoisonValue>(Op));
    }
  }
  EXPECT_EQ(CmpXchgCount, 4u);
}

// Roadmap L27: a divergent, whole *vector*-typed value inserted as a single
// struct-field leaf via `insertvalue` (rather than each scalar component
// individually, the only shape roadmap L21 supported), then read back out
// via a constant-index `extractvalue` and stored through an ordinary,
// non-groupshared alloca -- the exact shape reduced from a real
// `Feature/Semantics/HullSystemValues.test` failure, whose `PatchConstants`
// function builds a local per-control-point `float4 Position` scratch array
// (one per-control-point struct field holding a whole position vector)
// before indexing back into it by its own `SV_OutputControlPointID`. Two
// gaps closed together: `isSupportedAggregateLeafType` now accepts a whole
// `FixedVectorType` leaf (flattened into its own `N` component slots rather
// than a single flat slot), and `checkVectorDecomposition Supported`'s own
// consumer-shape check now accepts both an `insertvalue`'s inserted-value
// operand and an ordinary (non-groupshared) `store`'s value operand as
// valid users of a divergent vector value.
TEST(SIMDizeTest, DecomposesInsertValueVectorLeafIntoOrdinaryStore) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %resource_heap, i32 %resource_heap_count, ptr %scratch) #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %off = zext i32 %tid to i64
      %off1 = add i64 %off, 4

      %e0 = call float @feme.cpu.resource.load.raw.f32(
          ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 %off, i1 true)
      %e1 = call float @feme.cpu.resource.load.raw.f32(
          ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 %off1, i1 true)
      %v.0 = insertelement <2 x float> poison, float %e0, i64 0
      %v = insertelement <2 x float> %v.0, float %e1, i64 1

      %s = insertvalue { <2 x float> } poison, <2 x float> %v, 0

      %leaf = extractvalue { <2 x float> } %s, 0
      store <2 x float> %leaf, ptr %scratch, align 8

      %r = load <2 x float>, ptr %scratch, align 8
      %r0 = extractelement <2 x float> %r, i64 0
      %r1 = extractelement <2 x float> %r, i64 1
      call void @feme.cpu.resource.store.raw.f32(
          ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 %off, float %r0, i1 true)
      call void @feme.cpu.resource.store.raw.f32(
          ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 %off1, float %r1, i1 true)
      ret void
    }
    declare float @feme.cpu.resource.load.raw.f32(ptr, i32, i32, i64, i1)
    declare void @feme.cpu.resource.store.raw.f32(ptr, i32, i32, i64, float, i1)
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  // Decomposition never builds an illegal `<4 x <2 x float>>` nested
  // vector: every widened `store`'s own value operand stays a genuine
  // `<2 x float>`, one per lane, and every aggregate-typed intermediate
  // (`%s`) is erased rather than surviving into the widened function.
  unsigned StoreInstCount = 0, ResourceStoreCallCount = 0;
  for (Instruction &I : instructions(F)) {
    EXPECT_FALSE(I.getType()->isAggregateType());
    if (auto *SI = dyn_cast<StoreInst>(&I)) {
      ++StoreInstCount;
      EXPECT_TRUE(SI->getValueOperand()->getType()->isVectorTy());
      EXPECT_FALSE(
          cast<VectorType>(SI->getValueOperand()->getType())->getElementType()->isVectorTy());
      continue;
    }
    auto *CI = dyn_cast<CallInst>(&I);
    if (!CI || !CI->getCalledFunction())
      continue;
    if (CI->getCalledFunction()->getName() == "feme.cpu.resource.store.raw.f32")
      ++ResourceStoreCallCount;
  }
  EXPECT_EQ(StoreInstCount, 4u);
  EXPECT_EQ(ResourceStoreCallCount, 2u * 4u);
}

TEST(SIMDizeTest, WidensMaskedLoadStoreToGatherScatter) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %p) #0 {
    entry:
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %c = icmp eq i32 %tid, 0
      br i1 %c, label %t, label %f
    t:
      %off = zext i32 %tid to i64
      %addr = getelementptr i32, ptr %p, i64 %off
      %loaded = load i32, ptr %addr
      %added = add i32 %loaded, 1
      store i32 %added, ptr %addr
      br label %end
    f:
      br label %end
    end:
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  feme::cpu::LinearizePass().run(*M, MAM);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  bool FoundGather = false;
  bool FoundScatter = false;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    if (!CI || !CI->getCalledFunction())
      continue;
    switch (CI->getCalledFunction()->getIntrinsicID()) {
    case Intrinsic::masked_gather:
      FoundGather = true;
      break;
    case Intrinsic::masked_scatter:
      FoundScatter = true;
      break;
    default:
      break;
    }
  }
  EXPECT_TRUE(FoundGather);
  EXPECT_TRUE(FoundScatter);
}

TEST(SIMDizeTest, DecomposesInsertElementChainIntoResourceStore) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %resource_heap, i32 %resource_heap_count) #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %tidf = uitofp i32 %tid to float
      %v0 = insertelement <4 x float> poison, float %tidf, i32 0
      %v1 = insertelement <4 x float> %v0, float %tidf, i32 1
      %v2 = insertelement <4 x float> %v1, float %tidf, i32 2
      %v3 = insertelement <4 x float> %v2, float 1.000000e+00, i32 3
      %off = zext i32 %tid to i64
      call void @feme.cpu.resource.store.typed.v4f32(
          ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 %off,
          <4 x float> %v3, i1 true)
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare void @feme.cpu.resource.store.typed.v4f32(ptr, i32, i32, i64, <4 x float>, i1)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  // Decomposition never builds an illegal `<4 x <4 x float>>`, and the
  // scalarized call keeps its original, whole-vector `<4 x float>` argument
  // type, reassembled per lane from the widened components.
  unsigned StoreCallCount = 0;
  for (Instruction &I : instructions(F)) {
    EXPECT_FALSE(I.getType()->isVectorTy() &&
                 cast<VectorType>(I.getType())->getElementType()->isVectorTy());
    auto *CI = dyn_cast<CallInst>(&I);
    if (CI && CI->getCalledFunction() &&
        CI->getCalledFunction()->getName() ==
            "feme.cpu.resource.store.typed.v4f32") {
      ++StoreCallCount;
      EXPECT_TRUE(CI->getArgOperand(4)->getType()->isVectorTy());
    }
  }
  EXPECT_EQ(StoreCallCount, 4u);
}

TEST(SIMDizeTest, DecomposesResourceLoadIntoExtractElement) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %resource_heap, i32 %resource_heap_count) #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %off = zext i32 %tid to i64
      %v = call <4 x float> @feme.cpu.resource.load.typed.v4f32(
          ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 %off, i1 true)
      %e0 = extractelement <4 x float> %v, i32 0
      %e2 = extractelement <4 x float> %v, i32 2
      %sum = fadd float %e0, %e2
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare <4 x float> @feme.cpu.resource.load.typed.v4f32(ptr, i32, i32, i64, i1)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  // A vector-typed load never builds an illegal `<4 x <4 x float>>` either
  // (the dual of `DecomposesInsertElementChainIntoResourceStore` above),
  // and the original `fadd` widens directly over the two decomposed,
  // per-lane `<4 x float>` components `extractelement` reads back.
  bool FoundWideAdd = false;
  for (Instruction &I : instructions(F)) {
    EXPECT_FALSE(I.getType()->isVectorTy() &&
                 cast<VectorType>(I.getType())->getElementType()->isVectorTy());
    if (auto *BO = dyn_cast<BinaryOperator>(&I))
      if (BO->getOpcode() == Instruction::FAdd &&
          BO->getType() == FixedVectorType::get(Type::getFloatTy(Ctx), 4))
        FoundWideAdd = true;
  }
  EXPECT_TRUE(FoundWideAdd);
}

TEST(SIMDizeTest, DecomposesPrivateMemoryDivergentLoadIntoExtractElement) {
  // Roadmap H7o: an ordinary, non-groupshared divergent-address `load` of
  // vector type -- the "local constant lookup table indexed by a
  // per-invocation builtin" shape, reduced from a real
  // `dEQP-VK.pipeline.monolithic.multisample.min_sample_shading_*` vertex
  // shader's own `positions[gl_VertexIndex]` -- used to hit
  // `checkVectorDecompositionSupported`'s "has a divergent value of vector
  // type" diagnostic unconditionally: unlike a resource-call load (see
  // `DecomposesResourceLoadIntoExtractElement` above) or a groupshared
  // load (`WidensGroupSharedDivergentIndexToVectorGEPAndGather` below), no
  // producer case at all covered a plain `LoadInst`. It is now decomposed
  // the same way, into `N` widened per-component values via
  // `widenScalarizedFallback`'s per-lane clone, rather than building one
  // illegal `<4 x <4 x float>>` result.
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %table = alloca [4 x <4 x float>], align 4
      store [4 x <4 x float>] [
          <4 x float> <float -1.0, float -1.0, float 0.0, float 1.0>,
          <4 x float> <float -1.0, float  1.0, float 0.0, float 1.0>,
          <4 x float> <float  1.0, float -1.0, float 0.0, float 1.0>,
          <4 x float> <float  1.0, float  1.0, float 0.0, float 1.0>],
          ptr %table, align 4
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %elt = getelementptr [4 x <4 x float>], ptr %table, i32 0, i32 %tid
      %v = load <4 x float>, ptr %elt, align 4
      %e0 = extractelement <4 x float> %v, i32 0
      %e2 = extractelement <4 x float> %v, i32 2
      %sum = fadd float %e0, %e2
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  bool FoundWideAdd = false;
  bool FoundWideLoad = false;
  for (Instruction &I : instructions(F)) {
    EXPECT_FALSE(I.getType()->isVectorTy() &&
                 cast<VectorType>(I.getType())->getElementType()->isVectorTy());
    if (auto *LI = dyn_cast<LoadInst>(&I))
      if (LI->getType() == FixedVectorType::get(Type::getFloatTy(Ctx), 4))
        FoundWideLoad = true;
    if (auto *BO = dyn_cast<BinaryOperator>(&I))
      if (BO->getOpcode() == Instruction::FAdd &&
          BO->getType() == FixedVectorType::get(Type::getFloatTy(Ctx), 4))
        FoundWideAdd = true;
  }
  // The per-lane load itself keeps the original `<4 x float>` element
  // type (one real load through one lane's own extracted `ptr`, not a
  // widened `<4 x <4 x float>>`, which the `EXPECT_FALSE` above already
  // rules out for every instruction), while the reassembled components
  // downstream (the `fadd` over two of them) widen exactly like a
  // resource load's would.
  EXPECT_TRUE(FoundWideLoad);
  EXPECT_TRUE(FoundWideAdd);
}

TEST(SIMDizeTest, WidensNonConstantIndexExtractElementIntoSelectChain) {
  // Roadmap step C3: a non-constant-index `extractelement` out of a
  // decomposed vector is no longer diagnosed -- "a shuffle or a dynamic
  // index becomes selects across the components" (FeMeCPUDesign.md's
  // "Phase 4: Widening") is now implemented as a `select` chain over the
  // widened index (see `FunctionWidener::widenExtractElement`).
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %tidf = sitofp i32 %tid to float
      %v = insertelement <4 x float> poison, float %tidf, i32 0
      %e = extractelement <4 x float> %v, i32 %tid
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  unsigned WideSelectCount = 0;
  for (Instruction &I : instructions(F)) {
    EXPECT_FALSE(I.getType()->isVectorTy() &&
                 cast<VectorType>(I.getType())->getElementType()->isVectorTy());
    if (auto *SI = dyn_cast<SelectInst>(&I))
      if (SI->getType() == FixedVectorType::get(Type::getFloatTy(Ctx), 4))
        ++WideSelectCount;
  }
  // One select per component, chaining the match against each compile-time
  // position (0..3).
  EXPECT_EQ(WideSelectCount, 4u);
}

TEST(SIMDizeTest, WidensNonConstantIndexInsertElementIntoSelectChain) {
  // (Roadmap L184) The `insertelement` dual of
  // `WidensNonConstantIndexExtractElementIntoSelectChain` above -- a
  // non-constant-index `insertelement` into a decomposed vector, the
  // shape `dEQP-VK.spirv_assembly.instruction.compute.float16.
  // {distance,length,opdot,opcompositeextract.struct16arr3}` (via
  // `spirv.VectorInsertDynamic`) all build a small local vector one
  // dynamically-indexed lane at a time. `FunctionWidener::
  // widenInsertElement` was extended to build a `select` chain per
  // component (comparing the widened index against that component's
  // compile-time position) instead of unconditionally `cast`ing the index
  // operand to a `ConstantInt` -- previously diagnosed as an unsupported
  // divergent producer before this session's fix.
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %tidf = sitofp i32 %tid to float
      %v = insertelement <4 x float> poison, float %tidf, i32 0
      %v2 = insertelement <4 x float> %v, float %tidf, i32 %tid
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  unsigned WideSelectCount = 0;
  for (Instruction &I : instructions(F)) {
    EXPECT_FALSE(I.getType()->isVectorTy() &&
                 cast<VectorType>(I.getType())->getElementType()->isVectorTy());
    if (auto *SI = dyn_cast<SelectInst>(&I))
      if (SI->getType() == FixedVectorType::get(Type::getFloatTy(Ctx), 4))
        ++WideSelectCount;
  }
  // One select per component, comparing the widened index against each
  // compile-time position (0..3).
  EXPECT_EQ(WideSelectCount, 4u);
}

TEST(SIMDizeTest, WidensScalarToVectorOfFloatBitCast) {
  // (Roadmap L184) `bitcast i32 %v to <2 x half>` -- the shape a packed
  // `f16x2` value takes once `spirv.VectorInsertDynamic`'s own lowering
  // (see `SPIRVToLLVMPatterns.cpp`) reassembles it back into its real
  // vector type -- previously diagnosed as unsupported because
  // `isScalarToVectorIntBitCast`/`widenScalarToVectorBitCast` only ever
  // handled an *integer* destination element type (a plain `trunc` can't
  // target a non-integer type directly). `widenScalarToVectorBitCast` now
  // truncates to an equally-wide integer first and `bitcast`s that
  // integer to the real (non-integer) element type.
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %bc = bitcast i32 %tid to <2 x half>
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  unsigned HalfBitCastCount = 0;
  for (Instruction &I : instructions(F)) {
    EXPECT_FALSE(I.getType()->isVectorTy() &&
                 cast<VectorType>(I.getType())->getElementType()->isVectorTy());
    if (auto *BC = dyn_cast<BitCastInst>(&I))
      if (BC->getDestTy() ==
          FixedVectorType::get(Type::getHalfTy(Ctx), 4))
        ++HalfBitCastCount;
  }
  // One `<W x half>`-reinterpreting bitcast per destination component (2).
  EXPECT_EQ(HalfBitCastCount, 2u);
}

TEST(SIMDizeTest, WidensVectorOfFloatToScalarBitCast) {
  // (Roadmap L184) `bitcast <2 x half> %v to i32` -- the exact inverse of
  // `WidensScalarToVectorOfFloatBitCast` above, and the shape a packed
  // `f16x2` value takes on its way back into a scalar SPIR-V-ABI slot.
  // Previously diagnosed as unsupported because `isVectorToScalarIntBitCast`/
  // `widenVectorToScalarBitCast` only ever handled an *integer* source
  // element type (a plain `zext` can't take a non-integer operand
  // directly). `widenVectorToScalarBitCast` now `bitcast`s each
  // non-integer component to an equally-wide integer first.
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %tidf = sitofp i32 %tid to float
      %h = fptrunc float %tidf to half
      %v = insertelement <2 x half> poison, half %h, i32 0
      %v2 = insertelement <2 x half> %v, half %h, i32 1
      %bc = bitcast <2 x half> %v2 to i32
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  unsigned IntBitCastCount = 0;
  for (Instruction &I : instructions(F)) {
    EXPECT_FALSE(I.getType()->isVectorTy() &&
                 cast<VectorType>(I.getType())->getElementType()->isVectorTy());
    if (auto *BC = dyn_cast<BitCastInst>(&I))
      if (BC->getDestTy() ==
          FixedVectorType::get(IntegerType::get(Ctx, 16), 4))
        ++IntBitCastCount;
  }
  // One `<W x i16>`-reinterpreting bitcast per source component (2).
  EXPECT_EQ(IntBitCastCount, 2u);
}

TEST(SIMDizeTest, DecomposesVectorPHIAcrossUniformDiamond) {
  // Roadmap step C3: a divergent `phi` of vector type -- the shape
  // `feme::cpu::LinearizePass` leaves at a uniform diamond's merge block
  // reconciling two divergent vector values -- decomposes into one
  // per-component `phi` instead of being diagnosed (see
  // `FunctionWidener::createWidenedVectorPHIStub`/
  // `fillWidenedVectorPHIIncoming`).
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(i1 %cond) #0 {
    entry:
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %tidf = sitofp i32 %tid to float
      br i1 %cond, label %a, label %b
    a:
      %va = insertelement <4 x float> poison, float %tidf, i32 0
      br label %end
    b:
      %vb = insertelement <4 x float> poison, float 1.000000e+00, i32 0
      br label %end
    end:
      %v = phi <4 x float> [ %va, %a ], [ %vb, %b ]
      %e0 = extractelement <4 x float> %v, i32 0
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  unsigned WidePHICount = 0;
  for (Instruction &I : instructions(F)) {
    EXPECT_FALSE(I.getType()->isVectorTy() &&
                 cast<VectorType>(I.getType())->getElementType()->isVectorTy());
    if (auto *PN = dyn_cast<PHINode>(&I))
      if (PN->getType() == FixedVectorType::get(Type::getFloatTy(Ctx), 4))
        ++WidePHICount;
  }
  // One per-component `phi` for each of the vector's four components.
  EXPECT_EQ(WidePHICount, 4u);
}

// (Roadmap L195) The scalar shape of this gap -- a `phi` merging a
// `feme.cpu.masked.load.*` call whose own operands (a compile-time-constant
// governing mask, here) happen to make `UI` judge *it* uniform too, even
// though `widenMaskedLoad` force-decomposes and erases it unconditionally
// regardless of `UI`'s verdict (see that function's own comment) -- is
// already covered by `ReadsBackRealUniformValueThroughAMaskedLoadFeedingAn
// UnwidenedPhi`/`RecoversUniformValueFromEntryMaskDerivedLaneNotHardcoded
// LaneZero` below (roadmap H107/L118): the `phi` correctly stays un-widened
// (since `UI` is right that it is uniform), and `widen()`'s post-pass-3
// "sever every remaining `ToErase` use" cleanup already recovers a real,
// entry-mask-derived-lane value for it rather than leaving a dangling
// `poison`-RAUW'd operand. `WidensVectorPHIMergingUniformlyMaskedLoad`
// just below is the vector-typed analogue of that same shape: this fix's
// actual new ground, since that cleanup step (before this fix) only ever
// consulted the scalar `Widened` map, never `WidenedVectorComponents`.
//
// The vector-typed counterpart of that established scalar shape:
// `widenMaskedLoad`'s own vector case populates `WidenedVectorComponents`
// rather than `Widened`, so this exercises the vector branch of `widen()`'s
// cleanup step instead of its scalar one, closing the same gap for
// `PN->getType()->isVectorTy()`.
TEST(SIMDizeTest, WidensVectorPHIMergingUniformlyMaskedLoad) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %p, i1 %cond) #0 {
    entry:
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %tidf = sitofp i32 %tid to float
      %sink = alloca float
      store float %tidf, ptr %sink
      br i1 %cond, label %a, label %b
    a:
      %loaded = call <4 x float> @feme.cpu.masked.load.v4f32(
          ptr %p, i32 16, i1 true,
          <4 x float> <float 0.0, float 0.0, float 0.0, float 0.0>)
      br label %end
    b:
      br label %end
    end:
      %v = phi <4 x float> [ %loaded, %a ],
          [ <float 1.0, float 1.0, float 1.0, float 1.0>, %b ]
      %e0 = extractelement <4 x float> %v, i32 0
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare <4 x float> @feme.cpu.masked.load.v4f32(ptr, i32, i1, <4 x float>)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  unsigned NarrowPHICount = 0;
  for (Instruction &I : instructions(F)) {
    // Nothing may widen a `<4 x float>` into a `<W x <4 x float>>` --
    // `UI` correctly judges this whole merge uniform, so it must stay
    // narrow throughout.
    EXPECT_FALSE(I.getType()->isVectorTy() &&
                 cast<VectorType>(I.getType())->getElementType()->isVectorTy());
    if (auto *PN = dyn_cast<PHINode>(&I)) {
      if (PN->getType() == FixedVectorType::get(Type::getFloatTy(Ctx), 4))
        ++NarrowPHICount;
      for (Value *Incoming : PN->incoming_values())
        EXPECT_FALSE(isa<PoisonValue>(Incoming));
    }
  }
  // The merge `phi` stays a single, un-widened `<4 x float>` `phi` (`UI` is
  // right that it is uniform) -- rather than pass 1 force-widening it into
  // four separate per-component `phi`s the way a genuinely divergent merge
  // would, `widen()`'s post-pass-3 cleanup step rebuilds a real `<4 x
  // float>` value for its `%loaded` incoming edge (one `extractelement`
  // per widened component, reassembled with `insertelement`), so the
  // `phi`'s own shape and count are unaffected.
  EXPECT_EQ(NarrowPHICount, 1u);
}

// The `widenMaskedAllocaLoad` counterpart of the established H107/L118
// scalar shape (`ReadsBackRealUniformValueThroughAMaskedLoadFeedingAn
// UnwidenedPhi` below) -- *updated for roadmap L452(a)*: a plain,
// not-itself-masked `load` reading back a `MaskedAllocas` base is
// force-decomposed into a real per-lane vector by `widenMaskedAllocaLoad`
// regardless of `UI`'s verdict (that part is unchanged). What changed is
// what the `phi` merging it does: `UI`'s ordinary operand-based divergence
// has no memory model, so it cannot see that the uniform-address `store`
// feeding `%local` wrote a genuinely per-lane-divergent value (there is no
// SSA def-use edge from a store to a later load of the same address for it
// to follow) -- but that merge is nonetheless *really* divergent whenever
// runtime execution takes the `%loaded` edge (every lane keeps its own
// thread-ID-derived value, not a single broadcast one), exactly the same
// memory-carried-divergence shape roadmap `L452(a)`'s own `out_of_order`
// bug reduces to one hop further downstream (a uniformly-addressed
// load/modify/store round trip whose *value* is per-lane-divergent).
// Before `FunctionWidener::ForcedDivergentValues`/
// `computeForcedDivergentValues` closed this gap, this `phi` (and
// `%use`'s `fadd` below it) stayed narrow and silently collapsed every
// lane's own value down to whichever lane `widen()`'s H107 "leftover use"
// recovery happened to read, then broadcast that single value back out to
// every lane -- the same silent-corruption failure mode `L452(a)`'s own
// roadmap entry documents. `%loaded` is now seeded into
// `ForcedDivergentValues` directly (it reads a `MaskedAllocas` base `UI`
// still calls uniform), and the merge `phi` (then `%use`) picks that up by
// ordinary forward propagation, so both are now properly, and correctly,
// widened.
TEST(SIMDizeTest, WidensPHIMergingMaskedAllocaLoad) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(i1 %cond) #0 {
    entry:
      %local = alloca float
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %tidf = sitofp i32 %tid to float
      store float %tidf, ptr %local
      br i1 %cond, label %a, label %b
    a:
      %loaded = load float, ptr %local
      br label %end
    b:
      br label %end
    end:
      %v = phi float [ %loaded, %a ], [ 2.000000e+00, %b ]
      %use = fadd float %v, 1.000000e+00
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  // The merge `phi` is now a genuinely widened `<4 x float>` `phi` (roadmap
  // L452(a)): `%loaded`'s per-lane-real incoming vector merges with the
  // other edge's uniform value, broadcast out to all four lanes, rather
  // than silently collapsing to one lane's value. `%use`'s `fadd` is
  // widened in turn.
  bool FoundWidePHI = false;
  bool FoundWideFAdd = false;
  auto *WideFloatTy = FixedVectorType::get(Type::getFloatTy(Ctx), 4);
  for (Instruction &I : instructions(F)) {
    EXPECT_FALSE(isa<PHINode>(I) && I.getType()->isFloatTy())
        << "the merge phi must no longer stay scalar once its own "
           "incoming value is forced-divergent (roadmap L452(a))";
    if (auto *PN = dyn_cast<PHINode>(&I)) {
      if (PN->getType() == WideFloatTy)
        FoundWidePHI = true;
      for (Value *Incoming : PN->incoming_values())
        EXPECT_FALSE(isa<PoisonValue>(Incoming));
    }
    if (I.getOpcode() == Instruction::FAdd && I.getType() == WideFloatTy)
      FoundWideFAdd = true;
  }
  EXPECT_TRUE(FoundWidePHI);
  EXPECT_TRUE(FoundWideFAdd);
}

TEST(SIMDizeTest, DecomposesScalarConditionVectorSelect) {
  // Roadmap step C3: a vector-typed `select` with a scalar `i1` condition
  // decomposes into one `select` per component sharing that condition (see
  // `FunctionWidener::widenVectorSelect`).
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(i1 %cond) #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %tidf = sitofp i32 %tid to float
      %va = insertelement <4 x float> poison, float %tidf, i32 0
      %vb = insertelement <4 x float> poison, float 1.000000e+00, i32 0
      %v = select i1 %cond, <4 x float> %va, <4 x float> %vb
      %e0 = extractelement <4 x float> %v, i32 0
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  unsigned WideSelectCount = 0;
  for (Instruction &I : instructions(F)) {
    EXPECT_FALSE(I.getType()->isVectorTy() &&
                 cast<VectorType>(I.getType())->getElementType()->isVectorTy());
    if (auto *SI = dyn_cast<SelectInst>(&I))
      if (SI->getType() == FixedVectorType::get(Type::getFloatTy(Ctx), 4))
        ++WideSelectCount;
  }
  EXPECT_EQ(WideSelectCount, 4u);
}

TEST(SIMDizeTest, DecomposesShuffleVectorAtCompileTime) {
  // Roadmap step C3: a `shufflevector`'s mask is always a compile-time
  // constant, so it decomposes with no runtime `select` at all -- each
  // output component is simply one of the two operands' already-widened
  // components (see `FunctionWidener::widenShuffleVector`).
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %tidf = sitofp i32 %tid to float
      %v = insertelement <4 x float> poison, float %tidf, i32 0
      %swz = shufflevector <4 x float> %v, <4 x float> poison,
                            <4 x i32> <i32 1, i32 0, i32 2, i32 3>
      %e0 = extractelement <4 x float> %swz, i32 1
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  for (Instruction &I : instructions(F)) {
    EXPECT_FALSE(isa<ShuffleVectorInst>(&I));
    EXPECT_FALSE(I.getType()->isVectorTy() &&
                 cast<VectorType>(I.getType())->getElementType()->isVectorTy());
  }
}

TEST(SIMDizeTest, DecomposesElementwiseBinaryOpOnTwoDivergentVectors) {
  // Roadmap step C3: ordinary elementwise arithmetic over two divergent
  // vectors -- the "color = a + b" shape every shader is full of --
  // decomposes into one scalar-element op per component instead of being
  // diagnosed (see `FunctionWidener::widenVectorElementwise`).
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %tidf = sitofp i32 %tid to float
      %va0 = insertelement <4 x float> poison, float %tidf, i32 0
      %va1 = insertelement <4 x float> %va0, float 1.000000e+00, i32 1
      %va2 = insertelement <4 x float> %va1, float 2.000000e+00, i32 2
      %va3 = insertelement <4 x float> %va2, float 3.000000e+00, i32 3
      %vb0 = insertelement <4 x float> poison, float 4.000000e+00, i32 0
      %vb1 = insertelement <4 x float> %vb0, float 5.000000e+00, i32 1
      %vb2 = insertelement <4 x float> %vb1, float 6.000000e+00, i32 2
      %vb3 = insertelement <4 x float> %vb2, float 7.000000e+00, i32 3
      %sum = fadd <4 x float> %va3, %vb3
      %e0 = extractelement <4 x float> %sum, i32 0
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  unsigned WideFAddCount = 0;
  for (Instruction &I : instructions(F)) {
    EXPECT_FALSE(I.getType()->isVectorTy() &&
                 cast<VectorType>(I.getType())->getElementType()->isVectorTy());
    if (auto *BO = dyn_cast<BinaryOperator>(&I))
      if (BO->getOpcode() == Instruction::FAdd &&
          BO->getType() == FixedVectorType::get(Type::getFloatTy(Ctx), 4))
        ++WideFAddCount;
  }
  // One `fadd` per decomposed component.
  EXPECT_EQ(WideFAddCount, 4u);
}

// Roadmap step R23's "divergent index" shape: `FunctionWidener::
// widenGroupSharedGEP` must widen the divergent `getelementptr` into a
// real vector-of-pointers access (rather than `widenScalarizedFallback`'s
// per-lane clone-and-reassemble via `insertelement`), which
// `widenGroupSharedLoad` then turns into a real `llvm.masked.gather` --
// and `feme::cpu::rewriteGroupSharedGlobals` (run at the end of the same
// pass) must retarget both into the flat, address-space-0 form without
// diagnosing them. See test/Transforms/CPU/simdize-groupshared-
// divergent-index.ll for the full end-to-end IR shape this produces.
TEST(SIMDizeTest, WidensGroupSharedDivergentIndexToVectorGEPAndGather) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id.in.group(i32 0)
      %ptr = getelementptr inbounds [4 x i32], ptr addrspace(3) @shared, i32 0, i32 %tid
      %val = load i32, ptr addrspace(3) %ptr
      ret void
    }
    @shared = internal addrspace(3) global [4 x i32] undef
    declare i32 @llvm.dx.thread.id.in.group(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  bool FoundVectorGEP = false;
  bool FoundGather = false;
  for (Instruction &I : instructions(F)) {
    if (auto *GEP = dyn_cast<GetElementPtrInst>(&I))
      FoundVectorGEP |= GEP->getType()->isVectorTy();
    if (auto *CI = dyn_cast<CallInst>(&I))
      if (CI->getCalledFunction() &&
          CI->getCalledFunction()->getIntrinsicID() == Intrinsic::masked_gather)
        FoundGather = true;
    // `@shared`'s address space must be canonicalized away entirely, not
    // just left divergent.
    EXPECT_FALSE(I.getType()->isPointerTy() &&
                 I.getType()->getPointerAddressSpace() == 3);
  }
  EXPECT_TRUE(FoundVectorGEP);
  EXPECT_TRUE(FoundGather);
}

// Roadmap L459/L461: a divergent-index groupshared load of a `bool2`
// (`<2 x i1>`) row previously crashed -- `widenGroupSharedLoad`'s vector
// case tried to compute each component's own address with
// `getelementptr <2 x i1>, Ptr, {0, Idx}`, which has no well-defined byte
// offset once `Idx` is nonzero (both lanes of a `<2 x i1>` row share the
// same packed byte). This is the real fix (L459 only made this shape fail
// gracefully instead of crashing): the whole row gathers as one packed
// `<4 x i2>` value in a single `llvm.masked.gather`, then each component
// bit-extracts out of that packed integer (one `lshr`+`trunc` pair per
// component) instead of being gathered separately.
TEST(SIMDizeTest, WidensGroupSharedBoolVectorLoadWithPackedGather) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id.in.group(i32 0)
      %ptr = getelementptr inbounds [4 x <2 x i1>], ptr addrspace(3) @shared, i32 0, i32 %tid
      %val = load <2 x i1>, ptr addrspace(3) %ptr
      %e0 = extractelement <2 x i1> %val, i32 0
      %e1 = extractelement <2 x i1> %val, i32 1
      ret void
    }
    @shared = internal addrspace(3) global [4 x <2 x i1>] undef
    declare i32 @llvm.dx.thread.id.in.group(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  bool FoundGather = false;
  bool FoundShiftExtract = false;
  bool FoundIllegalPerComponentGEP = false;
  for (Instruction &I : instructions(F)) {
    if (auto *CI = dyn_cast<CallInst>(&I))
      if (CI->getCalledFunction() &&
          CI->getCalledFunction()->getIntrinsicID() == Intrinsic::masked_gather)
        FoundGather = true;
    if (I.getOpcode() == Instruction::LShr &&
        I.getType()->isVectorTy() &&
        cast<VectorType>(I.getType())->getElementType()->isIntegerTy())
      FoundShiftExtract = true;
    if (auto *GEP = dyn_cast<GetElementPtrInst>(&I))
      FoundIllegalPerComponentGEP |=
          GEP->getSourceElementType()->isVectorTy() &&
          cast<VectorType>(GEP->getSourceElementType())
              ->getElementType()
              ->isIntegerTy(1);
  }
  EXPECT_TRUE(FoundGather);
  EXPECT_TRUE(FoundShiftExtract);
  EXPECT_FALSE(FoundIllegalPerComponentGEP);
}

// The masked-load (divergent control flow) counterpart of
// `WidensGroupSharedBoolVectorLoadWithPackedGather` above: `widenMaskedLoad`
// has its own copy of the same vector-decomposition logic, including its
// own packed passthru value (built from the masked load's own already-
// divergent `ValueOperand`, not a constant `zeroinitializer`).
TEST(SIMDizeTest, WidensMaskedBoolVectorLoadWithPackedGatherAndPassthru) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %p, <2 x i1> %passthru) #0 {
      %loaded = call <2 x i1> @feme.cpu.masked.load.v2i1(
          ptr %p, i32 1, i1 true, <2 x i1> %passthru)
      %e0 = extractelement <2 x i1> %loaded, i32 0
      %e1 = extractelement <2 x i1> %loaded, i32 1
      ret void
    }
    declare <2 x i1> @feme.cpu.masked.load.v2i1(ptr, i32, i1, <2 x i1>)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  bool FoundGather = false;
  for (Instruction &I : instructions(F))
    if (auto *CI = dyn_cast<CallInst>(&I))
      if (CI->getCalledFunction() &&
          CI->getCalledFunction()->getIntrinsicID() == Intrinsic::masked_gather)
        FoundGather = true;
  EXPECT_TRUE(FoundGather);
}

// The masked-store (groupshared scatter, divergent control flow)
// counterpart: `widenMaskedStore`'s groupshared vector-decomposition path
// packs its `N` already-divergent value components into a single packed
// integer and scatters once, instead of decomposing into `N` per-component
// scatters that would need the same illegal per-lane GEP.
TEST(SIMDizeTest, WidensGroupSharedBoolVectorMaskedStoreWithPackedScatter) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(<2 x i1> %val) #0 {
    entry:
      %tid = call i32 @llvm.dx.thread.id.in.group(i32 0)
      %cond = icmp eq i32 %tid, 0
      br i1 %cond, label %t, label %f
    t:
      store <2 x i1> %val, ptr addrspace(3) @shared
      br label %end
    f:
      br label %end
    end:
      ret void
    }
    @shared = internal addrspace(3) global <2 x i1> undef
    declare i32 @llvm.dx.thread.id.in.group(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  feme::cpu::LinearizePass().run(*M, MAM);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  bool FoundScatter = false;
  for (Instruction &I : instructions(F))
    if (auto *CI = dyn_cast<CallInst>(&I))
      if (CI->getCalledFunction() &&
          CI->getCalledFunction()->getIntrinsicID() ==
              Intrinsic::masked_scatter)
        FoundScatter = true;
  EXPECT_TRUE(FoundScatter);
}

// Roadmap H168: a raw, unmasked groupshared `store` whose *address* is
// uniform but whose *value* is divergent (e.g.
// `groupshared int Shared; Shared = ThreadID;`, every lane racing to write
// its own value to the identical fixed address) reaches
// `FunctionWidener::widenGroupSharedStore` because `UniformityInfo` marks
// the store itself divergent, tracking the more divergent of its two
// operands. A uniform pointer is never entered into `Widened` (there is
// nothing divergent about it for `widenGroupSharedGEP` to widen), so
// looking it up directly (as a `load`'s always-divergent pointer safely
// can) previously returned null, and `CreateMaskedScatter` crashed
// dereferencing it -- discovered as a detour, not the target of
// investigation, across at least two separate sessions constructing
// loop-body unit tests for other milestones (worked around each time by
// substituting a load for the store). Fixed by routing the pointer
// through `getWidened`, which broadcasts a uniform pointer into a
// `<W x ptr>` splat instead.
TEST(SIMDizeTest, WidensGroupSharedStoreWithUniformAddressAndDivergentValue) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id.in.group(i32 0)
      store i32 %tid, ptr addrspace(3) @shared, align 4
      ret void
    }
    @shared = internal addrspace(3) global i32 undef
    declare i32 @llvm.dx.thread.id.in.group(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  bool FoundScatter = false;
  for (Instruction &I : instructions(F)) {
    if (auto *CI = dyn_cast<CallInst>(&I))
      if (CI->getCalledFunction() &&
          CI->getCalledFunction()->getIntrinsicID() ==
              Intrinsic::masked_scatter)
        FoundScatter = true;
    EXPECT_FALSE(I.getType()->isPointerTy() &&
                 I.getType()->getPointerAddressSpace() == 3);
  }
  EXPECT_TRUE(FoundScatter);
}

// Roadmap step R23's "access through a getelementptr" shape: an
// `atomicrmw` always scalarizes (see `ScalarizesAtomicRMWFallback` above),
// even when its groupshared address is uniform (a compile-time-constant
// array index here) -- `FunctionWidener::widenGroupSharedAtomicRMW` must
// reuse that uniform `getelementptr` directly for every lane's clone
// instead of broadcasting it, so `rewriteGroupSharedGlobals` sees a single
// real `getelementptr` with several ordinary `atomicrmw` users, exactly
// as it already does for a direct (non-indexed) global.
TEST(SIMDizeTest, WidensGroupSharedAtomicRMWThroughUniformGEP) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %ptr = getelementptr inbounds [4 x i32], ptr addrspace(3) @shared, i32 0, i32 2
      %old = atomicrmw add ptr addrspace(3) %ptr, i32 1 monotonic
      ret void
    }
    @shared = internal addrspace(3) global [4 x i32] undef
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  unsigned AtomicRMWCount = 0;
  GetElementPtrInst *SharedGEP = nullptr;
  for (Instruction &I : instructions(F)) {
    if (auto *Atomic = dyn_cast<AtomicRMWInst>(&I)) {
      auto *GEP = dyn_cast<GetElementPtrInst>(Atomic->getPointerOperand());
      ASSERT_TRUE(GEP);
      if (!SharedGEP)
        SharedGEP = GEP;
      EXPECT_EQ(GEP, SharedGEP);
      ++AtomicRMWCount;
    }
  }
  EXPECT_EQ(AtomicRMWCount, 4u);
  // Every widened `atomicrmw` shares the *same* `getelementptr` -- the
  // broadcast this test guards against would instead have left each one
  // reading a separate `extractelement` of a splat.
  ASSERT_TRUE(SharedGEP);
  APInt Offset(M->getDataLayout().getIndexTypeSizeInBits(SharedGEP->getType()),
               0);
  ASSERT_TRUE(SharedGEP->accumulateConstantOffset(M->getDataLayout(), Offset));
  EXPECT_EQ(Offset.getZExtValue(), 8u);
  for (User *U : SharedGEP->users())
    EXPECT_TRUE(isa<AtomicRMWInst>(U));
}

// Unlike `WidensGroupSharedAtomicRMWThroughUniformGEP` above, a *divergent*
// (per-lane, `%tid`-indexed) groupshared `atomicrmw` address widens its
// `getelementptr` into a genuine vector-of-pointers
// (`FunctionWidener::widenGroupSharedGEP`); since neither `atomicrmw` nor
// `cmpxchg` has a real vector-of-pointers gather/scatter form the way a
// `load`/`store` does, `widenGroupSharedAtomicRMW` extracts a scalar
// pointer per lane via `extractelement` before cloning each lane's
// `atomicrmw` -- `rewriteGroupSharedGlobals` must recognize that
// `extractelement` link as a valid leaf-adjacent shape (rather than
// diagnosing "feeds a nested getelementptr or another unsupported user").
TEST(SIMDizeTest, WidensGroupSharedAtomicRMWThroughDivergentGEP) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id.in.group(i32 0)
      %ptr = getelementptr inbounds [4 x i32], ptr addrspace(3) @shared, i32 0, i32 %tid
      %old = atomicrmw add ptr addrspace(3) %ptr, i32 1 monotonic
      ret void
    }
    @shared = internal addrspace(3) global [4 x i32] undef
    declare i32 @llvm.dx.thread.id.in.group(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  unsigned AtomicRMWCount = 0;
  unsigned PointerExtractElementCount = 0;
  bool FoundVectorGEP = false;
  for (Instruction &I : instructions(F)) {
    if (auto *GEP = dyn_cast<GetElementPtrInst>(&I))
      FoundVectorGEP |= GEP->getType()->isVectorTy();
    // Roadmap L240 also introduces one `extractelement <4 x i1>
    // %wave_sideeffect_mask, ...` per lane (the value-masking fix) --
    // only the vector-of-pointers extracts this test actually guards
    // against should count here.
    if (auto *EEI = dyn_cast<ExtractElementInst>(&I))
      if (EEI->getType()->isPointerTy())
        ++PointerExtractElementCount;
    if (isa<AtomicRMWInst>(&I))
      ++AtomicRMWCount;
    // `@shared`'s address space must be canonicalized away entirely, not
    // just left divergent.
    EXPECT_FALSE(I.getType()->isPointerTy() &&
                 I.getType()->getPointerAddressSpace() == 3);
  }
  EXPECT_TRUE(FoundVectorGEP);
  EXPECT_EQ(PointerExtractElementCount, 4u);
  EXPECT_EQ(AtomicRMWCount, 4u);
}

// Roadmap L240: a workgroup whose total invocation count isn't a multiple
// of the SIMD wave width dispatches a final, *partial* wave whose padding
// lanes are masked off via `%wave_sideeffect_mask`. Before this fix,
// `widenGroupSharedAtomicRMW` cloned the atomic once per lane with the
// literal, unmasked value operand for every lane -- silently
// over-executing groupshared atomics for inactive padding lanes (the
// `dEQP-VK.pipeline.monolithic.spec_constant.compute.local_size.*`
// checksum-overcount CTS symptom this closes: expected 105, got 108,
// exactly a 3-lane over-count in the workgroup's final, partial 4-lane
// wave). This test confirms each lane's value operand is now masked --
// `select i1 %lane.mask, i32 <lane-value>, i32 <identity>` -- against
// `getAtomicRMWIdentity`'s `add`-identity (`0`) before it ever reaches its
// own `atomicrmw`, mirroring `widenMaskedAtomicRMW`'s pre-existing,
// identical masking for resource-heap atomics.
TEST(SIMDizeTest, MasksGroupSharedAtomicRMWAgainstSideEffectMask) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %old = atomicrmw add ptr addrspace(3) @shared, i32 1 monotonic
      ret void
    }
    @shared = internal addrspace(3) global i32 undef
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  unsigned AtomicRMWCount = 0;
  unsigned MaskedSelectCount = 0;
  for (Instruction &I : instructions(F)) {
    if (auto *RMW = dyn_cast<AtomicRMWInst>(&I)) {
      ++AtomicRMWCount;
      // The value operand must be a `select` (masked), never the raw
      // literal `1` directly.
      auto *Sel = dyn_cast<SelectInst>(RMW->getValOperand());
      ASSERT_TRUE(Sel);
      ++MaskedSelectCount;
      // The `select`'s condition must trace back to
      // `%wave_sideeffect_mask` (via an `extractelement`), and its
      // false-value (the masked-off case) must be the `add` identity,
      // `0` -- not, e.g., the true-value duplicated or some other
      // placeholder.
      auto *Cond = dyn_cast<ExtractElementInst>(Sel->getCondition());
      ASSERT_TRUE(Cond);
      EXPECT_EQ(Cond->getVectorOperand()->getName(), "wave_sideeffect_mask");
      auto *FalseVal = dyn_cast<ConstantInt>(Sel->getFalseValue());
      ASSERT_TRUE(FalseVal);
      EXPECT_TRUE(FalseVal->isZero());
      auto *TrueVal = dyn_cast<ConstantInt>(Sel->getTrueValue());
      ASSERT_TRUE(TrueVal);
      EXPECT_EQ(TrueVal->getSExtValue(), 1);
    }
  }
  EXPECT_EQ(AtomicRMWCount, 4u);
  EXPECT_EQ(MaskedSelectCount, 4u);
}

// Roadmap L240's `cmpxchg` counterpart: unlike `atomicrmw`, a
// compare-exchange has no natural "identity" value to substitute for a
// masked-off lane, so `widenGroupSharedAtomicCmpXchg` instead forces a
// guaranteed mismatch for a masked-off lane -- loading the current value
// and comparing against its bitwise complement (always different from
// any integer value) -- so the masked-off lane's `cmpxchg` always takes
// its "no match, no store" path. This bug class has no known failing CTS
// case (no sampled `InterlockedCompareExchange` groupshared usage happens
// to hit a non-wave-size-multiple workgroup), so this test is this fix's
// only real coverage.
TEST(SIMDizeTest, MasksGroupSharedAtomicCmpXchgAgainstSideEffectMask) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id.in.group(i32 0)
      %pair = cmpxchg ptr addrspace(3) @shared, i32 %tid, i32 42 seq_cst seq_cst
      %val = extractvalue { i32, i1 } %pair, 0
      %ok = extractvalue { i32, i1 } %pair, 1
      ret void
    }
    @shared = internal addrspace(3) global i32 undef
    declare i32 @llvm.dx.thread.id.in.group(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  unsigned CmpXchgCount = 0;
  unsigned MaskedSelectCount = 0;
  for (Instruction &I : instructions(F)) {
    if (auto *CX = dyn_cast<AtomicCmpXchgInst>(&I)) {
      ++CmpXchgCount;
      // The compare operand must be a `select` (masked), never the raw
      // per-lane `%tid` value directly.
      auto *Sel = dyn_cast<SelectInst>(CX->getCompareOperand());
      ASSERT_TRUE(Sel);
      ++MaskedSelectCount;
      auto *Cond = dyn_cast<ExtractElementInst>(Sel->getCondition());
      ASSERT_TRUE(Cond);
      EXPECT_EQ(Cond->getVectorOperand()->getName(), "wave_sideeffect_mask");
      // The masked-off (false) value must be a bitwise complement (`xor
      // -1`) of a freshly loaded current value -- guaranteed to mismatch
      // any real value, forcing the "no match" path.
      auto *FalseVal = dyn_cast<Instruction>(Sel->getFalseValue());
      ASSERT_TRUE(FalseVal);
      EXPECT_EQ(FalseVal->getOpcode(), Instruction::Xor);
      auto *Mask = dyn_cast<ConstantInt>(FalseVal->getOperand(1));
      ASSERT_TRUE(Mask);
      EXPECT_TRUE(Mask->isMinusOne());
      EXPECT_TRUE(isa<LoadInst>(FalseVal->getOperand(0)));
    }
  }
  EXPECT_EQ(CmpXchgCount, 4u);
  EXPECT_EQ(MaskedSelectCount, 4u);
}

// Roadmap step R23's "masked store at a uniform address" shape: a `store`
// masked by `feme::cpu::LinearizePass` into a `feme.cpu.masked.store` call
// widens (`FunctionWidener::widenMaskedStore`) into a real
// `llvm.masked.scatter` even when the address never varies by lane, which
// `rewriteGroupSharedGlobals` must still retarget by recognizing the
// resulting same-value broadcast (`matchPointerBroadcast`) instead of
// diagnosing it.
TEST(SIMDizeTest, RewritesGroupSharedMaskedStoreAtUniformAddress) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      %tid = call i32 @llvm.dx.thread.id.in.group(i32 0)
      %cond = icmp eq i32 %tid, 0
      br i1 %cond, label %t, label %f
    t:
      store i32 42, ptr addrspace(3) @shared
      br label %end
    f:
      br label %end
    end:
      ret void
    }
    @shared = internal addrspace(3) global i32 undef
    declare i32 @llvm.dx.thread.id.in.group(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  feme::cpu::LinearizePass().run(*M, MAM);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  bool FoundScatter = false;
  for (Instruction &I : instructions(F)) {
    if (auto *CI = dyn_cast<CallInst>(&I))
      if (CI->getCalledFunction() &&
          CI->getCalledFunction()->getIntrinsicID() ==
              Intrinsic::masked_scatter)
        FoundScatter = true;
    EXPECT_FALSE(I.getType()->isPointerTy() &&
                 I.getType()->getPointerAddressSpace() == 3);
  }
  EXPECT_TRUE(FoundScatter);
}

// Roadmap H6g-b-a-i-a-i-a: a mesh entry point's own
// `gl_PrimitiveTriangleIndicesEXT[...] = uvec3(...)` write has no
// canonicalized `feme.stage.*` op of its own to become a
// `feme.cpu.resource.*`/masked-output-store call instead (see
// MeshOutputWrapper.h's file comment), so it survives as an ordinary
// `store` of a divergent vector value that `feme::cpu::LinearizePass`
// masks into a `feme.cpu.masked.store.*` call exactly like a scalar one.
// `checkVectorDecompositionSupported` must accept that call's stored-value
// operand as a supported consumer of the decomposed vector (mirroring a
// matched resource-store call's), and `FunctionWidener::widenMaskedStore`
// must reassemble each lane's own vector from the decomposed components
// rather than try to broadcast the whole vector into an illegal
// `<W x <3 x i32>>` -- `llvm.masked.scatter` has no vector-of-vector-
// element form to lower that to anyway, so each lane is written
// individually, guarded by a load-select-store idiom.
TEST(SIMDizeTest, DecomposesInsertElementChainIntoMaskedVectorStore) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %p) #0 {
    entry:
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %base = mul i32 %tid, 3
      %e1 = add i32 %base, 1
      %e2 = add i32 %base, 2
      %cond = icmp eq i32 %tid, 0
      br i1 %cond, label %t, label %f
    t:
      %off = zext i32 %tid to i64
      %addr = getelementptr <3 x i32>, ptr %p, i64 %off
      %v0 = insertelement <3 x i32> poison, i32 %base, i32 0
      %v1 = insertelement <3 x i32> %v0, i32 %e1, i32 1
      %v2 = insertelement <3 x i32> %v1, i32 %e2, i32 2
      store <3 x i32> %v2, ptr %addr
      br label %end
    f:
      br label %end
    end:
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  LinearizePass().run(*M, MAM);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  // Decomposition never builds an illegal `<4 x <3 x i32>>`, and each lane
  // gets its own real `<3 x i32>` store, reassembled from the widened
  // per-component values.
  unsigned VectorStoreCount = 0;
  for (Instruction &I : instructions(F)) {
    EXPECT_FALSE(I.getType()->isVectorTy() &&
                 cast<VectorType>(I.getType())->getElementType()->isVectorTy());
    if (auto *SI = dyn_cast<StoreInst>(&I))
      if (SI->getValueOperand()->getType() ==
          FixedVectorType::get(Type::getInt32Ty(Ctx), 3))
        ++VectorStoreCount;
  }
  EXPECT_EQ(VectorStoreCount, 4u);
}

// A *nested* `getelementptr` (one level deeper than a single index --
// e.g. a groupshared array of arrays) is now supported (roadmap L274):
// `isSupportedGroupSharedNestedGEPUser` accepts a uniform nested GEP
// chain of any depth reaching an ordinary leaf access, generalizing the
// pre-existing single-level, divergent-row-only check. Verifies no
// diagnostic is raised and the nested chain is retargeted onto the flat
// groupshared buffer, mirroring simdize-groupshared-nested-array-of-array.ll.
TEST(SIMDizeTest, RetargetsNestedGroupSharedGetElementPtr) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %p1 = getelementptr inbounds [2 x [4 x i32]], ptr addrspace(3) @shared, i32 0, i32 0
      %p2 = getelementptr inbounds [4 x i32], ptr addrspace(3) %p1, i32 0, i32 2
      %val = load i32, ptr addrspace(3) %p2
      ret void
    }
    @shared = internal addrspace(3) global [2 x [4 x i32]] undef
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  bool SawError = false;
  LLVMContext &MCtx = M->getContext();
  MCtx.setDiagnosticHandlerCallBack(
      [](const DiagnosticInfo *DI, void *Ctx) {
        *static_cast<bool *>(Ctx) = DI->getSeverity() == DS_Error;
      },
      &SawError);
  runPass(*M);
  EXPECT_FALSE(SawError);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(I.getType()->isPointerTy() &&
                 I.getType()->getPointerAddressSpace() == 3);
}

// Roadmap L430: a `select` merging two groupshared pointers rooted at
// *different* globals, feeding a genuine `load` -- the
// `dEQP-VK.spirv_assembly.instruction.compute.variable_pointers.compute.
// workgroup_two_buffers` shape. Before L430, `rewriteGroupSharedGlobals`
// rejected any `PHINode`/`SelectInst` use of a groupshared global
// outright; verifies it is now retargeted onto the flat groupshared
// buffer with no diagnostic, and that no groupshared-addrspace pointer
// (nor the `select` itself) survives.
TEST(SIMDizeTest, RetargetsGroupSharedPointerSelectAcrossTwoGlobals) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %c = call i1 @cond()
      %p = select i1 %c, ptr addrspace(3) @bufA, ptr addrspace(3) @bufB
      %val = load i32, ptr addrspace(3) %p
      ret void
    }
    @bufA = internal addrspace(3) global i32 0
    @bufB = internal addrspace(3) global i32 0
    declare i1 @cond()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  bool SawError = false;
  LLVMContext &MCtx = M->getContext();
  MCtx.setDiagnosticHandlerCallBack(
      [](const DiagnosticInfo *DI, void *Ctx) {
        *static_cast<bool *>(Ctx) = DI->getSeverity() == DS_Error;
      },
      &SawError);
  runPass(*M);
  EXPECT_FALSE(SawError);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(I.getType()->isPointerTy() &&
                 I.getType()->getPointerAddressSpace() == 3);
}

// Roadmap L430: a self-referential, loop-carried groupshared pointer
// `phi` (one incoming edge is a `getelementptr` derived from the very
// phi it feeds back into -- the classic pointer-iterator loop shape),
// compared with `icmp` (`OpPtrEqual`'s own lowering) -- the
// `dEQP-VK.spirv_assembly.instruction.spirv1p4.opptrequal.
// variable_pointers_wg_equal` shape. Before L430's
// `isSupportedGroupSharedNestedGEPUser`/`isSupportedGroupSharedMergeUser`
// fix for this exact backedge, the nested GEP's own forward-user
// validation did not know a merge was a supported destination, so this
// was rejected; verifies it is now retargeted with no diagnostic and
// that the loop-carried GEP/phi are fully flattened off the groupshared
// addrspace.
TEST(SIMDizeTest, RetargetsSelfReferentialGroupSharedPointerPhiWithCompare) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      br label %loop
    loop:
      %iter = phi ptr addrspace(3) [ @shared, %entry ], [ %next, %loop ]
      %eq = icmp eq ptr addrspace(3) %iter, @shared
      %next = getelementptr i32, ptr addrspace(3) %iter, i32 1
      %cond = call i32 @llvm.dx.thread.id(i32 0)
      %c = icmp ult i32 %cond, 4
      br i1 %c, label %loop, label %exit
    exit:
      ret void
    }
    @shared = internal addrspace(3) global [8 x i32] undef
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  bool SawError = false;
  LLVMContext &MCtx = M->getContext();
  MCtx.setDiagnosticHandlerCallBack(
      [](const DiagnosticInfo *DI, void *Ctx) {
        *static_cast<bool *>(Ctx) = DI->getSeverity() == DS_Error;
      },
      &SawError);
  ModuleAnalysisManager MAM;
  feme::cpu::LinearizePass().run(*M, MAM);
  runPass(*M);
  EXPECT_FALSE(SawError);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(I.getType()->isPointerTy() &&
                 I.getType()->getPointerAddressSpace() == 3);
}

// Roadmap H6g-b-a-i-a-i-b: a divergent vector comparison (`fcmp`/`icmp`)
// producing a `<N x i1>` result must decompose into `N` per-component
// `<W x i1>` comparisons instead of the illegal `<W x <N x i1>>` a naive
// broadcast would build, and that `<N x i1>` result must itself be a
// supported *consumer* shape for a `select`'s now-per-lane vector
// condition (`FunctionWidener::widenVectorSelect`'s per-component
// condition decomposition), mirroring the exact
// `dEQP-VK.mesh_shader.ext.in_out.32_bits_only` shape this row's own
// investigation reduced a real failing shader down to: a component-wise
// `lessThanEqual`-style comparison feeding a per-lane `select`/`mix`.
TEST(SIMDizeTest, DecomposesVectorComparisonIntoPerLaneSelectCondition) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %tidf = sitofp i32 %tid to float
      %a0 = insertelement <4 x float> poison, float %tidf, i32 0
      %b0 = insertelement <4 x float> poison, float 1.000000e+00, i32 0
      %t0 = insertelement <4 x float> poison, float 2.000000e+00, i32 0
      %cond = fcmp ole <4 x float> %a0, %b0
      %v = select <4 x i1> %cond, <4 x float> %t0, <4 x float> %a0
      %e0 = extractelement <4 x float> %v, i32 0
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  unsigned FCmpCount = 0;
  unsigned SelectCount = 0;
  for (Instruction &I : instructions(F)) {
    // Never build an illegal vector-of-vector type (a `<W x <N x T>>`
    // this fix must avoid, for either the comparison's own boolean-vector
    // result or the select's true/false vector operands).
    EXPECT_FALSE(I.getType()->isVectorTy() &&
                 cast<VectorType>(I.getType())->getElementType()->isVectorTy());
    if (auto *Cmp = dyn_cast<FCmpInst>(&I)) {
      EXPECT_TRUE(Cmp->getType() == FixedVectorType::get(
                                        Type::getInt1Ty(Ctx), 4));
      ++FCmpCount;
    }
    if (auto *Sel = dyn_cast<SelectInst>(&I)) {
      // Each per-lane `select`'s own condition is one of the decomposed
      // `fcmp`'s per-component results, not a single shared scalar.
      EXPECT_TRUE(isa<FCmpInst>(Sel->getCondition()));
      ++SelectCount;
    }
  }
  EXPECT_EQ(FCmpCount, 4u);
  EXPECT_EQ(SelectCount, 4u);
}

TEST(SIMDizeTest, DecomposesVectorComparisonIntoReduceAnd) {
  // Roadmap H6g-b-a-i-a-i-b: a `llvm.vector.reduce.and` call folding a
  // divergent, per-lane-decomposed `fcmp`'s components together is a
  // supported consumer shape -- the shape glslang's `all(lessThanEqual(...))`
  // GLSL builtin takes over a component-wise vector comparison (see
  // `isSupportedVectorReduceIntrinsic`/`widenVectorReduce` in SIMDize.cpp,
  // and `simdize-vector-reduce.ll`).
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %tidf = sitofp i32 %tid to float
      %a0 = insertelement <4 x float> poison, float %tidf, i32 0
      %b0 = insertelement <4 x float> poison, float 1.000000e+00, i32 0
      %cond = fcmp ole <4 x float> %a0, %b0
      %all = call i1 @llvm.vector.reduce.and.v4i1(<4 x i1> %cond)
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare i1 @llvm.vector.reduce.and.v4i1(<4 x i1>)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  unsigned FCmpCount = 0;
  unsigned AndCount = 0;
  for (Instruction &I : instructions(F)) {
    // Never build an illegal vector-of-vector type.
    EXPECT_FALSE(I.getType()->isVectorTy() &&
                 cast<VectorType>(I.getType())->getElementType()->isVectorTy());
    if (isa<FCmpInst>(&I))
      ++FCmpCount;
    // The reduce call's own result folds back down to a lane-wise
    // `<W x i1>` scalar-shaped value, not a vector: a plain `and`
    // `BinaryOperator` combining the decomposed components pairwise, not
    // another `llvm.vector.reduce.*` call.
    if (auto *BO = dyn_cast<BinaryOperator>(&I))
      if (BO->getOpcode() == Instruction::And &&
          BO->getType() == FixedVectorType::get(Type::getInt1Ty(Ctx), 4))
        ++AndCount;
    if (auto *RCI = dyn_cast<CallInst>(&I)) {
      Function *Callee = RCI->getCalledFunction();
      EXPECT_FALSE(Callee &&
                   Callee->getIntrinsicID() == Intrinsic::vector_reduce_and);
    }
  }
  EXPECT_EQ(FCmpCount, 4u);
  EXPECT_EQ(AndCount, 3u);
}

TEST(SIMDizeTest, WidensNarrowingVectorBitCastFromBooleanReduction) {
  // Roadmap L134h: a GLSL/SPIR-V-origin boolean-vector reduction idiom
  // (e.g. `any(notEqual(a.xy, b.xy))`, reduced from a real
  // `dEQP-VK.draw.renderpass.output_location.array` crash) packs a
  // divergent, per-lane-decomposed `fcmp`'s `<4 x i1>` result pairwise
  // into a `<2 x i2>` before pulling the one component actually needed
  // back out with `extractelement` -- `isVectorNarrowingBitCast`/
  // `widenVectorNarrowingBitCast` in SIMDize.cpp give this its own
  // lowering (generalizing `widenVectorToScalarBitCast`'s zext/shift/or
  // recomposition to a vector, rather than fully scalar, destination),
  // rather than the `feme-cpu-simdize: ... has a divergent value '.bc' of
  // vector type` diagnostic this shape used to hit.
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %tidf = sitofp i32 %tid to float
      %a0 = insertelement <4 x float> poison, float %tidf, i32 0
      %b0 = insertelement <4 x float> poison, float 1.000000e+00, i32 0
      %cond = fcmp one <4 x float> %a0, %b0
      %bc = bitcast <4 x i1> %cond to <2 x i2>
      %ex = extractelement <2 x i2> %bc, i64 0
      %isz = icmp eq i2 %ex, 0
      %sel = select i1 %isz, float 1.000000e+00, float 0.000000e+00
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  unsigned FCmpCount = 0;
  unsigned BitCastCount = 0;
  unsigned ZExtCount = 0;
  for (Instruction &I : instructions(F)) {
    // Never build an illegal vector-of-vector type.
    EXPECT_FALSE(I.getType()->isVectorTy() &&
                 cast<VectorType>(I.getType())->getElementType()->isVectorTy());
    if (isa<FCmpInst>(&I))
      ++FCmpCount;
    // `widenVectorNarrowingBitCast` (like `widenVectorToScalarBitCast`)
    // never materializes an actual widened `bitcast`: it reconstructs
    // each destination component directly from zero-extended, shifted
    // source components instead, so no `BitCastInst` survives into the
    // widened function at all.
    if (isa<BitCastInst>(&I))
      ++BitCastCount;
    if (auto *ZE = dyn_cast<ZExtInst>(&I))
      if (ZE->getDestTy() == FixedVectorType::get(
                                  IntegerType::get(Ctx, 2), 4))
        ++ZExtCount;
  }
  EXPECT_EQ(FCmpCount, 4u);
  EXPECT_EQ(BitCastCount, 0u);
  // `widenVectorNarrowingBitCast` reconstructs both `<2 x i2>` destination
  // components (index 0, which `extractelement` actually reads, and the
  // otherwise-unused index 1) up front, exactly like
  // `widenScalarToVectorBitCast`'s own eager per-component reconstruction
  // -- each of the 2 destination components packs 2 source components,
  // for 4 `zext`s in total.
  EXPECT_EQ(ZExtCount, 4u);
}

TEST(SIMDizeTest, WidensNarrowingVectorBitCastFromFloatSource) {
  // Roadmap L201(c): an `OpCompositeInsert`/`OpVectorInsertDynamic` on a
  // 4-lane f16 vector (reduced from a real `dEQP-VK.spirv_assembly.
  // instruction.graphics.float16.{opcompositeinsert,opvectorinsertdynamic}.
  // v4f16_{frag,vert}` failure) packs the resulting, per-lane-decomposed
  // `<4 x half>` back into a pair of 32-bit SPIR-V-ABI slots via `bitcast
  // <4 x half> to <2 x i32>` -- a *floating-point*-element source,
  // unlike `WidensNarrowingVectorBitCastFromBooleanReduction`'s all-
  // integer `<4 x i1>` to `<2 x i2>` shape. `isVectorNarrowingBitCast`
  // previously required an integer source element type, so this shape's
  // divergent `<2 x i32>` bitcast result fell through to the generic "no
  // supported producer" diagnostic; `isVectorNarrowingBitCast` now also
  // accepts a floating-point source (still requiring an integer
  // destination, the only shape with a known real-world need), and
  // `widenVectorNarrowingBitCast` reinterprets each half-typed source
  // component's bits as an equally-wide integer first (mirroring
  // `widenVectorToScalarBitCast`'s own float-source handling) before the
  // usual zext/shift/or recomposition.
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %tidf = sitofp i32 %tid to float
      %tidh = fptrunc float %tidf to half
      %tidh1 = fadd half %tidh, 1.000000e+00
      %tidh2 = fadd half %tidh, 2.000000e+00
      %tidh3 = fadd half %tidh, 3.000000e+00
      %a0 = insertelement <4 x half> poison, half %tidh, i32 0
      %a1 = insertelement <4 x half> %a0, half %tidh1, i32 1
      %a2 = insertelement <4 x half> %a1, half %tidh2, i32 2
      %a3 = insertelement <4 x half> %a2, half %tidh3, i32 3
      %bc = bitcast <4 x half> %a3 to <2 x i32>
      %ex = extractelement <2 x i32> %bc, i64 0
      %isz = icmp eq i32 %ex, 0
      %sel = select i1 %isz, float 1.000000e+00, float 0.000000e+00
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  unsigned BitCastToIntCount = 0;
  unsigned ZExtCount = 0;
  for (Instruction &I : instructions(F)) {
    // Never build an illegal vector-of-vector type.
    EXPECT_FALSE(I.getType()->isVectorTy() &&
                 cast<VectorType>(I.getType())->getElementType()->isVectorTy());
    // The half-to-i16 reinterpret bitcast(s) `widenVectorNarrowingBitCast`
    // inserts ahead of each `zext` do survive (unlike the fully-integer
    // case, which needs no such reinterpret step at all).
    if (auto *BCI = dyn_cast<BitCastInst>(&I))
      if (BCI->getDestTy() ==
          FixedVectorType::get(IntegerType::get(Ctx, 16), 4))
        ++BitCastToIntCount;
    if (auto *ZE = dyn_cast<ZExtInst>(&I))
      if (ZE->getDestTy() == FixedVectorType::get(IntegerType::get(Ctx, 32), 4))
        ++ZExtCount;
  }
  // Both `<2 x i32>` destination components (index 0, which
  // `extractelement` actually reads, and the otherwise-unused index 1)
  // are reconstructed up front, each packing 2 source `half` components,
  // for 4 reinterpret-bitcasts and 4 `zext`s in total.
  EXPECT_EQ(BitCastToIntCount, 4u);
  EXPECT_EQ(ZExtCount, 4u);
}

TEST(SIMDizeTest, DecomposesHomogeneousVectorizableIntrinsicCall) {
  // Roadmap H6g-b-a-i-a-i-b: `llvm.maxnum` (and `llvm.minnum`/`llvm.smin`/
  // `llvm.smax`/...) over an already-decomposed divergent vector operand --
  // the shape a GLSL `min`/`max`/`clamp` builtin over a vec-typed value
  // takes -- is the shape that actually dominates this row's own cited
  // `dEQP-VK.mesh_shader.ext.in_out.*` bucket once the row's own initial
  // `fcmp`/`icmp`/`select` fix lets those cases progress far enough to
  // reach it (see `simdize-vector-intrinsic.ll` and `agent_thoughts.md`).
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %tidf = sitofp i32 %tid to float
      %va = insertelement <4 x float> poison, float %tidf, i32 0
      %vb = insertelement <4 x float> poison, float 1.000000e+00, i32 0
      %clamped = call <4 x float> @llvm.maxnum.v4f32(<4 x float> %va, <4 x float> %vb)
      %e0 = extractelement <4 x float> %clamped, i32 0
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare <4 x float> @llvm.maxnum.v4f32(<4 x float>, <4 x float>)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  unsigned MaxNumCount = 0;
  for (Instruction &I : instructions(F)) {
    // Never build an illegal vector-of-vector type.
    EXPECT_FALSE(I.getType()->isVectorTy() &&
                 cast<VectorType>(I.getType())->getElementType()->isVectorTy());
    auto *CI = dyn_cast<CallInst>(&I);
    if (!CI)
      continue;
    Function *Callee = CI->getCalledFunction();
    if (Callee && Callee->getIntrinsicID() == Intrinsic::maxnum) {
      // Each per-component call keeps the widened `<W x float>` overload,
      // not a scalar `float` one: "vectors become components, not nested
      // vectors" widens each original vector *lane* into a whole
      // `<W x elemT>` component, it does not scalarize per-SIMD-lane.
      EXPECT_EQ(CI->getType(), FixedVectorType::get(Type::getFloatTy(Ctx), 4));
      ++MaxNumCount;
    }
  }
  EXPECT_EQ(MaxNumCount, 4u);
}

TEST(SIMDizeTest, LeavesUniformVectorizableIntrinsicCallUnchanged) {
  // Roadmap H6m: a homogeneous "trivially vectorizable" intrinsic call
  // (`llvm.fabs.v3f32`) whose operand is *uniform* (not divergent) must be
  // left exactly as it is, exactly like any other uniform instruction --
  // "Uniform: leave it exactly as it is" in "Phase 4: Widening" -- rather
  // than being unconditionally decomposed into per-component wide vectors
  // the way `DecomposesHomogeneousVectorizableIntrinsicCall`'s *divergent*
  // one is. Reduced from a real `dEQP`-adjacent HLSL
  // `Feature/HLSLLib/abs.32.test` failure whose exact IR shape is
  // `{abs(In.xyz), abs(In.w)}`: `FunctionWidener::widenInstruction` used to
  // widen this call's vector-typed elementwise-vectorizable-intrinsic shape
  // unconditionally, ahead of the general `isDivergentAtDef` gate every
  // other producer/consumer shape respects, erasing and replacing a
  // uniform call whose own `extractelement` users -- correctly gated on
  // uniformity, and so left unchanged -- kept referencing the
  // since-erased value, observed as a `poison` read (see
  // `simdize-vector-intrinsic-uniform.ll` and `agent_thoughts.md` for the
  // full reduction).
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %fabs = call <3 x float> @llvm.fabs.v3f32(
          <3 x float> <float -1.000000e+00, float -2.000000e+00, float -3.000000e+00>)
      %e0 = extractelement <3 x float> %fabs, i32 0
      %e1 = extractelement <3 x float> %fabs, i32 1
      %e2 = extractelement <3 x float> %fabs, i32 2
      %v0 = insertelement <3 x float> poison, float %e0, i32 0
      %v1 = insertelement <3 x float> %v0, float %e1, i32 1
      %v2 = insertelement <3 x float> %v1, float %e2, i32 2
      ret void
    }
    declare <3 x float> @llvm.fabs.v3f32(<3 x float>)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  unsigned FAbsV3Count = 0;
  for (Instruction &I : instructions(F)) {
    // The uniform `fabs` call, and every one of its `extractelement` users,
    // must survive completely unwidened -- no `poison` read anywhere.
    if (auto *EE = dyn_cast<ExtractElementInst>(&I))
      EXPECT_FALSE(isa<PoisonValue>(EE->getVectorOperand()));
    auto *CI = dyn_cast<CallInst>(&I);
    if (!CI)
      continue;
    Function *Callee = CI->getCalledFunction();
    if (Callee && Callee->getIntrinsicID() == Intrinsic::fabs &&
        CI->getType() == FixedVectorType::get(Type::getFloatTy(Ctx), 3))
      ++FAbsV3Count;
  }
  EXPECT_EQ(FAbsV3Count, 1u);
}

TEST(SIMDizeTest, DecomposesInsertElementChainIntoImageStore) {
  // Roadmap H19a: a `feme.cpu.image.store.2d.*` call's `Texel` operand is
  // vector-typed (unlike every other operand `widenImageCall` widens), so
  // it needs the same per-component decomposition
  // `DecomposesInsertElementChainIntoResourceStore` above already exercises
  // for `feme.cpu.resource.store.*` -- confirmed by reducing a real failing
  // `dEQP-VK.image.load_store.with_format.2d.*` case down to its exact IR
  // shape.
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %image_heap, i32 %image_heap_count) #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %tidf = uitofp i32 %tid to float
      %v0 = insertelement <4 x float> poison, float %tidf, i32 0
      %v1 = insertelement <4 x float> %v0, float %tidf, i32 1
      %v2 = insertelement <4 x float> %v1, float %tidf, i32 2
      %v3 = insertelement <4 x float> %v2, float 1.000000e+00, i32 3
      call void @feme.cpu.image.store.2d.v4f32(
          ptr %image_heap, i32 %image_heap_count, i32 0, i32 %tid, i32 %tid,
          <4 x float> %v3, i1 true)
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare void @feme.cpu.image.store.2d.v4f32(ptr, i32, i32, i32, i32, <4 x float>, i1)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  // Decomposition never builds an illegal `<4 x <4 x float>>`, and the
  // scalarized call keeps its original, whole-vector `<4 x float>` Texel
  // argument type, reassembled per lane from the widened components.
  unsigned StoreCallCount = 0;
  for (Instruction &I : instructions(F)) {
    EXPECT_FALSE(I.getType()->isVectorTy() &&
                 cast<VectorType>(I.getType())->getElementType()->isVectorTy());
    auto *CI = dyn_cast<CallInst>(&I);
    if (CI && CI->getCalledFunction() &&
        CI->getCalledFunction()->getName() ==
            "feme.cpu.image.store.2d.v4f32") {
      ++StoreCallCount;
      EXPECT_TRUE(CI->getArgOperand(5)->getType()->isVectorTy());
    }
  }
  EXPECT_EQ(StoreCallCount, 4u);
}

TEST(SIMDizeTest, DecomposesInsertElementChainIntoImageStore2DMS) {
  // Roadmap H19l: `feme.cpu.image.store.2dms.v4i32`'s own `Texel` operand
  // (unlike its plain `Store2D` counterpart, already exercised by
  // `DecomposesInsertElementChainIntoImageStore` above) was never actually
  // reaching `widenImageCall` at all -- `matchImageCall`'s own `AllKinds`
  // lookup table never listed `Store2DMS`/`Store2DMSI32`, an oversight
  // from roadmap H19g's own original implementation, silently unexercised
  // until a real CTS re-run (once roadmap H19k's own `feme-cpu-linearize`
  // fix let one reach this far) confirmed every
  // `dEQP-VK.image.load_store_multisample.2d.*` case's own per-sample
  // `imageStore` call hit `feme-cpu-simdize`'s generic "used outside a
  // supported ... pattern" diagnostic. Confirmed via a real IR reduction of
  // that exact case (`glslangValidator` -> `feme-translate` ->
  // `feme-opt`'s `feme-cpu-fold-spirv-builtins,feme-cpu-prepare,...,
  // feme-cpu-linearize,feme-cpu-simdize` pipeline).
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %image_heap, i32 %image_heap_count) #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %v0 = insertelement <4 x i32> poison, i32 %tid, i32 0
      %v1 = insertelement <4 x i32> %v0, i32 %tid, i32 1
      %v2 = insertelement <4 x i32> %v1, i32 %tid, i32 2
      %v3 = insertelement <4 x i32> %v2, i32 1, i32 3
      call void @feme.cpu.image.store.2dms.v4i32(
          ptr %image_heap, i32 %image_heap_count, i32 0, i32 %tid, i32 %tid,
          i32 0, <4 x i32> %v3, i1 true)
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare void @feme.cpu.image.store.2dms.v4i32(ptr, i32, i32, i32, i32, i32, <4 x i32>, i1)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  unsigned StoreCallCount = 0;
  for (Instruction &I : instructions(F)) {
    EXPECT_FALSE(I.getType()->isVectorTy() &&
                 cast<VectorType>(I.getType())->getElementType()->isVectorTy());
    auto *CI = dyn_cast<CallInst>(&I);
    if (CI && CI->getCalledFunction() &&
        CI->getCalledFunction()->getName() ==
            "feme.cpu.image.store.2dms.v4i32") {
      ++StoreCallCount;
      EXPECT_TRUE(CI->getArgOperand(6)->getType()->isVectorTy());
    }
  }
  EXPECT_EQ(StoreCallCount, 4u);
}

// Roadmap H6n: `llvm.spv.subgroup.id` is uniform for one widened-function
// call -- "which subgroup/wave this is" is exactly "which wave-loop
// iteration this is", the same value `Env.WaveIndex` already threads
// through the wave-body interface for `WorkgroupId` (see
// `FunctionWidener::replaceGroupIdCall`) -- so it substitutes directly for
// the wave-body's own `WaveIndex` parameter rather than ever being widened.
TEST(SIMDizeTest, ReplacesSubgroupIdWithWaveIndex) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %sg = call i32 @llvm.spv.subgroup.id()
      %tid = call i32 @llvm.spv.flattened.thread.id.in.group()
      %sum = add i32 %tid, %sg
      ret void
    }
    declare i32 @llvm.spv.subgroup.id()
    declare i32 @llvm.spv.flattened.thread.id.in.group()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  std::optional<WaveBodyEnv> Env = getWaveBodyEnv(*F);
  ASSERT_TRUE(Env);
  bool FoundSubgroupIdCall = false;
  bool FoundWideAddUsingWaveIndex = false;
  for (Instruction &I : instructions(F)) {
    if (auto *CI = dyn_cast<CallInst>(&I))
      if (Function *Callee = CI->getCalledFunction())
        if (Callee->getIntrinsicID() == Intrinsic::spv_subgroup_id)
          FoundSubgroupIdCall = true;
    if (auto *BO = dyn_cast<BinaryOperator>(&I)) {
      if (BO->getOpcode() == Instruction::Add && BO->getType()->isVectorTy()) {
        for (Value *Op : BO->operands())
          if (auto *SV = dyn_cast<ShuffleVectorInst>(Op))
            if (auto *IE = dyn_cast<InsertElementInst>(SV->getOperand(0)))
              if (IE->getOperand(1) == Env->WaveIndex)
                FoundWideAddUsingWaveIndex = true;
      }
    }
  }
  EXPECT_FALSE(FoundSubgroupIdCall);
  EXPECT_TRUE(FoundWideAddUsingWaveIndex);
}

// Roadmap H6n: `llvm.spv.num.subgroups` folds directly to a compile-time
// constant -- `ceil(NumThreadsX * NumThreadsY * NumThreadsZ / WaveSize)`,
// mirroring feme/docs/FeMeCPUDesign.md's own `group = ceil(GroupSize / W)
// waves` formula -- rather than being widened or threaded through the
// wave-body interface. `hlsl.numthreads` is "10,1,1" and the wave size
// below is 4, so `ceil(10 / 4) == 3`.
TEST(SIMDizeTest, FoldsNumSubgroupsToCompileTimeConstant) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %ns = call i32 @llvm.spv.num.subgroups()
      %tid = call i32 @llvm.spv.flattened.thread.id.in.group()
      %sum = add i32 %tid, %ns
      ret void
    }
    declare i32 @llvm.spv.num.subgroups()
    declare i32 @llvm.spv.flattened.thread.id.in.group()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="10,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  bool FoundNumSubgroupsCall = false;
  bool FoundWideAddUsingConstantThree = false;
  for (Instruction &I : instructions(F)) {
    if (auto *CI = dyn_cast<CallInst>(&I))
      if (Function *Callee = CI->getCalledFunction())
        if (Callee->getIntrinsicID() == Intrinsic::spv_num_subgroups)
          FoundNumSubgroupsCall = true;
    if (auto *BO = dyn_cast<BinaryOperator>(&I)) {
      if (BO->getOpcode() == Instruction::Add && BO->getType()->isVectorTy()) {
        for (Value *Op : BO->operands())
          if (auto *CV = dyn_cast<ConstantDataVector>(Op))
            if (CV->getSplatValue() &&
                cast<ConstantInt>(CV->getSplatValue())->equalsInt(3))
              FoundWideAddUsingConstantThree = true;
      }
    }
  }
  EXPECT_FALSE(FoundNumSubgroupsCall);
  EXPECT_TRUE(FoundWideAddUsingConstantThree);
}

// Roadmap H6o: `llvm.spv.num.workgroups` (SPIR-V's `NumWorkgroups`
// builtin, the dispatch's own grid size) is uniform for one
// widened-function call, exactly like `WorkgroupId`/`llvm.spv.group.id` --
// but, unlike `NumSubgroups` (roadmap H6n), it is a genuine *runtime*
// dispatch-time value, not a compile-time constant derivable from
// `hlsl.numthreads`. It therefore substitutes directly for the new
// `Env.GroupCountX/Y/Z` wave-body parameters (threaded through by
// `feme::cpu::EntryWrapperPass` from `FemeDispatchArgs::GroupCount`)
// rather than being widened or folded to a constant, mirroring how
// `WorkgroupId` substitutes for `Env.GroupIDX/Y/Z`.
TEST(SIMDizeTest, ReplacesNumWorkgroupsWithGroupCount) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %nwx = call i32 @llvm.spv.num.workgroups(i32 0)
      %tid = call i32 @llvm.spv.flattened.thread.id.in.group()
      %sum = add i32 %tid, %nwx
      ret void
    }
    declare i32 @llvm.spv.num.workgroups(i32)
    declare i32 @llvm.spv.flattened.thread.id.in.group()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  std::optional<WaveBodyEnv> Env = getWaveBodyEnv(*F);
  ASSERT_TRUE(Env);
  bool FoundNumWorkgroupsCall = false;
  bool FoundWideAddUsingGroupCountX = false;
  for (Instruction &I : instructions(F)) {
    if (auto *CI = dyn_cast<CallInst>(&I))
      if (Function *Callee = CI->getCalledFunction())
        if (Callee->getIntrinsicID() == Intrinsic::spv_num_workgroups)
          FoundNumWorkgroupsCall = true;
    if (auto *BO = dyn_cast<BinaryOperator>(&I)) {
      if (BO->getOpcode() == Instruction::Add && BO->getType()->isVectorTy()) {
        for (Value *Op : BO->operands())
          if (auto *SV = dyn_cast<ShuffleVectorInst>(Op))
            if (auto *IE = dyn_cast<InsertElementInst>(SV->getOperand(0)))
              if (IE->getOperand(1) == Env->GroupCountX)
                FoundWideAddUsingGroupCountX = true;
      }
    }
  }
  EXPECT_FALSE(FoundNumWorkgroupsCall);
  EXPECT_TRUE(FoundWideAddUsingGroupCountX);
}

// Roadmap H6n: a divergently-indexed `store` of a whole *vector*-typed
// value previously crashed (an `llvm::FixedVectorType::get` assertion
// failure trying to build an illegal `<4 x <4 x float>>` nested vector)
// inside the fully-generic scalarization fallback -- the only widening
// rule that applies to an ordinary `store` through an ordinary (neither
// groupshared nor `feme.cpu.masked.*`) address. This regression-tests
// that it instead clones the store once per lane, each with its own
// reassembled `<4 x float>` operand.
TEST(SIMDizeTest, ScalarizesDivergentVectorStoreOperandWithoutCrashing) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @arr = external global [4 x <4 x float>]

    define void @main() #0 {
      %tid = call i32 @llvm.spv.flattened.thread.id.in.group()
      %ptr = getelementptr [4 x <4 x float>], ptr @arr, i32 0, i32 %tid
      store <4 x float> <float 1.0, float 2.0, float 3.0, float 4.0>, ptr %ptr, align 16
      ret void
    }
    declare i32 @llvm.spv.flattened.thread.id.in.group()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  unsigned StoreCount = 0;
  for (Instruction &I : instructions(F))
    if (auto *SI = dyn_cast<StoreInst>(&I)) {
      ++StoreCount;
      EXPECT_TRUE(SI->getValueOperand()->getType()->isVectorTy());
      EXPECT_FALSE(cast<VectorType>(SI->getValueOperand()->getType())
                       ->getElementType()
                       ->isVectorTy());
    }
  EXPECT_EQ(StoreCount, 4u);
}

// (Roadmap L49) A genuinely dynamic (per-invocation) task-payload store
// offset -- here, the per-lane thread ID itself, standing in for a real
// shader's `gl_LocalInvocationIndex`-indexed payload access once
// `CanonicalizeStagePass` (roadmap L47) has resolved it -- must be widened
// into a real `<4 x i32>` vector by `widenMaskedTaskPayloadStore`, not kept
// scalar: before this fix, a non-`Constant` `Offset` was passed through
// unchanged, which is not even a valid reference once `SIMDizePass` has
// built an entirely new, widened function (the raw `Value` was never
// cloned/widened into it).
TEST(SIMDizeTest, WidensDynamicTaskPayloadStoreOffset) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %tidf = uitofp i32 %tid to float
      call void @feme.stage.task.payload.store.f32(i32 %tid, float %tidf)
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare void @feme.stage.task.payload.store.f32(i32, float)
    attributes #0 = { "hlsl.shader"="amplification" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  LinearizePass().run(*M, MAM);
  SIMDizePass(4).run(*M, MAM);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  bool FoundWidenedStore = false;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    if (!CI || !CI->getCalledFunction())
      continue;
    if (!CI->getCalledFunction()->getName().starts_with(
            "feme.cpu.masked.task.payload.store"))
      continue;
    FoundWidenedStore = true;
    Value *Offset = CI->getArgOperand(0);
    ASSERT_TRUE(isa<FixedVectorType>(Offset->getType()));
    EXPECT_EQ(cast<FixedVectorType>(Offset->getType())->getNumElements(), 4u);
    EXPECT_EQ(CI->getCalledFunction()->getName(),
              "feme.cpu.masked.task.payload.store.v4i32.v4f32");
  }
  EXPECT_TRUE(FoundWidenedStore);
}

// (Roadmap L49) The load-side counterpart of
// `WidensDynamicTaskPayloadStoreOffset` above: `widenStageOp`'s own
// `TaskPayloadLoad` handling must likewise only keep `offset` scalar when
// it really is a compile-time `Constant`, widening it into a real
// `<4 x i32>` vector otherwise (and mangling the resulting callee name by
// both the (unwidened) result type and the (widened) offset type
// independently, per `getOrInsertStageOp`'s own new `TaskPayloadLoad`
// special case).
TEST(SIMDizeTest, WidensDynamicTaskPayloadLoadOffset) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %v = call float @feme.stage.task.payload.load.f32(i32 %tid)
      call void @feme.stage.task.payload.store.f32(i32 0, float %v)
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare float @feme.stage.task.payload.load.f32(i32)
    declare void @feme.stage.task.payload.store.f32(i32, float)
    attributes #0 = { "hlsl.shader"="amplification" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  LinearizePass().run(*M, MAM);
  SIMDizePass(4).run(*M, MAM);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  bool FoundWidenedLoad = false;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    if (!CI || !CI->getCalledFunction())
      continue;
    if (!CI->getCalledFunction()->getName().starts_with(
            "feme.stage.task.payload.load"))
      continue;
    FoundWidenedLoad = true;
    Value *Offset = CI->getArgOperand(0);
    ASSERT_TRUE(isa<FixedVectorType>(Offset->getType()));
    EXPECT_EQ(cast<FixedVectorType>(Offset->getType())->getNumElements(), 4u);
    ASSERT_TRUE(isa<FixedVectorType>(CI->getType()));
    EXPECT_EQ(CI->getCalledFunction()->getName(),
              "feme.stage.task.payload.load.v4f32.v4i32");
  }
  EXPECT_TRUE(FoundWidenedLoad);
}

// Roadmap L7s: `llvm.spv.subgroup.local.invocation.id` (SPIR-V's own
// per-lane subgroup-invocation-index builtin, `gl_SubgroupInvocationID`) is
// `llvm.dx.wave.getlaneindex`'s exact twin -- both classify as
// `BuiltinCallKind::LaneIndex` and are unconditionally widened into a
// `feme.cpu.builtin.lane_index` call regardless of their own uniformity
// classification. Before this fix, `feme::cpu::computeWaveUniformity`
// (WaveUniformity.cpp) was missing a `NeverUniform` case for the SPIR-V
// intrinsic (unlike its DXIL sibling, which was already present), so a
// purely-arithmetic consumer of its scalar result -- e.g. `urem`, computing
// `gl_SubgroupInvocationID % 32` the way a manual/"software" subgroup ballot
// does (see `dEQP-VK.subgroups.basic.compute.subgroupelect`'s own
// `sharedMemoryBallot` helper) -- was left classified uniform and so never
// widened, even though the call it read from was unconditionally replaced
// with a genuinely per-lane vector value: the leftover scalar `urem` ended
// up reading a poisoned, since-erased operand, silently producing wrong
// results (not a crash) rather than the correct widened computation.
TEST(SIMDizeTest, WidensArithmeticConsumingSubgroupLocalInvocationId) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %id = call i32 @llvm.spv.subgroup.local.invocation.id()
      %bit = urem i32 %id, 32
      ret void
    }
    declare i32 @llvm.spv.subgroup.local.invocation.id()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  bool FoundWideUrem = false;
  for (Instruction &I : instructions(F)) {
    auto *BO = dyn_cast<BinaryOperator>(&I);
    if (!BO || BO->getOpcode() != Instruction::URem)
      continue;
    FoundWideUrem = true;
    EXPECT_TRUE(BO->getType()->isVectorTy());
    // Neither operand should be `poison`: both must have been widened
    // together, the operand tracing all the way back to the (also-widened)
    // lane-index builtin call rather than a dangling, since-erased scalar.
    for (Value *Op : BO->operands())
      EXPECT_FALSE(isa<PoisonValue>(Op));
  }
  EXPECT_TRUE(FoundWideUrem);
}

TEST(SIMDizeTest, WidensVectorAllEqualFeedingUniformSelect) {
  // Roadmap L7t: `subgroupAllEqual`/`WaveActiveAllEqual` over a genuinely
  // per-lane-divergent vector operand (`bvec2`/`ivec3`/`vec4`/...) is the
  // one `WaveCallKind` whose own result type mirrors its operand's arity
  // (`int_spv_wave_all_equal`'s `LLVMScalarOrSameVectorWidth<0,
  // llvm_i1_ty>` -- see `widenWaveCall`'s own comment): a vector operand
  // yields a *vector* `<N x i1>` result, immediately folded down to a
  // single scalar `i1` by a separate `llvm.vector.reduce.and` call (the
  // shape `AllEqualConversionPattern` in SPIRVToLLVMPatterns.cpp always
  // emits). `subgroupAllEqual`'s own result stays wave-uniform regardless
  // of its operand's divergence (see `WaveUniformity.cpp`'s
  // `AlwaysUniform` override for `spv_wave_all_equal`), so a real
  // `tempRes |= subgroupAllEqual(valueEqual) ? 0x8 : 0x0`-shaped consumer
  // (a `select` whose condition is this uniform reduce-and result, but
  // whose true/false arms are both plain constants, so the whole `select`
  // is itself uniform too) is left "exactly as it is" by
  // `widenInstruction`'s generic uniform fallback -- meaning it never
  // queries `Widened`, and needs the reduce-and's own *raw* SSA use fixed
  // up directly, not merely recorded in the `Widened` map the way a
  // divergent consumer resolves it. Reduced from a real
  // `dEQP-VK.subgroups.vote.compute.subgroupallequal_bvec2` "0 / 7 values
  // passed" runtime-verification failure (an earlier, now-corrected fix
  // attempt crashed instead, on a `replaceAllUsesWith` of `CI`'s own
  // `<2 x i1>` type with a scalar `i1`; see `agent_thoughts.md`).
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %lane0 = icmp eq i32 %tid, 0
      %lane1 = icmp eq i32 %tid, 1
      %v0 = insertelement <2 x i1> poison, i1 %lane0, i32 0
      %valueEqual = insertelement <2 x i1> %v0, i1 %lane1, i32 1
      %componentEqual = call <2 x i1> @llvm.spv.wave.all.equal.v2i1(<2 x i1> %valueEqual)
      %allEqual = call i1 @llvm.vector.reduce.and.v2i1(<2 x i1> %componentEqual)
      %sel = select i1 %allEqual, i32 8, i32 0
      %res = or i32 %sel, 1
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare <2 x i1> @llvm.spv.wave.all.equal.v2i1(<2 x i1>)
    declare i1 @llvm.vector.reduce.and.v2i1(<2 x i1>)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  // Never build an illegal vector-of-vector type, and never leave a
  // dangling `llvm.spv.wave.all.equal`/`llvm.vector.reduce.and` call
  // behind (both must be fully lowered/widened away).
  bool FoundSelect = false;
  for (Instruction &I : instructions(F)) {
    EXPECT_FALSE(I.getType()->isVectorTy() &&
                 cast<VectorType>(I.getType())->getElementType()->isVectorTy());
    if (auto *RCI = dyn_cast<CallInst>(&I)) {
      Function *Callee = RCI->getCalledFunction();
      EXPECT_FALSE(Callee &&
                   (Callee->getIntrinsicID() == Intrinsic::vector_reduce_and ||
                    Callee->getIntrinsicID() == Intrinsic::spv_wave_all_equal));
    }
    // The `select`'s own condition must be a genuine, real boolean value
    // -- never `poison` from a since-erased `llvm.vector.reduce.and` call
    // whose only use (this `select`) was never fixed up.
    if (auto *Sel = dyn_cast<SelectInst>(&I)) {
      FoundSelect = true;
      EXPECT_FALSE(isa<PoisonValue>(Sel->getCondition()));
    }
  }
  EXPECT_TRUE(FoundSelect);
}

// Roadmap H97: `FunctionWidener::widenMaskedAllocaGEP` (the widening rule
// for any `getelementptr` chained off a `feme.cpu.masked.load`/`.store`-
// touched local -- see `widenMaskedAlloca`'s own comment) copied every one
// of that GEP's *index* operands unchanged from the not-yet-widened
// function, on the assumption that a masked-alloca's own indexing is
// always lane-uniform (its own motivating case: a lane-uniform loop index
// into a `Function`-storage matrix local). That assumption does not hold
// when the index is itself genuinely divergent -- e.g. a per-lane vertex
// index reading back a small per-vertex array a vertex shader stored
// through earlier in the same function (`dEQP-VK.rasterization.culling.
// primitive_id`'s own real shape, reduced here) -- so the stale,
// not-widened index `Value*` from the soon-to-be-discarded old function
// silently became `poison` once that function's own dead instructions
// were erased, producing a `getelementptr`/`llvm.masked.gather` whose
// address is `poison` for every lane and crashing with a bare `SIGSEGV`
// at runtime (no diagnostic at all -- this was one of the four "new
// crash/hang bugs" roadmap milestone H97 set out to triage). The fix
// mirrors `widenGroupSharedGEP`'s own index handling: substitute an
// index's own widened `<W x T>` form when one exists, exactly like every
// other divergent operand in this file, rather than assuming every index
// here is uniform.
TEST(SIMDizeTest, WidensDivergentIndexIntoMaskedAllocaArray) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %out) #0 {
    entry:
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %idx = urem i32 %tid, 3
      %a = alloca [3 x i32], align 4
      %p0 = getelementptr [3 x i32], ptr %a, i32 0, i32 0
      call void @feme.cpu.masked.store.i32(i32 10, ptr %p0, i32 4, i1 true)
      %p1 = getelementptr [3 x i32], ptr %a, i32 0, i32 1
      call void @feme.cpu.masked.store.i32(i32 20, ptr %p1, i32 4, i1 true)
      %p2 = getelementptr [3 x i32], ptr %a, i32 0, i32 2
      call void @feme.cpu.masked.store.i32(i32 30, ptr %p2, i32 4, i1 true)
      %addr = getelementptr [3 x i32], ptr %a, i32 0, i32 %idx
      %val = call i32 @feme.cpu.masked.load.i32(ptr %addr, i32 4, i1 true, i32 0)
      %off = zext i32 %tid to i64
      %outp = getelementptr i32, ptr %out, i64 %off
      store i32 %val, ptr %outp
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare void @feme.cpu.masked.store.i32(i32, ptr, i32, i1)
    declare i32 @feme.cpu.masked.load.i32(ptr, i32, i1, i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  // The widened gather reading the array back must never end up with a
  // `poison` address operand -- every operand of every `getelementptr`
  // feeding it must be a real value, not a since-erased dangling one.
  bool FoundGather = false;
  for (Instruction &I : instructions(F)) {
    if (auto *GEP = dyn_cast<GetElementPtrInst>(&I))
      for (Value *Idx : GEP->indices())
        EXPECT_FALSE(isa<PoisonValue>(Idx));
    auto *CI = dyn_cast<CallInst>(&I);
    if (CI && CI->getCalledFunction() &&
        CI->getCalledFunction()->getIntrinsicID() ==
            Intrinsic::masked_gather) {
      FoundGather = true;
      EXPECT_FALSE(isa<PoisonValue>(CI->getArgOperand(0)));
    }
  }
  EXPECT_TRUE(FoundGather);
}

// Roadmap L134(c): `FunctionWidener::widenInstruction`'s ordinary
// `UI.isDivergentAtDef` uniformity gate cannot see that an
// `extractelement`'s vector operand -- a `load` through a `MaskedAllocas`
// base that looks uniform to that same naive analysis (its own address
// is uniform, exactly why `widenMaskedAllocaLoad` is exempted from this
// gate in the first place) -- carries genuinely per-lane-divergent
// *values*, only a uniform *address*. Left to fall through to the
// general gate, this `extractelement` used to be misclassified "uniform:
// leave it exactly as it is" and never rewritten: a dangling reference to
// the load once `widenMaskedAllocaLoad` erases it, silently replaced with
// `poison` by `eraseFromParent`. Found reducing `dEQP-VK.draw.renderpass.
// multiple_interpolation.*`'s own all-transparent-black-pixel failure (a
// fragment shader's local `vec4[4]` interpolation-qualifier lookup table,
// assembled from four separately-declared, per-lane-divergent varyings,
// then read back through a single uniform push-constant-derived index)
// to this exact shape.
TEST(SIMDizeTest, DecomposesExtractElementFromUniformlyIndexedMaskedAllocaLoad) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %out, i32 %index) #0 {
    entry:
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %tidf = sitofp i32 %tid to float
      %v0 = insertelement <4 x float> poison, float %tidf, i32 0
      %v1 = insertelement <4 x float> poison, float 0.0, i32 0
      %a = alloca [2 x <4 x float>], align 4
      %p0 = getelementptr [2 x <4 x float>], ptr %a, i32 0, i32 0
      store <4 x float> %v0, ptr %p0, align 4
      %p1 = getelementptr [2 x <4 x float>], ptr %a, i32 0, i32 1
      store <4 x float> %v1, ptr %p1, align 4
      %elt = getelementptr [2 x <4 x float>], ptr %a, i32 0, i32 %index
      %v = load <4 x float>, ptr %elt, align 4
      %e0 = extractelement <4 x float> %v, i32 0
      %e1 = extractelement <4 x float> %v, i32 1
      %off = zext i32 %tid to i64
      %outp = getelementptr float, ptr %out, i64 %off
      store float %e0, ptr %outp, align 4
      %sum = fadd float %e0, %e1
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  // Neither `extractelement` may end up reading out of `poison` -- the
  // exact shape a dangling reference to the erased `load` took before
  // this fix.
  unsigned FoundExtract = 0;
  for (Instruction &I : instructions(F)) {
    if (auto *EE = dyn_cast<ExtractElementInst>(&I)) {
      EXPECT_FALSE(isa<PoisonValue>(EE->getVectorOperand()));
      ++FoundExtract;
    }
  }
  EXPECT_GT(FoundExtract, 0u);
}

// Roadmap L118: `FunctionWidener::widenMaskedStore`'s own governing mask
// must be `Env.EntryMask`, not `Env.SideEffectMask`, whenever the masked
// store's own address is a `MaskedAllocas`-tracked local variable. Unlike
// a genuine device-visible write (a groupshared/resource store another
// invocation's own load could observe, which `SideEffectMask` correctly
// excludes a helper invocation from ever performing), a `MaskedAllocas`
// base is one invocation's own private local storage -- invisible to
// every other invocation regardless of live/helper status -- so masking
// its write with `SideEffectMask` incorrectly skips a helper invocation's
// write to *its own* copy, corrupting that same invocation's later read
// of it (found root-causing a real CTS regression, `dEQP-VK.graphicsfuzz.
// cov-function-loop-condition-constant-array-always-false`; see roadmap
// C8b/L118's own text and `agent_thoughts.md` for the full reduction via
// runtime instrumentation).
TEST(SIMDizeTest, MaskedAllocaStoreUsesEntryMaskNotSideEffectMask) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(i1 %m) #0 {
    entry:
      %a = alloca [2 x i32], align 4
      %p0 = getelementptr [2 x i32], ptr %a, i32 0, i32 0
      call void @feme.cpu.masked.store.i32(i32 1, ptr %p0, i32 4, i1 %m)
      %p1 = getelementptr [2 x i32], ptr %a, i32 0, i32 1
      %val = call i32 @feme.cpu.masked.load.i32(ptr %p1, i32 4, i1 true, i32 0)
      ret void
    }
    declare void @feme.cpu.masked.store.i32(i32, ptr, i32, i1)
    declare i32 @feme.cpu.masked.load.i32(ptr, i32, i1, i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  Argument *EntryMaskArg = nullptr;
  Argument *SideEffectMaskArg = nullptr;
  for (Argument &Arg : F->args()) {
    if (Arg.getName() == "wave_entry_mask")
      EntryMaskArg = &Arg;
    else if (Arg.getName() == "wave_sideeffect_mask")
      SideEffectMaskArg = &Arg;
  }
  ASSERT_TRUE(EntryMaskArg);
  ASSERT_TRUE(SideEffectMaskArg);

  // Find the `llvm.masked.scatter` this masked store widened into, and
  // confirm its mask operand's own `and` traces back to `wave_entry_mask`,
  // never to `wave_sideeffect_mask`.
  CallInst *Scatter = nullptr;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    if (CI && CI->getCalledFunction() &&
        CI->getCalledFunction()->getIntrinsicID() ==
            Intrinsic::masked_scatter)
      Scatter = CI;
  }
  ASSERT_TRUE(Scatter);
  Value *MaskOperand = Scatter->getArgOperand(2);
  auto *AndInst = dyn_cast<Instruction>(MaskOperand);
  ASSERT_TRUE(AndInst);
  EXPECT_EQ(AndInst->getOpcode(), Instruction::And);
  EXPECT_TRUE(llvm::is_contained(AndInst->operands(), EntryMaskArg));
  EXPECT_FALSE(llvm::is_contained(AndInst->operands(), SideEffectMaskArg));
}

// Roadmap H107: a `feme.cpu.masked.load`/`.store` call is *unconditionally*
// widened into a real `<W x T>` `llvm.masked.gather`/`.scatter`
// (`widenMaskedLoad`'s own comment notwithstanding, unlike the sibling
// elementwise-vectorizable-intrinsic case `LeavesUniformVectorizableIntrinsicCallUnchanged`
// above gates on `UI.isDivergentAtDef`), even when `UI.isDivergentAtDef`
// proves the call's own result is uniform -- so a `phi` merging that
// result with another uniform value (this pass's own analysis correctly
// leaves such a `phi` scalar and unwidened, since every active lane
// genuinely agrees) must still read back the *real* uniform value, not a
// `poison` one silently substituted by this pass's own final "sever every
// remaining `ToErase` use" cleanup. Reduced from a real
// `dEQP-VK.mesh_shader.ext.api.draw*with_task_shader*` CTS failure (44
// cases): a task shader's own `EmitMeshTasksEXT(pc.one, pc.one, pc.one)`
// read a `poison` `pc.one` -- itself gathered under a divergent-*shaped*
// but dynamically-uniform `if (pc.dimCoord == ...)` chain -- instead of
// the real, uniform push-constant value, so every task workgroup silently
// requested zero mesh workgroups (see `agent_thoughts.md` for the full
// reduction).
TEST(SIMDizeTest, ReadsBackRealUniformValueThroughAMaskedLoadFeedingAnUnwidenedPhi) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %g, ptr %out, i32 %uniform_bound) #0 {
    entry:
      %cond = icmp ult i32 %uniform_bound, 100
      br i1 %cond, label %then, label %else
    then:
      %masked = call i32 @feme.cpu.masked.load.i32(ptr %g, i32 4, i1 true, i32 0)
      br label %merge
    else:
      br label %merge
    merge:
      %val = phi i32 [ %masked, %then ], [ 0, %else ]
      store i32 %val, ptr %out
      ret void
    }
    declare i32 @feme.cpu.masked.load.i32(ptr, i32, i1, i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  // `%val`'s merge phi is uniform (the branch condition and both incoming
  // values are workgroup-uniform), so it must stay a plain, unwidened
  // scalar phi -- but whichever value it reads from the (now-widened,
  // gather-based) `then` edge must be a real extraction, never `poison`.
  bool FoundUniformPHI = false;
  for (Instruction &I : instructions(F)) {
    auto *PN = dyn_cast<PHINode>(&I);
    if (!PN || PN->getType()->isVectorTy())
      continue;
    FoundUniformPHI = true;
    for (Value *Incoming : PN->incoming_values())
      EXPECT_FALSE(isa<PoisonValue>(Incoming));
  }
  EXPECT_TRUE(FoundUniformPHI);
}

// Roadmap L118: the recovery `ReadsBackRealUniformValueThroughAMaskedLoad
// FeedingAnUnwidenedPhi` above exercises always extracted a *hardcoded*
// lane 0 of the widened masked-load result, which is only a safe stand-in
// for "some real, active lane" in a compute/task/mesh shader, whose
// `EntryMask` lane 0 is always a real invocation (`buildEntryMask`'s own
// `WavesPerGroup` loop bound). A fragment shader's own per-quad
// `EntryMask` (`FragmentWrapper.cpp`'s `buildQuadMaskValue`) can leave
// lane 0 itself inactive (a "helper" invocation), so hardcoding lane 0
// here can broadcast a masked-off passthru/garbage value instead of a
// real one -- found root-causing a real CTS regression, see roadmap
// C8b/L118's own text. The fix derives the lane to extract from
// `EntryMask` itself (this pass's own `wave_entry_mask` parameter, always
// real in every stage) instead of assuming lane 0.
TEST(SIMDizeTest, RecoversUniformValueFromEntryMaskDerivedLaneNotHardcodedLaneZero) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %g, ptr %out, i32 %uniform_bound) #0 {
    entry:
      %cond = icmp ult i32 %uniform_bound, 100
      br i1 %cond, label %then, label %else
    then:
      %masked = call i32 @feme.cpu.masked.load.i32(ptr %g, i32 4, i1 true, i32 0)
      br label %merge
    else:
      br label %merge
    merge:
      %val = phi i32 [ %masked, %then ], [ 0, %else ]
      store i32 %val, ptr %out
      ret void
    }
    declare i32 @feme.cpu.masked.load.i32(ptr, i32, i1, i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  // Find the `.uniform`-named `extractelement` the stale-use recovery
  // built for the merge phi's `then`-edge incoming value, and confirm its
  // lane index is a genuinely computed value (traceable back to
  // `wave_entry_mask` through a `cttz` over its bitcast-to-integer form),
  // never a bare constant -- the exact distinction between "trust
  // whichever lane `EntryMask` proves real" (the fix) and "always trust
  // lane 0" (the bug).
  ExtractElementInst *Recovery = nullptr;
  for (Instruction &I : instructions(F)) {
    auto *EE = dyn_cast<ExtractElementInst>(&I);
    if (EE && EE->getName().ends_with(".uniform"))
      Recovery = EE;
  }
  ASSERT_TRUE(Recovery);
  Value *Index = Recovery->getIndexOperand();
  EXPECT_FALSE(isa<ConstantInt>(Index));

  // The index must ultimately derive from a `cttz` over `wave_entry_mask`
  // (possibly through a `zext`/`trunc`), not from any other value -- a
  // loose "not a constant" check alone would also accept an unrelated,
  // equally-wrong computation.
  auto *Cast = dyn_cast<CastInst>(Index);
  ASSERT_TRUE(Cast);
  auto *Cttz = dyn_cast<IntrinsicInst>(Cast->getOperand(0));
  ASSERT_TRUE(Cttz);
  EXPECT_EQ(Cttz->getIntrinsicID(), Intrinsic::cttz);
}

// Roadmap H111(b): `FunctionWidener::widenMaskedAlloca` gives a
// `MaskedAllocas`-tracked local real per-lane storage (a distinct
// `WaveSize`-element array, one slot per lane) precisely because some
// masked load/store elsewhere proves at least one lane's own value
// through that address can genuinely differ from another lane's. But an
// *unconditional* store into that same local -- e.g. a single whole-array
// constant initializer, run identically (and redundantly) by every lane,
// exactly like `dEQP-VK.mesh_shader.ext.smoke.*.fullscreen_gradient`'s own
// mesh shader's function-local `const float4 positions[4] = {...}` -- is
// itself provably uniform, so the general "uniform: leave it exactly as
// it is" gate in `widenInstruction` used to leave it as the single,
// original scalar store it always was, now writing into what has become
// only *one* lane's own separate copy (`widenMaskedAlloca`'s new `<W x
// ptr>` collapses to a single scalar pointer only via the "leftover stale
// use" recovery in `widen()`'s own final cleanup loop, which always picks
// lane 0). Every other lane's own copy was left as uninitialized stack
// garbage, silently corrupting any later masked read of it (reduced from
// a real CTS failure whose mesh shader read back well-formed data for one
// of its two function-local arrays and garbage for the other, depending
// on unrelated stack layout). The fix (`widenMaskedAllocaStore`) executes
// this store once per lane, into that lane's own real address, exactly
// like a genuinely masked store with an all-true predicate would.
TEST(SIMDizeTest, ReplicatesUniformStoreIntoEveryLaneOfAMaskedAllocaArray) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %out) #0 {
    entry:
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %a = alloca [4 x i32], align 4
      store [4 x i32] [i32 10, i32 20, i32 30, i32 40], ptr %a, align 4
      %addr = getelementptr [4 x i32], ptr %a, i32 0, i32 %tid
      %val = call i32 @feme.cpu.masked.load.i32(ptr %addr, i32 4, i1 true, i32 0)
      %off = zext i32 %tid to i64
      %outp = getelementptr i32, ptr %out, i64 %off
      store i32 %val, ptr %outp
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare i32 @feme.cpu.masked.load.i32(ptr, i32, i1, i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  // The array's constant initializer must be stored once per lane (one
  // real `store` per lane's own extracted address), not just once total
  // -- the exact distinction between "only lane 0's copy is initialized"
  // (the bug) and "every lane's own copy is initialized" (the fix). Each
  // such store's value operand stays the *whole*, unwidened `[4 x i32]`
  // constant (this test's store is uniform, so `widenMaskedAllocaStore`
  // never needs to decompose it into per-lane components -- it only
  // needs to run it once per lane's own address).
  unsigned StoreCount = 0;
  bool FoundGather = false;
  for (Instruction &I : instructions(F)) {
    if (auto *SI = dyn_cast<StoreInst>(&I)) {
      if (isa<ConstantArray>(SI->getValueOperand()) ||
          isa<ConstantDataArray>(SI->getValueOperand()))
        ++StoreCount;
    }
    auto *CI = dyn_cast<CallInst>(&I);
    if (CI && CI->getCalledFunction() &&
        CI->getCalledFunction()->getIntrinsicID() == Intrinsic::masked_gather)
      FoundGather = true;
  }
  EXPECT_EQ(StoreCount, 4u);
  EXPECT_TRUE(FoundGather);
}

// Roadmap ENV5(b): `dEQP-VK.spirv_assembly.instruction.compute.
// memory_access.{volatile,aligned_volatile}` reduce to this shape -- an
// unconditional, *not itself* masked `store`/`load` pair round-tripping a
// genuinely per-lane-divergent value (here, a thread-ID-derived one, like
// `WidensPHIMergingMaskedAllocaLoad` above) through one uniform-looking
// local, except the store/load are themselves `volatile`. `collectMaskedAllocas`
// used to gate this detection on `StoreInst::isSimple()` (`!isVolatile() &&
// !isAtomic()`), which silently excluded a `Volatile`-decorated store from
// ever being recognised as a `MaskedAllocas` base in the first place --
// `widen()`'s own masked-alloca store/load dispatch gates repeated the same
// mistake. Left unfixed, `%local`'s address stayed a single shared scalar
// pointer broadcast to every lane, so all four lanes' `store volatile`s
// wrote the same address in sequence and the trailing `load` read back only
// the last lane's value, instead of each lane reading its own. The fix
// replaces each `isSimple()`/`!isSimple()` gate relevant to this shape with
// `!isAtomic()` (a real atomic read-modify-write remains unmodeled and is
// still excluded), since a `Volatile` store/load is an entirely ordinary,
// non-atomic `StoreInst`/`LoadInst` for the purposes of this analysis.
TEST(SIMDizeTest, WidensVolatileStoreLoadRoundTripOfADivergentValue) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %out) #0 {
      %local = alloca float
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %tidf = sitofp i32 %tid to float
      store volatile float %tidf, ptr %local
      %loaded = load volatile float, ptr %local
      %use = fadd float %loaded, 1.000000e+00
      %off = zext i32 %tid to i64
      %outp = getelementptr float, ptr %out, i64 %off
      store float %use, ptr %outp
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  // `%local` must be widened into real, distinct per-lane storage: four
  // real `volatile` stores (one per lane's own extracted address, each
  // storing that lane's own scalar value, not a shared/broadcast one) and
  // four real `volatile` loads feeding a genuinely widened `<4 x float>`
  // `fadd` -- not a single scalar store/load pair left untouched because
  // `isSimple()` hid this local from `MaskedAllocas` in the first place.
  unsigned VolatileStoreCount = 0;
  unsigned VolatileLoadCount = 0;
  bool FoundWideFAdd = false;
  auto *WideFloatTy = FixedVectorType::get(Type::getFloatTy(Ctx), 4);
  for (Instruction &I : instructions(F)) {
    if (auto *SI = dyn_cast<StoreInst>(&I))
      if (SI->isVolatile() && SI->getValueOperand()->getType()->isFloatTy())
        ++VolatileStoreCount;
    if (auto *LI = dyn_cast<LoadInst>(&I))
      if (LI->isVolatile() && LI->getType()->isFloatTy())
        ++VolatileLoadCount;
    if (I.getOpcode() == Instruction::FAdd && I.getType() == WideFloatTy)
      FoundWideFAdd = true;
  }
  EXPECT_EQ(VolatileStoreCount, 4u);
  EXPECT_EQ(VolatileLoadCount, 4u);
  EXPECT_TRUE(FoundWideFAdd);
}

TEST(SIMDizeTest, ScalarizesUniformAtomicResourceCall) {
  // Roadmap H146: `Out[0].IncrementCounter()` and similar
  // fully-compile-time-uniform `feme.cpu.resource.atomic.*` calls (a
  // constant descriptor index, byte offset, and stored value, called
  // unconditionally by every lane) must still execute once per active
  // lane -- exactly like a groupshared `atomicrmw` (see
  // `ScalarizesAtomicRMWFallback` above) -- rather than being left as a
  // single scalar call the way an idempotent uniform load/store safely
  // can be. Before this fix, `widenResourceCall`'s own uniformity check
  // did not distinguish an atomic call from a load/store, so a uniform
  // atomic call was left completely unwidened, undercounting its effect
  // by a factor of the wave's own active-lane count.
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %resource_heap, i32 %resource_heap_count) #0 {
      %r = call i32 @feme.cpu.resource.atomic.add.raw.i32(
          ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 0, i32 1,
          i1 true)
      ret void
    }
    declare i32 @feme.cpu.resource.atomic.add.raw.i32(ptr, i32, i32, i64, i32, i1)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  // Every lane must get its own clone of the atomic call -- four total,
  // not one -- even though the call's own operands (descriptor index,
  // offset, stored value) are all compile-time constants and thus
  // classified uniform.
  unsigned AtomicCallCount = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    if (CI && CI->getCalledFunction() &&
        CI->getCalledFunction()->getName() ==
            "feme.cpu.resource.atomic.add.raw.i32")
      ++AtomicCallCount;
  }
  EXPECT_EQ(AtomicCallCount, 4u);
}

TEST(SIMDizeTest, ScalarizesUniformImageAtomicCall) {
  // Roadmap H166: a storage-image atomic every lane performs identically
  // (a compile-time-constant descriptor index, coordinate, and stored
  // value, called unconditionally by every lane) must still execute once
  // per active lane -- exactly like a uniform resource-heap atomic
  // (`ScalarizesUniformAtomicResourceCall` above, roadmap H146) -- rather
  // than being left as a single scalar call. Before this fix,
  // `widenImageCall`'s early-return took no account of
  // `MatchedImageCall::AtomicValue`, so a uniform image atomic
  // (`InterlockedAdd(Tex2D[uint2(0, 0)], 1u)`) was left completely
  // unwidened, undercounting its effect by a factor of the wave's own
  // active-lane count.
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %image_heap, i32 %image_heap_count) #0 {
      %r = call i32 @feme.cpu.image.atomic.add.2d.i32(
          ptr %image_heap, i32 %image_heap_count, i32 0, i32 0, i32 0, i32 1,
          i1 true)
      ret void
    }
    declare i32 @feme.cpu.image.atomic.add.2d.i32(ptr, i32, i32, i32, i32, i32, i1)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  // Every lane must get its own clone of the atomic call -- four total,
  // not one -- even though the call's own operands (descriptor index,
  // coordinate, stored value) are all compile-time constants and thus
  // classified uniform.
  unsigned AtomicCallCount = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    if (CI && CI->getCalledFunction() &&
        CI->getCalledFunction()->getName() == "feme.cpu.image.atomic.add.2d.i32")
      ++AtomicCallCount;
  }
  EXPECT_EQ(AtomicCallCount, 4u);
}

TEST(SIMDizeTest, WidensDivergentQueryLevelsCallWithNoMaskOperand) {
  // Roadmap L267: `feme.cpu.image.querylevels.i32`/
  // `feme.cpu.image.querysamples.i32` (`createQueryLevels`/
  // `createQuerySamples`, `ImageCalls.cpp`) are the sole
  // `feme.cpu.image.*` kinds with no trailing mask operand at all --
  // before this fix, `widenImageCall` unconditionally treated a call's
  // own last operand as a mask (`MaskIdx = CI.arg_size() - 1`), so a
  // divergent `%image_index` here (this call's own actual last operand)
  // was silently dropped from the generic per-operand widening loop and
  // the rebuilt scalar call instead got a wrongly-typed `i1` lane-mask
  // value appended as its own third operand, producing an ill-typed call
  // the verifier rejected outright (a real
  // `dEQP-VK.glsl.texture_functions.query.texturequerylevels.*` repro).
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %image_heap, i32 %image_heap_count) #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %levels = call i32 @feme.cpu.image.querylevels.i32(
          ptr %image_heap, i32 %image_heap_count, i32 %tid)
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare i32 @feme.cpu.image.querylevels.i32(ptr, i32, i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  // Every lane must get its own scalar `querylevels` call -- four total,
  // not one -- since `%image_index` (the divergent thread ID) differs
  // per lane; each rebuilt call must keep exactly 3 operands (image_heap,
  // image_heap_count, image_index), matching the callee's own real
  // signature, with no extraneous mask operand appended.
  unsigned QueryLevelsCallCount = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    if (CI && CI->getCalledFunction() &&
        CI->getCalledFunction()->getName() == "feme.cpu.image.querylevels.i32") {
      ++QueryLevelsCallCount;
      EXPECT_EQ(CI->arg_size(), 3u);
    }
  }
  EXPECT_EQ(QueryLevelsCallCount, 4u);
}

// Roadmap L191: the `shufflevector`/`insertelement` analogue of L134(c)
// above, but for a *different* unconditionally-decomposing producer: a
// `feme.cpu.masked.load.*` call producing a vector-typed result (roadmap
// L15's `widenMaskedLoad` vector case) always decomposes into per-
// component `llvm.masked.gather`s and erases the original call, regardless
// of whether `UI.isDivergentAtDef` judges that *call* itself divergent.
// A `shufflevector` (widening a `vec3` load result into a `vec4`) built
// directly on that masked-load result, followed by an `insertelement`
// setting the `vec4`'s fourth lane, can both be classified uniform by
// `UI.isDivergentAtDef` -- the mask governing the load's own divergence
// isn't visible to a uniformity analysis over the `shufflevector`'s/
// `insertelement`'s own operands. Left to fall through to the general
// gate, both used to be misclassified "uniform: leave it exactly as it
// is" and never rewritten: a dangling reference to the masked load once
// it is erased, silently replaced with `poison` by `eraseFromParent`.
// Found reducing `dEQP-VK.graphicsfuzz.complex-nested-loops-and-call`'s
// own all-black-pixel failure (expected red) to this exact shape: this
// shader's own `_GLF_color = vec4(data[0], 1.0)`, where `data[0]` is read
// back through a `feme.cpu.masked.load.v3f32` call whose mask happens to
// always be `true` by the time it reaches this pass (a linearized,
// already-reconverged control-flow region), rather than through any
// consuming instruction that itself becomes an ordinary divergent-scalar
// widening.
TEST(SIMDizeTest,
     DecomposesShuffleVectorAndInsertElementFromUniformlyMaskedVectorLoad) {
  LLVMContext Ctx;
  // Every value here is uniform (no thread ID, no divergent branch) --
  // `%wide`/`%color` are both classified uniform by `UI.isDivergentAtDef`,
  // exactly the condition this fix targets: a uniform-classified consumer
  // chained directly onto a masked-load call that gets unconditionally
  // decomposed/erased regardless of its own divergence. Each lane is read
  // back with an `extractelement` (already handled unconditionally by the
  // pre-existing L134(c) case, once its vector operand is present in
  // `WidenedVectorComponents`) and handed to an opaque scalar `@sink`
  // call, mirroring the real shader's own per-component stage-output-store
  // shape exactly.
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %data) #0 {
    entry:
      %v = call <3 x float> @feme.cpu.masked.load.v3f32(ptr %data, i32 4, i1 true, <3 x float> zeroinitializer)
      %wide = shufflevector <3 x float> %v, <3 x float> poison, <4 x i32> <i32 0, i32 1, i32 2, i32 poison>
      %color = insertelement <4 x float> %wide, float 1.0, i64 3
      %r = extractelement <4 x float> %color, i64 0
      %g = extractelement <4 x float> %color, i64 1
      %b = extractelement <4 x float> %color, i64 2
      %a = extractelement <4 x float> %color, i64 3
      call void @sink(float %r)
      call void @sink(float %g)
      call void @sink(float %b)
      call void @sink(float %a)
      ret void
    }
    declare void @sink(float)
    declare <3 x float> @feme.cpu.masked.load.v3f32(ptr, i32, i1, <3 x float>)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  // Without this fix, `%wide`/`%color` are themselves left completely
  // unrewritten (each classified uniform, so neither reaches
  // `widenShuffleVector`/`widenInsertElement`, nor gets erased): `%wide`
  // survives directly referencing the since-erased masked-load call
  // (`%v`), replaced with a literal `poison` operand by `eraseFromParent`
  // -- exactly the bug this fix targets. A syntactic "no `ShuffleVectorInst`/
  // `InsertElementInst` anywhere has a poison operand" sweep is too broad
  // a check here (an ordinary, unrelated per-lane splat broadcast this
  // pass builds for other values, e.g. `insertelement <4 x ptr> poison,
  // ptr %data, i64 0`, legitimately starts from `poison` too), so check
  // `%wide`/`%color` specifically by name instead: found unrewritten (and
  // poisoned) without the fix, or not found at all -- decomposed and
  // erased -- with it.
  for (Instruction &I : instructions(F)) {
    if (I.getName() != "wide" && I.getName() != "color")
      continue;
    for (Value *Op : I.operands())
      EXPECT_FALSE(isa<PoisonValue>(Op))
          << "found the original, unrewritten '" << I.getName().str()
          << "' still referencing a poison operand";
  }

  // None of the four `@sink` calls' scalar `extractelement` arguments may
  // themselves be `poison` either -- the pre-existing L134(c) case already
  // handles an `extractelement` reading a `WidenedVectorComponents`-
  // decomposed vector operand, so this also transitively exercises that
  // %color must actually have been decomposed by this fix for these
  // `extractelement`s to read real, correct per-lane data instead of
  // (before this fix) `%color`'s own single, un-widened, already-poisoned
  // operand.
  unsigned SinkCallCount = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    if (!CI || !CI->getCalledFunction() ||
        CI->getCalledFunction()->getName() != "sink")
      continue;
    ++SinkCallCount;
    EXPECT_FALSE(isa<PoisonValue>(CI->getArgOperand(0)));
  }
  EXPECT_EQ(SinkCallCount, 4u);

  bool FoundGather = false;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    if (CI && CI->getCalledFunction() &&
        CI->getCalledFunction()->getIntrinsicID() == Intrinsic::masked_gather)
      FoundGather = true;
  }
  EXPECT_TRUE(FoundGather);
}

// Roadmap L191(a): systematic audit of the L134(c)/L191 bug class found
// two more consumer shapes with the identical gap -- neither yet observed
// in a real failing CTS case, but both structurally identical to L134(c)/
// L191's own confirmed bug (an unconditionally-decomposing producer's
// erasure is driven by *shape*, not by `UI.isDivergentAtDef`, so a
// consumer `UI` separately judges uniform can still dangle). This first
// one: a `select` choosing between a decomposed masked-load vector and an
// ordinary uniform vector, itself classified uniform (a compile-time-true
// condition looks exactly as uniform to `UI` as it does to a human
// reader, even though one arm secretly depends on a per-lane-varying
// load).
TEST(SIMDizeTest, DecomposesUniformlyClassifiedSelectOverDecomposedVector) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %data) #0 {
    entry:
      %v = call <3 x float> @feme.cpu.masked.load.v3f32(ptr %data, i32 4, i1 true, <3 x float> zeroinitializer)
      %sel = select i1 true, <3 x float> %v, <3 x float> zeroinitializer
      %r = extractelement <3 x float> %sel, i64 0
      %g = extractelement <3 x float> %sel, i64 1
      %b = extractelement <3 x float> %sel, i64 2
      call void @sink(float %r)
      call void @sink(float %g)
      call void @sink(float %b)
      ret void
    }
    declare void @sink(float)
    declare <3 x float> @feme.cpu.masked.load.v3f32(ptr, i32, i1, <3 x float>)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  // As the L191 test above documents, an unrewritten `select` (left
  // uniform-classified, unrewritten) does *not* itself become a literal
  // `PoisonValue` merely because one of its own operands was RAUW'd to
  // `poison` -- the `select` instruction, and each `extractelement`
  // reading it, both remain ordinary (non-poison-typed) instructions that
  // just happen to *evaluate* to poison at runtime once the erased masked
  // load feeds them. Check `%sel` by name for a literal poison operand
  // instead, mirroring the L191 test's own "check the specific
  // unrewritten value by name" pattern.
  for (Instruction &I : instructions(F)) {
    if (I.getName() != "sel")
      continue;
    for (Value *Op : I.operands())
      EXPECT_FALSE(isa<PoisonValue>(Op))
          << "found the original, unrewritten 'sel' still referencing a "
             "poison operand";
  }

  unsigned SinkCallCount = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    if (!CI || !CI->getCalledFunction() ||
        CI->getCalledFunction()->getName() != "sink")
      continue;
    ++SinkCallCount;
    EXPECT_FALSE(isa<PoisonValue>(CI->getArgOperand(0)));
  }
  EXPECT_EQ(SinkCallCount, 3u);

  bool FoundGather = false;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    if (CI && CI->getCalledFunction() &&
        CI->getCalledFunction()->getIntrinsicID() == Intrinsic::masked_gather)
      FoundGather = true;
  }
  EXPECT_TRUE(FoundGather);
}

// Roadmap L191(a): the second new consumer-shape gap the audit found --
// a homogeneous "trivially vectorizable" intrinsic call (`llvm.fabs.v3f32`,
// same shape `LeavesUniformVectorizableIntrinsicCallUnchanged` above
// confirms is correctly left alone when genuinely uniform) taking a
// `WidenedVectorComponents`-decomposed masked-load result directly as its
// one and only argument, itself classified uniform by `UI.isDivergentAtDef`
// for the identical reason the `select` test above documents. This shape
// also exercises the one gap the audit found in the post-gate dispatch
// cascade itself: falling through to `widenElementwise`'s own
// homogeneous-intrinsic path (as it used to, unconditionally, before this
// fix) would build an illegal `<W x <3 x float>>` nested vector type,
// since that path assumes a *scalar* result/argument type -- this shape
// must instead reach `widenVectorElementwise`, which already handles a
// vector-typed homogeneous intrinsic call correctly.
TEST(SIMDizeTest,
     DecomposesUniformlyClassifiedHomogeneousIntrinsicCallOverDecomposedVector) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %data) #0 {
    entry:
      %v = call <3 x float> @feme.cpu.masked.load.v3f32(ptr %data, i32 4, i1 true, <3 x float> zeroinitializer)
      %fabs = call <3 x float> @llvm.fabs.v3f32(<3 x float> %v)
      %r = extractelement <3 x float> %fabs, i64 0
      %g = extractelement <3 x float> %fabs, i64 1
      %b = extractelement <3 x float> %fabs, i64 2
      call void @sink(float %r)
      call void @sink(float %g)
      call void @sink(float %b)
      ret void
    }
    declare void @sink(float)
    declare <3 x float> @llvm.fabs.v3f32(<3 x float>)
    declare <3 x float> @feme.cpu.masked.load.v3f32(ptr, i32, i1, <3 x float>)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  for (Instruction &I : instructions(F)) {
    if (I.getName() != "fabs")
      continue;
    for (Value *Op : I.operands())
      EXPECT_FALSE(isa<PoisonValue>(Op))
          << "found the original, unrewritten 'fabs' still referencing a "
             "poison operand";
  }

  unsigned SinkCallCount = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    if (!CI || !CI->getCalledFunction() ||
        CI->getCalledFunction()->getName() != "sink")
      continue;
    ++SinkCallCount;
    EXPECT_FALSE(isa<PoisonValue>(CI->getArgOperand(0)));
  }
  EXPECT_EQ(SinkCallCount, 3u);

  bool FoundWideFAbs = false;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    if (CI && CI->getCalledFunction() &&
        CI->getCalledFunction()->getIntrinsicID() == Intrinsic::fabs &&
        CI->getType()->isVectorTy())
      FoundWideFAbs = true;
  }
  EXPECT_TRUE(FoundWideFAbs);
}

// Roadmap L191(a): the third new consumer-shape gap the audit found -- a
// plain (non-groupshared, non-`MaskedAllocas`) `store` of a whole
// `WidenedVectorComponents`-decomposed vector value at a uniform address,
// itself classified uniform by `UI.isDivergentAtDef` (a `store`'s own
// divergence, per `WaveUniformity.cpp`'s generic rule, depends only on its
// *pointer* operand, not its stored *value* -- so a genuinely uniform
// address storing a secretly-decomposed value is classified uniform here
// exactly like the `select`/homogeneous-intrinsic-call cases above).
// Reaching the general dispatch cascade this way falls to
// `widenElementwise` -> `widenScalarizedFallback` (neither `BinaryOperator`,
// `CmpInst`, `CastInst`, `SelectInst`, nor `UnaryOperator`), which already
// handles a vector-typed *operand* (as opposed to vector-typed *result*,
// which is its usual reason for existing) correctly via
// `getVectorComponents`.
TEST(SIMDizeTest,
     DecomposesUniformlyClassifiedStoreOfDecomposedVectorAtUniformAddress) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(ptr %data, ptr %out) #0 {
    entry:
      %v = call <3 x float> @feme.cpu.masked.load.v3f32(ptr %data, i32 4, i1 true, <3 x float> zeroinitializer)
      store <3 x float> %v, ptr %out, align 4
      ret void
    }
    declare <3 x float> @feme.cpu.masked.load.v3f32(ptr, i32, i1, <3 x float>)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);
  runPass(*M);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  unsigned StoreCount = 0;
  for (Instruction &I : instructions(F)) {
    auto *SI = dyn_cast<StoreInst>(&I);
    if (!SI)
      continue;
    ++StoreCount;
    EXPECT_FALSE(isa<PoisonValue>(SI->getValueOperand()))
        << "found a store still referencing a poison operand";
  }
  // `widenScalarizedFallback`'s per-lane clone loop must have produced
  // more than one `store` -- a single, unrewritten `store <3 x float>`
  // surviving would (incorrectly) mean the original, uniform-classified
  // instruction was left completely untouched.
  EXPECT_GT(StoreCount, 1u);
}

} // namespace



// Roadmap `ENV6(b)(1)`: `widenStageOp`'s `SubpassLoad` handling keeps its
// new 4th operand (the handle's own resolved image-heap index, added by
// `SPIRVResourceLowering.cpp`'s `getOrInsertResolvedSubpassLoadFunc`)
// scalar -- exactly like `attachment_index`/`component` (operands 0/1) --
// since it is always a single value shared by every invocation, unlike
// `sample` (operand 2), which is widened whenever it is genuinely
// per-lane divergent. Before this fix, `KeepOperandScalar` only exempted
// operands 0 and 1, so this 4th operand was wrongly widened into a
// `<4 x i32>` vector too, producing a callee whose declared (scalar)
// signature didn't match its actual (vector) call operands -- caught by
// `vkCreateGraphicsPipelines`'s own descriptor-binding validation in
// `DrawTest.cpp`'s `SubpassLoadReadsBackTheDepthAttachmentItWroteWithNoIndex`
// regression, rather than this pass's own (non-existent) operand-shape
// assertion.
TEST(SIMDizeTest, KeepsSubpassLoadResolvedImageIndexOperandScalar) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %v = call float @feme.stage.subpass.load.resolved.f32(
          i32 0, i32 0, i32 %tid, i32 0)
      call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float %v, i32 0)
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare float @feme.stage.subpass.load.resolved.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "hlsl.shader"="pixel" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  LinearizePass().run(*M, MAM);
  SIMDizePass(4).run(*M, MAM);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  bool FoundWidenedCall = false;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    if (!CI || !CI->getCalledFunction())
      continue;
    if (!CI->getCalledFunction()->getName().starts_with(
            "feme.stage.subpass.load"))
      continue;
    FoundWidenedCall = true;
    ASSERT_EQ(CI->arg_size(), 4u);
    // attachment_index/component (0/1) stay scalar constants.
    EXPECT_TRUE(isa<ConstantInt>(CI->getArgOperand(0)));
    EXPECT_TRUE(isa<ConstantInt>(CI->getArgOperand(1)));
    // sample (2) is genuinely divergent, so it is widened.
    EXPECT_TRUE(isa<FixedVectorType>(CI->getArgOperand(2)->getType()));
    // The resolved image-heap index (3) stays a scalar `i32`, never a
    // widened `<4 x i32>` -- the fix this test guards.
    EXPECT_TRUE(isa<ConstantInt>(CI->getArgOperand(3)));
    EXPECT_TRUE(CI->getArgOperand(3)->getType()->isIntegerTy(32));
  }
  EXPECT_TRUE(FoundWidenedCall);
}

// `descriptorIndexing`'s `shaderInputAttachmentArrayNonUniformIndexing`: a
// `subpassInput` array indexed by a per-lane divergent value
// (`uAttachments[nonuniformEXT(i)]`) makes both `attachment_index`
// (operand 0, `InputAttachmentIndex + i`) and the resolved image-heap index
// (operand 3) divergent, so -- unlike the uniform case above -- both are
// widened to `<4 x i32>`, under a callee name distinct from the
// scalar-index overload. `component` (operand 1) stays a scalar constant.
TEST(SIMDizeTest, WidensDivergentSubpassLoadAttachmentAndResolvedIndex) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %att = add i32 1, %tid
      %res = add i32 %att, 10
      %v = call float @feme.stage.subpass.load.resolved.f32(
          i32 %att, i32 0, i32 0, i32 %res)
      %u = call float @feme.stage.subpass.load.resolved.f32(
          i32 2, i32 0, i32 0, i32 7)
      %s = fadd float %v, %u
      call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float %s, i32 0)
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare float @feme.stage.subpass.load.resolved.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "hlsl.shader"="pixel" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  LinearizePass().run(*M, MAM);
  SIMDizePass(4).run(*M, MAM);

  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  CallInst *Divergent = nullptr, *Uniform = nullptr;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    if (!CI || !CI->getCalledFunction() ||
        !CI->getCalledFunction()->getName().starts_with(
            "feme.stage.subpass.load"))
      continue;
    ASSERT_EQ(CI->arg_size(), 4u);
    (isa<ConstantInt>(CI->getArgOperand(1)) &&
             isa<ConstantInt>(CI->getArgOperand(0))
         ? Uniform
         : Divergent) = CI;
  }
  ASSERT_TRUE(Divergent);
  ASSERT_TRUE(Uniform);
  auto *V4I32 = FixedVectorType::get(Type::getInt32Ty(Ctx), 4);
  EXPECT_EQ(Divergent->getArgOperand(0)->getType(), V4I32);
  EXPECT_TRUE(isa<ConstantInt>(Divergent->getArgOperand(1)));
  EXPECT_EQ(Divergent->getArgOperand(3)->getType(), V4I32);
  EXPECT_TRUE(Uniform->getArgOperand(3)->getType()->isIntegerTy(32));
  EXPECT_NE(Divergent->getCalledFunction(), Uniform->getCalledFunction());
}