//===- EntryWrapperTest.cpp - Tests for EntryWrapperPass ------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Transforms/CPU/EntryWrapper.h"

#include "feme/Transforms/CPU/SIMDize.h"
#include "feme/Transforms/CPU/WaveLowering.h"
#include "llvm/AsmParser/Parser.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DiagnosticInfo.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PassManager.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/ModRef.h"
#include "llvm/Support/SourceMgr.h"
#include "gtest/gtest.h"

using namespace feme::cpu;
using namespace llvm;

namespace {

std::unique_ptr<Module> parseIR(LLVMContext &Ctx, StringRef Assembly) {
  SMDiagnostic Err;
  std::unique_ptr<Module> M = parseAssemblyString(Assembly, Err, Ctx);
  if (!M)
    Err.print("EntryWrapperTest", errs());
  return M;
}

TEST(EntryWrapperTest, GetEntrySymbolNameAddsPrefix) {
  EXPECT_EQ(getEntrySymbolName("main"), "feme_cpu_entry_main");
}

TEST(EntryWrapperTest, WrapsWidenedFunction) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %doubled = mul i32 %tid, 2
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="8,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  Function *Wrapper = M->getFunction("feme_cpu_entry_main");
  ASSERT_TRUE(Wrapper);
  EXPECT_EQ(Wrapper->arg_size(), 1u);
  EXPECT_TRUE(Wrapper->getArg(0)->getType()->isPointerTy());

  Function *Body = M->getFunction("main");
  ASSERT_TRUE(Body);
  EXPECT_EQ(Body->getLinkage(), GlobalValue::InternalLinkage);

  EXPECT_FALSE(verifyModule(*M, &errs()));
}

TEST(EntryWrapperTest, LeavesUnwidenedFunctionUnwrapped) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      ret void
    }
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  EntryWrapperPass().run(*M, MAM);

  EXPECT_FALSE(M->getFunction("feme_cpu_entry_main"));
  EXPECT_TRUE(M->getFunction("main"));
}

// Roadmap milestone 9: groupshared allocation (see EntryWrapper.cpp's file
// comment). A small `addrspace(3)` global fits on the wrapper's own stack.
TEST(EntryWrapperTest, AllocatesSmallGroupSharedOnStack) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @shared = internal addrspace(3) global [4 x i32] undef
    define void @main() #0 {
      %ptr = getelementptr inbounds [4 x i32], ptr addrspace(3) @shared, i32 0, i32 0
      %val = load i32, ptr addrspace(3) %ptr
      %doubled = mul i32 %val, 2
      ret void
    }
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  EXPECT_FALSE(M->getGlobalVariable("shared"));
  Function *Wrapper = M->getFunction("feme_cpu_entry_main");
  ASSERT_TRUE(Wrapper);
  bool FoundAlloca = false;
  for (Instruction &I : instructions(Wrapper))
    if (auto *AI = dyn_cast<AllocaInst>(&I)) {
      FoundAlloca = true;
      EXPECT_EQ(AI->getAllocatedType(),
                ArrayType::get(Type::getInt8Ty(Ctx), 16));
    }
  EXPECT_TRUE(FoundAlloca);
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

// Roadmap milestone 9: a `..._with_group_sync` barrier splits the wave
// body into two regions, each wrapped in its own wave loop.
TEST(EntryWrapperTest, SplitsAtGroupSyncBarrier) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @shared = internal addrspace(3) global [4 x i32] undef
    define void @main() #0 {
      %gid = call i32 @llvm.dx.group.id(i32 0)
      %ptr0 = getelementptr inbounds [4 x i32], ptr addrspace(3) @shared, i32 0, i32 0
      store i32 %gid, ptr addrspace(3) %ptr0
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      %ptr1 = getelementptr inbounds [4 x i32], ptr addrspace(3) @shared, i32 0, i32 1
      %val = load i32, ptr addrspace(3) %ptr1
      %doubled = mul i32 %val, 2
      ret void
    }
    declare i32 @llvm.dx.group.id(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  EXPECT_TRUE(M->getFunction("main.region0"));
  EXPECT_TRUE(M->getFunction("main"));

  Function *Wrapper = M->getFunction("feme_cpu_entry_main");
  ASSERT_TRUE(Wrapper);
  unsigned NumWaveLoopHeaders = 0;
  bool FoundFence = false;
  for (BasicBlock &BB : *Wrapper) {
    if (BB.getName().starts_with("wave.loop.header"))
      ++NumWaveLoopHeaders;
    for (Instruction &I : BB)
      if (isa<FenceInst>(&I))
        FoundFence = true;
  }
  EXPECT_EQ(NumWaveLoopHeaders, 2u);
  EXPECT_TRUE(FoundFence);
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

// Roadmap milestone 9: a barrier with no group-sync requirement becomes an
// in-place `fence`, needing no region split.
TEST(EntryWrapperTest, MemoryOnlyBarrierBecomesFenceWithoutSplitting) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      call void @llvm.dx.device.memory.barrier()
      %doubled = mul i32 %tid, 2
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare void @llvm.dx.device.memory.barrier()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  EXPECT_FALSE(M->getFunction("main.region0"));
  Function *Body = M->getFunction("main");
  ASSERT_TRUE(Body);
  bool FoundFence = false;
  for (Instruction &I : instructions(Body))
    if (isa<FenceInst>(&I))
      FoundFence = true;
  EXPECT_TRUE(FoundFence);

  Function *Wrapper = M->getFunction("feme_cpu_entry_main");
  ASSERT_TRUE(Wrapper);
  unsigned NumWaveLoopHeaders = 0;
  for (BasicBlock &BB : *Wrapper)
    if (BB.getName().starts_with("wave.loop.header"))
      ++NumWaveLoopHeaders;
  EXPECT_EQ(NumWaveLoopHeaders, 1u);
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

TEST(EntryWrapperTest, SingleWaveBranchBarriersKeepFenceScopes) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      %gid = call i32 @llvm.dx.group.id(i32 0)
      %cond = icmp eq i32 %gid, 0
      br i1 %cond, label %a, label %b
    a:
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      call void @llvm.dx.device.memory.barrier.with.group.sync()
      call void @llvm.dx.all.memory.barrier.with.group.sync()
      %value = add i32 %gid, 10
      br label %exit
    b:
      br label %exit
    exit:
      %result = phi i32 [%value, %a], [0, %b]
      ret void
    }
    declare i32 @llvm.dx.group.id(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    declare void @llvm.dx.device.memory.barrier.with.group.sync()
    declare void @llvm.dx.all.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="3,1,1" }
  )");
  ASSERT_TRUE(M);
  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);
  ASSERT_TRUE(M->getFunction("feme_cpu_entry_main"));
  EXPECT_FALSE(M->getFunction("main.region0"));
  Function *Body = M->getFunction("main");
  ASSERT_TRUE(Body);
  SmallVector<SyncScope::ID, 3> Scopes;
  for (Instruction &I : instructions(Body))
    if (auto *Fence = dyn_cast<FenceInst>(&I)) {
      EXPECT_EQ(Fence->getOrdering(), AtomicOrdering::AcquireRelease);
      EXPECT_EQ(Fence->getParent()->getName(), "a");
      Scopes.push_back(Fence->getSyncScopeID());
    }
  EXPECT_EQ(ArrayRef(Scopes),
            ArrayRef<SyncScope::ID>({SyncScope::SingleThread, SyncScope::System,
                                     SyncScope::System}));
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

// Roadmap step R24 (feme/docs/Roadmap.md): a `..._with_group_sync` barrier
// inside a uniform (group-id-derived) surviving branch is split rather
// than diagnosed -- see "Barrier inside a surviving branch" in
// EntryWrapper.cpp's file comment. The branch's own uniform condition is
// cloned into the wrapper as an ordinary scalar `br`; only the arm with a
// barrier (`a`) is split into regions, the other (`b`) keeps one.
TEST(EntryWrapperTest, SplitsBarrierInsideUniformBranch) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      %gid = call i32 @llvm.dx.group.id(i32 0)
      %cond = icmp eq i32 %gid, 0
      br i1 %cond, label %a, label %b
    a:
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      br label %exit
    b:
      br label %exit
    exit:
      ret void
    }
    declare i32 @llvm.dx.group.id(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  Function *Wrapper = M->getFunction("feme_cpu_entry_main");
  ASSERT_TRUE(Wrapper);
  EXPECT_TRUE(M->getFunction("main.true.body0"));
  EXPECT_TRUE(M->getFunction("main.true.body1"));
  EXPECT_TRUE(M->getFunction("main.false.body0"));

  bool FoundCondBr = false, FoundFence = false;
  for (BasicBlock &BB : *Wrapper) {
    if (BB.getName() == "branch.cond")
      if (isa<CondBrInst>(BB.getTerminator()))
        FoundCondBr = true;
    for (Instruction &I : BB)
      if (isa<FenceInst>(&I))
        FoundFence = true;
  }
  EXPECT_TRUE(FoundCondBr);
  EXPECT_TRUE(FoundFence);
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

// A branch merge value survives re-entry through the per-wave context.
TEST(EntryWrapperTest, BranchMergePhiUsesBarrierContinuation) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      %gid = call i32 @llvm.dx.group.id(i32 0)
      %cond = icmp eq i32 %gid, 0
      br i1 %cond, label %a, label %b
    a:
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      br label %exit
    b:
      br label %exit
    exit:
      %val = phi i32 [ 1, %a ], [ 2, %b ]
      %doubled = mul i32 %val, 2
      ret void
    }
    declare i32 @llvm.dx.group.id(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="8,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  ASSERT_TRUE(M->getFunction("feme_cpu_entry_main"));
  EXPECT_EQ(M->getFunction("main")->getEntryBlock().getName(),
            "barrier.dispatch");
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

// Roadmap H155 (feme/docs/Roadmap.md, real-world case
// `WaveOps/GroupMemoryBarrierWithGroupSync.test`): a barrier sitting in the
// loop's own prefix chain, before the loop even starts, is now split into
// its own region(s) exactly like `Shape.BodyOrder`, rather than declined --
// `main.prefix0`/`main.prefix1` are each run as their own per-wave loop,
// with a fence between them, before the wrapper's scalar loop begins.
TEST(EntryWrapperTest, LoopWithBarrierInPrefixIsSplit) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      br label %header
    header:
      %i = phi i32 [ 0, %entry ], [ %i.next, %flow ]
      %cmp = icmp ult i32 %i, 4
      br i1 %cmp, label %flow, label %after
    flow:
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      %i.next = add i32 %i, 1
      br label %header
    after:
      ret void
    }
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  ASSERT_TRUE(M->getFunction("feme_cpu_entry_main"));
  EXPECT_TRUE(M->getFunction("main.prefix0"));
  EXPECT_TRUE(M->getFunction("main.prefix1"));
  EXPECT_TRUE(M->getFunction("main.body0"));
  EXPECT_TRUE(M->getFunction("main.suffix0"));
}

// Roadmap H155: a barrier sitting in the loop's own suffix chain, after the
// loop's own exit, is likewise split into its own region(s) rather than
// declined -- `main.suffix0`/`main.suffix1` are each run as their own
// per-wave loop, with a fence between them, after the wrapper's scalar
// loop ends.
TEST(EntryWrapperTest, LoopWithBarrierInSuffixIsSplit) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      br label %header
    header:
      %i = phi i32 [ 0, %entry ], [ %i.next, %flow ]
      %cmp = icmp ult i32 %i, 4
      br i1 %cmp, label %flow, label %after
    flow:
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      %i.next = add i32 %i, 1
      br label %header
    after:
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      %gid = call i32 @llvm.dx.group.id(i32 0)
      %doubled = mul i32 %gid, 2
      ret void
    }
    declare i32 @llvm.dx.group.id(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  ASSERT_TRUE(M->getFunction("feme_cpu_entry_main"));
  EXPECT_TRUE(M->getFunction("main.prefix0"));
  EXPECT_TRUE(M->getFunction("main.body0"));
  EXPECT_TRUE(M->getFunction("main.body1"));
  EXPECT_TRUE(M->getFunction("main.suffix0"));
  EXPECT_TRUE(M->getFunction("main.suffix1"));
}

// Roadmap L45 (feme/docs/Roadmap.md): a uniform two-way branch whose arms
// are each barrier-free and reconverge at a merge block with its own phi
// -- entirely outside every `..._with_group_sync` barrier's own region --
// is kept intact inside whichever region contains it rather than being
// diagnosed by `isLinearChain`'s straight-chain check, since it can never
// itself need a region split. Here the single barrier sits before the
// branch, so the whole diamond (condition, both arms, and the merge phi)
// lands in the function's own final region (`main` itself, reused for the
// last region -- see `splitAtGroupSyncBarriers`'s doc comment).
TEST(EntryWrapperTest, SplitsAroundSafeDiamondAfterBarrier) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      %gid = call i32 @llvm.dx.group.id(i32 0)
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      %cond = icmp eq i32 %gid, 0
      br i1 %cond, label %a, label %b
    a:
      %vala = add i32 %gid, 10
      br label %exit
    b:
      br label %exit
    exit:
      %val = phi i32 [ %vala, %a ], [ 0, %b ]
      %doubled = mul i32 %val, 2
      ret void
    }
    declare i32 @llvm.dx.group.id(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  EXPECT_TRUE(M->getFunction("main.region0"));
  Function *Body = M->getFunction("main");
  ASSERT_TRUE(Body);
  bool FoundCondBr = false, FoundPhi = false;
  for (Instruction &I : instructions(Body)) {
    if (isa<CondBrInst>(&I))
      FoundCondBr = true;
    if (isa<PHINode>(&I))
      FoundPhi = true;
  }
  EXPECT_TRUE(FoundCondBr);
  EXPECT_TRUE(FoundPhi);

  Function *Wrapper = M->getFunction("feme_cpu_entry_main");
  ASSERT_TRUE(Wrapper);
  unsigned NumWaveLoopHeaders = 0;
  bool FoundFence = false;
  for (BasicBlock &BB : *Wrapper) {
    if (BB.getName().starts_with("wave.loop.header"))
      ++NumWaveLoopHeaders;
    for (Instruction &I : BB)
      if (isa<FenceInst>(&I))
        FoundFence = true;
  }
  EXPECT_EQ(NumWaveLoopHeaders, 2u);
  EXPECT_TRUE(FoundFence);
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

// Roadmap L7m: the same "safe diamond" shape as
// `SplitsAroundSafeDiamondAfterBarrier` above, but with the single barrier
// *after* the diamond instead of before it (so the diamond's blocks must
// be spliced into the function's *first* region, not its last) -- and,
// crucially, with the diamond's true-arm block placed *textually last* in
// the source (so it is also last in the parsed function's *physical*
// block-list order), after both the merge block and the block containing
// the barrier. `splitAtGroupSyncBarriers`'s region-bucketing previously
// walked the function's raw physical block-list order to decide which
// blocks belong to which region, silently assuming that order always
// matched the diamond's actual logical/execution order; here it does not,
// and the true-arm block (physically last) used to get bucketed into the
// *second* region (alongside the barrier's own boundary block) instead of
// the first, leaving `main.region0`'s branch to the true arm dangling --
// a real, previously-uncaught `llvm::DeleteDeadBlocks` assertion crash
// once the standard LLVM optimizer pipeline ran over the resulting
// module (see this row's own citation in feme/docs/Roadmap.md).
TEST(EntryWrapperTest, SplitsSafeDiamondWithOutOfOrderTrueArmBeforeBarrier) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      %gid = call i32 @llvm.dx.group.id(i32 0)
      %cond = icmp eq i32 %gid, 0
      br i1 %cond, label %a, label %exit
    exit:
      %val = phi i32 [ %vala, %a ], [ 0, %entry ]
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      %doubled = mul i32 %val, 2
      ret void
    a:
      %vala = add i32 %gid, 10
      br label %exit
    }
    declare i32 @llvm.dx.group.id(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  Function *Region0 = M->getFunction("main.region0");
  ASSERT_TRUE(Region0);
  Function *Region1 = M->getFunction("main");
  ASSERT_TRUE(Region1);

  // The diamond (condition, both arms, and the merge phi) must all have
  // landed together in the *first* region, ahead of the barrier -- not
  // split apart by a stale, physical-block-list-order assumption.
  bool FoundCondBr = false, FoundPhi = false, FoundAdd = false;
  for (Instruction &I : instructions(Region0)) {
    if (isa<CondBrInst>(&I))
      FoundCondBr = true;
    if (isa<PHINode>(&I))
      FoundPhi = true;
    if (auto *BO = dyn_cast<BinaryOperator>(&I);
        BO && BO->getOpcode() == Instruction::Add)
      FoundAdd = true;
  }
  EXPECT_TRUE(FoundCondBr);
  EXPECT_TRUE(FoundPhi);
  EXPECT_TRUE(FoundAdd);

  Function *Wrapper = M->getFunction("feme_cpu_entry_main");
  ASSERT_TRUE(Wrapper);
  unsigned NumWaveLoopHeaders = 0;
  bool FoundFence = false;
  for (BasicBlock &BB : *Wrapper) {
    if (BB.getName().starts_with("wave.loop.header"))
      ++NumWaveLoopHeaders;
    for (Instruction &I : BB)
      if (isa<FenceInst>(&I))
        FoundFence = true;
  }
  EXPECT_EQ(NumWaveLoopHeaders, 2u);
  EXPECT_TRUE(FoundFence);
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

// A barrier-containing arm is suspended, not outlined as a barrier-free arm.
TEST(EntryWrapperTest, BarrierInsideDiamondArmWithMergePhiUsesContinuation) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      %gid = call i32 @llvm.dx.group.id(i32 0)
      %cond = icmp eq i32 %gid, 0
      br i1 %cond, label %a, label %b
    a:
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      %vala = add i32 %gid, 10
      br label %exit
    b:
      br label %exit
    exit:
      %val = phi i32 [ %vala, %a ], [ 0, %b ]
      %doubled = mul i32 %val, 2
      ret void
    }
    declare i32 @llvm.dx.group.id(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="8,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  ASSERT_TRUE(M->getFunction("feme_cpu_entry_main"));
  EXPECT_EQ(M->getFunction("main")->getEntryBlock().getName(),
            "barrier.dispatch");
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

// Roadmap step R5 (feme/docs/Roadmap.md): a divergent (per-lane) value
// computed before a `..._with_group_sync` barrier and used after it is
// spilled to a per-wave context array rather than being diagnosed -- see
// "Values live across a barrier" in EntryWrapper.cpp's file comment.
TEST(EntryWrapperTest, SpillsValueLiveAcrossGroupSyncBarrier) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      %doubled = mul i32 %tid, 2
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  Function *Wrapper = M->getFunction("feme_cpu_entry_main");
  ASSERT_TRUE(Wrapper);

  Function *Region0 = M->getFunction("main.region0");
  Function *Region1 = M->getFunction("main");
  ASSERT_TRUE(Region0);
  ASSERT_TRUE(Region1);
  EXPECT_TRUE(Region0->getArg(Region0->arg_size() - 1)->getName() ==
              "barrier_spill");
  EXPECT_TRUE(Region1->getArg(Region1->arg_size() - 1)->getName() ==
              "barrier_spill");

  bool FoundStore = false, FoundLoad = false;
  for (Instruction &I : instructions(Region0))
    FoundStore |= isa<StoreInst>(&I);
  for (Instruction &I : instructions(Region1))
    FoundLoad |= isa<LoadInst>(&I);
  EXPECT_TRUE(FoundStore);
  EXPECT_TRUE(FoundLoad);

  bool FoundSpillAlloca = false;
  for (Instruction &I : instructions(Wrapper))
    if (auto *AI = dyn_cast<AllocaInst>(&I))
      if (AI->getName() == "barrier.spill")
        FoundSpillAlloca = true;
  EXPECT_TRUE(FoundSpillAlloca);
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

// Roadmap step R5: a `..._with_group_sync` barrier inside a uniform loop
// (a stride-halving reduction loop's shape) is split, not diagnosed -- see
// "Barriers inside a uniform loop" in EntryWrapper.cpp's file comment. The
// loop's own induction variable (`stride`) is hoisted into the wrapper as
// an ordinary scalar loop; the barrier-split body regions run once per
// wave, once per iteration.
TEST(EntryWrapperTest, SplitsBarrierInsideUniformLoop) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      br label %loop.header
    loop.header:
      %stride = phi i32 [ 2, %entry ], [ %stride.next, %loop.latch ]
      %cond = icmp ugt i32 %stride, 0
      br i1 %cond, label %loop.body, label %loop.exit
    loop.body:
      %gid = call i32 @llvm.dx.group.id(i32 0)
      %sum = add i32 %gid, %stride
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      %doubled = mul i32 %sum, 2
      br label %loop.latch
    loop.latch:
      %stride.next = lshr i32 %stride, 1
      br label %loop.header
    loop.exit:
      ret void
    }
    declare i32 @llvm.dx.group.id(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  Function *Wrapper = M->getFunction("feme_cpu_entry_main");
  ASSERT_TRUE(Wrapper);
  EXPECT_FALSE(M->getFunction("main"));
  EXPECT_TRUE(M->getFunction("main.body0"));

  bool FoundWrapperLoop = false, FoundWrapperPhi = false, FoundFence = false;
  unsigned NumWaveLoopHeaders = 0;
  for (BasicBlock &BB : *Wrapper) {
    if (BB.getName() == "loop.header")
      FoundWrapperLoop = true;
    if (BB.getName().starts_with("wave.loop.header"))
      ++NumWaveLoopHeaders;
    for (Instruction &I : BB) {
      if (auto *PN = dyn_cast<PHINode>(&I))
        if (PN->getName().starts_with("loopvar"))
          FoundWrapperPhi = true;
      if (isa<FenceInst>(&I))
        FoundFence = true;
    }
  }
  EXPECT_TRUE(FoundWrapperLoop);
  EXPECT_TRUE(FoundWrapperPhi);
  // A single barrier splits the loop body into 2 regions (before/after);
  // the (trivial) prefix and suffix chains each get their own wave loop
  // too, for 4 total.
  EXPECT_EQ(NumWaveLoopHeaders, 4u);
  EXPECT_TRUE(FoundFence);
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

// Roadmap H124e(a) (feme/docs/Roadmap.md): a "Flow-merge loop" whose
// structured-control-flow latch collapsed into the same physical block as
// its own barrier region (no separate `BodyOrder` block survives a
// preceding `JumpThreadingPass` run) -- `matchLoopShape` must split that
// one block right after its barrier's last occurrence into a `BodyOrder`
// entry (`flow`'s own barrier-and-earlier half) and a fresh pure-
// recurrence `Latch` (its tail), rather than declining the shape
// outright. `%hv` (computed in `header`, used only in the barrier-and-
// earlier half of `flow`) exercises `HeaderDerivedValues` threading: it
// must be passed through as its own `loopvarN` trailing parameter, not
// just the genuine induction `%i`.
TEST(EntryWrapperTest, SplitsFlowMergeLoopWithHeaderDerivedValue) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      br label %header
    header:
      %i = phi i32 [ 0, %entry ], [ %i.next, %flow ]
      %hv = xor i32 %i, 1
      %cmp = icmp ult i32 %i, 4
      br i1 %cmp, label %flow, label %after
    flow:
      %gid = call i32 @llvm.dx.group.id(i32 0)
      %use = add i32 %hv, %gid
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      %i.next = add i32 %i, 1
      br label %header
    after:
      ret void
    }
    declare i32 @llvm.dx.group.id(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  Function *Wrapper = M->getFunction("feme_cpu_entry_main");
  ASSERT_TRUE(Wrapper);
  EXPECT_FALSE(M->getFunction("main"));
  Function *Body0 = M->getFunction("main.body0");
  ASSERT_TRUE(Body0);

  // `%i` (loopvar0) is the genuine induction; `%hv` (loopvar1) is the
  // extra `HeaderDerivedValues` entry this shape specifically exercises
  // -- it must show up as its own trailing `loopvarN` parameter on the
  // outlined barrier region, not just the induction.
  bool FoundHeaderDerivedParam = false;
  for (Argument &A : Body0->args())
    if (A.getName() == "loopvar1")
      FoundHeaderDerivedParam = true;
  EXPECT_TRUE(FoundHeaderDerivedParam);

  bool FoundFence = false;
  unsigned NumWaveLoopHeaders = 0;
  for (BasicBlock &BB : *Wrapper) {
    if (BB.getName().starts_with("wave.loop.header"))
      ++NumWaveLoopHeaders;
    for (Instruction &I : BB) {
      if (isa<FenceInst>(&I))
        FoundFence = true;
    }
  }
  // `%i` (loopvar0) is the genuine induction; `%hv` (loopvar1) is the
  // extra `HeaderDerivedValues` entry this shape specifically exercises.
  // The collapsed block splits into a `BodyOrder` entry (before the
  // barrier) and a fresh `Latch` (the pure-recurrence tail); together
  // with the (trivial) prefix and suffix chains, that's 4 wave loops.
  EXPECT_EQ(NumWaveLoopHeaders, 4u);
  EXPECT_TRUE(FoundFence);
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

// Roadmap H154 (feme/docs/Roadmap.md): like
// `SplitsFlowMergeLoopWithHeaderDerivedValue` above, but with a genuine
// (non-collapsed) extra body block (`mid`) preceding the barrier-
// containing latch block (`flow`) -- i.e. `Shape.BodyOrder` is already
// non-empty for an ordinary reason before the latch-splitting logic even
// runs. `matchLoopShape`'s `LatchSplitAfter` gating must key off "does
// `Shape.Latch` contain a barrier", not "is `Shape.BodyOrder` empty" (the
// latter would previously not even attempt a split here, and decline via
// `isPureClosedChain` finding the barrier's own side effect), so this
// must still succeed, appending `flow`'s own barrier-and-earlier half as
// a second `BodyOrder` entry alongside `mid`.
TEST(EntryWrapperTest, SplitsFlowMergeLoopWithNonEmptyBodyBeforeLatchBarrier) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      br label %header
    header:
      %i = phi i32 [ 0, %entry ], [ %i.next, %flow ]
      %cmp = icmp ult i32 %i, 4
      br i1 %cmp, label %mid, label %after
    mid:
      %gid = call i32 @llvm.dx.group.id(i32 0)
      br label %flow
    flow:
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      %i.next = add i32 %i, 1
      br label %header
    after:
      ret void
    }
    declare i32 @llvm.dx.group.id(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  Function *Wrapper = M->getFunction("feme_cpu_entry_main");
  ASSERT_TRUE(Wrapper);
  EXPECT_FALSE(M->getFunction("main"));
  // `mid` and `flow`'s own barrier-and-earlier half are two separate
  // `BodyOrder` entries.
  EXPECT_TRUE(M->getFunction("main.body0"));
  EXPECT_TRUE(M->getFunction("main.body1"));

  bool FoundFence = false;
  unsigned NumWaveLoopHeaders = 0;
  for (BasicBlock &BB : *Wrapper) {
    if (BB.getName().starts_with("wave.loop.header"))
      ++NumWaveLoopHeaders;
    for (Instruction &I : BB)
      if (isa<FenceInst>(&I))
        FoundFence = true;
  }
  // 4 wave loops total: `mid` and `flow`'s barrier-and-earlier half are
  // two `BodyOrder` regions, plus the fresh post-barrier `Latch` tail;
  // the (trivial) prefix and suffix chains don't need their own wave
  // loop since `SIMDizePass` already fully widens their simple scalar
  // content without further per-wave iteration.
  EXPECT_EQ(NumWaveLoopHeaders, 4u);
  EXPECT_TRUE(FoundFence);
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

// Roadmap H158 (feme/docs/Roadmap.md): a "Flow-merge loop" whose body
// block ends in a uniform `CondBr` forming a "safe diamond" (both arms
// barrier-free, reconverging at the collapsed barrier+latch block)
// instead of an unconditional branch straight into it. Such a diamond
// can never need a region split of its own -- it always lands entirely
// inside whichever single region contains it -- but outlining that
// region used to assert-fail, because
// `outlineChainAtBarriers`/`rebuildSplitChainOrder` assumed every block
// of a chain but the last ends in an `UncondBrInst`. Both the chain
// rebuild and `matchLoopShape`'s own body walk now route a `CondBr`
// through `matchSafeDiamond`, exactly as `isLinearChain` already did for
// the identical shape on the non-loop straight-line path, so this shape
// is accepted and its whole diamond outlined into one region function.
TEST(EntryWrapperTest, SplitsFlowMergeLoopWithMidBodySafeDiamond) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      br label %header
    header:
      %i = phi i32 [ 0, %entry ], [ %i.next, %flow ]
      %cmp = icmp ult i32 %i, 4
      br i1 %cmp, label %body, label %after
    body:
      %gid = call i32 @llvm.dx.group.id(i32 0)
      %cond2 = icmp ugt i32 %i, 0
      br i1 %cond2, label %then, label %flow
    then:
      %tmp = add i32 %gid, 1
      br label %flow
    flow:
      %merged = phi i32 [ %gid, %body ], [ %tmp, %then ]
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      %i.next = add i32 %i, 1
      br label %header
    after:
      ret void
    }
    declare i32 @llvm.dx.group.id(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  ASSERT_TRUE(M->getFunction("feme_cpu_entry_main"));
  EXPECT_FALSE(M->getFunction("main"));

  // The whole diamond -- header, both arms and the merge point -- lands
  // in one region function, with its own branch intact.
  Function *Body0 = M->getFunction("main.body0");
  ASSERT_TRUE(Body0);
  EXPECT_EQ(Body0->size(), 3u);
  bool FoundInternalBranch = false;
  for (BasicBlock &BB : *Body0)
    if (BB.getTerminator()->getNumSuccessors() == 2)
      FoundInternalBranch = true;
  EXPECT_TRUE(FoundInternalBranch);

  // The barrier still splits the loop body after the diamond.
  EXPECT_TRUE(M->getFunction("main.body1"));
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

// Roadmap H159(b) (feme/docs/Roadmap.md): a "Flow-merge loop" (see
// `SplitsFlowMergeLoopWithHeaderDerivedValue` above) with a *second*
// header phi (`%acc`) whose own recurrence (`%acc.next`) is computed in
// the collapsed block's barrier-and-earlier half -- i.e. it ends up
// inside the outlined `BodyOrder` region, not the fresh post-barrier
// `Latch` tail, so its value is never available to the wrapper's own
// cloned scalar loop at all. `%acc` must therefore be recognized as a
// wave-persistent induction: seeded into its own per-wave spill slot once
// by the loop's prefix region, reloaded at its use inside the body
// region, and stored back right after its recurrence -- the spill array
// is allocated outside the wrapper's loop, so the slot carries the value
// across the loop's own backedge. `%i` stays an ordinary scalar
// induction driving the wrapper's trip count.
TEST(EntryWrapperTest, SplitsFlowMergeLoopWithWavePersistentRecurrence) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      br label %header
    header:
      %i = phi i32 [ 0, %entry ], [ %i.next, %flow ]
      %acc = phi i32 [ 0, %entry ], [ %acc.next, %flow ]
      %cmp = icmp ult i32 %i, 4
      br i1 %cmp, label %flow, label %after
    flow:
      %tid = call i32 @llvm.dx.thread.id.in.group(i32 0)
      %acc.next = add i32 %acc, %tid
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      %i.next = add i32 %i, 1
      br label %header
    after:
      ret void
    }
    declare i32 @llvm.dx.thread.id.in.group(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  Function *Wrapper = M->getFunction("feme_cpu_entry_main");
  ASSERT_TRUE(Wrapper);
  EXPECT_FALSE(M->getFunction("main"));

  // Only `%i` is an ordinary induction, so exactly one `loopvarN`
  // parameter is threaded through: `%acc` needs none.
  Function *Body0 = M->getFunction("main.body0");
  ASSERT_TRUE(Body0);
  unsigned NumLoopVars = 0;
  for (Argument &A : Body0->args())
    if (A.getName().starts_with("loopvar"))
      ++NumLoopVars;
  EXPECT_EQ(NumLoopVars, 1u);

  // The prefix region seeds the slot once per wave; the body region
  // reloads it and stores the recurrence back into it. `%acc` is per-lane
  // once widened, so the slot's own type is the widened vector type.
  Function *Prefix0 = M->getFunction("main.prefix0");
  ASSERT_TRUE(Prefix0);
  unsigned NumSeedStores = 0;
  for (Instruction &I : instructions(*Prefix0))
    if (isa<StoreInst>(&I))
      ++NumSeedStores;
  EXPECT_EQ(NumSeedStores, 1u);

  bool FoundReload = false;
  bool FoundCarryStore = false;
  for (Instruction &I : instructions(*Body0)) {
    if (auto *LI = dyn_cast<LoadInst>(&I);
        LI && LI->getName().starts_with("acc."))
      FoundReload = true;
    if (auto *SI = dyn_cast<StoreInst>(&I);
        SI && SI->getPointerOperand()->getName().starts_with("acc."))
      FoundCarryStore = true;
  }
  EXPECT_TRUE(FoundReload);
  EXPECT_TRUE(FoundCarryStore);

  // The wrapper's own scalar loop keeps a single phi, for `%i` alone.
  BasicBlock *HeaderBB = nullptr;
  for (BasicBlock &BB : *Wrapper)
    if (BB.getName() == "loop.header")
      HeaderBB = &BB;
  ASSERT_TRUE(HeaderBB);
  EXPECT_EQ(std::distance(HeaderBB->phis().begin(), HeaderBB->phis().end()), 1);

  EXPECT_FALSE(verifyModule(*M, &errs()));
}

// Roadmap L429 (feme/docs/Roadmap.md): a `HeaderDerivedValues` entry (see
// `SplitsFlowMergeLoopWithHeaderDerivedValue` above) whose own value is
// computed *from* a wave-persistent induction's header phi (`%mask`,
// see `SplitsFlowMergeLoopWithWavePersistentRecurrence` above) rather
// than from an ordinary scalar one. `%hv` is used only in `after`
// (`Shape.SuffixOrder`), strictly after the loop -- exactly the shape
// `InterlockedAdd.resources.32.test` hit: `%mask`'s own `HeaderPhi` is
// genuinely per-wave (its recurrence depends on `%tid`), so `%hv` cannot
// be given the ordinary `HeaderDerivedValues` "clone once into the
// wrapper's own scalar `LoopHeaderBB`" treatment -- by the time that
// clone would run, `%mask`'s `HeaderPhi` has already been replaced with
// `poison` (every genuine in-region use of it already redirected to its
// own per-wave reload by `spillValuesLiveAcrossBarriers`, leaving none
// behind for `replaceAllUsesWith` to miss) and erased, so a naive clone
// of `%hv` into the header would silently read that `poison` forever.
// `%hv` must instead be recomputed fresh, directly inside `after`,
// reading `%mask`'s own per-wave reload there -- never materializing a
// `loopvarN` parameter for `%hv` at all.
TEST(EntryWrapperTest,
     SplitsFlowMergeLoopWithHeaderDerivedValueFromWavePersistentRecurrence) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      br label %header
    header:
      %i = phi i32 [ 0, %entry ], [ %i.next, %flow ]
      %mask = phi i1 [ true, %entry ], [ %mask.next, %flow ]
      %hv = select i1 %mask, i32 1, i32 0
      %cmp = icmp ult i32 %i, 4
      br i1 %cmp, label %flow, label %after
    flow:
      %tid = call i32 @llvm.dx.thread.id.in.group(i32 0)
      %cond2 = icmp eq i32 %tid, 0
      %mask.next = and i1 %mask, %cond2
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      %i.next = add i32 %i, 1
      br label %header
    after:
      %use = add i32 %hv, 1
      ret void
    }
    declare i32 @llvm.dx.thread.id.in.group(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  Function *Wrapper = M->getFunction("feme_cpu_entry_main");
  ASSERT_TRUE(Wrapper);
  EXPECT_FALSE(M->getFunction("main"));

  // `%hv` must never get its own `loopvarN` parameter: it is recomputed
  // fresh at each use instead, so only `%i`'s own induction parameter
  // exists.
  Function *Suffix0 = M->getFunction("main.suffix0");
  ASSERT_TRUE(Suffix0);
  for (Argument &A : Suffix0->args())
    EXPECT_FALSE(A.getName() == "loopvar1");

  // `after` (now `main.suffix0`) must recompute `%hv` from a genuine
  // reload of `%mask`'s own per-wave slot -- never from `poison` (the
  // regression this test guards against: an un-reloaded operand silently
  // degrading into a hard-coded constant once the generic optimizer runs
  // `instcombine`/`SCCP` over it).
  bool FoundSelect = false;
  bool FoundReload = false;
  for (Instruction &I : instructions(*Suffix0)) {
    if (auto *SelI = dyn_cast<SelectInst>(&I)) {
      FoundSelect = true;
      EXPECT_FALSE(isa<PoisonValue>(SelI->getCondition()));
      EXPECT_FALSE(isa<UndefValue>(SelI->getCondition()));
    }
    if (auto *LI = dyn_cast<LoadInst>(&I);
        LI && LI->getName().starts_with("mask."))
      FoundReload = true;
  }
  EXPECT_TRUE(FoundSelect);
  EXPECT_TRUE(FoundReload);

  EXPECT_FALSE(verifyModule(*M, &errs()));
}

// Roadmap H163 (feme/docs/Roadmap.md): the chain before (or after) a
// loop may contain an arbitrary barrier-free nest of uniform branches
// reconverging at one exit block -- a multi-level merge, not the plain
// diamond `matchSafeDiamond` recognizes, which is what DXC emits for a
// run of source-level `if`s. With no barrier anywhere inside it, such a
// region can only ever land entirely inside one region function, so it
// is part of the chain rather than a reason to decline the shape.
TEST(EntryWrapperTest, SplitsLoopWithBarrierFreeBranchNestBeforeIt) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      %gid = call i32 @llvm.dx.group.id(i32 0)
      %c0 = icmp eq i32 %gid, 0
      br i1 %c0, label %a, label %b
    a:
      %av = add i32 %gid, 1
      br label %m1
    b:
      %c1 = icmp eq i32 %gid, 1
      br i1 %c1, label %m1, label %m2
    m1:
      %p1 = phi i32 [ %av, %a ], [ 7, %b ]
      br label %m2
    m2:
      %p2 = phi i32 [ %p1, %m1 ], [ 0, %b ]
      br label %header
    header:
      %i = phi i32 [ 0, %m2 ], [ %i.next, %flow ]
      %cmp = icmp ult i32 %i, 4
      br i1 %cmp, label %flow, label %after
    flow:
      %x = add i32 %p2, %i
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      %i.next = add i32 %i, 1
      br label %header
    after:
      ret void
    }
    declare i32 @llvm.dx.group.id(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  ASSERT_TRUE(M->getFunction("feme_cpu_entry_main"));
  // The whole nest is outlined into the loop's single prefix region.
  Function *Prefix0 = M->getFunction("main.prefix0");
  ASSERT_TRUE(Prefix0);
  EXPECT_EQ(Prefix0->size(), 5u);
  EXPECT_FALSE(M->getFunction("main.prefix1"));
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

// Continuations retain conditional prefix barriers before a barrier loop.
TEST(EntryWrapperTest, LoopWithBarrierInBranchNestBeforeItUsesContinuation) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      %gid = call i32 @llvm.dx.group.id(i32 0)
      %c0 = icmp eq i32 %gid, 0
      br i1 %c0, label %a, label %m2
    a:
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      br label %m2
    m2:
      br label %header
    header:
      %i = phi i32 [ 0, %m2 ], [ %i.next, %flow ]
      %cmp = icmp ult i32 %i, 4
      br i1 %cmp, label %flow, label %after
    flow:
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      %i.next = add i32 %i, 1
      br label %header
    after:
      ret void
    }
    declare i32 @llvm.dx.group.id(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="8,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  ASSERT_TRUE(M->getFunction("feme_cpu_entry_main"));
  EXPECT_EQ(M->getFunction("main")->getEntryBlock().getName(),
            "barrier.dispatch");
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

// Roadmap H163 (feme/docs/Roadmap.md): a loop whose latch is outlined
// whole (H159(a)) leaves the loop's own trip counter recurrence inside
// that outlined region, where the wrapper's scalar loop cannot see it.
// It depends on nothing but constants and the header's own phis, though,
// so it is simply cloned into the wrapper's latch, exactly as the
// header's condition already is -- rather than declining the shape (or
// mistaking a plain trip counter for per-lane state, which the header
// itself reads and so could never be).
TEST(EntryWrapperTest, SplitsFlowMergeLoopWithStrandedScalarRecurrence) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      br label %header
    header:
      %i = phi i32 [ 0, %entry ], [ %i.next, %flow ]
      %cmp = icmp ult i32 %i, 4
      br i1 %cmp, label %flow, label %after
    flow:
      %gid = call i32 @llvm.dx.thread.id.in.group(i32 0)
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      %tail = add i32 %gid, 1
      %i.next = add i32 %i, 1
      br label %header
    after:
      ret void
    }
    declare i32 @llvm.dx.thread.id.in.group(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  Function *Wrapper = M->getFunction("feme_cpu_entry_main");
  ASSERT_TRUE(Wrapper);

  // The trip counter stays an ordinary scalar induction: one wrapper phi,
  // and its `add` cloned into the wrapper's own scalar latch.
  BasicBlock *LatchBB = nullptr;
  for (BasicBlock &BB : *Wrapper)
    if (BB.getName() == "loop.latch")
      LatchBB = &BB;
  ASSERT_TRUE(LatchBB);
  bool FoundAdd = false;
  for (Instruction &I : *LatchBB)
    if (I.getOpcode() == Instruction::Add)
      FoundAdd = true;
  EXPECT_TRUE(FoundAdd);
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

// Roadmap H163 (feme/docs/Roadmap.md): a loop's prefix, body and suffix
// chains are outlined into separate region functions whether or not a
// barrier separates them, so a value computed before the loop and read
// inside it crosses a region boundary just as surely as one crossing a
// barrier -- and must be spilled to the per-wave context array the same
// way, rather than left as a cross-function reference.
TEST(EntryWrapperTest, SpillsPreLoopValueUsedInsideLoopBody) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      %gid = call i32 @llvm.dx.thread.id.in.group(i32 0)
      %pre = mul i32 %gid, 3
      br label %header
    header:
      %i = phi i32 [ 0, %entry ], [ %i.next, %flow ]
      %cmp = icmp ult i32 %i, 4
      br i1 %cmp, label %flow, label %after
    flow:
      %x = add i32 %pre, %i
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      %i.next = add i32 %i, 1
      br label %header
    after:
      ret void
    }
    declare i32 @llvm.dx.thread.id.in.group(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  ASSERT_TRUE(M->getFunction("feme_cpu_entry_main"));
  Function *Prefix0 = M->getFunction("main.prefix0");
  Function *Body0 = M->getFunction("main.body0");
  ASSERT_TRUE(Prefix0);
  ASSERT_TRUE(Body0);
  EXPECT_TRUE(any_of(instructions(*Prefix0),
                     [](Instruction &I) { return isa<StoreInst>(&I); }));
  EXPECT_TRUE(any_of(instructions(*Body0),
                     [](Instruction &I) { return isa<LoadInst>(&I); }));
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

// Roadmap H163 (feme/docs/Roadmap.md): a use of a wave-persistent
// induction that comes *after* its own recurrence is still legal, as
// long as no group-sync barrier separates the two -- the reload every
// use gets is hoisted to the top of its own barrier region, ahead of the
// recurrence's store-back, so it still observes this iteration's value.
// This is exactly the shape real DXC output produces for the
// `Interlocked*` tests ("compare the old accumulator against the value
// the atomic just returned").
TEST(EntryWrapperTest, SplitsFlowMergeLoopWithLateWavePersistentUse) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      br label %header
    header:
      %i = phi i32 [ 0, %entry ], [ %i.next, %flow ]
      %acc = phi i32 [ 0, %entry ], [ %acc.next, %flow ]
      %cmp = icmp ult i32 %i, 4
      br i1 %cmp, label %flow, label %after
    flow:
      %tid = call i32 @llvm.dx.thread.id.in.group(i32 0)
      %acc.next = add i32 %acc, %tid
      %late = mul i32 %acc, 3
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      %i.next = add i32 %i, 1
      br label %header
    after:
      ret void
    }
    declare i32 @llvm.dx.thread.id.in.group(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  ASSERT_TRUE(M->getFunction("feme_cpu_entry_main"));
  Function *Body0 = M->getFunction("main.body0");
  ASSERT_TRUE(Body0);

  // The single reload is hoisted to the top of the region, ahead of both
  // the late use and the recurrence's own store-back.
  LoadInst *Reload = nullptr;
  StoreInst *Carry = nullptr;
  for (Instruction &I : instructions(*Body0)) {
    if (auto *LI = dyn_cast<LoadInst>(&I);
        LI && LI->getName().starts_with("acc."))
      Reload = LI;
    if (auto *SI = dyn_cast<StoreInst>(&I);
        SI && SI->getPointerOperand()->getName().starts_with("acc."))
      Carry = SI;
  }
  ASSERT_TRUE(Reload);
  ASSERT_TRUE(Carry);
  EXPECT_TRUE(Reload->comesBefore(Carry));
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

// The old recurrence value must survive a barrier after its next value is
// computed; they occupy separate fields in the continuation context.
TEST(EntryWrapperTest,
     FlowMergeLoopWithWavePersistentUseAcrossBarrierUsesContinuation) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      br label %header
    header:
      %i = phi i32 [ 0, %entry ], [ %i.next, %flow ]
      %acc = phi i32 [ 0, %entry ], [ %acc.next, %flow ]
      %cmp = icmp ult i32 %i, 4
      br i1 %cmp, label %flow, label %after
    flow:
      %tid = call i32 @llvm.dx.thread.id.in.group(i32 0)
      %acc.next = add i32 %acc, %tid
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      %late = mul i32 %acc, 3
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      %i.next = add i32 %i, 1
      br label %header
    after:
      ret void
    }
    declare i32 @llvm.dx.thread.id.in.group(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="8,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  ASSERT_TRUE(M->getFunction("feme_cpu_entry_main"));
  EXPECT_EQ(M->getFunction("main")->getEntryBlock().getName(),
            "barrier.dispatch");
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

// Roadmap H159(a) (feme/docs/Roadmap.md): a "Flow-merge loop" whose latch
// tail is *not* a pure scalar recurrence -- it references `%gid`, a value
// defined in the latch's own pre-barrier (per-wave, SIMD-widened) half,
// which simply does not exist in the wrapper's group-wide scalar latch
// block. Rather than declining the shape, `matchLoopShape` must mark the
// latch `LatchIsWaveRegion` and `buildWrapperForLoop` must outline it as
// the loop body's own last per-wave region instead of cloning it. The
// induction's recurrence (`%i.next`) lives in the header here, so it is
// still available to the wrapper's own scalar loop without any
// wave-persistent spilling (that is H159(b)).
TEST(EntryWrapperTest, SplitsFlowMergeLoopWithWaveSpecificLatch) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      br label %header
    header:
      %i = phi i32 [ 0, %entry ], [ %i.next, %flow ]
      %i.next = add i32 %i, 1
      %cmp = icmp ult i32 %i, 4
      br i1 %cmp, label %flow, label %after
    flow:
      %gid = call i32 @llvm.dx.thread.id.in.group(i32 0)
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      %ptr = getelementptr inbounds [4 x i32], ptr addrspace(3) @shared, i32 0, i32 0
      %val = load i32, ptr addrspace(3) %ptr
      %use = add i32 %val, %gid
      %use2 = mul i32 %use, %i
      br label %header
    after:
      ret void
    }
    @shared = internal addrspace(3) global [4 x i32] undef
    declare i32 @llvm.dx.thread.id.in.group(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  Function *Wrapper = M->getFunction("feme_cpu_entry_main");
  ASSERT_TRUE(Wrapper);
  EXPECT_FALSE(M->getFunction("main"));
  // The latch is outlined as this loop's own second body region, right
  // alongside its pre-barrier half -- not cloned into the wrapper.
  Function *Body0 = M->getFunction("main.body0");
  Function *Body1 = M->getFunction("main.body1");
  ASSERT_TRUE(Body0);
  ASSERT_TRUE(Body1);

  // The outlined latch still reads the induction (directly, or via the
  // header-local splat `feme::cpu::SIMDizePass` derives from it), so
  // those uses must have been rewritten to one of the region's own
  // trailing `loopvarN` parameters -- a value defined in a function it no
  // longer belongs to would not survive verification.
  bool UsesLoopVar = false;
  for (Argument &A : Body1->args())
    if (A.getName().starts_with("loopvar") && !A.use_empty())
      UsesLoopVar = true;
  EXPECT_TRUE(UsesLoopVar);

  // Nothing of the latch survives in the wrapper itself: its own
  // `loop.latch` block holds only the backedge branch.
  BasicBlock *LatchBB = nullptr;
  for (BasicBlock &BB : *Wrapper)
    if (BB.getName() == "loop.latch")
      LatchBB = &BB;
  ASSERT_TRUE(LatchBB);
  EXPECT_EQ(LatchBB->size(), 1u);

  bool FoundFence = false;
  for (Instruction &I : instructions(*Wrapper))
    if (isa<FenceInst>(&I))
      FoundFence = true;
  EXPECT_TRUE(FoundFence);
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

// Roadmap H94b (feme/docs/Roadmap.md): a barrier-free loop (roadmap H72)
// whose real closing decision is reached one level deeper than the arm's
// own final branch -- the shape `feme::cpu::SIMDizePass`'s widening of a
// divergent-trip-count loop (roadmap milestone 4) produces, with an
// outer, uniform trip-count check (`header`) whose body arm passes
// through an extra block (`mid`) before that block's own `CondBr` closes
// the loop back to `header`, and the arm's remaining block (`latch`) only
// reached on the other, fresh side of that branch. `walkBarrierFreeArm`
// must tolerate a `CondBr` mid-arm, not just at the arm's own final
// terminator, when exactly one of its two successors is already an
// established block. The whole loop is barrier-free (the single barrier
// sits in `entry`, before it), so it must be kept intact -- not
// diagnosed -- exactly like `SplitsAroundSafeDiamondAfterBarrier`'s own
// diamond case above.
TEST(EntryWrapperTest, SplitsBarrierFreeLoopWithNestedCondBr) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      %gid = call i32 @llvm.dx.group.id(i32 0)
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      br label %header
    header:
      %i = phi i32 [ 0, %entry ], [ %i, %mid ], [ %i.next, %latch ]
      %cmp = icmp ult i32 %i, 4
      br i1 %cmp, label %body, label %after
    body:
      br label %mid
    mid:
      %any = icmp ne i32 %gid, %i
      br i1 %any, label %header, label %latch
    latch:
      %i.next = add i32 %i, 1
      br label %header
    after:
      ret void
    }
    declare i32 @llvm.dx.group.id(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  // Not diagnosed: the loop (all of `header`/`body`/`mid`/`latch`) is
  // barrier-free, so it stays intact in `main` (the function reused for
  // the last region), same as a safe diamond would.
  Function *Body = M->getFunction("main");
  ASSERT_TRUE(Body);
  EXPECT_TRUE(M->getFunction("main.region0"));
  bool FoundLoopHeader = false, FoundMidCondBr = false;
  for (BasicBlock &BB : *Body) {
    if (BB.getName() == "header")
      FoundLoopHeader = true;
    if (BB.getName() == "mid" && isa<CondBrInst>(BB.getTerminator()))
      FoundMidCondBr = true;
  }
  EXPECT_TRUE(FoundLoopHeader);
  EXPECT_TRUE(FoundMidCondBr);

  Function *Wrapper = M->getFunction("feme_cpu_entry_main");
  ASSERT_TRUE(Wrapper);
  unsigned NumWaveLoopHeaders = 0;
  bool FoundFence = false;
  for (BasicBlock &BB : *Wrapper) {
    if (BB.getName().starts_with("wave.loop.header"))
      ++NumWaveLoopHeaders;
    for (Instruction &I : BB)
      if (isa<FenceInst>(&I))
        FoundFence = true;
  }
  EXPECT_EQ(NumWaveLoopHeaders, 2u);
  EXPECT_TRUE(FoundFence);
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

// Roadmap L321 (feme/docs/Roadmap.md): a loop's own body is not always a
// plain straight chain before it closes back to the header -- real DXC
// output routinely puts a barrier-free `if` (with no `else`, a single-
// sided diamond merging straight into the loop's own latch) ahead of the
// backedge, e.g. `for (...) { if (cond) ...; <store>; }`. This is exactly
// `dEQP-VK.texture.multisample.invalid_sample_index.*`'s own shape once
// reduced: two such loops in sequence (an "initialize" loop, then a
// barrier, then a "verify" loop), each with its own barrier-free diamond
// body. The first loop's own merge block (`merge1` below) has two
// predecessors (`true1`/`body1`) purely from its own diamond, not a
// genuine external reconvergence, so it must not be mistaken for one by
// `walkBarrierFreeArm`'s usual "stop at a 2+-predecessor block" rule --
// this is `splitAtGroupSyncBarriers`'s own straight-line-of-regions path
// (two loops joined by one barrier is not a single uniform loop, so
// `matchLoopShape` does not apply here).
TEST(EntryWrapperTest, SplitsLoopWithDiamondBodyBeforeBarrier) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      br label %header1
    header1:
      %i = phi i32 [ 0, %entry ], [ %i.next, %merge1 ]
      %cmp = icmp ult i32 %i, 4
      br i1 %cmp, label %body1, label %barrier
    body1:
      %cond = icmp eq i32 %i, 0
      br i1 %cond, label %true1, label %merge1
    true1:
      br label %merge1
    merge1:
      %i.next = add i32 %i, 1
      br label %header1
    barrier:
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      br label %header2
    header2:
      %j = phi i32 [ 0, %barrier ], [ %j.next, %merge2 ]
      %cmp2 = icmp ult i32 %j, 4
      br i1 %cmp2, label %body2, label %exit
    body2:
      %cond2 = icmp eq i32 %j, 0
      br i1 %cond2, label %true2, label %merge2
    true2:
      br label %merge2
    merge2:
      %j.next = add i32 %j, 1
      br label %header2
    exit:
      ret void
    }
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  // Not diagnosed: both loops (each barrier-free on its own) are split
  // into two separate region functions around the one group-sync
  // barrier, same as any other two-region split.
  EXPECT_TRUE(M->getFunction("main.region0"));
  Function *Wrapper = M->getFunction("feme_cpu_entry_main");
  ASSERT_TRUE(Wrapper);
  bool FoundFence = false;
  for (Instruction &I : instructions(*Wrapper))
    if (isa<FenceInst>(&I))
      FoundFence = true;
  EXPECT_TRUE(FoundFence);
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

// Roadmap L323: a loop whose entire body is a barrier-free diamond (no
// `else`, merging straight back into the latch), with the group-sync
// barrier only in a block strictly *after* the loop -- not
// `SplitsLoopWithDiamondBodyBeforeBarrier`'s two-sequential-loops shape
// above, but a single loop matched by `matchLoopShape`/
// `buildWrapperForLoop` instead of `isLinearChain`. Previously crashed
// with an IR-verifier "use after def destroyed" assertion: outlining the
// loop's body chain (`body`/`true`) only patched the chain's own last
// block's (`true`'s) terminator, leaving `body`'s own `CondBr`'s "false"
// arm (straight to `merge`, the loop's own latch, since the diamond's
// false arm is empty) still referencing a block that had just been
// spliced into a different (and, for `body`, no longer even the
// containing) function.
TEST(EntryWrapperTest, WrapsLoopWithDiamondBodyBeforeTrailingBarrier) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      br label %header
    header:
      %i = phi i32 [ 0, %entry ], [ %i.next, %merge ]
      %cmp = icmp ult i32 %i, 4
      br i1 %cmp, label %body, label %afterloop
    body:
      %cond = icmp eq i32 %i, 0
      br i1 %cond, label %true, label %merge
    true:
      br label %merge
    merge:
      %i.next = add i32 %i, 1
      br label %header
    afterloop:
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      br label %exit
    exit:
      ret void
    }
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  Function *Wrapper = M->getFunction("feme_cpu_entry_main");
  ASSERT_TRUE(Wrapper);
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

// Roadmap step R24 (feme/docs/Roadmap.md): a `phi` live across a
// `..._with_group_sync` barrier is spilled exactly like any other value
// (see "A `phi` live across a barrier" in EntryWrapper.cpp's file
// comment), rather than being diagnosed. Its spill store goes after the
// block's own last phi rather than immediately after itself.
TEST(EntryWrapperTest, SpillsPhiLiveAcrossGroupSyncBarrier) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      br label %next
    next:
      %val = phi i32 [ %tid, %entry ]
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      %doubled = mul i32 %val, 2
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  Function *Wrapper = M->getFunction("feme_cpu_entry_main");
  ASSERT_TRUE(Wrapper);

  Function *Region0 = M->getFunction("main.region0");
  Function *Region1 = M->getFunction("main");
  ASSERT_TRUE(Region0);
  ASSERT_TRUE(Region1);

  bool FoundPhi = false, FoundStoreAfterPhi = false, FoundLoad = false;
  for (BasicBlock &BB : *Region0) {
    bool SeenPhi = false;
    for (Instruction &I : BB) {
      if (isa<PHINode>(&I)) {
        FoundPhi = true;
        SeenPhi = true;
        continue;
      }
      if (isa<StoreInst>(&I) && SeenPhi)
        FoundStoreAfterPhi = true;
    }
  }
  for (Instruction &I : instructions(Region1))
    FoundLoad |= isa<LoadInst>(&I);
  EXPECT_TRUE(FoundPhi);
  EXPECT_TRUE(FoundStoreAfterPhi);
  EXPECT_TRUE(FoundLoad);
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

// Roadmap H95a: a value live across a barrier that is used directly as a
// `phi`'s incoming value in the barrier's own reload region (rather than
// by some later, ordinary instruction, as `SpillsValueLiveAcrossGroupSyncBarrier`
// above covers) needs its reload placed at the end of the specific
// incoming block that operand corresponds to, not immediately before the
// `phi` itself -- inserting it in the `phi`'s own block instead would
// both violate "every phi in a block precedes every non-phi instruction"
// (if another phi follows) and, regardless of that, produce a value that
// does not dominate the very predecessor edge it is meant to feed (this
// exact shape -- a value live across a barrier merging into a post-
// barrier `phi` -- is what a real `dEQP-VK.mesh_shader.ext.properties.
// *shared_memory_size` CTS reduction exposed once roadmap H95a's own
// `DiamondFlattener` fix started threading a real (non-constant) mask
// value through a shape like this one).
TEST(EntryWrapperTest, SpillsValueUsedAsPhiIncomingValueAfterBarrier) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      %gid = call i32 @llvm.dx.group.id(i32 0)
      %gplus = add i32 %gid, 7
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      %cond = icmp eq i32 %gid, 0
      br i1 %cond, label %a, label %b
    a:
      br label %exit
    b:
      br label %exit
    exit:
      %val = phi i32 [ %gplus, %a ], [ 0, %b ]
      %doubled = mul i32 %val, 2
      ret void
    }
    declare i32 @llvm.dx.group.id(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  Function *Wrapper = M->getFunction("feme_cpu_entry_main");
  ASSERT_TRUE(Wrapper);

  Function *Region1 = M->getFunction("main");
  ASSERT_TRUE(Region1);

  // The reload feeding `exit`'s phi must live in `a` (the incoming block
  // for that operand), not in `exit` itself alongside the phi.
  bool FoundLoadInA = false, FoundLoadInExit = false;
  for (BasicBlock &BB : *Region1) {
    for (Instruction &I : BB) {
      if (!isa<LoadInst>(&I))
        continue;
      if (BB.getName() == "a")
        FoundLoadInA = true;
      if (BB.getName() == "exit")
        FoundLoadInExit = true;
    }
  }
  EXPECT_TRUE(FoundLoadInA);
  EXPECT_FALSE(FoundLoadInExit);
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

// An entry point that reached `SIMDizePass` still carrying a parameter of
// its own (a shader entry point takes none -- its inputs arrive through
// stage-IO or resource accesses) leaves that parameter ahead of the
// `WaveBodyEnv` ABI ones on the widened wave body. This pass has no
// argument to supply for it, and must diagnose that through the module's
// `LLVMContext` -- which `feme::cpu::runPipeline`'s `ErrorDiagnosticGuard`
// turns into a clean pipeline failure -- rather than crashing on the
// `llvm_unreachable` in its own wave-body call dispatch.
TEST(EntryWrapperTest, UnsupportedEntryParameterDiagnosesInsteadOfCrashing) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main(i32 %n) #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %sum = add i32 %tid, %n
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);

  bool SawError = false;
  M->getContext().setDiagnosticHandlerCallBack(
      [](const DiagnosticInfo *DI, void *Handle) {
        if (DI->getSeverity() == DS_Error)
          *reinterpret_cast<bool *>(Handle) = true;
      },
      &SawError);

  // Must not crash the process (before this check existed, the wave-body
  // call dispatch `llvm_unreachable`'d on '%n' and `SIGABRT`ed here).
  EntryWrapperPass().run(*M, MAM);
  EXPECT_TRUE(SawError);

  // No half-built wrapper left behind for a later phase to trip over.
  EXPECT_FALSE(M->getFunction("feme_cpu_entry_main"));
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

// Roadmap L205: an N-deep short-circuit chain -- each header's false arm
// jumps directly to one shared merge block, each header's true arm falls
// through to the next header (the last falls through to the merge block
// unconditionally instead) -- with a phi at that merge block combining
// each header's own condition (the `a && b && c` pattern
// `dEQP-VK.memory_model.shared.16bit.*`'s per-field equality chains
// compile down to). `isLinearChain`'s new `matchShortCircuitChain` case
// must recognize this as a single barrier-free region and land it ahead
// of the barrier in the same region as the rest of the prefix, rather
// than diagnosing "a surviving branch not part of a supported loop".
TEST(EntryWrapperTest, SplitsShortCircuitChainWithMergePhiBeforeBarrier) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      %gid = call i32 @llvm.dx.group.id(i32 0)
      %c0 = icmp eq i32 %gid, 0
      br i1 %c0, label %h1, label %exit
    h1:
      %c1 = icmp eq i32 %gid, 1
      br i1 %c1, label %h2, label %exit
    h2:
      %c2 = icmp eq i32 %gid, 2
      br label %exit
    exit:
      %val = phi i1 [ %c0, %entry ], [ %c1, %h1 ], [ %c2, %h2 ]
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      %ext = zext i1 %val to i32
      ret void
    }
    declare i32 @llvm.dx.group.id(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);

  ASSERT_TRUE(M->getFunction("feme_cpu_entry_main"));
  // The whole chain (every header plus the merge phi) must land in the
  // first region, ahead of the barrier.
  Function *Region0 = M->getFunction("main.region0");
  ASSERT_TRUE(Region0);
  unsigned NumCondBr = 0;
  bool FoundPhi = false;
  for (Instruction &I : instructions(Region0)) {
    if (isa<CondBrInst>(&I))
      ++NumCondBr;
    if (isa<PHINode>(&I))
      FoundPhi = true;
  }
  EXPECT_EQ(NumCondBr, 2u); // entry's and h1's own conditions.
  EXPECT_TRUE(FoundPhi);
  Function *Region1 = M->getFunction("main");
  ASSERT_TRUE(Region1);
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

// Short-circuit links containing barriers use continuations, not safe
// outlining.
TEST(EntryWrapperTest, BarrierInsideShortCircuitChainLinkUsesContinuation) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      %gid = call i32 @llvm.dx.group.id(i32 0)
      %c0 = icmp eq i32 %gid, 0
      br i1 %c0, label %h1, label %exit
    h1:
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      %c1 = icmp eq i32 %gid, 1
      br i1 %c1, label %h2, label %exit
    h2:
      %c2 = icmp eq i32 %gid, 2
      br label %exit
    exit:
      %val = phi i1 [ %c0, %entry ], [ %c1, %h1 ], [ %c2, %h2 ]
      %ext = zext i1 %val to i32
      ret void
    }
    declare i32 @llvm.dx.group.id(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="8,1,1" }
  )");
  ASSERT_TRUE(M);

  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);

  bool SawError = false;
  M->getContext().setDiagnosticHandlerCallBack(
      [](const DiagnosticInfo *DI, void *Handle) {
        if (DI->getSeverity() == DS_Error)
          *reinterpret_cast<bool *>(Handle) = true;
      },
      &SawError);

  EntryWrapperPass().run(*M, MAM);
  EXPECT_FALSE(SawError);
  ASSERT_TRUE(M->getFunction("feme_cpu_entry_main"));
  EXPECT_EQ(M->getFunction("main")->getEntryBlock().getName(),
            "barrier.dispatch");
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

TEST(EntryWrapperTest, NonReturningBarrierContinuationKeepsFenceScopes) {
  LLVMContext Ctx;
  auto M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      br label %loop
    loop:
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      call void @llvm.dx.device.memory.barrier.with.group.sync()
      call void @llvm.dx.all.memory.barrier.with.group.sync()
      br label %loop
    }
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    declare void @llvm.dx.device.memory.barrier.with.group.sync()
    declare void @llvm.dx.all.memory.barrier.with.group.sync()
    attributes #0 = { noreturn nosync memory(none) "hlsl.shader"="compute" "hlsl.numthreads"="7,1,1" }
  )");
  ASSERT_TRUE(M);
  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  EntryWrapperPass().run(*M, MAM);
  ASSERT_TRUE(M->getFunction("feme_cpu_entry_main"));
  Function *Body = M->getFunction("main");
  ASSERT_TRUE(Body);
  EXPECT_FALSE(Body->hasFnAttribute(Attribute::NoReturn));
  EXPECT_FALSE(Body->hasFnAttribute(Attribute::NoSync));
  EXPECT_EQ(Body->getMemoryEffects().getModRef(IRMemLocation::ArgMem),
            ModRefInfo::ModRef);
  SmallVector<SyncScope::ID, 3> Scopes;
  for (Instruction &I : instructions(Body))
    if (auto *Fence = dyn_cast<FenceInst>(&I)) {
      EXPECT_EQ(Fence->getOrdering(), AtomicOrdering::AcquireRelease);
      Scopes.push_back(Fence->getSyncScopeID());
    }
  EXPECT_EQ(ArrayRef(Scopes),
            ArrayRef<SyncScope::ID>({SyncScope::SingleThread, SyncScope::System,
                                     SyncScope::System}));
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

TEST(EntryWrapperTest, BarrierContinuationDiagnosesDynamicPrivateAllocation) {
  LLVMContext Ctx;
  auto M = parseIR(Ctx, R"(
    define void @main() #0 {
    entry:
      br label %loop
    loop:
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      br label %loop
    }
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="8,1,1" }
  )");
  ASSERT_TRUE(M);
  ModuleAnalysisManager MAM;
  SIMDizePass(4).run(*M, MAM);
  WaveLoweringPass().run(*M, MAM);
  Function *Body = M->getFunction("main");
  ASSERT_TRUE(Body);
  auto Env = getWaveBodyEnv(*Body);
  ASSERT_TRUE(Env);
  IRBuilder<> Builder(&*Body->getEntryBlock().getFirstInsertionPt());
  Value *Count = Builder.CreateAdd(Env->WaveIndex, Builder.getInt32(1));
  Value *Storage = Builder.CreateAlloca(Builder.getInt32Ty(), Count);
  Builder.CreateStore(Builder.getInt32(42), Storage);
  bool SawError = false;
  M->getContext().setDiagnosticHandlerCallBack(
      [](const DiagnosticInfo *DI, void *Handle) {
        if (DI->getSeverity() == DS_Error)
          *static_cast<bool *>(Handle) = true;
      },
      &SawError);
  EntryWrapperPass().run(*M, MAM);
  EXPECT_TRUE(SawError);
  EXPECT_FALSE(M->getFunction("feme_cpu_entry_main"));
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

} // namespace
